// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <cstdint>
#include <cassert>
#include <cstdio>
#include <array>
#include <vector>
#include <utility>
#include "../SmmuTakeover.h"
#include "_Qcom/smmu/QcomAppsSmmu.h"

namespace {

unsigned gChecks = 0;
#define CHECK(expr) do { ++gChecks; assert(expr); } while (0)

/* Independent ARMv8 4 KiB 3-level LPAE walker (T0SZ=32 -> starts at Level 1).
 * Returns true and outputs translated PA on hit; false on translation fault or cycle. */
bool walkDpuStage1(const std::vector<UINT64> &tables, UINT64 rootPa, UINT32 iova, UINT64 *outPa)
{
  auto readTable = [&](UINT64 pa) -> const UINT64 * {
    if (pa < rootPa || ((pa - rootPa) & 0xFFFULL) != 0ULL) return nullptr;
    const UINT64 pageIdx = (pa - rootPa) >> 12;
    if (pageIdx >= dagu_ufs_dpu::kTablePages) return nullptr;
    return &tables[static_cast<size_t>(pageIdx) * 512U];
  };

  const UINT64 *l1 = readTable(rootPa);
  if (!l1) return false;
  const UINT32 i1 = dagu_qcom::L1Index(iova);
  if (i1 >= 4U) return false;
  const UINT64 d1 = l1[i1];
  if ((d1 & 3ULL) == 1ULL) {
    /* 1 GiB L1 block descriptor */
    *outPa = (d1 & dagu_qcom::kL1BlockPaMask) | (static_cast<UINT64>(iova) & 0x3FFFFFFFULL);
    return true;
  }
  if ((d1 & 3ULL) != 3ULL) return false;
  const UINT64 l2Pa = d1 & dagu_qcom::kPaMask;
  if (l2Pa == rootPa) return false; /* reject self-loop cycle */

  const UINT64 *l2 = readTable(l2Pa);
  if (!l2) return false;
  const UINT64 d2 = l2[dagu_qcom::L2Index(iova)];
  if ((d2 & 3ULL) != 3ULL) return false;
  const UINT64 l3Pa = d2 & dagu_qcom::kPaMask;
  if (l3Pa == rootPa || l3Pa == l2Pa) return false;

  const UINT64 *l3 = readTable(l3Pa);
  if (!l3) return false;
  const UINT64 d3 = l3[dagu_qcom::L3Index(iova)];
  if ((d3 & 3ULL) != 3ULL) return false;
  *outPa = (d3 & dagu_qcom::kPaMask) | (static_cast<UINT64>(iova) & 0xFFFULL);
  return true;
}

struct AuditMemCtx {
  const std::vector<UINT64> *tables = nullptr;
  UINT64 rootPa = 0;
};

BOOL auditReadPage(VOID *ctx, UINT64 pa, UINT64 *outEntries512)
{
  const auto *m = static_cast<const AuditMemCtx *>(ctx);
  if (pa < m->rootPa || ((pa - m->rootPa) & 0xFFFULL) != 0ULL) return FALSE;
  const UINT64 pageIdx = (pa - m->rootPa) >> 12;
  if (pageIdx >= dagu_ufs_dpu::kTablePages) return FALSE;
  const UINT64 *src = &(*m->tables)[static_cast<size_t>(pageIdx) * 512U];
  for (UINT32 i = 0; i < 512U; ++i) outEntries512[i] = src[i];
  return TRUE;
}

struct MockAppsSmmu {
  static constexpr UINT32 kPages = 128U;
  static constexpr UINT32 kNumSmr = 87U;
  static constexpr UINT32 kNumCb = 74U;

  std::vector<UINT32> regs;
  std::vector<std::pair<UINT32, UINT32>> writes;

  MockAppsSmmu() : regs(dagu_qcom::kAppsSmmuSize / 4U, 0U) {}

  void reset()
  {
    std::fill(regs.begin(), regs.end(), 0U);
    writes.clear();
    /* Live SM8250-AC (dagu) Apps SMMU geometry: 87 SMRs, 74 CBs, 128 pages, 36-bit IAS/OAS/UBS. */
    regs[dagu_qcom::kSmmuRegScr0 / 4U] = 0x002F0006U;
    regs[dagu_qcom::kSmmuRegIdr0 / 4U] = 0x4C017E57U;
    regs[dagu_qcom::kSmmuRegIdr1 / 4U] = 0x6000004AU;
    regs[dagu_qcom::kSmmuRegIdr2 / 4U] = 0x00001111U;
  }

  static UINT32 rd32Cb(VOID *ctx, UINT32 off)
  {
    auto *self = static_cast<MockAppsSmmu *>(ctx);
    return self->regs.at(off / 4U);
  }

  static VOID wr32Cb(VOID *ctx, UINT32 off, UINT32 val)
  {
    auto *self = static_cast<MockAppsSmmu *>(ctx);
    self->writes.emplace_back(off, val);
    /* CB_FSR (+0x58) is write-1-to-clear. */
    if (off >= kPages * 4096U && (off & 0xFFFU) == dagu_qcom::kSmmuCbFsr) {
      self->regs.at(off / 4U) &= ~val;
      return;
    }
    self->regs.at(off / 4U) = val;
  }

  void bind()
  {
    dagu_qcom::QcomAppsSmmu::ResetForTest();
    dagu_qcom::QcomAppsSmmuIo io{};
    io.ctx = this;
    io.rd32 = &MockAppsSmmu::rd32Cb;
    io.wr32 = &MockAppsSmmu::wr32Cb;
    CHECK(dagu_qcom::QcomAppsSmmu::BindHostIo(&io) == dagu_qcom::QcomSmmuStatus::Ok);
  }

  int findFirstWrite(UINT32 off) const
  {
    for (size_t i = 0; i < writes.size(); ++i) {
      if (writes[i].first == off) return static_cast<int>(i);
    }
    return -1;
  }

  unsigned countWrites(UINT32 off) const
  {
    unsigned n = 0;
    for (const auto &w : writes) {
      if (w.first == off) ++n;
    }
    return n;
  }

  unsigned countWritesInRange(UINT32 lo, UINT32 hi) const
  {
    unsigned n = 0;
    for (const auto &w : writes) {
      if (w.first >= lo && w.first < hi) ++n;
    }
    return n;
  }
};

void testDpuTablesAndAudit()
{
  /* D1-4 Deviation #1: non-cyclic 3-level LPAE DPU page table (L1 -> Page 1 L2 -> Pages 2..65 L3). */
  const UINT64 rootPa = 0x0000000170000000ULL; /* realistic 36-bit kernel PA above 4 GiB */
  std::vector<UINT64> tables(dagu_ufs_dpu::kTablePages * 512U, 0xDEADBEEFULL);

  CHECK(dagu_ufs_dpu::PopulateTables(nullptr, rootPa) == FALSE);
  CHECK(dagu_ufs_dpu::PopulateTables(tables.data(), 0ULL) == FALSE);
  CHECK(dagu_ufs_dpu::PopulateTables(tables.data(), rootPa | 0x800ULL) == FALSE);
  CHECK(dagu_ufs_dpu::PopulateTables(tables.data(), rootPa) == TRUE);

  const UINT64 *l1 = &tables[0];
  const UINT64 *l2 = &tables[512];

  /* Zero self-loop cycle: l1[0] points to Page 1 (real L2), NEVER back to rootPa! */
  CHECK(l1[0] != (rootPa | 3ULL));
  CHECK(l1[0] == dagu_qcom::MakeTableDesc(rootPa + 4096ULL));
  CHECK(l1[1] == 0ULL);
  CHECK(l1[2] == (0x80000000ULL | dagu_ufs_dpu::kLeafAttrs | 1ULL));
  CHECK(l1[3] == (0xC0000000ULL | dagu_ufs_dpu::kLeafAttrs | 1ULL));
  for (UINT32 i = 4U; i < 512U; ++i) CHECK(l1[i] == 0ULL);

  /* Page 1 L2: entries [128..191] cover 0x10000000..0x17FFFFFF -> Pages 2..65. */
  for (UINT32 i = 0U; i < 128U; ++i) CHECK(l2[i] == 0ULL);
  for (UINT32 t = 0U; t < dagu_ufs_dpu::kTotalL3Tables; ++t) {
    CHECK(l2[128U + t] == dagu_qcom::MakeTableDesc(rootPa + static_cast<UINT64>(2U + t) * 4096ULL));
  }
  for (UINT32 i = 192U; i < 512U; ++i) CHECK(l2[i] == 0ULL);

  /* Populate slot 0 (4 pages) and slot 3 (full 8192 pages = 32 MiB) via FillSlotL3(). */
  const UINT64 slot0Pages[4] = {
      0x0000000180000000ULL, 0x0000000180001000ULL,
      0x0000000180002000ULL, 0x0000000180003000ULL};
  CHECK(dagu_ufs_dpu::FillSlotL3(tables.data(), 0U, slot0Pages, 4U) == &tables[1024]);
  /* Unaligned PA or out-of-range slot/count must be rejected without clobbering slot 0. */
  const UINT64 badPages[2] = {0x0000000180010000ULL, 0x0000000180011001ULL};
  CHECK(dagu_ufs_dpu::FillSlotL3(tables.data(), 0U, badPages, 2U) == nullptr);
  CHECK(dagu_ufs_dpu::FillSlotL3(tables.data(), dagu_ufs_dpu::kSlots, slot0Pages, 1U) == nullptr);
  CHECK(dagu_ufs_dpu::FillSlotL3(tables.data(), 1U, slot0Pages, 8193U) == nullptr);
  CHECK(tables[1024] == dagu_qcom::MakePageLeafDesc(slot0Pages[0], dagu_qcom::kLeafDpuUnprivNc));

  std::vector<UINT64> slot3Pages(8192U);
  for (UINT32 i = 0; i < 8192U; ++i) {
    slot3Pages[i] = 0x0000000190000000ULL + static_cast<UINT64>(i) * 4096ULL;
  }
  CHECK(dagu_ufs_dpu::FillSlotL3(tables.data(), 3U, slot3Pages.data(), 8192U) ==
        &tables[1024 + 3U * 16U * 512U]);

  /* Exact L1 / L2 / L3 walk for 0x9C000000 (UEFI FB), 0xC0000000, and 0x10000000..0x17FFFFFF. */
  UINT64 pa = 0;
  CHECK(walkDpuStage1(tables, rootPa, 0x9C000000U, &pa) && pa == 0x9C000000ULL);
  CHECK(walkDpuStage1(tables, rootPa, 0x9C123000U, &pa) && pa == 0x9C123000ULL);
  CHECK(walkDpuStage1(tables, rootPa, 0x80000000U, &pa) && pa == 0x80000000ULL);
  CHECK(walkDpuStage1(tables, rootPa, 0xC0000000U, &pa) && pa == 0xC0000000ULL);
  CHECK(walkDpuStage1(tables, rootPa, 0xFFFFF000U, &pa) && pa == 0xFFFFF000ULL);
  CHECK(walkDpuStage1(tables, rootPa, 0x10000000U, &pa) && pa == slot0Pages[0]);
  CHECK(walkDpuStage1(tables, rootPa, 0x10003000U, &pa) && pa == slot0Pages[3]);
  CHECK(!walkDpuStage1(tables, rootPa, 0x10004000U, &pa));
  CHECK(walkDpuStage1(tables, rootPa, 0x16000000U, &pa) && pa == slot3Pages[0]);
  CHECK(walkDpuStage1(tables, rootPa, 0x17FFF000U, &pa) && pa == slot3Pages[8191]);
  CHECK(!walkDpuStage1(tables, rootPa, 0x00000000U, &pa));
  CHECK(!walkDpuStage1(tables, rootPa, 0x0FFFF000U, &pa));
  CHECK(!walkDpuStage1(tables, rootPa, 0x18000000U, &pa));
  CHECK(!walkDpuStage1(tables, rootPa, 0x40000000U, &pa));

  /* Full physical graph audit via IoSmmuAudit (32-bit IA, 36-bit OA, 1 GiB blocks allowed). */
  AuditMemCtx auditCtx{&tables, rootPa};
  dagu_qcom::IoSmmuPhysRange pool{rootPa, dagu_ufs_dpu::kTableBytes};
  dagu_qcom::IoSmmuAuditScratch scratch{};
  dagu_qcom::IoSmmuAuditConfig cfg{};
  cfg.rootPa = rootPa;
  cfg.inputBits = 32U;
  cfg.outputBits = 36U;
  cfg.poolRanges = &pool;
  cfg.poolRangeCount = 1U;
  cfg.maxTableReads = 256U;
  cfg.allowBlocks2M = FALSE;
  cfg.allowBlocks1G = TRUE;
  cfg.scratch = &scratch;

  dagu_qcom::IoSmmuAuditReport rep{};
  CHECK(dagu_qcom::IoSmmuAudit(cfg, &auditReadPage, &auditCtx, &rep) == dagu_qcom::IoSmmuStatus::Ok);
  CHECK(rep.tablesRead == dagu_ufs_dpu::kTablePages);
  CHECK(rep.l2Tables == 1U);
  CHECK(rep.l3Tables == dagu_ufs_dpu::kTotalL3Tables);
  CHECK(rep.blocks1G == 2ULL);
  CHECK(rep.pages4K == 4ULL + 8192ULL);

  /* Regression proof: the old l1[0] = rootPa | 3 self-loop hack MUST be rejected as CycleDetected. */
  tables[0] = rootPa | 3ULL;
  dagu_qcom::IoSmmuAuditReport badRep{};
  CHECK(dagu_qcom::IoSmmuAudit(cfg, &auditReadPage, &auditCtx, &badRep) ==
        dagu_qcom::IoSmmuStatus::CycleDetected);
}

void testQcomAppsSmmuUfsAndDpu()
{
  using namespace dagu_qcom;
  MockAppsSmmu mock;

  /* 1. UFS 0x00E0 bypass takeover with quiesced exact firmware SMR release + D1-2 busy CB73 fallback. */
  mock.reset();
  /* Bootloader left exact UFS 0x00E0 SMR[4] -> translating CB5, and CB73 is translating! */
  mock.regs[SmmuSmrOff(4U) / 4U] = kSmmuSmrValid | 0x00E0U;
  mock.regs[SmmuS2crOff(4U) / 4U] = 5U;
  const UINT32 cb5 = SmmuCbPageOff(MockAppsSmmu::kPages, 5U);
  mock.regs[(cb5 + kSmmuCbSctlr) / 4U] = 0x00001167U;
  const UINT32 cb73 = SmmuCbPageOff(MockAppsSmmu::kPages, 73U);
  mock.regs[(cb73 + kSmmuCbSctlr) / 4U] = 0x00001167U;
  mock.bind();

  CHECK(QcomAppsSmmu::Adopt() == QcomSmmuStatus::Ok);
  QcomSmmuGeometry geom{};
  CHECK(QcomAppsSmmu::GetGeometry(&geom) == QcomSmmuStatus::Ok);
  CHECK(geom.numSmr == MockAppsSmmu::kNumSmr);
  CHECK(geom.numCb == MockAppsSmmu::kNumCb);
  CHECK(geom.pages == MockAppsSmmu::kPages);
  QcomSmmuBypassReq ufsReq{};
  ufsReq.owner = QcomSmmuOwner::Ufs;
  ufsReq.streamId = 0x00E0U;
  ufsReq.streamMask = 0U;
  ufsReq.dmaBase = 0x0000000180000000ULL;
  ufsReq.dmaBytes = 0x22000ULL;
  ufsReq.s2crShcfg = kSmmuS2crShcfgDefault;
  ufsReq.allowReleaseFirmwareExact = TRUE;
  ufsReq.forceQuiescedFirmwareRelease = TRUE;

  QcomSmmuBypassHandle ufsH{};
  CHECK(QcomAppsSmmu::AttachBypass(ufsReq, &ufsH) == QcomSmmuStatus::Ok);
  CHECK(ufsH.active == TRUE);
  CHECK(ufsH.slot == 4U);
  CHECK(ufsH.bank == 72U); /* skipped translating CB73 (D1-2)! */
  CHECK(ufsH.releasedFirmwareExact == TRUE);
  CHECK(mock.countWritesInRange(cb5, cb5 + kAppsSmmuPageBytes) == 0U);
  CHECK(mock.countWritesInRange(cb73, cb73 + kAppsSmmuPageBytes) == 0U);
  CHECK(mock.regs[SmmuSmrOff(4U) / 4U] == (kSmmuSmrValid | 0x00E0U));
  CHECK(mock.regs[SmmuS2crOff(4U) / 4U] == 72U);
  CHECK(mock.regs[SmmuCba2rOff(72U) / 4U] == IoSmmuCbFormat::kCba2rVa64);
  CHECK(mock.regs[SmmuCbarOff(72U) / 4U] == IoSmmuCbFormat::kCbarBypass);

  /* DMA out of 36-bit IDR2 width -> AddressWidth refusal. */
  QcomSmmuBypassReq wideReq = ufsReq;
  wideReq.dmaBase = 0x0000001000000000ULL;
  QcomSmmuBypassHandle wideH{};
  CHECK(QcomAppsSmmu::AttachBypass(wideReq, &wideH) == QcomSmmuStatus::AddressWidth);

  /* 2. DPU 0x0820/0x0402 cold boot: TTBCR2=0x00038011 (D1-4 #2), ACTLR=0x103 (D1-4 #3), fault rollback (R2). */
  mock.writes.clear();
  QcomSmmuTranslateReq dpuReq{};
  dpuReq.owner = QcomSmmuOwner::Dpu;
  dpuReq.streamId = 0x0820U;
  dpuReq.streamMask = 0x0402U;
  dpuReq.rootPa = 0x0000000170000000ULL;
  dpuReq.cbar = IoSmmuCbFormat::kCbarBypass;
  dpuReq.cba2r = IoSmmuCbFormat::kCba2rVa64;
  dpuReq.ttbcr2 = IoSmmuCbFormat::kTtbcr2Asid16Ps36; /* 0x00038011 */
  dpuReq.ttbcr = 32U | (1U << 23);
  dpuReq.mair0 = 0x44U;
  dpuReq.writeActlr = TRUE;
  dpuReq.actlr = kSmmuCbActlrQcomDefault;            /* 0x103 */
  dpuReq.sctlr = 1U | (1U << 5) | (1U << 6);         /* 0x61 = M|CFRE|CFIE */
  dpuReq.s2crShcfg = kSmmuS2crShcfgDefault;
  dpuReq.adoptExistingIfNonTranslating = TRUE;

  QcomSmmuTranslateHandle dpuH{};
  CHECK(QcomAppsSmmu::CreateTranslateDomain(dpuReq, &dpuH) == QcomSmmuStatus::Ok);
  CHECK(dpuH.active == TRUE);
  CHECK(dpuH.adoptedExisting == FALSE);
  CHECK(dpuH.bank == 71U); /* skipped translating CB73 and shared bypass CB72! */
  CHECK(dpuH.slot == 0U);
  CHECK(dpuH.actlrReadback == 0x103U);

  const UINT32 cb71 = SmmuCbPageOff(MockAppsSmmu::kPages, 71U);
  CHECK(mock.regs[(cb71 + kSmmuCbTtbcr2) / 4U] == 0x00038011U);
  CHECK(mock.regs[(cb71 + kSmmuCbTtbcr) / 4U] == (32U | (1U << 23)));
  CHECK(mock.regs[(cb71 + kSmmuCbMair0) / 4U] == 0x44U);
  CHECK(mock.regs[(cb71 + kSmmuCbActlr) / 4U] == 0x103U);
  CHECK(mock.regs[(cb71 + kSmmuCbSctlr) / 4U] == 0x61U);
  CHECK(mock.regs[SmmuS2crOff(0U) / 4U] == 71U);
  CHECK(mock.regs[SmmuSmrOff(0U) / 4U] == (kSmmuSmrValid | (0x0402U << 16) | 0x0820U));

  /* ACTLR=0x103 MUST be written before SCTLR.M=1 enable, and SMR written LAST. */
  const int actlrIdx = mock.findFirstWrite(cb71 + kSmmuCbActlr);
  int sctlrEnIdx = -1;
  for (size_t i = 0; i < mock.writes.size(); ++i) {
    if (mock.writes[i].first == cb71 + kSmmuCbSctlr && (mock.writes[i].second & 1U)) {
      sctlrEnIdx = static_cast<int>(i);
      break;
    }
  }
  const int smrIdx = mock.findFirstWrite(SmmuSmrOff(0U));
  CHECK(actlrIdx >= 0 && sctlrEnIdx > actlrIdx && smrIdx > sctlrEnIdx);

  /* Localized per-bank TLB flush (never touches global GR0_TLBIALLNSNH = 0x68). */
  mock.writes.clear();
  CHECK(QcomAppsSmmu::InvalidateDomainTlb(dpuH) == QcomSmmuStatus::Ok);
  CHECK(mock.countWrites(kSmmuRegTlbiAllNsnh) == 0U);
  CHECK(mock.countWrites(cb71 + kSmmuCbS1TlbiAll) == 1U);
  CHECK(mock.countWrites(cb71 + kSmmuCbTlbSync) == 1U);

  /* Fault watch + R2 rollback: inject stalled TF on 0x9C000000 -> ReadFaultDiag + DestroyTranslateDomain. */
  mock.regs[(cb71 + kSmmuCbFsr) / 4U] = 0x40000002U; /* SS | TF */
  mock.regs[(cb71 + kSmmuCbFar) / 4U] = 0x9C000000U;
  mock.regs[(cb71 + kSmmuCbFar + 4U) / 4U] = 0x00000000U;
  mock.regs[(cb71 + kSmmuCbFsynr0) / 4U] = 0x00000011U;

  QcomSmmuFaultDiag diag{};
  CHECK(QcomAppsSmmu::ReadFaultDiag(dpuH, &diag) == QcomSmmuStatus::Ok);
  CHECK(diag.cbFsr == 0x40000002U);
  CHECK(diag.cbFar == 0x9C000000ULL);
  CHECK(diag.cbFsynr0 == 0x00000011U);
  CHECK(diag.cbActlr == 0x103U);

  mock.writes.clear();
  CHECK(QcomAppsSmmu::DestroyTranslateDomain(&dpuH) == QcomSmmuStatus::Ok);
  CHECK(dpuH.active == FALSE);
  /* R2 CRITICAL: SMR cleared to 0 FIRST (1 write -> display instantly back on global bypass)! */
  const int tearSmr = mock.findFirstWrite(SmmuSmrOff(0U));
  const int tearS2cr = mock.findFirstWrite(SmmuS2crOff(0U));
  const int tearSctlr = mock.findFirstWrite(cb71 + kSmmuCbSctlr);
  CHECK(tearSmr == 0 && tearS2cr > tearSmr && tearSctlr > tearS2cr);
  CHECK(mock.regs[SmmuSmrOff(0U) / 4U] == 0U);
  CHECK(mock.regs[SmmuS2crOff(0U) / 4U] == 0U);
  CHECK(mock.regs[(cb71 + kSmmuCbFsr) / 4U] == 0U);
  CHECK((mock.regs[(cb71 + kSmmuCbSctlr) / 4U] & 1U) == 0U);
  CHECK(mock.countWrites(cb71 + kSmmuCbResume) == 1U);

  /* 3. DPU warm-boot adopt (CB3 CBAR.TYPE=1, SCTLR=0xE0 M=0) + rollback preserves SMR[3]. */
  mock.reset();
  mock.regs[SmmuSmrOff(3U) / 4U] = kSmmuSmrValid | (0x0402U << 16) | 0x0820U;
  mock.regs[SmmuS2crOff(3U) / 4U] = 3U;
  mock.regs[SmmuCbarOff(3U) / 4U] = 0x00010000U;
  const UINT32 cb3 = SmmuCbPageOff(MockAppsSmmu::kPages, 3U);
  mock.regs[(cb3 + kSmmuCbSctlr) / 4U] = 0x000000E0U;
  mock.bind();

  QcomSmmuTranslateHandle warmH{};
  CHECK(QcomAppsSmmu::CreateTranslateDomain(dpuReq, &warmH) == QcomSmmuStatus::Ok);
  CHECK(warmH.adoptedExisting == TRUE);
  CHECK(warmH.slot == 3U && warmH.bank == 3U);
  CHECK(mock.countWrites(SmmuSmrOff(3U)) == 0U);
  CHECK(mock.countWrites(SmmuS2crOff(3U)) == 0U);
  CHECK(mock.countWrites(SmmuCbarOff(3U)) == 0U);
  CHECK(mock.regs[(cb3 + kSmmuCbTtbcr2) / 4U] == 0x00038011U);
  CHECK(mock.regs[(cb3 + kSmmuCbActlr) / 4U] == 0x103U);
  CHECK(mock.regs[(cb3 + kSmmuCbSctlr) / 4U] == 0x61U);

  mock.writes.clear();
  CHECK(QcomAppsSmmu::DestroyTranslateDomain(&warmH) == QcomSmmuStatus::Ok);
  CHECK(mock.countWrites(SmmuSmrOff(3U)) == 0U);
  CHECK(mock.regs[(cb3 + kSmmuCbSctlr) / 4U] == 0x000000E0U);

  /* 4. R2 Red Line: bootloader left 0x0820/0x0402 ALREADY translating (SCTLR.M=1) -> 0 writes! */
  mock.reset();
  mock.regs[SmmuSmrOff(3U) / 4U] = kSmmuSmrValid | (0x0402U << 16) | 0x0820U;
  mock.regs[SmmuS2crOff(3U) / 4U] = 3U;
  mock.regs[SmmuCbarOff(3U) / 4U] = 0x00010000U;
  mock.regs[(cb3 + kSmmuCbSctlr) / 4U] = 0x00000061U; /* M == 1 (active UEFI MDSS!) */
  mock.bind();

  QcomSmmuTranslateHandle refusedH{};
  CHECK(QcomAppsSmmu::CreateTranslateDomain(dpuReq, &refusedH) == QcomSmmuStatus::StreamConflict);
  CHECK(mock.writes.empty());
  CHECK(mock.regs[(cb3 + kSmmuCbSctlr) / 4U] == 0x00000061U);

  QcomAppsSmmu::ResetForTest();
}

} /* namespace */

int main()
{
  std::array<uint32_t,0xd0000/4> r{};
  auto reset=[&] {r.fill(0); r[0x20/4]=0x40000080; r[0x24/4]=0x60000046; r[0x28/4]=0x5111;};
  auto plan=[&] {return planUfsSmmu(0x60,0x8cb5e9000ULL,0x22000,[&](unsigned at){return r.at(at/4);});};
  reset(); auto p=plan(); assert(!p.error && !p.reuse && p.slot==127 && p.bank==69);
  r[(0x800+4*110)/4]=0x80000060; r[(0xc00+4*110)/4]=69;
  r[(0x1000+4*69)/4]=0x10000;
  p=plan(); assert(!p.error && p.reuse && p.slot==110);
  r[(0x800+4*111)/4]=0x80000060; r[(0xc00+4*111)/4]=69; assert(plan().error);
  // Another stream still pointing at the top bank (a mapping left by an earlier run): the plan moves to the next free bank down.
  reset(); r[0x800/4]=0x80000061; r[0xc00/4]=69; p=plan(); assert(!p.error && !p.reuse && p.bank==68 && p.slot==127);
  // The next banks may be held too, or translating: each is skipped; with every attempt blocked the first refusal is reported.
  reset(); r[0x800/4]=0x80000061; r[0xc00/4]=69; r[0x804/4]=0x80000062; r[0xc04/4]=68; r[(128+67)*4096/4]=1; p=plan(); assert(!p.error && p.bank==66);
  // Eight streams hold the top eight banks: the planner now walks further down (the 64-attempt fallback added for this SoC's
  // 74 banks), so this is a success on bank 61, not the refusal it used to be. Every candidate blocked still reports the first one.
  reset(); for(unsigned k=0;k<8;++k){r[(0x800+4*k)/4]=0x80000100+k;r[(0xc00+4*k)/4]=69-k;}
  p=plan(); assert(!p.error && !p.reuse && p.bank==61 && p.slot==127);
  reset(); for(unsigned k=0;k<8;++k){r[(0x800+4*k)/4]=0x80000100+k;r[(0xc00+4*k)/4]=69-k;}
  for(unsigned b=0;b<=61;++b) r[(128+b)*4096/4]=1;
  p=plan(); assert(p.error && !__builtin_strcmp(p.error,"reserved context bank already used") && p.bank==69);
  reset(); r[0x800/4]=0x80000060; r[0xc00/4]=1; assert(plan().error);
  // Our stream already mapped to the fallback bank by an earlier run (the top bank held by another stream): reused, not refused.
  reset(); r[0x800/4]=0x80000061; r[0xc00/4]=69; r[0x804/4]=0x80000060; r[0xc04/4]=68; r[(0x1000+4*68)/4]=0x10000;
  p=plan(); assert(!p.error && p.reuse && p.bank==68 && p.slot==1);
  reset(); r[0x800/4]=0x80010060; r[0xc00/4]=69; assert(plan().error);
  reset(); r[0x800/4]=0x80008060; r[0xc00/4]=1; assert(!plan().error); // Distinct 16-bit SID.
  reset(); r[(128+69)*4096/4]=1; p=plan(); assert(!p.error && p.bank==68); // translating top bank: use the next one
  reset(); for(unsigned k=0;k<8;++k) r[(128+69-k)*4096/4]=1;
  p=plan(); assert(!p.error && p.bank==61); // translating top eight: the 64-attempt fallback reaches 61
  reset(); r[0x24/4]|=0x80000000; assert(plan().error); // Never guess 64K register geometry.
  reset(); for(unsigned i=0;i<128;++i) {r[(0x800+4*i)/4]=0x80000100+i;r[(0xc00+4*i)/4]=1;}
  assert(plan().error);
  // The reported DMA range fits every 36-bit IDR2 limit, but the previous
  // CBA2R=0 setup faults on its first byte (ARM IHI0062D.c table 3-1).
  reset(); p=plan(); assert(!p.error && p.pages==128);
  auto read=[&](unsigned at){return r.at(at/4);};
  std::vector<std::pair<unsigned,uint32_t>> writes;
  unsigned drop=0xffffffffU;
  auto write=[&](unsigned at,uint32_t value) {
    writes.emplace_back(at,value);
    if(at!=drop) r.at(at/4)=value;
    if(at==0x800+4*p.slot) {
      assert(read(0x1800+4*p.bank)==1);
      assert(read(0x1000+4*p.bank)==0x10000);
      assert(read((p.pages+p.bank)*4096)==0);
    }
  };
  auto configure=[&]{return configureUfsSmmu(p,0x60,read,write);};
  auto inputFault=[&](uint64_t address) {
    // Independent bypass-only architecture rule, not a hardware emulator.
    return !(read(0x1800+4*p.bank)&1) && (address>>32);
  };
  assert(inputFault(0x8cb5e9000ULL));
  assert(!inputFault(0xffffffffULL) && inputFault(0x100000000ULL));
  assert(!configure() && !inputFault(0x8cb5e9000ULL));
  assert(!inputFault(0x8cb60afffULL)); // Final byte of the same allocation.
  assert(writes.size()==5);
  p=plan(); writes.clear(); assert(p.reuse && !configure() && writes.empty());
  r[(0x1800+4*p.bank)/4]=0;
  assert(!configure() && writes.size()==1 && writes[0].first==0x1800+4*p.bank);
  // A refused context-format write must stop before stream publication.
  for(unsigned offset : {0x1800+4*69, 0x1000+4*69, 0xc00+4*127, 0x800+4*127}) {
    reset(); p=plan(); writes.clear(); drop=offset;
    assert(configure());
    if(offset!=0x800+4*127) assert(read(0x800+4*127)==0);
  }
  reset(); p=plan(); r[(128+69)*4096/4]=2; drop=(128+69)*4096;
  assert(configure()); // An ignored disable write cannot publish a stream.
  assert(read(0x800+4*p.slot)==0);
  // Full extent, overflow and each independent hardware address width.
  for(unsigned shift : {0U,4U,8U}) {
    reset(); r[0x28/4] &= ~(15U<<shift); assert(plan().error);
    r[0x28/4] |= 6U<<shift; assert(plan().error); // Reserved width.
  }
  reset();
  for(auto range : {std::pair<uint64_t,uint64_t>{0x8cb5e9000ULL,0},
       {0xfffffffffULL,2}, {0xfffffffffffff000ULL,0x22000}, {0x1000000000ULL,1}})
    assert(planUfsSmmu(0x60,range.first,range.second,read).error);
  assert(!planUfsSmmu(0x60,0xfffffffffULL,1,read).error);
  r[0x28/4]&=~(1U<<12); assert(plan().error);
  reset(); r[0x20/4]&=~(1U<<30); assert(plan().error);
  // Reused context with an unexpected VMID/attribute must not be repaired.
  reset(); p=plan(); drop=0xffffffffU; assert(!configure());
  r[(0x1800+4*p.bank)/4]=0x10001; p=plan(); assert(p.error);
  writes.clear(); assert(configure() && writes.empty());
  // ---- Display stage 1 planned from scratch (dagu cold boot: no SMR for 0x0820 at hand-off). ----
  // Geometry is this board's own apps_smmu: 87 groups, 74 banks, 128 4 KiB pages per bank, the
  // last bank reserved as the bypass one (qcom_smmu_cfg_probe) and the storage's bank off limits.
  auto dpuRead=[&](unsigned at){return r.at(at/4);};
  auto dpuPlan=[&](unsigned groups,unsigned banks,unsigned storage){return planDpuSmmu(groups,banks,128,storage,dpuRead);};
  reset(); auto d=dpuPlan(87,74,73);
  assert(!d.error && d.slot==0 && d.bank==72);      // the reserved bypass bank (73) is never planned
  // A valid stream mapping the next bank down holds it; a stream of any other S2CR type does not.
  r[0x800/4]=0x80000820; r[0xc00/4]=72; d=dpuPlan(87,74,73); assert(!d.error && d.bank==71);
  r[0xc00/4]=(1U<<16)|72; d=dpuPlan(87,74,73); assert(!d.error && d.bank==72);
  // Translation already on, and the storage's own bank, are both skipped.
  r[(128+72)*4096/4]=1; d=dpuPlan(87,74,73); assert(!d.error && d.bank==71);
  r[(128+72)*4096/4]=0; d=dpuPlan(87,74,72); assert(!d.error && d.bank==71);
  // The first free stream-match group is chosen, not the last one that happens to be free.
  r[0x800/4]=0x80000821; r[0xc00/4]=1; r[0x804/4]=0x80000000; d=dpuPlan(87,74,73);
  assert(!d.error && d.slot==2 && d.bank==72);
  // Every group taken; every candidate bank held or translating; impossible geometry. All refuse.
  for(unsigned i=0;i<87;++i) {r[(0x800+4*i)/4]=0x80000000U|i;r[(0xc00+4*i)/4]=1;}
  d=dpuPlan(87,74,73); assert(d.error && !__builtin_strcmp(d.error,"no free stream-match group"));
  reset(); for(unsigned b=0;b<73;++b) r[(128+b)*4096/4]=1;
  d=dpuPlan(87,74,73); assert(d.error && !__builtin_strcmp(d.error,"no free context bank") && d.bank==0xffffffffU);
  assert(dpuPlan(0,74,73).error && dpuPlan(87,1,73).error && dpuPlan(87,74,73).slot==0);
  testDpuTablesAndAudit();
  testQcomAppsSmmuUfsAndDpu();
  printf("PASS: %u checks (legacy SMMU planning + D1-4 non-cyclic DPU L1->L2->L3 walk & IoSmmuAudit + QcomAppsSmmu UFS bypass / DPU TTBCR2=0x38011 & ACTLR=0x103 / R2 fault rollback)\n", gChecks);
}

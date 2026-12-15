// SPDX-License-Identifier: BSD-2-Clause-Patent
// Plan before any SMMU write, plus pure DPU Stage-1 page-table helpers.
// Interface register facts: ARM SMMUv2 + ARMv8 4 KiB 3-level LPAE.
#ifndef DAGU_NATIVE_UFS_SMMU_TAKEOVER_H
#define DAGU_NATIVE_UFS_SMMU_TAKEOVER_H

#include "types.h"
#include "_Qcom/smmu/IoSmmuPgtable.h"

namespace dagu_ufs_dpu {

constexpr UINT32 kWindow = 0x10000000U;
constexpr UINT32 kSlots = 4U;
constexpr UINT32 kSlotBytes = 32U << 20;
constexpr UINT32 kSlotTables = kSlotBytes >> 21; /* 16 L3 tables per 32 MiB slot */
constexpr UINT32 kTotalL3Tables = kSlots * kSlotTables; /* 64 L3 tables */
constexpr UINT32 kTablePages = 2U + kTotalL3Tables; /* Page 0 = L1, Page 1 = L2, Pages 2..65 = L3 */
constexpr UINTN kTableBytes = static_cast<UINTN>(kTablePages) * 4096U;
/* Normal non-cacheable (AttrIdx0 = 0x44), non-shareable, AF, EL1/EL0 RW (0x440). */
constexpr UINT64 kLeafAttrs = dagu_qcom::kLeafAf | dagu_qcom::kLeafApRwUnpriv;

/* Populate the contiguous 66-page (270,336-byte) DPU Stage-1 4K LPAE page table:
 *   Page 0 (L1, PA = rootPa):
 *     - l1[0] = Table -> Page 1 (rootPa + 4096) — real L2 table, NO self-loop cycle (D1-4 #1)
 *     - l1[2] = 1 GiB identity block covering 0x80000000..0xBFFFFFFF (UEFI scanout 0x9C000000)
 *     - l1[3] = 1 GiB identity block covering 0xC0000000..0xFFFFFFFF
 *     - l1[1], l1[4..511] = 0
 *   Page 1 (L2 = l1 + 512, PA = rootPa + 4096):
 *     - l2[128..191] = Table -> Pages 2..65 (4 x 32 MiB scanout slots at 0x10000000..0x17FFFFFF)
 *   Pages 2..65 (l1 + 1024..): zeroed L3 tables populated on demand by FillSlotL3().
 */
inline BOOL PopulateTables(UINT64 *tables, UINT64 rootPa)
{
  if (!tables || !rootPa || (rootPa & ~dagu_qcom::kPaMask) != 0ULL) return FALSE;
  const UINTN totalEntries = static_cast<UINTN>(kTablePages) * dagu_qcom::kEntriesPerTable;
  for (UINTN i = 0; i < totalEntries; ++i) tables[i] = 0ULL;

  UINT64 *l1 = tables;
  UINT64 *l2 = tables + dagu_qcom::kEntriesPerTable;

  l1[0] = dagu_qcom::MakeTableDesc(rootPa + dagu_qcom::kPageBytes);
  l1[2] = 0x80000000ULL | kLeafAttrs | dagu_qcom::kDescTypeBlock;
  l1[3] = 0xC0000000ULL | kLeafAttrs | dagu_qcom::kDescTypeBlock;

  const UINT32 windowL2Base = kWindow >> dagu_qcom::kBlockShift; /* 0x10000000 >> 21 == 128 */
  for (UINT32 t = 0; t < kTotalL3Tables; ++t) {
    l2[windowL2Base + t] =
        dagu_qcom::MakeTableDesc(rootPa + static_cast<UINT64>(2U + t) * dagu_qcom::kPageBytes);
  }
  return TRUE;
}

/* Populate slot (0..kSlots-1)'s L3 table span (16 tables = 8192 entries) and return the L3 base
 * pointer (or nullptr on invalid/unaligned inputs without modifying any entries). */
inline UINT64 *FillSlotL3(UINT64 *tables, UINT32 slot, const UINT64 *pages, UINT32 count)
{
  if (!tables || slot >= kSlots || count > kSlotBytes / 4096U) return nullptr;
  if (count > 0U && !pages) return nullptr;
  for (UINT32 i = 0; i < count; ++i) {
    if ((pages[i] & dagu_qcom::kPageMask) != 0ULL) return nullptr;
  }
  UINT64 *l3 = tables + 1024U + static_cast<UINTN>(slot) * kSlotTables * dagu_qcom::kEntriesPerTable;
  const UINT32 slotEntries = kSlotTables * dagu_qcom::kEntriesPerTable;
  for (UINT32 i = 0; i < slotEntries; ++i) {
    l3[i] = (i < count) ? dagu_qcom::MakePageLeafDesc(pages[i], dagu_qcom::kLeafDpuUnprivNc) : 0ULL;
  }
  return l3;
}

} /* namespace dagu_ufs_dpu */

struct UfsSmmuPlan {
  unsigned slot = 0xffffffffU, bank = 0, pages = 0;
  UINT32 smr = 0, s2cr = 0;
  bool reuse = false;
  const CHAR8 *error = nullptr;
};
// ARM IHI 0062D.c sections 1.6 and 3.7: VA64=0 still rejects inputs above
// 32 bits with SCTLR.M=0. With VA64=1 the bypass range is bounded by all
// three hardware widths, not TCR2.PASize (which only limits translation).
static inline unsigned ufsSmmuAddressBits(unsigned code)
{
  switch (code) {
    case 0: return 32; case 1: return 36; case 2: return 40;
    case 3: return 42; case 4: return 44; case 5: return 48;
    default: return 0;
  }
}
// One attempt with a given context bank (counted from the top). The caller falls back to lower banks when this one is held by another stream.
template <class Read>
static UfsSmmuPlan planUfsSmmuBank(UINT16 stream, UINT64 dma, UINT64 bytes, Read read, unsigned bankFromTop)
{
  UfsSmmuPlan p;
  UINT32 idr0 = read(0x20), idr2 = read(0x28);
  unsigned count = idr0 & 255;
  if (!(idr0 & (1U << 30)) || !(idr2 & (1U << 12))) {
    p.error = "SMMU AArch64 stage 1 unsupported"; return p;
  }
  for (unsigned shift = 0; shift <= 8; shift += 4) {
    unsigned bits = ufsSmmuAddressBits((idr2 >> shift) & 15);
    if (!bits || !bytes || dma >= (1ULL << bits) || bytes > (1ULL << bits) - dma) {
      p.error = "DMA exceeds SMMU address width"; return p;
    }
  }
  UINT32 idr1 = read(0x24);
  unsigned banks = idr1 & 255;
  p.pages = 1U << (((idr1 >> 28) & 7) + 1);
  if ((idr1 >> 31) || !count || p.pages > 128 || banks < 2 || banks > 128 ||
      (p.pages + banks) * 4096 > 0xd0000) {
    p.error = "unsupported SMMU geometry"; return p;
  }
  if (count > 128) count = 128; // Firmware's reliably accessible groups only.
  if (bankFromTop >= banks - 1) {p.error = "no free context bank"; return p;}
  p.bank = banks - 1 - bankFromTop;
  unsigned matches = 0;
  for (unsigned i = 0; i < count; ++i) {
    UINT32 smr = read(0x800 + 4 * i);
    if (!(smr & 0x80000000U)) {
      if (!p.reuse) p.slot = i;
      continue;
    }
    UINT32 s2cr = read(0xc00 + 4 * i);
    UINT32 mask = (smr >> 16) & 0x7fff;
    bool match = ((smr ^ stream) & 0xffff & ~mask) == 0;
    bool ourBank = ((s2cr >> 16) & 3) == 0 && (s2cr & 255) == p.bank;
    if (match) {
      ++matches;
      if (matches > 1 || mask || !ourBank) {
        p.slot = i; p.smr = smr; p.s2cr = s2cr;
        p.error = "conflicting UFS stream mapping"; return p;
      }
      p.reuse = true; p.slot = i;
    } else if (ourBank) {
      p.slot = i; p.smr = smr; p.s2cr = s2cr;
      p.error = "reserved context bank already used"; return p;
    }
  }
  UINT32 sctlr = read((p.pages + p.bank) * 4096);
  if ((sctlr & 1) || (p.reuse && (sctlr || read(0x1000 + 4 * p.bank) != 0x10000 ||
                                (read(0x1800 + 4 * p.bank) & ~1U)))) {
    p.error = "reserved context bank not bypass"; return p;
  }
  if (p.slot == 0xffffffffU) p.error = "no free stream-match group";
  return p;
}

// The UFS stream's context bank: the top bank first. A stream mapping left behind by an earlier run (or by another OS that used the SMMU before a
// warm reset) can still point another stream at that bank; rather than refuse to boot, the next banks down are tried, each held to the same checks
// (no other valid stream maps it, translation off). Any other refusal (a conflicting mapping of our own stream, no free group, unsupported geometry)
// is final and is reported as the first attempt saw it.
template <class Read>
static UfsSmmuPlan planUfsSmmu(UINT16 stream, UINT64 dma, UINT64 bytes, Read read)
{
  //
  // dagu: eight attempts were enough for a part with a handful of context banks. This
  // SoC reports 74 (IDR1 low byte), and the firmware keeps the top ones translating for
  // other masters, so eight consecutive busy banks told us nothing. Walk further down:
  // the same checks apply to every candidate.
  enum {kBankAttempts = 64};
  UfsSmmuPlan first = planUfsSmmuBank(stream, dma, bytes, read, 0);
  if (!first.error) return first;
  // "conflicting" is retried too: our own stream may already sit on a lower bank from an earlier run that had to fall back.
  auto retryable = [](const CHAR8 *e) {
    return !__builtin_strcmp(e, "reserved context bank already used") || !__builtin_strcmp(e, "reserved context bank not bypass") ||
           !__builtin_strcmp(e, "conflicting UFS stream mapping");
  };
  if (!retryable(first.error)) return first;
  for (unsigned attempt = 1; attempt < kBankAttempts; ++attempt) {
    UfsSmmuPlan next = planUfsSmmuBank(stream, dma, bytes, read, attempt);
    if (!next.error) return next;
    if (!retryable(next.error)) break;
  }
  return first;
}

// The caller must first quiesce the UFS queue. The planner refuses other
// streams sharing this bank and enabled translation; no live context is
// disabled here. Write callbacks must complete an MMIO barrier before return.
template <class Read, class Write>
static const CHAR8 *configureUfsSmmu(const UfsSmmuPlan &p, UINT16 stream, Read read, Write write)
{
  if (p.error) return p.error;
  unsigned cb = (p.pages + p.bank) * 4096;
  if (!p.reuse) write(cb, 0);
  if (read(cb) != 0) return "SMMU bypass disable readback";
  // Set VA64 before exposing a newly allocated stream. Repair an exclusive
  // existing 32-bit bypass too; do not silently reuse the faulty state.
  if (read(0x1800 + 4 * p.bank) != 1) write(0x1800 + 4 * p.bank, 1);
  if (!p.reuse) write(0x1000 + 4 * p.bank, 0x10000);
  if (read(0x1800 + 4 * p.bank) != 1 || read(0x1000 + 4 * p.bank) != 0x10000 || read(cb) != 0)
    return "SMMU VA64 bypass readback";
  if (!p.reuse) {
    write(0xc00 + 4 * p.slot, p.bank);
    if (read(0xc00 + 4 * p.slot) != p.bank) return "SMMU stream context readback";
    write(0x800 + 4 * p.slot, 0x80000000U | stream);
  }
  if (read(0x800 + 4 * p.slot) != (0x80000000U | stream) ||
      read(0xc00 + 4 * p.slot) != p.bank)
    return "SMMU stream mapping readback";
  return nullptr;
}

// The display's own stage 1, for a board whose boot loader left no stream match for it. On dagu
// the SoC's apps_smmu hands over with sCR0.USFCFG=0 and no SMR for 0x0820, so the display runs
// through the global bypass until this planner picks a free (stream-match slot, context bank)
// pair. A bank is a candidate only when no valid stream maps it, its translation is off and it is
// not the storage's own; the reserved bypass bank (banks - 1) never is. Nothing is written to a
// stream before the caller has filled that bank's table, so a refusal here costs no display time.
struct DpuSmmuPlan {
  unsigned slot = 0xffffffffU, bank = 0xffffffffU;
  const CHAR8 *error = nullptr;
};
template <class Read>
static DpuSmmuPlan planDpuSmmu(unsigned groups, unsigned banks, unsigned pages, unsigned storageBank, Read read)
{
  DpuSmmuPlan p;
  if (!groups || banks < 2 || pages > 128) {p.error = "unsupported SMMU geometry"; return p;}
  if (groups > 128) groups = 128;
  if (banks > 128) banks = 128;
  for (unsigned i = 0; i < groups; ++i) {
    if (!(read(0x800 + 4 * i) & 0x80000000U)) {p.slot = i; break;}
  }
  if (p.slot == 0xffffffffU) {p.error = "no free stream-match group"; return p;}
  for (unsigned down = 0; down + 1 < banks; ++down) {
    const unsigned bank = banks - 2 - down;
    if (bank == storageBank) continue;
    bool held = false;
    for (unsigned i = 0; i < groups && !held; ++i) {
      const UINT32 smr = read(0x800 + 4 * i);
      if (!(smr & 0x80000000U)) continue;
      const UINT32 s2cr = read(0xc00 + 4 * i);
      held = ((s2cr >> 16) & 3) == 0 && (s2cr & 255) == bank;
    }
    if (held) continue;
    if (read((pages + bank) * 4096) & 1) continue;
    p.bank = bank;
    return p;
  }
  p.error = "no free context bank";
  return p;
}

#endif /* DAGU_NATIVE_UFS_SMMU_TAKEOVER_H */

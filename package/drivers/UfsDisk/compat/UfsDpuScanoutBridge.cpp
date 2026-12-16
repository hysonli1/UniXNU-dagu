/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* package/UfsDisk/compat/UfsDpuScanoutBridge.cpp
 *
 * [Layer E] Display DPU Stage-1 SMMU scanout window, carried over from the verified
 * package/NativeUfs implementation (`dpuAttachScanout` + the stream survey in `hostBringUp`,
 * and SmmuTakeover.h's page-table helpers) so that `patches/dagu-display-scanout-kona.patch`
 * keeps working unchanged through `native_ufs_dpu_{smmu,state,check,live,map}`.
 *
 * Why the driver owns this: the display's pipe address registers are 32-bit and every kernel
 * allocation is above 4 GiB, so the compositor's surfaces can only reach the display through a
 * stage 1 window at a low IOVA. On dagu the boot loader hands over with sCR0.USFCFG=0 and no
 * stream-match entry for 0x0820 (unsec) / 0x0821 (sec), so the display runs on the global
 * bypass until this bridge attaches it. All SMMU writes go through
 * dagu_qcom::QcomAppsSmmu (the single authority for 0x15000000) - this file never touches the
 * SMMU registers itself except for read-only reporting through ReadReg32.
 *
 * The page table is one physically contiguous 66-page (270,336 B) allocation:
 *   Page 0 (L1):  l1[0] -> Page 1 (a real L2 table, no self-loop cycle)
 *                 l1[2], l1[3] = two 1 GiB identity blocks covering 0x80000000..0xffffffff, so
 *                 the boot loader's scanout at 0x9c000000 carries on unchanged
 *   Page 1 (L2):  l2[128..191] -> Pages 2..65, the 4 x 32 MiB L3 tables of the scanout window
 *   Pages 2..65:  L3 tables filled on demand by native_ufs_dpu_map()
 * Scanout window: 0x10000000, 4 slots of 32 MiB, Normal Non-Cacheable, EL1/EL0 RW.
 *
 * Gated on `dpu-scanout >= 2`. Every global is trivially zero- or constant-initialised.
 */
#include "types.h"

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>

#include "UfsDiskAbi.h"
#include "UfsEngineContract.h"
#include "UfsRegs.h"
#include "UfsController.h"
#include "soc/Qcom/smmu/QcomAppsSmmu.h"
#include "soc/Qcom/smmu/IoSmmuPgtable.h"
#include "debug/DebugUtil.h"

/* ============================================================================================
 * Exported state (include/UfsDiskAbi.h section 2)
 * ============================================================================================ */

/* [0] bit 31 read | stream-match groups | valid ones << 8 | context banks << 16, [1] sCR0,
 * [2] IDR0, [3] IDR1; for 0x0820 at [4] and 0x0821 at [13]: group | bank << 16 (all ones when
 * there is no match), SMR, S2CR, CBAR, CBA2R, SCTLR, TTBR0 low, TTBR0 high, TCR; [22] and [23]
 * the two banks' FSR. */
extern "C" volatile UINT32 native_ufs_dpu_smmu[24] = {};
/* bit 31 on with the bank in the low bits; 0xdead000n names the step that refused it
 * (1 planner/create failure, 2 no memory, 3 readback mismatch, 4 TLB sync timeout,
 * 5 the display's own fetches faulted with translation on). */
extern "C" volatile UINT32 native_ufs_dpu_state = 0;
/* TTBR0 low, TCR, FSR before and after the fault watch, FAR low/high, FSYNR0, microseconds
 * watched. */
extern "C" volatile UINT32 native_ufs_dpu_check[8] = {};

namespace dagu_ufsdisk {
namespace {

/* Display scanout window geometry (identical to SmmuTakeover.h's dagu_ufs_dpu constants). */
constexpr UINT32 kDpuWindow = 0x10000000U;
constexpr UINT32 kDpuSlots = 4U;
constexpr UINT32 kDpuSlotBytes = 32U << 20;
constexpr UINT32 kDpuSlotTables = kDpuSlotBytes >> dagu_qcom::kBlockShift; /* 16 L3 per slot */
constexpr UINT32 kDpuTotalL3Tables = kDpuSlots * kDpuSlotTables;            /* 64 */
constexpr UINT32 kDpuTablePages = 2U + kDpuTotalL3Tables;                   /* 66  */
constexpr UINTN kDpuTableBytes = static_cast<UINTN>(kDpuTablePages) * 4096U;
/* Normal non-cacheable (AttrIdx0 = 0x44 in MAIR0), non-shareable, AF, EL1/EL0 RW. */
constexpr UINT64 kDpuLeafAttrs = dagu_qcom::kLeafAf | dagu_qcom::kLeafApRwUnpriv;

constexpr UINT16 kDpuStreamUnsec = 0x0820U;
constexpr UINT16 kDpuStreamMask = 0x0402U; /* 0x0820/0x0821 pair, one write covers both */

/* Faults worth reporting: TF..UUT, SS, MULTI. */
constexpr UINT32 kDpuFaultMask = dagu_qcom::IoSmmuCbFormat::kFsrFaultMask;

UINT64 *gDpuTables;                             /* the 66-page table (L1 base)            */
IOBufferMemoryDescriptor *gDpuTableDma;         /* holds it                                */
dagu_qcom::QcomSmmuTranslateHandle gDpuDomain;  /* the display's context bank              */
IOLock *gDpuLock;                               /* serialises the TLB invalidations        */
UINT32 gDpuLiveCbOff;
BOOL gDpuInitAttempted;

/* ---------------------------------------------------------------- page tables ------------- */

/* Fill the non-cyclic 3-level stage 1 table described in the file header. */
BOOL populateTables(UINT64 *tables, UINT64 rootPa)
{
    if (!tables || rootPa == 0ULL || (rootPa & ~dagu_qcom::kPaMask) != 0ULL) return FALSE;
    const UINTN totalEntries = static_cast<UINTN>(kDpuTablePages) * dagu_qcom::kEntriesPerTable;
    for (UINTN i = 0; i < totalEntries; ++i) tables[i] = 0ULL;

    UINT64 *l1 = tables;
    UINT64 *l2 = tables + dagu_qcom::kEntriesPerTable;

    l1[0] = dagu_qcom::MakeTableDesc(rootPa + dagu_qcom::kPageBytes);
    /* Two 1 GiB identity blocks keep the boot loader's scanout at 0x9c000000 working while the
     * window below is brought up. */
    l1[2] = 0x80000000ULL | kDpuLeafAttrs | dagu_qcom::kDescTypeBlock;
    l1[3] = 0xC0000000ULL | kDpuLeafAttrs | dagu_qcom::kDescTypeBlock;

    const UINT32 windowL2Base = kDpuWindow >> dagu_qcom::kBlockShift; /* 0x10000000 >> 21 = 128 */
    for (UINT32 t = 0; t < kDpuTotalL3Tables; ++t) {
        l2[windowL2Base + t] =
            dagu_qcom::MakeTableDesc(rootPa + (2ULL + t) * dagu_qcom::kPageBytes);
    }
    return TRUE;
}

/* Point one 32 MiB slot at `count` 4 KiB pages and return its L3 base, or nullptr when the slot
 * or the page list does not qualify (nothing is modified then). */
UINT64 *fillSlotL3(UINT64 *tables, UINT32 slot, const UINT64 *pages, UINT32 count)
{
    if (!tables || slot >= kDpuSlots || count > kDpuSlotBytes / 4096U) return nullptr;
    if (count != 0U && pages == nullptr) return nullptr;
    for (UINT32 i = 0; i < count; ++i) {
        if ((pages[i] & dagu_qcom::kPageMask) != 0ULL) return nullptr;
    }
    UINT64 *l3 = tables + 1024U + static_cast<UINTN>(slot) * kDpuSlotTables * dagu_qcom::kEntriesPerTable;
    const UINT32 slotEntries = kDpuSlotTables * dagu_qcom::kEntriesPerTable;
    for (UINT32 i = 0; i < slotEntries; ++i) {
        l3[i] = (i < count) ? dagu_qcom::MakePageLeafDesc(pages[i], dagu_qcom::kLeafDpuUnprivNc) : 0ULL;
    }
    return l3;
}

UINT32 smmuRead(UINT32 offset)
{
    UINT32 value = 0;
    (VOID)dagu_qcom::QcomAppsSmmu::ReadReg32(offset, &value);
    return value;
}

/* The CPU writes these descriptors; the SMMU walks them. Clean+invalidate so no stale line can
 * be written back over a later update. */
VOID dpuClean(const VOID *start, UINTN length)
{
    hal::cacheCleanInvalidate(start, length);
}

BOOL buildTables(UINT64 *paOut)
{
    *paOut = 0;
    IOBufferMemoryDescriptor *tables = IOBufferMemoryDescriptor::inTaskWithOptions(
        kernel_task,
        static_cast<IOOptionBits>(kIODirectionInOut) |
            static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous) |
            static_cast<IOOptionBits>(kIOMemoryMapperNone),
        kDpuTableBytes, 4096);
    if (!tables) {
        LOG_ERROR(TAG_UFS, UFS_SMMU, "display table: no %lu bytes\n",
                  static_cast<unsigned long>(kDpuTableBytes));
        return FALSE;
    }
    UINT64 *l1 = static_cast<UINT64 *>(tables->getBytesNoCopy());
    IOByteCount contig = 0;
    UINT64 pa = tables->getPhysicalSegment(0, &contig, kIOMemoryMapperNone);
    if (!l1 || pa == 0ULL || contig < kDpuTableBytes || !populateTables(l1, pa)) {
        tables->release();
        return FALSE;
    }
    dpuClean(l1, kDpuTableBytes);
    gDpuTableDma = tables;
    gDpuTables = l1;
    *paOut = pa;
    return TRUE;
}

/* No check-translation here (IDR0 bit 26 ATOSNS is clear on this part), so watch the display's
 * own fetches for 50 ms (3 frames at the panel's 60 Hz) and report the first fault. */
UINT32 watchFaults(const dagu_qcom::QcomSmmuTranslateHandle &domain,
                   dagu_qcom::QcomSmmuFaultDiag *diagOut, UINT32 *usOut)
{
    dagu_qcom::QcomSmmuFaultDiag diag{};
    UINT32 us = 0;
    for (; us < 50000U; us += 500U) {
        if (dagu_qcom::QcomAppsSmmu::ReadFaultDiag(domain, &diag) != dagu_qcom::QcomSmmuStatus::Ok) {
            break;
        }
        if ((diag.cbFsr & kDpuFaultMask) != 0U) break;
        IODelay(500);
    }
    if (diagOut) *diagOut = diag;
    if (usOut) *usOut = us;
    return diag.cbFsr;
}

VOID releaseTables(VOID)
{
    if (gDpuTableDma) {
        gDpuTableDma->release();
        gDpuTableDma = nullptr;
    }
    gDpuTables = nullptr;
}

/* Survey what the boot loader left for the display streams (`dpu-scanout`): read-only, and it
 * must happen while the SMMU register set is still quiet, i.e. before anything else touches it. */
VOID surveyStreams(VOID)
{
    const UINT32 idr0 = smmuRead(dagu_qcom::kSmmuRegIdr0);
    const UINT32 idr1 = smmuRead(dagu_qcom::kSmmuRegIdr1);
    UINT32 groups = idr0 & 0xFFU;
    if (groups > 128U) groups = 128U;
    const UINT32 banks = idr1 & 0xFFU;
    const UINT32 pages = 1U << (((idr1 >> 28) & 7U) + 1U);
    native_ufs_dpu_smmu[1] = smmuRead(dagu_qcom::kSmmuRegScr0);
    native_ufs_dpu_smmu[2] = idr0;
    native_ufs_dpu_smmu[3] = idr1;
    for (UINT32 k = 0; k < 2U; ++k) native_ufs_dpu_smmu[4U + 9U * k] = 0xFFFFFFFFU;
    UINT32 valid = 0;
    for (UINT32 i = 0; i < groups; ++i) {
        const UINT32 smr = smmuRead(dagu_qcom::SmmuSmrOff(i));
        if ((smr & dagu_qcom::kSmmuSmrValid) == 0U) continue;
        ++valid;
        const UINT32 mask = (smr >> dagu_qcom::kSmmuSmrMaskShift) & dagu_qcom::kSmmuSmrSidMask;
        for (UINT32 k = 0; k < 2U; ++k) {
            volatile UINT32 *r = &native_ufs_dpu_smmu[4U + 9U * k];
            if (r[0] != 0xFFFFFFFFU ||
                ((smr ^ (0x0820U + k)) & 0x7FFFU & ~mask) != 0U) {
                continue;
            }
            const UINT32 s2cr = smmuRead(dagu_qcom::SmmuS2crOff(i));
            const UINT32 bank = s2cr & dagu_qcom::kSmmuS2crCbndxMask;
            r[0] = i | (bank << 16);
            r[1] = smr;
            r[2] = s2cr;
            if (((s2cr >> dagu_qcom::kSmmuS2crTypeShift) & dagu_qcom::kSmmuS2crTypeMask) ==
                    dagu_qcom::kSmmuS2crTypeTranslate &&
                bank < banks && (pages + banks) * 4096U <= dagu_qcom::kAppsSmmuSize) {
                const UINT32 cbOff = dagu_qcom::SmmuCbPageOff(pages, bank);
                r[3] = smmuRead(dagu_qcom::SmmuCbarOff(bank));
                r[4] = smmuRead(dagu_qcom::SmmuCba2rOff(bank));
                r[5] = smmuRead(cbOff + dagu_qcom::kSmmuCbSctlr);
                r[6] = smmuRead(cbOff + dagu_qcom::kSmmuCbTtbr0);
                r[7] = smmuRead(cbOff + dagu_qcom::kSmmuCbTtbr0 + 4U);
                r[8] = smmuRead(cbOff + dagu_qcom::kSmmuCbTtbcr);
                native_ufs_dpu_smmu[22U + k] = smmuRead(cbOff + dagu_qcom::kSmmuCbFsr);
            }
        }
    }
    native_ufs_dpu_smmu[0] = 0x80000000U | groups | (valid << 8) | (banks << 16);
}

/* Attach the display's stage 1 through QcomAppsSmmu:
 *   - warm boot with a non-translating bootloader bank (CBAR.TYPE=1, SCTLR.M=0): adopt it
 *     without touching SMR/S2CR/CBAR;
 *   - cold boot: allocate a free (stream-match slot, context bank) pair, program
 *     TTBCR2 = 0x00038011 (36-bit OAS, AS=1, SEP=7), TTBCR = 32 | (1<<23), MAIR0 = 0x44,
 *     CB_ACTLR = 0x103, SCTLR = 0x61 (M|CFRE|CFIE), verify the read-back and install
 *     S2CR/SMR last;
 *   - scanout safety: if ANY fault fires during the 50 ms watch, DestroyTranslateDomain pulls
 *     SMR first (one write falls the stream back to the global bypass). */
VOID attachScanout(VOID)
{
    UINT64 pa = 0;
    if (!gDpuLock) gDpuLock = IOLockAlloc();
    if (!buildTables(&pa) || !gDpuLock) {
        releaseTables();
        native_ufs_dpu_state = 0xdead0002U;
        LOG_ERROR(TAG_UFS, UFS_SMMU, "display smmu: no memory for the table/lock\n");
        return;
    }

    dagu_qcom::QcomSmmuGeometry geom{};
    (VOID)dagu_qcom::QcomAppsSmmu::GetGeometry(&geom);

    dagu_qcom::QcomSmmuTranslateReq req{};
    req.owner = dagu_qcom::QcomSmmuOwner::Dpu;
    req.streamId = kDpuStreamUnsec;
    req.streamMask = kDpuStreamMask;
    req.rootPa = pa;
    req.cbar = dagu_qcom::IoSmmuCbFormat::kCbarBypass;         /* 0x00010000 */
    req.cba2r = dagu_qcom::IoSmmuCbFormat::kCba2rVa64;         /* 0x00000001 */
    req.ttbcr2 = dagu_qcom::IoSmmuCbFormat::kTtbcr2Asid16Ps36; /* 0x00038011 */
    req.ttbcr = 32U | (1U << 23);                              /* T0SZ=32, 4 KiB, EPD1=1 */
    req.mair0 = 0x44U;                                         /* Attr0: Normal Non-Cacheable */
    req.writeActlr = TRUE;
    req.actlr = dagu_qcom::kSmmuCbActlrQcomDefault;            /* 0x103, fdt qcom,actlr */
    req.sctlr = 1U | (1U << 5) | (1U << 6);                    /* M | CFRE | CFIE (fault stops) */
    req.s2crShcfg = dagu_qcom::kSmmuS2crShcfgDefault;
    req.adoptExistingIfNonTranslating = TRUE;

    dagu_qcom::QcomSmmuTranslateHandle domain{};
    const dagu_qcom::QcomSmmuStatus status = dagu_qcom::QcomAppsSmmu::CreateTranslateDomain(req, &domain);
    if (domain.bank < geom.numCb) {
        gDpuLiveCbOff = dagu_qcom::SmmuCbPageOff(geom.pages, domain.bank);
    }
    if (status != dagu_qcom::QcomSmmuStatus::Ok) {
        releaseTables();
        UINT32 code = 0xdead0001U;
        if (status == dagu_qcom::QcomSmmuStatus::ReadbackMismatch) {
            code = 0xdead0003U;
        } else if (status == dagu_qcom::QcomSmmuStatus::TlbSyncTimeout) {
            code = 0xdead0004U;
        }
        native_ufs_dpu_state = code;
        LOG_ERROR(TAG_UFS, UFS_SMMU,
                  "display smmu: %s stage=%u reg=%u wrote=%08x read=%08x slot=%u bank=%u\n",
                  dagu_qcom::QcomSmmuStatusName(status), static_cast<UINT32>(domain.failStage),
                  static_cast<UINT32>(domain.failReg), domain.wroteVal, domain.readVal, domain.slot,
                  domain.bank);
        return;
    }

    gDpuDomain = domain;
    gDpuLiveCbOff = gDpuDomain.cbPageOff;

    volatile UINT32 *c = native_ufs_dpu_check;
    c[0] = smmuRead(gDpuDomain.cbPageOff + dagu_qcom::kSmmuCbTtbr0);
    c[1] = smmuRead(gDpuDomain.cbPageOff + dagu_qcom::kSmmuCbTtbcr);
    c[2] = smmuRead(gDpuDomain.cbPageOff + dagu_qcom::kSmmuCbFsr);

    volatile UINT32 *r = &native_ufs_dpu_smmu[4];
    r[0] = gDpuDomain.slot | (gDpuDomain.bank << 16);
    r[1] = gDpuDomain.smr;
    r[2] = gDpuDomain.s2cr;
    r[3] = smmuRead(dagu_qcom::SmmuCbarOff(gDpuDomain.bank));
    r[4] = smmuRead(dagu_qcom::SmmuCba2rOff(gDpuDomain.bank));
    r[5] = smmuRead(gDpuDomain.cbPageOff + dagu_qcom::kSmmuCbSctlr);
    r[6] = smmuRead(gDpuDomain.cbPageOff + dagu_qcom::kSmmuCbTtbr0);
    r[7] = smmuRead(gDpuDomain.cbPageOff + dagu_qcom::kSmmuCbTtbr0 + 4U);
    r[8] = smmuRead(gDpuDomain.cbPageOff + dagu_qcom::kSmmuCbTtbcr);

    dagu_qcom::QcomSmmuFaultDiag diag{};
    UINT32 us = 0;
    const UINT32 fsr = watchFaults(gDpuDomain, &diag, &us);
    c[3] = fsr;
    c[7] = us;
    native_ufs_dpu_smmu[22] = fsr;
    if ((fsr & kDpuFaultMask) != 0U) {
        c[4] = static_cast<UINT32>(diag.cbFar);
        c[5] = static_cast<UINT32>(diag.cbFar >> 32);
        c[6] = diag.cbFsynr0;
        const UINT32 failSlot = gDpuDomain.slot;
        const UINT32 failBank = gDpuDomain.bank;
        (VOID)dagu_qcom::QcomAppsSmmu::DestroyTranslateDomain(&gDpuDomain);
        releaseTables();
        native_ufs_dpu_state = 0xdead0005U;
        LOG_ERROR(TAG_UFS, UFS_SMMU,
                  "display smmu: fetches faulted at once slot=%u bank=%u fsr=%08x far=%08x%08x "
                  "fsynr0=%08x; stream match removed\n",
                  failSlot, failBank, fsr, c[5], c[4], c[6]);
        return;
    }
    native_ufs_dpu_state = 0x80000000U | gDpuDomain.bank;
    LOG_INFO(TAG_UFS, UFS_SMMU,
             "display smmu ready state=%08x slot=%u bank=%u smr=%08x s2cr=%08x cbar=%08x "
             "cba2r=%08x sctlr=%08x actlr=%08x fsr=%08x adopted=%u\n",
             static_cast<UINT32>(native_ufs_dpu_state), gDpuDomain.slot, gDpuDomain.bank, r[1],
             r[2], r[3], r[4], r[5], gDpuDomain.actlrReadback, fsr,
             gDpuDomain.adoptedExisting ? 1U : 0U);
}

} /* namespace */
} /* namespace dagu_ufsdisk */

/* ============================================================================================
 * Public bridge surface (include/UfsDiskAbi.h section 2 + Layer E)
 * ============================================================================================ */

using namespace dagu_ufsdisk;

/* Called by the storage bootstrap after halBringUp() succeeded. Idempotent; a no-op unless
 * `dpu-scanout >= 2`. */
VOID dagu_ufsdisk::compatInitDpuScanout(VOID)
{
    if (dagu_ufsdisk::gDpuInitAttempted) return;
    UINT32 scanout = 0;
    PE_parse_boot_argn("dpu-scanout", &scanout, sizeof(scanout));
    if (scanout < 2U) return;
    dagu_ufsdisk::gDpuInitAttempted = TRUE;
    if (!dagu_ufsdisk::halIsReady()) {
        LOG_WARN(TAG_UFS, UFS_SMMU, "dpu-scanout=%u but the transport is not up\n", scanout);
        return;
    }
    if (dagu_qcom::QcomAppsSmmu::Adopt() != dagu_qcom::QcomSmmuStatus::Ok) {
        native_ufs_dpu_state = 0xdead0001U;
        LOG_ERROR(TAG_UFS, UFS_SMMU, "dpu-scanout: apps-smmu adopt failed\n");
        return;
    }
    dagu_ufsdisk::surveyStreams();
    dagu_ufsdisk::attachScanout();
}

/* The display bank's SCTLR (reg 0) or FSR (reg 1) now; all ones before the bank was touched. */
extern "C" UINT32 native_ufs_dpu_live(unsigned reg)
{
    if (dagu_ufsdisk::gDpuLiveCbOff == 0U) return 0xFFFFFFFFU;
    UINT32 value = 0xFFFFFFFFU;
    const UINT32 regOff = reg != 0U ? dagu_qcom::kSmmuCbFsr : dagu_qcom::kSmmuCbSctlr;
    return dagu_qcom::QcomAppsSmmu::ReadReg32(dagu_ufsdisk::gDpuLiveCbOff + regOff, &value) ==
                   dagu_qcom::QcomSmmuStatus::Ok
               ? value
               : 0xFFFFFFFFU;
}

/* Point slot (0..3) of the display's window at `count` 4 KiB pages and return the slot's address
 * for the display, 0 when translation is off or the pages do not fit. The caller keeps the
 * display from fetching out of the slot while it changes. */
extern "C" UINT32 native_ufs_dpu_map(unsigned slot, const UINT64 *pages, unsigned count)
{
    if (dagu_ufsdisk::gDpuTables == nullptr || !dagu_ufsdisk::gDpuDomain.active ||
        dagu_ufsdisk::gDpuLock == nullptr) {
        return 0;
    }
    UINT64 *l3 = dagu_ufsdisk::fillSlotL3(dagu_ufsdisk::gDpuTables, slot, pages, count);
    if (!l3) return 0;
    dagu_ufsdisk::dpuClean(l3, dagu_ufsdisk::kDpuSlotTables * 4096U);
    IOLockLock(dagu_ufsdisk::gDpuLock);
    const BOOL synced =
        dagu_qcom::QcomAppsSmmu::InvalidateDomainTlb(dagu_ufsdisk::gDpuDomain) ==
        dagu_qcom::QcomSmmuStatus::Ok;
    IOLockUnlock(dagu_ufsdisk::gDpuLock);
    return synced ? dagu_ufsdisk::kDpuWindow + slot * dagu_ufsdisk::kDpuSlotBytes : 0U;
}

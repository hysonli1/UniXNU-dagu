// SPDX-License-Identifier: BSD-2-Clause-Patent
// dagu QCA6390 Wi-Fi Phase B: the hardware half.
//
// The decision half (CRC8 slot, capability decode, bank selection, SMR/S2CR encoding, page-table
// arithmetic, BAR0 sizing, MHI/BHI judgement, formatter) is DaguWifiPhaseB.h. This file is the
// order things happen in, and the order is the safety property.
//
//   1. gate       Phase A's *record* must say "stage DONE, no error, link up, ep 0x110117CB".
//                 Nothing is mapped or written before that check passes.
//   2. map        TLMM (rollback only), PARF, DBI, iATU, config space (apps-SMMU is mapped and
//                 owned exclusively by package/_Qcom/smmu/QcomAppsSmmu).
//   3. SMMU read  QcomAppsSmmu::Adopt() + read-only geometry/SMR/CB scan for bank-scan diagnostics.
//                 CLIENTPD must be clear (the SMMU is serving UFS); CACHE_LOCK is cleared atomically
//                 by QcomAppsSmmu when installing the domain.
//   4. hash       PARF BDF->SID for BDF 0x0100 (CRC8 index 0x15), value 0x01000100. The table is
//                 per-RC scratch SRAM that nothing clears at power-on, so the order is the
//                 reference order: read slot 0x15 for the record, zero all 256 slots, clear the
//                 PARF_BDF_TO_SID_CFG bypass bit, write ours, read it back. Merging into whatever a
//                 previous boot stage left behind is *not* an option -- that was berr=-24.
//   5. tables     B-2 only: one contiguous pool, one identity map for the DMA arena, cleaned to the
//                 point of coherency before the walker can see it.
//   6. context &  Delegated to QcomAppsSmmu::CreateTranslateDomain() (B-2) / AttachBypass() (B-1):
//   7. route      CBAR/CBA2R/TTBCR2/TTBCR/TTBR0/TTBR1/MAIR/FSR/SCTLR, post-enable ACTLR.CPRE clear
//                 (MMU-500 errata 841119/826419), pre/post readback validation, localized per-bank
//                 TLBI+TLBSYNC (never global GR0_TLBIALLNSNH), S2CR-before-SMR route install, and
//                 atomic rollback on failure. If the SMR write does not stick, the PCIe TBU is
//                 halted, the QcomAppsSmmu call retried, and the TBU released unconditionally.
//   8. bar        size probe, BAR0 = 0x61000004, MEM_SPACE only (BUS_MASTER stays clear until
//                 Phase C), iATU region 1, DBI MEM_BASE_LIMIT.
//   9. mhi        map BAR0 and read REGLEN first, then the rest; everything is judged by a pure
//                 function and nothing is written.
//  10. msi        capability walk: MSI -> the arena's last 4 KiB with 4 vectors, PCIe cap -> ASPM
//                 off. The sink is inside the identity map (a DMA target outside it would be the
//                 one write that faults once Phase C sets BUS_MASTER) and, when the capability
//                 cannot name it -- this part's MSI is 32-bit -- the capability is left disabled and
//                 the run reports `msi=poll`, which is what C-1 needs anyway.
//                 The GIC is not touched at all.
//
// Failure handling is phase-b-design.md §8.1, in that exact order: unroute, unbar, unatu, unpin
// (PERST# low, WLAN_EN low), release the allocations, unmap. Routing is torn down *before* the
// endpoint is put back into reset: the other order would leave it able to master for the width of
// a PERST# pulse with no stage-1 context behind it.
//
// Nothing here sets BUS_MASTER, writes sCR0, touches the SMMU command queue, or rewrites an SMR/
// S2CR/CBAR that another function owns. Those are the design's hard red lines, not preferences: an
// unmapped stream aborts the bus and resets the machine in ~20 s.
//
// The BDF->SID table is the one structure that *is* rewritten wholesale, and that is the reference
// behaviour rather than a deviation: pci-msm.c:4851-4861 zeroes all 256 slots on every config_sid
// and J716fWcnProbe.cpp:1413-1418 does the same from the boot loader on the same SoC+EP pair. It
// cannot reach another bus: the table lives in PCIe0's own PARF at 0x01C02000 and indexes only the
// requester IDs of this RC -- and the RC's own entry would encode to 0x00000000, i.e. nothing.
#include "DaguWifiPhaseB.h"

#include "_Qcom/smmu/QcomAppsSmmu.h"

#if !defined(DAGU_WIFI_HOSTED)

#include "DebugUtil/DebugUtil.h"

// Physical-contiguous DMA memory. `inTaskWithPhysicalMask` is the one allocator that takes an
// address *bound* as well as a contiguity requirement, which is exactly what the identity map and
// the MSI address need -- see kernelAllocDma() at the bottom of this file.
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>

// Free functions the kernel exports; declared here so this TU needs no pexpert/IOKit family header
// (DaguWifiPhaseA.cpp does the same for the same two).
extern "C" {
VOID IODelay(UINT32 microseconds);
VOID IOSleep(UINT32 milliseconds);
}

// XNU pmap symbols. phystokv() is the kernel's linear alias of the DRAM window
// [gPhysBase, gPhysBase + gPhysSize); outside it there is no alias and phystokv panics, so
// kernelFlush() tests the range before asking. The same three declarations, for the same reason, are
// in package/Audio/hal/DaguAudioService.cpp:75-82 and package/Adreno650/service/A650BoArena.cpp:16-17.
extern "C" UINTN phystokv(UINT64 pa);
extern "C" UINT64 gPhysBase;
extern "C" UINT64 gPhysSize;

#endif /* !DAGU_WIFI_HOSTED */

namespace {

// ---------------------------------------------------------------------------------------------
// Register access. Every helper tolerates a null base: an unmapped window reads as 0 and drops
// writes, so a half-mapped run reports a clean failure instead of faulting.

inline UINT32 regRead(const DaguWifiHal *hal, volatile UINT32 *base, UINT32 offset)
{
    return (base == nullptr) ? 0u : hal->read32(hal->ctx, base, offset);
}

inline VOID regWrite(const DaguWifiHal *hal, volatile UINT32 *base, UINT32 offset, UINT32 value)
{
    if (base != nullptr) {
        hal->write32(hal->ctx, base, offset, value);
    }
}

#if defined(DAGU_WIFI_HOSTED)
// Host-test bridge: bind QcomAppsSmmu's injectable MMIO backend to the test's fake DaguWifiHal
// SMMU window for the duration of one daguWifiPhaseBRun() call, and reset it on every exit.
struct HostSmmuIoCtx {
    const DaguWifiHal *hal;
    volatile UINT32   *base;
};

UINT32 hostSmmuRd32(VOID *ctx, UINT32 offset)
{
    const HostSmmuIoCtx *io = static_cast<const HostSmmuIoCtx *>(ctx);
    return regRead(io->hal, io->base, offset);
}

VOID hostSmmuWr32(VOID *ctx, UINT32 offset, UINT32 value)
{
    const HostSmmuIoCtx *io = static_cast<const HostSmmuIoCtx *>(ctx);
    regWrite(io->hal, io->base, offset, value);
}

struct HostSmmuIoGuard {
    HostSmmuIoCtx ioCtx;
    BOOL          bound;

    HostSmmuIoGuard() : bound(false)
    {
        ioCtx.hal = nullptr;
        ioCtx.base = nullptr;
    }

    BOOL bind(const DaguWifiHal *hal, volatile UINT32 *base)
    {
        dagu_qcom::QcomAppsSmmu::ResetForTest();
        ioCtx.hal = hal;
        ioCtx.base = base;
        dagu_qcom::QcomAppsSmmuIo io{};
        io.ctx = &ioCtx;
        io.rd32 = hostSmmuRd32;
        io.wr32 = hostSmmuWr32;
        if (dagu_qcom::QcomAppsSmmu::BindHostIo(&io) != dagu_qcom::QcomSmmuStatus::Ok) {
            return false;
        }
        bound = true;
        return true;
    }

    VOID release()
    {
        if (bound) {
            dagu_qcom::QcomAppsSmmu::ResetForTest();
            bound = false;
        }
    }

    ~HostSmmuIoGuard() { release(); }
};
#endif /* DAGU_WIFI_HOSTED */

// ---------------------------------------------------------------------------------------------
// Mappings. One flag and one base pointer per window; every window is unmapped on every exit.

struct BWindows {
    volatile UINT32 *va[DAGU_WIFI_WIN_COUNT];
    BOOL             mapped[DAGU_WIFI_WIN_COUNT];
    // Kernel builds keep the IOMemoryMap object that owns the mapping here (the map is the
    // lifetime token); the host model leaves it null. VOID* so this header-free struct never has
    // to mention IOKit.
    VOID            *token[DAGU_WIFI_WIN_COUNT];
};

VOID windowsClear(BWindows *w)
{
    for (UINT32 i = 0u; i < DAGU_WIFI_WIN_COUNT; i++) {
        w->va[i] = nullptr;
        w->mapped[i] = false;
        w->token[i] = nullptr;
    }
}
BOOL mapWindow(const DaguWifiHal *hal, BWindows *w, UINT32 window, UINT64 phys, UINT32 size,
               BOOL writeCombine)
{
    volatile UINT32 *va = nullptr;
    BOOL ok;

    if (window >= DAGU_WIFI_WIN_COUNT) {
        return false;
    }
    ok = (writeCombine && (hal->mapWc != nullptr))
             ? hal->mapWc(hal->ctx, window, phys, size, &va)
             : hal->map(hal->ctx, window, phys, size, &va);
    if (!ok || (va == nullptr)) {
        return false;
    }
    w->va[window] = va;
    w->mapped[window] = true;
    return true;
}

VOID unmapAll(const DaguWifiHal *hal, BWindows *w)
{
    for (UINT32 i = 0u; i < DAGU_WIFI_WIN_COUNT; i++) {
        if (w->mapped[i]) {
            hal->unmap(hal->ctx, i);
            w->mapped[i] = false;
            w->va[i] = nullptr;
        }
    }
}

// ---------------------------------------------------------------------------------------------
// Small helpers used by the sequence.

BOOL zeroWords(volatile UINT32 *base, UINT32 bytes)
{
    if ((base == nullptr) || ((bytes & 0x3u) != 0u)) {
        return false;
    }
    for (UINT32 i = 0u; i < (bytes / 4u); i++) {
        base[i] = 0u;
    }
    return true;
}

BOOL pollBitSet(const DaguWifiHal *hal, volatile UINT32 *base, UINT32 offset, UINT32 bit,
                UINT32 polls)
{
    for (UINT32 i = 0u; i < polls; i++) {
        if ((regRead(hal, base, offset) & bit) != 0u) {
            return true;
        }
        hal->sleepMs(hal->ctx, DAGU_WIFI_TBU_POLL_MS);
    }
    return (regRead(hal, base, offset) & bit) != 0u;
}

// ---------------------------------------------------------------------------------------------
// Context-bank image access. One sweep, in the order the sequence writes the registers, shared by
// the two comparisons and by the `bctx` diagnostic -- a line that re-read a register could report a
// value the failing check never saw, which is exactly the confusion `bstg=5 berr=-28` arrived in.
// All Apps SMMU reads go exclusively through the single-authority QcomAppsSmmu controller.

VOID readCbImageFromSmmu(UINT32 cbBaseOff, UINT32 bank, DaguWifiCbImage *img)
{
    const UINT32 cb = cbBaseOff + bank * (UINT32)dagu_qcom::kPageBytes;
    dagu_qcom::QcomSmmuCbInfo cbInfo{};

    (VOID)dagu_qcom::QcomAppsSmmu::ReadCbInfo(bank, &cbInfo);
    img->cba2r = cbInfo.cba2r;
    img->cbar = cbInfo.cbar;
    img->ttbcr2 = 0u;
    img->ttbcr = 0u;
    img->ttbr0 = cbInfo.ttbr0;
    img->mair0 = 0u;
    img->mair1 = 0u;
    img->sctlr = cbInfo.sctlr;
    (VOID)dagu_qcom::QcomAppsSmmu::ReadReg32(cb + dagu_qcom::kSmmuCbTtbcr2, &img->ttbcr2);
    (VOID)dagu_qcom::QcomAppsSmmu::ReadReg32(cb + dagu_qcom::kSmmuCbTtbcr, &img->ttbcr);
    (VOID)dagu_qcom::QcomAppsSmmu::ReadReg32(cb + dagu_qcom::kSmmuCbMair0, &img->mair0);
    (VOID)dagu_qcom::QcomAppsSmmu::ReadReg32(cb + dagu_qcom::kSmmuCbMair1, &img->mair1);
}

UINT32 mapQcomCbRegToWifi(dagu_qcom::QcomSmmuCbReg reg)
{
    switch (reg) {
    case dagu_qcom::QcomSmmuCbReg::Cba2r:  return DAGU_WIFI_CB_REG_CBA2R;
    case dagu_qcom::QcomSmmuCbReg::Cbar:   return DAGU_WIFI_CB_REG_CBAR;
    case dagu_qcom::QcomSmmuCbReg::Ttbcr2: return DAGU_WIFI_CB_REG_TTBCR2;
    case dagu_qcom::QcomSmmuCbReg::Ttbcr:  return DAGU_WIFI_CB_REG_TTBCR;
    case dagu_qcom::QcomSmmuCbReg::Ttbr0:  return DAGU_WIFI_CB_REG_TTBR0;
    case dagu_qcom::QcomSmmuCbReg::Mair0:  return DAGU_WIFI_CB_REG_MAIR0;
    case dagu_qcom::QcomSmmuCbReg::Sctlr:  return DAGU_WIFI_CB_REG_SCTLR;
    default:                               return DAGU_WIFI_CB_REG_NONE;
    }
}

// Publish a sweep on the record. The single-register fields the summary line and the console already
// carry stay in step with it: cbCbar/cbSctlr/cbTtbcr/cbTtbr0Lo/Hi are the same reads, just named for
// their old callers.
VOID recordCbImage(DaguWifiPhaseBResult *out, const DaguWifiCbImage *img, UINT32 tolerated)
{
    out->ctxRecorded = true;
    out->ctxTolerated = tolerated;
    out->ctxCbar = img->cbar;
    out->ctxCba2r = img->cba2r;
    out->ctxTtbcr2 = img->ttbcr2;
    out->ctxTtbcr = img->ttbcr;
    out->ctxTtbr0 = img->ttbr0;
    out->ctxMair0 = img->mair0;
    out->ctxMair1 = img->mair1;
    out->ctxSctlr = img->sctlr;
    out->cbCbar = img->cbar;
    out->cbSctlr = img->sctlr;
    out->cbTtbcr = img->ttbcr;
    out->cbTtbr0Lo = (UINT32)(img->ttbr0 & 0xFFFFFFFFu);
    out->cbTtbr0Hi = (UINT32)(img->ttbr0 >> 32);
}
// ---------------------------------------------------------------------------------------------
// Pins. Only used on the rollback path (the endpoint must go back into reset if Phase B gives up),
// but the plan table is the board header's, so the console and the board agree on the wiring.

const DaguWifiPinPlan *findPin(UINT32 gpio)
{
    for (UINT32 i = 0u; i < DAGU_WIFI_PIN_COUNT; i++) {
        if (kDaguWifiPins[i].gpio == gpio) {
            return &kDaguWifiPins[i];
        }
    }
    return nullptr;
}

BOOL drivePin(const DaguWifiHal *hal, BWindows *w, UINT32 gpio, INT32 level)
{
    volatile UINT32 *tlmm = w->va[DAGU_WIFI_WIN_TLMM];
    const DaguWifiPinPlan *pin = findPin(gpio);
    const UINT32 base = gpio * DAGU_WIFI_TLMM_GPIO_STRIDE;
    const UINT32 outValue = (level > 0) ? 2u : 0u;

    if ((pin == nullptr) || !w->mapped[DAGU_WIFI_WIN_TLMM] || (tlmm == nullptr)) {
        return false;
    }
    if (level >= 0) {
        regWrite(hal, tlmm, base + DAGU_WIFI_TLMM_REG_IO, outValue);
    }
    regWrite(hal, tlmm, base + DAGU_WIFI_TLMM_REG_CTL, pin->ctl);
    if (level >= 0) {
        regWrite(hal, tlmm, base + DAGU_WIFI_TLMM_REG_IO, outValue);
    }
    return true;
}

// PERST# low, then WLAN_EN low: the same two writes Phase A's failure path makes.
VOID holdEndpointInReset(const DaguWifiHal *hal, BWindows *w)
{
    if (!w->mapped[DAGU_WIFI_WIN_TLMM]) {
        return;
    }
    (VOID)drivePin(hal, w, DAGU_WIFI_GPIO_PCIE0_PERST, DAGU_WIFI_PIN_LEVEL_LOW);
    hal->sleepMs(hal->ctx, 1u);
    (VOID)drivePin(hal, w, DAGU_WIFI_GPIO_WLAN_EN, DAGU_WIFI_PIN_LEVEL_LOW);
}

// ---------------------------------------------------------------------------------------------
// Stage-1 page tables: a fixed input window translated to arbitrary physical memory.
//
// T0SZ=32 => L1 index bits[31:30] (1 GiB per entry), L2 [29:21] (2 MiB), L3 [20:12] (4 KiB), so the
// two geometries differ only in how many L1 entries exist (4 vs 64); the L2/L3 arithmetic and the
// table shape are identical, which is why one builder serves both.
//
// The *input* side is now a parameter (`vaBase`) rather than the segment's own physical address. With
// vaBase == segPa[0] the result is the identity map the first attempts built; with
// vaBase == DAGU_WIFI_IOVA_BASE it is an ordinary stage-1 translation, which is what B-2 installs:
// the firmware is handed 32-bit addresses and the SMMU turns them into 64-bit physical ones. Segment
// s occupies VA [vaBase + s*segBytes, ...) in *both* shapes, which is exactly the arena byte offset
// Phase C's plan already uses, so nothing downstream has to learn a second layout.
//
// The tables are *page-granular on purpose*. The walker reaches each table through a 32-bit physical
// base, so nothing requires two tables to be neighbours -- and on a booted 6 GiB machine "one
// contiguous block of 49 pages" is precisely the kind of ask that comes back empty. Each pool page is
// therefore its own 4 KiB allocation, the one size the buddy allocator can always serve, and a page
// list replaces pointer arithmetic into "the pool".
//
// Budget: root (1) + one L2 per distinct 1 GiB window (<= segs) + one L3 per distinct 2 MiB window
// (a 512 KiB segment can straddle a 2 MiB boundary, so <= 2 per segment). With the arena's segment
// cap that is DAGU_WIFI_PT_POOL_TABLES = 1 + 3 * DAGU_WIFI_ARENA_SEG_COUNT pages, and the two bounds
// below are written from the same macros so they cannot drift.
struct PtPool {
    volatile UINT32 *page[DAGU_WIFI_PT_POOL_TABLES];   // 4 KiB table i (word-indexed: 1024 words)
    UINT64           pa[DAGU_WIFI_PT_POOL_TABLES];     // its physical base (descriptor material)
    UINT32           count;                            // pages owned: 0..POOL_TABLES
};

// `t0sz` selects the geometry; `segs`/`segBytes` describe the arena as a list of physically
// contiguous pieces (one piece for the contiguous 8 MiB block, 16 for the segmented fallback). Every
// page of every piece gets its own 4 KiB leaf, so the pieces never have to be adjacent: a leaf is
// `pa | 0xE43` (DAGU_WIFI_PT_LEAF_BITS, AP[1]=1) whatever its neighbours are, and the piece's
// *virtual* placement is decided by the index alone (`vaBase + s * segBytes`).
BOOL buildStage1Tables(PtPool &pool, const UINT64 *segPa, UINT32 segs, UINT32 segBytes,
                       UINT64 vaBase, UINT32 t0sz)
{
    const UINT32 none = 0xFFFFFFFFu;
    const UINT32 l1Entries = daguWifiPtL1EntriesForT0sz(t0sz);
    // l2Table is indexed by the L1 index itself, so it has one slot per root entry of the *wider*
    // geometry (64); only `l1Entries` of those are ever touched.
    UINT32 l2Table[DAGU_WIFI_PT_L1_ENTRIES_36B];
    UINT32 l3Table[2u * DAGU_WIFI_ARENA_SEG_COUNT];
    UINT32 l3Key[2u * DAGU_WIFI_ARENA_SEG_COUNT];
    UINT32 l3Count = 0u;
    UINT32 nextTable = 1u;   // table 0 is the root (L1)

    // Two independent questions, both refused *before* a descriptor is written:
    //   * the input side -- does the whole VA window fit the geometry (T0SZ=32 => 4 GiB)?
    //   * the output side -- is every leaf's physical address inside the SMMU's 36-bit OAS?
    // A leaf outside the OAS is a fault the walker reports long after this returns, so it is checked
    // here rather than left to the hardware.
    if ((pool.count == 0u) || (pool.count > DAGU_WIFI_PT_POOL_TABLES) ||
        (segPa == nullptr) || (segs == 0u) || (segs > DAGU_WIFI_ARENA_SEG_COUNT) ||
        (segBytes == 0u) || (t0sz == 0u) ||
        (daguWifiPtT0szForWindow(vaBase, (UINT64)segs * (UINT64)segBytes) != t0sz) ||
        (l1Entries > DAGU_WIFI_PT_L1_ENTRIES_36B)) {
        return false;
    }
    for (UINT32 s = 0u; s < segs; s++) {
        if (!daguWifiPtRangeOk(segPa[s], segBytes, nullptr)) {
            return false;
        }
    }
    for (UINT32 i = 0u; i < pool.count; i++) {
        if ((pool.page[i] == nullptr) || !zeroWords(pool.page[i], DAGU_WIFI_PT_PAGE_BYTES)) {
            return false;
        }
    }
    for (UINT32 i = 0u; i < l1Entries; i++) {
        l2Table[i] = none;
    }
    for (UINT32 i = 0u; i < ARRAY_SIZE(l3Table); i++) {
        l3Table[i] = none;
        l3Key[i] = none;
    }

    for (UINT32 s = 0u; s < segs; s++) {
        const UINT64 end = segPa[s] + (UINT64)segBytes;
        const UINT64 vaBaseSeg = vaBase + (UINT64)s * (UINT64)segBytes;
        UINT64 va = vaBaseSeg;

        for (UINT64 pa = segPa[s]; pa < end; pa += DAGU_WIFI_PT_PAGE_BYTES, va += DAGU_WIFI_PT_PAGE_BYTES) {
            const UINT32 l1 = dagu_qcom::L1Index(va) & DAGU_WIFI_PT_L1_INDEX_MASK;
            const UINT32 l2 = dagu_qcom::L2Index(va);
            const UINT32 l3 = dagu_qcom::L3Index(va);

            if (l2Table[l1] == none) {
                if (nextTable >= pool.count) {
                    return false;
                }
                l2Table[l1] = nextTable++;
                const UINT64 desc = dagu_qcom::MakeTableDesc(pool.pa[l2Table[l1]]);
                pool.page[0][l1 * 2u] = (UINT32)(desc & 0xFFFFFFFFu);
                pool.page[0][l1 * 2u + 1u] = (UINT32)(desc >> 32);
            }

            const UINT32 key = l1 * DAGU_WIFI_PT_L2_ENTRIES + l2;
            UINT32 l3Index = none;
            for (UINT32 i = 0u; i < l3Count; i++) {
                if (l3Key[i] == key) {
                    l3Index = l3Table[i];
                    break;
                }
            }
            if (l3Index == none) {
                if ((l3Count >= ARRAY_SIZE(l3Table)) || (nextTable >= pool.count)) {
                    return false;
                }
                l3Index = nextTable++;
                l3Key[l3Count] = key;
                l3Table[l3Count] = l3Index;
                l3Count++;

                const UINT64 desc = dagu_qcom::MakeTableDesc(pool.pa[l3Index]);
                pool.page[l2Table[l1]][l2 * 2u] = (UINT32)(desc & 0xFFFFFFFFu);
                pool.page[l2Table[l1]][l2 * 2u + 1u] = (UINT32)(desc >> 32);
            }

            const UINT64 leaf = dagu_qcom::MakePageLeafDesc(pa, dagu_qcom::kLeafGpuUnpriv);
            pool.page[l3Index][l3 * 2u] = (UINT32)(leaf & 0xFFFFFFFFu);
            pool.page[l3Index][l3 * 2u + 1u] = (UINT32)(leaf >> 32);
        }
    }
    return true;
}

// ---------------------------------------------------------------------------------------------
// Rollback + allocation bookkeeping. A struct rather than a lambda so the sequence stays readable
// top-to-bottom; every field is exactly the state the rollback needs and nothing more.

// iATU region enable is a single write that the core acknowledges by setting CR2[31]; the vendor
// driver gives it 10 x 10 us and so do we.
const UINT32 kAtuPolls = 10u;
const UINT32 kAtuPollUs = 10u;
// One rung of the arena ladder: how many physically contiguous pieces, and how big each is. The
// product is the arena's total, and allocateArena() walks the table until the machine can serve one.
struct ArenaRung {
    UINT32 segs;
    UINT32 segBytes;
};

// The two ladders, at file scope because a `static const` array cannot carry an in-class initialiser in
// C++11. Both are constant expressions the compiler folds into __TEXT,__const (no static constructor),
// and both are read-only: allocateArena() walks one of them and never writes to it.
// The largest single block any rung asks XNU for is 512 KiB -- one unit of the window, and the one
// size a booted, fragmented 6 GiB machine serves without entering `cpm_allocate`'s three-pass DRAM
// scan plus `ZONE_GC_DRAIN` under the global `zone_gc_lock`. That is the whole fix for `wifi.phasec2`
// (`v81`): the previous ladder opened with 8 x 8 MiB, and on the running 6 GiB iPadOS even the first
// 2048-page contiguous request (8 MiB) has no free run left (2-3 blocks at best), so every rung paid
// the reclaim walk -- once per segment, while the synchronous USB command thread waited. 512 KiB is
// 128 pages, which the same machine serves immediately, so the ladder never asks for more.
//
// Why 512 KiB is not a compromise. Phase C-1 accepts exactly two arena *shapes*: a unit of at least
// 8 MiB (the whole C-1 layout -- nine BHIe segments plus the meta block at 5 MiB -- lives inside unit
// 0), or a unit of exactly 512 KiB (every unit is one BHI segment and the meta block takes the last
// unit). Every C-2 region is native to the second shape and 512 KiB aligned: BHIe is nine 512 KiB
// segments, the meta block is 132 KiB, IPCR is 448 KiB at 6 MiB and m3 is 266,684 bytes at 7 MiB
// (both offsets are whole 512 KiB units), and the Q6 heap is one CB-72 linear IOVA range that is
// free to cross units.
//
// Why there is no 4 MiB rung and no 8 MiB one. A 4 MiB unit is neither shape: it cannot hold the 5 MiB
// layout, and its stride (4 MiB) does not equal the window's publish stride (512 KiB), so publishing
// it would silently resolve every segment into unit 0 -- C-1 refused it with DAGU_WIFI_C_ERR_LAYOUT
// *after* Phase B had earned the boot. A rung that can only ever produce ERR_LAYOUT is not a fallback,
// it is a trap. An 8 MiB rung is worse than useless here: it would only be reached *after* the finest
// shape failed, which on a booted 6 GiB kernel is exactly the ask that never returns.
//
// So: full 64 MiB in 512 KiB units, then the 32 MiB floor (C-2's own DAGU_WIFI_C2_ARENA_MIN_BYTES),
// then the v1 tail (16 x 512 KiB) so a machine that can only serve 8 MiB still runs Phase B and C-1
// exactly as before.
const ArenaRung kArenaV2Rungs[] = {
    {DAGU_WIFI_ARENA_SEG_COUNT, DAGU_WIFI_ARENA_SEG_BYTES},                    // 128 x 512 KiB (64 MiB)
    {(DAGU_WIFI_ARENA_V2_MIN_BYTES / DAGU_WIFI_ARENA_SEG_BYTES), DAGU_WIFI_ARENA_SEG_BYTES},  // 64 x 512 KiB (32 MiB floor)
    {16u, DAGU_WIFI_ARENA_SEG_BYTES},                                          // 16 x 512 KiB (v1 tail)
};
static_assert((DAGU_WIFI_ARENA_SEG_COUNT * DAGU_WIFI_ARENA_SEG_BYTES) == DAGU_WIFI_ARENA_V2_BYTES,
              "the top rung's 512 KiB units add up to the whole 64 MiB window");
static_assert(((DAGU_WIFI_ARENA_V2_MIN_BYTES / DAGU_WIFI_ARENA_SEG_BYTES) * DAGU_WIFI_ARENA_SEG_BYTES) ==
                  DAGU_WIFI_ARENA_V2_MIN_BYTES,
              "the 32 MiB floor is a whole number of 512 KiB units");
const ArenaRung kArenaV1Rungs[] = {
    {1u, DAGU_WIFI_ARENA_V1_BYTES},                                            // 1 x 8 MiB
    {16u, DAGU_WIFI_ARENA_SEG_BYTES},                                          // 16 x 512 KiB
};

// The ladder is the one place where a boot's memory luck becomes visible after the fact, and the log
// ring is the only place an operator can still read it once `wifi.phasec2` has returned. One line per
// rung at each end, so the next `bstg=4 berr=-26` can be answered from the ring instead of a bisect:
// which rung was asked for, how big its segments were, and whether that rung finished.
//
// The host build links no DebugUtil (the suite calls daguWifiPhaseBRun() directly), so the trace is a
// no-op there -- but its arguments stay mentioned, so a wrong type in a call is a host error too. The
// ladder's *decisions* are asserted by the suite, which is the stronger check anyway.
#if defined(DAGU_WIFI_HOSTED)
#  define DAGU_WIFI_LADDER_LOG(WHAT, RUNG, SEGS, BYTES, OK)                                  \
      do {                                                                                  \
          (VOID)(WHAT);                                                                     \
          (VOID)(RUNG);                                                                     \
          (VOID)(SEGS);                                                                     \
          (VOID)(BYTES);                                                                    \
          (VOID)(OK);                                                                       \
      } while (0)
#else
#  define DAGU_WIFI_LADDER_LOG(WHAT, RUNG, SEGS, BYTES, OK)                                  \
      LOG_INFO(TAG_WIFI, WIFI_CORE, "arena ladder %s rung=%u segs=%u bytes=0x%08x ok=%u\n",  \
               (WHAT), (unsigned)(RUNG), (unsigned)(SEGS), (unsigned)(BYTES),               \
               (unsigned)(OK))
#endif

struct BCtx {
    const DaguWifiHal    *hal;
    // DAGU_WIFI_PHASEB_ARENA_*: which ladder allocateArena() walks (v1 = 8 MiB, v2 = 64 MiB).
    UINT32                arenaRequest;
    BWindows             *w;
    DaguWifiPhaseBResult *out;
    BOOL                  smmuReady;
    BOOL                  smmuTranslateActive;
    dagu_qcom::QcomSmmuTranslateHandle smmuHandle;
    BOOL                  smmuBypassActive;
    dagu_qcom::QcomSmmuBypassHandle    smmuBypassHandle;
    BOOL                  barTouched;
    BOOL                  atuInstalled;
    // Every allocation the run owns, in the one place the rollback can reach it. The pool is a list
    // of single pages and the arena a list of physically contiguous segments, because those are the
    // two shapes a 6 GiB machine can actually serve (see the pool and allocateArena() comments).
    PtPool                pool;
    UINT64                arenaPa[DAGU_WIFI_ARENA_SEG_COUNT];
    volatile UINT32      *arenaVa[DAGU_WIFI_ARENA_SEG_COUNT];
    UINT32                arenaSegs;
    UINT32                arenaSegBytes;
    volatile UINT32      *sinkVa;
    UINT32                sinkBytes;
    // ---- allocations ---------------------------------------------------------------------
    // Every allocation names itself in the result before the first attempt, so a `berr=-26` line
    // always says which one died, with what size, after how many mask attempts and with which block
    // rejected. On success the name is cleared again (the counters stay for the log).
    VOID beginAlloc(UINT32 which, UINT32 bytes)
    {
        out->allocWhich = which;
        out->allocBytes = bytes;
        out->allocTries = 0u;
        out->allocMask = 0u;
        out->allocMaskBits = 0u;
        out->allocPa = 0u;
    }

    BOOL tryAlloc(UINT64 mask, volatile UINT32 **va, UINT64 *pa)
    {
        out->allocTries++;
        out->allocMask = mask;
        out->allocMaskBits = daguWifiDmaMaskBits(mask);
        *va = nullptr;
        *pa = 0u;
        if (!hal->allocDma(hal->ctx, out->allocBytes, DAGU_WIFI_PT_PAGE_BYTES, mask, pa, va)) {
            return false;
        }
        if (*pa != 0u) {
            out->allocPa = *pa;   // the block a later verdict may reject; keep it for the log
        }
        return true;
    }

    // Allocate `bytes` inside `limit` (an exclusive end address).
    //
    // Which mask is asked for *first* is the whole fix for `v80`'s hung command thread. The arena and
    // the page-table pool are only ever reached through the CB's own 36-bit walker (the window is
    // 0xA0000000 / IOVA and the physical side is the SMMU's 36-bit IAS/OAS), so neither has any use
    // for a sub-4 GiB block. Asking for one anyway is not free: on the booted 6 GiB machine the sub-4
    // GiB region is already fragmented, so every 4 GiB attempt goes into `cpm_allocate` -- three
    // passes over all of DRAM plus up to two `zone_gc()`s -- and returns -26. The ladder used to pay
    // that twice per segment (4 GiB first, 36-bit second); eight rungs of it is up to 490 blocking
    // scans of DRAM before the first byte moves, which is what silently parked the synchronous USB
    // command thread for minutes with the endpoint still enumerated. So both of those callers ask for
    // the OAS-sized mask *first* and, because a refusal is the expensive path, never ask a second
    // time (see the `break` below): one blocking allocation per segment, worst case.
    //
    // The MSI sink is the exception that keeps the original order: in B-1 it has no arena to sit in
    // and its address goes straight into a 32-bit Message Address, so a low block is what it actually
    // needs (0x022252a000 in `v68`'s `balloc which=msi_sink` line was too high for the capability).
    //
    // The acceptance test is on the address that came *back*, not on the mask that was asked for, so
    // a HAL without a real bound (which is what IOMallocContiguous was) cannot produce a block the
    // page tables would have to lie about: a block above the 36-bit OAS is rejected here rather than
    // mapped. A rejected block is released before the next attempt: that is the whole difference
    // between a retry and a leak.
    BOOL allocate(UINT32 which, UINT32 bytes, UINT64 limit, UINT64 *pa, volatile UINT32 **va)
    {
        const BOOL wideFirst =
            (which == DAGU_WIFI_ALLOC_ARENA) || (which == DAGU_WIFI_ALLOC_PT_POOL);

        beginAlloc(which, bytes);
        for (UINT32 i = 0u; i < DAGU_WIFI_DMA_ALLOC_TRIES; i++) {
            // wideFirst: the 36-bit mask on both passes. The second pass is only ever a *re-ask* after
            // a block this function itself threw away (cheap: the allocator did return something),
            // never a retry of a refusal (expensive: that is the DRAM scan the masks exist to avoid).
            const BOOL low = (!wideFirst) && (i == 0u);
            const UINT64 mask = low ? DAGU_WIFI_DMA_MASK_4GIB : DAGU_WIFI_DMA_MASK_36BIT;
            UINT64 got = 0u;
            volatile UINT32 *gotVa = nullptr;

            if (!tryAlloc(mask, &gotVa, &got)) {
                if (wideFirst) {
                    break;   // a refusal costs a full DRAM scan; the tighter mask cannot help
                }
                continue;
            }
            const UINT64 end = got + (UINT64)bytes;
            if ((got != 0u) && (end > got) && (end <= limit) &&
                ((got & (UINT64)(DAGU_WIFI_PT_PAGE_BYTES - 1u)) == 0u)) {
                out->allocWhich = DAGU_WIFI_ALLOC_NONE;
                *pa = got;
                *va = gotVa;
                return true;
            }
            // A block the allocator was allowed to hand back but no geometry can express: record it
            // (so the log can say what was thrown away) and release it before the next window runs.
            out->rejectCount++;
            out->rejectPa = got;
            if (gotVa != nullptr) {
                hal->freeDma(hal->ctx, gotVa, bytes);
            }
        }
        return false;
    }
    // The table budget, one page at a time. A single page is the only size that is always available
    // on a machine whose memory the kernel has already handed out, and the walker needs no more than
    // that: each table is reached by its own physical base. `allocSegs` counts the pages live, so a
    // failure line reads `which=pt_pool sz=0x00001000 ... segs=17/49` -- i.e. page 17 of 49.
    BOOL allocatePool()
    {
        for (UINT32 i = 0u; i < DAGU_WIFI_PT_POOL_TABLES; i++) {
            UINT64 pa = 0u;
            volatile UINT32 *va = nullptr;

            pool.count = i;
            out->allocSegs = i;
            if (!allocate(DAGU_WIFI_ALLOC_PT_POOL, DAGU_WIFI_PT_PAGE_BYTES, DAGU_WIFI_PT_MAX_PA,
                          &pa, &va)) {
                return false;   // pool.count stays at i: the rollback frees exactly those pages
            }
            pool.page[i] = va;
            pool.pa[i] = pa;
            pool.count = i + 1u;
        }
        out->allocSegs = 0u;
        return true;
    }

    // The arena: a rung ladder, largest blocks first. Two ladders, one request each (kArenaV1Rungs /
    // kArenaV2Rungs above).
    //
    //   v1 request (the default, and everything that was green through `v77`): 1 x 8 MiB, then
    //     16 x 512 KiB. Unchanged behaviour, so Phase B and C-1 keep their own tests and their own
    //     failure shapes.
    //   v2 request (Phase C-2's 64 MiB window): 128 x 512 KiB -- the whole 64 MiB at the one
    //     granularity the booted machine actually serves -- then 64 x 512 KiB against the 32 MiB
    //     floor (C-2's own DAGU_WIFI_C2_ARENA_MIN_BYTES), then the v1 tail (16 x 512 KiB). The tail
    //     matters: a machine that can only serve 8 MiB must still finish Phase B and C-1 (which is
    //     all they ever needed), and it is C-2 that refuses afterwards with its own
    //     DAGU_WIFI_C2_ERR_ARENA rather than Phase B failing for a phase nobody asked for. There is
    //     deliberately no 4 MiB rung and no 8 MiB one: a 4 MiB unit is neither of C-1's two shapes,
    //     so it could only ever produce DAGU_WIFI_C_ERR_LAYOUT, and an 8 MiB one is the ask that does
    //     not return on a booted 6 GiB kernel (see the table's comment above).
    //
    // Why 512 KiB and not larger: 512 KiB is 128 pages. Above that, `cpm_allocate` has no free run
    // left on the running 6 GiB iPadOS, and every refusal costs three DRAM passes plus up to two
    // `zone_gc()`s with the global `zone_gc_lock` held -- `v79`'s 1 x 64 MiB rung did not even fail
    // cleanly, and `v80`'s 8 MiB top rung paid that walk once per segment (which is what parked the
    // USB command thread). 512 KiB is the size the same machine serves immediately, so the ladder
    // never asks for anything bigger. Same total, finer granularity: 128 rungs of one unit each are
    // all that is needed, and there is no bigger block to fall back to.
    //
    // Why this does not weaken Phase C: the block size is not a download requirement (BHI gives one
    // base address per 512 KiB) and it is also not a C-1 requirement -- C-1's second shape *is*
    // 512 KiB units, with each unit published as one BHI segment and the meta block in the last
    // unit. Every C-2 fixed region (IPCR at 6 MiB, m3 at 7 MiB) is an exact multiple of 512 KiB and
    // fits inside one unit, and the firmware's own DDR regions are answered out of the
    // IOVA-contiguous heap, which may span units (daguWifiC2Q6Alloc), so they do not constrain the
    // ladder either.
    //
    // This ladder is also the actual fix for `bstg=4 berr=-26`, not the masks alone: the masks decide
    // *where* a block may live, but a 6 GiB machine that has already given its memory away can have no
    // 8 MiB run at all. `allocate` releases every block it rejects, so a failed rung leaves nothing
    // behind and the next one starts from the same free memory it would have had on a fresh boot.
    BOOL allocateArena()
    {
        const BOOL wantV2 = (arenaRequest == DAGU_WIFI_PHASEB_ARENA_V2);
        const ArenaRung *rungs = wantV2 ? kArenaV2Rungs : kArenaV1Rungs;
        const UINT32 rungCount = wantV2
                                     ? (UINT32)(sizeof(kArenaV2Rungs) / sizeof(kArenaV2Rungs[0]))
                                     : (UINT32)(sizeof(kArenaV1Rungs) / sizeof(kArenaV1Rungs[0]));

        for (UINT32 rung = 0u; rung < rungCount; rung++) {
            const UINT32 segs = rungs[rung].segs;
            const UINT32 bytes = rungs[rung].segBytes;
            UINT32 live = 0u;

            if ((segs == 0u) || (segs > DAGU_WIFI_ARENA_SEG_COUNT) || (bytes == 0u)) {
                continue;   // a rung the geometry cannot express: not an allocation, a bug
            }
            arenaSegs = 0u;
            out->arenaRungSegs = segs;
            DAGU_WIFI_LADDER_LOG("try", rung, segs, bytes, 0u);

            for (live = 0u; live < segs; live++) {
                UINT64 pa = 0u;
                volatile UINT32 *va = nullptr;

                out->allocSegs = live;
                if (!allocate(DAGU_WIFI_ALLOC_ARENA, bytes, DAGU_WIFI_PT_MAX_PA, &pa, &va)) {
                    break;
                }
                arenaPa[live] = pa;
                arenaVa[live] = va;
                arenaSegs = live + 1u;
            }
            if (live == segs) {
                arenaSegBytes = bytes;
                out->allocSegs = 0u;
                DAGU_WIFI_LADDER_LOG("done", rung, segs, bytes, 1u);
                return true;
            }
            // A rung that could not be finished is released before the next one runs: the segments it
            // did get are memory the next rung would otherwise not see.
            for (UINT32 i = 0u; i < arenaSegs; i++) {
                if (arenaVa[i] != nullptr) {
                    hal->freeDma(hal->ctx, arenaVa[i], bytes);
                    arenaVa[i] = nullptr;
                    arenaPa[i] = 0u;
                }
            }
            arenaSegs = 0u;
            DAGU_WIFI_LADDER_LOG("done", rung, segs, bytes, 0u);
        }
        // `allocSegs` deliberately keeps the last rung's progress: the `balloc` line's "segs=5/16" is
        // the only trace of how far the finest rung got before the machine ran out, and the rung's own
        // count is `arenaRungSegs`. The rollback frees from ctx.arenaSegs, which is 0 here because
        // every unfinished rung released its own segments above.
        return false;
    }

    // The single place every rollback path gives memory back. The pool is freed page by page and the
    // arena segment by segment, each with the size it was allocated with (the HAL contract), so a
    // partial success never leaks the part that worked.
    VOID releaseAlloc()
    {
        for (UINT32 i = 0u; i < pool.count; i++) {
            if (pool.page[i] != nullptr) {
                hal->freeDma(hal->ctx, pool.page[i], DAGU_WIFI_PT_PAGE_BYTES);
                pool.page[i] = nullptr;
                pool.pa[i] = 0u;
            }
        }
        pool.count = 0u;
        for (UINT32 i = 0u; i < arenaSegs; i++) {
            if (arenaVa[i] != nullptr) {
                hal->freeDma(hal->ctx, arenaVa[i], arenaSegBytes);
                arenaVa[i] = nullptr;
                arenaPa[i] = 0u;
            }
        }
        arenaSegs = 0u;
        if (sinkVa != nullptr) {
            hal->freeDma(hal->ctx, sinkVa, sinkBytes);
            sinkVa = nullptr;
            sinkBytes = 0u;
        }
    }

    // phase-b-design.md §8.1, in order: unroute -> unbar -> unatu -> unpin -> release -> unmap.
    INT32 fail(UINT32 stage, INT32 error)
    {
        out->stage = stage;
        out->error = error;

        // Tear down the Apps SMMU route and restore/disable the context bank exclusively through
        // QcomAppsSmmu before resetting the endpoint or freeing page tables/arena memory.
        if (smmuTranslateActive) {
            (VOID)dagu_qcom::QcomAppsSmmu::DestroyTranslateDomain(&smmuHandle);
            smmuTranslateActive = false;
        }
        if (smmuBypassActive) {
            (VOID)dagu_qcom::QcomAppsSmmu::DetachBypass(&smmuBypassHandle);
            smmuBypassActive = false;
        }
        if (barTouched) {
            volatile UINT32 *cfg = w->va[DAGU_WIFI_WIN_CFG];
            regWrite(hal, cfg, DAGU_WIFI_CFG_BAR0, 0u);
            regWrite(hal, cfg, DAGU_WIFI_CFG_BAR0_HIGH, 0u);
            const UINT32 command = regRead(hal, cfg, DAGU_WIFI_CFG_COMMAND) & 0xFFFFu;
            regWrite(hal, cfg, DAGU_WIFI_CFG_COMMAND,
                     command & ~(DAGU_WIFI_DBI_COMMAND_MEM_SPACE | DAGU_WIFI_DBI_COMMAND_BUS_MASTER));
        }
        if (atuInstalled) {
            regWrite(hal, w->va[DAGU_WIFI_WIN_ATU],
                     daguWifiIatuRegOffset(1u, DAGU_WIFI_ATU_CR2), 0u);
        }
        holdEndpointInReset(hal, w);
        releaseAlloc();
        if (smmuReady) {
            (VOID)dagu_qcom::QcomAppsSmmu::ReadReg32(dagu_qcom::kSmmuRegGfsr, &out->gfsr);
        }
        unmapAll(hal, w);
        return error;
    }
};

}  // namespace

// ---------------------------------------------------------------------------------------------
// Phase B proper.

INT32 daguWifiPhaseBRun(const DaguWifiHal *hal, const DaguWifiPhaseAResult *phaseA,
                        const DaguWifiPhaseBOptions *options, DaguWifiPhaseBResult *out)
{
    if (out == nullptr) {
        return DAGU_WIFI_B_ERR_ARG;
    }
    daguWifiPhaseBResultReset(out);

    const UINT32 mode = (options != nullptr) ? options->mode : DAGU_WIFI_PHASEB_MODE_IDENTITY;
    out->mode = mode;
    // The arena request is orthogonal to the mode: `wifi.phaseb b2 v2` is the one run Phase C-2 chains,
    // and a request that is not one of the two known values falls back to the default so a typo on a
    // console can never silently ask for 64 MiB.
    UINT32 arenaRequest = (options != nullptr) ? options->arenaRequest : DAGU_WIFI_PHASEB_ARENA_DEFAULT;

    if ((arenaRequest != DAGU_WIFI_PHASEB_ARENA_V2) &&
        (arenaRequest != DAGU_WIFI_PHASEB_ARENA_DEFAULT)) {
        arenaRequest = DAGU_WIFI_PHASEB_ARENA_DEFAULT;
    }
    out->arenaRequested = arenaRequest;
    if ((mode != DAGU_WIFI_PHASEB_MODE_IDENTITY) && (mode != DAGU_WIFI_PHASEB_MODE_PASSTHROUGH)) {
        out->stage = DAGU_WIFI_B_STAGE_GATE;
        out->error = DAGU_WIFI_B_ERR_ARG;
        return DAGU_WIFI_B_ERR_ARG;
    }

    // The gate comes first, before the HAL is even inspected: a board that never ran Phase A must
    // be able to type `wifi.phaseb` without touching the SMMU or a BAR.
    out->stage = DAGU_WIFI_B_STAGE_GATE;
    const INT32 gate = daguWifiPhaseBGateError(phaseA);
    if (gate != DAGU_WIFI_B_ERR_NONE) {
        out->error = gate;
        return gate;
    }
    out->gateOk = true;
    if (!daguWifiPhaseBHalComplete(hal, mode)) {
        out->error = DAGU_WIFI_B_ERR_ARG;
        return DAGU_WIFI_B_ERR_ARG;
    }
    out->attempted = true;

    BWindows w;
    windowsClear(&w);
#if defined(DAGU_WIFI_HOSTED)
    HostSmmuIoGuard smmuGuard;
#endif

    BCtx ctx;
    ctx.hal = hal;
    ctx.arenaRequest = arenaRequest;
    ctx.w = &w;
    ctx.out = out;
    ctx.smmuReady = false;
    ctx.smmuTranslateActive = false;
    ctx.smmuBypassActive = false;
    ctx.barTouched = false;
    ctx.atuInstalled = false;
    ctx.pool.count = 0u;
    ctx.arenaSegs = 0u;
    ctx.arenaSegBytes = 0u;
    ctx.sinkVa = nullptr;
    ctx.sinkBytes = 0u;
    for (UINT32 i = 0u; i < DAGU_WIFI_PT_POOL_TABLES; i++) {
        ctx.pool.page[i] = nullptr;
        ctx.pool.pa[i] = 0u;
    }
    for (UINT32 i = 0u; i < DAGU_WIFI_ARENA_SEG_COUNT; i++) {
        ctx.arenaPa[i] = 0u;
        ctx.arenaVa[i] = nullptr;
    }

    // ---- 1. Windows -------------------------------------------------------------------------
    // In kernel builds, Apps SMMU is mapped and owned exclusively by package/_Qcom/smmu/QcomAppsSmmu;
    // package/Wifi never maps its MMIO window directly. Host tests bind QcomAppsSmmu::BindHostIo()
    // to the fake HAL's DAGU_WIFI_WIN_SMMU backing store so the real QcomAppsSmmu code runs end-to-end.
    if (!mapWindow(hal, &w, DAGU_WIFI_WIN_TLMM,
                   DAGU_WIFI_TLMM_BASE + DAGU_WIFI_TLMM_NORTH, DAGU_WIFI_TLMM_NORTH_SIZE, false) ||
        !mapWindow(hal, &w, DAGU_WIFI_WIN_PARF, DAGU_WIFI_PARF_BASE, DAGU_WIFI_PARF_SIZE, false) ||
        !mapWindow(hal, &w, DAGU_WIFI_WIN_DBI, DAGU_WIFI_DBI_BASE, DAGU_WIFI_DBI_SIZE, false) ||
        !mapWindow(hal, &w, DAGU_WIFI_WIN_ATU, DAGU_WIFI_ATU_BASE, DAGU_WIFI_ATU_SIZE, false) ||
        !mapWindow(hal, &w, DAGU_WIFI_WIN_CFG, DAGU_WIFI_CFG_BASE, DAGU_WIFI_CFG_SIZE, false)) {
        return ctx.fail(DAGU_WIFI_B_STAGE_SMMU, DAGU_WIFI_B_ERR_MAP);
    }
#if defined(DAGU_WIFI_HOSTED)
    if (!mapWindow(hal, &w, DAGU_WIFI_WIN_SMMU, dagu_qcom::kAppsSmmuBase, DAGU_WIFI_SMMU_SIZE,
                   false) ||
        !smmuGuard.bind(hal, w.va[DAGU_WIFI_WIN_SMMU])) {
        return ctx.fail(DAGU_WIFI_B_STAGE_SMMU, DAGU_WIFI_B_ERR_MAP);
    }
#endif
    volatile UINT32 *parf = w.va[DAGU_WIFI_WIN_PARF];
    volatile UINT32 *dbi = w.va[DAGU_WIFI_WIN_DBI];
    volatile UINT32 *atu = w.va[DAGU_WIFI_WIN_ATU];
    volatile UINT32 *cfg = w.va[DAGU_WIFI_WIN_CFG];

    // ---- 2. apps-SMMU: first read (pure), then the bank choice ------------------------------
    // Delegate read-only discovery, geometry, and bank/SMR inspection to QcomAppsSmmu.
    out->stage = DAGU_WIFI_B_STAGE_SMMU;
    const dagu_qcom::QcomSmmuStatus adoptSt = dagu_qcom::QcomAppsSmmu::Adopt();
    if (adoptSt == dagu_qcom::QcomSmmuStatus::NoWindow) {
        return ctx.fail(DAGU_WIFI_B_STAGE_SMMU, DAGU_WIFI_B_ERR_MAP);
    }
    ctx.smmuReady = true;
    if (adoptSt != dagu_qcom::QcomSmmuStatus::Ok) {
        (VOID)dagu_qcom::QcomAppsSmmu::ReadReg32(dagu_qcom::kSmmuRegScr0, &out->scr0);
        (VOID)dagu_qcom::QcomAppsSmmu::ReadReg32(dagu_qcom::kSmmuRegAcr, &out->acr);
        (VOID)dagu_qcom::QcomAppsSmmu::ReadReg32(dagu_qcom::kSmmuRegIdr0, &out->idr0);
        (VOID)dagu_qcom::QcomAppsSmmu::ReadReg32(dagu_qcom::kSmmuRegIdr1, &out->idr1);
        (VOID)dagu_qcom::QcomAppsSmmu::ReadReg32(dagu_qcom::kSmmuRegIdr2, &out->idr2);
        (VOID)dagu_qcom::QcomAppsSmmu::ReadReg32(dagu_qcom::kSmmuRegGfsr, &out->gfsr);
        return ctx.fail(DAGU_WIFI_B_STAGE_SMMU, DAGU_WIFI_B_ERR_SMMU);
    }

    dagu_qcom::QcomSmmuGeometry geom{};
    if (dagu_qcom::QcomAppsSmmu::GetGeometry(&geom) != dagu_qcom::QcomSmmuStatus::Ok) {
        return ctx.fail(DAGU_WIFI_B_STAGE_SMMU, DAGU_WIFI_B_ERR_SMMU);
    }
    out->scr0 = geom.scr0;
    out->acr = geom.acr;
    out->idr0 = geom.idr0;
    out->idr1 = geom.idr1;
    out->idr2 = geom.idr2;
    (VOID)dagu_qcom::QcomAppsSmmu::ReadReg32(dagu_qcom::kSmmuRegGfsr, &out->gfsr);

    DaguWifiSmmuCaps caps;
    if (!daguWifiSmmuDecodeCaps(out->idr0, out->idr1, out->idr2, &caps)) {
        return ctx.fail(DAGU_WIFI_B_STAGE_SMMU, DAGU_WIFI_B_ERR_SMMU);
    }
    out->numSmr = caps.numSmr;
    out->numCb = caps.numCb;
    out->pages = caps.pages;
    out->cbBaseOff = caps.cbBaseOff;

    // CLIENTPD set means the SMMU is not serving anybody: touching stream tables would be pointless
    // and reading "no translation" as success would be wrong.
    if ((out->scr0 & DAGU_WIFI_SMMU_SCR0_CLIENTPD) != 0u) {
        return ctx.fail(DAGU_WIFI_B_STAGE_SMMU, DAGU_WIFI_B_ERR_SMMU);
    }
    // Record whether CACHE_LOCK was initially set; QcomAppsSmmu clears it atomically under lock
    // when creating/attaching the domain in stages 5/6 (zero SMMU writes during Stage 2 scan).
    const BOOL hadCacheLock = ((out->acr & DAGU_WIFI_SMMU_ACR_CACHE_LOCK) != 0u);

    DaguWifiSmmuScan scan;
    daguWifiSmmuScanReset(&scan, out->numSmr, out->numCb);
    for (UINT32 slot = 0u; slot < out->numSmr; slot++) {
        dagu_qcom::QcomSmmuSmrInfo smrInfo{};
        if (dagu_qcom::QcomAppsSmmu::ReadSmrInfo(slot, &smrInfo) != dagu_qcom::QcomSmmuStatus::Ok) {
            return ctx.fail(DAGU_WIFI_B_STAGE_SMMU, DAGU_WIFI_B_ERR_SMMU);
        }
        daguWifiSmmuScanSmr(&scan, slot, smrInfo.smr);
        // The bank is claimed by the *pair*, not by a valid SMR: a TRANSLATE S2CR names a bank even
        // while its SMR is still invalid (Linux installs S2CR first), so the ownership test cannot
        // depend on VALID. ScanS2cr() still runs for the VALID entries because it also counts the
        // FAULT ones for the log.
        daguWifiSmmuScanS2crAny(&scan, smrInfo.s2cr);
        if (smrInfo.valid) {
            daguWifiSmmuScanS2cr(&scan, smrInfo.s2cr);
        }
    }
    for (UINT32 bank = 0u; bank < out->numCb; bank++) {
        dagu_qcom::QcomSmmuCbInfo cbInfo{};
        if (dagu_qcom::QcomAppsSmmu::ReadCbInfo(bank, &cbInfo) != dagu_qcom::QcomSmmuStatus::Ok) {
            return ctx.fail(DAGU_WIFI_B_STAGE_SMMU, DAGU_WIFI_B_ERR_SMMU);
        }
        const UINT32 cbar = cbInfo.cbar;
        const UINT32 sctlr = cbInfo.sctlr;
        const UINT64 ttbr0 = cbInfo.ttbr0;

        daguWifiSmmuScanBank(&scan, bank, cbar, sctlr, ttbr0);

        // Keep the last few banks verbatim; they are what the selector tries first, so a
        // "no free bank" failure is diagnosable from the log without a second boot.
        if ((out->numCb - 1u - bank) < DAGU_WIFI_PHASEB_TAIL_BANKS) {
            const UINT32 tail = out->numCb - 1u - bank;
            out->tailBank[tail] = bank;
            out->tailCbar[tail] = cbar;
            out->tailSctlr[tail] = sctlr;
            out->tailTtbr0[tail] = ttbr0;
            out->tailBusy[tail] = daguWifiSmmuBankBusy(&scan, bank, cbar, sctlr, ttbr0);
        }
    }
    out->tailCount = (out->numCb < DAGU_WIFI_PHASEB_TAIL_BANKS) ? out->numCb
                                                               : DAGU_WIFI_PHASEB_TAIL_BANKS;
    out->referencedBanks = daguWifiBankMaskCount(scan.usedCb);
    out->busyBanks = daguWifiBankMaskCount(scan.busyCb);

    out->smrSlot = scan.freeSmrSlot;
    if (mode == DAGU_WIFI_PHASEB_MODE_PASSTHROUGH) {
        out->bank = (geom.bypassBank != dagu_qcom::kSmmuInvalidBank) ? geom.bypassBank
                                                                     : DAGU_WIFI_SMMU_SLOT_NONE;
        if ((out->smrSlot == DAGU_WIFI_SMMU_SLOT_NONE) ||
            (out->bank == DAGU_WIFI_SMMU_SLOT_NONE)) {
            return ctx.fail(DAGU_WIFI_B_STAGE_SMMU, DAGU_WIFI_B_ERR_BANK);
        }
    } else {
        out->bank = daguWifiSmmuSelectBank(&scan);
        if ((out->smrSlot == DAGU_WIFI_SMMU_SLOT_NONE) ||
            (out->bank == DAGU_WIFI_SMMU_SLOT_NONE)) {
            return ctx.fail(DAGU_WIFI_B_STAGE_SMMU, DAGU_WIFI_B_ERR_BANK);
        }
    }

    // ---- 3. PARF BDF -> SID ----------------------------------------------------------------
    //
    // pci-msm.c:4851-4861 `msm_pcie_config_sid()` is the authority for the order, and it opens
    // with "Registers need to be zero out first": memset_io(table, 0, 256 * 4), then program the
    // entry. The SM8250 QCA6390 reference is the same (J716fWcnProbe.cpp:1413-1418): zero all 256
    // words, clear bit 0 of PARF_BDF_TO_SID_CFG, then write the one entry. The table is scratch
    // SRAM that nothing resets at power-on, which is exactly what v64 measured: slot 0x15 was
    // non-zero, the old code called that a collision, refused to touch it and returned berr=-24.
    //
    // What is safe about wiping it here: this is PCIe0's own PARF, the only requester on this RC is
    // our EP 01:00.0 (the RC's own BDF 0x0000 encodes to 0x00000000, i.e. to an empty slot), and
    // Phase B has not enabled MEMORY space or BUS_MASTER on the endpoint (stage 8 is what writes
    // COMMAND, and it writes MEM_SPACE only). So nothing can be DMAing through the table while it
    // is rebuilt, and the entry we install is the only one that survives.
    out->stage = DAGU_WIFI_B_STAGE_HASH;
    out->bdfHash = daguWifiBdfCrc8(DAGU_WIFI_EP_BDF);
    {
        const UINT32 entryOffset = daguWifiBdfSlotOffset(out->bdfHash);
        const UINT32 wanted = daguWifiBdfSidEntry(DAGU_WIFI_EP_BDF, DAGU_WIFI_EP_PCIE_SID);

        // Evidence first: what the previous stage of the boot chain left behind, and whether the
        // hardware was even consulting the table.
        out->parfCfg = regRead(hal, parf, DAGU_WIFI_PARF_BDF_TO_SID_CFG);
        out->bdfHashBefore = regRead(hal, parf, entryOffset);
        out->bdfSlotClass = daguWifiBdfSlotClass(out->bdfHashBefore, DAGU_WIFI_EP_BDF);
        out->bdfPreexisting = (out->bdfSlotClass == DAGU_WIFI_BDF_SLOT_OURS);

        // Zero all 256 slots and count what was there, so the log can say "the table was dirty"
        // instead of leaving an operator to guess whether the write or the readback failed. The
        // verification pass is what makes "the table refused writes" a fact instead of a guess: it
        // is 256 register reads, i.e. microseconds, and it turns the next failure line into
        // `tnz=1 tnz_after=1` (writes dead) versus `tnz=1 tnz_after=0` (wipe took, our slot did not).
        UINT32 nonzero = 0u;
        for (UINT32 slot = 0u; slot < DAGU_WIFI_PARF_BDF_TO_SID_SLOTS; slot++) {
            const UINT32 offset = DAGU_WIFI_PARF_BDF_TO_SID_TABLE + 4u * slot;
            if (regRead(hal, parf, offset) != 0u) {
                nonzero++;
            }
            regWrite(hal, parf, offset, 0u);
        }
        out->bdfTableNonzero = nonzero;
        UINT32 dirtyAfter = 0u;
        for (UINT32 slot = 0u; slot < DAGU_WIFI_PARF_BDF_TO_SID_SLOTS; slot++) {
            if (regRead(hal, parf, DAGU_WIFI_PARF_BDF_TO_SID_TABLE + 4u * slot) != 0u) {
                dirtyAfter++;
            }
        }
        out->bdfTableDirtyAfter = dirtyAfter;
        out->bdfTableCleared = (dirtyAfter == 0u);

        // Bit 0 of CFG is the bypass the reference clears before trusting the table
        // (J716fWcnProbe.cpp:1416). Its public name is unknown -- cf. cnss2's debug dump, which
        // lists the same register at PARF + 0x2C00 (reg.h:88: 0x01E0AC00 with that SoC's
        // 0x01E08000 PARF base) without naming the bit -- so the bit is cleared only when it is
        // actually set, and both values are recorded. Skipping the write when the bit is already
        // clear matters: the other bits of this register are undocumented here, and an unnecessary
        // read-modify-write of an unimplemented register would write back whatever the bus returned.
        // The readback is logged so an unexpected semantics shows up in the next line rather than in
        // Phase C.
        out->parfCfgAfter = out->parfCfg;
        if ((out->parfCfg & DAGU_WIFI_PARF_BDF_TO_SID_CFG_BYPASS) != 0u) {
            regWrite(hal, parf, DAGU_WIFI_PARF_BDF_TO_SID_CFG,
                     out->parfCfg & ~DAGU_WIFI_PARF_BDF_TO_SID_CFG_BYPASS);
            out->parfCfgAfter = regRead(hal, parf, DAGU_WIFI_PARF_BDF_TO_SID_CFG);
        }

        regWrite(hal, parf, entryOffset, wanted);
        out->bdfHashAfter = regRead(hal, parf, entryOffset);
        out->bdfEntry = out->bdfHashAfter;
        if (out->bdfHashAfter != wanted) {
            // The only remaining way for this step to fail: the slot will not hold our entry. The
            // result already carries hash_before/hash_after/parf_cfg, so the line says which.
            return ctx.fail(DAGU_WIFI_B_STAGE_HASH, DAGU_WIFI_B_ERR_HASH);
        }
    }

    // ---- 4. Stage-1 tables (B-2) -----------------------------------------------------------
    // The order is forced: the tables first (they are what the map is made of), then the arena the
    // tables are built *for*, because the geometry the walker is told depends on where the arena
    // segments landed.
    out->stage = DAGU_WIFI_B_STAGE_TABLE;
    UINT64 rootPa = 0u;
    if (mode == DAGU_WIFI_PHASEB_MODE_IDENTITY) {
        // 49 single 4 KiB pages reachable through TTBR0 (CBA2R.RW64), each one its own allocation:
        // the walker addresses a table by its physical base, so the pool never has to be contiguous
        // and never asks the buddy for more than a page.
        if (!ctx.allocatePool()) {
            return ctx.fail(DAGU_WIFI_B_STAGE_TABLE, DAGU_WIFI_B_ERR_ALLOC);
        }

        // The arena, and with it the geometry. `bstg=4 berr=-26` came from asking
        // IOMallocContiguous -- no address bound, and 2 MiB of alignment on top of 8 MiB of
        // contiguity -- for this block on a booted 6 GiB machine. `allocateArena` asks the low 4 GiB
        // window first (a mask the allocator must obey, so no block above it can be handed back),
        // widens to the SMMU's 36-bit OAS second, and drops to 16 x 512 KiB segments if the machine
        // has no 8 MiB run left at all. So the run depends on 512 KiB being available somewhere,
        // not on 8 MiB being available in one piece -- that is the difference between a coin flip
        // and a bound.
        if (!ctx.allocateArena()) {
            return ctx.fail(DAGU_WIFI_B_STAGE_TABLE, DAGU_WIFI_B_ERR_ALLOC);
        }
        // The geometry no longer follows the arena's physical address: the arena is translated into
        // the fixed 32-bit window (DaguWifiBoard.h, DAGU_WIFI_IOVA_BASE), so T0SZ=32 whatever the
        // allocator returned. That is the fix for C1-2's `bhi_st=0xffffffff`: an identity map handed
        // the PBL `BHI_IMGADDR = 0x00000156b00000`, and both implementations that boot this chip
        // (Android cnss on this board, j716f) keep every firmware-visible address under 4 GiB.
        const UINT64 dmaBase = DAGU_WIFI_IOVA_BASE;
        const UINT32 t0sz = daguWifiPtT0szForWindow(
            dmaBase, (UINT64)ctx.arenaSegs * (UINT64)ctx.arenaSegBytes);
        if (t0sz == 0u) {
            // The arena is larger than the window. Both constants are compile-time, so this is
            // unreachable unless one of them is edited; _ERR_TABLE says "got memory, cannot map it"
            // rather than "no memory", and the rollback still frees every segment.
            return ctx.fail(DAGU_WIFI_B_STAGE_TABLE, DAGU_WIFI_B_ERR_TABLE);
        }
        out->t0sz = t0sz;
        out->dmaBase = dmaBase;
        out->arenaSegs = ctx.arenaSegs;
        out->arenaPageBytes = ctx.arenaSegBytes;
        out->arenaBytes = ctx.arenaSegs * ctx.arenaSegBytes;
        // Clean memory before it becomes device-visible: the arena is Phase C's firmware target and
        // the tables must be at the point of coherency before SCTLR.M is set.
        for (UINT32 i = 0u; i < ctx.arenaSegs; i++) {
            out->arenaPa[i] = ctx.arenaPa[i];
            // Published for Phase C: the memcpy target of the firmware image. Only meaningful while
            // the allocation lives, which on the success path is until reboot (see the comment on
            // the field).
            out->arenaVa[i] = ctx.arenaVa[i];
            (VOID)zeroWords(ctx.arenaVa[i], ctx.arenaSegBytes);
            if (hal->flush != nullptr) {
                hal->flush(hal->ctx, ctx.arenaPa[i], ctx.arenaSegBytes);
            }
        }
        if (!buildStage1Tables(ctx.pool, ctx.arenaPa, ctx.arenaSegs, ctx.arenaSegBytes,
                               dmaBase, out->t0sz)) {
            return ctx.fail(DAGU_WIFI_B_STAGE_TABLE, DAGU_WIFI_B_ERR_TABLE);
        }
        if (hal->flush != nullptr) {
            for (UINT32 i = 0u; i < ctx.pool.count; i++) {
                hal->flush(hal->ctx, ctx.pool.pa[i], DAGU_WIFI_PT_PAGE_BYTES);
            }
        }
        rootPa = ctx.pool.pa[0];
        out->rootPa = rootPa;
        // Honest bookkeeping: this map is a translation, not an identity. The field stays because a
        // run whose arena happens to sit at dmaBase really would be building an identity map, and
        // because every older B-2 diagnostic reads it.
        out->identityMap = (ctx.arenaSegs == 1u) && (ctx.arenaPa[0] == dmaBase);
    }

    // ---- 5 & 6. Context-bank image & Stream route via QcomAppsSmmu -------------------------
    //
    // SMR/CB allocation, CBA2R/CBAR/TTBCR2/TTBCR/TTBR0/TTBR1/MAIR/FSR/SCTLR programming,
    // post-enable ACTLR.CPRE clear (MMU-500 errata 841119/826419), pre/post readback validation
    // with MMU-500 int-008/int-009 tolerances, strictly per-bank localized TLBI, S2CR-before-SMR
    // route install, and atomic rollback on failure are all delegated to QcomAppsSmmu.
    out->stage = DAGU_WIFI_B_STAGE_CTX;
    if (mode == DAGU_WIFI_PHASEB_MODE_PASSTHROUGH) {
        dagu_qcom::QcomSmmuBypassReq breq{};
        breq.owner = dagu_qcom::QcomSmmuOwner::Wifi;
        breq.streamId = (UINT16)DAGU_WIFI_EP_SID;
        breq.streamMask = 0u;
        breq.s2crShcfg = dagu_qcom::kSmmuS2crShcfgNsh;
        breq.preferHighSmr = FALSE;
        breq.clearCacheLockIfSet = TRUE;

        dagu_qcom::QcomSmmuBypassHandle bh{};
        dagu_qcom::QcomSmmuStatus st = dagu_qcom::QcomAppsSmmu::AttachBypass(breq, &bh);
        if ((st == dagu_qcom::QcomSmmuStatus::ReadbackMismatch) &&
            (bh.failStage == dagu_qcom::QcomSmmuFailStage::WriteSmr)) {
            // phase-b-design.md §8.3: retry SMR write once with the PCIe TBU halted, then always
            // release the TBU before judging the outcome.
            if (!mapWindow(hal, &w, DAGU_WIFI_WIN_TBU, DAGU_WIFI_TBU_BASE, DAGU_WIFI_TBU_SIZE,
                           false)) {
                return ctx.fail(DAGU_WIFI_B_STAGE_ROUTE, DAGU_WIFI_B_ERR_ROUTE);
            }
            volatile UINT32 *tbu = w.va[DAGU_WIFI_WIN_TBU];
            const UINT32 halt = regRead(hal, tbu, DAGU_WIFI_TBU_HALT_REG);
            regWrite(hal, tbu, DAGU_WIFI_TBU_HALT_REG, halt | DAGU_WIFI_TBU_HALT_BIT);
            out->tbuHalted = true;
            (VOID)pollBitSet(hal, tbu, DAGU_WIFI_TBU_ACK_REG, DAGU_WIFI_TBU_ACK_BIT,
                             DAGU_WIFI_TBU_POLLS);
            st = dagu_qcom::QcomAppsSmmu::AttachBypass(breq, &bh);
            regWrite(hal, tbu, DAGU_WIFI_TBU_HALT_REG, halt & ~DAGU_WIFI_TBU_HALT_BIT);
        }
        (VOID)dagu_qcom::QcomAppsSmmu::ReadReg32(dagu_qcom::kSmmuRegAcr, &out->acr);
        if (hadCacheLock && ((out->acr & DAGU_WIFI_SMMU_ACR_CACHE_LOCK) == 0u)) {
            out->cacheLockCleared = true;
        }
        if (st != dagu_qcom::QcomSmmuStatus::Ok) {
            if ((st == dagu_qcom::QcomSmmuStatus::NoFreeSmr) ||
                (st == dagu_qcom::QcomSmmuStatus::NoFreeBank) ||
                (st == dagu_qcom::QcomSmmuStatus::BusyBank)) {
                return ctx.fail(DAGU_WIFI_B_STAGE_SMMU, DAGU_WIFI_B_ERR_BANK);
            }
            if ((st == dagu_qcom::QcomSmmuStatus::CacheLock) ||
                (bh.failStage == dagu_qcom::QcomSmmuFailStage::Adopt)) {
                return ctx.fail(DAGU_WIFI_B_STAGE_SMMU, DAGU_WIFI_B_ERR_SMMU);
            }
            if (bh.failStage == dagu_qcom::QcomSmmuFailStage::PrepareBypassBank) {
                out->ctxFailReg = mapQcomCbRegToWifi(bh.failReg);
                out->ctxFailWrote = bh.wroteVal;
                out->ctxFailRead = bh.readVal;
                return ctx.fail(DAGU_WIFI_B_STAGE_CTX, DAGU_WIFI_B_ERR_CTX);
            }
            return ctx.fail(DAGU_WIFI_B_STAGE_ROUTE, DAGU_WIFI_B_ERR_ROUTE);
        }
        ctx.smmuBypassActive = true;
        ctx.smmuBypassHandle = bh;
        out->smrSlot = bh.slot;
        out->bank = bh.bank;
        out->smr = bh.smr;
        out->s2cr = bh.s2cr;
        (VOID)dagu_qcom::QcomAppsSmmu::ReadReg32(dagu_qcom::SmmuCbFrSynraOff(bh.bank),
                                                 &out->cbfrsynra);
        (VOID)dagu_qcom::QcomAppsSmmu::ReadReg32(
            out->cbBaseOff + bh.bank * (UINT32)dagu_qcom::kPageBytes + dagu_qcom::kSmmuCbActlr,
            &out->cbActlr);
        DaguWifiCbImage got;
        readCbImageFromSmmu(out->cbBaseOff, bh.bank, &got);
        recordCbImage(out, &got, 0u);
        out->ctxFailReg = DAGU_WIFI_CB_REG_NONE;
        out->stage = DAGU_WIFI_B_STAGE_ROUTE;
    } else {
        dagu_qcom::QcomSmmuTranslateReq req{};
        req.owner = dagu_qcom::QcomSmmuOwner::Wifi;
        req.streamId = (UINT16)DAGU_WIFI_EP_SID;
        req.streamMask = 0u;
        req.rootPa = rootPa;
        req.asid = (UINT16)DAGU_WIFI_SMMU_ASID;
        req.cbar = dagu_qcom::IoSmmuCbFormat::kCbarStage1Bypass;
        req.cba2r = dagu_qcom::IoSmmuCbFormat::kCba2rVa64;
        req.ttbcr2 = dagu_qcom::IoSmmuCbFormat::kTtbcr2Asid16Ps36;
        req.ttbcr = daguWifiSmmuCbTtbcr(out->t0sz);
        req.mair0 = dagu_qcom::IoSmmuCbFormat::kMair0Default;
        req.mair1 = dagu_qcom::IoSmmuCbFormat::kMair1Default;
        req.sctlr = dagu_qcom::IoSmmuCbFormat::kSctlrStage1Enable;
        req.s2crShcfg = dagu_qcom::kSmmuS2crShcfgNsh;
        req.clearActlrCpreAfterEnable = TRUE;   // MMU-500 errata 841119/826419
        req.preferHighSmr = FALSE;
        req.preferHighBank = TRUE;
        req.clearCacheLockIfSet = TRUE;
#if defined(DAGU_WIFI_HOSTED)
        req.tlbPollTries = DAGU_WIFI_SMMU_RB_POLLS;
#endif

        dagu_qcom::QcomSmmuTranslateHandle th{};
        dagu_qcom::QcomSmmuStatus st = dagu_qcom::QcomAppsSmmu::CreateTranslateDomain(req, &th);
        if ((st == dagu_qcom::QcomSmmuStatus::ReadbackMismatch) &&
            (th.failStage == dagu_qcom::QcomSmmuFailStage::WriteSmr)) {
            // phase-b-design.md §8.3: the GPU saw SMR writes read back 0 even after CACHE_LOCK was
            // cleared, so retry once with the PCIe TBU halted. The TBU is released again before
            // anything is judged -- leaving it halted stops translation for the whole segment.
            if (!mapWindow(hal, &w, DAGU_WIFI_WIN_TBU, DAGU_WIFI_TBU_BASE, DAGU_WIFI_TBU_SIZE,
                           false)) {
                return ctx.fail(DAGU_WIFI_B_STAGE_ROUTE, DAGU_WIFI_B_ERR_ROUTE);
            }
            volatile UINT32 *tbu = w.va[DAGU_WIFI_WIN_TBU];
            const UINT32 halt = regRead(hal, tbu, DAGU_WIFI_TBU_HALT_REG);
            regWrite(hal, tbu, DAGU_WIFI_TBU_HALT_REG, halt | DAGU_WIFI_TBU_HALT_BIT);
            out->tbuHalted = true;
            (VOID)pollBitSet(hal, tbu, DAGU_WIFI_TBU_ACK_REG, DAGU_WIFI_TBU_ACK_BIT,
                             DAGU_WIFI_TBU_POLLS);
            st = dagu_qcom::QcomAppsSmmu::CreateTranslateDomain(req, &th);
            regWrite(hal, tbu, DAGU_WIFI_TBU_HALT_REG, halt & ~DAGU_WIFI_TBU_HALT_BIT);
        }
        (VOID)dagu_qcom::QcomAppsSmmu::ReadReg32(dagu_qcom::kSmmuRegAcr, &out->acr);
        if (hadCacheLock && ((out->acr & DAGU_WIFI_SMMU_ACR_CACHE_LOCK) == 0u)) {
            out->cacheLockCleared = true;
        }

        if (st != dagu_qcom::QcomSmmuStatus::Ok) {
            if (th.slot != dagu_qcom::kSmmuInvalidSlot) {
                out->smrSlot = th.slot;
            }
            if (th.bank != dagu_qcom::kSmmuInvalidBank) {
                out->bank = th.bank;
            }
            if ((st == dagu_qcom::QcomSmmuStatus::CacheLock) ||
                (th.failStage == dagu_qcom::QcomSmmuFailStage::Adopt)) {
                return ctx.fail(DAGU_WIFI_B_STAGE_SMMU, DAGU_WIFI_B_ERR_SMMU);
            }
            if ((st == dagu_qcom::QcomSmmuStatus::NoFreeSmr) ||
                (st == dagu_qcom::QcomSmmuStatus::NoFreeBank) ||
                (st == dagu_qcom::QcomSmmuStatus::BusyBank)) {
                return ctx.fail(DAGU_WIFI_B_STAGE_SMMU, DAGU_WIFI_B_ERR_BANK);
            }
            if ((th.failStage == dagu_qcom::QcomSmmuFailStage::PreEnableVerify) ||
                (th.failStage == dagu_qcom::QcomSmmuFailStage::PostEnableVerify) ||
                (th.failStage == dagu_qcom::QcomSmmuFailStage::TlbSync)) {
                // Reconstruct the programmed CB image at the failure point (CreateTranslateDomain
                // already atomically restored the bank on rollback) and patch the failing field
                // with the exact readback reported by QcomAppsSmmu.
                const UINT64 wantTtbr0 = dagu_qcom::IoSmmuCbFormat::MakeTtbr0(req.asid, req.rootPa);
                DaguWifiCbImage diagImg;
                diagImg.cba2r = req.cba2r;
                diagImg.cbar = req.cbar;
                diagImg.ttbcr2 = req.ttbcr2;
                diagImg.ttbcr = req.ttbcr;
                diagImg.ttbr0 = wantTtbr0;
                diagImg.mair0 = req.mair0;
                diagImg.mair1 = req.mair1;
                diagImg.sctlr =
                    (th.failStage == dagu_qcom::QcomSmmuFailStage::PreEnableVerify) ? 0u
                                                                                    : req.sctlr;
                switch (th.failReg) {
                case dagu_qcom::QcomSmmuCbReg::Cba2r:  diagImg.cba2r = th.readVal; break;
                case dagu_qcom::QcomSmmuCbReg::Cbar:   diagImg.cbar = th.readVal; break;
                case dagu_qcom::QcomSmmuCbReg::Ttbcr2: diagImg.ttbcr2 = th.readVal; break;
                case dagu_qcom::QcomSmmuCbReg::Ttbcr:  diagImg.ttbcr = th.readVal; break;
                case dagu_qcom::QcomSmmuCbReg::Ttbr0:
                    if (th.wroteVal == (UINT32)(wantTtbr0 >> 32)) {
                        diagImg.ttbr0 = ((UINT64)th.readVal << 32) | (wantTtbr0 & 0xFFFFFFFFULL);
                    } else {
                        diagImg.ttbr0 = (wantTtbr0 & 0xFFFFFFFF00000000ULL) | (UINT64)th.readVal;
                    }
                    break;
                case dagu_qcom::QcomSmmuCbReg::Mair0:  diagImg.mair0 = th.readVal; break;
                case dagu_qcom::QcomSmmuCbReg::Sctlr:  diagImg.sctlr = th.readVal; break;
                default: break;
                }
                recordCbImage(out, &diagImg, th.toleratedMask);
                if (th.failStage == dagu_qcom::QcomSmmuFailStage::TlbSync) {
                    out->ctxFailReg = DAGU_WIFI_CB_REG_NONE;
                    out->ctxDrainStuck = true;
                } else {
                    out->ctxFailReg = mapQcomCbRegToWifi(th.failReg);
                    out->ctxFailWrote = th.wroteVal;
                    out->ctxFailRead = th.readVal;
                }
                return ctx.fail(DAGU_WIFI_B_STAGE_CTX, DAGU_WIFI_B_ERR_CTX);
            }
            return ctx.fail(DAGU_WIFI_B_STAGE_ROUTE, DAGU_WIFI_B_ERR_ROUTE);
        }

        ctx.smmuTranslateActive = true;
        ctx.smmuHandle = th;
        out->smrSlot = th.slot;
        out->bank = th.bank;
        out->smr = th.smr;
        out->s2cr = th.s2cr;
        out->cbfrsynra = th.cbfrsynra;
        out->cbActlr = th.actlrReadback;

        DaguWifiCbImage got;
        readCbImageFromSmmu(out->cbBaseOff, th.bank, &got);
        recordCbImage(out, &got, th.toleratedMask);
        out->ctxFailReg = DAGU_WIFI_CB_REG_NONE;
        out->stage = DAGU_WIFI_B_STAGE_ROUTE;
    }

    // ---- 7. BAR0: sizing, assignment, MEM_SPACE only ---------------------------------------
    out->stage = DAGU_WIFI_B_STAGE_BAR;
    {
        // 7a. Size probe. Save, write all ones, read the implementation mask, restore.
        const UINT32 saved = regRead(hal, cfg, DAGU_WIFI_CFG_BAR0);
        regWrite(hal, cfg, DAGU_WIFI_CFG_BAR0, 0xFFFFFFFFu);
        out->bar0Mask = regRead(hal, cfg, DAGU_WIFI_CFG_BAR0);
        regWrite(hal, cfg, DAGU_WIFI_CFG_BAR0, saved);
        out->bar0Size = daguWifiBarSize(out->bar0Mask);
        if ((out->bar0Size == 0u) || (out->bar0Size > DAGU_WIFI_BAR0_SIZE)) {
            // No decoder at all, or a window bigger than the aperture we reserved for it.
            return ctx.fail(DAGU_WIFI_B_STAGE_BAR, DAGU_WIFI_B_ERR_BAR);
        }

        // 7b. Assign. 0x61000004 for a 64-bit memory BAR, 0x61000000 for a 32-bit one.
        const UINT32 assigned = daguWifiBarAssignValue(DAGU_WIFI_BAR0_BASE, out->bar0Mask);
        regWrite(hal, cfg, DAGU_WIFI_CFG_BAR0, assigned);
        if (daguWifiBarIs64(out->bar0Mask)) {
            regWrite(hal, cfg, DAGU_WIFI_CFG_BAR0_HIGH, 0u);
        }
        ctx.barTouched = true;
        out->bar0Assigned = regRead(hal, cfg, DAGU_WIFI_CFG_BAR0);
        if (out->bar0Assigned != assigned) {
            return ctx.fail(DAGU_WIFI_B_STAGE_BAR, DAGU_WIFI_B_ERR_BAR);
        }

        // 7c. MEM_SPACE only. BUS_MASTER is explicitly cleared as well, and then required to read
        // back clear: Phase C owns the moment the endpoint may master.
        const UINT32 command = regRead(hal, cfg, DAGU_WIFI_CFG_COMMAND) & 0xFFFFu;
        regWrite(hal, cfg, DAGU_WIFI_CFG_COMMAND,
                 (command & ~DAGU_WIFI_DBI_COMMAND_BUS_MASTER) | DAGU_WIFI_DBI_COMMAND_MEM_SPACE);
        out->epCommand = regRead(hal, cfg, DAGU_WIFI_CFG_COMMAND);
        if (((out->epCommand & DAGU_WIFI_DBI_COMMAND_MEM_SPACE) == 0u) ||
            ((out->epCommand & DAGU_WIFI_DBI_COMMAND_BUS_MASTER) != 0u)) {
            return ctx.fail(DAGU_WIFI_B_STAGE_BAR, DAGU_WIFI_B_ERR_BAR);
        }

        // 7d. iATU outbound region 1: the CPU-side BAR0 window maps 1:1 onto the wire, and it is
        // sized by the size the *endpoint* decoded (bar0Size), never by the aperture constant. The
        // QCA6390 answers 1 MiB here; a 16 MiB region would forward CPU accesses over
        // [BAR0_BASE + 1 MiB, + 16 MiB) to an endpoint that does not decode them, which is a
        // completer abort at best. The register window we map below is the same byte count, so
        // neither side of the mapping can name a byte the other does not have.
        DaguWifiIatuRegion region;
        daguWifiIatuBuildMem(&region, 1u, DAGU_WIFI_BAR0_BASE, out->bar0Size,
                             DAGU_WIFI_BAR0_BASE);
        regWrite(hal, atu, daguWifiIatuRegOffset(1u, DAGU_WIFI_ATU_LOWER_BASE), region.lowerBase);
        regWrite(hal, atu, daguWifiIatuRegOffset(1u, DAGU_WIFI_ATU_UPPER_BASE), region.upperBase);
        regWrite(hal, atu, daguWifiIatuRegOffset(1u, DAGU_WIFI_ATU_LOWER_LIMIT), region.lowerLimit);
        regWrite(hal, atu, daguWifiIatuRegOffset(1u, DAGU_WIFI_ATU_UPPER_LIMIT), region.upperLimit);
        regWrite(hal, atu, daguWifiIatuRegOffset(1u, DAGU_WIFI_ATU_LOWER_TARGET),
                 region.lowerTarget);
        regWrite(hal, atu, daguWifiIatuRegOffset(1u, DAGU_WIFI_ATU_UPPER_TARGET),
                 region.upperTarget);
        regWrite(hal, atu, daguWifiIatuRegOffset(1u, DAGU_WIFI_ATU_CR1), region.cr1);
        regWrite(hal, atu, daguWifiIatuRegOffset(1u, DAGU_WIFI_ATU_CR2), region.cr2);
        ctx.atuInstalled = true;
        const UINT32 cr2Offset = daguWifiIatuRegOffset(1u, DAGU_WIFI_ATU_CR2);
        BOOL atuEnabled = false;
        for (UINT32 i = 0u; i < kAtuPolls; i++) {
            if ((regRead(hal, atu, cr2Offset) & DAGU_WIFI_ATU_REGION_ENABLE) != 0u) {
                atuEnabled = true;
                break;
            }
            hal->delayUs(hal->ctx, kAtuPollUs);
        }
        out->atuCr2 = regRead(hal, atu, cr2Offset);
        if (!atuEnabled) {
            return ctx.fail(DAGU_WIFI_B_STAGE_BAR, DAGU_WIFI_B_ERR_BAR);
        }

        // 7e. Root port forwarding window. Same formula the vendor driver uses, over the whole MEM
        // aperture, so BAR0 and anything Phase C maps later are both covered.
        const UINT32 memWin = daguWifiMemBaseLimit(DAGU_WIFI_MEM_BASE, DAGU_WIFI_MEM_SIZE);
        regWrite(hal, dbi, DAGU_WIFI_DBI_MEM_BASE_LIMIT, memWin);
        out->rpMemWin = regRead(hal, dbi, DAGU_WIFI_DBI_MEM_BASE_LIMIT);
        if (out->rpMemWin != memWin) {
            return ctx.fail(DAGU_WIFI_B_STAGE_BAR, DAGU_WIFI_B_ERR_BAR);
        }
    }

    // ---- 8. MHI / BHI first read -----------------------------------------------------------
    out->stage = DAGU_WIFI_B_STAGE_MHI;
    {
        const UINT32 mapBytes = out->bar0Size;
        if (!mapWindow(hal, &w, DAGU_WIFI_WIN_BAR0, DAGU_WIFI_BAR0_BASE, mapBytes, true)) {
            return ctx.fail(DAGU_WIFI_B_STAGE_MHI, DAGU_WIFI_B_ERR_MAP);
        }
        volatile UINT32 *bar = w.va[DAGU_WIFI_WIN_BAR0];

        // Fixed order, REGLEN first: every other offset is meaningless until REGLEN says the MHI
        // block is real, and dereferencing BHIOFF first is how a probe walks past the BAR. Note the
        // offsets are bounded by mapBytes, not by REGLEN: on this chip BHI starts *at* REGLEN.
        DaguWifiMhiValues mhi;
        mhi.reglen = regRead(hal, bar, DAGU_WIFI_MHI_REGLEN);
        mhi.ver = regRead(hal, bar, DAGU_WIFI_MHI_VER);
        mhi.cfg = regRead(hal, bar, DAGU_WIFI_MHI_CFG);
        mhi.chdb = regRead(hal, bar, DAGU_WIFI_MHI_CHDBOFF);
        mhi.erdb = regRead(hal, bar, DAGU_WIFI_MHI_ERDBOFF);
        mhi.bhi = regRead(hal, bar, DAGU_WIFI_MHI_BHIOFF);
        mhi.bhie = regRead(hal, bar, DAGU_WIFI_MHI_BHIEOFF);
        mhi.ctrl = regRead(hal, bar, DAGU_WIFI_MHI_CTRL);
        mhi.status = regRead(hal, bar, DAGU_WIFI_MHI_STATUS);
        out->mhiReglen = mhi.reglen;
        out->mhiVer = mhi.ver;
        out->mhiCfg = mhi.cfg;
        out->mhiChdb = mhi.chdb;
        out->mhiErdb = mhi.erdb;
        out->mhiBhi = mhi.bhi;
        out->mhiBhie = mhi.bhie;
        out->mhiCtrl = mhi.ctrl;
        out->mhiStatus = mhi.status;

        UINT32 fail = daguWifiMhiFailMask(&mhi, mapBytes);
        out->mhiFail = fail;
        if ((fail & DAGU_WIFI_MHI_FAIL_LAYOUT) != 0u) {
            // Do not read the BHI block: its offset is not trustworthy yet. `mhiRecorded` stays
            // false so the `bmhi` line reports the BHI fields as not measured instead of zero --
            // the `v67 bv=0x00000000` line was exactly this case and read like a chip answer.
            return ctx.fail(DAGU_WIFI_B_STAGE_MHI, DAGU_WIFI_B_ERR_MHI);
        }

        // The layout held, so the offsets are inside the mapped aperture and the block can be read.
        out->mhiRecorded = true;
        const UINT32 bhiMinor = regRead(hal, bar, mhi.bhi + DAGU_WIFI_BHI_VER_MINOR);
        const UINT32 bhiMajor = regRead(hal, bar, mhi.bhi + DAGU_WIFI_BHI_VER_MAJOR);
        out->bhiMinor = bhiMinor;
        out->bhiMajor = bhiMajor;
        out->bhiVer = daguWifiBhiVerCompose(bhiMinor, bhiMajor);
        out->bhiExecEnv = regRead(hal, bar, mhi.bhi + DAGU_WIFI_BHI_EXECENV);
        out->bhiStatus = regRead(hal, bar, mhi.bhi + DAGU_WIFI_BHI_STATUS);
        if (((out->bhiStatus >> DAGU_WIFI_BHI_STATUS_SHIFT) & 0x3u) ==
            DAGU_WIFI_BHI_STATUS_ERROR) {
            out->bhiErrCode = regRead(hal, bar, mhi.bhi + DAGU_WIFI_BHI_ERRCODE);
        }
        fail |= daguWifiBhiFailMask(bhiMinor, bhiMajor, out->bhiExecEnv, out->bhiStatus);
        out->mhiFail = fail;
        if (!daguWifiMhiPassed(fail)) {
            return ctx.fail(DAGU_WIFI_B_STAGE_MHI, DAGU_WIFI_B_ERR_MHI);
        }
    }

    // ---- 9. MSI: the arena-tail sink, 4 vectors (or poll), ASPM off -------------------------
    out->stage = DAGU_WIFI_B_STAGE_MSI;
    {
        // The capability walk runs *before* the sink is allocated, because the walk decides how wide
        // the sink's address may be: a 32-bit Message Address would truncate anything at or above
        // 4 GiB, a 64-bit one carries it. On a machine whose free memory starts above 4 GiB that
        // order is the difference between "MSI configured" and berr=-26 at the last stage -- the same
        // class of failure as the arena's.
        UINT32 cap = regRead(hal, cfg, DAGU_WIFI_CFG_CAPABILITY) & 0xFFu;
        UINT32 msiCap = 0u;
        UINT32 pcieCap = 0u;
        for (UINT32 guard = 0u; (cap >= DAGU_WIFI_CFG_FIRST_CAP) && (guard < DAGU_WIFI_MSI_CAP_WALK_GUARD);
             guard++) {
            const UINT32 word = regRead(hal, cfg, cap);
            const UINT32 id = word & 0xFFu;
            const UINT32 next = (word >> 8) & 0xFFu;
            if ((id == DAGU_WIFI_MSI_CAP_ID) && (msiCap == 0u)) {
                msiCap = cap;
            } else if ((id == DAGU_WIFI_PCIE_CAP_ID) && (pcieCap == 0u)) {
                pcieCap = cap;
            }
            if ((next == 0u) || (next == cap)) {
                break;
            }
            cap = next;
        }
        out->msiCapOff = msiCap;
        if (msiCap == 0u) {
            out->msiFail = DAGU_WIFI_MSI_FAIL_CAP;
            return ctx.fail(DAGU_WIFI_B_STAGE_MSI, DAGU_WIFI_B_ERR_MSI);
        }

        // ASPM off first: MHI firmware download does not tolerate L0s/L1 entry.
        if (pcieCap != 0u) {
            const UINT32 linkCtrl = regRead(hal, cfg, pcieCap + DAGU_WIFI_PCIE_CAP_LINK_CTRL);
            regWrite(hal, cfg, pcieCap + DAGU_WIFI_PCIE_CAP_LINK_CTRL,
                     linkCtrl & ~DAGU_WIFI_PCIE_LINK_CTRL_ASPM_MASK);
            if ((regRead(hal, cfg, pcieCap + DAGU_WIFI_PCIE_CAP_LINK_CTRL) &
                 DAGU_WIFI_PCIE_LINK_CTRL_ASPM_MASK) != 0u) {
                out->msiFail |= DAGU_WIFI_MSI_FAIL_ASPM;
            }
        }

        const UINT32 capWord = regRead(hal, cfg, msiCap);
        // Where the sink is: the last 4 KiB of the arena, not an allocation.
        //
        // `v68`'s `berr=-26` line was `balloc which=msi_sink sz=0x00001000 tries=2/2
        // mask=0x0000000ffffff000 bits=36 lastpa=0x022252a000`. The mask did *not* reject that block
        // -- 0x022252a000 fits 36 bits -- the sink's own limit did, because this chip's MSI
        // capability is a 32-bit one and 0x022252a000 is above 4 GiB. The allocation was asking the
        // machine for a page it could never have handed to the endpoint anyway. Carving the sink out
        // of the arena answers both halves at once: no allocation to refuse, the page is inside the
        // stage-1 map so the MSI write is translated like every other DMA once C1-1 sets BUS_MASTER
        // instead of being the one access that would fault -- and through the fixed window its
        // *device* address is 0xA07FF000, which the 32-bit capability can actually name.
        UINT64 sinkPa = daguWifiArenaTailPa(out->arenaPa, out->arenaSegs, out->arenaPageBytes);
        volatile UINT32 *sinkVa = nullptr;
        if ((sinkPa != 0u) && (ctx.arenaSegs != 0u)) {
            const UINT32 lastUnit = ctx.arenaSegs - 1u;
            // The last unit is `arenaSegBytes` long and the sink is its final page, so the CPU view
            // is the unit's base plus the same delta. Both sides are derived from one subtraction.
            sinkVa = ctx.arenaVa[lastUnit] +
                     ((ctx.arenaSegBytes - DAGU_WIFI_MSI_SINK_BYTES) / 4u);
        } else {
            // B-1 only: pass-through has no arena, so the sink is an ordinary page again. A refusal
            // is not fatal here -- nothing is translated in B-1 and the endpoint can be left
            // interrupt-free (msi=poll) -- but it is recorded, so a B-1 run on a machine with no
            // free page says why the sink is missing instead of failing the whole phase.
            const UINT64 sinkLimit = DAGU_WIFI_PT_MAX_PA;
            if (ctx.allocate(DAGU_WIFI_ALLOC_MSI_SINK, DAGU_WIFI_MSI_SINK_BYTES, sinkLimit,
                             &sinkPa, &sinkVa)) {
                ctx.sinkVa = sinkVa;
                ctx.sinkBytes = DAGU_WIFI_MSI_SINK_BYTES;
            } else {
                sinkPa = 0u;
                sinkVa = nullptr;
            }
        }
        // The address the *capability* gets is the device-visible one: dmaBase + the sink's offset
        // inside the arena. In B-2 that is 0xA07FF000 -- below 4 GiB, so a 32-bit Message Address
        // can name it even when the memory behind it is at 0x156b00000. In B-1 there is no map, the
        // sink is its own page and the two numbers are the same.
        const UINT64 sinkDma = (out->dmaBase != 0u)
                                   ? (out->dmaBase + (UINT64)out->arenaSegs * out->arenaPageBytes -
                                      DAGU_WIFI_MSI_SINK_BYTES)
                                   : sinkPa;
        out->msiSinkPa = sinkPa;
        out->msiSinkDma = sinkDma;
        if (sinkVa != nullptr) {
            (VOID)zeroWords(sinkVa, DAGU_WIFI_MSI_SINK_BYTES);
            // The device writes here, so the page has to be at the point of coherency before the
            // capability is armed; a stale clean line would eat the first vector.
            if (hal->flush != nullptr) {
                hal->flush(hal->ctx, sinkPa, DAGU_WIFI_MSI_SINK_BYTES);
            }
        }
        // Message Data lives at +0xC for a 64-bit capability (after the high address) and at +0x8
        // for a 32-bit one (where the high address would be). One offset, used for the write *and*
        // the readback, so the two can never disagree.
        const UINT32 dataOff = daguWifiMsiIs64(capWord) ? DAGU_WIFI_MSI_CAP_DATA
                                                        : DAGU_WIFI_MSI_CAP_DATA32;
        if ((sinkVa != nullptr) && daguWifiMsiAddrFits(capWord, sinkDma)) {
            const UINT32 addrLo = (UINT32)(sinkDma & 0xFFFFFFFFu);
            const UINT32 addrHi = (UINT32)(sinkDma >> 32);
            regWrite(hal, cfg, msiCap + DAGU_WIFI_MSI_CAP_ADDR, addrLo);
            if (daguWifiMsiIs64(capWord)) {
                regWrite(hal, cfg, msiCap + DAGU_WIFI_MSI_CAP_ADDR_HIGH, addrHi);
            }
            regWrite(hal, cfg, msiCap + dataOff, 0u);
            regWrite(hal, cfg, msiCap,
                     daguWifiMsiControlValue(capWord, DAGU_WIFI_MSI_MME_EXPONENT, true));
            out->msiMode = DAGU_WIFI_MSI_MODE_ARMED;
            out->msiAddrLo = regRead(hal, cfg, msiCap + DAGU_WIFI_MSI_CAP_ADDR);
            out->msiAddrHi = daguWifiMsiIs64(capWord)
                                 ? regRead(hal, cfg, msiCap + DAGU_WIFI_MSI_CAP_ADDR_HIGH)
                                 : 0u;
            out->msiData = regRead(hal, cfg, msiCap + dataOff);
            out->msiControl = regRead(hal, cfg, msiCap);
            if (out->msiAddrLo != addrLo) {
                out->msiFail |= DAGU_WIFI_MSI_FAIL_ADDR;
            }
            if (!daguWifiMsiControlEnabled(out->msiControl, DAGU_WIFI_MSI_MME_EXPONENT)) {
                out->msiFail |= DAGU_WIFI_MSI_FAIL_CONTROL;
            }
        } else {
            // Not representable (or no page at all): leave the capability *disabled* and say so.
            // Writing the low 32 bits of an address above 4 GiB would turn every vector into a wild
            // DMA write to whatever lives at that truncated address -- the one failure mode that is
            // worse than no interrupt at all. C-1 polls BHI/BHIe status and the MHI event rings, so
            // a polled endpoint is a working endpoint for the whole of C-1.
            regWrite(hal, cfg, msiCap,
                     daguWifiMsiControlValue(capWord, DAGU_WIFI_MSI_MME_EXPONENT, false));
            out->msiMode = DAGU_WIFI_MSI_MODE_POLL;
            out->msiAddrLo = regRead(hal, cfg, msiCap + DAGU_WIFI_MSI_CAP_ADDR);
            out->msiAddrHi = 0u;
            out->msiData = 0u;
            out->msiControl = regRead(hal, cfg, msiCap);
            if (((out->msiControl >> 16) & DAGU_WIFI_MSI_ENABLE) != 0u) {
                // The only way this can be set is a capability that refuses to disable: that *is* a
                // failure, because the endpoint would then signal with no legal address.
                out->msiFail |= DAGU_WIFI_MSI_FAIL_CONTROL;
            }
        }
        if (out->msiFail != DAGU_WIFI_MSI_FAIL_NONE) {
            return ctx.fail(DAGU_WIFI_B_STAGE_MSI, DAGU_WIFI_B_ERR_MSI);
        }
    }

    // ---- 10. Done --------------------------------------------------------------------------
    // Re-read sGFSR: the pass criterion includes "no global fault at exit". The page tables, the
    // arena and the sink stay allocated on purpose -- the CB points at the root table, so Phase C
    // must find them where Phase B left them.
    (VOID)dagu_qcom::QcomAppsSmmu::ReadReg32(dagu_qcom::kSmmuRegGfsr, &out->gfsr);
    unmapAll(hal, &w);
    out->stage = DAGU_WIFI_B_STAGE_DONE;
    out->error = DAGU_WIFI_B_ERR_NONE;
    return DAGU_WIFI_B_ERR_NONE;
}

// =============================================================================================
// Kernel binding: console surface for `wifi.phaseb`, and the HAL hooks Phase B needs on top of
// Phase A's six. Excluded from the host build, which links daguWifiPhaseBRun() directly.
// =============================================================================================
#if !defined(DAGU_WIFI_HOSTED)

namespace {

// One map per window plus the DMA allocations the run owns. Kept in .bss and reused across the
// single Phase B attempt of a boot; on success the allocations stay here for Phase C.
// One descriptor per allocation: the *descriptor* is the lifetime token now that the memory comes
// from IOBufferMemoryDescriptor, and `addr` is only the lookup key freeDma() gets handed.
struct BDmaSlot {
    VOID                     *addr;
    IOBufferMemoryDescriptor *desc;
    UINT32                    bytes;
};

struct BDma {
    BDmaSlot slot[DAGU_WIFI_PHASEB_DMA_SLOTS];   // pool pages + arena segments (+ a B-1 sink page)
    UINT32   count;
};

struct BPhaseState {
    DaguWifiPhaseBResult result;
    UINT32               init;
    UINT32               run;
    BWindows             windows;
    BDma                 dma;
};

// .bss, zero-initialised, no constructor: this TU must not add a static initialiser to the kext.
BPhaseState gPhaseB;

// The HAL's ctx is the whole state: the map tokens for the windows and the DMA allocations it owns.
BWindows *windowsOf(VOID *ctx)
{
    BPhaseState *state = static_cast<BPhaseState *>(ctx);

    return (state == nullptr) ? nullptr : &state->windows;
}

BOOL kernelMap(VOID *ctx, UINT32 window, UINT64 phys, UINT32 size, volatile UINT32 **va)
{
    BWindows *windows = windowsOf(ctx);
    IOMemoryMap **token;

    if ((windows == nullptr) || (va == nullptr) || (window >= DAGU_WIFI_WIN_COUNT)) {
        return false;
    }
    if (windows->mapped[window] && (windows->va[window] != nullptr)) {
        *va = windows->va[window];
        return true;
    }
    token = reinterpret_cast<IOMemoryMap **>(&windows->token[window]);
    IOMemoryDescriptor *memory = IOMemoryDescriptor::withPhysicalAddress(
        (IOPhysicalAddress)phys, (IOByteCount)size, kIODirectionNone);
    if (memory == nullptr) {
        return false;
    }
    IOMemoryMap *mapping = memory->map(kIOMapAnywhere | kIOMapInhibitCache);
    memory->release();
    if (mapping == nullptr) {
        return false;
    }
    volatile UINT32 *base = reinterpret_cast<volatile UINT32 *>(mapping->getVirtualAddress());
    if (base == nullptr) {
        mapping->release();
        return false;
    }
    *token = mapping;   // the map object is the mapping's lifetime token
    windows->va[window] = base;
    windows->mapped[window] = true;
    *va = base;
    return true;
}

VOID kernelUnmap(VOID *ctx, UINT32 window)
{
    BWindows *windows = windowsOf(ctx);

    if ((windows == nullptr) || (window >= DAGU_WIFI_WIN_COUNT)) {
        return;
    }
    IOMemoryMap *mapping = reinterpret_cast<IOMemoryMap *>(windows->token[window]);
    if (mapping != nullptr) {
        mapping->release();
        windows->token[window] = nullptr;
    }
    windows->mapped[window] = false;
    windows->va[window] = nullptr;
}


BOOL kernelMapWc(VOID *ctx, UINT32 window, UINT64 phys, UINT32 size, volatile UINT32 **va)
{
    BWindows *windows = windowsOf(ctx);
    IOMemoryMap **token;

    if ((windows == nullptr) || (va == nullptr) || (window >= DAGU_WIFI_WIN_COUNT)) {
        return false;
    }
    if (windows->mapped[window] && (windows->va[window] != nullptr)) {
        *va = windows->va[window];
        return true;
    }
    token = reinterpret_cast<IOMemoryMap **>(&windows->token[window]);
    IOMemoryDescriptor *memory = IOMemoryDescriptor::withPhysicalAddress(
        (IOPhysicalAddress)phys, (IOByteCount)size, kIODirectionNone);
    if (memory == nullptr) {
        return false;
    }
    IOMemoryMap *mapping = memory->map(kIOMapAnywhere | kIOMapWriteCombineCache);
    memory->release();
    if (mapping == nullptr) {
        return false;
    }
    volatile UINT32 *base = reinterpret_cast<volatile UINT32 *>(mapping->getVirtualAddress());
    if (base == nullptr) {
        mapping->release();
        return false;
    }
    *token = mapping;
    windows->va[window] = base;
    windows->mapped[window] = true;
    *va = base;
    return true;
}


UINT32 kernelRead32(VOID *, volatile UINT32 *base, UINT32 offset)
{
    return (base == nullptr) ? 0u : base[offset / 4u];
}

VOID kernelWrite32(VOID *, volatile UINT32 *base, UINT32 offset, UINT32 value)
{
    if (base == nullptr) {
        return;
    }
    base[offset / 4u] = value;
    // Device registers: the sequence is the contract, so each store must have left the CPU before
    // the next one is issued (page-table publishes and the CB image both depend on it).
    __asm__ volatile("dsb sy" ::: "memory");
}

VOID kernelDelayUs(VOID *, UINT32 us)
{
    IODelay(us);
}

VOID kernelSleepMs(VOID *, UINT32 ms)
{
    IOSleep(ms);
}

// Clean [pa, pa + bytes) to the point of coherency: `dc civac` + `dsb sy` over the kernel's linear
// alias of each page -- the sequence package/Audio/dsp/DaguAdspLoad.cpp:cleanToPoc() and
// package/Adreno650/zap/A650Zap.cpp:CleanToPoc() already run on this kernel, with the line size from
// CTR_EL0.
//
// This used to be a `withPhysicalAddress(...)->complete(kIODirectionOut)` pair. complete() is the
// parse half of a prepared transfer, not a documented cache flush, and the page tables are the
// worst possible place to leave that ambiguous: the SMMU walks them *non-cacheably* (CB TTBCR /
// coherent_walk=0), so a descriptor left in a table's cache line is a walker that reads zeros and
// reports a translation fault through a perfectly built table. The arena flush that follows SCTLR.M
// has the same requirement, and it is the one D1 measured (`sbl0`).
//
// The alias covers the kernel's DRAM window only: phystokv() panics outside [gPhysBase, gPhysBase +
// gPhysSize), and a page there is device memory mapped uncached -- no cache line to clean, skipped.
// One `dsb sy` closes the sweep, before the store (SCTLR.M, the doorbell) that publishes this memory.
VOID kernelFlush(VOID *, UINT64 pa, UINT32 bytes)
{
    // Only the *start* has to be page-aligned (every caller hands over a page-aligned allocation);
    // a length that does not end on a boundary still gets its last page cleaned, since cleaning a
    // whole line is what the maintenance does anyway.
    if ((pa == 0u) || (bytes == 0u) ||
        ((pa & (UINT64)(DAGU_WIFI_PT_PAGE_BYTES - 1u)) != 0u)) {
        return;
    }
    UINT64 ctr = 0u;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const UINTN line = (UINTN)4u << ((UINT32)(ctr >> 16) & 15u);
    if ((line == 0u) || (line > (UINTN)DAGU_WIFI_PT_PAGE_BYTES)) {
        return;
    }
    for (UINT64 offset = 0u; offset < (UINT64)bytes; offset += (UINT64)DAGU_WIFI_PT_PAGE_BYTES) {
        const UINT64 page = pa + offset;
        if ((page < gPhysBase) || ((page - gPhysBase) >= gPhysSize)) {
            continue;
        }
        const ADDRESS alias = (ADDRESS)phystokv(page);
        if (alias == 0u) {
            continue;
        }
        for (ADDRESS at = alias; at < alias + (ADDRESS)DAGU_WIFI_PT_PAGE_BYTES; at += line) {
            __asm__ volatile("dc civac, %0" ::"r"(at) : "memory");
        }
    }
    __asm__ volatile("dsb sy" ::: "memory");
}
// Physically contiguous, page-aligned, and *bounded by physMask*.
//
// This is the fix for `bstg=4 berr=-26`. The old call was IOMallocContiguous(size, align, &phys),
// which is kmem_alloc_contig() with no upper bound: on a 6 GiB machine it happily returns a block
// above 4 GiB, which no identity map under T0SZ=32 can express, and the run's four retries all
// re-asked the same unbounded question, so all four got the same kind of answer. It is also
// deprecated in this XNU in favour of exactly the API used here.
//
// inTaskWithPhysicalMask() takes the contiguity requirement *and* an address bound, and enforces the
// bound inside contigmalloc's page search rather than after the fact (the same call this repo
// already uses for the ADSP blob, the tone buffer and the USB rings -- see
// package/Audio/dsp/DaguAdspLoad.cpp and package/UsbDagu/DaguUsbCdc.cpp). With
// 0x00000000FFFFF000 the block is guaranteed to end below 4 GiB, so the identity map's geometry is
// satisfied by construction; the 36-bit fallback mask does the same for T0SZ=28.
//
// The descriptor is kept in the slot: it owns the memory, so freeDma() releases it and nothing else
// can free memory this HAL still believes in.
BOOL kernelAllocDma(VOID *ctx, UINT32 bytes, UINT32 align, UINT64 physMask, UINT64 *pa,
                    volatile UINT32 **va)
{
    BDma *dma = &static_cast<BPhaseState *>(ctx)->dma;

    if ((dma == nullptr) || (pa == nullptr) || (va == nullptr) || (bytes == 0u) ||
        (physMask == 0u) || (align > DAGU_WIFI_PT_PAGE_BYTES) ||
        (dma->count >= ARRAY_SIZE(dma->slot))) {
        return false;
    }
    IOBufferMemoryDescriptor *desc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task,
        (IOOptionBits)(kIODirectionInOut) | (IOOptionBits)kIOMemoryPhysicallyContiguous,
        (IOByteCount)bytes, (mach_vm_address_t)physMask);
    if (desc == nullptr) {
        return false;
    }
    if (desc->prepare() != kIOReturnSuccess) {
        desc->release();
        return false;
    }
    IOByteCount segment = 0u;
    const UINT64 phys = (UINT64)desc->getPhysicalSegment(0, &segment);
    void *addr = desc->getBytesNoCopy();
    // Belt and braces: the bound is checked on what came back, so an allocator that ignores the mask
    // shows up as a failed allocation here instead of as a map that claims an address it cannot
    // reach. The segment length check is what proves the block really is contiguous.
    if ((addr == nullptr) || (phys == 0u) || (segment < (IOByteCount)bytes) ||
        ((phys & ~physMask) != 0u)) {
        (VOID)desc->complete();
        desc->release();
        return false;
    }
    dma->slot[dma->count].addr = addr;
    dma->slot[dma->count].desc = desc;
    dma->slot[dma->count].bytes = bytes;
    dma->count++;
    *pa = phys;
    *va = reinterpret_cast<volatile UINT32 *>(addr);
    return true;
}

VOID kernelFreeDma(VOID *ctx, volatile UINT32 *va, UINT32 bytes)
{
    BDma *dma = &static_cast<BPhaseState *>(ctx)->dma;
    void *addr = reinterpret_cast<void *>(const_cast<UINT32 *>(va));
    // `bytes` is part of the HAL contract (the host model needs it to free); the kernel side frees
    // through the descriptor it kept, so the size is not needed here.
    (VOID)bytes;
    if ((dma == nullptr) || (addr == nullptr)) {
        return;
    }
    for (UINT32 i = 0u; i < dma->count; i++) {
        if (dma->slot[i].addr != addr) {
            continue;
        }
        IOBufferMemoryDescriptor *desc = dma->slot[i].desc;
        if (desc != nullptr) {
            // complete() is the pair of prepare(); it is also what makes the memory's cache state
            // ours again before the descriptor goes away.
            (VOID)desc->complete();
            desc->release();
        }
        for (UINT32 j = i + 1u; j < dma->count; j++) {
            dma->slot[j - 1u] = dma->slot[j];
        }
        dma->count--;
        dma->slot[dma->count].addr = nullptr;
        dma->slot[dma->count].desc = nullptr;
        dma->slot[dma->count].bytes = 0u;
        return;
    }
}

// Open this module's own I/W/E bits without disturbing a sibling TAG_WIFI sub-module, then let
// dagu-log-wifi-{v,d,i,w,e} override per level -- the package/Common DebugUtil v2 contract.
VOID openLogBits(VOID)
{
    constexpr UINT64 kOwn = DEBUGUTIL_SUB_BIT(WIFI_CORE);
    constexpr UINT32 kLevels = MASK_I | MASK_W | MASK_E;

    for (UINT32 lvl = LVL_V; lvl < LVL_COUNT; lvl++) {
        if ((kLevels & (1u << lvl)) == 0u) {
            continue;
        }
        const LevelIdx level = static_cast<LevelIdx>(lvl);
        DebugUtil::SetMask(TAG_WIFI, level, DebugUtil::GetMask(TAG_WIFI, level) | kOwn);
    }
    DebugUtil::ApplyBootArgs(TAG_WIFI, MASK_ALL);
}

VOID emitLine(VOID (*emit)(VOID *ctx, const CHAR8 *str), VOID *ctx, const CHAR8 *text)
{
    if ((emit == nullptr) || (text == nullptr)) {
        return;
    }
    emit(ctx, text);
    emit(ctx, "\r\n");
}

// The bank-scan diagnosis, on the failure path only (a successful run reports ncb/nsmr on the
// summary line and needs nothing else). Printed to both the kernel log and the console, because the
// bring-up session usually reads one or the other.
VOID logAndEmitBankScan(VOID (*emit)(VOID *ctx, const CHAR8 *str), VOID *ctx)
{
    const DaguWifiPhaseBResult &r = gPhaseB.result;

    if (!r.attempted) {
        return;   // the gate refused: nothing was read, so there is nothing to report
    }
    CHAR8 scan[DAGU_WIFI_PHASEB_SCAN_LINE_MAX];

    daguWifiFormatPhaseBBankScan(&r, scan, sizeof(scan));
    LOG_WARN(TAG_WIFI, WIFI_CORE, "phase B bank scan %s\n", scan);

    CHAR8 text[DAGU_WIFI_PHASEB_SCAN_LINE_MAX + 32];
    DaguWifiText t;

    daguWifiTextReset(&t, text, sizeof(text));
    daguWifiTextAppend(&t, "[wifi] phase B bank scan ");
    daguWifiTextAppend(&t, scan);
    emitLine(emit, ctx, text);
}

// The context-bank diagnosis. Same contract as the bank scan -- failure path, kernel log plus
// console -- because `bstg=5 berr=-28` is the one number that used to name neither a register nor a
// value, and the next boot should not need a bisect to find out which of the eight refused.
// On a *successful* run the line is only echoed to the kernel log when the IP deviated in a
// documented way (SCTLR.ASIDPNE, TTBCR2.TBI), so a masked pass is still visible without putting a
// second line on every good boot's console.
VOID logAndEmitCtx(VOID (*emit)(VOID *ctx, const CHAR8 *str), VOID *ctx, BOOL warn)
{
    const DaguWifiPhaseBResult &r = gPhaseB.result;

    if (!r.ctxRecorded) {
        return;   // the stage was never reached: no bank was touched, so there is nothing to say
    }
    if (!warn && (r.ctxTolerated == 0u)) {
        return;
    }
    CHAR8 ctxLine[DAGU_WIFI_PHASEB_CTX_LINE_MAX];

    daguWifiFormatPhaseBCtx(&r, ctxLine, sizeof(ctxLine));
    if (warn) {
        LOG_WARN(TAG_WIFI, WIFI_CORE, "%s\n", ctxLine);
    } else {
        LOG_DEBUG(TAG_WIFI, WIFI_CORE, "%s\n", ctxLine);
    }
    if (!warn) {
        return;   // the console only gets failures: this is a diagnosis, not a report of progress
    }
    CHAR8 text[DAGU_WIFI_PHASEB_CTX_LINE_MAX + 16];
    DaguWifiText t;

    daguWifiTextReset(&t, text, sizeof(text));
    daguWifiTextAppend(&t, "[wifi] ");
    daguWifiTextAppend(&t, ctxLine);
    emitLine(emit, ctx, text);
}

// The `bmhi` diagnostic line: MHI/BHI first-read registers plus the MSI capability readback, one
// line to the kernel log, the console and `wifi.status` -- always, on success and failure alike.
//
// It is unconditional on a run that reached the MHI stage because the question it answers ("did the
// chip answer, and did our judgement accept the answer?") is exactly as relevant after a pass: the
// next boot's failure is read against the passing numbers. On a run that stopped earlier nothing is
// printed, because no MHI register was touched and `rec=0` on a line of zeros would only be noise.
VOID logAndEmitMhi(VOID (*emit)(VOID *ctx, const CHAR8 *str), VOID *ctx)
{
    const DaguWifiPhaseBResult &r = gPhaseB.result;

    if (r.stage < DAGU_WIFI_B_STAGE_MHI) {
        return;   // the stage was never entered: no MHI/BHI register was read
    }
    CHAR8 mhiLine[DAGU_WIFI_PHASEB_BMHI_LINE_MAX];
    CHAR8 text[DAGU_WIFI_PHASEB_BMHI_LINE_MAX + 16];
    DaguWifiText t;

    daguWifiFormatPhaseBMhi(&r, mhiLine, sizeof(mhiLine));
    LOG_INFO(TAG_WIFI, WIFI_CORE, "%s\n", mhiLine);
    daguWifiTextReset(&t, text, sizeof(text));
    daguWifiTextAppend(&t, "[wifi] ");
    daguWifiTextAppend(&t, mhiLine);
    emitLine(emit, ctx, text);
}

VOID logAndEmitResult(VOID (*emit)(VOID *ctx, const CHAR8 *str), VOID *ctx)
{
    CHAR8 line[DAGU_WIFI_PHASEB_LINE_MAX];
    const DaguWifiPhaseBResult &r = gPhaseB.result;

    daguWifiFormatPhaseBResult(&r, line, sizeof(line));
    if (r.error == DAGU_WIFI_B_ERR_NONE) {
        LOG_INFO(TAG_WIFI, WIFI_CORE, "phase B %s\n", line);
        CHAR8 text[DAGU_WIFI_PHASEB_LINE_MAX + 24];
        DaguWifiText t;
        daguWifiTextReset(&t, text, sizeof(text));
        daguWifiTextAppend(&t, "[wifi] phase B ok ");
        daguWifiTextAppend(&t, line);
        emitLine(emit, ctx, text);
        // A pass the IP only allowed because of a documented mask is worth one kernel-log line: it is
        // the difference between "the image matched" and "the image matched once ASIDPNE/TBI were
        // excused", and the next failure in this stage will be read against exactly that.
        logAndEmitCtx(emit, ctx, false);
        // The first read's own numbers, always: a pass is what the next boot's failure is compared
        // against, and `mhi_fail=0x000` with the raw BHI words is the proof that the layout
        // judgement accepted the offsets the chip actually reports.
        logAndEmitMhi(emit, ctx);
    } else {
        LOG_ERROR(TAG_WIFI, WIFI_CORE, "phase B failed %s\n", line);
        CHAR8 text[DAGU_WIFI_PHASEB_LINE_MAX + 32];
        DaguWifiText t;
        daguWifiTextReset(&t, text, sizeof(text));
        daguWifiTextAppend(&t, "[wifi] phase B failed ");
        daguWifiTextAppend(&t, line);
        emitLine(emit, ctx, text);
        // `berr=-26` used to be the whole story. This line is the rest of it: which allocation,
        // how big, which physical masks were tried, what the allocator handed back and how far a
        // segmented arena got -- the fields an operator needs and the only ones worth a second line.
        if (r.allocWhich != DAGU_WIFI_ALLOC_NONE) {
            CHAR8 allocLine[DAGU_WIFI_PHASEB_ALLOC_LINE_MAX];
            CHAR8 allocText[DAGU_WIFI_PHASEB_ALLOC_LINE_MAX + 16];
            DaguWifiText alloc;

            daguWifiFormatPhaseBAlloc(&r, allocLine, sizeof(allocLine));
            LOG_ERROR(TAG_WIFI, WIFI_CORE, "%s\n", allocLine);
            daguWifiTextReset(&alloc, allocText, sizeof(allocText));
            daguWifiTextAppend(&alloc, "[wifi] ");
            daguWifiTextAppend(&alloc, allocLine);
            emitLine(emit, ctx, allocText);
        }
        // `berr=-28` used to be the whole story too, and it names the stage but not the register.
        logAndEmitCtx(emit, ctx, true);
        logAndEmitBankScan(emit, ctx);
        // `berr=-31` names the stage and, until this line existed, neither the field that refused
        // nor the register that answered. Emitted for every failure reached past the MHI stage.
        logAndEmitMhi(emit, ctx);
    }
}

}  // namespace

extern "C" VOID dagu_wifi_phase_b_execute(const DaguWifiPhaseAResult *phaseA, UINT32 mode,
                                          UINT32 arenaRequest,
                                          VOID (*emit)(VOID *ctx, const CHAR8 *str), VOID *ctx)
{
    if (__atomic_exchange_n(&gPhaseB.run, 1u, __ATOMIC_ACQ_REL) != 0u) {
        // One attempt per boot. A failure has already been rolled back completely, but re-entering
        // Phase B would redo the SMMU bank choice and the BAR sizing against state this boot has
        // already changed -- a second variable in a bring-up experiment that is supposed to have
        // exactly one.
        CHAR8 line[DAGU_WIFI_PHASEB_LINE_MAX];
        daguWifiFormatPhaseBResult(&gPhaseB.result, line, sizeof(line));
        emitLine(emit, ctx, "[wifi] phase B already attempted on this boot; reporting that result");
        emitLine(emit, ctx, line);
        // A second `wifi.phaseb` is the operator asking "show me that again": hand back the same
        // detail the failure printed -- the context bank's image and the bank scan -- without
        // re-touching any register.
        if (gPhaseB.result.error != DAGU_WIFI_B_ERR_NONE) {
            logAndEmitCtx(emit, ctx, true);
            logAndEmitBankScan(emit, ctx);
            logAndEmitMhi(emit, ctx);
        }
        return;
    }
    if (__atomic_load_n(&gPhaseB.init, __ATOMIC_ACQUIRE) == 0u) {
        openLogBits();
        __atomic_store_n(&gPhaseB.init, 1u, __ATOMIC_RELEASE);
    }

    windowsClear(&gPhaseB.windows);

    DaguWifiHal hal;
    hal.ctx = &gPhaseB;   // windows + DMA bookkeeping, see windowsOf()/kernelAllocDma()
    hal.map = kernelMap;
    hal.unmap = kernelUnmap;
    hal.read32 = kernelRead32;
    hal.write32 = kernelWrite32;
    hal.delayUs = kernelDelayUs;
    hal.sleepMs = kernelSleepMs;
    hal.flush = kernelFlush;
    hal.allocDma = kernelAllocDma;
    hal.freeDma = kernelFreeDma;
    hal.mapWc = kernelMapWc;

    DaguWifiPhaseBOptions options;
    options.mode = mode;
    options.arenaRequest = arenaRequest;

    LOG_DEBUG(TAG_WIFI, WIFI_CORE, "phase B start mode=%s arena=%s\n", daguWifiPhaseBModeName(mode),
              (arenaRequest == DAGU_WIFI_PHASEB_ARENA_V2) ? "v2/64m" : "v1/8m");
    (VOID)daguWifiPhaseBRun(&hal, phaseA, &options, &gPhaseB.result);
    logAndEmitResult(emit, ctx);
}

extern "C" const DaguWifiPhaseBResult *dagu_wifi_phase_b_status(VOID)
{
    return &gPhaseB.result;
}

#endif /* !DAGU_WIFI_HOSTED */

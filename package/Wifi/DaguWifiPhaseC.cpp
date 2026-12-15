// SPDX-License-Identifier: BSD-2-Clause-Patent
// dagu QCA6390 Wi-Fi Phase C-1: the hardware half.
//
// The decision half (window arithmetic, arena plan, BHIe vector table, transfer-state judgement, the
// formatters) is DaguWifiPhaseC.h. This file is the order things happen in, and -- after Phase B --
// the order is the safety property, because from C1-1 on the endpoint can write host memory.
//
//   1. gate     Phase A's record says L0 + 0x110117CB, Phase B's says berr=0 with an identity map,
//               1 MiB of BAR0 and an arena. Nothing is mapped before that check passes.
//   2. layout   the arena plan: 9 image segments, the vector table, the 32 KiB context block, and
//               the sink Phase B already carved out of the arena tail. Pure arithmetic; a plan that
//               does not fit fails before a single register is written.
//   3. map      BAR0 (the decoded 1 MiB, at the *masked* base -- the config dword Phase B records
//               carries the 64-bit flag, and mapping from it shifts every access four bytes high),
//               config space, PARF and DBI -- only the four windows this phase maps directly
//               (apps-SMMU queries and fault clears go through package/_Qcom/smmu/QcomAppsSmmu).
//               DBI exists because step 5 has to repair what step 4 clobbers.
//   4. C1-0     the chip-internal window + the 9-step qca6390ChipPowerUp. This is the chip's *own*
//               PBL reset; skipping it leaves BHI_STATUS at 3(ERROR) with an ERRCODE that reads like
//               an SMMU problem and is not one.
//   5. C1-1     the root port's command register, then BUS_MASTER on the endpoint -- after this *run*
//               re-reads SMR/S2CR/PARF from the hardware. "Phase B configured it" is not evidence: the
//               SMMU is re-initialised every boot. The root port comes first because step 4's global
//               reset clears DBI+0x04 (MEM_SPACE | BUS_MASTER), its bus numbers and its forwarding
//               window: an endpoint allowed to master behind a root port that drops memory TLPs is an
//               AMSS that never boots and a link that looks perfect (restoreRootPort()).
//   6. C1-2     BHI, and only to a chip still in PBL: the first 512 KiB of amss20.bin at seg[0],
//               copy + clean, then a bounded wait for the MHI block to leave SYS_ERR (a doorbell
//               written into `mhi_st=0x0000ff04` is never answered), then IMGADDR/IMGSIZE/IMGTXDB and
//               a bounded wait for BHI_STATUS == SUCCESS. IMGADDR is the *device* address (0xA0000000:
//               Phase B's stage-1 window), never the physical one -- `v72` handed the PBL
//               0x00000156b00000 and the transfer died.
//   7. C1-3     MHI: wait READY, write the two event-ring contexts and the command-ring context into
//               the arena, hand the firmware their addresses, then M0. The order READY -> contexts ->
//               M0 is not exchangeable (mhi_main.c reset->ready; J716fMhiBoot.c:123-160), and this
//               step ends where the SBL becomes the one that drives BHIe: EE == SBL, *settled*. A
//               single read of that word is not enough -- the SBL sets it before its BHIe engine is
//               armed -- so ER0 is consumed/acked and the environment has to stand for
//               DAGU_WIFI_C_SBL_SETTLE_POLLS passes before C1-4 may touch a BHIe register.
//   8. C1-4     BHIe: all 4,352,144 bytes as 9 x 512 KiB (the ninth short by 157,840) plus the
//               9-entry vector table (device addresses: IOVA 0xA0000000 + offset, never a PA), then
//               TXVECADDR/SIZE read back, EE re-read, and only then a bounded wait for
//               TXVECSTATUS == SUCCESS for our seq.
//   9. C1-5     EE == AMSS/WFW (mission mode) and a clean SMMU at exit.
//
// The `F<n>` labels used in this module's comments are the audit `m5-wifi-audit-c1-bhi`'s findings
// (F1..F6). `phase-c-design.md` numbers its own F-items separately, and every reference to those
// names the document explicitly.
//
// The design doc splits C1-3 (contexts) and C1-4 (BHIe) the same way; the *user-facing* step list
// folds them together because the BHIe doorbell can only be written once the SBL is running, which is
// what C1-3 proves. Waiting for EE == SBL is therefore the boundary between the two, and it is
// recorded as such.
//
// Failure handling is deliberately *smaller* than Phase B's: the endpoint is the only thing this
// phase changed that can hurt, so the rollback clears BUS_MASTER (verified by readback) and leaves
// the SMMU route, the page tables, the arena and the sink exactly as Phase B built them -- a later
// attempt has to be able to try again without redoing SMMU bank selection against state this boot
// already changed. PERST# is *not* pulsed: with BUS_MASTER clear the endpoint cannot write memory,
// and a reset would destroy the MHI/BHI evidence the failure line was just written from.
//
// Nothing here parses firmware. amss20.bin is an `ELF 32-bit ARM EXEC` the SBL decodes; the host's
// only job is memcpy + clean, and every byte past the image inside a segment is zero-filled so a
// short last segment cannot leak a previous run's data into the SBL's view.
#include "DaguWifiPhaseC.h"

#include "_Qcom/smmu/QcomAppsSmmu.h"

#if !defined(DAGU_WIFI_HOSTED)

#include "DebugUtil/DebugUtil.h"

#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOMemoryDescriptor.h>

// XNU pmap symbols, declared here instead of pulling arm/pmap.h (a kernel-internal header) into this
// translation unit. phystokv() is the kernel's linear alias of the DRAM window
// [gPhysBase, gPhysBase + gPhysSize); a page outside it has no alias and phystokv panics on it, so
// both users below test the range first. The same three declarations, for the same reason, are in
// package/Audio/hal/DaguAudioService.cpp:75-82 and package/Adreno650/service/A650BoArena.cpp:16-17.
extern "C" UINTN phystokv(UINT64 pa);
extern "C" UINT64 gPhysBase;
extern "C" UINT64 gPhysSize;

#endif /* !DAGU_WIFI_HOSTED */

namespace {

// ---------------------------------------------------------------------------------------------
// Register access. Every helper tolerates a null base, so a half-mapped run reports a failure
// instead of faulting: a missing window must not become a wild pointer.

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
// SMMU window for the duration of one daguWifiPhaseCRun() call, and reset it on every exit.
struct PhaseCHostSmmuIoCtx {
    const DaguWifiHal *hal;
    volatile UINT32   *base;
};

UINT32 phaseCHostSmmuRd32(VOID *ctx, UINT32 offset)
{
    const PhaseCHostSmmuIoCtx *io = static_cast<const PhaseCHostSmmuIoCtx *>(ctx);
    return regRead(io->hal, io->base, offset);
}

VOID phaseCHostSmmuWr32(VOID *ctx, UINT32 offset, UINT32 value)
{
    const PhaseCHostSmmuIoCtx *io = static_cast<const PhaseCHostSmmuIoCtx *>(ctx);
    regWrite(io->hal, io->base, offset, value);
}

struct PhaseCHostSmmuIoGuard {
    PhaseCHostSmmuIoCtx ioCtx;
    BOOL                bound;

    PhaseCHostSmmuIoGuard() : bound(false)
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
        io.rd32 = phaseCHostSmmuRd32;
        io.wr32 = phaseCHostSmmuWr32;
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

    ~PhaseCHostSmmuIoGuard() { release(); }
};
#endif /* DAGU_WIFI_HOSTED */

// Build a QcomSmmuTranslateHandle for diagnostic queries / fault clearing on Phase B's private bank.
dagu_qcom::QcomSmmuTranslateHandle makePhaseCSmmuHandle(const DaguWifiPhaseBResult *b,
                                                        dagu_qcom::QcomSmmuOwner owner)
{
    dagu_qcom::QcomSmmuTranslateHandle h{};
    h.active = TRUE;
    h.owner = owner;
    h.slot = b->smrSlot;
    h.bank = b->bank;
    h.asid = (UINT16)DAGU_WIFI_SMMU_ASID;
    return h;
}

VOID samplePhaseCSmmuFaults(const DaguWifiPhaseBResult *b, DaguWifiPhaseCResult *out)
{
    if ((b == nullptr) || (out == nullptr)) {
        return;
    }
    const dagu_qcom::QcomSmmuTranslateHandle h =
        makePhaseCSmmuHandle(b, dagu_qcom::QcomSmmuOwner::Wifi);
    dagu_qcom::QcomSmmuFaultDiag diag{};
    if (dagu_qcom::QcomAppsSmmu::ReadFaultDiag(h, &diag) == dagu_qcom::QcomSmmuStatus::Ok) {
        out->gfsr = diag.gr0Gfsr;
        out->cbFsr = diag.cbFsr;
        out->cbFar = (UINT32)diag.cbFar;
    }
}

inline VOID regWrite64(const DaguWifiHal *hal, volatile UINT32 *base, UINT32 offset, UINT64 value)
{
    regWrite(hal, base, offset, (UINT32)(value & 0xFFFFFFFFULL));
    regWrite(hal, base, offset + 4u, (UINT32)(value >> 32));
}

// The endpoint's PCIe-capability Device Status (F6), reached by a bounded walk of the capability list
// that starts at config 0x34. It is a *diagnostic* read: only the failure path calls it, and the one bit
// it is read for is UR-Detected (bit 3), i.e. "a TLP reached this function and was refused". Returns
// 0xFFFFFFFF when no PCIe capability is found or the list does not terminate -- the same "did not
// answer" value every other dead-register read produces, so a clean-looking 0 cannot be mistaken for
// "no UR" on a config space that is not there.
inline UINT32 epPcieDevStatus(const DaguWifiHal *hal, volatile UINT32 *cfg)
{
    if ((hal == nullptr) || (cfg == nullptr)) {
        return 0xFFFFFFFFu;
    }
    UINT32 cap = regRead(hal, cfg, DAGU_WIFI_CFG_CAPABILITY) & 0xFFu;

    for (UINT32 i = 0u; i < DAGU_WIFI_MSI_CAP_WALK_GUARD; i++) {
        if ((cap < DAGU_WIFI_CFG_FIRST_CAP) || (cap >= DAGU_WIFI_CFG_CAP_LIMIT) ||
            ((cap & 0x3u) != 0u)) {
            return 0xFFFFFFFFu;
        }
        const UINT32 header = regRead(hal, cfg, cap);

        if ((header & 0xFFu) == DAGU_WIFI_PCIE_CAP_ID) {
            // Device Control is the low half and Device Status the high half of the same dword.
            return regRead(hal, cfg, cap + DAGU_WIFI_PCIE_CAP_DEV_CTRL_STATUS) >> 16;
        }
        cap = (header >> 8) & 0xFFu;
    }
    return 0xFFFFFFFFu;
}
// Read-modify-write for the one register this module ever *or*s bits into (the RC's command
// register). Phase A has the same helper; the TUs are separate on purpose (each owns its own
// sequence), and a two-line helper duplicated beats a shared header for it.
inline VOID regSet(const DaguWifiHal *hal, volatile UINT32 *base, UINT32 offset, UINT32 bits)
{
    regWrite(hal, base, offset, regRead(hal, base, offset) | bits);
}

// Plain-memory 64-bit store, for the context block. The block is host memory until the clean below
// makes it device-visible, so one store per half is exactly right.
inline VOID memWrite64(volatile UINT32 *base, UINT32 offset, UINT64 value)
{
    base[offset / 4u] = (UINT32)(value & 0xFFFFFFFFULL);
    base[(offset / 4u) + 1u] = (UINT32)(value >> 32);
}

inline VOID memWrite32(volatile UINT32 *base, UINT32 offset, UINT32 value)
{
    base[offset / 4u] = value;
}

// The matching loads, for the one block the *firmware* writes: the event-ring context's read pointer and
// the event elements behind it. Every caller cleans (dc civac) the page first, so these answer what the
// chip's DMA put in DRAM and not the line the host left there when it programmed the block.
inline UINT32 memRead32(const volatile UINT32 *base, UINT32 offset)
{
    return base[offset / 4u];
}

inline UINT64 memRead64(const volatile UINT32 *base, UINT32 offset)
{
    const UINT64 lo = (UINT64)base[offset / 4u];
    const UINT64 hi = (UINT64)base[(offset / 4u) + 1u];

    return lo | (hi << 32);
}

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

// One-byte-granular copy: `amss20.bin` is 4,352,144 bytes and the last segment is 157,840, neither
// of which is a promise about alignment.
VOID copyBytes(const UINT8 *from, UINT32 bytes, volatile UINT8 *to)
{
    if ((from == nullptr) || (to == nullptr)) {
        return;
    }
    for (UINT32 i = 0u; i < bytes; i++) {
        to[i] = from[i];
    }
}

VOID zeroBytes(volatile UINT8 *to, UINT32 bytes)
{
    if (to == nullptr) {
        return;
    }
    for (UINT32 i = 0u; i < bytes; i++) {
        to[i] = 0u;
    }
}

// ---------------------------------------------------------------------------------------------
// Windows. Same shape as Phase B's (that TU's state is private to it), and only the five windows
// C-1 reads or writes. DBI is the fifth and newest: C1-0 pulses a chip-internal PCIe core reset, which
// clears the *root port's* command register, so this phase has to be able to see DBI+0x04 to restore
// it (restoreRootPort) -- it never writes a DBI register for any other reason.

struct CWindows {
    volatile UINT32 *va[DAGU_WIFI_WIN_COUNT];
    BOOL             mapped[DAGU_WIFI_WIN_COUNT];
    VOID            *token[DAGU_WIFI_WIN_COUNT];
};

VOID windowsClear(CWindows *w)
{
    for (UINT32 i = 0u; i < DAGU_WIFI_WIN_COUNT; i++) {
        w->va[i] = nullptr;
        w->mapped[i] = false;
        w->token[i] = nullptr;
    }
}

BOOL mapWindow(const DaguWifiHal *hal, CWindows *w, UINT32 window, UINT64 phys, UINT32 size,
               BOOL writeCombine)
{
    volatile UINT32 *va = nullptr;

    if (window >= DAGU_WIFI_WIN_COUNT) {
        return false;
    }
    const BOOL ok = (writeCombine && (hal->mapWc != nullptr))
                        ? hal->mapWc(hal->ctx, window, phys, size, &va)
                        : hal->map(hal->ctx, window, phys, size, &va);
    if (!ok || (va == nullptr)) {
        return false;
    }
    w->va[window] = va;
    w->mapped[window] = true;
    return true;
}

VOID unmapAll(const DaguWifiHal *hal, CWindows *w)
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
// The uncached physical peek, forward-declared: fail() samples the MSI sink through it, and fail()
// is a CCtx member defined below the definition. One declaration, one definition, no second path.
//   pa        physical base of the page to look into
//   byteOff   offset inside that page (0, 8, ...); the value must not straddle the page
//   cachedVa  the CPU view of the same bytes, used only when no uncached mapping could be made
//   word      out: the dword read back
// FALSE means "this peek could not answer" -- never "the word is zero", which is a legitimate answer.
BOOL peekPhysicalWord(UINT64 pa, UINT32 byteOff, const volatile UINT32 *cachedVa, UINT32 *word);

// ---------------------------------------------------------------------------------------------
// The run's own state: everything the sequence, the poll budget and the rollback need, in one POD.
// File scope rather than a stack object because it is ~5 KiB of arrays and Phase B does the same;
// it is plain .bss with no initialiser, so it adds nothing to the kext's __mod_init_func.

struct CCtx {
    const DaguWifiHal          *hal;
    const DaguWifiPhaseBResult *b;
    DaguWifiPhaseCResult       *out;
    DaguWifiArenaPlan           plan;
    CWindows                    w;

    // Live window index for the chip-internal register file. 0xFFFFFFFF is also what a read of
    // 0x310C answers before the first write, so "not selected yet" and "the chip's own value" are
    // the same state and the first access always reprograms it.
    UINT32 chipWindow;
    // One tick = DAGU_WIFI_C_POLL_MS of sleep. `ticks` is the run's total (it is what `ms` reports);
    // `stepTicks` is the budget of the wait that is running right now and is reset when a wait
    // starts, so each handover wait gets DAGU_WIFI_C_TICKS of its own instead of sharing one.
    UINT32 ticks;
    UINT32 stepTicks;
    BOOL   busMaster;
    // The ER0 *device* read pointer this host has consumed up to, in device address space (plan.ctxDma +
    // ring offset). C1-3 sets it to the ring base when it programs the contexts and consumeEventRing()
    // advances it to the value it just acknowledged; 0 means "no ring has been programmed yet".
    UINT64 erRp;
    // EE was already AMSS/WFW when C1-3 handed over: the firmware is running, so there is no SBL to
    // hand an image to and C1-4 must not write its doorbell (see the (f) branch in runContexts).
    BOOL   missionEarly;
    BOOL   smmuReady;

    volatile UINT32 *bar(VOID) const { return w.va[DAGU_WIFI_WIN_BAR0]; }
    volatile UINT32 *cfg(VOID) const { return w.va[DAGU_WIFI_WIN_CFG]; }
    volatile UINT32 *parf(VOID) const { return w.va[DAGU_WIFI_WIN_PARF]; }
    // The root complex's own config space (DBI), as opposed to `cfg()` which is the *endpoint's* behind
    // the iATU. The two look alike and are not: DBI+0x04 is the register C1-0's global reset clears.
    volatile UINT32 *dbi(VOID) const { return w.va[DAGU_WIFI_WIN_DBI]; }

    // One 5 ms tick against the *current wait's* deadline. FALSE means this wait is spent. The budget
    // is per wait, not per phase: the reference holds a phase to 2000 x IOSleep(5) = 10 s before it
    // calls j716f_mhi_boot_timeout() (J716fWcnProbe.cpp:1966-1970), and a single 5 s shared by the
    // chip's own reset, the SBL, the contexts and the AMSS boot is narrower than the vendor's own
    // flow -- a slow but healthy AMSS boot would then be reported as a link fault.
    BOOL tick(VOID)
    {
        if (stepTicks >= DAGU_WIFI_C_TICKS) {
            return false;
        }
        stepTicks++;
        ticks++;
        out->ms = ticks * DAGU_WIFI_C_POLL_MS;
        hal->sleepMs(hal->ctx, DAGU_WIFI_C_POLL_MS);
        return true;
    }

    INT32 fail(UINT32 stage, INT32 error)
    {
        out->stage = stage;
        out->error = error;
        // A failure line must not print zero-initialised defaults as if they were device answers:
        // `v70`'s ROM-stage abort printed `mhi_st=0x00000000 ee=0` from a record that had never read
        // either register, which reads like a chip that answered zero. Sample the three registers the
        // C-1 verdict depends on at the moment of the failure. Every caller of fail() is past the
        // map step, and regRead() tolerates a null window.
        if (hal != nullptr) {
            out->mhiStatus = regRead(hal, bar(), DAGU_WIFI_MHI_STATUS);
            out->mhiCtrlReset = regRead(hal, bar(), DAGU_WIFI_MHI_CTRL);
            if (b != nullptr) {
                out->execEnv = regRead(hal, bar(), b->mhiBhi + DAGU_WIFI_BHI_EXECENV);
            }
            // F6: the link's own side of the story. The PARF pair belongs to the *controller* (it stays
            // readable through a dead endpoint or a link that never trained), and the Device Status word
            // belongs to the endpoint. Together they say whether the endpoint saw a refused TLP (UR) or
            // the controller saw a link-level abort -- the two different repairs behind one `cerr`.
            out->parfIntStatus = regRead(hal, parf(), DAGU_WIFI_PARF_INT_ALL_STATUS);
            out->parfCoreErrs = regRead(hal, parf(), DAGU_WIFI_PARF_CORE_ERRORS);
            out->epDevStatus = epPcieDevStatus(hal, cfg());
            // D4: the SMMU's side of the story, re-sampled *now* instead of reused from C1-1.
            // C1-1 reads gfsr/cfsr/far at the instant BUS_MASTER goes on -- i.e. before the endpoint
            // has been allowed to make a single access. Every failure after that point (a BHI that
            // never completes, a context that will not enable, an AMSS that never boots) happens in
            // exactly the window where a translation fault can appear, so the old record printed a
            // pre-arm sample as if it described the failure, and the fault the endpoint actually hit
            // showed up nowhere. GFSR is read-only and CB FSR is a read-only view of a W1C latch, so
            // this sweep changes nothing the rollback below depends on -- it only widens the window.
            if ((b != nullptr) && smmuReady) {
                samplePhaseCSmmuFaults(b, out);
            }
            // `v77`: the BHIe doorbell and the MSI sink, sampled at the instant of the failure. TXVECDB
            // is only readable once a sequence exists, so the guard is `bhieSeq != 0` -- the same
            // condition the transfer's own doorbell write used, i.e. this run really did ring it. The
            // sink word is read through the uncached peek: it is the only host-side evidence that the
            // endpoint's message write landed where the capability points.
            if ((b != nullptr) && (out->bhieSeq != 0u)) {
                out->bhieDbFail = regRead(hal, bar(), b->mhiBhie + DAGU_WIFI_BHIE_TXVECDB);
            }
            peekSink();
        }
        return error;
    }

    // The MSI sink's first word, read the way the device wrote it. Called from fail() and from the
    // success path's exit-state sweep; `sinkPeekOk` is the "the read happened" half, because a zero
    // word and a peek that could not answer are different facts and the line prints them differently.
    VOID peekSink(VOID)
    {
        UINT32 word = 0u;

        if ((out == nullptr) || (plan.sinkPa == 0u)) {
            return;
        }
        if (peekPhysicalWord(plan.sinkPa, 0u, daguWifiArenaPlanSinkVa(&plan), &word)) {
            out->sinkWord0 = word;
            out->sinkPeekOk = true;
        }
    }
};

// .bss, zero-filled, no constructor: this TU must not add a static initialiser to the kext.
CCtx gCtx;

// Exception A (defined next to the rollback below): re-arm the endpoint after its own PCIe core reset.
VOID recoverPcieCore(CCtx &c);

// ---------------------------------------------------------------------------------------------
// The chip-internal register file: 0x80000 and above is a 512 KiB window selected by 0x310C.
//
// Two things are recorded on every one of these accesses, because C1-0 is the step whose failures are
// the hardest to read back: the *window select and its echo* (a select that does not land means the
// aperture is not enabled, and the chip then answers all ones) and the *offset pair* (the chip offset
// and the BAR0 offset it turns into). `rom_step` says which of the nine steps was running.

BOOL chipSelectWindow(CCtx &c, UINT32 index)
{
    const UINT32 sel = daguWifiChipWindowSelectValue(index);

    regWrite(c.hal, c.bar(), DAGU_WIFI_QCA_WINDOW_REG, sel);
    // Read back: the window register is a posted write, and the very next access is the one that must
    // see it. The reference does the same (J716fWcnProbe.cpp:1625-1626) but never looks at the answer;
    // here the answer *is* the diagnosis.
    const UINT32 echo = regRead(c.hal, c.bar(), DAGU_WIFI_QCA_WINDOW_REG);

    c.out->romSel = sel;
    c.out->romEcho = echo;
    c.out->romWin = index;
    if (echo != sel) {
        // The write did not land. Nothing downstream can work: the aperture is still steering some
        // other window (or none), so every chip-internal read is meaningless -- and on a fresh
        // endpoint it reads 0xFFFFFFFF, which is exactly the value a broken mapping produces.
        c.out->cFail |= DAGU_WIFI_C_FAIL_WINDOW;
        c.chipWindow = 0xFFFFFFFFu;   // not selected: the next access has to reprogram it
        return false;
    }
    c.chipWindow = index;
    return true;
}

UINT32 chipRead(CCtx &c, UINT32 reg)
{
    const DaguWifiChipWindow w = daguWifiChipWindowOf(reg);

    if (!w.direct && (c.chipWindow != w.index)) {
        (VOID)chipSelectWindow(c, w.index);
    }
    const UINT32 v = regRead(c.hal, c.bar(), w.offset);

    if (!w.direct) {
        c.out->romOff = reg;
        c.out->romWin = w.index;
        c.out->romAperture = w.offset;
        c.out->romData = v;
    }
    return v;
}

VOID chipWrite(CCtx &c, UINT32 reg, UINT32 value)
{
    const DaguWifiChipWindow w = daguWifiChipWindowOf(reg);

    if (!w.direct && (c.chipWindow != w.index)) {
        (VOID)chipSelectWindow(c, w.index);
    }
    regWrite(c.hal, c.bar(), w.offset, value);
    if (!w.direct) {
        c.out->romOff = reg;
        c.out->romWin = w.index;
        c.out->romAperture = w.offset;
    }
}

// Masked write with the reference's bounded retry. Used only by chipPowerUp's L1SS step.
VOID chipSetLinkReg(CCtx &c, UINT32 reg, UINT32 value, UINT32 mask)
{
    UINT32 v = chipRead(c, reg);

    if ((v & mask) == value) {
        return;
    }
    for (UINT32 i = 0u; i < DAGU_WIFI_C_L1SS_TRIES; i++) {
        chipWrite(c, reg, (v & ~mask) | value);
        v = chipRead(c, reg);
        if ((v & mask) == value) {
            return;
        }
        c.hal->sleepMs(c.hal->ctx, DAGU_WIFI_C_L1SS_SLEEP_MS);
        c.out->romMs += DAGU_WIFI_C_L1SS_SLEEP_MS;
    }
}

// ---------------------------------------------------------------------------------------------
// C1-0: qca6390ChipPowerUp, the nine steps of phase-c-design.md §2.2, in that exact order. Every
// register here lives *inside* the chip: the window arithmetic above is what makes them reachable.

// C1-0's sleeps, counted. `ms` in the record belongs to the 5 ms poll budget and stays 0 all through
// C1-0, so a failure line without this number reads as "it failed instantly" when step 0's five
// retries alone are 25 ms of them.
VOID romSleep(CCtx &c, UINT32 ms)
{
    c.out->romMs += ms;
    c.hal->sleepMs(c.hal->ctx, ms);
}

// Announce which step is running, and against which chip-internal register. Called before the step's
// first access so a `cerr=-65` names the step and the offset even when the access itself is what
// fails; chipRead/chipWrite then keep romWin/romAperture/romData current for that step.
VOID romMark(CCtx &c, UINT32 step, UINT32 reg)
{
    const DaguWifiChipWindow w = daguWifiChipWindowOf(reg);

    c.out->romStep = step;
    c.out->romOff = reg;
    c.out->romWin = w.index;
    c.out->romAperture = w.offset;
    c.out->romData = 0u;
}

INT32 chipPowerUp(CCtx &c)
{
    // 1. PCIE_SOC_RESET_CONTROL = 0x111, up to five times. A full-ones read means the chip is still
    //    in its own reset and needs the 5 ms the reference gives it before the write lands.
    romMark(c, 0u, DAGU_WIFI_QCA_REG_PCIE_SOC_RESET);
    UINT32 v = chipRead(c, DAGU_WIFI_QCA_REG_PCIE_SOC_RESET);

    for (UINT32 i = 0u; (v != DAGU_WIFI_QCA_REG_PCIE_SOC_RESET_VAL) && (i < DAGU_WIFI_C_ROM_POLLS);
         i++) {
        if (v == DAGU_WIFI_XFER_LINK_DOWN) {
            romSleep(c, DAGU_WIFI_C_ROM_SLEEP_MS);
        }
        chipWrite(c, DAGU_WIFI_QCA_REG_PCIE_SOC_RESET, DAGU_WIFI_QCA_REG_PCIE_SOC_RESET_VAL);
        v = chipRead(c, DAGU_WIFI_QCA_REG_PCIE_SOC_RESET);
        c.out->romTries = i + 1u;
    }
    c.out->romCtl = v;
    if (v != DAGU_WIFI_QCA_REG_PCIE_SOC_RESET_VAL) {
        return c.fail(DAGU_WIFI_C_STAGE_ROM, DAGU_WIFI_C_ERR_ROM);
    }

    // 2. GCC_PCIE_HOT_RST |= 0x10, then 5 ms: the hot-reset path has to be live before the global
    //    reset below, or the chip comes back with a dead PCIe core.
    romMark(c, 1u, DAGU_WIFI_QCA_REG_GCC_PCIE_HOT_RST);
    v = chipRead(c, DAGU_WIFI_QCA_REG_GCC_PCIE_HOT_RST);
    chipWrite(c, DAGU_WIFI_QCA_REG_GCC_PCIE_HOT_RST, v | DAGU_WIFI_QCA_GCC_PCIE_HOT_RST_BIT);
    (VOID)chipRead(c, DAGU_WIFI_QCA_REG_GCC_PCIE_HOT_RST);
    romSleep(c, DAGU_WIFI_C_ROM_SLEEP_MS);
    // 3. PCIE_INT_ALL_CLEAR: every interrupt the previous boot stage left latched.
    romMark(c, 2u, DAGU_WIFI_QCA_REG_PCIE_INT_ALL_CLEAR);
    chipWrite(c, DAGU_WIFI_QCA_REG_PCIE_INT_ALL_CLEAR, 0xFFFFFFFFu);

    // 4. WLAON_QFPROM_PWR_CTRL: drop the QFPROM power gates so the chip can read its own fuses.
    //    Two bits, not the one this driver started with: cnss2/pci.c:1349-1357 clears
    //    BIT(2) | BIT(0) here, and a fuse block with one gate still asserted answers from its latched
    //    values -- which reads exactly like a working register until something downstream depends on
    //    a fuse that was never powered (DaguWifiBoard.h, DAGU_WIFI_QCA_WLAON_QFPROM_PWR_CLEAR).
    romMark(c, 3u, DAGU_WIFI_QCA_REG_WLAON_QFPROM_PWR);
    v = chipRead(c, DAGU_WIFI_QCA_REG_WLAON_QFPROM_PWR);
    chipWrite(c, DAGU_WIFI_QCA_REG_WLAON_QFPROM_PWR, v & ~DAGU_WIFI_QCA_WLAON_QFPROM_PWR_CLEAR);
    // 5. The QCA6390 v2.0 L1SS fix (ath11k hw.c qca6390_regs). Without it the link can enter L1 in
    //    the middle of the SBL download and the transfer stalls with no observable error.
    romMark(c, 4u, DAGU_WIFI_QCA_REG_L1SS_0);
    chipSetLinkReg(c, DAGU_WIFI_QCA_REG_L1SS_0, 0x00000010u, 0xFFFFFFFFu);
    chipSetLinkReg(c, DAGU_WIFI_QCA_REG_L1SS_1, 0x00000002u, DAGU_WIFI_QCA_L1SS_BYTE_MASK);
    chipSetLinkReg(c, DAGU_WIFI_QCA_REG_L1SS_2, 0x00000052u, DAGU_WIFI_QCA_L1SS_BYTE_MASK);
    chipSetLinkReg(c, DAGU_WIFI_QCA_REG_L1SS_3, 0x000000FFu, DAGU_WIFI_QCA_L1SS_BYTE_MASK);
    // 6. Clear the four BHIe doorbell/status words using the *live* BHIEOFF. This chip answers 0x224;
    //    a constant would silently write into the MHI register file on a part that differs.
    romMark(c, 5u, DAGU_WIFI_MHI_BHIEOFF);
    const UINT32 bhie = regRead(c.hal, c.bar(), DAGU_WIFI_MHI_BHIEOFF);

    c.out->romBhieoff = bhie;
    if ((bhie >= DAGU_WIFI_MHI_OFF_MIN) && (bhie < 0x1000u)) {
        regWrite(c.hal, c.bar(), bhie + DAGU_WIFI_BHIE_TXVECDB, 0u);
        regWrite(c.hal, c.bar(), bhie + DAGU_WIFI_BHIE_TXVECSTATUS, 0u);
        regWrite(c.hal, c.bar(), bhie + DAGU_WIFI_BHIE_RXVECDB, 0u);
        regWrite(c.hal, c.bar(), bhie + DAGU_WIFI_BHIE_RXVECSTATUS, 0u);
    }

    // 7. Q6 cookie / warm-boot entry / reset cause: read them (they are evidence), clear the warm
    //    entry, and read the read-clear reset cause so the next stage starts from a known value.
    romMark(c, 6u, DAGU_WIFI_QCA_REG_Q6_COOKIE);
    (VOID)chipRead(c, DAGU_WIFI_QCA_REG_Q6_COOKIE);
    (VOID)chipRead(c, DAGU_WIFI_QCA_REG_WARM_SW_ENTRY);
    romSleep(c, DAGU_WIFI_C_ROM_SETTLE_MS);
    chipWrite(c, DAGU_WIFI_QCA_REG_WARM_SW_ENTRY, 0u);
    romSleep(c, DAGU_WIFI_C_ROM_SETTLE_MS);
    (VOID)chipRead(c, DAGU_WIFI_QCA_REG_SOC_RESET_CAUSE);
    // 8. PCIE_SOC_GLOBAL_RESET pulse: set, read, 10 ms, clear, read, 10 ms. This is the pulse that
    //    actually resets the PCIe core. 0x3008 is below the aperture, so this step reads and writes the
    //    host register file directly -- `rom_ap` in the failure line says so.
    romMark(c, 7u, DAGU_WIFI_QCA_REG_PCIE_SOC_GLOBAL_RST);
    v = chipRead(c, DAGU_WIFI_QCA_REG_PCIE_SOC_GLOBAL_RST);
    chipWrite(c, DAGU_WIFI_QCA_REG_PCIE_SOC_GLOBAL_RST,
              v | DAGU_WIFI_QCA_PCIE_SOC_GLOBAL_RST_BIT);
    (VOID)chipRead(c, DAGU_WIFI_QCA_REG_PCIE_SOC_GLOBAL_RST);
    romSleep(c, DAGU_WIFI_C_ROM_SETTLE_MS);
    chipWrite(c, DAGU_WIFI_QCA_REG_PCIE_SOC_GLOBAL_RST,
              v & ~DAGU_WIFI_QCA_PCIE_SOC_GLOBAL_RST_BIT);
    (VOID)chipRead(c, DAGU_WIFI_QCA_REG_PCIE_SOC_GLOBAL_RST);
    romSleep(c, DAGU_WIFI_C_ROM_SETTLE_MS);

    // 9. Restore the window selection and pulse MHICTRL.RESET to clear the SYSERR the global reset
    //    leaves behind. The window goes back to the index the chip is currently on (or 0), never to a
    //    constant: the register is state. The select goes through the same checked path as every other
    //    access: a restore that does not land is the same fault as a select that never landed.
    const UINT32 window = (c.chipWindow == 0xFFFFFFFFu) ? 0u : c.chipWindow;

    (VOID)chipSelectWindow(c, window);
    // Marked *after* the restore: romMark names the step's own target (MHICTRL here), while romSel /
    // romEcho keep the last window select that was written and echoed.
    romMark(c, 8u, DAGU_WIFI_MHI_CTRL);

    // MHICTRL.RESET is self-clearing, but "self-clearing" is not "within 20 ms". The reference
    // writes the bit, sleeps 10 ms and never looks at it (J716fWcnProbe.cpp:1710-1711); its own MHI
    // state machine only *holds the self-clear to a budget* (the Resetting phase: J716fMhiBoot.c:116-118,
    // 139-141), and that budget is the transfer loop's 10 s per phase, not 20 ms. The `v70` run died
    // on the 20 ms version: the write landed (rom=0x111, window echoed), the bit had simply not
    // cleared yet, and it was reported as SYSERR -- a condition the M0 write in C1-3 clears anyway
    // (see the (e) write in runContexts()). So this step *records* the answer and judges exactly one
    // thing on it: an all-ones register file, which is what FAIL_SYSERR's "0xFF state" means. The
    // self-clear itself is judged where the reference judges it -- the READY wait in C1-3, which has
    // the per-wait budget for it (J716fMhiBoot.c:139-141) -- because a chip can legitimately still
    // hold this bit 30 ms after the write (that is what `v70` saw) and because the M0 write there
    // clears it in any case.
    regWrite(c.hal, c.bar(), DAGU_WIFI_MHI_CTRL, DAGU_WIFI_MHI_CTRL_RESET);
    romSleep(c, DAGU_WIFI_C_ROM_SETTLE_MS);
    c.out->mhiCtrlReset = regRead(c.hal, c.bar(), DAGU_WIFI_MHI_CTRL);
    // 0x38 is *below* the aperture, so chipRead() never filled romData for this step: put the answer
    // the criterion actually judges in it, or the line prints rom_data=0x0 and explains nothing (the
    // other half of why `v70`'s `bits=0x020 rom_step=8 rom_data=0x0` could not be read back).
    c.out->romData = c.out->mhiCtrlReset;
    if (c.out->mhiCtrlReset == DAGU_WIFI_XFER_LINK_DOWN) {
        // Nothing answered at 0x38 while 0x310C echoed: the register file itself is not there.
        c.out->cFail |= DAGU_WIFI_C_FAIL_SYSERR;
        return c.fail(DAGU_WIFI_C_STAGE_ROM, DAGU_WIFI_C_ERR_ROM);
    }
    const UINT32 verMinor = regRead(c.hal, c.bar(), c.b->mhiBhi + DAGU_WIFI_BHI_VER_MINOR);
    const UINT32 verMajor = regRead(c.hal, c.bar(), c.b->mhiBhi + DAGU_WIFI_BHI_VER_MAJOR);

    c.out->bhiVerAfter = daguWifiBhiVerCompose(verMinor, verMajor);
    if ((verMinor == 0xFFFFFFFFu) || (verMajor == 0xFFFFFFFFu)) {
        return c.fail(DAGU_WIFI_C_STAGE_ROM, DAGU_WIFI_C_ERR_ROM);
    }
    return DAGU_WIFI_C_ERR_NONE;
}

// ---------------------------------------------------------------------------------------------
// C1-0b: put the *root port's* command register back.
//
// C1-0 step 8 pulses PCIE_SOC_GLOBAL_RESET (a chip-internal PCIe core reset). That reset clears the
// DBI command register -- MEM_SPACE *and* BUS_MASTER -- along with the bus-number register and the
// forwarding window (MEM_BASE_LIMIT). Phase A programs all three once, before Phase C exists, and
// nothing re-programmed them afterwards: from C1-1 on, the RC was a root port with memory decoding off.
//
// What that looks like is not a link fault. The link is up, the endpoint is up, the SMMU route is
// correct, BHI succeeds -- and then the AMSS boot dies, because the RC silently drops every memory TLP
// the endpoint emits and the endpoint answers with UR. The vendor driver records exactly this repair:
//   pci-msm.c:5169-5170  /* restore BME that gets cleared after link_down reset */
//
// Order matters for the same reason it does in Phase A: bus numbers and the forwarding window are
// programmed *before* the command register is re-armed, so the first TLP the RC forwards already has a
// destination and a window that accepts it. The `before` value is recorded rather than inferred -- on a
// real part it reads 0 (the reset cleared it), and a run whose `before` is already 0x6 is a run where
// C1-0's reset did not do what the vendor driver says it does.
INT32 restoreRootPort(CCtx &c)
{
    volatile UINT32 *dbi = c.dbi();

    if (dbi == nullptr) {
        return c.fail(DAGU_WIFI_C_STAGE_MASTER, DAGU_WIFI_C_ERR_MAP);
    }
    c.out->rpCmdBefore = regRead(c.hal, dbi, DAGU_WIFI_DBI_COMMAND);
    regWrite(c.hal, dbi, DAGU_WIFI_DBI_BUS_NUMBERS, DAGU_WIFI_DBI_BUS_NUMBERS_RC_VALUE);
    regSet(c.hal, dbi, DAGU_WIFI_DBI_COMMAND, DAGU_WIFI_DBI_COMMAND_RC_VALUE);
    c.out->rpMemWin = daguWifiMemBaseLimit(DAGU_WIFI_MEM_BASE, DAGU_WIFI_MEM_SIZE);
    regWrite(c.hal, dbi, DAGU_WIFI_DBI_MEM_BASE_LIMIT, c.out->rpMemWin);
    c.out->rpCmdAfter = regRead(c.hal, dbi, DAGU_WIFI_DBI_COMMAND);
    if ((c.out->rpCmdAfter & DAGU_WIFI_DBI_COMMAND_RC_VALUE) != DAGU_WIFI_DBI_COMMAND_RC_VALUE) {
        // A readback without both bits is not a slow core: it is a DBI window that answers something
        // else (a mapping fault) or a core still held in reset. Either way the endpoint may not master.
        c.out->cFail |= DAGU_WIFI_C_FAIL_RP_CMD;
        return c.fail(DAGU_WIFI_C_STAGE_MASTER, DAGU_WIFI_C_ERR_MASTER);
    }
    return DAGU_WIFI_C_ERR_NONE;
}

// ---------------------------------------------------------------------------------------------
// C1-1b: the endpoint's link/MSI repair, after C1-0's own core reset and before BUS_MASTER.
//
// This is the one *sequence* difference the audit found between C-1 and the implementation that boots
// on this board (J716fWcnProbe.cpp:1715-1740, called at :1938-1939 immediately after
// qca6390ChipPowerUp):
//
//   1. Walk the endpoint's PCIe capability list from 0x34 (bounded at 48 steps, the same guard the
//      Phase B walk uses -- a capability chain is not trusted to terminate).
//   2. id == 0x10 (PCIe cap): clear Link Control's ASPM bits. C1-0 pulses PCIE_SOC_GLOBAL_RESET last,
//      so the L0s/L1 state the endpoint had on entry is whatever the chip came back with, and the SBL
//      download does not tolerate the link entering a low-power state mid-transfer.
//   3. id == 0x05 (MSI cap): re-point Message Address at the sink and re-enable MME=2. Phase B armed
//      this once; C1-0's reset cleared it, which is why `v76`'s C1-4 could only poll.
//
// No failure path: an endpoint without an MSI capability is still a polled endpoint, which is what
// C-1 has been doing all along. What it must never do is write a truncated Message Address, so the
// 32-bit-representability check gates the write and the readbacks say which case happened.
VOID restoreEndpointLink(CCtx &c)
{
    volatile UINT32 *cfg = c.cfg();

    if (cfg == nullptr) {
        return;   // nothing was mapped: the map step already failed the run
    }
    // "This step ran": not "these caps were found". A capability offset of 0 is never a real one
    // (both live at >= 0x40), so `epMsiCapOff == 0` on the line reads as "there is no MSI capability",
    // while a record that never reached this step leaves the whole block off the line instead. A zero
    // Message Control then means exactly what it says: MSI is disabled.
    c.out->epLinkDone = true;
    UINT32 cap = regRead(c.hal, cfg, DAGU_WIFI_CFG_CAPABILITY) & 0xFFu;

    for (UINT32 guard = 0u; (cap >= DAGU_WIFI_CFG_FIRST_CAP) && (guard < DAGU_WIFI_MSI_CAP_WALK_GUARD);
         guard++) {
        if ((cap >= DAGU_WIFI_CFG_CAP_LIMIT) || ((cap & 0x3u) != 0u)) {
            break;   // past the region the iATU maps, or a misaligned pointer: stop, do not guess
        }
        const UINT32 word = regRead(c.hal, cfg, cap);
        const UINT32 id = word & 0xFFu;
        const UINT32 next = (word >> 8) & 0xFFu;

        if (id == DAGU_WIFI_PCIE_CAP_ID) {
            c.out->epPcieCapOff = cap;
            c.out->epAspmAfter = regRead(c.hal, cfg, cap + DAGU_WIFI_PCIE_CAP_LINK_CTRL);
            regWrite(c.hal, cfg, cap + DAGU_WIFI_PCIE_CAP_LINK_CTRL,
                     daguWifiEpAspmLinkCtrl(c.out->epAspmAfter));
            c.out->epAspmAfter = regRead(c.hal, cfg, cap + DAGU_WIFI_PCIE_CAP_LINK_CTRL);
            c.out->epLinkDone = true;
        } else if (id == DAGU_WIFI_MSI_CAP_ID) {
            const BOOL is64 = daguWifiMsiIs64(word);
            const UINT32 dataOff = is64 ? DAGU_WIFI_MSI_CAP_DATA : DAGU_WIFI_MSI_CAP_DATA32;

            c.out->epMsiCapOff = cap;
            c.out->epLinkDone = true;
            if (!daguWifiEpMsiAddrOk(word, c.plan.sinkDma)) {
                // Not representable by this capability: leave it *disabled* and say so, exactly like
                // Phase B's polled case -- a truncated Message Address is a wild DMA write. The walk
                // goes on: the PCIe capability may still be ahead of this one in the list, and its
                // ASPM clear must not be skipped because this sink is too wide for the cap.
                regWrite(c.hal, cfg, cap, daguWifiMsiControlValue(word, DAGU_WIFI_MSI_MME_EXPONENT,
                                                                 false));
                c.out->epMsiAfter = regRead(c.hal, cfg, cap);
            } else {
                regWrite(c.hal, cfg, cap + DAGU_WIFI_MSI_CAP_ADDR, (UINT32)c.plan.sinkDma);
                if (is64) {
                    regWrite(c.hal, cfg, cap + DAGU_WIFI_MSI_CAP_ADDR_HIGH,
                             (UINT32)(c.plan.sinkDma >> 32));
                    regWrite(c.hal, cfg, cap + dataOff, 0u);
                } else {
                    regWrite(c.hal, cfg, cap + DAGU_WIFI_MSI_CAP_DATA32, 0u);
                }
                regWrite(c.hal, cfg, cap, daguWifiEpMsiControl(word));
                c.out->epMsiAfter = regRead(c.hal, cfg, cap);
            }
        }
        if ((next == 0u) || (next == cap)) {
            break;   // end of the list, or a loop: the reference's walk has the same two exits
        }
        cap = next;
    }
}

// ---------------------------------------------------------------------------------------------
// C1-1: BUS_MASTER, and the readbacks that are the only reason it is allowed on.
INT32 enableBusMaster(CCtx &c)
{
    // The route *this run* is about to rely on: Phase B's record says which slot and what values,
    // the hardware is asked what it holds right now, and those are the numbers this decision uses.
    const UINT32 parfOffset = DAGU_WIFI_PARF_BDF_TO_SID_TABLE + (4u * c.b->bdfHash);

    dagu_qcom::QcomSmmuSmrInfo smrInfo{};
    if (dagu_qcom::QcomAppsSmmu::ReadSmrInfo(c.b->smrSlot, &smrInfo) ==
        dagu_qcom::QcomSmmuStatus::Ok) {
        c.out->smrRead = smrInfo.smr;
        c.out->s2crRead = smrInfo.s2cr;
    } else {
        c.out->smrRead = 0u;
        c.out->s2crRead = 0u;
    }
    c.out->parfEntry = regRead(c.hal, c.parf(), parfOffset);
    c.out->routeIntact = daguWifiRouteIntact(c.out->smrRead, c.out->s2crRead, c.out->parfEntry,
                                             c.b->smr, c.b->s2cr, c.b->bdfEntry);
    if (!c.out->routeIntact) {
        return c.fail(DAGU_WIFI_C_STAGE_MASTER, DAGU_WIFI_C_ERR_MASTER);
    }

    // The latch this step is judged on has to belong to this run. FSR is W1C and keeps whatever
    // the pre-OS world left in it: `v71` read 0x400 -- PTWF, a walk-fault *qualifier*, with every
    // fault bit clear, sGFSR=0 and BUS_MASTER still clear -- a record that predates this phase's
    // ownership of the bank, not a translation fault. Record the residue, clear exactly the fault
    // mask (the value the kernel clears with, arm-smmu.c:4876), and only then arm the endpoint.
    dagu_qcom::QcomSmmuCbInfo cbInfo{};
    dagu_qcom::QcomSmmuOwner cbOwner = dagu_qcom::QcomSmmuOwner::Wifi;
    if (dagu_qcom::QcomAppsSmmu::ReadCbInfo(c.b->bank, &cbInfo) == dagu_qcom::QcomSmmuStatus::Ok) {
        cbOwner = cbInfo.owner;
    }
    const dagu_qcom::QcomSmmuTranslateHandle smmuH = makePhaseCSmmuHandle(c.b, cbOwner);
    (VOID)dagu_qcom::QcomAppsSmmu::ClearFault(smmuH, &c.out->cbFsrStale);

    // Only the low 16 bits are the command register: [16:31] is the status half (capabilities list,
    // interrupt status, ...), which the endpoint sets on its own. Comparing the whole dword would
    // fail on a live part whose status bits happen to be set -- Phase B masks for the same reason.
    c.out->cmdBefore = regRead(c.hal, c.cfg(), DAGU_WIFI_CFG_COMMAND) & 0xFFFFu;
    const UINT32 want = daguWifiCommandBusMaster(c.out->cmdBefore);

    regWrite(c.hal, c.cfg(), DAGU_WIFI_CFG_COMMAND, want);
    c.busMaster = true;
    c.out->cmdAfter = regRead(c.hal, c.cfg(), DAGU_WIFI_CFG_COMMAND) & 0xFFFFu;
    if (c.out->cmdAfter != want) {
        c.out->cFail |= DAGU_WIFI_C_FAIL_CMD_ECHO;
        return c.fail(DAGU_WIFI_C_STAGE_MASTER, DAGU_WIFI_C_ERR_MASTER);
    }

    // The two faults this step exists to catch: a stage-1 mapping that does not cover the arena
    // (sGFSR) and a stream that faulted on its first access (the private bank's FSR). Both are
    // judged on the bits that *are* faults. FSR is tested against FSR_FAULT and never against
    // "the word is non-zero": TF/AFF/PF/EF/ASF/UUT are the fault classes, MULTI/SS are multiplicity
    // and stall state, and AFR(bit 11)/PTWF(bit 10) only say how the record was produced
    // (DaguWifiBoard.h, DAGU_WIFI_SMMU_CB_FSR_FAULT). CB_FAR is read only as evidence: it is a
    // read-only latch that keeps its last value, so a FAR left over from an earlier boot is not
    // this run's fault -- and a FAR with no fault bit in FSR means nothing at all.
    samplePhaseCSmmuFaults(c.b, c.out);
    if (c.out->gfsr != 0u) {
        c.out->cFail |= DAGU_WIFI_C_FAIL_GFSR;
        return c.fail(DAGU_WIFI_C_STAGE_MASTER, DAGU_WIFI_C_ERR_MASTER);
    }
    if ((c.out->cbFsr & DAGU_WIFI_SMMU_CB_FSR_FAULT) != 0u) {
        c.out->cFail |= DAGU_WIFI_C_FAIL_CTX_FAULT;
        return c.fail(DAGU_WIFI_C_STAGE_MASTER, DAGU_WIFI_C_ERR_MASTER);
    }
    return DAGU_WIFI_C_ERR_NONE;
}

// ---------------------------------------------------------------------------------------------
// C1-2: hand the PBL its 512 KiB SBL.
//
// Three registers and one doorbell, and the whole of it is an *addressing* question: the PBL reads the
// image out of memory the host names, so the only thing this step can get wrong is the address it
// names. It used to name the physical one; Phase B's window map (DaguWifiBoard.h, DAGU_WIFI_IOVA_BASE)
// is what makes the address this step names a constant (0xA0000000) instead of a property of wherever
// the allocator put the arena that boot.

// Read the segment's first word back the way the *device* will see it: through a mapping that cannot
// answer from this core's cache. In the kernel that is a fresh kIOMapInhibitCache mapping of the
// segment's physical page -- created after the clean and released immediately -- so the value has to
// come from DRAM; the host model's arena is plain host memory, so its segment VA is already that.
//
// The distinction is the whole point. A cached read of the VA the copy just wrote can answer from a
// dirty line the flush never wrote back, which would make this evidence agree with a *broken* flush.
// A read that bypasses the cache cannot: it is either what DRAM holds (0x464C457F for a healthy
// SBL, which is an ELF) or it is not, and the operator sees which on the same line as the address.
// Read one dword of a page back the way the *device* will see it: through a lookup that cannot answer
// from this core's cache. In the kernel that is a fresh kIOMapInhibitCache mapping of the page --
// created after the clean and released immediately -- so the value has to come from DRAM; the host
// model's arena is plain host memory, so its VA is already that.
//
// The distinction is the whole point. A cached read of the VA the copy just wrote can answer from a
// dirty line the flush never wrote back, which would make this evidence agree with a *broken* flush.
// A read that bypasses the cache cannot: it is either what DRAM holds (0x464C457F for a healthy
// SBL, which is an ELF; 0xA0000000/0x00080000 for entry 0 of a healthy vector table) or it is not,
// and the operator sees which on the same line as the address.
//
// `byteOff` is what makes one helper serve both users: 0 for a segment word, 0 and 8 for the two
// dwords of the vector table's first entry (address low / size low), 0 again for the sink page.
BOOL peekPhysicalWord(UINT64 pa, UINT32 byteOff, const volatile UINT32 *cachedVa, UINT32 *word)
{
    if ((word == nullptr) || ((byteOff & 0x3u) != 0u) ||
        (byteOff + (UINT32)sizeof(UINT32) > DAGU_WIFI_PT_PAGE_BYTES)) {
        return false;   // not a dword of the page: refuse rather than read whatever is next to it
    }
#if defined(DAGU_WIFI_HOSTED)
    (VOID)pa;
    if (cachedVa == nullptr) {
        return false;   // no host view: the peek cannot answer (and must not claim a zero word)
    }
    *word = cachedVa[byteOff / 4u];
    return true;
#else
    BOOL read = false;

    if (pa != 0u) {
        // IODeviceMemory, not IOMemoryDescriptor::withPhysicalAddress: it is the object for "this
        // physical range", and the exact call package/UsbDagu/DaguUsbCdc.cpp:mapRangeUncached()
        // already makes on this device to look into a DMA range the CPU also holds a cached mapping
        // of -- i.e. the same cacheable/non-cacheable alias pair this peek creates, on the same SoC.
        IODeviceMemory *memory = IODeviceMemory::withRange(
            (IOPhysicalAddress)pa, (IOByteCount)DAGU_WIFI_PT_PAGE_BYTES);
        if (memory != nullptr) {
            // `kIOMapAnywhere | kIOMapInhibitCache` is the pair every other physical-address window
            // in this repo maps with (package/Power/DaguEpss.cpp:276-284, package/Backlight/
            // DualKtz8866.cpp:237-240, package/Bluetooth/DaguBtProbe.cpp:394-399): anywhere picks a
            // free kernel VA, InhibitCache makes the read come from memory rather than a cache line.
            IOMemoryMap *map = memory->map(kIOMapAnywhere | kIOMapInhibitCache);
            if (map != nullptr) {
                const vm_address_t va = map->getVirtualAddress() + (vm_address_t)byteOff;

                *word = *reinterpret_cast<const volatile UINT32 *>(va);
                read = true;
                map->release();
            }
            memory->release();
        }
    }
    // If the uncached mapping could not be made (no mapper, or the descriptor refused the address),
    // fall back to the segment VA: it was just cleaned and invalidated, so that load cannot be a
    // cache hit either -- a weaker mapping, but still a DRAM read. Answering 0 instead would print
    // `sbl0=0x00000000`, i.e. "the image is not there", which would be a lie about the device.
    if (!read && (cachedVa != nullptr)) {
        *word = cachedVa[byteOff / 4u];
        read = true;
    }
    return read;
#endif
}

// Copy `bytes` of the image into arena segment `index`, zero the rest of the segment, and clean it.
BOOL stageSegment(CCtx &c, const DaguWifiFirmwareSet *fw, UINT32 index, UINT32 offset)
{
    if ((index >= DAGU_WIFI_C_BHIE_SEGS_MAX) || (c.plan.segVa[index] == nullptr) ||
        (index >= c.plan.segCount)) {
        return false;
    }
    const UINT32 left = fw->amssBytes - offset;
    const UINT32 take = (left < DAGU_WIFI_C_SBL_BYTES) ? left : DAGU_WIFI_C_SBL_BYTES;
    volatile UINT8 *dst = reinterpret_cast<volatile UINT8 *>(c.plan.segVa[index]);

    copyBytes(fw->amss + offset, take, dst);
    if (take < DAGU_WIFI_C_SBL_BYTES) {
        // Zero the tail of a short segment: the firmware reads the whole 512 KiB the vector table
        // declares, and stale memory there is indistinguishable from a corrupt image.
        zeroBytes(dst + take, DAGU_WIFI_C_SBL_BYTES - take);
    }
    // The segment becomes device-visible only after this clean; the doorbell is written afterwards.
    if (c.hal->flush != nullptr) {
        c.hal->flush(c.hal->ctx, c.plan.segPa[index], DAGU_WIFI_C_SBL_BYTES);
    }
    return true;
}

// C1-2's arm-time gate: the BHI doorbell may only be written once the MHI block is out of SYS_ERR.
//
// The reference does exactly this, and it is why the doorbell below is not simply written:
// j716f_mhi_boot_begin() reads MHI_STATUS once and, when SYSERR is set or MHISTATE says SYS_ERR
// (0xFF), writes MHICTRL.RESET and enters its Resetting phase -- every later step returns until
// that RESET bit has self-cleared before start_sbl() is allowed to touch BHI (J716fMhiBoot.c:70-77
// and 100-104). `v71` reached C1-1 with `mhi_st=0x0000ff04`: MHISTATE=0xFF, SYSERR=1, READY=0, the
// state the chip reports while it is still executing C1-0's MHICTRL.RESET=0x2. A doorbell written
// into that is one nobody answers, and C1-2 would then report BHI_STUCK for a transfer that was
// never started.
//
// One deliberate difference from the reference: a reset is only issued when the chip is *not*
// already holding itself in reset. C1-0's pulse may still be in flight -- that is what `v70` saw at
// 20 ms -- and rewriting the bit would restart the reset instead of waiting it out. A chip that is
// merely slow to clear RESET without reporting SYS_ERR is still armed immediately: that self-clear
// is judged by the READY wait in C1-3, which owns that budget (J716fMhiBoot.c:139-141).
static BOOL armBhiAfterSysErr(CCtx &c)
{
    const UINT32 first = regRead(c.hal, c.bar(), DAGU_WIFI_MHI_STATUS);

    c.out->mhiStatus = first;
    if (first != DAGU_WIFI_XFER_LINK_DOWN) {
        const UINT32 state = (first >> DAGU_WIFI_MHI_STATE_SHIFT) & 0xFFu;

        if ((state != DAGU_WIFI_MHI_STATE_SYSERR) &&
            ((first & DAGU_WIFI_MHI_STATUS_SYSERR) == 0u)) {
            return true;
        }
    }

    BOOL pulsed = false;

    c.stepTicks = 0u;
    for (;;) {
        const UINT32 status = regRead(c.hal, c.bar(), DAGU_WIFI_MHI_STATUS);

        c.out->mhiStatus = status;
        if (status != DAGU_WIFI_XFER_LINK_DOWN) {
            const UINT32 state = (status >> DAGU_WIFI_MHI_STATE_SHIFT) & 0xFFu;
            const BOOL sysErr = (state == DAGU_WIFI_MHI_STATE_SYSERR) ||
                                ((status & DAGU_WIFI_MHI_STATUS_SYSERR) != 0u);

            c.out->mhiCtrlReset = regRead(c.hal, c.bar(), DAGU_WIFI_MHI_CTRL);
            if (!sysErr && ((c.out->mhiCtrlReset & DAGU_WIFI_MHI_CTRL_RESET) == 0u)) {
                return true;
            }
            if (sysErr && !pulsed && ((c.out->mhiCtrlReset & DAGU_WIFI_MHI_CTRL_RESET) == 0u)) {
                // The reference's own trigger: SYS_ERR with no reset in flight means the block needs
                // the reset it would have issued itself. Once, not on every poll.
                regWrite(c.hal, c.bar(), DAGU_WIFI_MHI_CTRL, DAGU_WIFI_MHI_CTRL_RESET);
                c.out->mhiCtrlReset = DAGU_WIFI_MHI_CTRL_RESET;
                pulsed = true;
            }
        } else if ((c.ticks % DAGU_WIFI_C_REFRESH_TICKS) == 0u) {
            // Exception A: the endpoint's own PCIe core reset while this waits. Re-arm BAR0 and the
            // command register, or the reads above are answers from an unmapped window.
            recoverPcieCore(c);
        }
        if (!c.tick()) {
            return false;
        }
    }
}

// The PBL's verdict, all four registers at once (F3). `BHI_ERRCODE` says the image was refused; the
// three ERRDBG words say where the decode/copy stopped, and they are scratch unless the verdict is
// ERROR -- so this is called only on the two failure exits of C1-2, never on the success path.
VOID readBhiError(CCtx &c, volatile UINT32 *bar, UINT32 bhi)
{
    c.out->bhiErrCode = regRead(c.hal, bar, bhi + DAGU_WIFI_BHI_ERRCODE);
    c.out->bhiDbg1 = regRead(c.hal, bar, bhi + DAGU_WIFI_BHI_ERRDBG1);
    c.out->bhiDbg2 = regRead(c.hal, bar, bhi + DAGU_WIFI_BHI_ERRDBG2);
    c.out->bhiDbg3 = regRead(c.hal, bar, bhi + DAGU_WIFI_BHI_ERRDBG3);
}

INT32 runSbl(CCtx &c, const DaguWifiFirmwareSet *fw)
{
    if (fw == nullptr) {
        return c.fail(DAGU_WIFI_C_STAGE_SBL, DAGU_WIFI_C_ERR_ARG);
    }
    volatile UINT32 *bar = c.bar();
    const UINT32 bhi = c.b->mhiBhi;

    // (a0) The doorbell is addressed to the PBL. Read the execution environment *before* anything is
    //      staged or written, so the record says what the chip was already running rather than what the
    //      doorbell made it say afterwards (F4).
    //        * AMSS/WFW: the firmware is already in mission mode. There is no SBL waiting for an image,
    //          so nothing is staged and no doorbell is written -- handing a running firmware a second
    //          image is the one destructive thing this phase could do. C1-3/C1-4 are skipped and C1-5
    //          confirms the state (the reference treats this as the end of the boot, J716fMhiBoot.c:132-135).
    //        * anything else that is not PBL (SBL, RDDM, a dead read): refuse. The transfer would be a
    //          doorbell nobody is listening for, and the failure would surface as a BHI timeout three
    //          steps removed from the cause.
    c.out->sblEeBefore = regRead(c.hal, bar, bhi + DAGU_WIFI_BHI_EXECENV);
    if ((c.out->sblEeBefore == DAGU_WIFI_BHI_EE_AMSS) ||
        (c.out->sblEeBefore == DAGU_WIFI_BHI_EE_WFW)) {
        c.missionEarly = true;
        c.out->execEnv = c.out->sblEeBefore;
        return DAGU_WIFI_C_ERR_NONE;
    }
    if (c.out->sblEeBefore != DAGU_WIFI_BHI_EE_PBL) {
        // A dead block reads all-ones here, and that is a link fault, not "somebody else is running":
        // the bit mask has to say which, because the two have nothing in common beyond the refusal.
        c.out->cFail |= (c.out->sblEeBefore == DAGU_WIFI_XFER_LINK_DOWN)
                            ? DAGU_WIFI_C_FAIL_LINK_DOWN
                            : DAGU_WIFI_C_FAIL_EE_PRE;
        return c.fail(DAGU_WIFI_C_STAGE_SBL, DAGU_WIFI_C_ERR_SBL);
    }

    // segment 0 is the SBL itself: the first 512 KiB of amss20.bin (phase-c-design.md F4).
    if (!stageSegment(c, fw, 0u, 0u)) {
        return c.fail(DAGU_WIFI_C_STAGE_SBL, DAGU_WIFI_C_ERR_LAYOUT);
    }
    // D1: the clean inside stageSegment() is only worth as much as the proof that it reached DRAM.
    // Read the first word of the segment back through a mapping that bypasses this core's cache, and
    // put it on the record before anything is published: a 0x464C457F here is an ELF the PBL can
    // execute, and every other value says the transfer would have handed the chip stale memory
    // (the flush) or the wrong page (the address) -- two failures that used to be indistinguishable
    // from a PBL that silently refused a good image.
    {
        UINT32 word = 0u;

        (VOID)peekPhysicalWord(c.plan.segPa[0], 0u, c.plan.segVa[0], &word);
        c.out->sblWord0 = word;
    }

    // (a) Arm-time gate: a doorbell written into a chip that is still in SYS_ERR is dropped, and the
    //     stage would then blame the transfer. See armBhiAfterSysErr() for the reference's own rule.
    if (!armBhiAfterSysErr(c)) {
        c.out->cFail |= (c.out->mhiStatus == DAGU_WIFI_XFER_LINK_DOWN)
                            ? DAGU_WIFI_C_FAIL_LINK_DOWN
                            : DAGU_WIFI_C_FAIL_SYSERR;
        if ((c.out->mhiCtrlReset & DAGU_WIFI_MHI_CTRL_RESET) != 0u) {
            c.out->cFail |= DAGU_WIFI_C_FAIL_MHI_READY;
        }
        return c.fail(DAGU_WIFI_C_STAGE_SBL, DAGU_WIFI_C_ERR_SBL);
    }


    c.out->sblSeq = DAGU_WIFI_C_SEQ_FIRST;
    // The kernel writes BHI_STATUS = 0 first (mhi_boot.c:380). j716f gets away without it, but there
    // is no reason to start an image transfer on top of a previous boot's completion state.
    //
    // IMGADDR is the *device-visible* address (`segDma`), never the physical one: Phase B translated
    // IOVA 0xA0000000 -> PA, so handing the PBL `segPa[0]` would give it an address it cannot drive --
    // that is exactly what `v72` did (0x00000156b00000, 35 bits) and the PBL answered with
    // BHI_STATUS=0xFFFFFFFF / BHI_ERRCODE=0xef128100. Every working configuration keeps this register
    // under 4 GiB; the window makes that a constant rather than a property of the allocator.
    c.out->bhiAddrLo = (UINT32)c.plan.segDma[0];
    c.out->bhiAddrHi = (UINT32)(c.plan.segDma[0] >> 32);
    c.out->bhiSz = DAGU_WIFI_C_SBL_BYTES;
    regWrite(c.hal, bar, bhi + DAGU_WIFI_BHI_STATUS, 0u);
    // F5: read the clear back. The record used to carry a hard-wired 0 here, which says "we wrote 0"
    // and not "the register is 0" -- the same defect as printing a zero-initialised field. On a real
    // part this is the first register of the transfer block to answer, so a non-zero readback here is
    // the earliest possible warning that the PBL never took the clear and the doorbell below is about to
    // be written into somebody else's completion state.
    c.out->bhiRaw = regRead(c.hal, bar, bhi + DAGU_WIFI_BHI_STATUS);
    regWrite(c.hal, bar, bhi + DAGU_WIFI_BHI_INTVEC, 0u);
    regWrite(c.hal, bar, bhi + DAGU_WIFI_BHI_IMGADDR_HI, c.out->bhiAddrHi);
    regWrite(c.hal, bar, bhi + DAGU_WIFI_BHI_IMGADDR_LO, c.out->bhiAddrLo);
    regWrite(c.hal, bar, bhi + DAGU_WIFI_BHI_IMGSIZE, c.out->bhiSz);
    // Read the three transfer registers back *before* the doorbell: a write the chip dropped must be
    // visible as a mismatch here rather than as a transfer that silently never happened.
    c.out->bhiAddrEchoHi = regRead(c.hal, bar, bhi + DAGU_WIFI_BHI_IMGADDR_HI);
    c.out->bhiAddrEchoLo = regRead(c.hal, bar, bhi + DAGU_WIFI_BHI_IMGADDR_LO);
    c.out->bhiSzEcho = regRead(c.hal, bar, bhi + DAGU_WIFI_BHI_IMGSIZE);
    regWrite(c.hal, bar, bhi + DAGU_WIFI_BHI_IMGTXDB, c.out->sblSeq);

    BOOL sawLinkDown = false;

    c.stepTicks = 0u;
    for (;;) {
        const UINT32 status = regRead(c.hal, bar, bhi + DAGU_WIFI_BHI_STATUS);
        // A second opinion from the same 512 KiB block: BHI_STATUS all-ones means "nothing answered"
        // only if the *rest* of the block is all-ones too. `v72` printed mhi_st=0x00000000 next to
        // bhi_st=0xffffffff -- the register file was answering, so the all-ones status was a real
        // ERROR verdict and the ERRCODE behind it was worth reading.
        const UINT32 mhiLive = regRead(c.hal, bar, DAGU_WIFI_MHI_STATUS);
        const BOOL busAlive = daguWifiXferBusAlive(mhiLive);
        UINT32 verdict = daguWifiXferVerdict(status, c.out->sblSeq, busAlive);

        c.out->bhiStatus = status;
        c.out->mhiStatus = mhiLive;
        if (status == DAGU_WIFI_XFER_LINK_DOWN) {
            c.out->bhiOnes++;
            // A live block whose status is all-ones gets the grace before it is called ERROR: the PBL
            // updates this register asynchronously, and 200 ms of patience cannot cost a working
            // transfer while `v72`'s ten seconds of waiting certainly cost a flash cycle.
            if (busAlive && (verdict == DAGU_WIFI_C_VERDICT_ERROR) &&
                (c.out->bhiOnes <= DAGU_WIFI_C_BHI_ONES_GRACE)) {
                verdict = DAGU_WIFI_C_VERDICT_PENDING;
            }
            // Exception A also happens here: the QCA6390 resets its own PCIe core while the PBL
            // copies the image, and the reference re-arms BAR0/COMMAND on the same 40 x 5 ms cadence
            // from inside its *whole* boot loop -- not only around the READY wait
            // (J716fWcnProbe.cpp:1966-1974). Without this the SBL handover reports LINK_DOWN for a
            // core that is merely between resets.
            // Only a *dead* block is that reset: an all-ones status next to a live MHI_STATUS is the
            // PBL's ERROR verdict (state=3), and re-arming BAR0 for it is 10 s of nothing.
            if (!busAlive) {
                sawLinkDown = true;
            }
            if (!busAlive && ((c.ticks % DAGU_WIFI_C_REFRESH_TICKS) == 0u)) {
                recoverPcieCore(c);
            }
        }
        if (verdict == DAGU_WIFI_C_VERDICT_SUCCESS) {
            c.out->sblSeqEchoed = daguWifiXferSeqEchoed(status, c.out->sblSeq);
            break;
        }
        if (verdict == DAGU_WIFI_C_VERDICT_ERROR) {
            readBhiError(c, bar, bhi);
            c.out->cFail |= DAGU_WIFI_C_FAIL_BHI_STATE;
            return c.fail(DAGU_WIFI_C_STAGE_SBL, DAGU_WIFI_C_ERR_SBL);
        }
        if (!c.tick()) {
            readBhiError(c, bar, bhi);
            c.out->cFail |= sawLinkDown ? DAGU_WIFI_C_FAIL_LINK_DOWN
                                        : DAGU_WIFI_C_FAIL_BHI_STUCK;
            return c.fail(DAGU_WIFI_C_STAGE_SBL, DAGU_WIFI_C_ERR_SBL);
        }
    }

    // Record what the chip says it is running now. It is *not* required to be SBL yet: the SBL only
    // becomes the active environment after READY + contexts + M0, which is C1-3. Waiting for it here
    // would be waiting for something this step cannot cause.
    c.out->sblEe = regRead(c.hal, bar, bhi + DAGU_WIFI_BHI_EXECENV);
    return DAGU_WIFI_C_ERR_NONE;
}

// ---------------------------------------------------------------------------------------------
// ER0: consume and acknowledge whatever the SBL has posted.
//
// This is the reference's ackQca6390MhiEvents() (J716fWcnProbe.cpp:1797-1829), and it exists here for a
// reason that has nothing to do with channels: the SBL's *own* "I am up" signal is an EE event on this
// ring, and Linux only starts the BHIe transfer after that event has been consumed (mhi_main.c:1260-1290
// sets `mhi_cntrl->ee` from it; mhi_boot.c:655-670 then loads AMSS). Reading BHI_EXECENV alone says the
// SBL is executing, not that it is listening -- see DAGU_WIFI_C_SBL_SETTLE_POLLS.
//
// The context block is device-writable memory: the SBL advances the read pointer at +28 and writes the
// event descriptors into the ring. Both are cleaned+invalidated before they are read, or the loads answer
// the host's own lines. The host's half is the consumed pointer at +36 plus the ERDB write, exactly the
// pair the reference updates (`ctx + 36`) and rings (`erdb + 8 * ring`).
//
// Returns 1 when an event was consumed (and the doorbell written), 0 when nothing new arrived -- the
// normal case for every poll after the first one.
UINT32 consumeEventRing(CCtx &c)
{
    if ((c.plan.ctxVa == nullptr) || (c.plan.ctxPa == 0u) || (c.plan.ctxDma == 0u) ||
        (c.out->erdb == 0u)) {
        return 0u;
    }
    // Same bound C1-3 applied before it wrote the doorbells: the array has to be inside this run's BAR0.
    if ((c.out->erdb + (8u * DAGU_WIFI_MHI_EV_RINGS)) > c.b->bar0Size) {
        return 0u;
    }
    const UINT32 evOff = daguWifiMhiCtxEvOff();
    const UINT32 ctxPageOff = evOff & ~(DAGU_WIFI_PT_PAGE_BYTES - 1u);
    const UINT32 ringOff = daguWifiMhiErRingOff(0u);
    const UINT64 base = c.plan.ctxDma + ringOff;
    const UINT64 bytes = (UINT64)daguWifiMhiErBytes(0u);

    if (c.hal->flush != nullptr) {
        c.hal->flush(c.hal->ctx, c.plan.ctxPa + ctxPageOff, DAGU_WIFI_PT_PAGE_BYTES);
    }
    const UINT64 rp = memRead64(c.plan.ctxVa, evOff + 28u);
    const UINT64 consumed = daguWifiErConsumePointer(base, bytes, rp, c.erRp);

    if (consumed == 0u) {
        return 0u;
    }
    // The element that just arrived is the one `rp` points past. Its two type words are the only thing
    // this step reads from the ring: the descriptors themselves belong to C-2.
    {
        const UINT64 newest = (rp == base) ? ((base + bytes) - (UINT64)DAGU_WIFI_MHI_ELEM_BYTES)
                                           : (rp - (UINT64)DAGU_WIFI_MHI_ELEM_BYTES);
        const UINT32 at = (UINT32)(newest - base);

        if ((at + DAGU_WIFI_MHI_ELEM_BYTES) <= (UINT32)bytes) {
            if (c.hal->flush != nullptr) {
                c.hal->flush(c.hal->ctx, c.plan.ctxPa + ringOff, DAGU_WIFI_PT_PAGE_BYTES);
            }
            const UINT32 dword0 = memRead32(c.plan.ctxVa, ringOff + at + 8u);
            const UINT32 dword1 = memRead32(c.plan.ctxVa, ringOff + at + 12u);

            if (daguWifiErElementIsEeSbl(dword0, dword1)) {
                c.out->erEe++;
            }
        }
    }
    memWrite64(c.plan.ctxVa, evOff + 36u, consumed);
    if (c.hal->flush != nullptr) {
        c.hal->flush(c.hal->ctx, c.plan.ctxPa + ctxPageOff, DAGU_WIFI_PT_PAGE_BYTES);
    }
    regWrite64(c.hal, c.bar(), c.out->erdb, consumed);
    // The *device* pointer, not the one just published: the device keeps its own until it posts again,
    // and a state that compared the published value would ack the same event on every poll.
    c.erRp = rp;
    c.out->erEvents++;
    return 1u;
}

// ---------------------------------------------------------------------------------------------
// C1-3: MHI contexts + M0, then the hand-over to the SBL.
INT32 runContexts(CCtx &c)
{
    volatile UINT32 *bar = c.bar();

    // (a) READY. The MHI block reports READY once the SBL has taken over the endpoint; nothing may be
    //     written into the context arrays before that, because the firmware has not claimed them.
    c.stepTicks = 0u;
    for (;;) {
        const UINT32 status = regRead(c.hal, bar, DAGU_WIFI_MHI_STATUS);

        c.out->mhiStatus = status;
        if (status != DAGU_WIFI_XFER_LINK_DOWN) {
            const UINT32 state = (status >> DAGU_WIFI_MHI_STATE_SHIFT) & 0xFFu;

            if ((state == DAGU_WIFI_MHI_STATE_SYSERR) ||
                ((status & DAGU_WIFI_MHI_STATUS_SYSERR) != 0u)) {
                c.out->cFail |= DAGU_WIFI_C_FAIL_SYSERR;
                return c.fail(DAGU_WIFI_C_STAGE_CTX, DAGU_WIFI_C_ERR_CTX);
            }
            if ((status & DAGU_WIFI_MHI_STATUS_READY) != 0u) {
                // The reference's WaitReady requires *both*: READY set and MHICTRL.RESET clear
                // (J716fMhiBoot.c:139-141). A chip that says READY while still holding itself in
                // reset is not ready, and starting the contexts against it would look like a
                // firmware fault three steps later.
                c.out->mhiCtrlReset = regRead(c.hal, bar, DAGU_WIFI_MHI_CTRL);
                if ((c.out->mhiCtrlReset & DAGU_WIFI_MHI_CTRL_RESET) == 0u) {
                    break;
                }
            }
        }
        if ((status == DAGU_WIFI_XFER_LINK_DOWN) &&
            ((c.ticks % DAGU_WIFI_C_REFRESH_TICKS) == 0u)) {
            recoverPcieCore(c);
        }
        if (!c.tick()) {
            c.out->cFail |= DAGU_WIFI_C_FAIL_MHI_READY;
            return c.fail(DAGU_WIFI_C_STAGE_CTX, DAGU_WIFI_C_ERR_CTX);
        }
    }
    c.out->mhiReadyAt = c.ticks;

    // (b) The context block. Channel contexts stay zero (no channel is started in C-1); the two event
    //     rings and the command ring are the ones the firmware needs in order to talk to us at all.
    volatile UINT32 *ctx = c.plan.ctxVa;

    if (ctx == nullptr) {
        return c.fail(DAGU_WIFI_C_STAGE_CTX, DAGU_WIFI_C_ERR_LAYOUT);
    }
    if (!zeroWords(ctx, DAGU_WIFI_MHI_CTX_BLOCK_BYTES)) {
        return c.fail(DAGU_WIFI_C_STAGE_CTX, DAGU_WIFI_C_ERR_LAYOUT);
    }
    for (UINT32 ring = 0u; ring < DAGU_WIFI_MHI_EV_RINGS; ring++) {
        const UINT32 at = daguWifiMhiCtxEvOff() + (ring * DAGU_WIFI_MHI_CTX_BYTES);
        const UINT32 bytes = daguWifiMhiErBytes(ring);
        // The firmware writes these addresses into its own DMA descriptors, so this is the device side
        // (`ctxDma`), never the physical side. A ring base above 4 GiB would be a ring the SBL cannot
        // read -- the same class of defect as the C1-2 IMGADDR, one stage later.
        const UINT64 base = c.plan.ctxDma + daguWifiMhiErRingOff(ring);

        c.out->ctxErBase[ring] = base;
        // Interrupt moderation: 0 for the control ring, 1 ms for the data ring (the reference writes
        // (1 << 16) for 1 ms). The value is in microseconds in the high half of field 0.
        memWrite32(ctx, at + 0u, (ring == 0u) ? 0u : (DAGU_WIFI_MHI_ER_MODERATION_MS << 16));
        memWrite32(ctx, at + 4u, DAGU_WIFI_MHI_ER_TYPE_VALID);
        memWrite32(ctx, at + 8u, ring + 1u);    // MSI vector; unused while MSI is polled
        memWrite64(ctx, at + 12u, base);        // ring base
        memWrite64(ctx, at + 20u, (UINT64)bytes);
        memWrite64(ctx, at + 28u, base);        // read pointer
        memWrite64(ctx, at + 36u, base + (UINT64)bytes - DAGU_WIFI_MHI_ELEM_BYTES);
    }
    // ER0's write pointer as programmed is the state the host has already acknowledged: the first event
    // the SBL posts moves it, and consumeEventRing() only then updates the context and rings the ERDB.
    c.erRp = c.plan.ctxDma + daguWifiMhiErRingOff(0u);
    {
        const UINT32 at = daguWifiMhiCtxCmdOff();
        const UINT64 base = c.plan.ctxDma + daguWifiMhiCmdRingOff();

        c.out->ctxCmdBase = base;
        memWrite64(ctx, at + 12u, base);
        memWrite64(ctx, at + 20u, (UINT64)(DAGU_WIFI_MHI_CMD_ELEMS * DAGU_WIFI_MHI_ELEM_BYTES));
        memWrite64(ctx, at + 28u, base);
        memWrite64(ctx, at + 36u, base);
    }
    // One clean for the whole block: this is the only memory the firmware reads with DMA, and a
    // half-cleaned context array is a silent hang in the state machine above.
    if (c.hal->flush != nullptr) {
        c.hal->flush(c.hal->ctx, c.plan.ctxPa, DAGU_WIFI_MHI_CTX_BLOCK_BYTES);
    }

    // (c) Hand the firmware the three array addresses, then NER=2 (the two rings above).
    // The three array bases the firmware walks: device side as well, for the same reason as the rings.
    regWrite64(c.hal, bar, DAGU_WIFI_MHI_CCABAP, c.plan.ctxDma + 0u);
    regWrite64(c.hal, bar, DAGU_WIFI_MHI_ECABAP, c.plan.ctxDma + daguWifiMhiCtxEvOff());
    regWrite64(c.hal, bar, DAGU_WIFI_MHI_CRCBAP, c.plan.ctxDma + daguWifiMhiCtxCmdOff());
    // The transfer windows are the whole address space: nothing in C-1 filters by address, and a
    // limit that does not include the arena would refuse every ring the firmware is given.
    regWrite64(c.hal, bar, DAGU_WIFI_MHI_CTRL_BASE, 0u);
    regWrite64(c.hal, bar, DAGU_WIFI_MHI_CTRL_LIMIT, 0xFFFFFFFFULL);
    regWrite64(c.hal, bar, DAGU_WIFI_MHI_DATA_BASE, 0u);
    regWrite64(c.hal, bar, DAGU_WIFI_MHI_DATA_LIMIT, 0xFFFFFFFFULL);
    c.out->mhiCfg = daguWifiMhiCfgWithNer(regRead(c.hal, bar, DAGU_WIFI_MHI_CFG),
                                          DAGU_WIFI_MHI_EV_RINGS);
    regWrite(c.hal, bar, DAGU_WIFI_MHI_CFG, c.out->mhiCfg);

    // (d) The event-ring doorbells: write back "read pointer - 1 element" as the write pointer, which
    //     is the state the firmware expects for an empty ring.
    const UINT32 erdb = regRead(c.hal, bar, DAGU_WIFI_MHI_ERDB);

    c.out->erdb = erdb;
    if ((erdb != 0u) && (erdb + (8u * DAGU_WIFI_MHI_EV_RINGS) <= c.b->bar0Size)) {
        for (UINT32 ring = 0u; ring < DAGU_WIFI_MHI_EV_RINGS; ring++) {
            const UINT64 wp = c.out->ctxErBase[ring] + daguWifiMhiErBytes(ring) -
                              DAGU_WIFI_MHI_ELEM_BYTES;

            regWrite64(c.hal, bar, erdb + (8u * ring), wp);
        }
    }

    // (e) M0. State 2, RESET cleared, every other control bit preserved.
    const UINT32 ctrl = regRead(c.hal, bar, DAGU_WIFI_MHI_CTRL);

    regWrite(c.hal, bar, DAGU_WIFI_MHI_CTRL,
             (ctrl & ~DAGU_WIFI_MHI_STATE_MASK & ~DAGU_WIFI_MHI_CTRL_RESET) |
                 (DAGU_WIFI_MHI_STATE_M0 << DAGU_WIFI_MHI_STATE_SHIFT));

    // (f) EE == SBL: the SBL is now the environment the BHIe doorbell is addressed to, and this is the
    //     readback that separates C1-3 from C1-4. It is *not* sufficient on its own: the SBL sets this
    //     word when it starts running and only then finishes arming its BHIe engine, so a doorbell rung
    //     on the first read can be dropped -- and C1-4 would then poll TXVECSTATUS == RESET for its whole
    //     budget, which is exactly `cstg=8 cerr=-69 cfail=0x080 bhie_st=0x00000000`. Two things therefore
    //     happen here before the handover is declared:
    //       1. ER0 is consumed and acknowledged on every pass. The SBL's own EE event on that ring is the
    //          signal Linux loads the image on (mhi_main.c:1260-1290), and j716f acks the same ring on
    //          every 5 ms pass of its boot loop (J716fWcnProbe.cpp:1976-1981, :1797-1829).
    //       2. Failing that event, `EE == SBL` has to stand for DAGU_WIFI_C_SBL_SETTLE_POLLS passes, so a
    //          single sample taken while the SBL is still arming cannot be mistaken for a settled one.
    UINT32 sblPolls = 0u;

    c.stepTicks = 0u;
    for (;;) {
        const UINT32 ee = regRead(c.hal, bar, c.b->mhiBhi + DAGU_WIFI_BHI_EXECENV);

        c.out->execEnv = ee;
        if (ee == DAGU_WIFI_BHI_EE_SBL) {
            if (sblPolls == 0u) {
                // The settle window gets its own budget: the wait above may have spent all of its own on a
                // slow SBL, and losing the handover on the last tick would be a false EE_SBL.
                c.stepTicks = 0u;
            }
            const UINT32 eeEvents = c.out->erEe;

            (VOID)consumeEventRing(c);
            sblPolls++;
            if ((c.out->erEe != eeEvents) || (sblPolls >= DAGU_WIFI_C_SBL_SETTLE_POLLS)) {
                c.out->sblSettle = sblPolls;
                return DAGU_WIFI_C_ERR_NONE;
            }
        } else if ((ee == DAGU_WIFI_BHI_EE_AMSS) || (ee == DAGU_WIFI_BHI_EE_WFW)) {
            // The reference treats this as the *end* of the boot, not as a failure: while waiting for
            // SBL, `ee == AMSS || ee == WFW` completes it (J716fMhiBoot.c:132-135). Whoever loaded
            // the firmware, the endpoint is in mission mode -- which is what C-1 is for -- and
            // handing it a second image now would be the one destructive thing this phase could do.
            c.missionEarly = true;
            return DAGU_WIFI_C_ERR_NONE;
        } else {
            sblPolls = 0u;
            if (ee == 3u) {   // RDDM: the SBL crashed before it took over
                c.out->cFail |= DAGU_WIFI_C_FAIL_EE_SBL;
                return c.fail(DAGU_WIFI_C_STAGE_CTX, DAGU_WIFI_C_ERR_CTX);
            }
            if ((ee == DAGU_WIFI_XFER_LINK_DOWN) && ((c.ticks % DAGU_WIFI_C_REFRESH_TICKS) == 0u)) {
                recoverPcieCore(c);
            }
        }
        if (!c.tick()) {
            c.out->cFail |= DAGU_WIFI_C_FAIL_EE_SBL;
            return c.fail(DAGU_WIFI_C_STAGE_CTX, DAGU_WIFI_C_ERR_CTX);
        }
    }
}

// ---------------------------------------------------------------------------------------------
// C1-4: the whole image through BHIe.
INT32 runBhie(CCtx &c, const DaguWifiFirmwareSet *fw)
{
    if ((fw == nullptr) || (c.plan.tableVa == nullptr) || (c.plan.segCount == 0u)) {
        return c.fail(DAGU_WIFI_C_STAGE_BHIE, DAGU_WIFI_C_ERR_ARG);
    }

    // (a) All the segments, then the vector table. The table is built from the *planned device* bases
    //     (`segDma`, i.e. IOVA 0xA0000000 + offset), never from the physical ones -- the SBL fetches
    //     through the same stage-1 window BHI used, so a PA in an entry is a copy the SBL cannot make
    //     (`v72`'s table did exactly that). The bytes the firmware reads are the bytes the host wrote.
    for (UINT32 i = 0u; i < c.plan.segCount; i++) {
        if (!stageSegment(c, fw, i, i * DAGU_WIFI_C_SBL_BYTES)) {
            return c.fail(DAGU_WIFI_C_STAGE_BHIE, DAGU_WIFI_C_ERR_LAYOUT);
        }
    }
    DaguWifiBhieEntry *table = reinterpret_cast<DaguWifiBhieEntry *>(
        const_cast<UINT32 *>(c.plan.tableVa));
    // The entries carry the device-visible addresses, not the physical ones: the SBL reads this table
    // and copies from what it names, so a physical address above 4 GiB is a copy that cannot happen.
    const UINT32 entries = daguWifiBhieEntryBuild(table, DAGU_WIFI_C_BHIE_SEGS_MAX, c.plan.segDma,
                                                  fw->amssBytes, DAGU_WIFI_C_SBL_BYTES);

    if (entries != c.plan.segCount) {
        return c.fail(DAGU_WIFI_C_STAGE_BHIE, DAGU_WIFI_C_ERR_LAYOUT);
    }
    c.out->entries = entries;
    c.out->tableBytes = daguWifiBhieTableBytes(entries);
    if (c.hal->flush != nullptr) {
        c.hal->flush(c.hal->ctx, c.plan.tablePa, DAGU_WIFI_PT_PAGE_BYTES);
    }
    // `v77`'s first new observation: read entry 0 back out of DRAM, through the uncached peek, *now*
    // -- after the flush and before the doorbell. `v76` published the table and then watched
    // TXVECSTATUS stay 0 for ten seconds, which cannot tell "the table never reached DRAM" from "the
    // published address is not the one the SBL reads" from "the SBL never looked". Entry 0 is
    // `{u64 address, u64 size}`, so 0xA0000000 at +0 and 0x00080000 at +8 are the host's statement
    // that the bytes the SBL will fetch are the bytes it was told about. Recorded unconditionally and
    // printed only on a mismatch (see daguWifiFormatPhaseCFail): this must not abort the step, because
    // one boot has to yield the peek *and* the doorbell evidence -- that is the whole point of a single
    // run's output.
    {
        UINT32 w0 = 0u;
        UINT32 w2 = 0u;
        const BOOL ok0 = peekPhysicalWord(c.plan.tablePa, 0u, c.plan.tableVa, &w0);
        // The size half of the same entry: byte offset 8 of the *same* page, so one mapping serves
        // both reads and the cachedVa fallback is the table's own base view.
        const BOOL ok2 = peekPhysicalWord(c.plan.tablePa, 8u, c.plan.tableVa, &w2);

        c.out->tableWord0 = w0;
        c.out->tableWord2 = w2;
        c.out->tablePeekOk = ok0 && ok2;
    }

    // (b) The environment, read again *now*. C1-3 finished on a settled SBL, but this is a separate
    //     decision: the BHIe registers below are addressed to whatever environment is running, and an
    //     SBL that crashed into RDDM (3) or already handed over to AMSS (2) after that read must not be
    //     given an image. The reference makes the same read part of its BHIe step rather than trusting
    //     an earlier one (`WaitSbl` re-reads EXECENV on every pass, J716fMhiBoot.c:126-135).
    volatile UINT32 *bar = c.bar();
    const UINT32 bhie = c.b->mhiBhie;
    const UINT32 eeBefore = regRead(c.hal, bar, c.b->mhiBhi + DAGU_WIFI_BHI_EXECENV);

    c.out->execEnv = eeBefore;
    c.out->bhieOff = bhie;
    if ((eeBefore == DAGU_WIFI_BHI_EE_AMSS) || (eeBefore == DAGU_WIFI_BHI_EE_WFW)) {
        // The firmware is already running. There is no SBL waiting for an image, and handing a live
        // firmware a second one is the single destructive thing this phase could do. C1-5 confirms the
        // state this phase was aiming for.
        c.missionEarly = true;
        return DAGU_WIFI_C_ERR_NONE;
    }
    if (eeBefore != DAGU_WIFI_BHI_EE_SBL) {
        c.out->cFail |= DAGU_WIFI_C_FAIL_EE_SBL;
        return c.fail(DAGU_WIFI_C_STAGE_BHIE, DAGU_WIFI_C_ERR_BHIE);
    }

    // (c) The vector table, then the doorbell. One sequence number per handover, so the two transfers can
    //     never be confused by a stale completion register.
    c.out->bhieSeq = (DAGU_WIFI_C_SEQ_FIRST + 1u) & DAGU_WIFI_BHI_SEQ_MASK;
    if (c.out->bhieSeq == 0u) {
        c.out->bhieSeq = 1u;
    }
    c.out->bhieAddrHi = (UINT32)(c.plan.tableDma >> 32);
    c.out->bhieAddrLo = (UINT32)c.plan.tableDma;
    c.out->bhieSz = c.out->tableBytes;
    regWrite(c.hal, bar, bhie + DAGU_WIFI_BHIE_TXVECADDR_HI, c.out->bhieAddrHi);
    regWrite(c.hal, bar, bhie + DAGU_WIFI_BHIE_TXVECADDR_LO, c.out->bhieAddrLo);
    regWrite(c.hal, bar, bhie + DAGU_WIFI_BHIE_TXVECSIZE, c.out->bhieSz);
    // Read the three words back *before* the doorbell, for the same reason C1-2 reads IMGADDR back: a
    // write the chip dropped must be visible as a mismatch here instead of as a transfer that silently
    // never started (`bhie_st` stays 0 either way, so the programmed words are the only evidence that
    // separates "the SBL ignored the doorbell" from "the doorbell was rung at an address nobody stored").
    c.out->bhieAddrEchoHi = regRead(c.hal, bar, bhie + DAGU_WIFI_BHIE_TXVECADDR_HI);
    c.out->bhieAddrEchoLo = regRead(c.hal, bar, bhie + DAGU_WIFI_BHIE_TXVECADDR_LO);
    c.out->bhieSzEcho = regRead(c.hal, bar, bhie + DAGU_WIFI_BHIE_TXVECSIZE);
    if ((c.out->bhieAddrEchoHi != c.out->bhieAddrHi) ||
        (c.out->bhieAddrEchoLo != c.out->bhieAddrLo) || (c.out->bhieSzEcho != c.out->bhieSz)) {
        c.out->cFail |= DAGU_WIFI_C_FAIL_BHIE_ECHO;
        c.out->bhieSeq = 0u;   // nothing was handed over: no sequence exists for this attempt
        return c.fail(DAGU_WIFI_C_STAGE_BHIE, DAGU_WIFI_C_ERR_BHIE);
    }
    // (d) The last thing read before the only destructive write in this step: the doorbell belongs to the
    //     SBL and to nothing else. Reading EXECENV here rather than reusing eeBefore is deliberate -- the
    //     three writes above take time, and this is the read the doorbell is actually judged by.
    const UINT32 eeDoorbell = regRead(c.hal, bar, c.b->mhiBhi + DAGU_WIFI_BHI_EXECENV);

    c.out->execEnv = eeDoorbell;
    if ((eeDoorbell == DAGU_WIFI_BHI_EE_AMSS) || (eeDoorbell == DAGU_WIFI_BHI_EE_WFW)) {
        c.missionEarly = true;
        c.out->bhieSeq = 0u;
        return DAGU_WIFI_C_ERR_NONE;
    }
    if (eeDoorbell != DAGU_WIFI_BHI_EE_SBL) {
        c.out->cFail |= DAGU_WIFI_C_FAIL_EE_SBL;
        c.out->bhieSeq = 0u;
        return c.fail(DAGU_WIFI_C_STAGE_BHIE, DAGU_WIFI_C_ERR_BHIE);
    }
    regWrite(c.hal, bar, bhie + DAGU_WIFI_BHIE_TXVECDB, c.out->bhieSeq);
    // `v77`'s second observation: read the doorbell back immediately. TXVECDB is write-only on this IP,
    // so a zero is not a defect -- but a write that never left the host and one the SBL ignored are
    // indistinguishable from TXVECSTATUS alone, and this is the only register pair that separates them.
    c.out->bhieDbAfter = regRead(c.hal, bar, bhie + DAGU_WIFI_BHIE_TXVECDB);

    BOOL sawLinkDown = false;

    c.stepTicks = 0u;
    for (;;) {
        // The SBL keeps using ER0 while it copies (its EE event is already there, and the AMSS transition
        // event follows). Consuming the ring here is what the reference's own boot loop does on every pass
        // (J716fWcnProbe.cpp:1976-1981); leaving the events in place is the one difference between this
        // loop and a host that has an interrupt handler draining them.
        (VOID)consumeEventRing(c);
        const UINT32 status = regRead(c.hal, bar, bhie + DAGU_WIFI_BHIE_TXVECSTATUS);
        // Same second opinion as C1-2: all-ones is a dead block only if MHI_STATUS agrees, otherwise
        // it is the SBL reporting ERROR with a full-ones sequence.
        const UINT32 mhiLive = regRead(c.hal, bar, DAGU_WIFI_MHI_STATUS);
        const BOOL busAlive = daguWifiXferBusAlive(mhiLive);
        const UINT32 verdict = daguWifiXferVerdict(status, c.out->bhieSeq, busAlive);

        c.out->bhieStatus = status;
        c.out->mhiStatus = mhiLive;
        if (status == DAGU_WIFI_XFER_LINK_DOWN) {
            // This is the step Exception A was written for: the reset happens *during* the SBL ->
            // AMSS transition, which is while this loop polls, and the reference re-arms the core
            // from inside the same boot loop (J716fWcnProbe.cpp:1966-1974). Counting the moment as
            // BHIE_STUCK is what turns a self-healing core reset into a failed run.
            if (!busAlive) {
                sawLinkDown = true;
            }
            if (!busAlive && ((c.ticks % DAGU_WIFI_C_REFRESH_TICKS) == 0u)) {
                recoverPcieCore(c);
            }
        }
        if (verdict == DAGU_WIFI_C_VERDICT_SUCCESS) {
            c.out->bhieSeqEchoed = daguWifiXferSeqEchoed(status, c.out->bhieSeq);
            return DAGU_WIFI_C_ERR_NONE;
        }
        if (verdict == DAGU_WIFI_C_VERDICT_ERROR) {
            c.out->cFail |= DAGU_WIFI_C_FAIL_BHIE_STATE;
            return c.fail(DAGU_WIFI_C_STAGE_BHIE, DAGU_WIFI_C_ERR_BHIE);
        }
        if (!c.tick()) {
            c.out->cFail |= sawLinkDown ? DAGU_WIFI_C_FAIL_LINK_DOWN
                                        : DAGU_WIFI_C_FAIL_BHIE_STUCK;
            return c.fail(DAGU_WIFI_C_STAGE_BHIE, DAGU_WIFI_C_ERR_BHIE);
        }
    }
}

// ---------------------------------------------------------------------------------------------
// Exception A (phase-c-design.md §2.6): the QCA6390 resets its *own* PCIe core during the SBL -> AMSS
// transition, so a full-ones MHISTATUS or BHI status is a moment, not a verdict. When that has lasted
// long enough to be that reset and the endpoint still answers its identity, re-program the BAR and the
// command register exactly as the reference does (J716fWcnProbe.cpp:1962-1972) and go on polling.
// This is not a retry: it is the only action that makes the transfer possible at all once the core
// has dropped its config space, and it is bounded by the same per-wait budget as everything else.
VOID recoverPcieCore(CCtx &c)
{
    if (regRead(c.hal, c.cfg(), DAGU_WIFI_CFG_VENDOR_DEVICE) != DAGU_WIFI_QCA_VENDOR_DEVICE) {
        return;   // the core is not back yet: nothing to program
    }
    regWrite(c.hal, c.cfg(), DAGU_WIFI_CFG_BAR0, c.b->bar0Assigned);
    regWrite(c.hal, c.cfg(), DAGU_WIFI_CFG_BAR0_HIGH, 0u);
    // BUS_MASTER has to come back too: this runs mid-transfer, and a core reset clears the command
    // register. MEM_SPACE and BUS_MASTER are the only bits this module ever owns.
    regWrite(c.hal, c.cfg(), DAGU_WIFI_CFG_COMMAND,
             daguWifiCommandBusMaster(regRead(c.hal, c.cfg(), DAGU_WIFI_CFG_COMMAND)));
    // The root port's own command register goes with it (F1): the same reset that clears the endpoint's
    // command register is the chip-internal core reset that clears *this* one, so re-arming only the
    // endpoint would leave the RC dropping the very TLPs the endpoint just became able to send. No
    // readback here on purpose: this runs inside a poll loop, and a DBI window that has gone away is
    // already visible in the loop's own status reads (the next poll fails and the budget ends there).
    // It is also why `recoverPcieCore` does not touch the bus numbers or MEM_BASE_LIMIT: those are set
    // once by restoreRootPort() and are not part of what a mid-transfer reset clears on this part.
    regSet(c.hal, c.dbi(), DAGU_WIFI_DBI_COMMAND, DAGU_WIFI_DBI_COMMAND_RC_VALUE);
    c.out->coreRefresh++;
}

// ---------------------------------------------------------------------------------------------
// Rollback: BUS_MASTER off, verified. See the file comment for why this is the whole of it.

VOID releaseBusMaster(CCtx &c)
{
    if (!c.busMaster) {
        return;
    }
    const UINT32 cleared =
        daguWifiCommandNoMaster(regRead(c.hal, c.cfg(), DAGU_WIFI_CFG_COMMAND));

    regWrite(c.hal, c.cfg(), DAGU_WIFI_CFG_COMMAND, cleared);
    c.out->rollbackCmd = regRead(c.hal, c.cfg(), DAGU_WIFI_CFG_COMMAND) & 0xFFFFu;
    c.out->rolledBack = (c.out->rollbackCmd & DAGU_WIFI_DBI_COMMAND_BUS_MASTER) == 0u;
    c.busMaster = false;
}

}  // namespace

// ---------------------------------------------------------------------------------------------
// Phase C-1 proper.

INT32 daguWifiPhaseCRun(const DaguWifiHal *hal, const DaguWifiPhaseAResult *phaseA,
                        const DaguWifiPhaseBResult *phaseB, const DaguWifiFirmwareSet *firmware,
                        DaguWifiPhaseCResult *out)
{
    if ((out == nullptr) || (hal == nullptr)) {
        return DAGU_WIFI_C_ERR_ARG;
    }
    daguWifiPhaseCResultReset(out);
    out->attempted = true;

    // ---- 1. Gate ---------------------------------------------------------------------------
    out->stage = DAGU_WIFI_C_STAGE_GATE;
    if (!daguWifiPhaseCHalComplete(hal)) {
        return out->error = DAGU_WIFI_C_ERR_ARG;
    }
    out->firmwareOk = daguWifiFirmwareUsable(firmware);
    const INT32 gate = daguWifiPhaseCGateError(phaseA, phaseB);

    out->gateOk = (gate == DAGU_WIFI_C_ERR_NONE);
    if (!out->gateOk) {
        return out->error = gate;
    }
    if (!out->firmwareOk) {
        return out->error = DAGU_WIFI_C_ERR_FIRMWARE;
    }

    // The run's state is a file-scope POD: clear it here rather than rely on the previous attempt
    // (or the previous boot) having left it clean.
    windowsClear(&gCtx.w);
    gCtx.hal = hal;
    gCtx.b = phaseB;
    gCtx.out = out;
    gCtx.chipWindow = 0xFFFFFFFFu;
    gCtx.ticks = 0u;
    gCtx.stepTicks = 0u;
    gCtx.busMaster = false;
    gCtx.erRp = 0u;
    gCtx.missionEarly = false;
    gCtx.smmuReady = false;
#if defined(DAGU_WIFI_HOSTED)
    PhaseCHostSmmuIoGuard smmuGuard;
#endif

    // ---- 2. Layout -------------------------------------------------------------------------
    out->stage = DAGU_WIFI_C_STAGE_LAYOUT;
    if (!daguWifiArenaPlanBuild(phaseB, firmware->amssBytes, &gCtx.plan) || !gCtx.plan.ok) {
        return out->error = DAGU_WIFI_C_ERR_LAYOUT;
    }
    if ((gCtx.plan.segVa[0] == nullptr) || (gCtx.plan.tableVa == nullptr) ||
        (gCtx.plan.ctxVa == nullptr)) {
        // The plan is pure arithmetic; the CPU views come from Phase B's allocDma() results. A null
        // one means the arena was released or never published, which no later step can survive.
        return out->error = DAGU_WIFI_C_ERR_LAYOUT;
    }
    out->planOk = true;
    out->segCount = gCtx.plan.segCount;
    out->imageBytes = gCtx.plan.imageBytes;
    out->tablePa = gCtx.plan.tablePa;
    out->ctxPa = gCtx.plan.ctxPa;
    out->sinkPa = gCtx.plan.sinkPa;
    out->tableDma = gCtx.plan.tableDma;
    out->ctxDma = gCtx.plan.ctxDma;
    out->sinkDma = gCtx.plan.sinkDma;
    out->sblDma = gCtx.plan.segDma[0];
    out->tableBytes = daguWifiBhieTableBytes(gCtx.plan.segCount);
    out->entries = gCtx.plan.segCount;
    // The BAR0 base this run will map: Phase B's config dword with its flag nibble masked off. This
    // is *the* address every C1-0 access goes through, so it is recorded before it is used.
    out->barPa = (UINT32)daguWifiBarBase(phaseB->bar0Assigned);

    // ---- 3. Map ----------------------------------------------------------------------------
    out->stage = DAGU_WIFI_C_STAGE_MAP;
    // BAR0 is mapped at its *base*, not at Phase B's config readback: that value is the config dword
    // (0x61000004, bit 2 = 64-bit BAR) and mapping from it shifts every register in this phase four
    // bytes high. The window select then lands on 0x3110 instead of 0x310C, the 512 KiB aperture is
    // never enabled, and step 0 of qca6390ChipPowerUp reads 0xFFFFFFFF -- the `v69` failure, whose
    // `rom=0xffffffff` said "no window" and not "no chip". The reference does the same masking
    // (J716fWcnProbe.cpp:1924) and Phase B maps the constant base.
    if (!mapWindow(hal, &gCtx.w, DAGU_WIFI_WIN_BAR0, daguWifiBarBase(phaseB->bar0Assigned),
                   phaseB->bar0Size, true) ||
        !mapWindow(hal, &gCtx.w, DAGU_WIFI_WIN_CFG, DAGU_WIFI_CFG_BASE, DAGU_WIFI_CFG_SIZE,
                   false) ||
        !mapWindow(hal, &gCtx.w, DAGU_WIFI_WIN_PARF, DAGU_WIFI_PARF_BASE, DAGU_WIFI_PARF_SIZE,
                   false) ||
        // DBI, so C1-1 can put the root port's command register (and bus numbers, and forwarding
        // window) back after C1-0's chip-internal PCIe core reset clears them. Phase C never wrote DBI
        // before F1; the window exists in Phase A's list already and costs one 4 KiB mapping.
        !mapWindow(hal, &gCtx.w, DAGU_WIFI_WIN_DBI, DAGU_WIFI_DBI_BASE, DAGU_WIFI_DBI_SIZE,
                   false)) {
        unmapAll(hal, &gCtx.w);
        return out->error = DAGU_WIFI_C_ERR_MAP;
    }
#if defined(DAGU_WIFI_HOSTED)
    if (!mapWindow(hal, &gCtx.w, DAGU_WIFI_WIN_SMMU, dagu_qcom::kAppsSmmuBase, DAGU_WIFI_SMMU_SIZE,
                   false) ||
        !smmuGuard.bind(hal, gCtx.w.va[DAGU_WIFI_WIN_SMMU])) {
        unmapAll(hal, &gCtx.w);
        return out->error = DAGU_WIFI_C_ERR_MAP;
    }
#endif
    if (dagu_qcom::QcomAppsSmmu::Adopt() != dagu_qcom::QcomSmmuStatus::Ok) {
        unmapAll(hal, &gCtx.w);
        return out->error = DAGU_WIFI_C_ERR_MAP;
    }
    gCtx.smmuReady = true;

    // ---- 4. C1-0: the chip's own reset ------------------------------------------------------
    out->stage = DAGU_WIFI_C_STAGE_ROM;
    {
        const INT32 rc = chipPowerUp(gCtx);

        if (rc != DAGU_WIFI_C_ERR_NONE) {
            unmapAll(hal, &gCtx.w);
            return rc;
        }
    }

    // ---- 5. C1-1: BUS_MASTER ---------------------------------------------------------------
    out->stage = DAGU_WIFI_C_STAGE_MASTER;
    {
        // The root port first: C1-0's global reset cleared its command register, and until that is back
        // the RC cannot forward a single memory TLP -- so the endpoint's own BUS_MASTER below would be
        // switched on over a bus that drops everything (F1, restoreRootPort()).
        const INT32 rp = restoreRootPort(gCtx);

        if (rp != DAGU_WIFI_C_ERR_NONE) {
            releaseBusMaster(gCtx);
            unmapAll(hal, &gCtx.w);
            return rp;
        }
    }
    // C1-1b: the endpoint's side of the same repair. C1-0's last step is the chip's *own* PCIe core
    // reset, and it clears the MSI capability Phase B armed (and may leave ASPM at whatever the chip
    // came back with). The reference re-runs qca6390EndpointLinkSetup() at exactly this point
    // (J716fWcnProbe.cpp:1938-1939, immediately after qca6390ChipPowerUp), before any MHI traffic.
    // It cannot fail the run -- a polled endpoint still works -- so it only records its readbacks.
    restoreEndpointLink(gCtx);
    {
        const INT32 rc = enableBusMaster(gCtx);

        if (rc != DAGU_WIFI_C_ERR_NONE) {
            releaseBusMaster(gCtx);
            unmapAll(hal, &gCtx.w);
            return rc;
        }
    }

    // ---- 6. C1-2: BHI SBL -------------------------------------------------------------------
    out->stage = DAGU_WIFI_C_STAGE_SBL;
    {
        const INT32 rc = runSbl(gCtx, firmware);

        if (rc != DAGU_WIFI_C_ERR_NONE) {
            releaseBusMaster(gCtx);
            unmapAll(hal, &gCtx.w);
            return rc;
        }
    }

    // ---- 7. C1-3: MHI contexts, M0, EE == SBL ------------------------------------------------
    // Skipped when C1-2 already found the endpoint in mission mode: the firmware is running, so there
    // is no READY to wait for and no context block to hand over -- writing one would re-point arrays a
    // live firmware is already using. C1-5 confirms the state this phase was aiming for.
    out->stage = DAGU_WIFI_C_STAGE_CTX;
    if (!gCtx.missionEarly) {
        const INT32 rc = runContexts(gCtx);

        if (rc != DAGU_WIFI_C_ERR_NONE) {
            releaseBusMaster(gCtx);
            unmapAll(hal, &gCtx.w);
            return rc;
        }
    }

    // ---- 8. C1-4: BHIe, the whole image ------------------------------------------------------
    // Skipped when C1-3 found the endpoint already in mission mode: there is no SBL waiting for an
    // image, and C1-5 is about to confirm the state this phase was aiming for.
    if (!gCtx.missionEarly) {
        out->stage = DAGU_WIFI_C_STAGE_BHIE;
        const INT32 rc = runBhie(gCtx, firmware);

        if (rc != DAGU_WIFI_C_ERR_NONE) {
            releaseBusMaster(gCtx);
            unmapAll(hal, &gCtx.w);
            return rc;
        }
    }

    // ---- 9. C1-5: mission mode --------------------------------------------------------------
    out->stage = DAGU_WIFI_C_STAGE_MISSION;
    {
        BOOL reached = false;

        gCtx.stepTicks = 0u;
        for (;;) {
            const UINT32 ee = regRead(hal, gCtx.bar(), gCtx.b->mhiBhi + DAGU_WIFI_BHI_EXECENV);

            out->execEnv = ee;
            if ((ee == DAGU_WIFI_BHI_EE_AMSS) || (ee == DAGU_WIFI_BHI_EE_WFW)) {
                reached = true;
                break;
            }
            if (ee == 3u) {                                     // RDDM: the firmware crashed
                out->cFail |= DAGU_WIFI_C_FAIL_EE_AMSS;
                break;
            }
            // The QCA6390 resets its own PCIe core again when the AMSS takes the endpoint over, and
            // this loop is where that lands. The reference re-arms BAR0/COMMAND from the same boot
            // loop for exactly this reason (J716fWcnProbe.cpp:1966-1974); without it a transient
            // full-ones EXECENV read is reported as "the firmware never booted".
            if ((ee == DAGU_WIFI_XFER_LINK_DOWN) &&
                ((gCtx.ticks % DAGU_WIFI_C_REFRESH_TICKS) == 0u)) {
                recoverPcieCore(gCtx);
            }
            if (!gCtx.tick()) {
                out->cFail |= DAGU_WIFI_C_FAIL_EE_AMSS;
                break;
            }
        }
        if (!reached) {
            releaseBusMaster(gCtx);
            unmapAll(hal, &gCtx.w);
            return out->error = DAGU_WIFI_C_ERR_MISSION;
        }
    }

    // ---- 10. Exit state ---------------------------------------------------------------------
    out->mhiStatus = regRead(hal, gCtx.bar(), DAGU_WIFI_MHI_STATUS);
    samplePhaseCSmmuFaults(phaseB, out);
    // `v77`: what the endpoint's message write landed on, sampled on the way out of a *successful* run
    // too. A firmware in mission mode with a sink that is still all zero is the quiet shape of "MSI is
    // armed at an address nothing writes", which every later phase would inherit.
    gCtx.peekSink();
    // A mission-mode endpoint behind a faulting SMMU is not a success: the fault means the
    // firmware's own DMA was refused somewhere, and C-2's QMI would then fail for a reason three
    // steps removed from this one.
    if (out->gfsr != 0u) {
        out->cFail |= DAGU_WIFI_C_FAIL_GFSR;
    }
    // Same rule as C1-1: FSR is the register that latches a fault, and only its fault bits count;
    // FAR is read-only and only means something while the latch says so, so it stays evidence here.
    if ((out->cbFsr & DAGU_WIFI_SMMU_CB_FSR_FAULT) != 0u) {
        out->cFail |= DAGU_WIFI_C_FAIL_CTX_FAULT;
    }
    if (out->cFail != DAGU_WIFI_C_FAIL_NONE) {
        // ee==2 but a fault appeared: do not call it clean. BUS_MASTER stays *set* on purpose -- the
        // firmware is running and tearing its DMA down would be worse than reporting the fault; the
        // operator sees the `cfail` line and decides.
        unmapAll(hal, &gCtx.w);
        return out->error = DAGU_WIFI_C_ERR_BHIE;
    }

    unmapAll(hal, &gCtx.w);
    out->stage = DAGU_WIFI_C_STAGE_DONE;
    out->error = DAGU_WIFI_C_ERR_NONE;
    return DAGU_WIFI_C_ERR_NONE;
}

// =============================================================================================
// Kernel binding: the `wifi.phasec` console surface, the HAL hooks C-1 needs, and the once-per-boot
// attempt bit. Excluded from the host build, which calls daguWifiPhaseCRun() directly.
// =============================================================================================
#if !defined(DAGU_WIFI_HOSTED)

#include "DaguWifiFirmware.h"

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>

// Free functions the kernel exports; declared here so this TU needs no pexpert header.
extern "C" {
VOID IODelay(UINT32 microseconds);
VOID IOSleep(UINT32 milliseconds);
}

namespace {

// One mapping per window plus the once-per-boot bit. Plain .bss, no constructor.
struct CPhaseState {
    IOMemoryMap         *maps[DAGU_WIFI_WIN_COUNT];
    DaguWifiPhaseCResult result;
    UINT32                run;
    UINT32                init;
};

CPhaseState gCPhase;

BOOL kernelMap(VOID *ctx, UINT32 window, UINT64 phys, UINT32 size, volatile UINT32 **va)
{
    CPhaseState *state = static_cast<CPhaseState *>(ctx);

    if ((state == nullptr) || (va == nullptr) || (window >= DAGU_WIFI_WIN_COUNT)) {
        return false;
    }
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
    state->maps[window] = mapping;
    *va = base;
    return true;
}

VOID kernelUnmap(VOID *ctx, UINT32 window)
{
    CPhaseState *state = static_cast<CPhaseState *>(ctx);

    if ((state == nullptr) || (window >= DAGU_WIFI_WIN_COUNT)) {
        return;
    }
    if (state->maps[window] != nullptr) {
        state->maps[window]->release();
        state->maps[window] = nullptr;
    }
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
    // Device registers: every store must have left the CPU before the next access (the chip's window
    // register is the one that depends on it most).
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
// alias of each page, which is the sequence this repo already runs on the device --
// package/Audio/dsp/DaguAdspLoad.cpp:cleanToPoc(), package/Adreno650/zap/A650Zap.cpp:CleanToPoc(),
// and the surface flushes in A650BoArena.cpp:MaintainPhysicalRange(). Line size comes from CTR_EL0.
//
// This replaces a `IOMemoryDescriptor::withPhysicalAddress(...)->complete(kIODirectionOut)` pair,
// which is not a cache flush: complete() is the parse half of a prepared transfer, and what it does
// to the CPU's view of the memory depends on how the descriptor was prepared. A DMA block the CPU
// just memcpy'd into needs the dirty lines *written back*, and the staging path is exactly where
// leaving that to chance cannot be detected afterwards -- the PBL reads the image with its own
// masters through the SMMU, with no CPU access in between to take a coherency fault, so a line that
// never reached DRAM is a chip that executes the previous boot's image (or zeros).
//
// The alias covers the kernel's DRAM window only: phystokv() panics outside [gPhysBase, gPhysBase +
// gPhysSize), and such a page is skipped -- it is mapped uncached (device memory) and has no cache
// line to clean. The single `dsb sy` at the end is the ordering the doorbell (and Phase B's SCTLR.M)
// depends on: every clean above is complete before the store that publishes this memory.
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

VOID logAndEmit(VOID (*emit)(VOID *ctx, const CHAR8 *str), VOID *ctx)
{
    const DaguWifiPhaseCResult &r = gCPhase.result;
    CHAR8 line[DAGU_WIFI_PHASEC_LINE_MAX];
    CHAR8 text[DAGU_WIFI_PHASEC_LINE_MAX + 24];
    DaguWifiText t;

    daguWifiFormatPhaseCResult(&r, line, sizeof(line));
    if (r.error == DAGU_WIFI_C_ERR_NONE) {
        LOG_INFO(TAG_WIFI, WIFI_CORE, "phase C1 %s\n", line);
        daguWifiTextReset(&t, text, sizeof(text));
        daguWifiTextAppend(&t, "[wifi] phase C1 ok ");
        daguWifiTextAppend(&t, line);
        emitLine(emit, ctx, text);
        return;
    }
    LOG_ERROR(TAG_WIFI, WIFI_CORE, "phase C1 failed %s\n", line);
    daguWifiTextReset(&t, text, sizeof(text));
    daguWifiTextAppend(&t, "[wifi] phase C1 failed ");
    daguWifiTextAppend(&t, line);
    emitLine(emit, ctx, text);
    // The second line only exists for a failure: which handover gave up and what it last saw. C1-0 is
    // included unconditionally (not only when a bit is set): the chip's own reset is the one step whose
    // failure is a *mapping* question, and `rom_sel`/`rom_echo` is the only place that answers it.
    {
        CHAR8 failLine[DAGU_WIFI_PHASEC_FAIL_LINE_MAX];
        CHAR8 failText[DAGU_WIFI_PHASEC_FAIL_LINE_MAX + 16];

        daguWifiFormatPhaseCFail(&r, failLine, sizeof(failLine));
        // A failure this formatter has nothing to add to (a gate refusal, for instance) prints one
        // line, not an empty one: the summary already said everything there is to say.
        if (failLine[0] != '\0') {
            LOG_ERROR(TAG_WIFI, WIFI_CORE, "%s\n", failLine);
            daguWifiTextReset(&t, failText, sizeof(failText));
            daguWifiTextAppend(&t, "[wifi] ");
            daguWifiTextAppend(&t, failLine);
            emitLine(emit, ctx, failText);
        }
    }
}

}  // namespace

// ---------------------------------------------------------------------------------------------
// Exports.

extern "C" VOID dagu_wifi_phase_c_execute(const DaguWifiPhaseAResult *phaseA,
                                          const DaguWifiPhaseBResult *phaseB,
                                          VOID (*emit)(VOID *ctx, const CHAR8 *str), VOID *ctx)
{
    if (__atomic_exchange_n(&gCPhase.run, 1u, __ATOMIC_ACQ_REL) != 0u) {
        // One attempt per boot, for the same reason Phase B has one: a second run would redo the
        // chip's power-up against state this boot already changed, which is a second variable in an
        // experiment that is supposed to have one.
        CHAR8 line[DAGU_WIFI_PHASEC_LINE_MAX];
        daguWifiFormatPhaseCResult(&gCPhase.result, line, sizeof(line));
        emitLine(emit, ctx, "[wifi] phase C already attempted on this boot; reporting that result");
        emitLine(emit, ctx, line);
        return;
    }
    if (__atomic_load_n(&gCPhase.init, __ATOMIC_ACQUIRE) == 0u) {
        openLogBits();
        __atomic_store_n(&gCPhase.init, 1u, __ATOMIC_RELEASE);
    }

    DaguWifiHal hal;
    hal.ctx = &gCPhase;
    hal.map = kernelMap;
    hal.unmap = kernelUnmap;
    hal.read32 = kernelRead32;
    hal.write32 = kernelWrite32;
    hal.delayUs = kernelDelayUs;
    hal.sleepMs = kernelSleepMs;
    hal.flush = kernelFlush;
    // C-1 allocates nothing: the arena, the vector table, the context block and the MSI sink all live
    // in Phase B's mapped allocation. The two hooks stay null so a future edit that tries to
    // allocate here fails the completeness gate instead of silently growing the archive's footprint.
    hal.allocDma = nullptr;
    hal.freeDma = nullptr;
    hal.mapWc = kernelMap;

    const DaguWifiFirmwareSet firmware = daguWifiFirmwareFromImage();

    LOG_DEBUG(TAG_WIFI, WIFI_CORE, "phase C1 start fw=0x%X amss=0x%X\n", dagu_wifi_fw_present,
              firmware.amssBytes);

    // The HAL completeness check deliberately refuses allocDma==nullptr *only* if something needs it;
    // daguWifiPhaseCRun() does not, so the two nulls above are the contract, not an omission.
    (VOID)daguWifiPhaseCRun(&hal, phaseA, phaseB, &firmware, &gCPhase.result);
    logAndEmit(emit, ctx);
}

extern "C" const DaguWifiPhaseCResult *dagu_wifi_phase_c_status(VOID)
{
    return &gCPhase.result;
}

#endif /* !DAGU_WIFI_HOSTED */

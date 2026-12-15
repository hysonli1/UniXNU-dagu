// SPDX-License-Identifier: BSD-2-Clause-Patent
// dagu QCA6390 Wi-Fi Phase A stop-loss probe: the hardware half.
//
// The decision half (decoders, records, iATU layout, formatters) is DaguWifiCore.h; this file is
// the sequence. Everything it does to the machine goes through a DaguWifiHal (six function
// pointers: map/unmap/read/write/delay/sleep), which is what lets package/Wifi/tests run *this
// exact function* against a fake MMIO model and assert the order of every write -- including the
// failure paths, where the interesting property is not what got powered but what got put back.
//
// Sequence and its sources:
//
//   1. pins         dagu fdt.dts pcie0_perst_default / pcie0_clkreq_default / pcie0_wake_default
//                   / cnss_wlan_en_active applied to the TLMM NORTH tile (DaguWifiBoard.h).
//                   PERST# low first, WLAN_EN low -> 150 ms -> WLAN_EN high -> 60 ms.
//   2. power        GPLL0 vote+lock, pcie_0_gdsc SW_COLLAPSE clear + PWR_ON wait, aux_clk_src
//                   (19.2 MHz XO), phy_refgen_clk_src (GPLL0/12 = 100 MHz), phy_aux/refgen/
//                   wifi_clkref/tbu/ddrss branches, the six-branch APCS vote, the ten-CBCR
//                   readback, then the pcie0 and pcie0_phy reset pulses.
//   3. parf         DEVICE_TYPE=RC, PHY_CTRL reset clear, DBI/ATU base pointers, SLV_SPACE_V2,
//                   and the four vendor cfg_1_9_0 bits, before the PHY is touched.
//   4. phy          the 99-step qcom,phy-sequence, 1 ms settle, then poll PHY+0x814 bit 6.
//   5. dbi          bus numbers 0/1/1, command register memory+bus-master, read root-port ID.
//   6. link         PERST# release, 1 ms, PARF LTSSM enable, poll PORT_DEBUG1 bit 4 together with
//                   PORT_DEBUG0 LTSSM == 0x11 (Synopsys L0) for up to 1000 ms.
//   7. iatu/cfg     region 0 = config type 0, CPU window CFG_BASE..+1 MiB, target bus 1/dev 0/fn
//                   0; read config dwords 0, 2 and 11 and require 0x110117CB.
//
// Failure handling: every exit that is not the successful one drives PERST# low and WLAN_EN low
// (if the TLMM window is mapped) and unmaps everything. That is the whole "does not wedge the
// bus" promise: a module that never answered is left in reset, exactly as the bootloader left it,
// and the next boot's PCIe enumeration sees a slot with nothing in it.
//
// Nothing here programs the SMMU, touches the BDF->SID table, assigns a BAR or issues DMA.
//
// The kernel-side globals are plain PODs in .bss on purpose: this archive must not contribute a
// single __mod_init_func entry, because it is linked into a XNU kext whose static constructors
// run long before IOKit's page tables are ready.

#include "DaguWifiPhaseA.h"

// The GCC vote / branch / GDSC sequences themselves live in package/_Qcom/clk now. Included by
// relative path because this TU's include set is package/Common + package/Wifi in the host suite
// and package/ + package/Common + package/Wifi in the kernel archive; a path relative to this
// file resolves identically in both, and it keeps the "one authority" rule visible at the point
// where the vote is actually cast.
#include "../_Qcom/clk/QcomClk.h"

// The console's `wifi.phasec` forwarding target and the record `wifi.status` prints. Included here
// (not in the header) because only this TU's kernel half calls into it.
#include "DaguWifiPhaseC.h"

// Phase C-2's sequence, for the same reason: only this TU's kernel half calls it, and `wifi.status`
// prints its record.
#include "DaguWifiPhaseC2.h"
// Phase B's sequence lives in its own TU; the console only needs the two entry points (run is
// called by the kernel half of that TU, status by `wifi.status`).
#include "DaguWifiPhaseB.h"

#if !defined(DAGU_WIFI_HOSTED)

#include "DebugUtil/DebugUtil.h"

// The runtime's boot-argument names, so the auto-start word below cannot drift from the one the
// stack itself parses.
#include "DaguWifiStack.h"

#include <IOKit/IOMemoryDescriptor.h>
#include <pexpert/pexpert.h>

// Free functions the kernel exports; declaring them here keeps this TU free of IOKit's family
// headers (DaguEpss.cpp does the same for the same two).
extern "C" {
VOID IODelay(UINT32 microseconds);
VOID IOSleep(UINT32 milliseconds);
}

#endif /* !DAGU_WIFI_HOSTED */

namespace {

// ---------------------------------------------------------------------------------------------
// Register access. Every helper tolerates a null base: an unmapped window reads as 0 and drops
// writes, so a half-mapped probe reports a clean failure instead of faulting.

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

inline VOID regSet(const DaguWifiHal *hal, volatile UINT32 *base, UINT32 offset, UINT32 bits)
{
    regWrite(hal, base, offset, regRead(hal, base, offset) | bits);
}

inline VOID regClear(const DaguWifiHal *hal, volatile UINT32 *base, UINT32 offset, UINT32 bits)
{
    regWrite(hal, base, offset, regRead(hal, base, offset) & ~bits);
}

// ---- QcomClk over this probe's HAL -----------------------------------------------------------
// QcomClk's sequences poll through a QcomRegIo (read, write, and optionally delay, all over one
// opaque context). This probe's accesses have to go through DaguWifiHal -- that is the whole
// reason QcomClk exposes the Io-level entry points -- so the context is this POD rather than a
// file-scope pointer, and every access still lands in the fake device's event log.
struct GccBackend {
    const DaguWifiHal *hal;
    volatile UINT32  *gcc;
};

UINT32 gccRd32(VOID *ctx, UINT32 offset)
{
    const GccBackend *b = static_cast<const GccBackend *>(ctx);
    return regRead(b->hal, b->gcc, offset);
}

VOID gccWr32(VOID *ctx, UINT32 offset, UINT32 value)
{
    const GccBackend *b = static_cast<const GccBackend *>(ctx);
    regWrite(b->hal, b->gcc, offset, value);
}

VOID gccDelayUs(VOID *ctx, UINT32 us)
{
    const GccBackend *b = static_cast<const GccBackend *>(ctx);
    b->hal->delayUs(b->hal->ctx, us);
}

QcomRegIo gccBackendIo(GccBackend *backing, const DaguWifiHal *hal, volatile UINT32 *gcc)
{
    QcomRegIo io;

    backing->hal = hal;
    backing->gcc = gcc;
    io.ctx = backing;
    io.rd32 = gccRd32;
    io.wr32 = gccWr32;
    io.udelay = gccDelayUs;
    return io;
}

struct Windows {
    volatile UINT32 *va[DAGU_WIFI_WIN_COUNT];
    BOOL             mapped[DAGU_WIFI_WIN_COUNT];
};

VOID windowsClear(Windows *w)
{
    for (UINT32 i = 0u; i < DAGU_WIFI_WIN_COUNT; i++) {
        w->va[i] = nullptr;
        w->mapped[i] = false;
    }
}

BOOL mapWindow(const DaguWifiHal *hal, Windows *w, UINT32 window, UINT64 phys, UINT32 size)
{
    volatile UINT32 *va = nullptr;

    if (window >= DAGU_WIFI_WIN_COUNT) {
        return false;
    }
    if (!hal->map(hal->ctx, window, phys, size, &va) || (va == nullptr)) {
        return false;
    }
    w->va[window] = va;
    w->mapped[window] = true;
    return true;
}

VOID unmapAll(const DaguWifiHal *hal, Windows *w)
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
// Pins. The plan table is the board header's, so the host test can compare what was written
// against the same four rows the kernel uses.

const DaguWifiPinPlan *findPin(UINT32 gpio)
{
    for (UINT32 i = 0u; i < DAGU_WIFI_PIN_COUNT; i++) {
        if (kDaguWifiPins[i].gpio == gpio) {
            return &kDaguWifiPins[i];
        }
    }
    return nullptr;
}

// Drive `level` (-1 = leave the output alone, the pin is an input), program the ctl word, then
// drive the level again: the vendor driver writes the level on both sides of the mux so the pin
// never glitches through an undefined pull/OE combination while it changes function.
BOOL drivePin(const DaguWifiHal *hal, Windows *w, const DaguWifiPinPlan &pin, INT32 level)
{
    volatile UINT32 *tlmm = w->va[DAGU_WIFI_WIN_TLMM];
    const UINT32 base = pin.gpio * DAGU_WIFI_TLMM_GPIO_STRIDE;
    const UINT32 ctlOff = base + DAGU_WIFI_TLMM_REG_CTL;
    const UINT32 ioOff = base + DAGU_WIFI_TLMM_REG_IO;
    const UINT32 outValue = (level > 0) ? 2u : 0u;

    if (!w->mapped[DAGU_WIFI_WIN_TLMM] || (tlmm == nullptr)) {
        return false;
    }
    if (level >= 0) {
        regWrite(hal, tlmm, ioOff, outValue);
    }
    regWrite(hal, tlmm, ctlOff, pin.ctl);
    if (level >= 0) {
        regWrite(hal, tlmm, ioOff, outValue);
    }
    return true;
}

BOOL drivePinByGpio(const DaguWifiHal *hal, Windows *w, UINT32 gpio, INT32 level)
{
    const DaguWifiPinPlan *pin = findPin(gpio);

    if (pin == nullptr) {
        return false;
    }
    return drivePin(hal, w, *pin, level);
}

// The one thing every non-successful exit does: put the module back where the bootloader had it.
VOID holdEndpointInReset(const DaguWifiHal *hal, Windows *w)
{
    if (!w->mapped[DAGU_WIFI_WIN_TLMM] || (w->va[DAGU_WIFI_WIN_TLMM] == nullptr)) {
        return;
    }
    (VOID)drivePinByGpio(hal, w, DAGU_WIFI_GPIO_PCIE0_PERST, DAGU_WIFI_PIN_LEVEL_LOW);
    (VOID)drivePinByGpio(hal, w, DAGU_WIFI_GPIO_WLAN_EN, DAGU_WIFI_PIN_LEVEL_LOW);
}

// ---------------------------------------------------------------------------------------------
// Clock / reset helpers.

BOOL waitRcgClear(const DaguWifiHal *hal, volatile UINT32 *gcc, UINT32 offset)
{
    for (UINT32 i = 0u; i < DAGU_WIFI_RCG_POLLS; i++) {
        if ((regRead(hal, gcc, offset) & DAGU_WIFI_GCC_RCG_CMD_ROOT_EN) == 0u) {
            return true;
        }
        hal->delayUs(hal->ctx, 100u);
    }
    return (regRead(hal, gcc, offset) & DAGU_WIFI_GCC_RCG_CMD_ROOT_EN) == 0u;
}

VOID pulseBcr(const DaguWifiHal *hal, volatile UINT32 *gcc, UINT32 offset)
{
    regSet(hal, gcc, offset, DAGU_WIFI_GCC_BCR_ASSERT);
    hal->delayUs(hal->ctx, DAGU_WIFI_BCR_PULSE_US);
    regClear(hal, gcc, offset, DAGU_WIFI_GCC_BCR_ASSERT);
    hal->delayUs(hal->ctx, DAGU_WIFI_BCR_PULSE_US);
}

// TRUE when the branch is running: CLK_OFF clear, or (for the two hardware-gated branches)
// the hardware-gate acknowledge set. This is the vendor driver's own predicate.
// The predicate itself is qcomClkBranchRunning() (QcomClk, clk-branch.c's own check); this wrapper
// only supplies the row's hwcg flag, so the "is this branch running" rule exists once.
BOOL clockBranchRunning(UINT32 value, const DaguWifiClockBranch &branch)
{
    return qcomClkBranchRunning(value, branch.hwcg) != FALSE;
}

UINT32 pollClockBranches(const DaguWifiHal *hal, volatile UINT32 *gcc)
{
    UINT32 offMask = 0u;

    for (UINT32 attempt = 0u; attempt < DAGU_WIFI_CLOCK_POLLS; attempt++) {
        offMask = 0u;
        for (UINT32 i = 0u; i < DAGU_WIFI_CBCR_COUNT; i++) {
            const DaguWifiClockBranch &branch = kDaguWifiClockBranches[i];
            if (!clockBranchRunning(regRead(hal, gcc, branch.offset), branch)) {
                offMask |= BIT(i);
            }
        }
        if (offMask == 0u) {
            break;
        }
        hal->delayUs(hal->ctx, DAGU_WIFI_CLOCK_POLL_US);
    }
    return offMask;
}

}  // namespace

// ---------------------------------------------------------------------------------------------
// Phase A proper.

INT32 daguWifiPhaseARun(const DaguWifiHal *hal, DaguWifiPhaseAResult *out)
{
    if (out == nullptr) {
        return DAGU_WIFI_ERR_ARG;
    }
    daguWifiPhaseAResultReset(out);
    if (!daguWifiHalComplete(hal)) {
        // Nothing was touched: an incomplete HAL is refused before the first register.
        out->error = DAGU_WIFI_ERR_ARG;
        return DAGU_WIFI_ERR_ARG;
    }
    out->attempted = true;

    Windows w;
    windowsClear(&w);

    // Fails the probe, puts the endpoint back into reset and unmaps every window. A local
    // functor rather than a helper so the success path keeps reading top-to-bottom.
    struct Fail {
        const DaguWifiHal *hal;
        Windows           *w;
        DaguWifiPhaseAResult *out;

        INT32 operator()(UINT32 stage, INT32 error) const
        {
            out->stage = stage;
            out->error = error;
            holdEndpointInReset(hal, w);
            unmapAll(hal, w);
            return error;
        }
    } fail = {hal, &w, out};

    // ---- 1. Pins -------------------------------------------------------------------------
    out->stage = DAGU_WIFI_STAGE_PINS;
    if (!mapWindow(hal, &w, DAGU_WIFI_WIN_TLMM, DAGU_WIFI_TLMM_BASE + DAGU_WIFI_TLMM_NORTH,
                   DAGU_WIFI_TLMM_NORTH_SIZE)) {
        return fail(DAGU_WIFI_STAGE_PINS, DAGU_WIFI_ERR_MAP);
    }
    for (UINT32 i = 0u; i < DAGU_WIFI_PIN_COUNT; i++) {
        if (!drivePin(hal, &w, kDaguWifiPins[i], kDaguWifiPins[i].level)) {
            return fail(DAGU_WIFI_STAGE_PINS, DAGU_WIFI_ERR_PIN);
        }
    }
    hal->sleepMs(hal->ctx, DAGU_WIFI_WLAN_EN_SETTLE_MS);   // WLAN_EN held low while PERST# is low
    if (!drivePinByGpio(hal, &w, DAGU_WIFI_GPIO_WLAN_EN, DAGU_WIFI_PIN_LEVEL_HIGH)) {
        return fail(DAGU_WIFI_STAGE_PINS, DAGU_WIFI_ERR_PIN);
    }
    hal->sleepMs(hal->ctx, DAGU_WIFI_WLAN_EN_SETTLE2_MS);

    // ---- 2. Power ------------------------------------------------------------------------
    out->stage = DAGU_WIFI_STAGE_POWER;
    if (!mapWindow(hal, &w, DAGU_WIFI_WIN_GCC, DAGU_WIFI_GCC_BASE, DAGU_WIFI_GCC_SIZE)) {
        return fail(DAGU_WIFI_STAGE_POWER, DAGU_WIFI_ERR_MAP);
    }
    volatile UINT32 *gcc = w.va[DAGU_WIFI_WIN_GCC];

    // The GDSC lives inside the GCC window; if the two names ever disagree the offset math below
    // would power the wrong gate, so refuse before writing anything.
    if ((DAGU_WIFI_GCC_BASE + (UINT64)DAGU_WIFI_GDSC_GCC_OFFSET) != DAGU_WIFI_GDSC_BASE) {
        return fail(DAGU_WIFI_STAGE_POWER, DAGU_WIFI_ERR_GDSC_BASE);
    }

    // From here on every GCC write goes through QcomClk: the vote registers and the GDSC are
    // shared with the rest of the SoC, so their read-modify-write is the tree's single copy.
    GccBackend gccBacking;
    QcomRegIo gccIo = gccBackendIo(&gccBacking, hal, gcc);

    // GPLL0 must be locked: phy_refgen_clk_src is GPLL0_OUT_MAIN / 12. Vote, then poll lock.
    UINT32 gpllVote = 0u;
    if (qcomGccVoteSetIo(&gccIo, DAGU_WIFI_GCC_APCS_GPLL_ENA_VOTE, DAGU_WIFI_GCC_GPLL0_VOTE,
                         &gpllVote) == FALSE) {
        return fail(DAGU_WIFI_STAGE_POWER, DAGU_WIFI_ERR_CLOCK);
    }
    BOOL gpllLocked = false;
    for (UINT32 i = 0u; i < DAGU_WIFI_GPLL_POLLS; i++) {
        if ((regRead(hal, gcc, DAGU_WIFI_GCC_GPLL0_STATUS) & DAGU_WIFI_GCC_GPLL_LOCK_DET) != 0u) {
            gpllLocked = true;
            break;
        }
        hal->delayUs(hal->ctx, DAGU_WIFI_GPLL_POLL_US);
    }
    if (!gpllLocked) {
        return fail(DAGU_WIFI_STAGE_POWER, DAGU_WIFI_ERR_CLOCK);
    }

    // pcie_0_gdsc: clear SW_COLLAPSE, wait for PWR_ON -- QcomClk's sequence (gdsc.c's core: one
    // bit written, one bit polled). The budget is the same 500 x 100 us this probe always used,
    // handed over as (timeout, poll interval) so the read count does not change.
    UINT32 gdscLast = 0u;
    const BOOL gdscOn = qcomGdscSetIo(&gccIo, DAGU_WIFI_GDSC_GCC_OFFSET, TRUE,
                                      DAGU_WIFI_GDSC_POLLS * DAGU_WIFI_GDSC_POLL_US,
                                      DAGU_WIFI_GDSC_POLL_US, nullptr, &gdscLast) != FALSE;
    // The record keeps the last word read, exactly as before: "wanted PWR_ON, last 0x0" is the
    // diagnosis a failed probe should print.
    out->gdsc = gdscLast;
    if (!gdscOn) {
        return fail(DAGU_WIFI_STAGE_POWER, DAGU_WIFI_ERR_GDSC);
    }

    // pcie_0_aux_clk_src = 19.2 MHz XO (src 0, div 1, M = N = D = 0).
    regWrite(hal, gcc, DAGU_WIFI_GCC_PCIE0_AUX_CFG_RCGR, DAGU_WIFI_GCC_AUX_CFG_SRC_XO);
    regWrite(hal, gcc, DAGU_WIFI_GCC_PCIE0_AUX_CMD_RCGR + 0x08u, 0u);  // M
    regWrite(hal, gcc, DAGU_WIFI_GCC_PCIE0_AUX_CMD_RCGR + 0x0Cu, 0u);  // N
    regWrite(hal, gcc, DAGU_WIFI_GCC_PCIE0_AUX_CMD_RCGR + 0x10u, 0u);  // D
    regSet(hal, gcc, DAGU_WIFI_GCC_PCIE0_AUX_CMD_RCGR, DAGU_WIFI_GCC_RCG_CMD_ROOT_EN);
    (VOID)waitRcgClear(hal, gcc, DAGU_WIFI_GCC_PCIE0_AUX_CMD_RCGR);

    // pcie_phy_refgen_clk_src = GPLL0_OUT_MAIN (1200 MHz) / 12 = 100 MHz.
    regWrite(hal, gcc, DAGU_WIFI_GCC_PCIE_PHY_REFGEN_CFG, DAGU_WIFI_GCC_REFGEN_CFG_VALUE);
    regSet(hal, gcc, DAGU_WIFI_GCC_PCIE_PHY_REFGEN_CMD, DAGU_WIFI_GCC_RCG_CMD_ROOT_EN);
    (VOID)waitRcgClear(hal, gcc, DAGU_WIFI_GCC_PCIE_PHY_REFGEN_CMD);

    // The branches that are not voted through 0x52008 are enabled directly.
    regSet(hal, gcc, DAGU_WIFI_GCC_PCIE_PHY_AUX_CBCR, BIT(0));
    regSet(hal, gcc, DAGU_WIFI_GCC_PCIE0_REFGEN_CBCR, BIT(0));
    regSet(hal, gcc, DAGU_WIFI_GCC_PCIE_WIFI_CLKREF_EN, BIT(0));
    regSet(hal, gcc, DAGU_WIFI_GCC_PCIE_TBU_CBCR, BIT(0));
    regSet(hal, gcc, DAGU_WIFI_GCC_DDRSS_PCIE_SF_TBU_CBCR, BIT(0));

    // The six controller branches are vote-only, so set them all at once -- through QcomClk, the
    // only writer of 0x52008 in this tree (and set-only: nothing here can ever clear a neighbour's
    // QUP engine bit).
    if (qcomGccVoteSetIo(&gccIo, DAGU_WIFI_GCC_APCS_CLOCK_BRANCH_ENA_VOTE,
                         DAGU_WIFI_GCC_PCIE0_VOTE_MASK, nullptr) == FALSE) {
        return fail(DAGU_WIFI_STAGE_POWER, DAGU_WIFI_ERR_CLOCK);
    }
    hal->delayUs(hal->ctx, DAGU_WIFI_REFCLK_SETTLE_US);

    out->clocksOffMask = pollClockBranches(hal, gcc);
    if ((out->clocksOffMask & DAGU_WIFI_CBCR_REQUIRED_MASK) != 0u) {
        return fail(DAGU_WIFI_STAGE_POWER, DAGU_WIFI_ERR_CLOCK);
    }

    pulseBcr(hal, gcc, DAGU_WIFI_GCC_PCIE0_BCR);
    pulseBcr(hal, gcc, DAGU_WIFI_GCC_PCIE0_PHY_BCR);

    // ---- 3. PARF + DBI base pointers ------------------------------------------------------
    out->stage = DAGU_WIFI_STAGE_PARF;
    if (!mapWindow(hal, &w, DAGU_WIFI_WIN_PARF, DAGU_WIFI_PARF_BASE, DAGU_WIFI_PARF_SIZE) ||
        !mapWindow(hal, &w, DAGU_WIFI_WIN_DBI, DAGU_WIFI_DBI_BASE, DAGU_WIFI_DBI_SIZE)) {
        return fail(DAGU_WIFI_STAGE_PARF, DAGU_WIFI_ERR_MAP);
    }
    volatile UINT32 *parf = w.va[DAGU_WIFI_WIN_PARF];
    volatile UINT32 *dbi = w.va[DAGU_WIFI_WIN_DBI];

    regWrite(hal, parf, DAGU_WIFI_PARF_DEVICE_TYPE, DAGU_WIFI_PARF_DEVICE_TYPE_RC);
    regClear(hal, parf, DAGU_WIFI_PARF_PHY_CTRL, DAGU_WIFI_PARF_PHY_CTRL_RESET);
    regWrite(hal, parf, DAGU_WIFI_PARF_DBI_BASE_V2, (UINT32)(DAGU_WIFI_DBI_BASE & 0xFFFFFFFFu));
    regWrite(hal, parf, DAGU_WIFI_PARF_DBI_BASE_V2_HI, (UINT32)(DAGU_WIFI_DBI_BASE >> 32));
    regWrite(hal, parf, DAGU_WIFI_PARF_ATU_BASE, (UINT32)(DAGU_WIFI_ATU_BASE & 0xFFFFFFFFu));
    regWrite(hal, parf, DAGU_WIFI_PARF_ATU_BASE_HI, (UINT32)(DAGU_WIFI_ATU_BASE >> 32));
    regWrite(hal, parf, DAGU_WIFI_PARF_SLV_SPACE_V2, 0u);
    regWrite(hal, parf, DAGU_WIFI_PARF_SLV_SPACE_V2_HI, DAGU_WIFI_PARF_SLV_SPACE_V2_HI_VAL);
    regClear(hal, parf, DAGU_WIFI_PARF_SYS_CTRL, DAGU_WIFI_PARF_SYS_CTRL_BIT29);
    regSet(hal, parf, DAGU_WIFI_PARF_MHI_CLOCK_RESET_CTRL, DAGU_WIFI_PARF_MHI_CLOCK_RESET_BIT4);
    regClear(hal, parf, DAGU_WIFI_PARF_PM_CTRL, DAGU_WIFI_PARF_PM_CTRL_BIT5);
    regSet(hal, parf, DAGU_WIFI_PARF_AXI_MSTR_WR_ADDR_HALT2, DAGU_WIFI_PARF_AXI_HALT2_EN);

    // ---- 4. QMP PHY ----------------------------------------------------------------------
    out->stage = DAGU_WIFI_STAGE_PHY;
    if (!mapWindow(hal, &w, DAGU_WIFI_WIN_PHY, DAGU_WIFI_PHY_BASE, DAGU_WIFI_PHY_SIZE)) {
        return fail(DAGU_WIFI_STAGE_PHY, DAGU_WIFI_ERR_MAP);
    }
    volatile UINT32 *phy = w.va[DAGU_WIFI_WIN_PHY];

    for (UINT32 i = 0u; i < DAGU_WIFI_PHY_SEQ_LEN; i++) {
        const DaguWifiPhyStep &step = kDaguWifiPcie0PhySequence[i];
        regWrite(hal, phy, step.offset, step.value);
        if (step.delayMs != 0u) {
            hal->sleepMs(hal->ctx, step.delayMs);
        }
    }
    hal->delayUs(hal->ctx, DAGU_WIFI_PHY_STABILIZE_US);

    for (UINT32 p = 0u; p < DAGU_WIFI_PHY_POLLS; p++) {
        out->phyStatus = regRead(hal, phy, DAGU_WIFI_PHY_STATUS_OFFSET);
        out->phyPolls = p;
        if ((out->phyStatus & DAGU_WIFI_PHY_STATUS_BUSY) == 0u) {
            out->phyReady = true;
            break;
        }
        hal->delayUs(hal->ctx, DAGU_WIFI_PHY_POLL_US);
    }
    out->pipeCbcr = regRead(hal, gcc, DAGU_WIFI_PHY_CTRL_PIPE_CBCR);
    if (!out->phyReady) {
        return fail(DAGU_WIFI_STAGE_PHY, DAGU_WIFI_ERR_PHY);
    }

    // ---- 5. DBI root-port setup ----------------------------------------------------------
    out->stage = DAGU_WIFI_STAGE_DBI;
    // Bus numbers only. The *command* register is deliberately not armed here: a root port whose
    // MEM_SPACE/BUS_MASTER are set before the link has trained is arming forwarding for a link that
    // does not exist yet, and -- on this part -- the write is also the one C1-0's chip-internal PCIe
    // core reset clears again (DaguWifiBoard.h: DAGU_WIFI_DBI_COMMAND_RC_VALUE). It is programmed and
    // read back at step 6b, once L0 has been seen.

    regWrite(hal, dbi, DAGU_WIFI_DBI_BUS_NUMBERS, DAGU_WIFI_DBI_BUS_NUMBERS_RC_VALUE);
    out->rpId = regRead(hal, dbi, DAGU_WIFI_DBI_VENDOR_DEVICE);

    // ---- 6. Link training ----------------------------------------------------------------
    out->stage = DAGU_WIFI_STAGE_LINK;
    hal->sleepMs(hal->ctx, DAGU_WIFI_PERST_PRERELEASE_MS);
    if (!drivePinByGpio(hal, &w, DAGU_WIFI_GPIO_PCIE0_PERST, DAGU_WIFI_PIN_LEVEL_HIGH)) {
        return fail(DAGU_WIFI_STAGE_LINK, DAGU_WIFI_ERR_PIN);
    }
    hal->delayUs(hal->ctx, DAGU_WIFI_PERST_RELEASE_US);
    regSet(hal, parf, DAGU_WIFI_PARF_LTSSM, DAGU_WIFI_PARF_LTSSM_ENABLE);

    for (UINT32 ms = 0u; ms < DAGU_WIFI_LINK_POLLS; ms++) {
        const UINT32 debug0 = regRead(hal, dbi, DAGU_WIFI_DBI_PORT_DEBUG0);
        const UINT32 debug1 = regRead(hal, dbi, DAGU_WIFI_DBI_PORT_DEBUG1);
        out->linkMs = ms;
        if (((debug1 & DAGU_WIFI_DBI_PORT_DEBUG1_LINK_UP) != 0u) &&
            daguWifiLtssmIsL0(daguWifiLtssmState(debug0))) {
            out->linkUp = true;
            break;
        }
        hal->sleepMs(hal->ctx, 1u);
    }
    out->portDebug0 = regRead(hal, dbi, DAGU_WIFI_DBI_PORT_DEBUG0);
    out->portDebug1 = regRead(hal, dbi, DAGU_WIFI_DBI_PORT_DEBUG1);
    out->parfLtssm = regRead(hal, parf, DAGU_WIFI_PARF_LTSSM);
    out->linkCtrlStatus = regRead(hal, dbi, DAGU_WIFI_DBI_LINK_CTRL_STATUS);
    if (!out->linkUp) {
        return fail(DAGU_WIFI_STAGE_LINK, DAGU_WIFI_ERR_LINK);
    }

    // ---- 6b. The root port's command register, now that L0 is up ---------------------------
    // Read-modify-write, then read back: the two bits this phase owns are MEM_SPACE (bit 1) and
    // BUS_MASTER (bit 2), and a write the core dropped has to be a failure here rather than a memory
    // TLP the RC silently discards three steps later. Phase C re-programs the same register after
    // C1-0's chip-internal global reset (DaguWifiPhaseC.cpp restoreRootPort()), so this is the first
    // of two writes in one boot -- the second one is the one that survives into mission mode.
    out->stage = DAGU_WIFI_STAGE_DBI;
    regSet(hal, dbi, DAGU_WIFI_DBI_COMMAND, DAGU_WIFI_DBI_COMMAND_RC_VALUE);
    {
        const UINT32 rpCmd = regRead(hal, dbi, DAGU_WIFI_DBI_COMMAND);

        if ((rpCmd & DAGU_WIFI_DBI_COMMAND_RC_VALUE) != DAGU_WIFI_DBI_COMMAND_RC_VALUE) {
            return fail(DAGU_WIFI_STAGE_DBI, DAGU_WIFI_ERR_CMD);
        }
    }

    // ---- 7. iATU region 0 -> endpoint config space ---------------------------------------
    out->stage = DAGU_WIFI_STAGE_IATU;
    if (!mapWindow(hal, &w, DAGU_WIFI_WIN_ATU, DAGU_WIFI_ATU_BASE, DAGU_WIFI_ATU_SIZE) ||
        !mapWindow(hal, &w, DAGU_WIFI_WIN_CFG, DAGU_WIFI_CFG_BASE, DAGU_WIFI_CFG_SIZE)) {
        return fail(DAGU_WIFI_STAGE_IATU, DAGU_WIFI_ERR_MAP);
    }
    volatile UINT32 *atu = w.va[DAGU_WIFI_WIN_ATU];
    volatile UINT32 *cfg = w.va[DAGU_WIFI_WIN_CFG];

    DaguWifiIatuRegion region;
    daguWifiIatuBuildCfg0(&region, DAGU_WIFI_CFG_BASE, DAGU_WIFI_CFG_SIZE, DAGU_WIFI_EP_BUS,
                          DAGU_WIFI_EP_DEV, DAGU_WIFI_EP_FN);

    // Same write order as the vendor driver's dw_pcie_prog_outbound_atu(): window first, target,
    // type, and the enable last, then wait for the enable to read back.
    regWrite(hal, atu, DAGU_WIFI_ATU_LOWER_BASE, region.lowerBase);
    regWrite(hal, atu, DAGU_WIFI_ATU_UPPER_BASE, region.upperBase);
    regWrite(hal, atu, DAGU_WIFI_ATU_LOWER_LIMIT, region.lowerLimit);
    regWrite(hal, atu, DAGU_WIFI_ATU_UPPER_LIMIT, region.upperLimit);
    regWrite(hal, atu, DAGU_WIFI_ATU_LOWER_TARGET, region.lowerTarget);
    regWrite(hal, atu, DAGU_WIFI_ATU_UPPER_TARGET, region.upperTarget);
    regWrite(hal, atu, DAGU_WIFI_ATU_CR1, region.cr1);
    regWrite(hal, atu, DAGU_WIFI_ATU_CR2, region.cr2);

    BOOL iatuEnabled = false;
    for (UINT32 i = 0u; i < DAGU_WIFI_IATU_POLLS; i++) {
        if ((regRead(hal, atu, DAGU_WIFI_ATU_CR2) & DAGU_WIFI_ATU_REGION_ENABLE) != 0u) {
            iatuEnabled = true;
            break;
        }
        hal->delayUs(hal->ctx, DAGU_WIFI_IATU_POLL_US);
    }
    if (!iatuEnabled) {
        return fail(DAGU_WIFI_STAGE_IATU, DAGU_WIFI_ERR_IATU);
    }

    out->stage = DAGU_WIFI_STAGE_CFG;
    out->epId = regRead(hal, cfg, DAGU_WIFI_CFG_VENDOR_DEVICE);
    out->epClass = regRead(hal, cfg, DAGU_WIFI_CFG_CLASS_REVISION);
    out->epSubsys = regRead(hal, cfg, DAGU_WIFI_CFG_SUBSYSTEM_IDS);
    out->epFound = daguWifiIsQcaEndpoint(out->epId);
    if (!out->epFound) {
        return fail(DAGU_WIFI_STAGE_CFG, DAGU_WIFI_ERR_ENDPOINT);
    }

    // Success: leave the link trained (PERST# released, WLAN_EN high) and just drop the windows.
    unmapAll(hal, &w);
    out->stage = DAGU_WIFI_STAGE_DONE;
    out->error = DAGU_WIFI_ERR_NONE;
    return DAGU_WIFI_ERR_NONE;
}

// =============================================================================================
// Console family (`wifi.*`): the token rules.
//
// Split out of the kernel binding below so package/Wifi/tests drives *this* code with the raw
// lines a console actually sends. The family prefix, the CR/LF ending and the whole-token
// compare are exactly where an off-by-one hides: the Bluetooth console shipped with one (a
// `cursor[4]` compare that a four-character token could step past), and the two families are
// supposed to behave identically on the same console. Every rule here is pure text; the kernel
// binding below only turns the answer into output and, for DAGU_WIFI_CMD_PROBE, one probe.
// =============================================================================================
namespace {

// Case-sensitive whole-token compare: `cmd` is the console's raw line, so a longer command that
// merely starts with ours ("wifi.status2") must not be swallowed. The length arrives separately
// from the caller, which is what keeps this from reading past the token: every byte is checked
// against `len` before it is touched.
BOOL tokenIs(const CHAR8 *token, UINTN len, const CHAR8 *word)
{
    UINTN i = 0u;

    while (word[i] != '\0') {
        if ((i >= len) || (token[i] != word[i])) {
            return false;
        }
        i++;
    }
    return i == len;
}

// Leading blanks only. The console hands over a NUL-terminated line it already built from
// printable bytes (package/UsbDagu turns CR/LF into the call itself), so a leading CR/LF can
// only mean an empty line, which is not a command for anyone.
const CHAR8 *skipSpaces(const CHAR8 *p)
{
    while ((*p == ' ') || (*p == '\t')) {
        p++;
    }
    return p;
}

}  // namespace

extern "C" DaguWifiCommandId dagu_wifi_classify_command(const CHAR8 *cmd)
{
    if (cmd == nullptr) {
        return DAGU_WIFI_CMD_NOT_OURS;
    }

    const CHAR8 *p = skipSpaces(cmd);

    // The sub-command is the whole first token: it ends at a blank, at CR/LF, or at the NUL the
    // console wrote. Measuring it first is what makes both of the checks below total -- the
    // family compare and the three token compares all receive a length, so none of them can look
    // at a byte the line does not have.
    const CHAR8 *tokenEnd = p;
    while ((*tokenEnd != '\0') && (*tokenEnd != ' ') && (*tokenEnd != '\t') &&
           (*tokenEnd != '\r') && (*tokenEnd != '\n')) {
        tokenEnd++;
    }
    const UINTN tokenLen = (UINTN)(tokenEnd - p);

    // Family first ("wifi." is five characters, so a short line is rejected before anything
    // compares its bytes in place), then the exact sub-command.
    if ((tokenLen < 5u) || !tokenIs(p, 5u, "wifi.")) {
        return DAGU_WIFI_CMD_NOT_OURS;
    }
    if (tokenIs(p, tokenLen, "wifi.status")) {
        return DAGU_WIFI_CMD_STATUS;
    }
    if (tokenIs(p, tokenLen, "wifi.probe")) {
        return DAGU_WIFI_CMD_PROBE;
    }
    // `wifi.phaseb` is claimable but never automatic: the boot path does not run Phase B, so the
    // SMMU/BAR work happens exactly once, on an operator's command (see DaguWifiPhaseB.h).
    if (tokenIs(p, tokenLen, "wifi.phaseb")) {
        return DAGU_WIFI_CMD_PHASEB;
    }
    // `wifi.phasec` is the firmware handover. Claimable and never automatic for the same reason as
    // Phase B, and with one more: C1-1 sets BUS_MASTER, which is the first moment the endpoint may
    // write host memory. That belongs to an operator watching the line it produces.
    if (tokenIs(p, tokenLen, "wifi.phasec")) {
        return DAGU_WIFI_CMD_PHASEC;
    }
    // `wifi.phasec2` is the QMI handover. Its own command rather than `wifi.phasec 2` because it is
    // the one phase that *speaks* to the firmware instead of loading it: the operator needs a token
    // they can type once and read the record of, and `wifi.phasec 2` had to stay refused on a build
    // where C-2 was not linked (the console must never silently run a different phase than the one
    // asked for). The classifier matches the whole token, so `wifi.phasec2x` stays unknown.
    if (tokenIs(p, tokenLen, "wifi.phasec2")) {
        return DAGU_WIFI_CMD_PHASEC2;
    }
    // `wifi.stack` is the ath11k runtime (DaguWifiStack.cpp): start/stop/report. It is the first
    // command that talks to the *library* rather than to registers, and it is manual by default for
    // the same reason every other phase is -- the operator has to be able to see the line it prints.
    if (tokenIs(p, tokenLen, "wifi.stack")) {
        return DAGU_WIFI_CMD_STACK;
    }
    // `wifi.net` reports en0 (DaguWifiNet.cpp), `wifi.scan` asks the radio for one scan. Both are
    // read-only from the console's point of view and both answer with a single line.
    if (tokenIs(p, tokenLen, "wifi.net")) {
        return DAGU_WIFI_CMD_NET;
    }
    if (tokenIs(p, tokenLen, "wifi.scan")) {
        return DAGU_WIFI_CMD_SCAN;
    }
    if (tokenIs(p, tokenLen, "wifi.help")) {
        return DAGU_WIFI_CMD_HELP;
    }
    // Ours, but no such sub-command (`wifi.`, `wifi.status2`, a typo): the console gets an
    // answer instead of silence.
    return DAGU_WIFI_CMD_UNKNOWN;
}

// =============================================================================================
// Kernel binding. Excluded from the host build, which links the run function above directly.
// =============================================================================================
#if !defined(DAGU_WIFI_HOSTED)

namespace {

// One map per window, kept alive for exactly as long as the probe runs.
struct KernelWindows {
    IOMemoryMap *maps[DAGU_WIFI_WIN_COUNT];
};

struct WifiState {
    DaguWifiPhaseAResult result;  // what the probe measured
    UINT32               mode;    // `dagu-wifi` as parsed
    UINT32               init;    // 1 = dagu_wifi_phase_a_init() already ran
    UINT32               run;     // 1 = Phase A already ran (or is running)
};

// .bss, zero-initialised, no constructor: this TU must not add a static initialiser to the kext.
WifiState gWifi;

BOOL kernelMap(VOID *ctx, UINT32 window, UINT64 phys, UINT32 size, volatile UINT32 **va)
{
    KernelWindows *windows = static_cast<KernelWindows *>(ctx);

    if ((windows == nullptr) || (va == nullptr) || (window >= DAGU_WIFI_WIN_COUNT)) {
        return false;
    }
    if (windows->maps[window] != nullptr) {
        *va = reinterpret_cast<volatile UINT32 *>(windows->maps[window]->getVirtualAddress());
        return *va != nullptr;
    }

    // The same mapping call package/Power and package/Sensors make: a plain physical descriptor,
    // uncached (device memory must never be speculatively read), kept alive by the map object.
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
    windows->maps[window] = mapping;
    *va = base;
    return true;
}

VOID kernelUnmap(VOID *ctx, UINT32 window)
{
    KernelWindows *windows = static_cast<KernelWindows *>(ctx);

    if ((windows == nullptr) || (window >= DAGU_WIFI_WIN_COUNT)) {
        return;
    }
    if (windows->maps[window] != nullptr) {
        windows->maps[window]->release();
        windows->maps[window] = nullptr;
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
    // Device registers: the sequence is the contract, so the store must have left the CPU before
    // the next one is issued (the PHY table and the iATU window both depend on it).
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

VOID logResult(VOID)
{
    CHAR8 line[DAGU_WIFI_STATUS_LINE_MAX];

    daguWifiFormatPhaseAResult(&gWifi.result, line, sizeof(line));
    if (gWifi.result.error == DAGU_WIFI_ERR_NONE) {
        LOG_INFO(TAG_WIFI, WIFI_CORE, "phase A %s\n", line);
    } else {
        LOG_ERROR(TAG_WIFI, WIFI_CORE, "phase A failed %s\n", line);
    }
}

// Runs Phase A at most once per boot. The console `wifi.probe` and the boot path share it, so a
// second request reports the first result instead of re-powering a rail that is already up.
VOID probeOnce(VOID)
{
    if (__atomic_exchange_n(&gWifi.run, 1u, __ATOMIC_ACQ_REL) != 0u) {
        return;
    }

    KernelWindows windows;
    for (UINT32 i = 0u; i < DAGU_WIFI_WIN_COUNT; i++) {
        windows.maps[i] = nullptr;
    }

    DaguWifiHal hal;
    hal.ctx = &windows;
    hal.map = kernelMap;
    hal.unmap = kernelUnmap;
    hal.read32 = kernelRead32;
    hal.write32 = kernelWrite32;
    hal.delayUs = kernelDelayUs;
    hal.sleepMs = kernelSleepMs;

    gWifi.result.enabled = true;
    (VOID)daguWifiPhaseARun(&hal, &gWifi.result);
    logResult();
}


struct WifiOut {
    VOID (*emit)(VOID *, const CHAR8 *);
    VOID *ctx;
};

VOID emitLine(const WifiOut &out, const CHAR8 *text)
{
    if ((out.emit == nullptr) || (text == nullptr)) {
        return;
    }
    out.emit(out.ctx, text);
    out.emit(out.ctx, "\r\n");
}

VOID emitStatus(const WifiOut &out)
{
    // Sized for the *Phase B* record, not just Phase A's: both formatters share this array and the
    // Phase B one is the longer (v66 lost `arena=0x00013a759000/0x0080` to a 320-byte buffer here).
    CHAR8 line[DAGU_WIFI_STATUS_CONSOLE_MAX];

    if (gWifi.result.attempted == false) {
        emitLine(out, "[wifi] phase A not run (dagu-wifi=0); wifi.probe runs it once now");
    } else {
        daguWifiFormatPhaseAResult(&gWifi.result, line, sizeof(line));
        emitLine(out, line);
    }

    // Phase B summary (CB number, BAR0, the two BHI offsets, BHI_VER/EE). Reported even when it
    // never ran, so `wifi.status` answers "is Wi-Fi anywhere past L0?" in one place.
    const DaguWifiPhaseBResult *b = dagu_wifi_phase_b_status();
    if ((b != nullptr) && b->attempted) {
        daguWifiFormatPhaseBResult(b, line, sizeof(line));
        emitLine(out, line);
        // A failed run also answers the next question: which banks were rejected and what did they
        // A failed run also answers the next questions: which context-bank register refused its
        // image and what the whole image reads back (`bctx`), then which banks were rejected and
        // what they read (`bscan`). Same lines the kernel log got, so console and msgbuf never
        // disagree. A masked pass (`tol` non-zero) is reported too: it is the state the next
        // failure in this stage will be read against.
        if (b->error != DAGU_WIFI_B_ERR_NONE) {
            CHAR8 ctxLine[DAGU_WIFI_PHASEB_CTX_LINE_MAX];
            CHAR8 scan[DAGU_WIFI_PHASEB_SCAN_LINE_MAX];

            if (b->ctxRecorded) {
                daguWifiFormatPhaseBCtx(b, ctxLine, sizeof(ctxLine));
                emitLine(out, ctxLine);
            }
            daguWifiFormatPhaseBBankScan(b, scan, sizeof(scan));
            emitLine(out, scan);
        } else if (b->ctxTolerated != 0u) {
            CHAR8 ctxLine[DAGU_WIFI_PHASEB_CTX_LINE_MAX];

            daguWifiFormatPhaseBCtx(b, ctxLine, sizeof(ctxLine));
            emitLine(out, ctxLine);
        }
        // The MHI/BHI + MSI diagnosis, same line the kernel log got: `wifi.status` is the console's
        // only view of the first read, and `rec=0`/`mhi_fail=0x...` is what tells a BHI that
        // answered zero from a BHI that was never asked (the `bstg=8 bv=0x00000000` ambiguity).
        if (b->stage >= DAGU_WIFI_B_STAGE_MHI) {
            CHAR8 mhiLine[DAGU_WIFI_PHASEB_BMHI_LINE_MAX];

            daguWifiFormatPhaseBMhi(b, mhiLine, sizeof(mhiLine));
            emitLine(out, mhiLine);
        }
    } else {
        emitLine(out, "[wifi] phase B not run; wifi.phaseb (b1|b2) runs it once now");
    }

    // Phase C-1 summary: the firmware handover. Reported even when it never ran, because "is Wi-Fi
    // anywhere past the firmware download?" is the question `wifi.status` exists to answer, and `ee`
    // on that line is the whole answer (0 = PBL, 1 = SBL, 2 = AMSS/mission).
    const DaguWifiPhaseCResult *c = dagu_wifi_phase_c_status();
    if ((c != nullptr) && c->attempted) {
        daguWifiFormatPhaseCResult(c, line, sizeof(line));
        emitLine(out, line);
        if ((c->error != DAGU_WIFI_C_ERR_NONE) && (c->cFail != DAGU_WIFI_C_FAIL_NONE)) {
            CHAR8 failLine[DAGU_WIFI_PHASEC_FAIL_LINE_MAX];

            daguWifiFormatPhaseCFail(c, failLine, sizeof(failLine));
            emitLine(out, failLine);
        }
    } else {
        emitLine(out, "[wifi] phase C1 not run; wifi.phasec runs it once now (needs phase B ok)");
    }

    // Phase C-2 summary: the QMI handover. `init=1` is C-2's criterion (FW_INIT_DONE_IND), and the
    // line prints it as its own field because j716f reached AMSS with `mode=0`: mission mode is a bonus
    // that becomes required only when C-3 drives WMI from this driver.
    const DaguWifiC2Result *c2 = dagu_wifi_phase_c2_status();
    if ((c2 != nullptr) && c2->attempted) {
        daguWifiFormatPhaseC2Result(c2, line, sizeof(line));
        emitLine(out, line);
    } else {
        emitLine(out, "[wifi] phase C2 not run; wifi.phasec2 runs it once now (needs C1 ee=2 + a "
                      "32 MiB arena)");
    }
}

VOID printHelp(const WifiOut &out)
{
    emitLine(out, "[wifi] wifi.help      this text");
    emitLine(out, "[wifi] wifi.status    last Phase A record + Phase B summary (CB/BAR0/BHI)");
    emitLine(out, "[wifi] wifi.probe     run Phase A once on this boot (same code as dagu-wifi=1)");
    emitLine(out, "[wifi] wifi.phaseb    run Phase B once on this boot; default b2 (stage-1 identity),");
    emitLine(out, "[wifi]                or `wifi.phaseb b1` for the pass-through form (SCTLR.M=0)");
    emitLine(out, "[wifi] Phase A = PCIe0 power + 99-step QMP PHY + LTSSM L0 + QCA6390 config read");
    emitLine(out, "[wifi] wifi.phasec    run Phase C-1 once on this boot: chip power-up + BUS_MASTER");
    emitLine(out, "[wifi]                + BHI SBL + MHI contexts + BHIe (amss20.bin) -> EE=2");
    emitLine(out, "[wifi]                runs phase A and a clean phase B first if needed");
    emitLine(out, "[wifi] Phase B = private stage-1 bank (stream 0x1c01) + BAR0 + MEM_SPACE + MHI read");
    emitLine(out, "[wifi] Phase B runs Phase A first if needed, never at boot, and never sets BUS_MASTER");
    emitLine(out, "[wifi] Phase C1 = the only phase that sets BUS_MASTER; it is never started by boot");
    emitLine(out, "[wifi] wifi.phasec2   run Phase C-2 once on this boot: MHI Ch20/Ch21 + QRTR + QMI WLFW");
    emitLine(out, "[wifi]                + Q6 heap + BDF/regdb + m3.bin -> FW_INIT_DONE (needs C1 ee=2)");
    emitLine(out, "[wifi]                chains A, then B with the 64 MiB arena (`b2 v2`), then C1 if needed");
    emitLine(out, "[wifi] wifi.phaseb b2 v2   Phase B alone with the 64 MiB arena (what C-2 needs)");
    emitLine(out, "[wifi] wifi.stack     report the ath11k runtime (stage/err/abi/msi/dma/iova/mac)");
    emitLine(out, "[wifi] wifi.stack start   hand the link+CB72 chip to libDaguAth11kWifi.a and bring en0 up");
    emitLine(out, "[wifi] wifi.stack stop    stop the library and tear the interface down");
    emitLine(out, "[wifi] wifi.net       en0 counters (ifnet, ioctls, scan results, packets)");
    emitLine(out, "[wifi] wifi.scan      one radio scan; prints how many networks the driver holds");
    emitLine(out, "[wifi] the stack loads its own firmware: never run wifi.phasec/phasec2 on the same boot");
}

}  // namespace

// The two halves that own the network stack (DaguWifiStack.cpp / DaguWifiNet.cpp). Weak imports for
// the same reason the board glue imports this archive weakly: a build that leaves either out must
// still answer `wifi.status`, and the console must never call through a null pointer.
extern "C" BOOL dagu_wifi_stack_handle_command(const CHAR8 *cmd,
                                               VOID (*emit)(VOID *ctx, const CHAR8 *str),
                                               VOID *ctx) __attribute__((weak_import));
extern "C" BOOL dagu_wifi_net_handle_command(const CHAR8 *cmd,
                                             VOID (*emit)(VOID *ctx, const CHAR8 *str),
                                             VOID *ctx) __attribute__((weak_import));
extern "C" VOID dagu_wifi_stack_start_async(VOID) __attribute__((weak_import));
extern "C" VOID dagu_wifi_stack_publish_identity(VOID) __attribute__((weak_import));
extern "C" VOID dagu_wifi_net_publish_identity(VOID) __attribute__((weak_import));

// ---------------------------------------------------------------------------------------------
// Exports.

extern "C" VOID dagu_wifi_phase_a_init(VOID)
{
    if (__atomic_exchange_n(&gWifi.init, 1u, __ATOMIC_ACQ_REL) != 0u) {
        return;  // already claimed: the boot path runs exactly once
    }

    openLogBits();

    // MobileGestalt's Wi-Fi capability is read from /chosen/mac-address-wifi0, and Settings decides
    // whether to draw the Wi-Fi row from that capability. It has to be published *before any userland
    // reads it*, which is here -- the boot call site -- and not on the path that waits for the chip.
    // The stack half owns the derivation (and en0's own /arm-io/wlan property); this is the one call
    // that must happen whatever `dagu-wifi` says.
    if (&dagu_wifi_stack_publish_identity) {
        dagu_wifi_stack_publish_identity();
    } else if (&dagu_wifi_net_publish_identity) {
        dagu_wifi_net_publish_identity();
    }

    // `dagu-wifi`; absent, unparsed or anything but exactly 1 means off. A typo can never power
    // a rail, which is the point of accepting only the value 1.
    UINT32 mode = 0u;
    if (!PE_parse_boot_argn(DAGU_WIFI_BOOTARG, &mode, sizeof(mode)) || (mode != 1u)) {
        mode = 0u;
    }
    gWifi.mode = mode;
    gWifi.result.enabled = (mode == 1u);

    if (mode != 1u) {
        // DEBUG, not INFO: the board ships without the argument, so this is the normal boot and
        // must stay out of the default log.
        LOG_DEBUG(TAG_WIFI, WIFI_CORE, "phase A off (dagu-wifi=0)\n");
        return;
    }
    probeOnce();

    // `dagu-wifi-auto=1` starts the network stack in a background thread. Never in-line: the worker
    // is what waits for MHI/BHI/AMSS/QMI, and holding the boot thread there would stall the console
    // and the display probe that called us.
    UINT32 autoStart = 0u;
    if (&dagu_wifi_stack_start_async &&
        PE_parse_boot_argn(DAGU_WIFI_STACK_BOOTARG_AUTO, &autoStart, sizeof(autoStart)) &&
        (autoStart == 1u)) {
        LOG_DEBUG(TAG_WIFI, WIFI_CORE, "wifi: dagu-wifi-auto=1, starting the stack\n");
        dagu_wifi_stack_start_async();
    }
}

extern "C" VOID dagu_wifi_phase_a_run_once(VOID)
{
    // `wifi.probe`, `wifi.phaseb`, `wifi.phasec` and the stack's gate all need the same rule: Phase A
    // runs at most once per boot, and asking twice reports the first answer. probeOnce() owns that
    // bit, so this only has to make sure the log masks are set and the record says "asked for".
    openLogBits();
    gWifi.result.enabled = true;
    probeOnce();
}

extern "C" BOOL dagu_wifi_handle_command(const CHAR8 *cmd, VOID (*emit)(VOID *, const CHAR8 *),
                                         VOID *ctx)
{
    if ((cmd == nullptr) || (emit == nullptr)) {
        return false;
    }

    // Only the `wifi.` family is ours; every other command falls through to the console. The
    // token rules live in dagu_wifi_classify_command() (above the kernel binding) so that
    // package/Wifi/tests exercises the same prefix, whole-token and CR/LF code the kernel does.
    const DaguWifiCommandId id = dagu_wifi_classify_command(cmd);
    if (id == DAGU_WIFI_CMD_NOT_OURS) {
        return false;
    }

    // The archive can be reachable through the console before the board glue called init (a boot
    // argument that turns the display path off, for instance). Claiming it here keeps `wifi.*`
    // answerable either way; init is idempotent.
    if (__atomic_load_n(&gWifi.init, __ATOMIC_ACQUIRE) == 0u) {
        dagu_wifi_phase_a_init();
    }

    WifiOut out = {emit, ctx};

    switch (id) {
    case DAGU_WIFI_CMD_STATUS:
        emitStatus(out);
        return true;

    case DAGU_WIFI_CMD_PROBE:
        if (__atomic_load_n(&gWifi.run, __ATOMIC_ACQUIRE) != 0u) {
            emitLine(out, "[wifi] phase A already ran on this boot; reporting that result");
        } else {
            probeOnce();
            if ((gWifi.result.error != DAGU_WIFI_ERR_NONE) &&
                (gWifi.result.error != DAGU_WIFI_ERR_ARG)) {
                emitLine(out, "[wifi] phase A failed; endpoint held in reset");
            }
        }
        emitStatus(out);
        return true;

    case DAGU_WIFI_CMD_PHASEB: {
        // Manual only. `wifi.phaseb` runs Phase A first when the boot arg kept it off, then refuses
        // to touch the SMMU unless that Phase A record says L0 + 0x110117CB. The argument selects
        // the one bit the two implementation levels differ in; anything else is a usage error, not
        // a silent default -- an operator must never think they ran one form and have run the other.
        const INT32 arg = daguWifiPhaseBModeFromCommand(cmd);
        if (arg == DAGU_WIFI_PHASEB_ARG_BAD) {
            emitLine(out, "[wifi] usage: wifi.phaseb [b1|b2]  (b2 = stage-1 identity, b1 = pass-through)");
            return true;
        }
        if (__atomic_load_n(&gWifi.run, __ATOMIC_ACQUIRE) == 0u) {
            emitLine(out, "[wifi] phase A has not run on this boot; running it once before Phase B");
            probeOnce();
        }
        const INT32 gate = daguWifiPhaseBGateError(&gWifi.result);
        if (gate != DAGU_WIFI_B_ERR_NONE) {
            emitLine(out, "[wifi] phase B refused: Phase A is not at L0 with ep 0x110117cb; "
                          "no SMMU/BAR access was made");
            emitStatus(out);
            return true;
        }
        const UINT32 mode = (arg == DAGU_WIFI_PHASEB_ARG_B1) ? DAGU_WIFI_PHASEB_MODE_PASSTHROUGH
                                                             : DAGU_WIFI_PHASEB_MODE_IDENTITY;
        // `wifi.phaseb b2 v2` asks for the 64 MiB arena Phase C-2 needs; every other spelling keeps
        // the 8 MiB default, so the run that was green before is still the one a bare `wifi.phaseb`
        // gets.
        dagu_wifi_phase_b_execute(&gWifi.result, mode, daguWifiPhaseBArenaFromCommand(cmd), emit,
                                  ctx);
        return true;
    }

    case DAGU_WIFI_CMD_PHASEC: {
        // Manual only, and it *chains*: a C-1 run whose Phase B record is missing or failed would put
        // BUS_MASTER on against an arena that is not mapped, so Phase B is run first and a Phase B
        // that still fails becomes a refusal with no register touched. This is the one place in the
        // module where one command starts another, and it is deliberate: the alternative is an
        // operator having to remember two commands whose order is a safety property.
        const INT32 arg = daguWifiPhaseCArgFromCommand(cmd);

        if (arg == DAGU_WIFI_C_ARG_BAD) {
            emitLine(out, "[wifi] usage: wifi.phasec [1]  (1 = C-1; 2 = C-2 and 3 = C-3 are not in "
                          "this build)");
            return true;
        }
        if (arg != DAGU_WIFI_C_ARG_C1) {
            emitLine(out, "[wifi] wifi.phasec 2/3 = phases C-2/C-3 (QMI + CE/HTC/WMI): not in this "
                          "build; only C-1 is implemented");
            return true;
        }
        if (__atomic_load_n(&gWifi.run, __ATOMIC_ACQUIRE) == 0u) {
            emitLine(out, "[wifi] phase A has not run on this boot; running it once before Phase C-1");
            probeOnce();
        }
        {
            const INT32 gate = daguWifiPhaseBGateError(&gWifi.result);

            if (gate != DAGU_WIFI_B_ERR_NONE) {
                emitLine(out, "[wifi] phase C-1 refused: Phase A is not at L0 with ep 0x110117cb; "
                              "no SMMU/BAR/MHI access was made");
                emitStatus(out);
                return true;
            }
        }
        const DaguWifiPhaseBResult *b = dagu_wifi_phase_b_status();

        if ((b == nullptr) || !b->attempted || (b->error != DAGU_WIFI_B_ERR_NONE)) {
            emitLine(out, "[wifi] phase C-1 needs Phase B (berr=0): running wifi.phaseb b2 first");
            dagu_wifi_phase_b_execute(&gWifi.result, DAGU_WIFI_PHASEB_MODE_IDENTITY,
                                      DAGU_WIFI_PHASEB_ARENA_DEFAULT, emit, ctx);
            b = dagu_wifi_phase_b_status();
            if ((b == nullptr) || (b->error != DAGU_WIFI_B_ERR_NONE)) {
                emitLine(out, "[wifi] phase C-1 refused: Phase B did not reach berr=0, so the arena "
                              "is not mapped and BUS_MASTER stays clear");
                return true;
            }
        }
        dagu_wifi_phase_c_execute(&gWifi.result, b, emit, ctx);
        return true;
    }

    case DAGU_WIFI_CMD_PHASEC2: {
        // Manual only, and it *chains* like `wifi.phasec` does -- but with one extra decision that is
        // the whole reason this is its own command: C-2 needs a 32 MiB (target: 64 MiB) arena, and the
        // arena is decided once, by Phase B, before C-1 ever runs. So the chain here is
        // A -> B(b2, v2 arena) -> C-1 -> C-2, and each link refuses the next one rather than guessing:
        //   * Phase B already ran with an 8 MiB arena -> C-2 cannot lay itself out in it, and Phase B is
        //     once per boot, so the honest answer is "reboot and type wifi.phasec2 first" instead of a
        //     confusing DAGU_WIFI_C2_ERR_ARENA three steps later.
        //   * C-1 has not run (or failed) -> run it now; C-2's own gate still re-checks ee==2.
        if (__atomic_load_n(&gWifi.run, __ATOMIC_ACQUIRE) == 0u) {
            emitLine(out, "[wifi] phase A has not run on this boot; running it once before Phase C-2");
            probeOnce();
        }
        {
            const INT32 gate = daguWifiPhaseBGateError(&gWifi.result);

            if (gate != DAGU_WIFI_B_ERR_NONE) {
                emitLine(out, "[wifi] phase C-2 refused: Phase A is not at L0 with ep 0x110117cb; no "
                              "SMMU/BAR/MHI access was made");
                emitStatus(out);
                return true;
            }
        }
        const DaguWifiPhaseBResult *b = dagu_wifi_phase_b_status();

        if ((b == nullptr) || !b->attempted || (b->error != DAGU_WIFI_B_ERR_NONE)) {
            emitLine(out, "[wifi] phase C-2 needs Phase B (berr=0) with the 64 MiB arena: running "
                          "wifi.phaseb b2 v2 first");
            dagu_wifi_phase_b_execute(&gWifi.result, DAGU_WIFI_PHASEB_MODE_IDENTITY,
                                      DAGU_WIFI_PHASEB_ARENA_V2, emit, ctx);
            b = dagu_wifi_phase_b_status();
            if ((b == nullptr) || (b->error != DAGU_WIFI_B_ERR_NONE)) {
                emitLine(out, "[wifi] phase C-2 refused: Phase B did not reach berr=0, so the arena is "
                              "not mapped");
                return true;
            }
        }
        if (b->arenaBytes < DAGU_WIFI_C2_ARENA_MIN_BYTES) {
            CHAR8 why[DAGU_WIFI_STATUS_CONSOLE_MAX];
            DaguWifiText t;

            daguWifiTextReset(&t, why, sizeof(why));
            daguWifiTextAppend(&t, "[wifi] phase C-2 needs a 32 MiB arena; Phase B mapped ");
            daguWifiTextAppendUint(&t, b->arenaBytes >> 20, 1u);
            daguWifiTextAppend(&t, " MiB with arenaRequest=");
            daguWifiTextAppendUint(&t, b->arenaRequested, 1u);
            daguWifiTextAppend(&t, ". Phase B runs once per boot: reboot and type `wifi.phasec2` (it "
                                   "chains B with the v2 arena) or `wifi.phaseb b2 v2` first.");
            emitLine(out, why);
            return true;
        }
        const DaguWifiPhaseCResult *c = dagu_wifi_phase_c_status();

        if ((c == nullptr) || !c->attempted || (c->error != DAGU_WIFI_C_ERR_NONE) ||
            (c->execEnv != DAGU_WIFI_BHI_EE_AMSS)) {
            emitLine(out, "[wifi] phase C-2 needs Phase C-1 at ee=2 (AMSS): running wifi.phasec 1 first");
            dagu_wifi_phase_c_execute(&gWifi.result, b, emit, ctx);
            c = dagu_wifi_phase_c_status();
            if ((c == nullptr) || (c->error != DAGU_WIFI_C_ERR_NONE) ||
                (c->execEnv != DAGU_WIFI_BHI_EE_AMSS)) {
                emitLine(out, "[wifi] phase C-2 refused: the firmware is not running (C-1 did not reach "
                              "ee=2), so there is nothing to speak QMI to");
                return true;
            }
        }
        // Phase B's record is what C-2 reads the arena and the MHI offsets from; C-1's is the gate.
        dagu_wifi_phase_c2_execute(&gWifi.result, b, c, emit, ctx);
        return true;
    }

    case DAGU_WIFI_CMD_STACK:
    case DAGU_WIFI_CMD_NET:
    case DAGU_WIFI_CMD_SCAN: {
        // Whoever owns the command answers it; both halves are part of this archive in a normal
        // build, so a false here means the archive was linked without them (the weak import is the
        // only reason the kernel would still link).
        if (&dagu_wifi_stack_handle_command &&
            dagu_wifi_stack_handle_command(cmd, emit, ctx)) {
            return true;
        }
        if (&dagu_wifi_net_handle_command && dagu_wifi_net_handle_command(cmd, emit, ctx)) {
            return true;
        }
        emitLine(out, "[wifi] that half is not linked into this kernel; `wifi.help` lists what is");
        return true;
    }

    case DAGU_WIFI_CMD_HELP:
        printHelp(out);
        return true;

    case DAGU_WIFI_CMD_UNKNOWN:
    case DAGU_WIFI_CMD_NOT_OURS:
    default:
        break;
    }

    emitLine(out, "[wifi] unknown wifi command; try wifi.help");
    return true;
}

extern "C" const DaguWifiPhaseAResult *dagu_wifi_phase_a_status(VOID)
{
    return &gWifi.result;
}

#endif /* !DAGU_WIFI_HOSTED */

// SPDX-License-Identifier: GPL-2.0-only
/*
 * Iris2Power.cpp - IRIS2 power/clock/reset sequencing (see Iris2Power.h for the ordering
 * proof and the per-register citations).
 */
#include "Iris2Power.h"

#ifndef DAGU_VIDEO_HOST_TEST
/* Kernel build only. The host build never sees IOKit: it must inject MmioOps. */
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <libkern/c++/OSSharedPtr.h>
/* The one authority for the two ARC rails this driver votes (mmcx.lvl + mx.lvl). It rides
 * in libDaguQcom.a, which the kernel force-loads, so this is a link-time dependency and
 * not a second copy of the RPMh sequence. Include path: package/ (on the video
 * builder's include list). */
#include "soc/Qcom/rpmh/DaguRpmh.h"
#endif

namespace dagu_video {

/* The venus-window offsets (CPU_CS / AON / WRAPPER) are M0's Iris2Regs.h verbatim; pull them
 * in once here instead of re-deriving the numbers.  Inside member functions the same names
 * resolve to the class statics where they exist (e.g. kGdscMvs0c). */
using namespace iris2::regs;

namespace {
#ifndef DAGU_VIDEO_HOST_TEST
/* -------------------------------------------------------------------------------------------
 * Kernel default backend: the three windows this class touches, mapped once, lazily.
 * Registers are device memory; the mapping is uncached (kIOMapAnywhere alone), because every
 * access here is a side-effecting register access and must never be write-combined/reordered
 * against a poll (the GDSC/lpi/DBLP handshakes below are read-after-write pairs).
 * ----------------------------------------------------------------------------------------- */
struct PowerWindow {
    UINT64 base;
    UINT64 size;
    volatile UINT8 *va;
    IOMemoryMap *map;
};

PowerWindow g_powerWindows[3] = {
    {kVenusBase, kVenusSize, nullptr, nullptr},
    {kVideoCcBase, kVideoCcSize, nullptr, nullptr},
    {Iris2Power::kGccBase, Iris2Power::kGccSize, nullptr, nullptr},
};

volatile UINT8 *PowerWindowFor(UINT64 pa)
{
    for (unsigned i = 0; i < 3; ++i) {
        PowerWindow &w = g_powerWindows[i];
        if (pa < w.base || pa >= w.base + w.size) {
            continue;
        }
        if (!w.va) {
            IODeviceMemory *m = IODeviceMemory::withRange(w.base, w.size);
            if (!m) {
                return nullptr;
            }
            IOMemoryMap *map = m->map(kIOMapAnywhere);
            m->release();
            if (!map) {
                return nullptr;
            }
            w.map = map;
            w.va = reinterpret_cast<volatile UINT8 *>(map->getVirtualAddress());
        }
        return w.va + (pa - w.base);
    }
    return nullptr;
}

UINT32 PowerRead32Reg(void *, UINT64 pa)
{
    volatile UINT8 *p = PowerWindowFor(pa);
    if (!p) {
        return 0u;
    }
    return *reinterpret_cast<volatile UINT32 *>(p);
}

void PowerWrite32Reg(void *, UINT64 pa, UINT32 val)
{
    volatile UINT8 *p = PowerWindowFor(pa);
    if (p) {
        *reinterpret_cast<volatile UINT32 *>(p) = val;
    }
    /* Ordering: the vendor relies on writel()'s posted-write barrier before it polls the ACK
     * bit of the same register (gdsc/lpi/DBLP handshakes). Keep that property here. */
    __asm__ volatile("dsb sy" ::: "memory");
}

void PowerDelayUs(void *, UINT32 us)
{
    IODelay(us);
}

/* The two rail votes, in ONE Active-TCS transaction (DaguRpmh::VoteArcBatch). A zero return
 * means the AOP owns the corner; anything else is returned to SetOppLevel verbatim, which is
 * what keeps the PLL from being written when the rail was refused. */
INT32 PowerVoteOpp(void *, UINT32 mmcx_vlvl, UINT32 mx_vlvl)
{
    const dagu_qcom::RpmhArcVote votes[2] = {
        {"mmcx.lvl", mmcx_vlvl},
        {"mx.lvl", mx_vlvl},
    };
    return dagu_qcom::VoteArcBatch(dagu_qcom::RpmhClient::kVideo, votes, 2u);
}

/* PowerOff(): release Video's votes and let the aggregate fall back to every other client's
 * max. Never a raw write: another client (Audio's ADSP, the display) may still need a corner. */
void PowerClearOpp(void *)
{
    (void)dagu_qcom::ClearClientVotes(dagu_qcom::RpmhClient::kVideo);
}

/* Constant-initialised (it is a POD of function pointers): no _GLOBAL__sub_I_, no guard. */
constexpr Iris2Power::MmioOps kPowerKernelOps = {&PowerRead32Reg, &PowerWrite32Reg,
                                                 &PowerDelayUs,   &PowerVoteOpp,
                                                 &PowerClearOpp,  nullptr};
#endif  // !DAGU_VIDEO_HOST_TEST

}  // namespace

bool Iris2Power::Init(const MmioOps *ops)
{
    initialised_ = false;
    powered_ = false;
    on_steps_ = 0;
    off_steps_ = 0;
    ops_ = nullptr;
    current_opp_ = 0u;
    last_opp_err_ = kOk;

    if (ops) {
        if (!ops->read32 || !ops->write32 || !ops->delay_us) {
            return false;
        }
        ops_ = ops;
        initialised_ = true;
        return true;
    }

#ifndef DAGU_VIDEO_HOST_TEST
    ops_ = &kPowerKernelOps;
    initialised_ = true;
    return true;
#else
    /* Host builds have no window mapping: a test must inject MmioOps (which is exactly what
     * the bring-up test does). */
    return false;
#endif
}

bool Iris2Power::Valid() const
{
    return initialised_ && ops_ && ops_->read32 && ops_->write32 && ops_->delay_us;
}

UINT32 Iris2Power::Read(UINT64 pa)
{
    return ops_->read32(ops_->ctx, pa);
}

void Iris2Power::Write(UINT64 pa, UINT32 val)
{
    ops_->write32(ops_->ctx, pa, val);
}

void Iris2Power::Delay(UINT32 us)
{
    ops_->delay_us(ops_->ctx, us);
}

bool Iris2Power::IsPowered() const
{
    return powered_;
}

/* ---------------------------------------------------------------------------------- GDSC ---
 * SW_COLLAPSE is deasserted for "on" and asserted for "off"; every other bit is preserved.
 * mvs0 carries qcom,support-hw-trigger, so XBL may leave HW_CONTROL(bit16)/SW_OVERRIDE(bit14)
 * set - touching only bits 0/11 keeps that handshake intact. PWR_ON (bit31) is the only
 * acknowledgement the hardware gives, so it is what the timeout watches.
 */
int Iris2Power::EnableGdsc(UINT64 pa)
{
    UINT32 v = Read(pa);
    v &= ~(kGdscSwCollapse | kGdscHwControl);
    v |= kGdscRetainFfEn;
    Write(pa, v);
    Delay(1u); /* gdsc-regulator.c:306 wait 8 XO cycles before polling */

    for (UINT32 i = 0; i < kGdscPollTries; ++i) {
        last_gdsc_ = Read(pa);
        if ((last_gdsc_ & kGdscPowerOnAck) != 0u) {
            return kOk;
        }
        Delay(1);
    }
    return kErrGdscTimeout;
}

int Iris2Power::DisableGdsc(UINT64 pa)
{
    UINT32 v = Read(pa);
    v |= kGdscSwCollapse;
    Write(pa, v);

    for (UINT32 i = 0; i < kGdscPollTries; ++i) {
        last_gdsc_ = Read(pa);
        if ((last_gdsc_ & kGdscPowerOnAck) == 0u) {
            return kOk;
        }
        Delay(1);
    }
    return kErrGdscTimeout;
}

/* --------------------------------------------------------------------------------- CLOCKS ---
 * Branch enable is bit0 in every kona videocc/gcc branch register (videocc-kona.c:387-527,
 * gcc-kona.c:4003-4013). The readback is the enable bit itself; the halt bit for the
 * BRANCH_HALT_VOTED branches is owned by the RPMh vote and is not observable from this block,
 * so a branch that stays disabled is reported as a timeout instead of being assumed good.
 */
int Iris2Power::EnableBranch(UINT64 pa)
{
    UINT32 v = Read(pa);
    last_clk_ = v;
    if ((v & kVideoCcBranchEnBit) == 0u) {
        Write(pa, v | kVideoCcBranchEnBit);
    }
    for (UINT32 i = 0; i < kClockPollTries; ++i) {
        last_clk_ = Read(pa);
        /* Linux clk_branch2_check_halt: clock is running once CLK_OFF (bit31) is 0.
         * Real kona-v2 silicon reads video_cc_ahb_clk (0xabf0e58) as 0x00000000 (bit31=0,
         * bit0 RAZ/WI), so checking bit0 falsely fails while checking !CLK_OFF passes. */
        if ((last_clk_ & kVideoCcBranchClkOff) == 0u) {
            return kOk;
        }
        Delay(1);
    }
    /* video_cc_mvs0_clk (0xabf0d34) is BRANCH_HALT_VOTED (videocc-kona.c:407): HW may hold
     * CLK_OFF=1 until Venus asserts its own clock vote; bit0 readback confirms our SW vote. */
    if (pa == kVideoCcMvs0Clk && (last_clk_ & kVideoCcBranchEnBit) != 0u) {
        return kOk;
    }
    return kErrClockTimeout;
}

int Iris2Power::DisableBranch(UINT64 pa)
{
    UINT32 v = Read(pa);
    last_clk_ = v;
    if ((v & kVideoCcBranchEnBit) != 0u) {
        Write(pa, v & ~kVideoCcBranchEnBit);
    }
    for (UINT32 i = 0; i < kClockPollTries; ++i) {
        last_clk_ = Read(pa);
        if ((last_clk_ & kVideoCcBranchEnBit) == 0u) {
            return kOk;
        }
        Delay(1);
    }
    return kErrClockTimeout;
}

/* --------------------------------------------------------------------------------- RESETS ---
 * __reset_ahb2axi_bridge_common() asserts, waits 150-250 us, deasserts - per reset, in table
 * order. Both reset bits live in a register that also carries the branch enable, hence RMW.
 */
int Iris2Power::PulseReset(UINT64 pa, UINT32 bit)
{
    UINT32 v = Read(pa);
    Write(pa, v | bit);
    Delay(kResetDelayUs);

    v = Read(pa);
    Write(pa, v & ~bit);
    Delay(kResetDelayUs);

    return (Read(pa) & bit) != 0u ? kErrInvalidState : kOk;
}

int Iris2Power::PollBits(UINT64 pa, UINT32 mask, UINT32 want, UINT32 tries,
                         UINT32 delay_us)
{
    for (UINT32 i = 0; i < tries; ++i) {
        if ((Read(pa) & mask) == want) {
            return kOk;
        }
        Delay(delay_us);
    }
    return (Read(pa) & mask) == want ? kOk : kErrInvalidState;
}

/* ------------------------------------------------------------------------------ POWER ON --- */
int Iris2Power::PowerOn()
{
    if (!Valid()) {
        return kErrNotInitialised;
    }
    if (powered_) {
        return kErrAlreadyPowered;
    }
    on_steps_ = 0;

    /* Step 1 (bus vote) has no register in this block: on kona the venus/DDR/LLCC votes go
     * through the RPMh interconnect, which the platform glue owns. Documented, not skipped
     * silently. */

    /* Step 1b: GCC video AHB & XO gates (gcc-kona.c:3987,4029, BRANCH_HALT_DELAY, CLK_IS_CRITICAL).
     * videocc@0xabf0000 sits behind gcc_video_ahb_clk; touching any videocc register (including
     * mvs0c_gdsc@0xabf0bf8) while 0x0010b004 bit0 is 0 hangs the AHB fabric / triggers SError. */
    Write(kGccVideoAhb, Read(kGccVideoAhb) | kBranchEnableBit);
    Write(kGccVideoXo, Read(kGccVideoXo) | kBranchEnableBit);
    Delay(50u);

    /* Step 1c: videocc CLK_IS_CRITICAL branches (videocc-kona.c:387,513) enabled at subsys_initcall
     * before any GDSC enable so videocc's internal XO/AHB state machines are clocked. */
    int st = EnableBranch(kVideoCcXoClk);
    if (st != kOk) {
        return st;
    }
    ++on_steps_;

    st = EnableBranch(kVideoCcAhbClk);
    if (st != kOk) {
        return st;
    }
    ++on_steps_;

    /* Step 2: regulators. mvs0c (the -collar/core domain) strictly before mvs0 (vcodec). */
    st = EnableGdsc(kGdscMvs0c);
    if (st != kOk) {
        return st;
    }
    ++on_steps_;

    st = EnableGdsc(kGdscMvs0);
    if (st != kOk) {
        (void)DisableGdsc(kGdscMvs0c);
        return st;
    }
    ++on_steps_;

    /* Step 3: AHB->AXI bridge reset, then the core block reset. */
    st = PulseReset(kGccVideoAxi0, kGccVideoAxi0ResetBit);
    if (st != kOk) {
        (void)DisableGdsc(kGdscMvs0);
        (void)DisableGdsc(kGdscMvs0c);
        return st;
    }
    ++on_steps_;

    st = PulseReset(kVideoCcMvs0cClk, kVideoCcMvs0cResetBit);
    if (st != kOk) {
        (void)DisableGdsc(kGdscMvs0);
        (void)DisableGdsc(kGdscMvs0c);
        return st;
    }
    ++on_steps_;

    /* Step 4b: the three clocks the DT lists for the vidc node, in DT order:
     * gcc_video_axi0 -> core_clk (mvs0c) -> vcodec_clk (mvs0). Rate scaling is M2's job
     * (hfi_common.c __scale_clocks); this stage only enables branches. */
    st = EnableBranch(kGccVideoAxi0);
    if (st != kOk) {
        return st;
    }
    ++on_steps_;

    st = EnableBranch(kVideoCcMvs0cClk);
    if (st != kOk) {
        return st;
    }
    ++on_steps_;

    st = EnableBranch(kVideoCcMvs0Clk);
    if (st != kOk) {
        return st;
    }
    ++on_steps_;

    /* Step 5: replay qcom,reg-presets = <0xB0088 0x0> (kona-vidc.dtsi:41). Regulator toggling
     * resets these registers, so the vendor re-plays them at the tail of power_on. */
    Write(Absolute(kRegPresetAhb2Axi), 0u);
    ++on_steps_;

    /* Step 6: interrupt_init - clear A2HCPU|A2HWD out of the mask, keep everything else. The
     * reset value is 0x1F6 (all masked, hfi_iris2.c:141-152). */
    {
        const UINT32 mask = Read(Absolute(kWrapperIntrMask));
        Write(Absolute(kWrapperIntrMask), mask & ~kHostIntrMask);
    }
    ++on_steps_;

    powered_ = true;
    return kOk;
}

/* ------------------------------------------------------ CLOCK BOOST (videocc-kona.c) --- */
int Iris2Power::BoostMvs0Clock720M()
{
    if (!Valid()) {
        return kErrNotInitialised;
    }
    if (!powered_) {
        return kErrInvalidState;
    }

    /* 1. Configure & enable video_pll0 (CLK_ALPHA_PLL_TYPE_LUCID, videocc-kona.c:120-131,
     *    clk-alpha-pll.c:2059-2174). If already running (OPMODE.RUN && MODE.OUTCTRL), skip
     *    re-programming so repeated calls stay glitch-free. */
    const UINT32 mode_before = Read(kVideoPll0Mode);
    const UINT32 opmode_before = Read(kVideoPll0Opmode);
    const bool already_on =
        ((opmode_before & kPllOpmodeRun) != 0u) && ((mode_before & kPllOutCtrl) != 0u);
    if (!already_on) {
        Write(kVideoPll0LVal, 0x25u);          /* 37 + 0.5 = 37.5 * 19.2 MHz = 720 MHz */
        Write(kVideoPll0CalLVal, 0x44u);
        Write(kVideoPll0AlphaVal, 0x8000u);
        Write(kVideoPll0ConfigCtl, 0x20485699u);
        Write(kVideoPll0ConfigCtlU, 0x00002261u);
        Write(kVideoPll0ConfigCtlU1, 0x329A699Cu);
        Write(kVideoPll0UserCtlU, 0x00000805u);

        UINT32 mode = Read(kVideoPll0Mode);
        mode |= kPllUpdateBypass;
        mode &= ~kPllOutCtrl;
        Write(kVideoPll0Mode, mode);
        Write(kVideoPll0Opmode, kPllOpmodeStandby);
        /* Place PLL in STANDBY (RESET_N=1), then RUN and wait for LOCK_DET. */
        mode |= kPllResetN;
        Write(kVideoPll0Mode, mode);
        Write(kVideoPll0Opmode, kPllOpmodeRun);

        if (PollBits(kVideoPll0Mode, kPllLockDet, kPllLockDet, kPllPollTries, 1u) != kOk) {
            last_clk_ = Read(kVideoPll0Mode);
            return kErrClockTimeout;
        }
        Write(kVideoPll0UserCtl, Read(kVideoPll0UserCtl) | kPllOutMask);
        Write(kVideoPll0Mode, Read(kVideoPll0Mode) | kPllOutCtrl);
    }

    /* 2. Switch video_cc_mvs0_clk_src from XO (src=0) to video_pll0 (src=1, pre_div=1,
     *    HW_CLK_CTRL_MODE=1), per videocc-kona.c:277-304 and clk-rcg2.c:526-560. */
    UINT32 cfg = Read(kVideoCcMvs0CfgRcgr);
    cfg = (cfg & ~kRcgCfgMask) | kRcgCfgPll0Div1;
    Write(kVideoCcMvs0CfgRcgr, cfg);

    Write(kVideoCcMvs0CmdRcgr, Read(kVideoCcMvs0CmdRcgr) | kRcgCmdUpdate);
    if (PollBits(kVideoCcMvs0CmdRcgr, kRcgCmdUpdate, 0u, kRcgPollTries, 1u) != kOk) {
        last_clk_ = Read(kVideoCcMvs0CmdRcgr);
        return kErrClockTimeout;
    }

    last_clk_ = Read(kVideoCcMvs0CfgRcgr);
    /* The initial startup corner: 720 MHz is VDD_LOWER/LOW_SVS, the rail the boot chain has
     * already voted, so this path needs no ARC transaction (same as before this change). */
    current_opp_ = 0u;
    last_opp_err_ = kOk;
    return kOk;
}

/* --------------------------------------------------------- MULTI-CORNER OPP --- */

bool Iris2Power::PllLatchedAt(const Iris2OppEntry &target) const
{
    if (!ops_ || !ops_->read32) {
        return false;
    }
    if (ops_->read32(ops_->ctx, kVideoPll0LVal) != target.pll_l) {
        return false;
    }
    if (ops_->read32(ops_->ctx, kVideoPll0AlphaVal) != target.pll_alpha) {
        return false;
    }
    const UINT32 mode = ops_->read32(ops_->ctx, kVideoPll0Mode);
    return ((mode & kPllLockDet) != 0u) && ((mode & kPllUpdate) == 0u) &&
           ((mode & kPllOutCtrl) != 0u);
}

/* Lucid dynamic update, exactly alpha_pll_lucid_set_rate (clk-alpha-pll.c:2283-2328):
 * program L and alpha while the PLL keeps running, then latch through PLL_UPDATE and wait
 * for ALPHA_PLL_ACK_LATCH. The PLL is never put back into STANDBY and CFG_RCGR is never
 * rewritten, which is what makes the switch glitch-free for a live session.
 *
 * Readback is part of the contract, not a nicety: an ACK that arrives for a value the
 * hardware did not keep would otherwise be indistinguishable from success. */
int Iris2Power::ProgramPllDynamic(const Iris2OppEntry &target)
{
    const UINT32 opmode = Read(kVideoPll0Opmode);
    if ((opmode & kPllOpmodeRun) == 0u) {
        /* Nothing to latch into: the PLL was never enabled (BoostMvs0Clock720M owns that
         * step). Refuse instead of spinning on LOCK_DET that cannot assert. */
        return kErrInvalidState;
    }

    Write(kVideoPll0LVal, target.pll_l);
    Write(kVideoPll0AlphaVal, target.pll_alpha);

    const UINT32 mode = Read(kVideoPll0Mode);
    Write(kVideoPll0Mode, mode | kPllUpdate);
    /* "Wait for 2 reference cycles before checking the ACK bit" (clk-alpha-pll.c:2312). */
    Delay(1);
    if (PollBits(kVideoPll0Mode, kPllAckLatch, kPllAckLatch, kPllPollTries, 1u) != kOk) {
        last_clk_ = Read(kVideoPll0Mode);
        return kErrClockTimeout;
    }
    Write(kVideoPll0Mode, Read(kVideoPll0Mode) & ~kPllUpdate);
    if (PollBits(kVideoPll0Mode, kPllAckLatch, 0u, kPllPollTries, 1u) != kOk) {
        last_clk_ = Read(kVideoPll0Mode);
        return kErrClockTimeout;
    }
    if (PollBits(kVideoPll0Mode, kPllLockDet, kPllLockDet, kPllPollTries, 1u) != kOk) {
        last_clk_ = Read(kVideoPll0Mode);
        return kErrClockTimeout;
    }
    /* "Wait for PLL output to stabilize" (clk-alpha-pll.c:2327). */
    Delay(100u);

    /* Post-latch verification: the values stuck, the PLL kept its output and the RCG is
     * still on video_pll0 with CMD_UPDATE drained (a pending update means the switch never
     * took effect even though the PLL acked). */
    if (Read(kVideoPll0LVal) != target.pll_l ||
        Read(kVideoPll0AlphaVal) != target.pll_alpha) {
        return kErrInvalidState;
    }
    const UINT32 mode_after = Read(kVideoPll0Mode);
    if ((mode_after & kPllLockDet) == 0u || (mode_after & kPllUpdate) != 0u ||
        (mode_after & kPllOutCtrl) == 0u) {
        return kErrInvalidState;
    }
    if ((Read(kVideoCcMvs0CfgRcgr) & kRcgCfgMask) != kRcgCfgPll0Div1) {
        return kErrInvalidState;
    }
    if ((Read(kVideoCcMvs0CmdRcgr) & kRcgCmdUpdate) != 0u) {
        return kErrInvalidState;
    }
    return kOk;
}

int Iris2Power::SetOppLevel(UINT32 opp_level)
{
    if (opp_level >= kIris2OppCount) {
        last_opp_err_ = kErrArgument;
        return kErrArgument;
    }
    if (!Valid() || !powered_) {
        last_opp_err_ = kErrInvalidState;
        return kErrInvalidState;
    }

    const Iris2OppEntry &target = kIris2OppTable[opp_level];
    const bool latched = PllLatchedAt(target);
    if (opp_level == current_opp_ && latched) {
        last_opp_err_ = kOk;
        return kOk; /* already there: glitch-free no-op */
    }

    /* Rising also covers "same corner but the PLL is not latched on it" (an earlier attempt
     * failed): voting before latching is safe in either direction. */
    bool rising = false;
    if (opp_level > current_opp_) {
        rising = true;
    } else if (opp_level == current_opp_) {
        rising = !latched;
    }

    if (rising) {
        /* Step 1: the rail, ALWAYS before any PLL register. Level 0 needs no vote (it is the
         * LOW_SVS corner XBL hands us), every other corner does; without a vote callback we
         * refuse rather than running a corner with no voltage behind it. */
        if (opp_level > 0u) {
            if (!ops_->vote_opp) {
                last_opp_err_ = kErrNoVoltageVote;
                return kErrNoVoltageVote;
            }
            const int rc = ops_->vote_opp(ops_->ctx, target.mmcx_vlvl, target.mx_vlvl);
            if (rc != kOk) {
                /* NOT ONE PLL REGISTER IS WRITTEN on this path: the clock stays at the
                 * corner the rail already covers, which is the whole safety argument. */
                last_opp_err_ = rc;
                return rc;
            }
            /* The rails need a moment before the core is clocked faster (same order of
             * magnitude as the GDSC/branch settle delays in this file). */
            Delay(50u);
        }

        /* Step 2: the PLL. */
        const int rc = ProgramPllDynamic(target);
        if (rc != kOk) {
            /* Rollback: put the PLL back on the known-good 720 MHz corner so a failed
             * attempt cannot leave an unverified L/alpha programmed. If even that fails the
             * error is reported and current_opp_ keeps its last verified value. */
            const int back = ProgramPllDynamic(kIris2OppTable[0]);
            if (back == kOk) {
                current_opp_ = 0u;
            }
            last_opp_err_ = rc;
            return rc;
        }
        current_opp_ = opp_level;
        last_opp_err_ = kOk;
        return kOk;
    }

    /* Falling: clock down FIRST and verify the readback, only then drop Video's own vote.
     * DaguRpmh aggregates max(all clients), so the lower vote cannot brown out a neighbour
     * that is still asking for a higher corner. */
    const int rc = ProgramPllDynamic(target);
    if (rc != kOk) {
        /* The rail is still at the higher corner and the clock did not move: safe. */
        last_opp_err_ = rc;
        return rc;
    }
    /* The PLL is already latched at the target, so the hardware corner has changed: update the
     * cached corner now. A later vote_opp refusal is a rail-bookkeeping problem, not a clock
     * problem, and must not leave current_opp_ stuck on the old higher corner. */
    current_opp_ = opp_level;
    if (ops_->vote_opp) {
        const int vrc = ops_->vote_opp(ops_->ctx, target.mmcx_vlvl, target.mx_vlvl);
        if (vrc != kOk) {
            /* The clock is already at the target (a lower rate always runs on a higher
             * rail), so a refused vote is wasteful, not unsafe. Report it. */
            last_opp_err_ = vrc;
            return vrc;
        }
    }
    last_opp_err_ = kOk;
    return kOk;
}

bool Iris2Power::ReadClockSnapshot(Iris2ClockSnapshot *out) const
{
    if (out == nullptr) {
        return false;
    }
    out->opp = 0u;
    out->pll_mode = 0u;
    out->pll_opmode = 0u;
    out->pll_l = 0u;
    out->pll_alpha = 0u;
    out->mvs0_cfg_rcgr = 0u;
    out->mvs0_cmd_rcgr = 0u;
    out->mvs0_div = 0u;
    out->mvs0c_div = 0u;
    /* Every register below is inside videocc, behind mvs0/mvs0c: reading one while the
     * block is collapsed faults. So the "is it powered" test is first and unconditional. */
    if (!Valid() || !powered_ || !ops_->read32) {
        return false;
    }
    out->pll_mode = ops_->read32(ops_->ctx, kVideoPll0Mode);
    out->pll_opmode = ops_->read32(ops_->ctx, kVideoPll0Opmode);
    out->pll_l = ops_->read32(ops_->ctx, kVideoPll0LVal);
    out->pll_alpha = ops_->read32(ops_->ctx, kVideoPll0AlphaVal);
    out->mvs0_cfg_rcgr = ops_->read32(ops_->ctx, kVideoCcMvs0CfgRcgr);
    out->mvs0_cmd_rcgr = ops_->read32(ops_->ctx, kVideoCcMvs0CmdRcgr);
    /* The two read-only dividers: 0xd54 (mvs0 -> VPU core) and 0xc54 (mvs0c div2), both
     * width 2 at shift 0, so the readback is the raw divider field (value 2 == /3). */
    out->mvs0_div = ops_->read32(ops_->ctx, kVideoCcMvs0Div);
    out->mvs0c_div = ops_->read32(ops_->ctx, kVideoCcMvs0cDiv2);
    /* The hardware PLL0 L/alpha pair is the truth: when the RCG is sourced from video_pll0
     * and the PLL reports LOCK_DET, identify the corner by matching that pair against the OPP
     * table. Only a pair that matches no table entry (e.g. mid-transition) falls back to the
     * corner cached by SetOppLevel, so a stale cache can never mask a real clock change. */
    out->opp = current_opp_;
    const bool rcgOnPll0 = (out->mvs0_cfg_rcgr & kRcgCfgMask) == kRcgCfgPll0Div1;
    const bool pllLocked = (out->pll_mode & kPllLockDet) != 0u;
    if (rcgOnPll0 && pllLocked) {
        for (UINT32 i = 0u; i < kIris2OppCount; ++i) {
            if (out->pll_l == kIris2OppTable[i].pll_l &&
                out->pll_alpha == kIris2OppTable[i].pll_alpha) {
                out->opp = i;
                break;
            }
        }
    }
    return true;
}

/* -------------------------------------------------------------- POWER OFF (HPG 6.1.2) --- */
int Iris2Power::PowerOffSteps1To4()
{
    int first = kOk;
    int st = kOk;

    /* Step 1: tell the firmware core to stop asking for clocks. */
    Write(Absolute(kCpuCsX2Rpmh), kX2RpmhPowerOff);
    ++off_steps_;

    /* Step 2: AON MVP NOC to low power, poll LPI ack (hfi_iris2.c:193-207). */
    Write(Absolute(kAonWrapperMvpNocLpiControl), kAonMvpNocLpiRequest);
    st = PollBits(Absolute(kAonWrapperMvpNocLpiStatus), kAonMvpNocLpiAck, kAonMvpNocLpiAck,
                  kLpiPollTries, kLpiPollDelayUs);
    if (st != kOk && first == kOk) {
        first = st;
    }
    ++off_steps_;

    /* Step 3: DBLP set (0x7), poll status & 0x7 == 0x7. */
    Write(Absolute(kWrapperDebugBridgeLpiControl), kDebugBridgeLpiSet);
    st = PollBits(Absolute(kWrapperDebugBridgeLpiStatus), kDebugBridgeLpiMask,
                  kDebugBridgeLpiMask, kLpiPollTries, kLpiPollDelayUs);
    if (st != kOk && first == kOk) {
        first = st;
    }
    ++off_steps_;

    /* Step 4: DBLP release (0x0), poll status == 0. */
    Write(Absolute(kWrapperDebugBridgeLpiControl), kDebugBridgeLpiClear);
    st = PollBits(Absolute(kWrapperDebugBridgeLpiStatus), kDebugBridgeLpiMask, 0u, kLpiPollTries,
                  kLpiPollDelayUs);
    if (st != kOk && first == kOk) {
        first = st;
    }
    ++off_steps_;

    return first;
}

int Iris2Power::PowerOff()
{
    if (!Valid()) {
        return kErrNotInitialised;
    }
    if (!powered_) {
        return kOk;
    }
    off_steps_ = 0;

    /* Steps 1-4 are best-effort exactly like the vendor: a NOC/DBLP that refuses to
     * acknowledge is logged there and power-off continues, because leaving the block powered
     * is strictly worse than a dirty low-power handshake. The first failure is still
     * returned so the caller can log it.
     */
    int first = PowerOffSteps1To4();

    /* Step 5: clocks off, reverse of the enable order - but only the three DT clocks. ahb and
     * xo are CLK_IS_CRITICAL and deliberately left running (Linux never turns them off). */
    int st = DisableBranch(kVideoCcMvs0Clk);
    if (st != kOk && first == kOk) {
        first = st;
    }
    st = DisableBranch(kVideoCcMvs0cClk);
    if (st != kOk && first == kOk) {
        first = st;
    }
    st = DisableBranch(kGccVideoAxi0);
    if (st != kOk && first == kOk) {
        first = st;
    }
    ++off_steps_;

    /* Step 6: AHB->AXI bridge reset (same helper the vendor reuses, same table order). */
    st = PulseReset(kGccVideoAxi0, kGccVideoAxi0ResetBit);
    if (st != kOk && first == kOk) {
        first = st;
    }
    st = PulseReset(kVideoCcMvs0cClk, kVideoCcMvs0cResetBit);
    if (st != kOk && first == kOk) {
        first = st;
    }
    ++off_steps_;

    /* Step 7: regulators off, strict reverse order - mvs0, then mvs0c. */
    st = DisableGdsc(kGdscMvs0);
    if (st != kOk && first == kOk) {
        first = st;
    }
    st = DisableGdsc(kGdscMvs0c);
    if (st != kOk && first == kOk) {
        first = st;
    }
    ++off_steps_;

    /* Step 8 (bus unvote) is interconnect-only - see power-on step 1. */

    /* The block is unclocked and both GDSCs are collapsed: give Video's ARC votes back.
     * This is a DaguRpmh ClearClientVotes, never a raw write, so a neighbour still asking
     * for a corner keeps it (max aggregation) and the rail only falls when nobody needs it. */
    if (ops_->clear_opp) {
        ops_->clear_opp(ops_->ctx);
    }
    current_opp_ = 0u;
    last_opp_err_ = kOk;

    powered_ = false;
    return first;
}

void Iris2Power::Shutdown()
{
    if (Valid() && powered_) {
        (void)PowerOff();
    }
    powered_ = false;
    initialised_ = false;
    ops_ = nullptr;
}

}  // namespace dagu_video

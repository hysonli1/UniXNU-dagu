// SPDX-License-Identifier: GPL-2.0-only
/*
 * Iris2Power.h - SM8250-AC ("kona", VPU_VERSION_IRIS2) video power/clock/reset sequence.
 *
 * The order below is not a preference; it is the vendor's own serialisation in
 * techpack/video/msm/vidc/hfi_common.c:4298 (__venus_power_on) and
 * hfi_iris2.c:176 (__power_off_iris2, "HPG 6.1.2"):
 *
 *   power on
 *     1. vote buses                     (interconnect; no register in this block)
 *     2. enable regulators              <- GDSC mvs0c FIRST, then mvs0
 *     3. reset ahb2axi bridge           <- gcc video_axi_reset, videocc video_core_reset
 *     4. prepare+enable clocks          <- gcc_video_axi0, core_clk, vcodec_clk
 *     5. re-play qcom,reg-presets       <- WRAPPER+0x88 = 0 (kona-vidc.dtsi:41)
 *     6. interrupt_init                 <- WRAPPER_INTR_MASK &= ~(A2HCPU|A2HWD)
 *
 *   power off (HPG 6.1.2, exactly this order)
 *     1. CPU_CS_X2RPMh = 0x3            (hfi_iris2.c:189)
 *     2. AON_WRAPPER_MVP_NOC_LPI_CONTROL = 1, poll LPI_STATUS bit0
 *     3. WRAPPER_DEBUG_BRIDGE_LPI_CONTROL = 7, poll STATUS & 7 == 7   ("DBLP Set")
 *     4. WRAPPER_DEBUG_BRIDGE_LPI_CONTROL = 0, poll STATUS == 0       ("DBLP release")
 *     5. disable clocks                 <- reverse order of enable
 *     6. reset ahb2axi bridge           (hfi_iris2.c:246-249)
 *     7. disable regulators             <- reverse: mvs0, then mvs0c
 *     8. unvote buses
 *
 * Getting the two GDSC domains backwards does not fail the power-on: it shows up later as
 * CTRL_STATUS.ERROR_STATUS == 0x4 ("invalid setting for UC_REGION"), which looks like a queue
 * bug but is a collapsed core domain (ARCHITECTURE.md section 2.2).
 *
 * Encodings below are per-register facts from the read-only sources named in each comment.
 * Header is freestanding C++17: <stdint.h> only, no static constructors.
 */
#ifndef UNIXNU_VIDEO_IRIS2POWER_H
#define UNIXNU_VIDEO_IRIS2POWER_H

#include "types.h"

#include "Iris2Regs.h"

namespace dagu_video {

/* ---------------------------------------------------------------- OPP table ---
 * The four legal corners of video_cc_mvs0_clk_src, straight out of Linux's videocc-kona.c
 * (ftbl_video_cc_mvs0_clk_src at :277-284, video_pll0_config at :135-155) and the two ARC
 * rails the vidc OPP entries vote (dt-bindings/regulator/qcom,rpmh-regulator-levels.h:
 * LOW_SVS 64, SVS 128, SVS_L1 192, NOM 256).
 *
 *   rcg_mhz  - video_cc_mvs0_clk_src, i.e. video_pll0 / 1
 *   vpu_mhz  - what the core receives through video_cc_mvs0_div_clk_src, whose register
 *              (videocc-kona.c:203-213, .reg = 0xd54, width 2) is read-only and holds the
 *              div value 2 => /3 (clk-divider.c:_get_div is val + 1)
 *   pll_l/pll_alpha - the Lucid PLL0 L/alpha pair (rate = (L + alpha/2^16) * 19.2 MHz)
 *
 * Defined here rather than in the .cpp on purpose: it is a constant-initialised inline
 * variable (no static constructor, no guard), so any TU that prints a corner name -- the
 * console half, a host test that #includes only Iris2Device.cpp -- never has to link
 * Iris2Power.cpp for it. The class below is still only linked in the kernel transport. */
struct Iris2OppEntry {
    UINT32 level;
    const char *name;
    UINT32 rcg_mhz;
    UINT32 vpu_mhz;
    UINT32 pll_l;
    UINT32 pll_alpha;
    UINT32 mmcx_vlvl;
    UINT32 mx_vlvl;
};

constexpr UINT32 kIris2OppCount = 4u;

inline constexpr Iris2OppEntry kIris2OppTable[kIris2OppCount] = {
    {0u, "LOW_SVS", 720u, 240u, 0x25u, 0x8000u, 64u, 128u},
    {1u, "SVS", 1014u, 338u, 0x34u, 0xD000u, 128u, 128u},
    {2u, "SVS_L1", 1098u, 366u, 0x39u, 0x3000u, 192u, 192u},
    {3u, "NOM", 1332u, 444u, 0x45u, 0x6000u, 256u, 192u},
};

class Iris2Power {
public:
    /* Register access is injected so the whole class is host-testable and so the kernel
     * platform glue owns the IODeviceMemory mapping policy.
     *   read32/write32 - absolute physical address (not window-relative)
     *   delay_us       - busy-wait microseconds; never sleeps on a lock */
    struct MmioOps {
        UINT32 (*read32)(void *ctx, UINT64 pa);
        void (*write32)(void *ctx, UINT64 pa, UINT32 val);
        void (*delay_us)(void *ctx, UINT32 us);
        /* Optional rail-vote hooks. The kernel backend wires these to
         * dagu_qcom::VoteArcBatch(RpmhClient::kVideo, ...) / ClearClientVotes(kVideo);
         * a host test injects its own. They are OPTIONAL on purpose: with vote_opp ==
         * nullptr SetOppLevel(0) still works (720 MHz needs no vote) while every higher
         * corner is REFUSED -- this driver never clocks up without the rail voted. */
        INT32 (*vote_opp)(void *ctx, UINT32 mmcx_vlvl, UINT32 mx_vlvl);
        void (*clear_opp)(void *ctx);
        void *ctx;
    };

    enum Status : INT32 {
        kOk                = 0,
        kErrArgument       = -1,  /* null function table / null callback */
        kErrNotInitialised = -2,
        kErrAlreadyPowered = -3,
        kErrGdscTimeout    = -4,  /* GDSCR.PWR_ON never followed SW_COLLAPSE */
        kErrClockTimeout   = -5,  /* branch enable never read back */
        kErrInvalidState   = -6,
        kErrNoVoltageVote  = -7   /* SetOppLevel(>0) with no rail-vote callback installed */
    };

    /* Read-only videocc snapshot printed by `video.opp`. opp is derived from the read-back
     * PLL0 L/alpha pair when the RCG is sourced from video_pll0 and LOCK_DET is set, falling
     * back to the corner this class last latched only when no table entry matches; the rest
     * are raw register values, so a /3 divider becomes a measured fact instead of an
     * inference. */
    struct Iris2ClockSnapshot {
        UINT32 opp;
        UINT32 pll_mode;
        UINT32 pll_opmode;
        UINT32 pll_l;
        UINT32 pll_alpha;
        UINT32 mvs0_cfg_rcgr;
        UINT32 mvs0_cmd_rcgr;
        UINT32 mvs0_div;
        UINT32 mvs0c_div;
    };

    /* ---------------------------------------------------------------- address map ---
     * kVenusBase / kVideoCcBase come from Iris2Regs.h (M0).  The rest is added here
     * because M0 covers the vidc window only. */
    static constexpr UINT64 kGccBase = 0x00100000ull;   /* kona.dtsi:2465 qcom,gcc@100000 */
    static constexpr UINT32 kGccSize = 0x001F0000u;     /* kona.dtsi:2467 */

    /* videocc@abf0000 GDSC power domains (kona.dtsi:2831 mvs0, :2849 mvs0c). */
    static constexpr UINT64 kGdscMvs0c = 0x0ABF0BF8ull; /* kona.dtsi:2851 */
    static constexpr UINT64 kGdscMvs0  = 0x0ABF0D18ull; /* kona.dtsi:2833 */

    /* gcc video_axi0: branch enable bit0, block reset bit2 (gcc-kona.c:4003-4013 and
     * gcc-kona.c:4312 GCC_VIDEO_AXI0_CLK_ARES = { 0xb024, 2 }). */
    static constexpr UINT64 kGccVideoAhb = kGccBase + 0x0B004ull;  /* gcc-kona.c:3987 CLK_IS_CRITICAL */
    static constexpr UINT64 kGccVideoXo  = kGccBase + 0x0B03Cull;  /* gcc-kona.c:4029 CLK_IS_CRITICAL */
    static constexpr UINT64 kGccVideoAxi0 = kGccBase + 0x0B024ull;
    static constexpr UINT32 kGccVideoAxi0ClkBit = 0x1u;
    static constexpr UINT32 kGccVideoAxi0ResetBit = 0x4u;

    /* videocc branches (videocc-kona.c:387-527) and the mvs0c block reset
     * (videocc-kona.c:558 VIDEO_CC_MVS0C_CLK_ARES = { 0xc34, 2 }). */
    static constexpr UINT64 kVideoCcMvs0cClk   = 0x0ABF0C34ull;
    static constexpr UINT64 kVideoCcMvs0Clk    = 0x0ABF0D34ull;
    static constexpr UINT64 kVideoCcAhbClk     = 0x0ABF0E58ull;
    static constexpr UINT64 kVideoCcXoClk      = 0x0ABF0EECull;
    static constexpr UINT32 kVideoCcBranchEnBit = 0x1u;
    static constexpr UINT32 kVideoCcBranchClkOff = 0x80000000u; /* BRANCH_CLK_OFF (clk-branch.c) */
    static constexpr UINT32 kVideoCcMvs0cResetBit = 0x4u;

    /* video_pll0 (CLK_ALPHA_PLL_TYPE_LUCID, videocc-kona.c:120-156, clk-alpha-pll.c:112-127)
     * and video_cc_mvs0_clk_src RCG (videocc-kona.c:277-304). Running at 720 MHz (L=0x25,
     * alpha=0x8000 => 37.5 * 19.2 MHz) is VDD_LOWER (LOW_SVS, the lowest MMCX corner) and
     * lifts both mvs0 (vcodec) and mvs0c (core) by 37.5x off 19.2 MHz XO. */
    static constexpr UINT64 kVideoPll0Base       = iris2::regs::kVideoCcBase + iris2::regs::kVideoPll0;
    static constexpr UINT64 kVideoPll0Mode       = kVideoPll0Base + 0x00ull;
    static constexpr UINT64 kVideoPll0LVal       = kVideoPll0Base + 0x04ull;
    static constexpr UINT64 kVideoPll0CalLVal    = kVideoPll0Base + 0x08ull;
    static constexpr UINT64 kVideoPll0UserCtl    = kVideoPll0Base + 0x0Cull;
    static constexpr UINT64 kVideoPll0UserCtlU   = kVideoPll0Base + 0x10ull;
    static constexpr UINT64 kVideoPll0ConfigCtl  = kVideoPll0Base + 0x18ull;
    static constexpr UINT64 kVideoPll0ConfigCtlU = kVideoPll0Base + 0x1Cull;
    static constexpr UINT64 kVideoPll0ConfigCtlU1 = kVideoPll0Base + 0x20ull;
    static constexpr UINT64 kVideoPll0Opmode     = kVideoPll0Base + 0x38ull;
    static constexpr UINT64 kVideoPll0AlphaVal   = kVideoPll0Base + 0x40ull;

    static constexpr UINT32 kPllOutCtrl          = 0x00000001u; /* BIT(0) */
    static constexpr UINT32 kPllResetN           = 0x00000004u; /* BIT(2) */
    static constexpr UINT32 kPllVoteFsmEna       = 0x00100000u; /* BIT(20) */
    /* clk-alpha-pll.c:31-38, verified line by line: PLL_UPDATE BIT(22),
     * PLL_UPDATE_BYPASS BIT(23), ALPHA_PLL_ACK_LATCH BIT(29), PLL_LOCK_DET BIT(31). */
    static constexpr UINT32 kPllUpdate           = 0x00400000u; /* BIT(22) */
    static constexpr UINT32 kPllUpdateBypass     = 0x00800000u; /* BIT(23) */
    static constexpr UINT32 kPllAckLatch         = 0x20000000u; /* BIT(29) */
    static constexpr UINT32 kPllLockDet          = 0x80000000u; /* BIT(31) */
    static constexpr UINT32 kPllOpmodeStandby    = 0x0u;
    static constexpr UINT32 kPllOpmodeRun        = 0x1u;
    static constexpr UINT32 kPllOutMask          = 0x7u;

    static constexpr UINT64 kVideoCcMvs0CmdRcgr  = iris2::regs::kVideoCcBase + iris2::regs::kMvs0CmdRcgr;
    static constexpr UINT64 kVideoCcMvs0CfgRcgr  = kVideoCcMvs0CmdRcgr + 0x04ull;
    static constexpr UINT64 kVideoCcMvs0Div      = iris2::regs::kVideoCcBase + iris2::regs::kMvs0Div;
    static constexpr UINT64 kVideoCcMvs0cDiv2    = iris2::regs::kVideoCcBase + iris2::regs::kMvs0cDiv2;
    static constexpr UINT32 kRcgCmdUpdate        = 0x00000001u; /* BIT(0) */
    /* mask = hid_div(5b) | src_sel(3b @8) | mode(2b @12) | HW_CLK_CTRL_MODE(bit20). */
    static constexpr UINT32 kRcgCfgMask          = 0x0010371Fu;
    /* F(720000000, P_VIDEO_PLL0_OUT_MAIN=1, h=1 -> pre_div=1, 0, 0) | HW_CLK_CTRL_MODE. */
    static constexpr UINT32 kRcgCfgPll0Div1      = 0x00100101u;
    static constexpr UINT32 kPllPollTries        = 1000u;
    static constexpr UINT32 kRcgPollTries        = 500u;

    /* GDSCR bit layout (drivers/clk/qcom/gdsc.c).  Only three bits are touched; every other
     * bit (including HW_CONTROL, which XBL sets on the qcom,support-hw-trigger mvs0 domain)
     * is preserved by the read-modify-write. */
    static constexpr UINT32 kGdscSwCollapse   = 0x00000001u; /* 1 = domain off */
    static constexpr UINT32 kGdscHwControl    = 0x00000002u; /* bit1 HW_CONTROL (gdsc-regulator.c:34) */
    static constexpr UINT32 kGdscRetainFfEn   = 0x00000800u; /* bit11, qcom,retain-regs */
    static constexpr UINT32 kGdscPowerOnAck   = 0x80000000u; /* bit31 PWR_ON */

    /* Timeouts are iteration counts of delay_us(1) so the sequence never depends on a wall
     * clock (which a host test cannot advance). */
    static constexpr UINT32 kGdscPollTries    = 2000u;
    static constexpr UINT32 kClockPollTries   = 200u;
    static constexpr UINT32 kResetDelayUs     = 200u;  /* vendor: usleep_range(150, 250) */
    static constexpr UINT32 kLpiPollTries     = 10u;   /* hfi_iris2.c:178 max_count */
    static constexpr UINT32 kLpiPollDelayUs   = 50u;   /* vendor: usleep_range(50, 100) */

    /* The two 32-bit words of the interrupt mask the host cares about. */
    static constexpr UINT32 kHostIntrMask = iris2::regs::kIntrMaskA2hCpu |
                                              iris2::regs::kIntrMaskA2hWd;

    bool Init(const MmioOps *ops = nullptr);
    int PowerOn();
    int PowerOff();
    /* Configure video_pll0 to 720 MHz (VDD_LOWER / LOW_SVS) and switch video_cc_mvs0_clk_src
     * off 19.2 MHz XO onto video_pll0. Safe to call after PowerOn() and before PAS boot;
     * leaves the RCG untouched on XO if PLL lock fails. */
    int BoostMvs0Clock720M();

    /* Multi-corner OPP. Level 0 is LOW_SVS / 720 MHz (the boot default and what
     * BoostMvs0Clock720M() establishes); 1..3 are SVS / SVS_L1 / NOM.
     *
     * Ordering is the whole point and is what the host test pins:
     *   rising  - vote mmcx.lvl + mx.lvl FIRST, wait 50 us, only then latch PLL0. A vote
     *             failure writes NO PLL register (rc is returned verbatim and the clock
     *             stays where it was).
     *   falling - latch PLL0 down first (and verify the readback), update the cached corner
     *             immediately, only then drop Video's own vote. DaguRpmh aggregates max(all
     *             clients), so this can never pull a rail below another client's request; a
     *             refused vote is reported but does not roll the cached corner back.
     * A PLL latch or readback failure while rising rolls back to 720 MHz and reports the
     * error rather than leaving an unverified corner programmed. */
    int SetOppLevel(UINT32 opp_level);
    /* Corner last latched by this class (0 before/after PowerOff). Updated as soon as the
     * PLL latch itself succeeds, before any rail vote. */
    int CurrentOpp() const { return static_cast<int>(current_opp_); }
    /* Last SetOppLevel verdict: 0, a Status code, or a negative RPMh errno. */
    int LastOppError() const { return last_opp_err_; }
    /* Read the videocc registers this class drives. Returns false WITHOUT touching MMIO
     * when the block is not powered: everything below the GDSC gate faults when read. */
    bool ReadClockSnapshot(Iris2ClockSnapshot *out) const;
    void Shutdown();
    bool IsPowered() const;

    /* Diagnostics (also what the bring-up test pins). */
    bool IsInitialised() const { return initialised_; }
    UINT32 PowerOnSteps() const { return on_steps_; }
    UINT32 ReadReg(UINT64 pa) { return Valid() ? Read(pa) : 0u; }
    UINT32 PowerOffSteps() const { return off_steps_; }
    UINT32 LastGdscValue() const { return last_gdsc_; }
    UINT32 LastClockValue() const { return last_clk_; }

private:
    bool Valid() const;
    UINT32 Read(UINT64 pa);
    void Write(UINT64 pa, UINT32 val);
    void Delay(UINT32 us);
    int EnableGdsc(UINT64 pa);
    int DisableGdsc(UINT64 pa);
    int EnableBranch(UINT64 pa);
    int DisableBranch(UINT64 pa);
    int PulseReset(UINT64 pa, UINT32 bit);
    int PollBits(UINT64 pa, UINT32 mask, UINT32 want, UINT32 tries, UINT32 delay_us);
    int PowerOffSteps1To4();
    /* Lucid alpha-PLL dynamic latch (clk-alpha-pll.c:2283-2328,
     * alpha_pll_lucid_set_rate): write L/alpha, pulse PLL_UPDATE, wait ACK_LATCH, clear
     * UPDATE, wait ACK clear, wait LOCK_DET, then verify the readback. OPMODE and
     * CFG_RCGR are deliberately untouched: the PLL stays in RUN, the RCG stays on
     * video_pll0 at pre_div 1. */
    int ProgramPllDynamic(const Iris2OppEntry &target);
    bool PllLatchedAt(const Iris2OppEntry &target) const;

    const MmioOps *ops_ = nullptr;
    bool initialised_ = false;
    bool powered_ = false;
    UINT32 on_steps_ = 0;
    UINT32 off_steps_ = 0;
    UINT32 last_gdsc_ = 0;
    UINT32 last_clk_ = 0;
    UINT32 current_opp_ = 0;
    INT32 last_opp_err_ = 0;
};

}  // namespace dagu_video

#endif  // UNIXNU_VIDEO_IRIS2POWER_H

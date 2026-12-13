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
        void *ctx;
    };

    enum Status : INT32 {
        kOk                = 0,
        kErrArgument       = -1,  /* null function table / null callback */
        kErrNotInitialised = -2,
        kErrAlreadyPowered = -3,
        kErrGdscTimeout    = -4,  /* GDSCR.PWR_ON never followed SW_COLLAPSE */
        kErrClockTimeout   = -5,  /* branch enable never read back */
        kErrInvalidState   = -6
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

    const MmioOps *ops_ = nullptr;
    bool initialised_ = false;
    bool powered_ = false;
    UINT32 on_steps_ = 0;
    UINT32 off_steps_ = 0;
    UINT32 last_gdsc_ = 0;
    UINT32 last_clk_ = 0;
};

}  // namespace dagu_video

#endif  // UNIXNU_VIDEO_IRIS2POWER_H

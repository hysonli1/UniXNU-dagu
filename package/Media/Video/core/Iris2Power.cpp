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

/* Constant-initialised (it is a POD of function pointers): no _GLOBAL__sub_I_, no guard. */
constexpr Iris2Power::MmioOps kPowerKernelOps = {&PowerRead32Reg, &PowerWrite32Reg, &PowerDelayUs, nullptr};
#endif  // !DAGU_VIDEO_HOST_TEST

}  // namespace

bool Iris2Power::Init(const MmioOps *ops)
{
    initialised_ = false;
    powered_ = false;
    on_steps_ = 0;
    off_steps_ = 0;
    ops_ = nullptr;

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

/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "A650Power.h"
#include "DebugUtil/DebugUtil.h"

namespace dagu_gpu {

A650Power::A650Power(GpuIo &io) : io_(io)
{
    kit_.cookie = this;
    kit_.read32 = &A650Power::Read32;
    kit_.write32 = &A650Power::Write32;
    kit_.barrier = &A650Power::Barrier;
    kit_.delay_us = &A650Power::DelayUs;
}

int A650Power::Read32(void *cookie, unsigned window, size_t offset, uint32_t *out)
{
    if (!cookie || !out || window >= (UINT32)Window::Count) return -1;
    auto *self = static_cast<A650Power *>(cookie);
    *out = self->io_.Read((Window)window, (UINT32)offset);
    return 0;
}

int A650Power::Write32(void *cookie, unsigned window, size_t offset, uint32_t value)
{
    if (!cookie || window >= (UINT32)Window::Count) return -1;
    auto *self = static_cast<A650Power *>(cookie);
    self->io_.Write((Window)window, (UINT32)offset, value);
    return 0;
}

int A650Power::Barrier(void *cookie)
{
    if (!cookie) return -1;
    static_cast<A650Power *>(cookie)->io_.Barrier();
    return 0;
}

void A650Power::DelayUs(void *cookie, unsigned microseconds)
{
    if (cookie) static_cast<A650Power *>(cookie)->io_.DelayUs(microseconds);
}

Result A650Power::CxOn()
{
    /* have_windows 是 kit 窗口的位图（A650GpuWin*），不是窗口数量；
     * 8 表示 bit3（SMMU）而不是 GCC，kit 会直接 early-return。我们把 8 个窗口
     * 都映射了：GccGpu/GccVote/Gpucc/Smmu/Gpu/Gmu/Rscc/Pdc → 0xFF。 */
    /* kit 只认 8 个窗口（A650GpuWin*），额外窗口（TCU/TBU/PDC seq）不传给 kit。 */
    const UINT32 have_windows = (1u << 8) - 1u;
    A650GpuBringup(&kit_, 3, have_windows, &gpu_);
    if (gpu_.io_error) return Result::PowerFailed;
    if (!gpu_.powered_cx) return Result::PowerFailed;
    cx_on_ = true;
    return Result::Ok;
}

Result A650Power::EnableGpuMemBranches()
{
    struct Branch { UINT32 offset; const CHAR8 *name; };
    static const Branch branches[] = {
        {A650_GCC_GPU_MEMNOC_GFX, "memnoc"},
        {A650_GCC_GPU_SNOC_DVM_GFX, "snoc"},
    };
    for (const Branch &b : branches) {
        UINT32 value = io_.Read(Window::GccGpu, b.offset);
        if ((value & A650_CBCR_ENABLE) == 0) {
            io_.Write(Window::GccGpu, b.offset, value | A650_CBCR_ENABLE);
        }
        UINT32 polls = 0;
        while (polls < 1000) {
            value = io_.Read(Window::GccGpu, b.offset);
            if ((value & A650_CBCR_CLK_OFF) == 0) break;
            io_.DelayUs(10);
            polls++;
        }
        LOG_DEBUG(TAG_GPU, GPU_CLK, "%s cbcr=0x%x polls=%u\n", b.name, value, polls);
        if (value & A650_CBCR_CLK_OFF) {
            LOG_ERROR(TAG_GPU, GPU_CLK, "%s stuck off cbcr=0x%x\n", b.name, value);
            return Result::ClockFailed;
        }
    }
    return Result::Ok;
}

Result A650Power::ClocksOn()
{
    if (!cx_on_) return Result::PowerFailed;
    if (A650GmuClocksEnable(&kit_, &gpu_, &clocks_) != 0) return Result::ClockFailed;
    if (clocks_.failed) return Result::ClockFailed;
    return EnableGpuMemBranches();
}

Result A650Power::RscInit()
{
    /* RSC/RSCC 唤醒属于 GMU 冷启动；在 GMU 实现前不得返回假成功。 */
    return Result::Unsupported;
}

Result A650Power::GxOn(UINT32)
{
    return Result::Unsupported;
}

VOID A650Power::GxOff() {}

VOID A650Power::CxOff() { cx_on_ = false; }

} // namespace dagu_gpu

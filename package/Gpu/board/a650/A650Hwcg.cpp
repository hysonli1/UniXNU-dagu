/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* A650 硬件时钟门控（setHwcg）实现。见 A650Hwcg.h 的来源说明。
 *
 * 表与顺序照抄 msm adreno_a6xx.c:285-342 a6xx_hwcg_set 与其 a650_hwcg_regs
 * （adreno-gpulist.h:1169-1219），并与 tb371fc 参考实现的 kHwcg（GpuProbe.cpp:591-605）
 * 逐条机器比对：49/49 偏移与值全等。
 */
#include "A650Hwcg.h"
#include "DebugUtil/DebugUtil.h"

namespace dagu_gpu {
namespace a650_hwcg {

/* Linux a650_hwcg（adreno-gpulist.h:1169-1219）。偏移是 a6xx_reg.h 的 dword 序号，
 * 顺序**不可重排**：msm 就是按这个非单调顺序写的（RAC/TSE/UCHE/GMU_GX 混排）。 */
const Entry kTable[] = {
    {0x0b0u, 0x02222222u},   /* A6XX_RBBM_RBBM_CLOCK_CNTL_SP0 */
    {0x0b4u, 0x02222220u},   /* A6XX_RBBM_RBBM_CLOCK_CNTL2_SP0 */
    {0x0b8u, 0x00000080u},   /* A6XX_RBBM_RBBM_CLOCK_DELAY_SP0 */
    {0x0bcu, 0x0000f3cfu},   /* A6XX_RBBM_RBBM_CLOCK_HYST_SP0 */
    {0x0c0u, 0x02222222u},   /* A6XX_RBBM_RBBM_CLOCK_CNTL_TP0 */
    {0x0c4u, 0x22222222u},   /* A6XX_RBBM_RBBM_CLOCK_CNTL2_TP0 */
    {0x0c8u, 0x22222222u},   /* A6XX_RBBM_RBBM_CLOCK_CNTL3_TP0 */
    {0x0ccu, 0x00022222u},   /* A6XX_RBBM_RBBM_CLOCK_CNTL4_TP0 */
    {0x0d0u, 0x11111111u},   /* A6XX_RBBM_RBBM_CLOCK_DELAY_TP0 */
    {0x0d4u, 0x11111111u},   /* A6XX_RBBM_RBBM_CLOCK_DELAY2_TP0 */
    {0x0d8u, 0x11111111u},   /* A6XX_RBBM_RBBM_CLOCK_DELAY3_TP0 */
    {0x0dcu, 0x00011111u},   /* A6XX_RBBM_RBBM_CLOCK_DELAY4_TP0 */
    {0x0e0u, 0x77777777u},   /* A6XX_RBBM_RBBM_CLOCK_HYST_TP0 */
    {0x0e4u, 0x77777777u},   /* A6XX_RBBM_RBBM_CLOCK_HYST2_TP0 */
    {0x0e8u, 0x77777777u},   /* A6XX_RBBM_RBBM_CLOCK_HYST3_TP0 */
    {0x0ecu, 0x00077777u},   /* A6XX_RBBM_RBBM_CLOCK_HYST4_TP0 */
    {0x0f0u, 0x22222222u},   /* A6XX_RBBM_RBBM_CLOCK_CNTL_RB0 */
    {0x0f4u, 0x01002222u},   /* A6XX_RBBM_RBBM_CLOCK_CNTL2_RB0 */
    {0x0f8u, 0x00002220u},   /* A6XX_RBBM_RBBM_CLOCK_CNTL_CCU0 */
    {0x100u, 0x00040f00u},   /* A6XX_RBBM_RBBM_CLOCK_HYST_RB_CCU0 */
    {0x104u, 0x25222022u},   /* A6XX_RBBM_RBBM_CLOCK_CNTL_RAC */
    {0x105u, 0x00005555u},   /* A6XX_RBBM_RBBM_CLOCK_CNTL2_RAC */
    {0x106u, 0x00000011u},   /* A6XX_RBBM_RBBM_CLOCK_DELAY_RAC */
    {0x107u, 0x00445044u},   /* A6XX_RBBM_RBBM_CLOCK_HYST_RAC */
    {0x108u, 0x04222222u},   /* A6XX_RBBM_RBBM_CLOCK_CNTL_TSE_RAS_RBBM */
    {0x111u, 0x00002222u},   /* A6XX_RBBM_RBBM_CLOCK_MODE_VFD */
    {0x114u, 0x00222222u},   /* A6XX_RBBM_RBBM_CLOCK_MODE_GPC */
    {0x117u, 0x00000002u},   /* A6XX_RBBM_RBBM_CLOCK_DELAY_HLSQ_2 */
    {0x11bu, 0x00002222u},   /* A6XX_RBBM_RBBM_CLOCK_MODE_HLSQ */
    {0x109u, 0x00004000u},   /* A6XX_RBBM_RBBM_CLOCK_DELAY_TSE_RAS_RBBM */
    {0x112u, 0x00002222u},   /* A6XX_RBBM_RBBM_CLOCK_DELAY_VFD */
    {0x115u, 0x00000200u},   /* A6XX_RBBM_RBBM_CLOCK_DELAY_GPC */
    {0x11cu, 0x00000000u},   /* A6XX_RBBM_RBBM_CLOCK_DELAY_HLSQ */
    {0x10au, 0x00000000u},   /* A6XX_RBBM_RBBM_CLOCK_HYST_TSE_RAS_RBBM */
    {0x113u, 0x00000000u},   /* A6XX_RBBM_RBBM_CLOCK_HYST_VFD */
    {0x116u, 0x04104004u},   /* A6XX_RBBM_RBBM_CLOCK_HYST_GPC */
    {0x11du, 0x00000000u},   /* A6XX_RBBM_RBBM_CLOCK_HYST_HLSQ */
    {0x120u, 0x00000222u},   /* A6XX_RBBM_RBBM_CLOCK_CNTL_TEX_FCHE */
    {0x121u, 0x00000111u},   /* A6XX_RBBM_RBBM_CLOCK_DELAY_TEX_FCHE */
    {0x122u, 0x00000777u},   /* A6XX_RBBM_RBBM_CLOCK_HYST_TEX_FCHE */
    {0x10bu, 0x22222222u},   /* A6XX_RBBM_RBBM_CLOCK_CNTL_UCHE */
    {0x110u, 0x00000004u},   /* A6XX_RBBM_RBBM_CLOCK_HYST_UCHE */
    {0x10fu, 0x00000002u},   /* A6XX_RBBM_RBBM_CLOCK_DELAY_UCHE */
    {0x533u, 0x00000182u},   /* A6XX_RBBM_RBBM_ISDB_CNT */
    {0x044u, 0x00000000u},   /* A6XX_RBBM_RBBM_RAC_THRESHOLD_CNT */
    {0x042u, 0x00000000u},   /* A6XX_RBBM_RBBM_SP_HYST_CNT */
    {0x118u, 0x00000222u},   /* A6XX_RBBM_RBBM_CLOCK_CNTL_GMU_GX */
    {0x119u, 0x00000111u},   /* A6XX_RBBM_RBBM_CLOCK_DELAY_GMU_GX */
    {0x11au, 0x00000555u},   /* A6XX_RBBM_RBBM_CLOCK_HYST_GMU_GX */
};

const UINT32 kTableCount = (UINT32)(sizeof(kTable) / sizeof(kTable[0]));

static_assert(sizeof(kTable) / sizeof(kTable[0]) == kTableExpected,
              "a650_hwcg 必须是 49 项（Linux a650_hwcg_regs）");

} // namespace a650_hwcg

namespace {

/* 本驱动的偏移约定是 dword（include/A650Regs.h），io 接口吃字节。 */
constexpr UINT32 Byte(UINT32 dword_reg) { return dword_reg * 4u; }

/* [可选·默认关] msm adreno_a6xx.c:295-304 的 GMU 侧门控。参考实现不写这 4 个，
 * 见 A650Hwcg.h 的“待真机验证”说明。 */
VOID ApplyGmuSide(GpuIo &io)
{
    if (!a650_hwcg::kEnableGmuSide) return;
    io.Write(Window::Gmu, Byte(a650_hwcg::kAoGmuCgcModeCntl), a650_hwcg::kAoGmuCgcModeValue);
    io.Write(Window::Gmu, Byte(a650_hwcg::kAoGmuCgcDelayCntl), a650_hwcg::kAoGmuCgcDelayValue);
    io.Write(Window::Gmu, Byte(a650_hwcg::kAoGmuCgcHystCntl), a650_hwcg::kAoGmuCgcHystValue);
    io.Write(Window::Gmu, Byte(a650_hwcg::kGmuCxWfiConfig), a650_hwcg::kGmuCxWfiValue);
    io.Barrier();
}

} // namespace

Result A650HwcgApply(GpuIo &io, BOOL enable)
{
    using namespace a650_hwcg;

    io.ClearError();

    /* msm 先读回 RBBM_CLOCK_CNTL、值已是目标值就直接返回（adreno_a6xx.c:306-312）。
     * 这里**故意不早退**：早退会连带跳过“把 SP 时钟置开”那一步，而本机 bootloader
     * 留下的 RBBM_CLOCK_CNTL 与 SPTPRAC bit0 不保证是同一次编程的结果；参考实现同样
     * 不早退（GpuProbe.cpp:616 只把读回值留作诊断）。读回值照记，便于对照真机日志。 */
    const UINT32 cntl_found = io.Read(Window::Gpu, Byte(kRbbmClockCntl));
    const UINT32 sptprac_found = io.Read(Window::Gmu, Byte(kSptpracClockControl));
    LOG_S_INFO(TAG_GPU, "hwcg", "found: rbbm_clock_cntl=0x%x sptprac=0x%x enable=%u gmu_side=%u\n",
               cntl_found, sptprac_found, enable ? 1u : 0u, kEnableGmuSide ? 1u : 0u);

    ApplyGmuSide(io);

    /* 1) 关 SP 时钟再编程门控表：msm adreno_a6xx.c:314-323
     *    kgsl_regrmw(mask=1, bits=0) == 只清 bit0。 */
    io.Write(Window::Gmu, Byte(kSptpracClockControl), sptprac_found & ~kSptpracClockOn);
    io.Barrier();

    /* 2) 49 项表：msm adreno_a6xx.c:325-327（on ? value : 0）。 */
    for (UINT32 i = 0; i < kTableCount; i++) {
        io.Write(Window::Gpu, Byte(kTable[i].reg), enable ? kTable[i].value : 0u);
    }

    /* 3) 开回 SP 时钟：msm adreno_a6xx.c:329-337
     *    kgsl_regrmw(mask=0, bits=1) —— 其余位原样保留，只置 bit0
     *    （kgsl_regrmw 的语义：val &= ~mask; write(val | bits)，kgsl_device.h:641-650）。 */
    const UINT32 sptprac_mid = io.Read(Window::Gmu, Byte(kSptpracClockControl));
    io.Write(Window::Gmu, Byte(kSptpracClockControl), sptprac_mid | kSptpracClockOn);
    io.Barrier();

    /* 4) 顶层门控：msm adreno_a6xx.c:339-341。 */
    io.Write(Window::Gpu, Byte(kRbbmClockCntl), enable ? kRbbmClockCntlOn : 0u);
    io.Barrier();

    const UINT32 cntl_after = io.Read(Window::Gpu, Byte(kRbbmClockCntl));
    const UINT32 sptprac_after = io.Read(Window::Gmu, Byte(kSptpracClockControl));
    LOG_S_INFO(TAG_GPU, "hwcg", "after: rbbm_clock_cntl=0x%x sptprac=0x%x table=%u\n",
               cntl_after, sptprac_after, kTableCount);

    /* 只有“访问本身失败”（窗口没映射/越界）才算失败：A650Io 会把这类访问记进
     * LastError 并让读回返回 0（board/a650/A650Io.cpp:47-63）。 */
    const Result access = io.LastError();
    io.ClearError();
    if (access != Result::Ok) {
        LOG_S_ERROR(TAG_GPU, "hwcg", "register access failed: %s (window unmapped or out of range)\n",
                    ResultName(access));
        return Result::Argument;
    }

    /* 读回只作诊断，不据此判失败：见 A650Hwcg.h 末尾的说明。 */
    if (enable && cntl_after != kRbbmClockCntlOn) {
        LOG_S_WARN(TAG_GPU, "hwcg", "RBBM_CLOCK_CNTL read back 0x%x, wrote 0x%x\n",
                   cntl_after, kRbbmClockCntlOn);
    }
    if (enable && (sptprac_after & kSptpracClockOn) == 0) {
        /* msm 写完这两次 regrmw 后**从不回读**该寄存器（adreno_a6xx.c:314-337），
         * 参考实现同样只写不读。因此"读回 bit0=0"不能判为失败，只作为现场记录：
         * 该位反映的是 GX 域内 SP 时钟的内部状态，写入后是否可见取决于硬件。 */
        LOG_S_INFO(TAG_GPU, "hwcg",
                   "SPTPRAC_CLOCK_CONTROL read back 0x%x (bit0 not visible; msm never reads it)\n",
                   sptprac_after);
    }
    return Result::Ok;
}

} // namespace dagu_gpu

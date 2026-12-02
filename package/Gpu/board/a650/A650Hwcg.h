/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* A650 硬件时钟门控（setHwcg）—— GAP-04 的最小移植。
 *
 * 三份来源，值已逐条机器比对一致（49/49，偏移与值全等）：
 *   - 开源 kernel：drivers/gpu/msm/adreno_a6xx.c:285 a6xx_hwcg_set
 *                   + adreno-gpulist.h:1169 a650_hwcg_regs（49 项）
 *   - tb371fc 参考实现（同 SoC SM8250/A650，真机跑过）：GpuProbe.cpp:608-626 setHwcg
 *   - 参考实现注释所引的 Linux v6.6 a650_hwcg
 *
 * 缺它的实测后果（参考实现 GpuProbe.cpp:609-611 记录）：跑 shader 的路径什么都不产出
 * ——compute shader 一个字都写不出、三角形一个像素都不出、UI 的帧全零。
 *
 * 调用时机：GX 已上电、CP/SQE 尚未启动。等价于 msm 的 a6xx_start 首句
 * （adreno_a6xx.c:428，先于 VBIF/UCHE/rb_start）。**不要**在 CP 运行中调用：
 * 序列会把 SP 时钟关掉再开，运行中的 SQE 会取不到指（见 _work/patches-proposed/
 * hwcg-plan.md 的风险节）。
 */
#ifndef DAGU_GPU_A650_HWCG_H
#define DAGU_GPU_A650_HWCG_H
#include "GpuIo.h"

namespace dagu_gpu {
namespace a650_hwcg {

/* ========================================================================
 *                          常量区（要改值只改这里）
 * ======================================================================== */

/* [已验证：msm + 参考实现双源一致] 顶层门控使能值。
 * msm adreno_a6xx.c:231-241 的 a650 走 else 分支 = 0x8AA8AA82
 * （a630=0x8AA8AA02、a612/a610=0xAAA8AA82、a702=0xAAAAAA82）；
 * 参考实现 GpuProbe.cpp:623 在真机上写同一个值。 */
constexpr UINT32 kRbbmClockCntlOn = 0x8aa8aa82u;

/* [已验证] RBBM_CLOCK_CNTL。a6xx_reg.h:455 = 0x000AE，dword 偏移。
 * msm 读它做早退判据（adreno_a6xx.c:306-312），本移植只把它当诊断读回。 */
constexpr UINT32 kRbbmClockCntl = 0x0aeu;

/* [已验证：msm + 参考实现 + 本驱动真机] GPU_GMU_GX_SPTPRAC_CLOCK_CONTROL。
 * a6xx_reg.h:991 = 0x1A880（GPU 寄存器空间 dword 序号）。GMU 窗口的序号换算见
 * kgsl_gmu_core.c:208（offsetwords -= gmu2gpu_offset）与 kgsl_gmu.c:1345
 * （gmu2gpu_offset = (gmu_reg - gpu_reg) >> 2）；本机 0x3D6A000-0x3D00000 = 0x6A000
 * → 0x1A800（A650GmuPower.h:30-31）。所以 Window::Gmu 的 dword 序号
 * = 0x1A880 - 0x1A800 = 0x80。参考实现 GpuProbe.cpp:617-622 在真机上用 0x80*4 写它。
 * bit0 = 1 表示 SP 时钟开（msm 在写表前清、写表后置，adreno_a6xx.c:322-337）。 */
constexpr UINT32 kSptpracClockControl = 0x080u;   /* Window::Gmu，dword 偏移 */
constexpr UINT32 kSptpracClockOn      = 1u << 0;

/* [★★ 待真机验证 · 可选 ★★] GMU 侧 AO CGC / WFI 门控。**只有 msm 一个来源**：
 * a650 在 __get_gmu_ao_cgc_*_cntl / __get_gmu_wfi_config 里都走 else 分支
 * （adreno_a6xx.c:243-283），而参考实现在同 SoC 上**没有**写这 4 个寄存器
 * （GpuProbe.cpp:612-626 只做 SP 时钟 + 表 + RBBM_CLOCK_CNTL）也能正常渲染。
 * 即：这 4 条纯省电，且没在真机上被验证过。默认关闭，打开前先看 hwcg-plan.md
 * 的“需要真机验证的值”一节。偏移换算同上（-0x1A800）。 */
constexpr BOOL kEnableGmuSide = false;
constexpr UINT32 kAoGmuCgcModeCntl   = 0x9309u;   /* A6XX_GPU_GMU_AO_GMU_CGC_MODE_CNTL  0x23B09 */
constexpr UINT32 kAoGmuCgcDelayCntl  = 0x930au;   /* A6XX_GPU_GMU_AO_GMU_CGC_DELAY_CNTL 0x23B0A */
constexpr UINT32 kAoGmuCgcHystCntl   = 0x930bu;   /* A6XX_GPU_GMU_AO_GMU_CGC_HYST_CNTL  0x23B0B */
constexpr UINT32 kGmuCxWfiConfig     = 0x5002u;   /* A6XX_GMU_CX_GMU_WFI_CONFIG         0x1F802 */
constexpr UINT32 kAoGmuCgcModeValue  = 0x00020202u;   /* adreno_a6xx.c:251 */
constexpr UINT32 kAoGmuCgcDelayValue = 0x00010111u;   /* adreno_a6xx.c:262 */
constexpr UINT32 kAoGmuCgcHystValue  = 0x00005555u;   /* adreno_a6xx.c:273 */
constexpr UINT32 kGmuCxWfiValue      = 0x00000002u;   /* adreno_a6xx.c:280（a650 分支） */

struct Entry {
    UINT32 reg;      /* GPU 窗口 dword 偏移（a6xx_reg.h 的写法），落到硬件时 ×4 */
    UINT32 value;    /* 门控开时写入的值；enable=false 时写 0 */
};

/* Linux a650_hwcg 一共 49 项（adreno-gpulist.h:1169-1219 是 49 行）。
 * 改表必须同步改这里，否则编译期就断。 */
constexpr UINT32 kTableExpected = 49u;

extern const Entry kTable[];
extern const UINT32 kTableCount;

} // namespace a650_hwcg

/* 按 msm a6xx_hwcg_set 的顺序把门控编程下去：
 *   SP 时钟关 → 49 项表 → SP 时钟开 → RBBM_CLOCK_CNTL。
 * enable=false 走 msm 的关路径（表写 0、RBBM_CLOCK_CNTL 写 0，SP 时钟切换照做）。
 * 只有“寄存器访问本身失败”（窗口未映射/越界）才返回非 Ok；读回值与期望不符只
 * 记 WARN —— 读回是诊断（参考实现 GpuProbe.cpp:624-625 同样只记录不回判），
 * 不让它把一条本来能跑的 bring-up 断掉。 */
Result A650HwcgApply(GpuIo &io, BOOL enable = true);

} // namespace dagu_gpu
#endif

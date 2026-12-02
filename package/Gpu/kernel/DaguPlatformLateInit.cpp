/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * 平台晚期初始化钩子（GPU ↔ 存储解耦的第一层）。
 *
 * 背景：GPU 早期是以 UFS 驱动为"载体"送进内核的——`NativeUfs.cpp` 里直接
 * weak_import 了 `dagu_gpu_probe_run` / `dagu_gpu_power_probe_run` /
 * `dagu_gpu_smmu_probe_run` / `dagu_gmu_probe_run` 四个 GPU 符号。这让存储
 * 驱动与图形子系统的符号层面缠在一起：改 GPU 入口就得动 UFS，读 UFS 的人
 * 也会被 GPU 逻辑干扰（ARCHITECTURE §11.1 记录了这条技术债）。
 *
 * P0 把这条边收缩成**一个中性符号** `dagu_platform_late_init()`（定义在
 * DaguGpuBringUpService.cpp）：
 * UFS 只知道"平台晚期该跑一段初始化"，不关心里面是 GPU、显示还是别的。
 * 之后 GPU 侧怎么增删入口，都不再需要碰 UFS。
 *
 * 链接层（GPU 目标文件仍随 UFS 的归档进入内核）是第二步要解决的事，见
 * ARCHITECTURE §11.1 的 P1/P2。
 */

#include "GpuTypes.h"

#ifdef DAGU_GPU_KERNEL

extern "C" {
/* 供 DaguGpuBringUpService::start() 调用（C 链接，别让它变成 C++ 修饰名）。 */
void dagu_gpu_bring_up(void);

/* 由 package/Gpu/kernel/DaguGpuStubs.cpp 分发的 GPU 侧入口（各自按 boot arg 决定是否真的跑）。 */
void dagu_gpu_probe_run(void);
void dagu_gmu_probe_run(void);

}

/* 真正的 bring-up 分发；由 DaguGpuBringUpService::start() 调用（P1）。 */
void dagu_gpu_bring_up(void)
{
    /* 只读清单 → GMU 探针（含 cmd-db / SMMU dump）。上电探针与 SMMU 探针已随对应
     * 探针 TU 退休（SK-04），不再保留空壳。 */
    dagu_gpu_probe_run();
    dagu_gmu_probe_run();
}

#else /* !DAGU_GPU_KERNEL */

/* host 构建没有这些内核入口；保留同名空实现，避免 host 测试链接失败。 */
extern "C" void dagu_gpu_bring_up(void) {}

#endif

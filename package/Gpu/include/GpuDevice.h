/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* GpuDevice: composition root. Owns the layer objects created by a GpuBoard.
 *
 * 真机唯一链路（阶段机已删除，见 _work/modules/gpu/arch-audit-2026-12-03.md）：
 *   ProbeDevices → Init → StartGmu → StartEngine
 * 每一步是一个可独立验证的节点，失败直接返回，不做逆序回滚表。 */
#ifndef DAGU_GPU_DEVICE_H
#define DAGU_GPU_DEVICE_H
#include "GpuBoard.h"
#include "GpuService.h"
#include "GpuTrace.h"

namespace dagu_gpu {

class GpuDevice final : public GpuService {
public:
    GpuDevice(GpuBoard &board, GpuTrace &trace);
    ~GpuDevice();

    /* M1: 只做 Load + MapWindows，不写寄存器、不上电。 */
    Result Probe();
    /* P1 probe: Load + MapWindows + GpuSmmu::Probe + Gmu::Probe（不使能、不写
     * SMR/S2CR）；用于对齐 Linux probe 阶段。 */
    Result ProbeDevices();
    /* P2 init: 固件预分配、GMU 域内存、HFI 初始化、fault detect；仍不上电。 */
    Result Init();
    /* P3 start-A: CX/GMU clocks + GMU 冷启动 + HFI 协议 + OOB set；不碰 SMMU/CP。 */
    Result StartGmu();
    /* P4 start-B: SMMU start → IRQ enable → CP/ring → ZAP → OOB clear → GX. */
    Result StartEngine();
    /* M2: Probe + CX 上电 + GPUCC 时钟；仍不碰 SMMU/GMU。 */
    Result ProbePower();
    VOID Stop() override;
    BOOL Published() const override { return published_; }

    GpuPower *Power() { return power_; }
    GpuIo *Io() { return io_; }
    GpuSmmu *Smmu() { return smmu_; }
    GpuCp *Cp() { return cp_; }
    const GpuPlatformData &Data() const { return data_; }

private:
    GpuBoard &board_;
    GpuTrace &trace_;
    GpuPlatformData data_{};
    GpuIo *io_ = nullptr;
    GpuPower *power_ = nullptr;
    GpuSmmu *smmu_ = nullptr;
    GpuMemory *memory_ = nullptr;
    Gmu *gmu_ = nullptr;
    GpuIrq *irq_ = nullptr;
    GpuCp *cp_ = nullptr;
    GpuZap *zap_ = nullptr;
    BOOL published_ = false;
    BOOL probed_ = false;
};

} // namespace dagu_gpu
#endif

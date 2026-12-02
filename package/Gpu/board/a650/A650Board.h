/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* A650Board: SM8250 + Adreno 650.
 *
 * M1 keeps Load() real (DTS bases) and MakePower() real (kit-backed A650Power);
 * MakeIo/Smmu/Memory/Gmu return null until their milestones, so GpuDevice fails
 * those stages with Unsupported instead of touching hardware.
 */
#ifndef DAGU_GPU_A650_BOARD_H
#define DAGU_GPU_A650_BOARD_H
#include "GpuBoard.h"

namespace dagu_gpu {

class A650Board final : public GpuBoard {
public:
    Result Load(GpuPlatformData *data) override;
    GpuIo *MakeIo() override;
    GpuPower *MakePower(GpuIo &io) override;
    GpuSmmu *MakeSmmu(GpuIo &io, const GpuPlatformData &data) override;
    GpuMemory *MakeMemory(GpuIo &io, const GpuPlatformData &data) override;
    Gmu *MakeGmu(GpuIo &io, const GpuPlatformData &data) override;
    GpuIrq *MakeIrq() override;
    GpuIrq *MakeIrq(GpuIo &io) override;
    GpuCp *MakeCp(GpuIo &io, GpuSmmu &smmu, const GpuPlatformData &data) override;
    GpuZap *MakeZap() override;
};

} // namespace dagu_gpu
#endif

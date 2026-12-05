/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* GpuBoard: the platform factory. One concrete board per SoC/device family.
 *
 * The board is the only place that knows DTS addresses, boot args and firmware;
 * GpuDevice composes the object graph through this interface, so the same stage
 * runner can be driven by a real board or a host mock.
 */
#ifndef DAGU_GPU_BOARD_H
#define DAGU_GPU_BOARD_H
#include "Gmu.h"
#include "GpuIo.h"
#include "GpuMemory.h"
#include "GpuPlatformData.h"
#include "GpuPower.h"
#include "GpuCp.h"
#include "GpuIrq.h"
#include "GpuZap.h"
#include "GpuSmmu.h"

namespace dagu_gpu {

class GpuBoard {
public:
    virtual ~GpuBoard() = default;

    /* Reads boot args / DTS / firmware records. Must not touch hardware. */
    virtual Result Load(GpuPlatformData *data) = 0;

    /* Hardware seams. A board may return nullptr for a layer that is not wired yet;
     * GpuDevice then fails that stage with Result::Unsupported instead of crashing. */
    /* 返回裸指针：所有权移交给 GpuDevice（由它 delete）。内核侧没有 STL，
     * 这样 host 测试和 kernel 走同一条代码路径。 */
    virtual GpuIo *MakeIo() = 0;
    virtual GpuPower *MakePower(GpuIo &io) = 0;
    virtual GpuSmmu *MakeSmmu(GpuIo &io, const GpuPlatformData &data) = 0;
    virtual GpuMemory *MakeMemory(GpuIo &io, const GpuPlatformData &data) = 0;
    virtual Gmu *MakeGmu(GpuIo &io, const GpuPlatformData &data) = 0;
    virtual GpuIrq *MakeIrq() = 0;
    /* 有真实实现时由它接管（需要 io 访问 RBBM/CP 状态寄存器）。 */
    virtual GpuIrq *MakeIrq(GpuIo &) { return MakeIrq(); }
    virtual GpuCp *MakeCp(GpuIo &io, GpuSmmu &smmu, const GpuPlatformData &data) = 0;
    virtual GpuZap *MakeZap() = 0;
};

} // namespace dagu_gpu
#endif

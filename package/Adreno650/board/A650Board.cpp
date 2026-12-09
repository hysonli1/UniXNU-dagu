/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "A650Board.h"
#include "A650Irq.h"
#include "A650PlatformData.h"
#include "A650Power.h"
#include "A650Smmu.h"
#include "A650Memory.h"
#include "A650GmuAdapter.h"
#include "../cp/A650Cp.h"
#include "../zap/A650Zap.h"
#if defined(DAGU_GPU_KERNEL)
#include "A650KernelIo.h"
#endif

namespace dagu_gpu {

/* 板级单例：MakeIrq(io) 建一次，MakeIrq() 取用；gIo/gCp 供 MakeZap() 复用。 */
static GpuIrq *gIrq = nullptr;
static GpuIo *gIo = nullptr;
static GpuCp *gCp = nullptr;

Result A650Board::Load(GpuPlatformData *data) { return LoadA650PlatformData(data); }

GpuIo *A650Board::MakeIo()
{
    gCp = nullptr;
#if defined(DAGU_GPU_KERNEL)
    gIo = new A650KernelIo();
    return gIo;
#else
    gIo = nullptr;
    return nullptr;   /* host: M1 kernel IO only */
#endif
}

GpuPower *A650Board::MakePower(GpuIo &io)
{
    return new A650Power(io);
}

GpuSmmu *A650Board::MakeSmmu(GpuIo &io, const GpuPlatformData &data)
{
    return new A650Smmu(io, data);
} /* M3 */
GpuMemory *A650Board::MakeMemory(GpuIo &, const GpuPlatformData &) { return new A650Memory(); } /* M3 */
Gmu *A650Board::MakeGmu(GpuIo &io, const GpuPlatformData &data)
{
    return new A650GmuAdapter(io, data);
}
GpuIrq *A650Board::MakeIrq() { return gIrq; }   /* 需先经 MakeIrq(io) 建好 */
GpuIrq *A650Board::MakeIrq(GpuIo &io)
{
    /* 中断后端：GIC SPI 300 的接线在 A650Irq::Enable() 里做（armcpu_spi_attach，
     * 见 irq/A650Irq.h 头注释）；解 mask 在 A650Irq::Start()，CP 自检之后。
     * 这里只建对象，不碰硬件。 */
    gIrq = new A650Irq(io);
    return gIrq;
}
GpuCp *A650Board::MakeCp(GpuIo &io, GpuSmmu &smmu, const GpuPlatformData &data)
{
    gIo = &io;
    gCp = new A650Cp(io, smmu, data);
    return gCp;
}
GpuZap *A650Board::MakeZap()
{
    if (!gIo || !gCp) return nullptr;
    return new A650Zap(*gIo, *gCp);
} /* M5 */

} // namespace dagu_gpu

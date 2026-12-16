/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* GPU rewrite, M0: GMU memory regions (icache / dummy / log / hfi). */
#ifndef DAGU_GPU_MEMORY_H
#define DAGU_GPU_MEMORY_H
#include "GpuPlatformData.h"
#include "GpuTypes.h"
#include "types.h"

namespace dagu_gpu {

struct GpuRegion {
    VOID *cpu;
    UINT64 pa;
    UINT64 iova;
    BYTES bytes;
};

class GpuMemory {
public:
    virtual ~GpuMemory() = default;

    virtual Result Allocate() = 0;
    /* Init 阶段：为 GMU 域分配 HFI/log/TCM 描述（Linux gmu_memory_probe）。 */
    virtual Result GmuDomainAlloc(const GpuPlatformData &data) = 0;
    /* GMU is non-coherent: clean a region to PoC before handing it to the GMU. */
    virtual Result Clean(const GpuRegion &) { return Result::Unsupported; }
    virtual VOID Free() = 0;

    virtual const GpuRegion &Icache() const = 0;
    virtual const GpuRegion &Dummy() const = 0;
    virtual const GpuRegion &Log() const = 0;
    virtual const GpuRegion &Hfi() const = 0;
};

} // namespace dagu_gpu
#endif

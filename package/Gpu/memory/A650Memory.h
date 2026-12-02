/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* A650 GMU memory regions (M4).
 *
 * Fixed IOVAs required by the kit (A650Gmu.c:136-140):
 *   icache: iova 0x4000,  bytes >= 0x10000
 *   dummy : iova 0x60000000, 1 page
 *   log   : bytes 0x4000
 *   hfi   : bytes 0x4000
 * icache is sized to the GMU cache window (0xFFC000) so a650_gmu.bin's cache
 * blocks (0x144000/0x157000) have backing memory. pa is filled by the
 * allocator; iova is the fixed GMU-side address above. */
#ifndef DAGU_GPU_A650_MEMORY_H
#define DAGU_GPU_A650_MEMORY_H
#include "GpuMemory.h"
#ifdef DAGU_GPU_KERNEL
class IOMemoryMap;
#endif

namespace dagu_gpu {

class A650Memory final : public GpuMemory {
public:
    A650Memory() = default;
    ~A650Memory() override { Free(); }

    Result Allocate() override;
    Result GmuDomainAlloc(const GpuPlatformData &data) override;
    VOID Free() override;
    Result Clean(const GpuRegion &region) override;

    const GpuRegion &Icache() const override { return regions_[0]; }
    const GpuRegion &Dummy() const override { return regions_[1]; }
    const GpuRegion &Log() const override { return regions_[2]; }
    const GpuRegion &Hfi() const override { return regions_[3]; }

private:
    BOOL AllocRegion(GpuRegion *region, BYTES bytes, UINT64 iova);
    GpuRegion regions_[4]{};
#ifdef DAGU_GPU_KERNEL
    /* 四块区域一律 kIOMapInhibitCache：CPU 写直达内存，不需要再 flush；
     * 曾经用 write-combine，但它的读回不可靠（校验漂移）。 */
    IOMemoryMap *maps_[4]{};
    void *raw_[4]{};
#endif
};

} // namespace dagu_gpu
#endif

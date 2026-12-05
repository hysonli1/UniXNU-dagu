/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "A650Memory.h"
#include "DebugUtil/DebugUtil.h"

#ifdef DAGU_GPU_KERNEL
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <arm/caches_internal.h>
#else
#include <cstdlib>
#include <cstring>
#endif

namespace dagu_gpu {

namespace {
/* GMU_CACHE 必须按参考实现的 16 MiB - 16 KiB 给满：固件会访问 cache 区的高地址段
 * （实测 far=0xa4a1e0 触发 translation fault，而它落在 [0x4000,0x1000000) 内、
 * 落在我原来的 [0x4000,0x204000) 外）。给不足时 CM3 一访问就取不到数据、
 * FW_INIT_RESULT 保持 0x0。 */
constexpr BYTES kIcacheBytes = 0xFFC000;  /* GMU_CACHE: 0x4000..0x1000000 */
/* dummy 16 KiB、log/HFI 依次排到 0x60004000/0x60008000，与同型机工作实现一致。
 * 固件的共享内存探测（ITCM 0x1724）往 0x60000000 写 4 个字，但后续还可能用到
 * 这一页之外，dummy 只给 4 KiB 太紧。 */
constexpr BYTES kDummyBytes  = 0x4000;
constexpr BYTES kLogBytes    = 0x4000;
constexpr BYTES kHfiBytes    = 0x4000;
constexpr UINT64 kIcacheIova = 0x4000ull;
constexpr UINT64 kDummyIova  = 0x60000000ull;
constexpr UINT64 kLogIova    = 0x60004000ull;
constexpr UINT64 kHfiIova    = 0x60008000ull;
} // namespace

BOOL A650Memory::AllocRegion(GpuRegion *region, BYTES bytes, UINT64 iova)
{
    if (!region || !bytes) return false;
#ifdef DAGU_GPU_KERNEL
    IOPhysicalAddress phys = 0;
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    void *cpu = IOMallocContiguous(bytes, 0x4000, &phys);
#pragma clang diagnostic pop
    if (!cpu) return false;
#else
    void *cpu = std::calloc(1, bytes);
    if (!cpu) return false;
#endif

    /* **关键**：`IOMallocContiguous` 分配时用可缓存 physmap 别名清零，脏零行留在
     * cache 里；我们随后用 kIOMapInhibitCache 写同一物理页，脏行一旦被驱逐就会把
     * 0 写回——表现为"写进去的内容莫名变 0"，且失败偏移随物理布局漂移。分配后
     * 立刻按物理地址 clean+invalidate，之后只走非缓存别名。 */
#ifdef DAGU_GPU_KERNEL
    flush_dcache64((addr64_t)phys, (unsigned)bytes, 1);
#endif
    region->bytes = bytes;
    region->iova = iova;
#ifdef DAGU_GPU_KERNEL
    /* 一律用 kIOMapInhibitCache（普通非缓存）。
     * 曾经用 kIOMapWriteCombineCache：HFI 双向区因此报 Corrupt(5)，GMU 载荷
     * 校验则在 0x3e00 / 0x500 两处漂移性地读回 0（加 dsb sy 只把问题挪位）。
     * WC 的读不可靠到无法用于"写完必须读回校验"的场景，而这些区域只在启动时
     * 批量写一次，非缓存的开销可以接受。 */
    const IOOptionBits map_options = kIOMapAnywhere | kIOMapInhibitCache;
    IODeviceMemory *mem = IODeviceMemory::withRange((IOPhysicalAddress)phys, (IOByteCount)bytes);
    if (!mem) { IOFreeContiguous(cpu, (vm_size_t)bytes); return false; }
    IOMemoryMap *map = mem->map(map_options);
    mem->release();
    if (!map) { IOFreeContiguous(cpu, (vm_size_t)bytes); return false; }
    for (UINT32 i = 0; i < 4; i++) {
        if (!maps_[i] && !raw_[i]) {
            maps_[i] = map;
            raw_[i] = cpu;
            break;
        }
    }
    region->cpu = (VOID *)map->getVirtualAddress();
    region->pa = (UINT64)phys;
#else
    region->cpu = cpu;
    region->pa = (UINT64)(UINTPTR)cpu;   /* host: PA stands in for the buffer */
#endif
    return true;
}

Result A650Memory::Allocate()
{
    if (regions_[0].cpu) return Result::Ok;
    if (!AllocRegion(&regions_[0], kIcacheBytes, kIcacheIova) ||
        !AllocRegion(&regions_[1], kDummyBytes, kDummyIova) ||
        !AllocRegion(&regions_[2], kLogBytes, kLogIova) ||
        !AllocRegion(&regions_[3], kHfiBytes, kHfiIova)) {
        Free();
        return Result::MemoryFailed;
    }
    return Result::Ok;
}

Result A650Memory::GmuDomainAlloc(const GpuPlatformData &)
{
    return Allocate();
}

VOID A650Memory::Free()
{
    for (UINT32 i = 0; i < 4; i++) {
        GpuRegion &r = regions_[i];
#ifdef DAGU_GPU_KERNEL
        if (maps_[i]) { maps_[i]->release(); maps_[i] = nullptr; }
        if (raw_[i]) { IOFreeContiguous(raw_[i], (vm_size_t)r.bytes); raw_[i] = nullptr; }
        r = {};
        continue;
#else
        if (!r.cpu) continue;
        std::free(r.cpu);
        r = {};
#endif
    }
}

Result A650Memory::Clean(const GpuRegion &region)
{
    if (!region.cpu || !region.bytes) return Result::Unsupported;
#ifdef DAGU_GPU_KERNEL
    /* cpu 指向的是 kIOMapInhibitCache 视图：CPU 的写直达内存，设备与 CPU 看到
     * 的是同一份内容，没有需要刷新的 cache 行。曾经这里是 WC 映射 + 显式
     * flush，但 WC 的读回本身就不可靠（校验会漂移），已整片改为非缓存。 */
    return Result::Ok;
#else
    return Result::Ok;   /* host memory is coherent */
#endif
}

} // namespace dagu_gpu

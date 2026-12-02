/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "A650KernelIo.h"
#include "DebugUtil/DebugUtil.h"

namespace dagu_gpu {

A650KernelIo::A650KernelIo() : A650Io(&A650KernelIo::MapOne, this) {}

A650KernelIo::~A650KernelIo() { Unmap(); }

Result A650KernelIo::MapOne(VOID *cookie, Window window, ADDRESS phys, BYTES bytes,
                            volatile UINT8 **base)
{
    auto *self = static_cast<A650KernelIo *>(cookie);
    const UINT32 index = (UINT32)window;
    if (!self || index >= (UINT32)Window::Count || !base) return Result::Argument;

    /* IODeviceMemory is the provider the old, working DaguA650Platform used; a
     * plain IOMemoryDescriptor physical mapping was not accepted by the SMMU
     * (register writes read back as zero). */
    IODeviceMemory *memory = IODeviceMemory::withRange((IOPhysicalAddress)phys,
                                                       (IOByteCount)bytes);
    if (!memory) {
        LOG_S_ERROR(TAG_GPU, "io", "window=%u phys=0x%llx bytes=0x%llx: device memory failed\n",
                    index, (UINT64)phys, (UINT64)bytes);
        return Result::MapFailed;
    }

    IOMemoryMap *map = memory->map(kIOMapAnywhere | kIOMapInhibitCache);
    if (!map) {
        LOG_S_ERROR(TAG_GPU, "io", "window=%u phys=0x%llx bytes=0x%llx: map failed\n",
                    index, (UINT64)phys, (UINT64)bytes);
        memory->release();
        return Result::MapFailed;
    }
    memory->release();

    self->descs_[index] = nullptr;
    self->maps_[index] = map;
    *base = (volatile UINT8 *)map->getVirtualAddress();
    return Result::Ok;
}

VOID A650KernelIo::Barrier()
{
    OSSynchronizeIO();
}

VOID A650KernelIo::DelayUs(UINT32 microseconds)
{
    if (microseconds) IODelay(microseconds);
}

VOID A650KernelIo::Unmap()
{
    for (UINT32 i = 0; i < (UINT32)Window::Count; i++) {
        if (maps_[i]) {
            maps_[i]->release();
            maps_[i] = nullptr;
        }
        if (descs_[i]) {
            descs_[i]->release();
            descs_[i] = nullptr;
        }
    }
    A650Io::Unmap();
}

} // namespace dagu_gpu

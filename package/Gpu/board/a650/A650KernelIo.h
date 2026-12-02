/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Kernel-only GpuIo: maps the twelve A650 windows (Window::Count) with IOMemoryDescriptor.
 * Host builds never compile this file (guarded by DAGU_GPU_KERNEL). */
#ifndef DAGU_GPU_A650_KERNEL_IO_H
#define DAGU_GPU_A650_KERNEL_IO_H
#include "A650Io.h"
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>

namespace dagu_gpu {

class A650KernelIo final : public A650Io {
public:
    A650KernelIo();
    ~A650KernelIo() override;

    VOID Unmap() override;
    VOID Barrier() override;
    VOID DelayUs(UINT32 microseconds) override;

private:
    static Result MapOne(VOID *cookie, Window window, ADDRESS phys, BYTES bytes,
                         volatile UINT8 **base);

    IOMemoryDescriptor *descs_[(UINT32)Window::Count] = {};
    IOMemoryMap *maps_[(UINT32)Window::Count] = {};
};

} // namespace dagu_gpu
#endif

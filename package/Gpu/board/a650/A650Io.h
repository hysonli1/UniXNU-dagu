/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* M1: GpuIo over eight mapped register windows. The platform maps each window;
 * this class only bounds-checks and accesses it, so it hosts on both sides. */
#ifndef DAGU_GPU_A650_IO_H
#define DAGU_GPU_A650_IO_H
#include "GpuIo.h"

namespace dagu_gpu {

struct A650Window {
    volatile UINT8 *base = nullptr;
    BYTES bytes = 0;
};

class A650Io : public GpuIo {
public:
    /* map(cookie, window, phys, bytes, out) returns Result::Ok and a base pointer. */
    using MapFn = Result (*)(VOID *cookie, Window window, ADDRESS phys, BYTES bytes, volatile UINT8 **base);

    A650Io(MapFn map, VOID *cookie);

    Result Map(const GpuPlatformData &data) override;
    VOID Unmap() override;

    UINT32 Read(Window window, UINT32 byte_offset) override;
    VOID Write(Window window, UINT32 byte_offset, UINT32 value) override;
    VOID Barrier() override {}
    VOID DelayUs(UINT32 microseconds) override;
    Result LastError() const override { return error_; }
    VOID ClearError() override { error_ = Result::Ok; }

    const A650Window &WindowFor(Window window) const { return windows_[(UINT32)window]; }

private:
    static BOOL InBounds(const A650Window &w, UINT32 offset);

    MapFn map_;
    VOID *cookie_;
    Result error_ = Result::Ok;
    A650Window windows_[(UINT32)Window::Count];
};

} // namespace dagu_gpu
#endif

/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "A650Io.h"

namespace dagu_gpu {

A650Io::A650Io(MapFn map, VOID *cookie) : map_(map), cookie_(cookie) {}

BOOL A650Io::InBounds(const A650Window &w, UINT32 offset)
{
    /* All A650 registers are 32-bit and 4-byte aligned; byte accesses to a
     * device register are not guaranteed to reach the hardware. */
    return w.base && (offset & 3u) == 0 && (UINT64)offset + 4 <= w.bytes;
}

Result A650Io::Map(const GpuPlatformData &data)
{
    if (!map_) return Result::Argument;
    for (UINT32 i = 0; i < (UINT32)Window::Count; i++) {
        volatile UINT8 *base = nullptr;
        Result r = map_(cookie_, (Window)i, data.base[i], data.bytes[i], &base);
        if (r != Result::Ok || !base) return Result::MapFailed;
        windows_[i].base = base;
        windows_[i].bytes = data.bytes[i];
    }
    return Result::Ok;
}

VOID A650Io::Unmap()
{
    for (auto &w : windows_) {
        w.base = nullptr;
        w.bytes = 0;
    }
}

UINT32 A650Io::Read(Window window, UINT32 byte_offset)
{
    const A650Window &w = windows_[(UINT32)window];
    if (!InBounds(w, byte_offset)) {
        error_ = Result::Argument;
        return 0;
    }
    return *(volatile UINT32 *)(w.base + byte_offset);
}

VOID A650Io::Write(Window window, UINT32 byte_offset, UINT32 value)
{
    const A650Window &w = windows_[(UINT32)window];
    if (!InBounds(w, byte_offset)) {
        error_ = Result::Argument;
        return;
    }
    *(volatile UINT32 *)(w.base + byte_offset) = value;
}

VOID A650Io::DelayUs(UINT32) {}

} // namespace dagu_gpu

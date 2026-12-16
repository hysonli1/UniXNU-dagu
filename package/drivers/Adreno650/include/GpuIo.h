/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* GPU rewrite, M0: hardware access seam. Mockable on host. */
#ifndef DAGU_GPU_IO_H
#define DAGU_GPU_IO_H
#include "GpuPlatformData.h"

namespace dagu_gpu {

class GpuIo {
public:
    virtual ~GpuIo() = default;

    virtual Result Map(const GpuPlatformData &data) = 0;
    virtual VOID Unmap() = 0;

    virtual UINT32 Read(Window w, UINT32 byte_offset) = 0;
    virtual VOID Write(Window w, UINT32 byte_offset, UINT32 value) = 0;
    virtual VOID Barrier() = 0;
    virtual VOID DelayUs(UINT32 microseconds) = 0;

    /* 最近一次访问错误（越界/未映射）；成功访问不覆盖，需显式 Clear。 */
    virtual Result LastError() const { return Result::Ok; }
    virtual VOID ClearError() {}
};

} // namespace dagu_gpu
#endif

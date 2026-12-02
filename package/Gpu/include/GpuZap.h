/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* GPU rewrite: ZAP/PIL load seam (Linux subsystem_get("a650_zap")). */
#ifndef DAGU_GPU_ZAP_H
#define DAGU_GPU_ZAP_H
#include "GpuPlatformData.h"
#include "GpuTypes.h"

namespace dagu_gpu {

class GpuZap {
public:
    virtual ~GpuZap() = default;
    virtual Result Load() = 0;
};

} // namespace dagu_gpu
#endif

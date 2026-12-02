/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* GPU rewrite, M0: GPUCC / GDSC / RSC and AOP votes. */
#ifndef DAGU_GPU_POWER_H
#define DAGU_GPU_POWER_H
#include "GpuTypes.h"

namespace dagu_gpu {

class GpuPower {
public:
    virtual ~GpuPower() = default;

    /* Linux start: CX GDSC 与 GMU clocks 是两步，不得合并。 */
    virtual Result CxGdscOn() { return CxOn(); }
    virtual Result GmuClocksOn() { return ClocksOn(); }
    virtual Result CxOn() = 0;
    virtual Result ClocksOn() = 0;
    virtual Result RscInit() = 0;
    virtual Result GxOn(UINT32 perf_index) = 0;
    virtual VOID GxOff() = 0;
    virtual VOID CxOff() = 0;
};

} // namespace dagu_gpu
#endif

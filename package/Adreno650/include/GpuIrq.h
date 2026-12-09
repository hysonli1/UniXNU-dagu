/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* GPU rewrite: interrupt seam (Probe: request disabled; Start: enable). */
#ifndef DAGU_GPU_IRQ_H
#define DAGU_GPU_IRQ_H
#include "GpuPlatformData.h"
#include "GpuTypes.h"

namespace dagu_gpu {

class GpuIrq {
public:
    virtual ~GpuIrq() = default;
    /* request_and_disable=true: 申请但保持关闭（Linux probe 行为）；
     * false: 使能（Linux start 的 irqctrl(1)）。 */
    virtual Result Configure(const GpuPlatformData &data, BOOL request_only) = 0;
    virtual Result FaultDetectInit() = 0;
    virtual Result Enable() = 0;
    /* 真正解开中断投递：Enable() 之后、引擎自检通过再调（Linux start 的
     * irqctrl(1)，参考实现 GpuProbe.cpp:1425 的 step 140）。默认无事可做，
     * 供不走 GIC 的实现忽略。 */
    virtual Result Start() { return Result::Ok; }
    virtual VOID Release() = 0;
    /* 读一次中断状态寄存器并按位解码；无故障 Ok。GIC 未就位前用它。 */
    virtual Result Poll(UINT32 *status_out) { (void)status_out; return Result::Unsupported; }
};

} // namespace dagu_gpu
#endif

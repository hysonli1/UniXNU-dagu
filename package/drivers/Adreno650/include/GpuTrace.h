/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* GPU 诊断 sink。Report/Breakpoint 用**字符串标签**而不是阶段枚举：
 * 阶段机（GpuContext + Stage）已删除，真机唯一路径是
 * ProbeDevices → Init → StartGmu → StartEngine，标签直接写这条链上的节点名。 */
#ifndef DAGU_GPU_TRACE_H
#define DAGU_GPU_TRACE_H
#include "GpuTypes.h"

namespace dagu_gpu {

class GpuTrace {
public:
    virtual ~GpuTrace() = default;

    virtual VOID Report(const CHAR8 *tag, Result result) = 0;

    /* Diagnostic-only knobs; the product sink ignores them. */
    virtual VOID Breakpoint(const CHAR8 *tag) = 0;
    virtual BOOL DiagEnabled() const = 0;
};

class NullTrace final : public GpuTrace {
public:
    VOID Report(const CHAR8 *, Result) override {}
    VOID Breakpoint(const CHAR8 *) override {}
    BOOL DiagEnabled() const override { return false; }
};

} // namespace dagu_gpu
#endif

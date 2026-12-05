/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* M1: the real-machine GpuTrace. The sink and the spin hook are injected, so the
 * same class runs on the host (no spin) and in the kernel (spin via a hook). */
#ifndef DAGU_GPU_DAGU_TRACE_H
#define DAGU_GPU_DAGU_TRACE_H
#include "GpuTrace.h"

namespace dagu_gpu {

struct GpuTraceFlags {
    BOOL diag = false;
    BOOL breakpoint_on_error = false;
    const CHAR8 *breakpoint_tag = nullptr;   /* 命中的节点名，nullptr = 不启用 */
};

class DaguTrace final : public GpuTrace {
public:
    using Sink = VOID (*)(VOID *cookie, const CHAR8 *line);
    using Spin = VOID (*)(VOID *cookie);

    DaguTrace(Sink sink, VOID *sink_cookie, const GpuTraceFlags &flags,
              Spin spin = nullptr, VOID *spin_cookie = nullptr);

    VOID Report(const CHAR8 *tag, Result result) override;
    VOID Breakpoint(const CHAR8 *tag) override;
    BOOL DiagEnabled() const override { return flags_.diag; }

    UINT32 Spins() const { return spins_; }

private:
    VOID Emit(const CHAR8 *fmt, UINT32 a, UINT32 b);

    Sink sink_;
    VOID *sink_cookie_;
    GpuTraceFlags flags_;
    Spin spin_;
    VOID *spin_cookie_;
    UINT32 spins_ = 0;
};

} // namespace dagu_gpu
#endif

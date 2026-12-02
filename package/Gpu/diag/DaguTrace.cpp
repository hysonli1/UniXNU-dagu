/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "DaguTrace.h"

/* 内核与 host 都提供 C 链接的 snprintf；不引入 <cstdio>，避免把 STL/libc++ 带进 kernel。 */
extern "C" int snprintf(CHAR8 *buf, BYTES size, const CHAR8 *fmt, ...);

namespace dagu_gpu {

DaguTrace::DaguTrace(Sink sink, VOID *sink_cookie, const GpuTraceFlags &flags,
                     Spin spin, VOID *spin_cookie)
    : sink_(sink), sink_cookie_(sink_cookie), flags_(flags), spin_(spin), spin_cookie_(spin_cookie)
{
}

VOID DaguTrace::Emit(const CHAR8 *fmt, UINT32 a, UINT32 b)
{
    if (!sink_) return;
    CHAR8 line[160];
    snprintf(line, sizeof(line), fmt, a, b);
    sink_(sink_cookie_, line);
}

static BOOL TagEquals(const CHAR8 *a, const CHAR8 *b)
{
    if (!a || !b) return false;
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

VOID DaguTrace::Report(const CHAR8 *tag, Result result)
{
    if (!flags_.diag) return;
    CHAR8 line[160];
    snprintf(line, sizeof(line), "node=%s result=%u", tag ? tag : "?", (UINT32)result);
    if (sink_) sink_(sink_cookie_, line);
    if (flags_.breakpoint_on_error && result != Result::Ok) {
        Breakpoint(tag);
    }
}

VOID DaguTrace::Breakpoint(const CHAR8 *tag)
{
    if (!TagEquals(tag, flags_.breakpoint_tag)) return;
    Emit("breakpoint node=%u", (UINT32)0, 0);
    if (spin_) {
        spins_++;
        spin_(spin_cookie_);
    }
}

} // namespace dagu_gpu

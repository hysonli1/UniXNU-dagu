/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Kernel entry points. They only parse boot args and drive GpuDevice; no
 * register access happens here (all I/O belongs to the layer objects). */
#include "A650Board.h"
#include "DaguTrace.h"
#include "GpuDevice.h"
#include "DebugUtil/DebugUtil.h"

extern "C" {
BOOL PE_parse_boot_argn(const CHAR8 *arg_string, VOID *arg_ptr, UINT32 max_len);
}

namespace {

using namespace dagu_gpu;

VOID KernelSink(VOID *, const CHAR8 *line)
{
    LOG_S_DEBUG(TAG_GPU, "trace", "%s\n", line);
}

VOID KernelSpin(VOID *)
{
    DebugUtil::spin(true, "gpu-breakpoint");
}

struct EntryArgs {
    INT32 diag = 0;
    CHAR8 bp_tag[32] = {};
};

EntryArgs ParseArgs()
{
    EntryArgs a;
    PE_parse_boot_argn("dagu-gpu-diag", &a.diag, sizeof(a.diag));
    /* 断点改成按节点名命中：dagu-gpu-bp=<tag>（阶段枚举已删除）。 */
    PE_parse_boot_argn("dagu-gpu-bp", a.bp_tag, sizeof(a.bp_tag));
    return a;
}

GpuTraceFlags MakeFlags(const EntryArgs &a)
{
    GpuTraceFlags flags;
    flags.diag = (a.diag == 1);
    flags.breakpoint_on_error = (a.bp_tag[0] != 0);
    flags.breakpoint_tag = (a.bp_tag[0] != 0) ? a.bp_tag : nullptr;
    return flags;
}

DaguTrace MakeTrace(const EntryArgs &a)
{
    DebugUtil::InitFromBootArgs();
    UINT32 explicitGpuMask = 0;
    if (a.diag == 1 && !PE_parse_boot_argn("dagu-log-gpu", &explicitGpuMask, sizeof(explicitGpuMask))) {
        DebugUtil::SetLevel(TAG_GPU, MASK_ALL);
    }
    return DaguTrace(KernelSink, nullptr, MakeFlags(a), KernelSpin, nullptr);
}

} // namespace

/* 设备对象必须**活到内核结束**：StartEngine() 会把它的地址发布给 IOKit 客户端
 * （`gDevice = &device`），而客户端可能在启动后几十秒才调用。三件东西都放内核堆
 * （故意不释放：与内核同生命周期）。 */
extern "C" INT32 dagu_gpu_start_run(void)
{
    const EntryArgs args = ParseArgs();
    DaguTrace *trace = new DaguTrace(MakeTrace(args));
    A650Board *board = new A650Board();
    GpuDevice *device = new GpuDevice(*board, *trace);
    if (!trace || !board || !device) return (INT32)Result::MemoryFailed;

    Result r = device->ProbeDevices();
    LOG_S_INFO(TAG_GPU, "start", "probe: %s\n", ResultName(r));
    if (r == Result::Ok) {
        r = device->Init();
        LOG_S_INFO(TAG_GPU, "start", "init: %s\n", ResultName(r));
    }
    if (r == Result::Ok) {
        r = device->StartGmu();
        LOG_S_INFO(TAG_GPU, "start", "gmu: %s\n", ResultName(r));
    }
    if (r == Result::Ok) {
        r = device->StartEngine();
        LOG_S_INFO(TAG_GPU, "start", "engine: %s\n", ResultName(r));
    }
    LOG_S_INFO(TAG_GPU, "start", "result=%s (device kept for the user client)\n", ResultName(r));
    return (INT32)r;
}


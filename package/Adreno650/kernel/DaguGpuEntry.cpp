/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Kernel entry points. They only parse boot args and drive GpuDevice; no
 * register access happens here (all I/O belongs to the layer objects). */
#include "A650Board.h"
#include "DaguTrace.h"
#include "GpuDevice.h"
#include "DebugUtil/DebugUtil.h"

extern "C" {
/* 官方声明见 pexpert/pexpert.h:347（boolean_t = int）。
 * 按官方类型写：若 IOKit 头把 pexpert.h 拉进来，只差返回值的同名 extern "C"
 * 声明会编译失败（BOOL=bool vs boolean_t）。 */
int PE_parse_boot_argn(const char *arg_string, void *arg_ptr, int max_arg);
}

namespace {

using namespace dagu_gpu;

VOID KernelSink(VOID *, const CHAR8 *line)
{
    LOG_VERBOSE(TAG_GPU, GPU_TRACE, "%s\n", line);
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
    /* 模块默认掩码：I/W/E 常开，V/D 由 boot-arg 单独打开（全 0 起步是通用约定）。 */
    DebugUtil::SetMasks(TAG_GPU, MASK_I | MASK_W | MASK_E, MASK_SUB_ALL);
    if (a.diag == 1) {
        /* dagu-gpu-diag=1 等价于旧的“全开”：诊断时把 V/D 也打开。 */
        DebugUtil::SetMasks(TAG_GPU, MASK_V | MASK_D | MASK_I | MASK_W | MASK_E, MASK_SUB_ALL);
    }
    /* 逐级 boot-arg 覆写（dagu-log-gpu-{v,d,i,w,e}）必须放在默认掩码之后。 */
    DebugUtil::ApplyBootArgs(TAG_GPU, MASK_ALL);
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

    LOG_INFO(TAG_GPU, GPU_START, "GPU bring-up start (probe -> init -> gmu -> engine)\n");
    const CHAR8 *stage = "probe";
    Result r = device->ProbeDevices();
    if (r == Result::Ok) {
        stage = "init";
        r = device->Init();
    }
    if (r == Result::Ok) {
        stage = "gmu";
        r = device->StartGmu();
    }
    if (r == Result::Ok) {
        stage = "engine";
        r = device->StartEngine();
    }
    if (r == Result::Ok) {
        LOG_INFO(TAG_GPU, GPU_START, "GPU bring-up ready: engine up, device kept for the user client\n");
    } else {
        LOG_ERROR(TAG_GPU, GPU_START, "GPU bring-up failed at %s: %s\n", stage, ResultName(r));
    }
    return (INT32)r;
}


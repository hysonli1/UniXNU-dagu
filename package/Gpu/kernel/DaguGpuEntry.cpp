/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Kernel entry points. They only parse boot args and drive GpuDevice; no
 * register access happens here (all I/O belongs to the layer objects). */
#include "A650Board.h"
#include "A650Memory.h"
#include "A650Smmu.h"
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
    if (a.diag == 1) DebugUtil::SetLevel(TAG_GPU, MASK_ALL);
    return DaguTrace(KernelSink, nullptr, MakeFlags(a), KernelSpin, nullptr);
}

} // namespace

extern "C" INT32 dagu_gpu_m1_run(void)
{
    const EntryArgs args = ParseArgs();
    DaguTrace trace = MakeTrace(args);
    A650Board board;
    GpuDevice device(board, trace);
    const Result r = device.Probe();
    LOG_S_INFO(TAG_GPU, "m1", "result=%s\n", ResultName(r));
    return (INT32)r;
}

extern "C" INT32 dagu_gpu_m2_run(void)
{
    const EntryArgs args = ParseArgs();
    DaguTrace trace = MakeTrace(args);
    A650Board board;
    GpuDevice device(board, trace);
    const Result r = device.ProbePower();
    LOG_S_INFO(TAG_GPU, "m2", "result=%s\n", ResultName(r));
    return (INT32)r;
}

/* 设备对象必须**活到内核结束**：StartEngine() 会把它的地址发布给 IOKit 客户端
 * （`gDevice = &device`），而客户端可能在启动后几十秒才调用。曾经这里用的是栈对象，
 * 函数返回后 board/trace/device 全部析构，`gDevice` 变成悬空指针 —— 真机表现是
 * 插件调用 GetTimestamp 时 `gDevice->cp_` 读到垃圾值 1、`ldr x8,[x0]` 数据异常 panic。
 *
 * 所以三件东西都放内核堆（故意不释放：与进程同生命周期）：
 *   board/trace 被 GpuDevice 以**引用**持有，也必须一起持久化。 */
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
    /* GMU 起来之后才轮到引擎：CP/ring。中断还没接，先把 CP 跑通。 */
    if (r == Result::Ok) {
        r = device->StartEngine();
        LOG_S_INFO(TAG_GPU, "start", "engine: %s\n", ResultName(r));
    }
    LOG_S_INFO(TAG_GPU, "start", "result=%s (device kept for the user client)\n", ResultName(r));
    return (INT32)r;
}

extern "C" INT32 dagu_gpu_smmuctx_run(void)
{
    const EntryArgs args = ParseArgs();
    DaguTrace trace = MakeTrace(args);
    A650Board board;
    GpuDevice device(board, trace);
    Result r = device.ProbePower();
    if (r != Result::Ok || !device.Io()) {
        LOG_S_INFO(TAG_GPU, "ctx", "power failed: %s\n", ResultName(r));
        return (INT32)r;
    }
    A650Memory mem;
    GpuPlatformData data = device.Data();
    r = mem.GmuDomainAlloc(data);
    if (r != Result::Ok) return (INT32)r;
    A650Smmu smmu(*device.Io(), data);
    INT32 mark = 0;
    PE_parse_boot_argn("dagu-gpu-mark", &mark, sizeof(mark));
    smmu.SetBreakpoint(mark == 1);
    r = smmu.Start();
    if (r == Result::Ok) {
        const GpuRegion regions[4] = {mem.Icache(), mem.Dummy(), mem.Log(), mem.Hfi()};
        for (const GpuRegion &region : regions) {
            r = smmu.Map(region.iova, region.pa, region.bytes);
            if (r != Result::Ok) break;
        }
    }
    if (r == Result::Ok) r = smmu.InitContext();
    for (UINT32 i = 0; i < 6; i++) {
        LOG_S_INFO(TAG_GPU, "ctx", "SMR[%u]=0x%x S2CR[%u]=0x%x\n", i,
                   device.Io()->Read(Window::Smmu, 0x800 + i * 4), i,
                   device.Io()->Read(Window::Smmu, 0xc00 + i * 4));
    }
    LOG_S_INFO(TAG_GPU, "ctx", "CB0 SCTLR=0x%x TTBCR=0x%x TTBR0=0x%x\n",
               device.Io()->Read(Window::Smmu, 0x8000), device.Io()->Read(Window::Smmu, 0x8030),
               device.Io()->Read(Window::Smmu, 0x8020));
    LOG_S_INFO(TAG_GPU, "ctx", "result=%s\n", ResultName(r));
    smmu.Stop();
    mem.Free();
    return (INT32)r;
}

extern "C" INT32 dagu_gpu_smr_run(void)
{
    const EntryArgs args = ParseArgs();
    DaguTrace trace = MakeTrace(args);
    A650Board board;
    GpuDevice device(board, trace);
    Result r = device.ProbePower();
    if (r == Result::Ok && device.Io()) {
        A650Smmu smmu(*device.Io(), device.Data());
        r = smmu.Start();
        if (r == Result::Ok) {
            r = smmu.LinuxStyleProbe();
            LOG_S_INFO(TAG_GPU, "smr", "linux-flow result=%s\n", ResultName(r));
        }
        if (r == Result::Ok) {
            const Result r0 = smmu.VerifySmrWritable(0);
            const Result r5 = smmu.VerifySmrWritable(5);
            const Result s0 = smmu.VerifyS2crWritable(0);
            const Result th = smmu.VerifySmrWithTbuHalt();
            LOG_S_INFO(TAG_GPU, "smr", "checks smr0=%s smr5=%s s2cr0=%s tbu_halt_smr=%s\n",
                       ResultName(r0), ResultName(r5), ResultName(s0), ResultName(th));
            r = (r0 == Result::Ok && r5 == Result::Ok && s0 == Result::Ok &&
                 th == Result::Ok) ? Result::Ok : Result::SmmuFailed;
        }
    }
    LOG_S_INFO(TAG_GPU, "smr", "result=%s\n", ResultName(r));
    return (INT32)r;
}


/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Publish / platform domain: ABI, StatusPage seqlock, UserClient, Publish, DebugTrace v2 + CRC,
 * Diag, GpuDevice, board, power, IRQ, GMU, ZAP, memory.
 *
 * Split out of the former tests/gpu_host_tests.cpp (Phase 3, pure structure move);
 * every case and assertion is unchanged.
 */
#include "test_common.h"

namespace dagu_gpu {
/* Query/GetDeviceInfo 的 ABI 默认值（services/A650Publish.cpp，内核与 host 两个
 * 构建都编译）。这里就地声明，不为一个 host 测试改产品头。 */
VOID FillDeviceInfoAbi(abi::DeviceInfo *out);
} // namespace dagu_gpu

static VOID AdapterCallsKit()
{
    /* Zeroed registers: the kit must report a power failure instead of pretending. */
    MockIo io;
    A650Power power(io);
    Check(power.CxOn() == Result::PowerFailed, "A650Power reports kit failure");
    Check(power.ClocksOn() == Result::PowerFailed, "clocks require CX");
}

static VOID PlatformDataLoader()
{
    GpuPlatformData data{};
    Check(LoadA650PlatformData(&data) == Result::Ok, "M1 loader succeeds without firmware");
    Check(data.Validate() == Result::FirmwareFailed, "Validate still rejects missing firmware");
    Check(data.base[(UINT32)Window::Gmu] == 0x03d6a000u, "GMU base from DTS");
    Check(data.base[(UINT32)Window::Gpucc] == 0x03d90000u, "GPUCC base from DTS");
    Check(data.gfx_level_words == 11 && data.gfx_level[0] == 0 && data.gfx_level[10] == 416, "gfx level table from cmd-db");
    Check(data.mx_level_words == 9 && data.mx_level[1] == 16 && data.mx_level[8] == 416, "mx level table from cmd-db");
    Check(data.bcm[1] == 0x50004 && data.bcm[3] == 0x50074, "BCM addresses from cmd-db");
    Check(data.gfx_count == 8 && data.gfx[7].freq_khz == 670000 && data.gfx[7].rpmh_level == 320,
          "8 GPU OPPs from the DTS table");
    Check(data.mx_count == 2 && data.cx_count == 2, "2 GMU OPPs");
    Check(data.perf_index == 7u, "default GPU perf index is the top 670 MHz OPP");
}

static VOID DeviceInfoAbiDefaults()
{
    abi::DeviceInfo info{};
    info.ubwc_version = 0xdeadbeefu;
    info.reserved = 0xdeadbeefu;
    FillDeviceInfoAbi(&info);
    Check(info.chip_id == 0x06050002u, "DeviceInfo chip_id is the DTS ADRENO_CHIPID");
    Check(info.gmem_bytes == 0x120000u && info.gmem_base == 0,
          "DeviceInfo GMEM is the a650 1152 KiB window");
    Check(info.va_start == A650BoArena::WindowStart() &&
              info.va_size == A650BoArena::WindowBytes(),
          "DeviceInfo exposes the arena's mappable VA window");
    Check(info.uche_trap_base == 0x1fffffffff000ull, "DeviceInfo UCHE trap base matches hw_init");
    Check(info.highest_bank_bit == 16 && info.ubwc_swizzle == 6 && info.macrotile_mode == 1,
          "DeviceInfo reports the A650 UBWC geometry");
    Check(info.ubwc_version == 4u, "DeviceInfo reports UBWC 4.0 (ubwc_version=4, not 0)");
    Check(info.flags == abi::kDeviceClientIova && info.reserved == 0,
          "DeviceInfo flags/reserved are canonical");
    FillDeviceInfoAbi(nullptr);
    Check(true, "FillDeviceInfoAbi tolerates a null out-pointer");
}

static VOID TraceAndBreakpoint()
{
    static CHAR8 line[256];
    auto sink = [](VOID *cookie, const CHAR8 *text) {
        (VOID)cookie;
        std::snprintf((CHAR8 *)cookie, 256, "%s", text);
    };
    static UINT32 spins;
    auto spin = [](VOID *) { spins++; };
    GpuTraceFlags flags;
    flags.diag = true;
    flags.breakpoint_tag = "power-cx";
    DaguTrace trace(sink, line, flags, spin, nullptr);

    trace.Report("power-cx", Result::Ok);
    Check(std::strstr(line, "node=power-cx") != nullptr, "trace reports node tag");
    trace.Breakpoint("power-cx");
    Check(spins == 1, "matching tag breaks once");
    trace.Breakpoint("clocks");
    Check(spins == 1, "other tag does not break");
}

static VOID ProbeDevicesOrder()
{
    MockBoard board;
    RecordingTrace trace;
    GpuDevice device(board, trace);
    Check(device.ProbeDevices() == Result::Ok, "probe devices returns Ok");
    Check(board.io && board.io->mapped, "probe maps windows");
    Check(board.smmu && board.smmu->probed, "smmu probe called");
    Check(board.gmu && board.gmu->probed, "gmu probe called");
    Check(board.irq && board.irq->configured && board.irq->requested, "irq requested disabled");
    Check(board.power == nullptr, "probe does not power on");
    device.Stop();
}

static VOID InitOrder()
{
    MockBoard board;
    RecordingTrace trace;
    GpuDevice device(board, trace);
    Check(device.Init() == Result::Argument, "init before probe rejected");
    Check(device.ProbeDevices() == Result::Ok, "probe before init");
    Check(device.Init() == Result::Ok, "init returns Ok");
    Check(board.gmu->firmware_prealloc, "firmware prealloc called");
    Check(board.memory && board.memory->gmu_domain, "gmu domain alloc called");
    Check(board.gmu->hfi_inited, "hfi init called");
    Check(board.irq->fault_inited, "fault detect init called");
    Check(board.power == nullptr, "init does not power on");
    device.Stop();
}

static VOID StartGmuOrder()
{
    MockBoard board;
    RecordingTrace trace;
    GpuDevice device(board, trace);
    Check(device.ProbeDevices() == Result::Ok, "start-gmu probe");
    Check(device.Init() == Result::Ok, "start-gmu init");
    Check(device.StartGmu() == Result::Ok, "start-gmu returns Ok");
    Check(board.power->cx_gdsc && board.power->gmu_clocks, "cx gdsc then gmu clocks");
    Check(board.smmu->started && board.smmu->inited, "smmu started + context");
    Check(board.smmu->maps == 4, "four gmu regions mapped");
    Check(board.gmu->cold_boot, "monolithic gmu cold boot called");
    Check(board.gmu->memory_attached, "gmu memory attached");
    Check(board.gmu->oob && board.gmu->oob_enable, "oob set");
    Check(board.smmu->inited, "start-gmu programs smmu context");
    device.Stop();
}

static VOID StartGmuFwTimeout()
{
    MockBoard board;
    RecordingTrace trace;
    GpuDevice device(board, trace);
    Check(device.ProbeDevices() == Result::Ok, "timeout probe");
    Check(device.Init() == Result::Ok, "timeout init");
    board.gmu->cold_boot_result = Result::Timeout;
    Check(device.StartGmu() == Result::Timeout, "cold boot timeout propagates");
    Check(!board.gmu->oob, "stops before oob");
    device.Stop();
}

static VOID StartEngineOrder()
{
    MockBoard board;
    RecordingTrace trace;
    GpuDevice device(board, trace);
    Check(device.ProbeDevices() == Result::Ok, "start-engine probe");
    Check(device.Init() == Result::Ok, "start-engine init");
    Check(device.StartEngine() == Result::Ok, "start-engine returns Ok");
    Check(board.smmu->started, "smmu start called");
    Check(board.irq->enabled, "irq enabled");
    Check(board.cp->inited && board.cp->ring, "cp init + ring start");
    Check(board.cp->self_tested, "cp self-test runs before zap");
    Check(board.irq->polled, "irq status polled after self-test");
    /* M6：真中断的接线分两步——Enable() 只 attach + mask，Start() 才解 mask，
     * 而且必须在 cp SelfTest() 之后（自检本身会发一个带 IRQ 位的 CACHE_FLUSH_TS）。 */
    Check(board.irq->started, "irq Start() unmasks after the cp self-test");
    Check(board.cp->self_test_order < board.irq->start_order,
          "irq Start() runs after cp SelfTest()");
    Check(dagu_gpu::AcceleratorPublished(), "publish is called and idempotent");
    Check(board.zap->loaded, "zap loaded");
    /* Stop() 会 delete irq，所以只能用全局计数验 Release 被调过（board.irq 已悬空）。 */
    const UINT32 releases = gMockIrqReleases;
    device.Stop();
    Check(gMockIrqReleases == releases + 1u,
          "Stop() releases the irq before the window is deleted");
}

static VOID StartEngineZapFails()
{
    MockBoard board;
    RecordingTrace trace;
    GpuDevice device(board, trace);
    Check(device.ProbeDevices() == Result::Ok, "zap-fail probe");
    Check(device.Init() == Result::Ok, "zap-fail init");
    /* ZAP 缺失/不可用按"非安全模式继续"处理，不再致命。 */
    board.zap->load_result = Result::Unsupported;
    Check(device.StartEngine() == Result::Ok, "zap unavailable continues non-secure");
    /* 真正的错误仍然要冒泡。 */
    board.zap->load_result = Result::MemoryFailed;
    Check(device.StartEngine() == Result::MemoryFailed, "real zap failure propagates");
    device.Stop();
}

static VOID BootArgsAndIo()
{
    /* SK-04：A650BootArgs（结构化 boot-arg 解析器）已删除——真正的 boot arg 读取
     * 走 PE_parse_boot_argn（见 kernel/DaguGpuStubs.cpp）。这里只保留 I/O 窗口用例。 */
    GpuPlatformData data = MockData();
    A650Io io(FakeMap, nullptr);
    Check(io.Map(data) == Result::Ok, "io map");
    io.Write(Window::Gmu, 0x10, 0xdeadbeef);
    Check(io.Read(Window::Gmu, 0x10) == 0xdeadbeef, "io write/read");
    Check(io.Read(Window::Gmu, 0x1000) == 0, "io bounds read");
    Check(io.LastError() == Result::Argument, "io error recorded");
    io.ClearError();
    Check(io.LastError() == Result::Ok, "io error cleared");
    io.Write(Window::Gmu, 0x1000, 1);
    io.Unmap();
    Check(io.WindowFor(Window::Gmu).base == nullptr, "io unmap");
}

static VOID A650MemoryRegions()
{
    A650Memory mem;
    GpuPlatformData data = MockData();
    Check(mem.GmuDomainAlloc(data) == Result::Ok, "memory allocate");

    /* Kit contract (A650GmuConfigValidate): the GMU icache region must sit at
     * IOVA 0x4000, be at least 0x10000 bytes, 4K aligned and inside the GMU's
     * 16 MiB window. The exact size is the allocator's choice, so only the
     * contract is asserted: aligned, and large enough for the firmware cache. */
    const GpuRegion &icache = mem.Icache();
    Check(icache.cpu != nullptr && icache.pa != 0, "icache is backed");
    Check(icache.iova == 0x4000ull, "icache iova is the kit's GMU cache IOVA");
    Check((icache.bytes & 0xfffull) == 0, "icache is 4K aligned");
    Check(icache.bytes >= 0x10000u, "icache covers the firmware cache");
    Check(icache.iova + icache.bytes <= 0x1000000ull, "icache fits the GMU 16 MiB window");

    /* The dummy page is fixed by the kit; log/HFI are exactly 16 KiB because
     * their sizes are programmed into the firmware, but their IOVAs are free. */
    /* dummy 的 iova 由 kit 固定；大小取 16 KiB（同型机工作实现），
     * 固件的共享内存探测会往 0x60000000 起始处写 4 个字。 */
    /* icache 必须给满 0xFFC000（0x4000..0x1000000）：固件会访问 cache 区高位，
     * 给 2 MiB 时实测 far=0xA4A1E0 触发 translation fault。这里的断言以前只查
     * ">= 0x10000"，旧值也能过，正是那次真机故障漏网的原因。 */
    Check(mem.Icache().iova == 0x4000ull && mem.Icache().bytes == 0xFFC000ull &&
          mem.Icache().iova + mem.Icache().bytes == 0x1000000ull,
          "icache is exactly 16MiB-16KiB ending at 0x1000000");
    Check(mem.Dummy().iova == 0x60000000ull && mem.Dummy().bytes >= 0x1000u,
          "dummy page at the kit's dummy IOVA");
    Check(mem.Log().bytes == 0x4000u && mem.Hfi().bytes == 0x4000u,
          "log/hfi are the kit's 16 KiB");
    const BOOL log_before_hfi = mem.Log().iova + mem.Log().bytes <= mem.Hfi().iova;
    const BOOL hfi_before_log = mem.Hfi().iova + mem.Hfi().bytes <= mem.Log().iova;
    Check((log_before_hfi || hfi_before_log) &&
              (mem.Log().iova & 0xfffull) == 0 && (mem.Hfi().iova & 0xfffull) == 0,
          "log/hfi iovas are disjoint and 4K aligned");

    Check(mem.Clean(mem.Hfi()) == Result::Ok, "host clean ok");
    mem.Free();
    Check(mem.Icache().cpu == nullptr, "memory free");
}

static VOID A650LayoutContract()
{
    using namespace dagu_gpu;
    Check(layout::kIcacheIova == 0x4000ull, "icache iova is 0x4000");
    Check(layout::kIcacheIova + layout::kIcacheBytes == 0x1000000ull,
          "icache covers up to 16 MiB (fw far 0xa4a1e0 must be inside)");
    Check(layout::kIcacheBytes == 0xFFC000, "icache size is 0xFFC000 exactly");
    Check(layout::kDummyIova == 0x60000000ull && layout::kLogIova == 0x60004000ull &&
          layout::kHfiIova == 0x60008000ull, "gmu data regions are contiguous 16 KiB slots");
    Check((layout::kSqeIova >> 30) == 1ull, "cp buffers live in L1[1] (proven translatable)");
    Check(layout::kSqeBytes == 0x13000 && layout::kRingBytes == 0x8000 &&
          layout::kMemptrsBytes == 0x1000 && layout::kScratchBytes == 0x1000,
          "cp buffer sizes match the allocation sites");

    Check(regs::kCpRbBase == 0x800 && regs::kCpRbWptr == 0x807 && regs::kCpSqeCntl == 0x808,
          "cp ring/sq registers");
    Check(regs::kRbbmInt0Mask == 0x038 && regs::kRbbmInt0Status == 0x201,
          "rbbm interrupt registers");
    Check(regs::kCpIntStatus == 0x823 && regs::kCpHwFault == 0x821, "cp status registers");
}

/* ---- 组：出口日志降噪分类（service/A650LogPolicy.h）-----------------------
 * v108 真机 klog 里 4,256 行刷屏的根因是「正常的非阻塞 fence 轮询被当成错误打印」。
 * 这里钉住分类边界：只有 WaitFence + timeout_ns == 0 + kIOReturnTimeout 才允许把
 * 出口日志降到 DEBUG；阻塞等待超时、其他方法、其他返回码一律不许静音。 */
static VOID A650LogPolicyWaitFencePoll()
{
    using namespace dagu_gpu;
    const UINT32 kTimeout = kIOReturnTimeoutValue;
    const UINT32 kOtherError = 0xe00002c2u;   /* 任意非 timeout 的 IOReturn */

    abi::WaitFence poll{};
    poll.fence = 7;
    poll.timeout_ns = 0;
    Check(IsPureWaitFencePoll(abi::kMethodWaitFence, &poll, sizeof poll, kTimeout),
          "log policy: non-blocking WaitFence timeout is quiet");
    Check(!IsPureWaitFencePoll(abi::kMethodWaitFence, &poll, sizeof poll, kOtherError),
          "log policy: WaitFence with any other error code stays loud");
    Check(!IsPureWaitFencePoll(abi::kMethodWaitFence, &poll, sizeof poll, 0u),
          "log policy: successful WaitFence is never classified as a poll timeout");

    abi::WaitFence blocking{};
    blocking.fence = 7;
    blocking.timeout_ns = 1;
    Check(!IsPureWaitFencePoll(abi::kMethodWaitFence, &blocking, sizeof blocking, kTimeout),
          "log policy: blocking WaitFence timeout (timeout_ns > 0) stays WARN/ERROR");

    /* selector 0 复用入口：输入 = {魔数, kMethodWaitFence} + WaitFence。 */
    struct TunneledWaitFence {
        UINT32 magic;
        UINT32 method;
        abi::WaitFence wait;
    } tunnel{};
    tunnel.magic = kTunnelMagic;
    tunnel.method = abi::kMethodWaitFence;
    tunnel.wait.fence = 9;
    tunnel.wait.timeout_ns = 0;
    Check(IsPureWaitFencePoll(0u, &tunnel, sizeof tunnel, kTimeout),
          "log policy: tunneled non-blocking WaitFence poll is quiet");
    Check(!IsPureWaitFencePoll(0u, &tunnel, sizeof tunnel, kOtherError),
          "log policy: tunneled WaitFence with another error stays loud");

    tunnel.wait.timeout_ns = 5;
    Check(!IsPureWaitFencePoll(0u, &tunnel, sizeof tunnel, kTimeout),
          "log policy: tunneled blocking wait stays loud");
    tunnel.wait.timeout_ns = 0;

    tunnel.method = abi::kMethodGetTimestamp;
    Check(!IsPureWaitFencePoll(0u, &tunnel, sizeof tunnel, kTimeout),
          "log policy: tunneled other method stays loud");
    tunnel.method = abi::kMethodWaitFence;

    tunnel.magic = 0x12345678u;
    Check(!IsPureWaitFencePoll(0u, &tunnel, sizeof tunnel, kTimeout),
          "log policy: selector 0 without the tunnel magic is not unwrapped");

    /* 长度口径必须与 DAGU_ABI_IN 的严格检查一致：长度不对是 ABI 问题，不许静音。 */
    Check(!IsPureWaitFencePoll(abi::kMethodWaitFence, &poll, sizeof poll - 4u, kTimeout),
          "log policy: short WaitFence input stays loud (ABI length check)");
    Check(!IsPureWaitFencePoll(abi::kMethodWaitFence, &tunnel, sizeof tunnel, kTimeout),
          "log policy: tunnel-shaped input on a direct WaitFence call is not unwrapped");
    Check(!IsPureWaitFencePoll(abi::kMethodWaitFence, nullptr, 0, kTimeout),
          "log policy: null input stays loud");
}

/* M6：A650Irq 的生命周期契约（host 构建：没有中断控制器，Enable/Start 都降级为
 * 轮询并返回 Ok，但寄存器边必须有据：Release 必须把 GPU 侧 0x38 写成 0）。 */
static VOID A650IrqLifecycle()
{
    MockIo io;
    A650Irq irq(io);
    Check(irq.Configure(MockData(), true) == Result::Ok, "irq configure accepts a mapped GPU window");
    Check(irq.Enable() == Result::Ok, "irq enable returns Ok (host: polling fallback)");
    Check(!irq.Attached(), "host build attaches no SPI");
    Check(irq.IrqCount() == 0, "IrqCount() is 0 without a controller");
    Check(irq.Start() == Result::Ok, "irq Start() drains and returns Ok on host");
    Check(!irq.Masked(), "host build owns no interrupt mask");
    irq.Release();
    BOOL mask_zeroed = false;
    for (const MockIo::WriteRec &w : io.writes) {
        if (w.w == Window::Gpu && w.off == regs::kRbbmInt0Mask * 4u && w.value == 0) mask_zeroed = true;
    }
    Check(mask_zeroed, "Release() zeroes RBBM_INT_0_MASK (0x38)");
}

/* GAP-25：A650Cp::Status() 的 faults 不再是恒定 0，而是 ISR 记账的
 * bit9 CP_HW_ERROR + bit23 RBBM_HANG_DETECT。 */
static VOID A650CpStatusReportsIrqCounters()
{
    MockIo io;
    MockSmmu smmu;
    GpuPlatformData data{};
    A650Cp cp(io, smmu, data);
    GpuCp &iface = cp;
    UINT64 faults = 123, suspends = 123;

    iface.Status(&faults, &suspends);
    Check(faults == 0, "Status() reports no faults before any irq accounting");
    Check(suspends == 0, "Status() keeps suspends at 0 (no context-loss tracking)");

    __atomic_store_n(&irq::gIrqCpHwErrors, 3u, __ATOMIC_RELAXED);
    __atomic_store_n(&irq::gIrqHangs, 2u, __ATOMIC_RELAXED);
    iface.Status(&faults, &suspends);
    Check(faults == 5, "Status() sums CP hw errors and RBBM hangs");
    Check(suspends == 0, "Status() still reports no suspends");

    __atomic_store_n(&irq::gIrqCpHwErrors, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&irq::gIrqHangs, 0u, __ATOMIC_RELAXED);
}

/* 遥测出口 dagu_gpu_get_irq_stats()：串口 `[usb] GPU-IRQ: ...` 那行的唯一数据源，
 * 且必须容忍 NULL 参数（调用方可能只要其中几项）。 */
static VOID PublishIrqStatsExport()
{
    __atomic_store_n(&irq::gIrqAttached, 1u, __ATOMIC_RELAXED);
    __atomic_store_n(&irq::gIrqMasked, 1u, __ATOMIC_RELAXED);
    __atomic_store_n(&irq::gIrqCount, 7u, __ATOMIC_RELAXED);
    __atomic_store_n(&irq::gIrqFenceWakes, 5u, __ATOMIC_RELAXED);
    __atomic_store_n(&irq::gIrqSleeps, 4u, __ATOMIC_RELAXED);
    __atomic_store_n(&irq::gIrqCpHwErrors, 1u, __ATOMIC_RELAXED);
    __atomic_store_n(&irq::gIrqHangs, 2u, __ATOMIC_RELAXED);
    __atomic_store_n(&irq::gIrqSeen, 0x00100400u, __ATOMIC_RELAXED);

    UINT32 attached = 0, masked = 0, count = 0, wakes = 0, sleeps = 0, errs = 0, hangs = 0, seen = 0;
    dagu_gpu_get_irq_stats(&attached, &masked, &count, &wakes, &sleeps, &errs, &hangs, &seen);
    Check(attached == 1u && masked == 1u, "irq stats export: wiring state");
    Check(count == 7u && wakes == 5u && sleeps == 4u, "irq stats export: traffic counters");
    Check(errs == 1u && hangs == 2u && seen == 0x00100400u, "irq stats export: fault counters + seen bits");

    dagu_gpu_get_irq_stats(nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr);
    Check(true, "irq stats export tolerates NULL out-pointers");

    __atomic_store_n(&irq::gIrqAttached, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&irq::gIrqMasked, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&irq::gIrqCount, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&irq::gIrqFenceWakes, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&irq::gIrqSleeps, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&irq::gIrqCpHwErrors, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&irq::gIrqHangs, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&irq::gIrqSeen, 0u, __ATOMIC_RELAXED);
}

/* DebugUtil v2 契约：默认全静默、SetMask/SetMasks/Enable 可逆、子模块位相互独立，
 * 且控制台命令解析（log.level / log.status / log.list / log.enable）真的能改到 eff。 */
static constexpr size_t kLogOutCap = 2048;
static VOID TestDebugUtilV2()
{
    /* 默认 eff 全 0：模块尚未 SetMask 前一切受控日志静默。 */
    BOOL allZero = true;
    for (UINT32 m = 0; m < (UINT32)MODULE_MAX; ++m) {
        for (UINT32 l = 0; l < (UINT32)LVL_COUNT; ++l) {
            if (DebugUtil::eff[m][l] != 0) allZero = false;
        }
    }
    Check(allZero, "DebugUtil eff starts all zero (silent by default)");
    Check(DebugUtil::ShouldLog<TAG_GPU>(LVL_D, GPU_BO) == false,
          "ShouldLog is false before any mask is set");

    /* SetMask 单级别：只点亮请求的那一级与子模块位。 */
    DebugUtil::SetMask(TAG_GPU, LVL_I, DEBUGUTIL_SUB_BIT(GPU_PUBLISH));
    Check(DebugUtil::ShouldLog<TAG_GPU>(LVL_I, GPU_PUBLISH), "SetMask enables its level+submodule");
    Check(!DebugUtil::ShouldLog<TAG_GPU>(LVL_I, GPU_BO), "SetMask is submodule specific");
    Check(!DebugUtil::ShouldLog<TAG_GPU>(LVL_D, GPU_PUBLISH), "SetMask does not leak to other levels");

    /* SetMasks 批量：按 levelMask 一次点亮多级，其它级别保持不动。 */
    DebugUtil::SetMasks(TAG_GPU, MASK_D | MASK_E,
                         DEBUGUTIL_SUB_BIT(GPU_BO) | DEBUGUTIL_SUB_BIT(GPU_UM));
    Check(DebugUtil::ShouldLog<TAG_GPU>(LVL_D, GPU_BO) && DebugUtil::ShouldLog<TAG_GPU>(LVL_E, GPU_BO),
          "SetMasks sets every requested level");
    Check(DebugUtil::ShouldLog<TAG_GPU>(LVL_D, GPU_UM), "SetMasks honours the submodule mask");
    Check(!DebugUtil::ShouldLog<TAG_GPU>(LVL_D, GPU_SMMU), "SetMasks does not set unrequested bits");
    Check(DebugUtil::ShouldLog<TAG_GPU>(LVL_I, GPU_PUBLISH), "SetMasks leaves other levels untouched");

    /* 子模块位独立过滤：开 GPU_SMMU 不得连带放行 GPU_BO；LVL_D 不影响 LVL_E。 */
    DebugUtil::SetMask(TAG_GPU, LVL_D, DEBUGUTIL_SUB_BIT(GPU_SMMU));
    Check(DebugUtil::ShouldLog<TAG_GPU>(LVL_D, GPU_SMMU), "GPU_SMMU passes when enabled");
    DebugUtil::SetMask(TAG_GPU, LVL_D, DEBUGUTIL_SUB_BIT(GPU_BO));
    Check(!DebugUtil::ShouldLog<TAG_GPU>(LVL_D, GPU_SMMU),
          "replacing the D mask drops the previous GPU_SMMU bit");
    Check(DebugUtil::ShouldLog<TAG_GPU>(LVL_D, GPU_BO), "GPU_BO passes on its own bit");
    DebugUtil::SetMask(TAG_GPU, LVL_E, DEBUGUTIL_SUB_BIT(GPU_UM));
    Check(DebugUtil::ShouldLog<TAG_GPU>(LVL_E, GPU_UM) &&
              !DebugUtil::ShouldLog<TAG_GPU>(LVL_D, GPU_UM),
          "LVL_D does not affect LVL_E");
    Check(DebugUtil::GetMask(TAG_GPU, LVL_D) == DEBUGUTIL_SUB_BIT(GPU_BO),
          "GetMask reports the saved (not effective) mask");

    /* Enable(false) 清空 eff 但保留 saved_；Enable(true) 原样恢复。 */
    DebugUtil::Enable(false);
    Check(!DebugUtil::IsEnabled(), "Enable(false) flips the global switch");
    BOOL cleared = true;
    for (UINT32 m = 0; m < (UINT32)MODULE_MAX; ++m) {
        for (UINT32 l = 0; l < (UINT32)LVL_COUNT; ++l) {
            if (DebugUtil::eff[m][l] != 0) cleared = false;
        }
    }
    Check(cleared, "Enable(false) clears every effective mask");
    Check(!DebugUtil::ShouldLog<TAG_GPU>(LVL_E, GPU_UM), "ShouldLog is off while disabled");

    /* 关闭期间的 SetMask 只写 saved_，不点亮 eff；重新 Enable 后立即生效。 */
    DebugUtil::SetMask(TAG_GPU, LVL_W, DEBUGUTIL_SUB_BIT(GPU_CLIENT));
    Check(!DebugUtil::ShouldLog<TAG_GPU>(LVL_W, GPU_CLIENT),
          "SetMask while disabled does not turn the bit on");
    DebugUtil::Enable(true);
    Check(DebugUtil::IsEnabled(), "Enable(true) flips the switch back");
    Check(DebugUtil::ShouldLog<TAG_GPU>(LVL_W, GPU_CLIENT), "Enable(true) restores masks set while disabled");
    Check(DebugUtil::ShouldLog<TAG_GPU>(LVL_D, GPU_BO), "Enable(true) restores earlier masks too");

    /* HandleCommand：输出回调与命令解析。 */
    static CHAR8 outBuf[kLogOutCap];
    outBuf[0] = '\0';
    auto sink = [](VOID *ctx, const CHAR8 *str) {
        CHAR8 *dst = (CHAR8 *)ctx;
        const size_t used = std::strlen(dst);
        if (str != nullptr && used + 1 < kLogOutCap) {
            std::snprintf(dst + used, kLogOutCap - used, "%s", str);
        }
    };
    Check(DebugUtil::HandleCommand("log.level gpu d 0x200", sink, outBuf), "HandleCommand accepts log.level");
    Check(std::strstr(outBuf, "[log] ok:") != nullptr, "log.level echoes an ok line");
    Check(DebugUtil::GetMask(TAG_GPU, LVL_D) == 0x200ull, "log.level wrote the requested mask");

    outBuf[0] = '\0';
    Check(DebugUtil::HandleCommand("log.status gpu", sink, outBuf) && std::strstr(outBuf, "[log] enabled=") != nullptr,
          "log.status reports the global switch");
    Check(std::strstr(outBuf, "gpu") != nullptr, "log.status echoes the module row");

    outBuf[0] = '\0';
    Check(DebugUtil::HandleCommand("log.list gpu", sink, outBuf) &&
              std::strstr(outBuf, "[log] GPU (gpu) sub-modules") != nullptr,
          "log.list enumerates the sub-modules");
    Check(std::strstr(outBuf, "[12] publish") != nullptr, "log.list prints bit numbers and names");

    outBuf[0] = '\0';
    Check(DebugUtil::HandleCommand("log.enable 0", sink, outBuf) && !DebugUtil::IsEnabled(),
          "log.enable 0 disables logging");
    outBuf[0] = '\0';
    Check(DebugUtil::HandleCommand("log.enable 1", sink, outBuf) && DebugUtil::IsEnabled(),
          "log.enable 1 re-enables logging");

    /* 裸 log（非 log.* 命令）必须交回调用方。 */
    Check(!DebugUtil::HandleCommand("log", sink, outBuf), "bare 'log' is not a log.* command");
    Check(!DebugUtil::HandleCommand("reboot", sink, outBuf), "foreign command is rejected");

    /* 收尾：把本次用例改过的 GPU 掩码清零，不影响后续用例。 */
    DebugUtil::SetMasks(TAG_GPU, MASK_ALL, MASK_SUB_NONE);
}


/* DebugTrace 契约（v2）：40 B 定宽事件、默认关闭、开关可逆、环形覆盖、Snapshot 旧→新、
 * 读侧不输出半个事件，且 trace.* 串口命令真的能改到 enabled/dump。
 * v2 的机读出口是 DumpPage（定宽 86 B 的 E 行 + CRC16），host 侧 dagu-trace.py 按
 * 40 B 步进切片，所以字节布局与页头字段在这里钉死。 */
static constexpr size_t kTraceOutCap = 8192;
/* 一页 160 条 E 行 ≈ 13.8 KiB + 头尾；留足余量给 DumpPage 用例。 */
static constexpr size_t kTracePageOutCap = 24576;

/* 与 DebugTrace.cpp 的 Crc16Ccitt 逐位一致（poly=0x1021、init=0xFFFF、MSB first）。 */
static UINT16 TestCrc16Ccitt(UINT16 crc, const CHAR8 *s, size_t len)
{
    for (size_t i = 0; i < len; ++i) {
        crc = (UINT16)(crc ^ (UINT16)((UINT16)(UINT8)s[i] << 8));
        for (UINT32 bit = 0; bit < 8u; ++bit) {
            crc = (crc & 0x8000u) ? (UINT16)((UINT16)(crc << 1) ^ 0x1021u)
                                  : (UINT16)(crc << 1);
        }
    }
    return crc;
}

static VOID TestDebugTrace()
{
    Check(sizeof(TraceEvent) == 40, "TraceEvent stays 40 B (4096 slots = 160 KiB)");
    Check(kTraceCapacity == 4096u, "trace ring capacity is 4096 entries");
    Check(offsetof(TraceEvent, seq) == 36 && offsetof(TraceEvent, ticks) == 0 &&
              offsetof(TraceEvent, arg0) == 8 && offsetof(TraceEvent, durUs) == 16,
          "TraceEvent keeps the host decoder's byte offsets (+0/+8/+16/+36)");
    Check(kTracePageMax == 160u, "a dump page is capped at 160 events");

    /* 默认关闭：IsEnabled false，Record 不分配槽。 */
    DebugTrace::Clear();
    DebugTrace::Enable(false);
    Check(!DebugTrace::IsEnabled(), "DebugTrace starts disabled");
    DebugTrace::Record(TAG_GPU, (UINT32)GPU_TRACE, 0xdead, 0, 0xdead);
    Check(DebugTrace::GetTotalCount() == 0, "Record while disabled records nothing");

    /* 时钟：tick 单调、换算不出 0（host 时钟是纳秒，1 us 级差值至少能换算出值）。 */
    const UINT64 t0 = DebugTrace::NowTicks();
    for (volatile UINT32 spin = 0; spin < 200000u; ++spin) { }
    const UINT64 t1 = DebugTrace::NowTicks();
    Check(t1 >= t0, "NowTicks is monotonic");
    Check(DebugTrace::TicksToUs(t1 - t0) < 1000000u, "TicksToUs converts a bounded delta");

    /* 打开后按序打点：序号递增、字段原样保留。 */
    DebugTrace::Enable(true);
    Check(DebugTrace::IsEnabled(), "Enable(true) turns the ring on");
    for (UINT32 i = 0; i < 8; ++i) {
        DebugTrace::Record(TAG_GPU, (UINT32)GPU_TRACE, 0x100 + i, i * 10u, (UINT64)i);
    }
    Check(DebugTrace::GetTotalCount() == 8u, "GetTotalCount tracks recorded events");

    TraceEvent snap[8];
    const UINT32 n = DebugTrace::Snapshot(snap, 8);
    Check(n == 8u, "Snapshot returns every recorded event");
    BOOL ordered = true;
    for (UINT32 i = 0; i < n; ++i) {
        if (i > 0 && snap[i].seq != snap[i - 1].seq + 1u) ordered = false;
        if (snap[i].eventId != 0x100 + i) ordered = false;
        if (snap[i].durUs != i * 10u) ordered = false;
        if (snap[i].arg0 != (UINT64)i) ordered = false;
        if (snap[i].mod != (UINT16)TAG_GPU) ordered = false;
        if (snap[i].sub != (UINT16)GPU_TRACE) ordered = false;
        if (snap[i].seq == 0u) ordered = false;
    }
    Check(ordered, "Snapshot exports old-to-new with every field intact");
    Check(DebugTrace::Snapshot(snap, 3) == 3u, "Snapshot honours maxEntries");
    Check(DebugTrace::Snapshot(snap, 3) && snap[2].eventId == 0x107,
          "Snapshot keeps the newest entries when capped");
    Check(DebugTrace::Snapshot(nullptr, 8) == 0u, "Snapshot(null) is a no-op");

    /* 环形覆盖：写满 + 溢出后计数封顶，导出的是最近 512 条。 */
    DebugTrace::Clear();
    Check(DebugTrace::GetTotalCount() == 0, "Clear drops every event");
    Check(DebugTrace::Snapshot(snap, 8) == 0u, "Snapshot after Clear is empty");

    for (UINT32 i = 0; i < kTraceCapacity + 50u; ++i) {
        DebugTrace::Record(TAG_GPU, (UINT32)GPU_TRACE, i, 0, (UINT64)i);
    }
    Check(DebugTrace::GetTotalCount() == kTraceCapacity, "count saturates at capacity");

    static TraceEvent big[kTraceCapacity];
    Check(DebugTrace::Snapshot(big, kTraceCapacity) == kTraceCapacity,
          "Snapshot exports the full ring");
    Check(big[kTraceCapacity - 1].eventId == kTraceCapacity + 49u,
          "the newest event survives the wrap-around");
    Check(big[0].eventId == 50u, "the oldest surviving event is the first overwritten slot");
    BOOL wrapped = true;
    for (UINT32 i = 1; i < kTraceCapacity; ++i) {
        if (big[i].seq != big[i - 1].seq + 1u) wrapped = false;
    }
    Check(wrapped, "ring order stays contiguous across the wrap-around");

    /* 关闭保留内容：trace.off 后仍可 dump 已记录的事件。 */
    DebugTrace::Enable(false);
    Check(DebugTrace::GetTotalCount() == kTraceCapacity, "Enable(false) keeps the ring contents");

    /* Dump：头 + 每条 "#<seq> +<us>us <MOD>::<sub> ev=... dur=... arg=0x..."。 */
    static CHAR8 outBuf[kTraceOutCap];
    outBuf[0] = '\0';
    auto sink = [](VOID *ctx, const CHAR8 *str) {
        CHAR8 *dst = (CHAR8 *)ctx;
        const size_t used = std::strlen(dst);
        if (str != nullptr && used + 1 < kTraceOutCap) {
            std::snprintf(dst + used, kTraceOutCap - used, "%s", str);
        }
    };
    DebugTrace::Dump(4, sink, outBuf);
    Check(std::strstr(outBuf, "[trace] enabled=0 cap=4096 count=4096 shown=4") != nullptr,
          "Dump prints the summary header");
    Check(std::strstr(outBuf, "GPU::trace ev=") != nullptr, "Dump resolves module/submodule names");
    Check(std::strstr(outBuf, "arg=0x%llx") == nullptr, "Dump does not leak a raw format string");

    /* 控制台命令：trace.* 改状态，log.* 行为不受影响。 */
    outBuf[0] = '\0';
    Check(DebugUtil::HandleCommand("trace.on", sink, outBuf), "HandleCommand accepts trace.on");
    Check(DebugTrace::IsEnabled() && std::strstr(outBuf, "[trace] ok: enabled=1") != nullptr,
          "trace.on enables the ring and echoes ok");

    outBuf[0] = '\0';
    Check(DebugUtil::HandleCommand("trace.status", sink, outBuf) &&
              std::strstr(outBuf, "[trace] v=2 enabled=1 cap=4096 count=4096") != nullptr,
          "trace.status reports enabled/cap/count");

    outBuf[0] = '\0';
    Check(DebugUtil::HandleCommand("trace.dump 2", sink, outBuf) &&
              std::strstr(outBuf, "shown=2") != nullptr,
          "trace.dump N limits the printed events");

    outBuf[0] = '\0';
    Check(DebugUtil::HandleCommand("trace.dump 9999", sink, outBuf) &&
              std::strstr(outBuf, "shown=4096") != nullptr,
          "trace.dump clamps N to the ring capacity");

    /* ---- v2 机读分页 DumpPage：页头 + 定宽 E 行 + CRC16 尾 ----
     * 这是 host 侧 dagu-trace.py 的解码入口：脚本按 40 B 步进切片、按 E 行定宽
     * (86 B) 解析、并校验尾行的 CRC16。三件事都在这里钉住。 */
    static CHAR8 pageBuf[kTracePageOutCap];
    static size_t pageLen;
    pageLen = 0;
    pageBuf[0] = '\0';
    /* 无捕获 lambda 可以直接用文件级 static（不需要 capture）。 */
    auto pageSink = [](VOID *, const CHAR8 *str) {
        if (str == nullptr) return;
        const size_t n = std::strlen(str);
        if (pageLen + n + 1u >= kTracePageOutCap) return;
        std::memcpy(pageBuf + pageLen, str, n);
        pageLen += n;
        pageBuf[pageLen] = '\0';
    };

    DebugTrace::DumpPage(0u, 0u, pageSink, nullptr);   /* (0,0) = 从环内最老开始、满页 */
    Check(std::strstr(pageBuf, "[trace] page v=2 cap=4096 freq=") != nullptr,
          "DumpPage prints the v2 page header");
    Check(std::strstr(pageBuf, " first=51 n=160 ") != nullptr,
          "DumpPage starts at the oldest live seq and plans a full page");
    Check(std::strstr(pageBuf, "total=4146 lost=50 dropped=0") != nullptr,
          "DumpPage header carries total/lost/dropped");

    /* 逐行累计 CRC16：覆盖 E 行原文（含 '\n'、不含 '\r'），与尾行比对。 */
    {
        UINT16 crc = 0xFFFFu;
        UINT32 lines = 0;
        UINT32 badWidth = 0;
        UINT32 tailN = 0xffffffffu;
        UINT32 tailCrc = 0xffffffffu;
        size_t pos = 0;
        while (pos < pageLen) {
            const CHAR8 *nl = std::strchr(pageBuf + pos, '\n');
            if (nl == nullptr) break;
            const size_t len = (size_t)(nl - (pageBuf + pos)) + 1u;   /* 含 '\n' */
            if (pageBuf[pos] == 'E' && pageBuf[pos + 1] == ' ') {
                crc = TestCrc16Ccitt(crc, pageBuf + pos, len);
                if (len != 86u) ++badWidth;
                ++lines;
            } else if (std::strncmp(pageBuf + pos, "[trace] end n=", 14) == 0) {
                unsigned n = 0, c = 0;
                if (std::sscanf(pageBuf + pos, "[trace] end n=%u crc=0x%x", &n, &c) == 2) {
                    tailN = n;
                    tailCrc = c;
                }
            }
            pos += len;
        }
        Check(lines == 160u, "DumpPage emits exactly one page of E lines");
        Check(badWidth == 0u, "every E line is the fixed 86-byte record the decoder slices on");
        Check(tailN == 160u, "the page tail reports the printed count");
        Check(tailCrc == (UINT32)crc, "the tail CRC16 matches the E lines byte-for-byte");
    }

    /* 分页续读：脚本按 first+n 往后走，第二页必须正好从 211 开始。 */
    pageLen = 0;
    pageBuf[0] = '\0';
    DebugTrace::DumpPage(211u, 0u, pageSink, nullptr);
    Check(std::strstr(pageBuf, " first=211 n=160 ") != nullptr,
          "DumpPage continues at first + n");

    /* 钳位：firstSeq 比环内最老的还老 ⇒ 上钳到最老；count > 160 ⇒ 上钳到一页。 */
    pageLen = 0;
    pageBuf[0] = '\0';
    DebugTrace::DumpPage(1u, 4096u, pageSink, nullptr);
    Check(std::strstr(pageBuf, " first=51 n=160 ") != nullptr,
          "DumpPage clamps an over-old firstSeq and an oversized count");

    /* 串口入口：trace.dump <first> <count> 必须走 v2 分页（不是人读格式）。 */
    pageLen = 0;
    pageBuf[0] = '\0';
    Check(DebugUtil::HandleCommand("trace.dump 211 2", pageSink, nullptr) &&
              std::strstr(pageBuf, " first=211 n=2 ") != nullptr &&
              std::strstr(pageBuf, "[trace] end n=2 crc=0x") != nullptr,
          "trace.dump <first> <count> routes to the v2 paged encoder");

    outBuf[0] = '\0';
    Check(DebugUtil::HandleCommand("trace.clear", sink, outBuf) &&
              DebugTrace::GetTotalCount() == 0 && std::strstr(outBuf, "[trace] ok: cleared") != nullptr,
          "trace.clear empties the ring");

    outBuf[0] = '\0';
    Check(DebugUtil::HandleCommand("trace.off", sink, outBuf) && !DebugTrace::IsEnabled(),
          "trace.off disables the ring");

    outBuf[0] = '\0';
    Check(DebugUtil::HandleCommand("trace.help", sink, outBuf) &&
              std::strstr(outBuf, "trace.dump [N]") != nullptr,
          "trace.help lists the trace commands");

    Check(DebugUtil::HandleCommand("trace.nope", sink, outBuf), "unknown trace.* is consumed");
    Check(!DebugUtil::HandleCommand("log", sink, outBuf), "bare 'log' still falls through");
    Check(!DebugUtil::HandleCommand("reboot", sink, outBuf), "foreign command still rejected");
    outBuf[0] = '\0';
    Check(DebugUtil::HandleCommand("log.status gpu", sink, outBuf) &&
              std::strstr(outBuf, "[log] enabled=") != nullptr,
          "log.status keeps working next to trace.*");

    /* 收尾：恢复默认关闭态，不影响后续用例。 */
    DebugTrace::Enable(false);
    DebugTrace::Clear();
    Check(DebugTrace::GetTotalCount() == 0 && !DebugTrace::IsEnabled(), "trace ring is back to idle");
}

/* 8) 状态页（方法 21 / IOConnectMapMemory64('STAT')）：魔数 + seqlock 偶版本号 +
 *    fence 发布 + 单调水位。用户态只认偶数 seq 的快照，所以这条契约错一位就是
 *    "显示端读到半帧"或"永远看不到进度"。 */
static VOID A650StatusPageSeqlock()
{
    Check(abi::kStatusPageType == 0x53544154u, "v116 stat: the mapping type is 'STAT'");
    Check(abi::kStatusPageMagic == 0x41445253u, "v116 stat: the page magic is 'ADRS'");
    Check(abi::kStatusPageVer == 1u, "v116 stat: the page version is 1");
    Check(sizeof(abi::SharedStatus) == 64u, "v116 stat: the shared line is exactly 64 B");
    Check(abi::kParamsStatusPage == 32u && abi::kParamsSubmitManifest == 8u &&
              abi::kParamsSubmitManifestSeed == 16u,
          "v116 stat: the three v116 capability bits are 8/16/32 (no overlap)");
    Check((abi::kStatusPageType & 0x00ffffffu) == 0x00544154u,
          "v116 stat: 'STAT' keeps the official low-24-bit ASCII layout");

    static abi::SharedStatus page;
    std::memset(&page, 0, sizeof(page));
    page.magic = (UINT32)abi::kStatusPageMagic;
    page.version = (UINT32)abi::kStatusPageVer;

    PublishStatusSnapshot(&page, abi::kStatusIrqRetire, 7u, 5u, 2u, 1u);
    Check(page.seq == 2u && (page.seq & 1u) == 0u,
          "v116 stat: a completed publish leaves an even seqlock value");
    Check(page.magic == (UINT32)abi::kStatusPageMagic &&
              page.version == (UINT32)abi::kStatusPageVer,
          "v116 stat: publishing a snapshot never rewrites magic/version");
    Check(page.flags == (UINT32)abi::kStatusIrqRetire,
          "v116 stat: the retire flag is published");
    Check(page.submitted == 7u && page.global_retired == 5u,
          "v116 stat: submitted/retired fences are published");
    Check(page.ring_retired[0] == 5u && page.ring_retired[1] == 0u,
          "v116 stat: ring 0 mirrors the retired watermark, ring 1 is parked at 0");
    Check(page.fault_epoch == 2u && page.suspends == 1u && page.recovery_epoch == 0u,
          "v116 stat: fault/suspend epochs are published (no recovery channel yet)");

    PublishStatusSnapshot(&page, abi::kStatusPoisoned, 9u, 9u, 3u, 0u);
    Check(page.seq == 4u && (page.seq & 1u) == 0u,
          "v116 stat: every publish advances seq by exactly 2 (odd is only a transient)");
    Check(page.flags == (UINT32)abi::kStatusPoisoned && page.submitted == 9u &&
              page.global_retired == 9u,
          "v116 stat: the second snapshot replaces every payload field");
    Check(page.fault_epoch == 3u && page.suspends == 0u,
          "v116 stat: counters are not sticky across snapshots");

    /* 去重水位的用户态形态：同一个 retired 反复发布不会倒退。 */
    PublishStatusSnapshot(&page, 0u, 9u, 9u, 0u, 0u);
    Check(page.seq == 6u && page.global_retired == 9u,
          "v116 stat: republishing the same watermark keeps it monotonic");
    PublishStatusSnapshot(nullptr, 0u, 0u, 0u, 0u, 0u);   /* 未分配状态页 = 空操作 */
    Check(page.seq == 6u, "v116 stat: a null status page is a safe no-op");
}

/* 10) Trace v2：v116 新增的 4 条事件 ID 能 Record、能进定宽分页 dump、CRC 通过。
 *     TraceEvents.def 是内核与 host 解码器共用的唯一真源，编号漂移等于让历史 dump 说谎。 */
static VOID TestTraceV116Events()
{
    Check(sizeof(TraceEvent) == 40u, "v116 trace: a slot stays 40 B");
    Check((UINT32)TraceEv_GPU_CLIENT_RetirePass == 0x08u,
          "v116 trace: GPU_CLIENT/RetirePass is 0x08");
    Check((UINT32)TraceEv_GPU_CLIENT_StatusPagePub == 0x09u,
          "v116 trace: GPU_CLIENT/StatusPagePub is 0x09");
    Check((UINT32)TraceEv_GPU_BO_CacheMaintSkip == 0x16u,
          "v116 trace: GPU_BO/CacheMaintSkip is 0x16");
    Check((UINT32)TraceEv_GPU_CP_CpTableSwitch == 0x36u,
          "v116 trace: GPU_CP/CpTableSwitch is 0x36");
    /* 号段不重叠（同子模块内），否则解码器无法区分。 */
    Check((UINT32)TraceEv_GPU_CLIENT_RetirePass != (UINT32)TraceEv_GPU_CLIENT_BoAlloc &&
              (UINT32)TraceEv_GPU_CLIENT_StatusPagePub != (UINT32)TraceEv_GPU_CLIENT_RetirePass &&
              (UINT32)TraceEv_GPU_CP_CpTableSwitch != (UINT32)TraceEv_GPU_CP_FenceWait &&
              (UINT32)TraceEv_GPU_BO_CacheMaintSkip != (UINT32)TraceEv_GPU_BO_Free,
          "v116 trace: the new ids do not collide with the existing v115 events");

    DebugTrace::Clear();
    DebugTrace::Enable(true);
    TRACE_MARK(TAG_GPU, GPU_CLIENT, TraceEv_GPU_CLIENT_RetirePass, 42ull);
    TRACE_MARK(TAG_GPU, GPU_CLIENT, TraceEv_GPU_CLIENT_StatusPagePub, 7ull);
    TRACE_MARK(TAG_GPU, GPU_BO, TraceEv_GPU_BO_CacheMaintSkip, 9ull);
    TRACE_MARK(TAG_GPU, GPU_CP, TraceEv_GPU_CP_CpTableSwitch, 0x1234ull);
    Check(DebugTrace::GetTotalCount() == 4u,
          "v116 trace: all four v116 events are recorded");

    TraceEvent snap[4]{};
    Check(DebugTrace::Snapshot(snap, 4) == 4u, "v116 trace: the four events snapshot back");
    Check(snap[0].mod == (UINT16)TAG_GPU && snap[0].sub == (UINT16)GPU_CLIENT &&
              snap[0].eventId == (UINT16)TraceEv_GPU_CLIENT_RetirePass &&
              snap[0].arg0 == 42ull,
          "v116 trace: RetirePass keeps its module/sub/id/arg");
    Check(snap[1].sub == (UINT16)GPU_CLIENT &&
              snap[1].eventId == (UINT16)TraceEv_GPU_CLIENT_StatusPagePub,
          "v116 trace: StatusPagePub keeps its module/sub/id");
    Check(snap[2].sub == (UINT16)GPU_BO &&
              snap[2].eventId == (UINT16)TraceEv_GPU_BO_CacheMaintSkip,
          "v116 trace: CacheMaintSkip keeps its module/sub/id");
    Check(snap[3].sub == (UINT16)GPU_CP &&
              snap[3].eventId == (UINT16)TraceEv_GPU_CP_CpTableSwitch &&
              snap[3].arg0 == 0x1234ull,
          "v116 trace: CpTableSwitch keeps its module/sub/id/arg");
    Check(snap[1].seq == snap[0].seq + 1u && snap[2].seq == snap[1].seq + 1u &&
              snap[3].seq == snap[2].seq + 1u,
          "v116 trace: the four events stay in one contiguous sequence");

    /* v2 分页 dump：E 行定宽 86 B + 尾行 CRC16。 */
    static CHAR8 pageBuf[kTracePageOutCap];
    static size_t pageLen;
    pageLen = 0;
    pageBuf[0] = '\0';
    auto pageSink = [](VOID *, const CHAR8 *str) {
        if (str == nullptr) return;
        const size_t n = std::strlen(str);
        if (pageLen + n + 1u >= kTracePageOutCap) return;
        std::memcpy(pageBuf + pageLen, str, n);
        pageLen += n;
        pageBuf[pageLen] = '\0';
    };
    DebugTrace::DumpPage(0u, 0u, pageSink, nullptr);
    Check(std::strstr(pageBuf, "[trace] page v=2 cap=4096 freq=") != nullptr,
          "v116 trace: the paged dump header is v2");
    Check(std::strstr(pageBuf, " n=4 ") != nullptr,
          "v116 trace: the page plans the four recorded events");
    {
        UINT16 crc = 0xFFFFu;
        UINT32 lines = 0;
        UINT32 badWidth = 0;
        UINT32 tailN = 0xffffffffu;
        UINT32 tailCrc = 0xffffffffu;
        size_t pos = 0;
        while (pos < pageLen) {
            const CHAR8 *nl = std::strchr(pageBuf + pos, '\n');
            if (nl == nullptr) break;
            const size_t len = (size_t)(nl - (pageBuf + pos)) + 1u;
            if (pageBuf[pos] == 'E' && pageBuf[pos + 1] == ' ') {
                crc = TestCrc16Ccitt(crc, pageBuf + pos, len);
                if (len != 86u) ++badWidth;
                ++lines;
            } else if (std::strncmp(pageBuf + pos, "[trace] end n=", 14) == 0) {
                unsigned n = 0, c = 0;
                if (std::sscanf(pageBuf + pos, "[trace] end n=%u crc=0x%x", &n, &c) == 2) {
                    tailN = n;
                    tailCrc = c;
                }
            }
            pos += len;
        }
        Check(lines == 4u, "v116 trace: the page prints exactly the four v116 events");
        Check(badWidth == 0u, "v116 trace: every v116 event stays an 86-byte E line");
        Check(tailN == 4u, "v116 trace: the tail reports the printed count");
        Check(tailCrc == (UINT32)crc, "v116 trace: the tail CRC16 matches the v116 E lines");
    }
    DebugTrace::Enable(false);
    DebugTrace::Clear();
}

/* 显示端用的就是这三行声明（../UniXNU/drivers/GopFramebuffer/NativeLegacyDisplay.cpp:310-312，
 * 脚本侧弱桩在 scripts/dagu/dagu-gop-display.py:176-178），逐字照抄：
 * 强定义在 services/A650Publish.cpp，参数类型差一个就覆盖不到 weak_import 弱桩、
 * 显示端会一直走 2 ms 轮询 —— 所以这里按**同样的签名**调用一次。 */
extern "C" void native_adreno_register_display_wake(void (*cb)(void *ctx), void *ctx);
extern "C" void native_adreno_arm_display_watch(uint32_t r0Target, uint32_t r1Target,
                                                uint32_t globalTarget, bool useSurface);
extern "C" void native_adreno_disarm_display_watch(void);

namespace dagu_gpu {
/* v118：`dagu-gpu-retire-flush` 的判定（定义在 services/A650Publish.cpp，两个构建都编译）。
 * 这个 TU 只钉契约，所以就地声明，不为一个 host 测试去改产品头。 */
VOID RetireSetFlushEnabled(BOOL on);
BOOL RetireFlushEnabled();
BOOL RetireShouldPreflush(BOOL timed_out, UINT32 pending);
} // namespace dagu_gpu

/* 11) v118（1/2）：display fence-watch —— 强符号 + 无锁 one-shot 状态机。
 *
 * 这一组测的是**产品代码**（A650Publish.cpp 的强符号 + kernel/irq/A650Irq.cpp 的状态机），
 * 不是把逻辑抄一遍：签名一漂、one-shot 一漏、回绕判据一改错，这里立刻红。
 * 覆盖：未注册不崩、达到目标恰好一次、未达不触发、disarm 后不触发、Dekker 已达立即触发、
 * UINT32 回绕、unregister 后不触发、surface 目标归一化、dagu-gpu-display-wake=0 退化、
 * 中毒/恢复强唤醒、读不到可信进度。 */
static UINT32 sWakeHits;
static UINT32 sFakeRetired;

static VOID CountWake(void *ctx)
{
    UINT32 *n = static_cast<UINT32 *>(ctx);
    if (n) ++(*n);
}

static BOOL FakeRetiredReader(UINT32 *retired)
{
    if (retired) *retired = sFakeRetired;
    return true;
}

static BOOL NoRetiredReader(UINT32 *retired)
{
    (void)retired;
    return false;
}

static VOID V118DisplayFenceWatch()
{
    using namespace dagu_gpu;

    /* ---- 0) 谁都没注册：arm / 通知 / 强唤醒 / disarm 全都不许崩 ---- */
    irq::SetRetiredFenceReader(nullptr);
    sWakeHits = 0;
    native_adreno_disarm_display_watch();
    irq::ArmDisplayWatch(5u, 0u, 5u, false);
    irq::NotifyDisplayFenceWatch(5u);
    irq::ForceDisplayFenceWatch();
    Check(sWakeHits == 0u, "v118 watch: no registered callback means no delivery, and no crash");
    native_adreno_disarm_display_watch();

    /* ---- 1) register + arm + 达到目标 => 恰好一次（one-shot）---- */
    sWakeHits = 0;
    native_adreno_register_display_wake(&CountWake, &sWakeHits);
    irq::SetRetiredFenceReader(&FakeRetiredReader);
    sFakeRetired = 10u;
    native_adreno_arm_display_watch(0u, 0u, 20u, false);   /* 目标 20，硬件只到 10 */
    Check(sWakeHits == 0u, "v118 watch: arming above the retired watermark does not fire");
    irq::NotifyDisplayFenceWatch(19u);
    Check(sWakeHits == 0u, "v118 watch: a notify below the target does not fire");
    irq::NotifyDisplayFenceWatch(20u);
    Check(sWakeHits == 1u, "v118 watch: reaching the target fires exactly once");
    irq::NotifyDisplayFenceWatch(21u);
    irq::NotifyDisplayFenceWatch(99u);
    Check(sWakeHits == 1u, "v118 watch: one arm yields at most one callback (one-shot)");

    /* ---- 2) disarm 之后不许再触发 ---- */
    native_adreno_arm_display_watch(0u, 0u, 30u, false);
    native_adreno_disarm_display_watch();
    irq::NotifyDisplayFenceWatch(30u);
    irq::NotifyDisplayFenceWatch(0xffffffffu);
    Check(sWakeHits == 1u, "v118 watch: a disarmed watch never fires");

    /* ---- 3) Dekker 已达检测：arm 时硬件早就越过目标 -> 立刻触发 ---- */
    sWakeHits = 0;
    sFakeRetired = 100u;
    native_adreno_arm_display_watch(0u, 0u, 100u, false);
    Check(sWakeHits == 1u, "v118 watch: arming below the retired watermark fires immediately");
    irq::NotifyDisplayFenceWatch(100u);
    Check(sWakeHits == 1u, "v118 watch: the Dekker fire also consumes the arm (one-shot)");

    /* ---- 4) UINT32 回绕安全：(INT32)(retired - target) >= 0 才是"已到达" ---- */
    sWakeHits = 0;
    sFakeRetired = 0u;                        /* CP 的号已经绕回 0 */
    native_adreno_arm_display_watch(0u, 0u, 0xffffffffu, false);
    Check(sWakeHits == 1u, "v118 watch: fence wrap-around counts as reached (0 >= 0xffffffff)");
    native_adreno_disarm_display_watch();
    /* 反方向（retired 真的落后）：差值是负数，绝不放行。 */
    sWakeHits = 0;
    sFakeRetired = 50u;
    native_adreno_arm_display_watch(0u, 0u, 100u, false);
    Check(sWakeHits == 0u, "v118 watch: a retired value behind the target does not fire");
    irq::NotifyDisplayFenceWatch(50u);
    Check(sWakeHits == 0u, "v118 watch: a behind watermark never satisfies the target");
    native_adreno_disarm_display_watch();

    /* ---- 5) surface 模式：单环，r0 == 0 时退回 globalTarget ---- */
    sWakeHits = 0;
    sFakeRetired = 9u;
    native_adreno_arm_display_watch(0u, 0u, 10u, true);    /* r0 = 0 => 目标是 global 10 */
    Check(sWakeHits == 0u, "v118 watch: surface mode with r0 = 0 uses the global target");
    irq::NotifyDisplayFenceWatch(10u);
    Check(sWakeHits == 1u, "v118 watch: the surface watch fires on the global watermark");
    /* r0 给出时以 r0 为准（ring1 目标在单环上没有意义）。 */
    sWakeHits = 0;
    native_adreno_arm_display_watch(50u, 1u, 40u, true);
    irq::NotifyDisplayFenceWatch(45u);
    Check(sWakeHits == 0u, "v118 watch: surface mode waits for r0, not the global watermark");
    irq::NotifyDisplayFenceWatch(50u);
    Check(sWakeHits == 1u, "v118 watch: surface mode fires when r0 is reached");
    /* 两个目标都是 0 = 没有可等的目标：不投递（让显示端 2 ms 定时器兜底）。 */
    sWakeHits = 0;
    native_adreno_arm_display_watch(0u, 0u, 0u, true);
    irq::NotifyDisplayFenceWatch(0xffffffffu);
    Check(sWakeHits == 0u,
          "v118 watch: no target means no delivery (the display timer is the fallback)");
    native_adreno_disarm_display_watch();

    /* ---- 6) 中毒/恢复强唤醒：已 armed 的 watch 必须被摘下来 ---- */
    sWakeHits = 0;
    sFakeRetired = 1u;
    native_adreno_arm_display_watch(0u, 0u, 1000u, false);
    Check(sWakeHits == 0u, "v118 watch: the poisoned-path arm waits first");
    irq::ForceDisplayFenceWatch();
    Check(sWakeHits == 1u, "v118 watch: a forced wake delivers an armed watch");
    irq::ForceDisplayFenceWatch();
    Check(sWakeHits == 1u, "v118 watch: the forced wake obeys one-shot too");

    /* ---- 7) unregister 之后不许再触发 ---- */
    sWakeHits = 0;
    native_adreno_arm_display_watch(0u, 0u, 2u, false);
    native_adreno_register_display_wake(nullptr, nullptr);
    irq::NotifyDisplayFenceWatch(2u);
    irq::ForceDisplayFenceWatch();
    Check(sWakeHits == 0u, "v118 watch: unregistering stops every later delivery");

    /* ---- 8) dagu-gpu-display-wake=0：arm 退化为 no-op（回上游 2 ms 定时器）---- */
    sWakeHits = 0;
    native_adreno_register_display_wake(&CountWake, &sWakeHits);
    irq::SetDisplayWakeEnabled(false);
    sFakeRetired = 500u;
    native_adreno_arm_display_watch(0u, 0u, 500u, false);  /* 已达也不许投递 */
    irq::NotifyDisplayFenceWatch(500u);
    Check(sWakeHits == 0u, "v118 watch: dagu-gpu-display-wake=0 turns arm into a no-op");
    irq::SetDisplayWakeEnabled(true);
    irq::NotifyDisplayFenceWatch(500u);
    Check(sWakeHits == 0u, "v118 watch: the switch-off arm left nothing armed behind");

    /* ---- 9) 读不到可信进度时必须明说"不知道"，已达到判据本身要回绕安全 ---- */
    UINT32 got = 12345u;
    irq::SetRetiredFenceReader(&NoRetiredReader);
    Check(!irq::ReadRetiredFence(&got) && got == 12345u,
          "v118 watch: an unready/poisoned CP reports no trustworthy retired value");
    irq::SetRetiredFenceReader(&FakeRetiredReader);
    sFakeRetired = 7u;
    Check(irq::ReadRetiredFence(&got) && got == 7u,
          "v118 watch: the reader hook supplies the hardware retired fence");
    Check(irq::FenceReached(5u, 5u) && !irq::FenceReached(4u, 5u) &&
              irq::FenceReached(0u, 0xffffffffu),
          "v118 watch: the reached predicate is inclusive and wrap-safe");

    /* 收尾：还原注册与钩子，别把状态漏给后面的用例。 */
    native_adreno_register_display_wake(nullptr, nullptr);
    irq::SetRetiredFenceReader(nullptr);
    irq::DisarmDisplayWatch();
}

/* 12) v118（1/2）：`dagu-gpu-retire-flush` 的契约 —— 默认 0（关掉 ISR 唤醒路径上的
 *     1.30 ms 急切预刷），=1 完整恢复 v117。host 进程里没人写过这个开关，所以第一次读
 *     必须是 false，这就是"默认关"的内核契约在 host 侧的镜像。 */
static VOID V118RetireFlushSwitch()
{
    using namespace dagu_gpu;
    Check(!RetireFlushEnabled(), "v118 retire: the eager preflush is off by default (flush=0)");
    Check(!RetireShouldPreflush(false, 0u) && !RetireShouldPreflush(false, 95u),
          "v118 retire: flush=0 skips the preflush on an IRQ wake below the high water");
    Check(RetireShouldPreflush(false, 96u) && RetireShouldPreflush(false, 128u),
          "v118 retire: flush=0 still backstops at the 96/128 high water");
    Check(RetireShouldPreflush(true, 0u),
          "v118 retire: flush=0 still backstops on the 20 ms idle tick");
    RetireSetFlushEnabled(true);
    Check(RetireFlushEnabled(), "v118 retire: the switch can be turned on");
    Check(RetireShouldPreflush(false, 0u) && RetireShouldPreflush(true, 0u),
          "v118 retire: flush=1 restores the v117 eager preflush on every wake");
    RetireSetFlushEnabled(false);
    Check(!RetireFlushEnabled() && !RetireShouldPreflush(false, 0u),
          "v118 retire: flipping the switch back restores the default contract");
}

VOID RunPublishTests()
{
    AdapterCallsKit();
    PlatformDataLoader();
    DeviceInfoAbiDefaults();
    TraceAndBreakpoint();
    ProbeDevicesOrder();
    InitOrder();
    StartGmuOrder();
    StartGmuFwTimeout();
    StartEngineOrder();
    StartEngineZapFails();
    BootArgsAndIo();
    A650MemoryRegions();
    A650LayoutContract();
    A650LogPolicyWaitFencePoll();
    A650IrqLifecycle();
    A650CpStatusReportsIrqCounters();
    PublishIrqStatsExport();
    TestDebugUtilV2();
    TestDebugTrace();
    A650StatusPageSeqlock();
    TestTraceV116Events();
    V118DisplayFenceWatch();
    V118RetireFlushSwitch();
}

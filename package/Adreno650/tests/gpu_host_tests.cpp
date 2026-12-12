/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* M0 host tests: the stage runner must be ordered, stop on failure, and unwind. */
#include "A650Accelerator.h"
#include "A650Abi.h"
#include "A650BoArena.h"
#include "A650Cp.h"
#include "A650Irq.h"
#include "A650IrqShared.h"
#include "A650Layout.h"
#include "A650LogPolicy.h"
#include "A650Pm4.h"
#include "A650Regs.h"
#include "A650Io.h"
#include "DebugUtil/DebugUtil.h"
#include "DebugUtil/DebugTrace.h"
#include "A650PlatformData.h"
#include "A650Power.h"
#include "A650Smmu.h"
#include "A650SmmuFaultDump.h"
#include "A650SmmuPageTable.h"
#include "A650SmmuRegs.h"
#include "A650PtPool.h"
#include "A650Retire.h"
#include "A650StatusPage.h"
#include "A650Memory.h"
#include "DaguTrace.h"
#include "GpuDevice.h"
#include "GpuMock.h"
#include <cstddef>
#include <cstdio>
#include <cstring>

/* DebugUtil asks the kernel boot-arg parser for "debug-point-value". Host builds
 * have no PE, so the parser must answer "not present" (0) and must not write through
 * the value pointer. This is the host stand-in for PE_parse_boot_argn (declared
 * extern "C" by DebugUtil.cpp). 返回类型用官方 `boolean_t` 的同一类型 int：
 * arm64 XNU 的 boolean_t 就是 typedef int（mach/arm/boolean.h:70），不是 unsigned。 */
extern "C" int PE_parse_boot_argn(const CHAR8 *arg_string, VOID *arg_ptr, int max_len)
{
    (VOID)arg_string;
    (VOID)arg_ptr;
    (VOID)max_len;
    return false;
}

using namespace dagu_gpu;

/* 遥测出口（package/Adreno650/service/A650Publish.cpp）。真实消费方是
 * package/UsbDagu/DaguUsbCdc.cpp 的 weak_import；host 构建里它是强符号，
 * 所以这条用例验的就是串口那行统计的数据源本身。 */
extern "C" void dagu_gpu_get_irq_stats(UINT32 *attached, UINT32 *masked, UINT32 *count,
                                       UINT32 *wakes, UINT32 *sleeps, UINT32 *errs,
                                       UINT32 *hangs, UINT32 *seen);
/* v116 遥测出口（package/Adreno650/service/A650Publish.cpp）：host 构建必须存在、
 * 返回 false 并把每个槽清零（串口行照常打印，不允许打印上一轮的脏值）。 */
extern "C" BOOL dagu_gpu_get_v116_stats(UINT64 *cp_sw, UINT64 *cache_flushes,
                                        UINT64 *cache_skips, UINT64 *retire_jobs,
                                        UINT64 *status_pub, UINT32 *flags);

/* Register field masks for the SMMU and stage-2 assertions below. The values come
 * from the vendor arm-smmu-regs.h
 * (refs/dagu/Xiaomi_Kernel_OpenSource/drivers/iommu/arm-smmu-regs.h) and the ARM
 * VMSA VTCR layout: the tests pin the fields the driver owns and stay silent on
 * reserved/handoff bits, so an encoding detail cannot masquerade as a contract. */
namespace smmu_field {
constexpr UINT32 kSAcrCacheLock = 1u << 26;

constexpr UINT32 kScr0ClientPd = 1u << 0;
constexpr UINT32 kScr0Gfre = 1u << 1;
constexpr UINT32 kScr0Gfie = 1u << 2;
constexpr UINT32 kScr0GcfgFre = 1u << 4;
constexpr UINT32 kScr0GcfgFie = 1u << 5;
constexpr UINT32 kScr0BsuMask = 3u << 14;

constexpr UINT32 kSmrValid = 1u << 31;
constexpr UINT32 kSmrMaskShift = 16;
constexpr UINT32 kSmrMaskMask = 0x7fffu;
constexpr UINT32 kSmrIdMask = 0x7fffu;

constexpr UINT32 kS2crCbndxShift = 0;
constexpr UINT32 kS2crCbndxMask = 0xffu;
constexpr UINT32 kS2crTypeShift = 16;
constexpr UINT32 kS2crTypeMask = 0x3u;
constexpr UINT32 kS2crTypeTrans = 0u;
constexpr UINT32 kS2crTypeFault = 2u;


constexpr UINT32 kSctlrM = 1u << 0;
constexpr UINT32 kSctlrTre = 1u << 1;
constexpr UINT32 kSctlrAfe = 1u << 2;
constexpr UINT32 kSctlrCfre = 1u << 5;
constexpr UINT32 kSctlrCfie = 1u << 6;
constexpr UINT32 kSctlrCfcfg = 1u << 7;

/* ARM VMSA VTCR: T0SZ[5:0], SL0[7:6], IRGN0[9:8], ORGN0[11:10], SH0[13:12],
 * TG0[15:14] (0 = 4K), PS[18:16], RES1[31]. */
constexpr UINT32 kVtcrRes1 = 1u << 31;
constexpr UINT32 kVtcrT0szMask = 0x3fu;
constexpr UINT32 kVtcrSl0Shift = 6;
constexpr UINT32 kVtcrSl0Mask = 0x3u;
constexpr UINT32 kVtcrIrgn0Shift = 8;
constexpr UINT32 kVtcrIrgn0Mask = 0x3u;
constexpr UINT32 kVtcrOrgn0Shift = 10;
constexpr UINT32 kVtcrOrgn0Mask = 0x3u;
constexpr UINT32 kVtcrSh0Shift = 12;
constexpr UINT32 kVtcrSh0Mask = 0x3u;
constexpr UINT32 kVtcrTg0Shift = 14;
constexpr UINT32 kVtcrTg0Mask = 0x3u;
constexpr UINT32 kVtcrTg0_4k = 0u;
constexpr UINT32 kVtcrPsShift = 16;
constexpr UINT32 kVtcrPsMask = 0x7u;
} // namespace smmu_field
using namespace smmu_field;

static INT32 failures;

static VOID Check(BOOL ok, const CHAR8 *what)
{
    if (!ok) {
        std::printf("FAIL %s\n", what);
        failures++;
    }
}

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

static Result FakeMap(VOID *cookie, Window window, ADDRESS, BYTES bytes, volatile UINT8 **base)
{
    static UINT8 storage[(UINT32)Window::Count][0x10000];
    (VOID)cookie;
    if (bytes > sizeof(storage[0])) return Result::MapFailed;
    *base = storage[(UINT32)window];
    return Result::Ok;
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

static VOID A650SmmuStaticStart()
{
    GpuPlatformData data = MockData();
    data.bytes[(UINT32)Window::Smmu] = 0x10000;
    A650Io io(FakeMap, nullptr);
    Check(io.Map(data) == Result::Ok, "smmu io map");
    const UINT32 kSmr0Handoff = 0xdeadbeefu;
    /* ID0 = 0x4c017e06 是这块板读回的真实值（NUMSMRG = 6，无 EXIDS）；
     * ID2 = 0（IAS = OAS = 32 bit）：VTCR 必须从 ID 寄存器推导，不能写死。 */
    io.Write(Window::Smmu, 0x20, 0x4c017e06u);
    io.Write(Window::Smmu, 0x10, kSAcrCacheLock | 0x1u);   /* sACR with CACHE_LOCK */
    io.Write(Window::Smmu, 0x00, 0xffffffffu);             /* sCR0 all ones */
    io.Write(Window::Smmu, 0x800, kSmr0Handoff);           /* SMR0 handoff value */
    io.Write(Window::Smmu, 0x810, 0xdeadbeefu);            /* SMR4 handoff value */

    A650Smmu smmu(io, data);
    Check(smmu.Probe(data) == Result::Ok, "smmu probe");
    Check(smmu.Start() == Result::Ok, "smmu start");

    /* Start() contract: unlock the stream table, then program the global
     * configuration. Only the fields the driver owns are pinned. */
    Check((io.Read(Window::Smmu, 0x10) & kSAcrCacheLock) == 0, "sACR cache lock cleared");
    const UINT32 scr0 = io.Read(Window::Smmu, 0x00);
    Check((scr0 & kScr0ClientPd) == 0, "sCR0 clientpd cleared");
    const UINT32 faultIrqs = kScr0Gfre | kScr0Gfie | kScr0GcfgFre | kScr0GcfgFie;
    Check((scr0 & faultIrqs) == faultIrqs, "sCR0 fault irqs enabled");
    Check((scr0 & kScr0BsuMask) == 0, "sCR0 BSU cleared");
    Check(io.Read(Window::Smmu, 0x800) == kSmr0Handoff, "handoff SMR untouched before InitContext");

    Check(smmu.Map(0x60001000ull, 0x100000ull, 0x1000) == Result::Ok, "smmu map");
    Check(smmu.InitContext() == Result::Ok, "smmu init context");

    /* SMR/S2CR 契约（v115：4 条**带 mask** 的路由，对照 vendor DT 的
     * <&kgsl_smmu id mask>）：
     *   {0,0x401} → 0/1/0x400/0x401（gfx3d_user + TBU1 变体）
     *   {2,0x400} → 2/0x402（旧 6 条精确匹配里漏掉的一条）
     *   {4,0x400} → 4/0x404、{5,0x400} → 5/0x405（GMU；未拆分时回退 CB0）
     * MASK 位 0x400 是 TBU1 选择位，硬件匹配时忽略它（SMR = id | mask<<16），所以
     * 一条条目同时覆盖 TBU0 与 TBU1。S2CR 不能写 TYPE=BYPASS：本 SoC 家族固件上
     * BYPASS 读回也是 FAULT。 */
    const UINT32 routeIds[4] = {0u, 2u, 4u, 5u};
    const UINT32 routeMasks[4] = {0x401u, 0x400u, 0x400u, 0x400u};
    for (UINT32 i = 0; i < 4; i++) {
        const UINT32 smr = io.Read(Window::Smmu, 0x800 + i * 4);
        const UINT32 s2cr = io.Read(Window::Smmu, 0xc00 + i * 4);
        Check((smr & kSmrValid) != 0, "GMU SMR valid");
        Check((smr & kSmrIdMask) == routeIds[i], "SMR carries the vendor DT stream ID");
        Check(((smr >> kSmrMaskShift) & kSmrMaskMask) == routeMasks[i],
              "SMR carries the vendor DT mask (0x401 / 0x400)");
        Check(((s2cr >> kS2crTypeShift) & kS2crTypeMask) == kS2crTypeTrans, "stream uses TRANS");
        Check(((s2cr >> kS2crCbndxShift) & kS2crCbndxMask) == 0, "stream uses CB0 (no split)");
    }
    /* 这颗 SMMU 有 6 个 SMR 槽，v115 只用掉 4 条：剩下两个必须保持"不匹配 + FAULT"，
     * 否则未匹配的流会落进某个地址空间。 */
    for (UINT32 idx = 4; idx < 6; idx++) {
        Check((io.Read(Window::Smmu, 0x800 + idx * 4) & kSmrValid) == 0, "unused SMR slot is invalid");
        const UINT32 s2cr = io.Read(Window::Smmu, 0xc00 + idx * 4);
        Check(((s2cr >> kS2crTypeShift) & kS2crTypeMask) == kS2crTypeFault, "unused S2CR is FAULT");
    }

    /* 这台 SMMU 是 S1-only（ID0.S2TS=0、ID1.NUMS2CB=0），CBAR.Type 必须是
     * 1 = S1_TRANS_S2_BYPASS，值 0x1f300（与 ArmSmmu4K kit 编码一致）。 */
    const UINT32 cbar = io.Read(Window::Smmu, 0x1000);
    Check(((cbar >> 16) & 0x3u) == 1u, "CBAR0 Type = S1_TRANS_S2_BYPASS");
    Check((cbar & 0x3fu) == 0u, "CBAR0 CBNDX = 0");
    Check((io.Read(Window::Smmu, 0x1800) & 1u) == 1u, "CBA2R AArch64");
    /* stage-1 TCR：4K 粒、T0SZ=32、SH0=outer、IRGN0/ORGN0=NC、EPD1=1。 */
    Check(io.Read(Window::Smmu, 0x8030) == 0x80802020u, "CB0 TCR is stage-1 4K/32-bit/NC");
    Check(io.Read(Window::Smmu, 0x8010) == 0x00038011u, "CB0 TCR2 PS/flags");
    Check(io.Read(Window::Smmu, 0x8038) == 0x0000ff44u, "CB0 MAIR0 attr0 = Normal NC");
    const UINT64 ttbr0 = ((UINT64)io.Read(Window::Smmu, 0x8024) << 32) | io.Read(Window::Smmu, 0x8020);
    /* GAP-22 Phase 2：CB0 的 ASID 是 **2**（不是 1）—— ASID 必须跨 bank 全局唯一，
     * 因为 CB1（GMU）固定用 1，而 SCTLR.ASIDPNE 在本机硬件上读回 0。 */
    Check((ttbr0 >> 48) == 2ull, "CB0 TTBR0 carries ASID 2 (CB1 keeps 1)");
    Check((ttbr0 & 0xfffu) == 0u, "CB0 TTBR0 root is 4K aligned");
    const UINT32 sctlr = io.Read(Window::Smmu, 0x8000);
    Check((sctlr & kSctlrM) != 0, "CB0 SCTLR.M set");
    /* GMU 的 context bank 必须是 no-stall：kgsl_gmu.c:298-304 明确
     * "Disable stall on fault for the GMU context bank. This sets SCTLR.CFCFG = 0."
     * CFCFG=1 会让翻译失败停住访问，没有 fault handler 时表现为总线挂死。 */
    Check((sctlr & kSctlrCfcfg) == 0, "CB0 SCTLR CFCFG clear (no-stall)");
    Check((sctlr & (kSctlrCfie | kSctlrCfre)) == (kSctlrCfie | kSctlrCfre),
          "CB0 SCTLR CFIE/CFRE set");
    Check((sctlr & (kSctlrAfe | kSctlrTre)) == (kSctlrAfe | kSctlrTre), "CB0 SCTLR AFE/TRE");
    /* stage-1 需要的 HUPCF/ASIDPNE，与 kit 的 0x1167 一致。 */
    Check((sctlr & (1u << 12)) != 0, "CB0 SCTLR ASIDPNE set");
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

/* The page table is only observable through Alloc/Map/Free/Root/RootPa: the
 * class has no Lookup(iova), so this asserts the mapper's contract (validation,
 * table shape, remap, release) instead of decoding descriptor pointers the way
 * the old reinterpret_cast walk did. */
/* A2 收敛后的单一来源契约：这些值一旦散落回各文件，就会出现"改一处忘另一处"
 * 的映射/使用者不一致（真机表现为设备访问未映射地址）。 */
/* BO arena 的地址空间契约：窗口必须落在已验证可翻译的 L1[1]，且与 CP 的块不重叠。
 * 这里只检查常量与参数校验（host 上不分配物理内存）。 */
static VOID A650BoArenaContract()
{
    using namespace dagu_gpu;
    Check((A650BoArena::kBoWindowIova >> 30) == 1ull, "bo window lives in L1[1]");
    Check(A650BoArena::kBoWindowIova >= 0x70000000ull, "bo window starts above cp buffers");
    Check(A650BoArena::kBoWindowIova + A650BoArena::kBoWindowBytes <= 0x80000000ull,
          "bo window stays inside L1[1]");
    Check(A650BoArena::kMaxBoShift == 28, "single BO cap is 256 MiB");

    /* ---- BO 粒度契约（R1 根因，2026-12-04）----
     * 内核页是 4 KiB，BO 字节数必须**原样**使用：客户端请求 0x5000 就分配 0x5000。
     * 旧的 `kAllocAlign = 0x4000` 把 0x5000 静默圆成 0x8000，而 Turnip 的 VA 树只切走 0x5000
     * （`tu_knl_darwin.cc:713/716` 用 `os_page_size` 对齐，fl34 的 `0x70005000` 证明它是 4096），
     * 于是下一笔 BO 必然撞出 overlap=0x3000。这里的用例就是“不再静默膨胀”的回归锁。 */
    Check(A650BoArena::kMinAlignLog2 == 12 && A650BoArena::kMaxAlignLog2 == 24,
          "bo align range is 4 KiB..16 MiB");
    Check(A650BoArena::ValidateAlloc(0, 12) == Result::Argument, "alloc rejects zero bytes");
    Check(A650BoArena::ValidateAlloc(0x1001, 12) == Result::Argument,
          "alloc rejects non-4K bytes instead of rounding up");
    Check(A650BoArena::ValidateAlloc(0x1000 | 0x800, 12) == Result::Argument,
          "alloc rejects 4K+2K (would round to 8K)");
    Check(A650BoArena::ValidateAlloc((1ull << A650BoArena::kMaxBoShift) + 0x1000, 12) ==
              Result::Argument,
          "alloc rejects bytes above the single-BO cap");
    Check(A650BoArena::ValidateAlloc(1ull << A650BoArena::kMaxBoShift, 12) == Result::Ok,
          "alloc accepts exactly the single-BO cap");
    Check(A650BoArena::ValidateAlloc(0x1000, 11) == Result::Argument,
          "alloc rejects align_log2 below 12");
    Check(A650BoArena::ValidateAlloc(0x1000, 25) == Result::Argument,
          "alloc rejects align_log2 above 24");
    Check(A650BoArena::ValidateAlloc(0x1000, 12) == Result::Ok, "4 KiB BO is legal");
    /* ★ 关键用例：20 KiB（不是 16 KiB 的整数倍）必须被接受，且分配字节数等于请求值。 */
    Check(A650BoArena::ValidateAlloc(0x5000, 12) == Result::Ok,
          "20 KiB BO is legal (0x5000 must NOT be rounded to 0x8000)");
    Check(A650BoArena::ValidateAlloc(0x20000, 24) == Result::Ok, "128 KiB BO with 16 MiB align is legal");

    A650BoArena arena;
    UINT64 handle = 0;
    UINT64 va = 0;
    Check(!arena.Ready(), "arena not ready before Init");
    Check(arena.Init(nullptr) == Result::Argument, "arena rejects null smmu");
    Check(arena.Alloc(0x1000, 12, 1, &handle) == Result::Argument, "alloc rejected while not ready");
    Check(arena.Free(0) == Result::Argument, "free rejects token 0");
    Check(arena.Lookup(1, &va, nullptr) == Result::Argument, "unknown handle is not found");

    /* ---- 归属粒度契约：连接实例，不是 pid（G2 / fl36）----
     * 真机证据：同一个 backboardd 先建长寿命 `open#5`（0x4147，持有 BoMap/BoCpuMap
     * 所需的全部 BO），随后反复开关 0-call 短连接 `open#6/#7/#8`
     * （0x41476814 / 0x41476802 / 0x41476803）。按 pid 回收时，短连接的 clientClose
     * 把长连接的 BO 一起 Free 掉 ⇒ 长连接的下一次 BoCpuMap/BoMap 拿到
     * `0xe00002c2 BadArgument`（`map refused (unknown handle)`）⇒ `SIGABRT`（xstat=0x6）。
     * 这里的用例锁住新签名的边界：`owner_client == nullptr` 的内核内部缓冲永不回收，
     * 且"该连接名下没有 BO"时必须返回 0 —— pid 相同不能成为回收理由。 */
    Check(arena.ReleaseAllFor(nullptr) == 0,
          "ReleaseAllFor(nullptr) releases nothing (kernel-internal buffers are unowned)");
    Check(arena.ReleaseAllFor(nullptr, 58) == 0,
          "ReleaseAllFor(nullptr, pid) still releases nothing (pid must not gate ownership)");
    Check(arena.ReleaseAllFor(&arena, 58) == 0,
          "ReleaseAllFor of a client that owns no BO releases nothing");
    Check(arena.ReleaseAllFor(&va, 58) == 0,
          "ReleaseAllFor of another client instance releases nothing");
    /* 空/未知 handle 的 SetOwner 必须是无操作（不越界、不改别人的槽）。 */
    arena.SetOwner(0, &arena, 58);
    arena.SetOwner(1, &arena, 58);
    Check(arena.ReleaseAllFor(&arena, 58) == 0,
          "SetOwner on unknown handles does not register ownership");
    Check(arena.Live() == 0, "arena stays empty after ownership boundary checks");

    /* ---- F2：跨 owner 操作必须被拒（host 上也能测：不分配物理内存也能走完
     * 归属校验的分支）----
     * 关键用例是 token：token = slot+1 可枚举，旧实现 HandleForToken 不带 owner
     * 就返回 handle ⇒ 任何连接都能把别人 BO 的物理页 IOConnectMapMemory64 进来。 */
    static int ownerA, ownerB;          /* 两个“连接实例”，只当身份用 */
    UINT32 tok = 0;
    Check(arena.HandleForToken(1, &va, &ownerA) == Result::Argument,
          "HandleForToken on an empty arena is refused");
    Check(arena.HandleForToken(0, &va, &ownerA) == Result::Argument, "HandleForToken(0) refused");
    Check(arena.CpuToken(1, &tok, &ownerA) == Result::Argument, "CpuToken with owner on unknown handle refused");
    Check(arena.Free(1, &ownerB) == Result::Argument, "Free with owner on unknown handle refused");
    Check(arena.Unmap(1, &ownerB) == Result::Argument, "Unmap with owner on unknown handle refused");
    Check(arena.Map(1, 0x70000000ull, 1, 1, 3, &ownerA) == Result::Argument,
          "Map with owner on unknown handle refused");
    Check(arena.Lookup(1, &va, nullptr, &ownerA) == Result::Argument,
          "Lookup with owner on unknown handle refused");
    Check(arena.SetMetadata(1, "x", 1, &ownerA) == Result::Argument,
          "SetMetadata with owner on unknown handle refused");
    UINT32 got = 0;
    char text[8] = {0};
    Check(arena.GetMetadata(1, text, sizeof text, &got, &ownerA) == Result::Argument,
          "GetMetadata with owner on unknown handle refused");
#ifdef DAGU_GPU_KERNEL
    {
        IOMemoryDescriptor *md = nullptr;
        Check(arena.Descriptor(1, &md, &ownerA) == Result::Argument,
              "Descriptor with owner on unknown handle refused");
    }
#endif
    /* owner == nullptr 只留给内核自检：同样的未知句柄也是拒绝（不是“放行一切”）。 */
    Check(arena.Free(1, nullptr) == Result::Argument, "Free(nullptr owner) on unknown handle still refused");
    Check(arena.Live() == 0, "F2 refusals do not create entries");

    /* ---- BoImport 参数契约与宿主边界 ---- */
    Check(A650BoArena::ValidateImport(0, 0x1000) == Result::Argument, "import rejects null address");
    Check(A650BoArena::ValidateImport(0x10000, 0) == Result::Argument, "import rejects zero bytes");
    Check(A650BoArena::ValidateImport(0x10001, 0x1000) == Result::Argument,
          "import rejects misaligned address");
    Check(A650BoArena::ValidateImport(0x10000, 0x1001) == Result::Argument,
          "import rejects misaligned bytes");
    Check(A650BoArena::ValidateImport(0x10000, (1ull << A650BoArena::kMaxBoShift) + 0x1000) ==
              Result::Argument,
          "import rejects bytes above single-BO cap");
    Check(A650BoArena::ValidateImport(~0ull - 0xfff, 0x2000) == Result::Argument,
          "import rejects u64 address+bytes overflow");
    Check(A650BoArena::ValidateImport(0x10000, 16ull * 1024 * 1024) == Result::Ok,
          "import accepts 16 MiB IOSurface-sized range");
    Check(A650BoArena::ValidateImport(0x10000, 1ull << A650BoArena::kMaxBoShift) == Result::Ok,
          "import accepts exact single-BO cap");
    Check(!arena.IsImported(0, &ownerA), "IsImported(0) is false");
    Check(!arena.IsImported(1, &ownerA), "IsImported(unknown) is false");
    Check(!arena.IsReadOnly(1, &ownerA), "IsReadOnly(unknown) is false");
    Check(arena.ImportTask(nullptr, 0x10000, 0x1000, &ownerA, &handle) == Result::Argument,
          "ImportTask rejects null task");
    Check(arena.ImportTask(&ownerA, 0x10000, 0x1000, &ownerA, &handle) == Result::Argument,
          "ImportTask rejected while arena not ready");
}

/* ---- 并发 BoMap 的重叠判定（2026-12-08 真机缺陷）----
 * 同一连接两个线程并发 BoMap 时，忙态兄弟 BO 的 iova 还是 0，而旧代码用**本次请求的**
 * iova 顶替它的区间起点 ⇒ `iova < iova + other_bytes && iova < req_end` 恒真，地址
 * 毫不相干的并发 Map 也被拒成 kIOReturnBadArgument；真机 6 次 `other_busy=1` 中有
 * 3 次在 13–64 ms 内直接把 backboardd / SpringBoard 打崩（SIGSEGV xstat=0xb）。
 * 修复后忙态条目读它自己的 `pending_iova`。
 *
 * host 上没有 IOKit（Alloc/ImportTask 不可用），所以用 SeedHostTestEntry 只登记元数据
 * 条目；时序用“SMMU 回调里重入 arena.Map”复现：外层 Map 已在锁内置好 busy +
 * pending_iova 并释放了锁，此刻才调 MapUnprivAttrs —— 这正是真机里第二个线程看到
 * 的那个窗口，不需要真线程就能把判据钉死。 */
class ReentrantSmmu final : public GpuSmmu {
public:
    using Hook = VOID (*)(VOID *cookie);
    Result Probe(const GpuPlatformData &) override { return Result::Ok; }
    Result Start() override { return Result::Ok; }
    Result InitContext() override { return Result::Ok; }
    Result Map(UINT64, UINT64, BYTES) override
    {
        ++maps;
        return Result::Ok;
    }
    Result MapUnprivAttrs(UINT64, UINT64, BYTES, UINT32, UINT32) override
    {
        ++maps;
        /* 只重入一次：内层 Map 也会走到这里，再重入就是无限递归。 */
        if (Hook h = hook) {
            hook = nullptr;
            h(cookie);
        }
        return Result::Ok;   /* 外层自己的映射永远成功：判定只看重入进去那次的结果 */
    }
    /* 与 Map 同一个钩子语义，但挂在 Unmap 上：此时 iova 已被摘走、busy +
     * pending_iova 仍占着那段 VA（页表还没拆完），任何重入 Map 都不该拿到同一区间。 */
    VOID Unmap(UINT64, BYTES) override
    {
        ++unmaps;
        if (Hook h = uhook) {
            uhook = nullptr;
            h(ucookie);
        }
    }
    VOID Reset() override {}

    Hook hook = nullptr;
    VOID *cookie = nullptr;
    Hook uhook = nullptr;
    VOID *ucookie = nullptr;
    UINT32 maps = 0;
    UINT32 unmaps = 0;
};

struct ConcurrentMapCtx {
    A650BoArena *arena;
    UINT64 handle;      /* 在 SMMU 回调里重入 Map 的那笔 BO */
    UINT64 iova;
    const VOID *owner;
    Result inner = Result::Argument;
    BOOL ran = false;
};

static VOID ConcurrentMapHook(VOID *cookie)
{
    ConcurrentMapCtx *ctx = static_cast<ConcurrentMapCtx *>(cookie);
    ctx->ran = true;
    ctx->inner = ctx->arena->Map(ctx->handle, ctx->iova, 1, 1, 3, ctx->owner);
}

static VOID A650BoArenaConcurrentMap()
{
    static int owner;   /* 同一个“连接实例”：真机上并发 BoMap 就发生在同一连接内 */
    const UINT64 va_a = A650BoArena::kBoWindowIova + 0x10000;
    const UINT64 va_b = A650BoArena::kBoWindowIova + 0x40000;   /* 与 va_a 不重叠 */
    ReentrantSmmu smmu;
    A650BoArena arena;
    Check(arena.Init(&smmu) == Result::Ok, "concurrent-map arena ready");
    UINT64 a = 0, b = 0;
    Check(arena.SeedHostTestEntry(0x2000, &owner, &a) == Result::Ok, "seed BO A (8 KiB)");
    Check(arena.SeedHostTestEntry(0x1000, &owner, &b) == Result::Ok, "seed BO B (4 KiB)");
    Check(a && b && a != b, "seeded handles are distinct");

    /* (a) 兄弟 BO 正在 Map 到 va_a（busy，pending_iova = va_a）时，并发 Map 一段
     * **不重叠**的 va_b 必须成功 —— 旧代码在这里必拒（恒真判据）。 */
    ConcurrentMapCtx disjoint{&arena, b, va_b, &owner};
    smmu.hook = ConcurrentMapHook;
    smmu.cookie = &disjoint;
    Check(arena.Map(a, va_a, 1, 1, 3, &owner) == Result::Ok, "outer map to va_a succeeds");
    Check(disjoint.ran, "concurrent map ran inside the SMMU callback");
    Check(disjoint.inner == Result::Ok, "concurrent disjoint map is accepted (no false reject)");
    Check(smmu.maps == 2, "both maps reached the SMMU (inner one was not rejected early)");
    UINT64 got = 0;
    Check(arena.Lookup(a, &got, nullptr, &owner) == Result::Ok && got == va_a,
          "BO A is mapped at va_a");
    Check(arena.Lookup(b, &got, nullptr, &owner) == Result::Ok && got == va_b,
          "BO B is mapped at va_b");

    /* 回到“两张 BO 都未映射”的状态，重叠用例才走 pending_iova 分支（否则已提交的
     * iova 也会命中，测不到修复点）。 */
    Check(arena.Unmap(a, &owner) == Result::Ok, "unmap A");
    Check(arena.Unmap(b, &owner) == Result::Ok, "unmap B");
    Check(arena.Lookup(a, &got, nullptr, &owner) == Result::Ok && got == 0, "A is unmapped");

    /* (b) 同一个忙态窗口里，并发 Map 与 va_a 重叠的区间必须拒绝 —— 真重叠不能漏。 */
    ConcurrentMapCtx overlap{&arena, b, va_a + 0x1000, &owner};
    smmu.hook = ConcurrentMapHook;
    smmu.cookie = &overlap;
    Check(arena.Map(a, va_a, 1, 1, 3, &owner) == Result::Ok, "outer map to va_a retried");
    Check(overlap.ran, "overlapping concurrent map ran inside the SMMU callback");
    Check(overlap.inner == Result::Argument,
          "concurrent map overlapping the in-flight va_a is refused");
    Check(arena.Lookup(b, &got, nullptr, &owner) == Result::Ok && got == 0,
          "refused BO B stays unmapped");

    /* (c) 正在 Unmap 的那段区间也不能被并发 Map 抢走：Unmap 在锁内把 iova 摘走，
     * busy + pending_iova 继续占位，直到锁外 smmu_->Unmap 返回。旧实现这段窗口里
     * iova 已变成“空闲”，并发 Map 会把新 PTE 写进正在被拆的页表。 */
    ConcurrentMapCtx during_unmap{&arena, b, va_a, &owner};
    smmu.uhook = ConcurrentMapHook;
    smmu.ucookie = &during_unmap;
    Check(arena.Unmap(a, &owner) == Result::Ok, "unmap A runs to completion");
    Check(during_unmap.ran, "concurrent map ran inside the SMMU unmap callback");
    Check(during_unmap.inner == Result::Argument,
          "concurrent map of the range being unmapped is refused");
    Check(arena.Lookup(b, &got, nullptr, &owner) == Result::Ok && got == 0,
          "BO B is still unmapped after the refused remap");
    /* 拆除真的完成后占位要收尾：同一个 VA 现在可以映射成功。 */
    Check(arena.Map(b, va_a, 1, 1, 3, &owner) == Result::Ok,
          "the range is free again once the unmap has finished");

    /* 收尾：连接关闭回收路径也要跑一遍（host Free 只 Unmap + 清槽，不碰 IOKit）。 */
    Check(arena.ReleaseAllFor(&owner) == 2, "both BOs released for the owner");
    Check(arena.Live() == 0, "arena is empty after release");
}

/* ---- 组：物理段表构建（A650BoArena::BuildSpans）---------------------------
 * BuildSpans 是 WalkPages / ImportTask 的**唯一**段表构建入口，三条判据缺一条都会
 * 真机可见：
 *   ① 相邻物理页必须合并 —— 否则 8 MiB 的表面按 4 KiB 拆出 2048 段，把段表撑到
 *      上限甚至 MemoryFailed；
 *   ② pa 必须非 0、4 KiB 对齐 —— `getPhysicalSegment` 返回 0 表示这页还没 wire；
 *   ③ `pa + 4 KiB` 不得越过 paLimit（1 << output_bits = 1 << 36）—— 越界的 PTE
 *      根本写不进 SMMU 叶子，写进去只会是截断后的垃圾地址。 */
static VOID A650BoArenaBuildSpans()
{
    using Extent = A650BoArena::Extent;
    Extent out[8]{};
    UINT32 n = 0;
    const UINT64 paLimit = 1ull << A650BoArena::kOutputBits;   /* 1 << 36 */

    /* (a) 全连续：4 个相邻页必须合并成 1 段。 */
    const UINT64 contiguous[4] = {0x10000, 0x11000, 0x12000, 0x13000};
    n = 0;
    Check(A650BoArena::BuildSpans(contiguous, 4, paLimit, out, 8, &n) == Result::Ok,
          "BuildSpans: contiguous pages are accepted");
    Check(n == 1 && out[0].pa == 0x10000ull && out[0].bytes == 0x4000u,
          "BuildSpans: 4 contiguous pages merge into one 16 KiB span");

    /* (b) 交替（不连续）：每页各成一段，段数 == 页数，且段序保持原序。 */
    const UINT64 alternating[3] = {0x10000, 0x12000, 0x14000};
    n = 0;
    Check(A650BoArena::BuildSpans(alternating, 3, paLimit, out, 8, &n) == Result::Ok,
          "BuildSpans: alternating pages are accepted");
    Check(n == 3 && out[0].pa == 0x10000ull && out[1].pa == 0x12000ull &&
              out[2].pa == 0x14000ull,
          "BuildSpans: alternating pages split into N spans (order preserved)");
    Check(out[0].bytes == 0x1000u && out[1].bytes == 0x1000u && out[2].bytes == 0x1000u,
          "BuildSpans: every unmerged span is one 4 KiB page");

    /* (c) 段数超过 cap：明确 MemoryFailed（比 kMaxExtents 更碎就失败，不写爆段表）。 */
    n = 0;
    Check(A650BoArena::BuildSpans(alternating, 3, paLimit, out, 2, &n) == Result::MemoryFailed,
          "BuildSpans: more spans than the caller's cap fails with MemoryFailed");

    /* (d) 位宽边界：pa == 1 << 36 必须拒绝（末页尾端正好越界）。 */
    const UINT64 atLimit[1] = {paLimit};
    n = 0;
    Check(A650BoArena::BuildSpans(atLimit, 1, paLimit, out, 8, &n) == Result::Argument,
          "BuildSpans: pa == 1 << 36 is rejected (page tail crosses output_bits)");

    /* (e) 位宽边界内最后一页：pa == (1 << 36) - 4 KiB 必须接受。 */
    const UINT64 lastPage[1] = {paLimit - 0x1000};
    n = 0;
    Check(A650BoArena::BuildSpans(lastPage, 1, paLimit, out, 8, &n) == Result::Ok,
          "BuildSpans: pa == (1 << 36) - 4 KiB is accepted");
    Check(n == 1 && out[0].pa == paLimit - 0x1000 && out[0].bytes == 0x1000u,
          "BuildSpans: the top page becomes one 4 KiB span");

    /* (f) 其余拒绝口径：0 页 / 未 wire 的页(pa==0) / 非 4 KiB 对齐 / paLimit 太小。 */
    n = 7;
    Check(A650BoArena::BuildSpans(contiguous, 0, paLimit, out, 8, &n) == Result::Argument,
          "BuildSpans: zero pages is refused");
    const UINT64 unwired[2] = {0x10000, 0};
    Check(A650BoArena::BuildSpans(unwired, 2, paLimit, out, 8, &n) == Result::Argument,
          "BuildSpans: an unwired page (pa == 0) is refused");
    const UINT64 misaligned[1] = {0x10800};
    Check(A650BoArena::BuildSpans(misaligned, 1, paLimit, out, 8, &n) == Result::Argument,
          "BuildSpans: a non-4KiB-aligned pa is refused");
    Check(A650BoArena::BuildSpans(contiguous, 1, 0x1000, out, 8, &n) == Result::Argument,
          "BuildSpans: paLimit <= one page is refused");
    Check(A650BoArena::BuildSpans(nullptr, 1, paLimit, out, 8, &n) == Result::Argument,
          "BuildSpans: null page array is refused");
    /* (g) v111 计数模式：`out == nullptr` 只校验 + 数段数，不写段表。
     * WalkPages 靠它先算 runs 再按 runs 精确分配段表（不再固定按 kMaxExtents 预留）。 */
    n = 0;
    Check(A650BoArena::BuildSpans(contiguous, 1, paLimit, nullptr, 8, &n) == Result::Ok && n == 1,
          "BuildSpans: count-only mode (out == nullptr) reports the merged run count");
    n = 0;
    Check(A650BoArena::BuildSpans(alternating, 3, paLimit, nullptr, 8, &n) == Result::Ok && n == 3,
          "BuildSpans: count-only mode counts the alternating pages as 3 runs");
    n = 7;
    Check(A650BoArena::BuildSpans(alternating, 3, paLimit, nullptr, 2, &n) == Result::MemoryFailed,
          "BuildSpans: count-only mode still enforces the cap");
    n = 7;
    Check(A650BoArena::BuildSpans(unwired, 2, paLimit, nullptr, 8, &n) == Result::Argument,
          "BuildSpans: count-only mode still rejects an unwired page");
    Check(A650BoArena::BuildSpans(contiguous, 1, paLimit, nullptr, 0, &n) == Result::Argument,
          "BuildSpans: count-only mode still requires a non-zero cap");

    /* (h) v111 回归：段表上限必须覆盖**整个**单 BO 上限（kMaxBoShift = 28 → 65536 页）。
     * 旧 kMaxExtents = 2048 只够 8 MiB 全打散，真机上 backboardd 导入 0xfa0000
     * （1600×2560×4 = 16 MiB = 4000 页）全屏帧缓冲时报
     *   `4000 pages fragment into more than kMaxExtents=2048 runs` → 灰屏。 */
    Check(A650BoArena::kMaxExtents == (1u << (A650BoArena::kMaxBoShift - 12)),
          "kMaxExtents == one extent per 4 KiB page up to kMaxBoShift (256 MiB)");
    Check(A650BoArena::kMaxExtents >= 4000,
          "kMaxExtents covers the 4000-page full-screen framebuffer (0xfa0000)");

    /* 4000 个**全打散**的 4 KiB 页（相邻页之间隔一页，永不合并）：
     * 计数模式与写入模式必须都给出 runs == 4000 且 Ok。 */
    enum : UINT32 { kScatteredPages = 4000 };
    static UINT64 scattered[kScatteredPages];
    static Extent scattered_ext[kScatteredPages];
    for (UINT32 i = 0; i < (UINT32)kScatteredPages; i++) {
        scattered[i] = 0x100000ull + (UINT64)i * 0x2000ull;   /* 每页间隔 4 KiB ⇒ 不合并 */
    }
    UINT32 runs = 0;
    Check(A650BoArena::BuildSpans(scattered, (UINT32)kScatteredPages, paLimit, nullptr,
                                  A650BoArena::kMaxExtents, &runs) == Result::Ok &&
              runs == (UINT32)kScatteredPages,
          "BuildSpans: count-only mode reports 4000 runs for a fully fragmented 16 MiB BO");
    Check(A650BoArena::BuildSpans(scattered, (UINT32)kScatteredPages, paLimit, nullptr, 2048,
                                  &runs) == Result::MemoryFailed,
          "BuildSpans: the old 2048-extent cap still fails this BO (v110 grey-screen repro)");
    UINT32 written = 0;
    Check(A650BoArena::BuildSpans(scattered, (UINT32)kScatteredPages, paLimit, scattered_ext,
                                  (UINT32)kScatteredPages, &written) == Result::Ok &&
              written == (UINT32)kScatteredPages,
          "BuildSpans: 4000 fragmented pages are written into exactly 4000 extents");
    Check(scattered_ext[0].pa == 0x100000ull && scattered_ext[0].bytes == 0x1000u &&
              scattered_ext[kScatteredPages - 1].pa ==
                  scattered[kScatteredPages - 1] &&
              scattered_ext[kScatteredPages - 1].bytes == 0x1000u,
          "BuildSpans: fragmented spans keep page order and never merge");
}

/* ---- 组：映射租约契约（Lease / Unlease / Free）---------------------------
 * v110 用 `leases` 显式记账"用户 PTE 是否还指着这块内存"，取代了旧的
 * `md->getRetainCount() > 1` 猜测（Corpse 场景下旧门禁永远猜错）。
 * 这里钉住三条真机后果：
 *   ① 有租约时 Free 必须**立刻归还 iova**（fl27：Turnip 已经认为这段 VA 可重用，
 *      留着它会让下一个同地址 BoMap 被重叠检查拒成 BadArgument）；
 *   ② 同一笔 Free 必须把 `busy`/`pending_iova` 收干净 —— 否则下一次 Map 会被判成
 *      “并发 map 在途”，而 ReleaseAllFor 会永远跳过它（BO 永久泄漏）；
 *   ③ token 错了不许减别人的计数，计数到 0xFFFFFFFF 不许溢出。 */
static VOID A650BoArenaLeaseContract()
{
    static int owner;             /* “连接实例”身份 */
    static int fakeDescriptor;    /* host 只当 != nullptr 判据，不会被解引用 */
    ReentrantSmmu smmu;
    A650BoArena arena;
    Check(arena.Init(&smmu) == Result::Ok, "lease arena ready");

    /* Lease 要求拥有 owning descriptor（真机是 IOBufferMemoryDescriptor）。 */
    UINT64 bare = 0;
    UINT32 tok = 0;
    Check(arena.SeedHostTestEntry(0x1000, &owner, &bare) == Result::Ok, "seed BO without descriptor");
    Check(arena.Lease(bare, &tok, &owner) == Result::Argument,
          "Lease refuses a BO without an owning descriptor");
    Check(arena.Free(bare, &owner) == Result::Ok, "descriptor-less seed can still be freed");
    Check(arena.Live() == 0, "arena is empty after the descriptor-less case");

    UINT64 h = 0;
    Check(arena.SeedHostTestEntry(0x4000, &owner, &h, &fakeDescriptor) == Result::Ok,
          "seed 16 KiB BO with an owning descriptor");
    UINT32 tok1 = 0, tok2 = 0;
    Check(arena.Lease(h, &tok1, &owner) == Result::Ok, "first BoCpuMap takes a lease");
    Check(arena.Lease(h, &tok2, &owner) == Result::Ok, "second BoCpuMap takes a lease");
    Check(tok1 && tok1 == tok2, "both leases return the same CPU-mapping token");

    const UINT64 va = A650BoArena::kBoWindowIova + 0x20000;
    Check(arena.Map(h, va, 1, 1, 3, &owner) == Result::Ok, "leased BO maps into the GPU window");
    UINT64 got = 0;
    Check(arena.Lookup(h, &got, nullptr, &owner) == Result::Ok && got == va,
          "leased BO reports its mapped iova");

    /* ★ 核心用例一：有租约的 Free 只交还 iova、保留内存（Busy）。 */
    Check(arena.Free(h, &owner) == Result::Busy,
          "Free with live leases is deferred (Busy)");
    Check(arena.Lookup(h, &got, nullptr, &owner) == Result::Ok && got == 0,
          "deferred Free clears the iova synchronously (fl27: VA is reusable)");
    Check(smmu.unmaps == 1, "deferred Free reaches the SMMU unmap path");
    Check(arena.Live() == 1, "deferred Free keeps the entry (pages pinned by leases)");

    /* ★ 核心用例二：deferred Free 必须清掉 busy/pending_iova。用同一段 VA 立刻
     * 重映射来判定：busy 还挂着时 Map 会被 "concurrent map in flight" 直接拒掉；
     * 而且不清 busy 的话 ReleaseAllFor 会永远跳过这笔 BO（真机泄漏形态）。 */
    const UINT32 mapsBefore = smmu.maps;
    Check(arena.Map(h, va, 1, 1, 3, &owner) == Result::Ok,
          "deferred Free clears busy (re-map of the same VA succeeds)");
    Check(smmu.maps == mapsBefore + 1, "the re-map really reached the SMMU");

    /* 错误 token 不许消耗别人的租约：紧接着两次正确 token 都必须成功。 */
    Check(arena.Unlease(h, tok1 + 1, &owner) == Result::Argument,
          "Unlease with a wrong token is refused");
    Check(arena.Unlease(h, tok1, &owner) == Result::Ok, "Unlease drops one lease");
    Check(arena.Unlease(h, tok2, &owner) == Result::Ok,
          "Unlease drops the last lease (the wrong-token call consumed nothing)");
    Check(arena.Unlease(h, tok1, &owner) == Result::Busy,
          "Unlease with no lease left is Busy");
    Check(arena.Free(h, &owner) == Result::Ok, "Free after leases are gone reclaims the BO");
    Check(arena.Live() == 0, "arena is empty after the lease contract");

    /* ★ 核心用例三：租约计数溢出保护（上游对应 kIOReturnNoResources）。 */
    UINT64 ceiling = 0;
    Check(arena.SeedHostTestEntry(0x1000, &owner, &ceiling, &fakeDescriptor, 0xFFFFFFFFu) ==
              Result::Ok,
          "seed a BO sitting at the lease ceiling");
    Check(arena.Lease(ceiling, &tok, &owner) == Result::MemoryFailed,
          "Lease refuses to overflow UINT32_MAX leases (MemoryFailed)");
    Check(arena.Lease(ceiling, &tok, &owner) == Result::MemoryFailed,
          "the overflow guard is stable across retries");
    /* 收尾：连接关闭路径负责把租约清零后回收（host 上 Free 只 Unmap + 清槽）。 */
    Check(arena.ReleaseAllFor(&owner, 58) == 1, "release-all reclaims the ceiling BO");
    Check(arena.Live() == 0, "arena is empty after the overflow case");
}

/* ---- 组：连接关闭回收（ReleaseAllFor）-----------------------------------
 * 真机关闭链是 waitPendingWork() → dropViews() → ReleaseAllFor()。ReleaseAllFor 的
 * 契约是**进循环前先把该 owner 名下的 leases 清零**：否则 fl27 的 never_unmap 形态
 * 会让每笔 BO 都回 Busy，关闭后内存永远收不回来（且连接已死，再没人能还租约）。 */
static VOID A650BoArenaReleaseAllFor()
{
    static int owner;
    static int other;
    static int fakeDescriptor;
    ReentrantSmmu smmu;
    A650BoArena arena;
    Check(arena.Init(&smmu) == Result::Ok, "release-all arena ready");

    UINT64 leasedA = 0, leasedB = 0, plain = 0, foreign = 0;
    Check(arena.SeedHostTestEntry(0x1000, &owner, &leasedA, &fakeDescriptor, 2) == Result::Ok,
          "seed leased BO A (2 leases)");
    Check(arena.SeedHostTestEntry(0x1000, &owner, &leasedB, &fakeDescriptor, 1) == Result::Ok,
          "seed leased BO B (1 lease)");
    Check(arena.SeedHostTestEntry(0x2000, &owner, &plain) == Result::Ok, "seed unleleased BO C");
    Check(arena.SeedHostTestEntry(0x1000, &other, &foreign, &fakeDescriptor, 1) == Result::Ok,
          "seed another connection's leased BO");
    Check(arena.Live() == 4, "four BOs are live");

    /* 单笔 Free 面对租约只会延后 —— 这就是 ReleaseAllFor 必须先清零租约的原因。 */
    Check(arena.Free(leasedA, &owner) == Result::Busy,
          "a leased BO cannot be freed directly (Busy)");
    Check(arena.ReleaseAllFor(&owner, 58) == 3,
          "ReleaseAllFor clears leases and frees all owned BOs (mixed leased/unleased)");
    Check(arena.Live() == 1, "only the other connection's BO survives");
    Check(arena.ReleaseAllFor(&owner, 58) == 0,
          "the second ReleaseAllFor (clientClose then free) is a no-op");
    Check(arena.ReleaseAllFor(&other, 58) == 1,
          "the other connection's BO is released on its own close");
    Check(arena.Live() == 0, "arena is empty after both connections closed");
}

/* ---- 组：O(1) SlotLocked 的边界与代际校验 -------------------------------
 * handle 是客户端给的 u64，旧实现 `HandleSlot(handle)` 对任意值都能算出一个下标，
 * 0xFFFFFFFF 直接越界（GAP-01）。现在只做一次寻址：low ∈ (0, kMaxBo] 时才取
 * `entries_[low - 1]`，再用**整 64 位**比较确认 generation。这里把已知的越界/伪造
 * 形态全部走一遍公开入口，任何一个走到下标计算就是内存破坏。 */
static VOID A650BoArenaSlotBounds()
{
    static int owner;
    ReentrantSmmu smmu;
    A650BoArena arena;
    Check(arena.Init(&smmu) == Result::Ok, "slot-bounds arena ready");

    const UINT64 bad[] = {
        0ull,                                                            /* 空句柄 */
        0xFFFFFFFFull,                                                   /* low 全 1 */
        (UINT64)(A650BoArena::kMaxBo + 1),                               /* low 刚过上限 */
        (1ull << 32) | (UINT64)(A650BoArena::kMaxBo + 1),                /* 过上限 + generation */
        0xFFFFFFFF00000000ull | (UINT64)(A650BoArena::kMaxBo + 1),       /* 同上，高位也满 */
        (0xFFFFFFFFull << 32) | 1ull,                                    /* 合法低位 + 伪造 generation */
        0xFFFFFFFFFFFFFFFFull,                                           /* 全 1 */
    };
    for (UINT32 i = 0; i < (UINT32)(sizeof bad / sizeof bad[0]); ++i) {
        const UINT64 h = bad[i];
        UINT64 iova_out = 0xdeadbeefull;
        BYTES bytes_out = 0xdeadbeefull;
        Check(arena.Free(h) == Result::Argument, "Free on an out-of-range handle is refused");
        Check(arena.Free(h, &owner) == Result::Argument,
              "Free(owner) on an out-of-range handle is refused");
        Check(arena.Lookup(h, &iova_out, &bytes_out) == Result::Argument,
              "Lookup on an out-of-range handle is refused");
        Check(arena.Unmap(h) == Result::Argument, "Unmap on an out-of-range handle is refused");
        Check(arena.Map(h, A650BoArena::kBoWindowIova, 1, 1, 3) == Result::Argument,
              "Map on an out-of-range handle is refused");
        Check(arena.HandleForToken((UINT32)h, &iova_out) == Result::Argument,
              "HandleForToken on an out-of-range token is refused");
    }
    Check(arena.Live() == 0, "out-of-range handles never register an entry");

    /* 代际校验：槽位复用后旧句柄必须永久失效（否则旧客户端能操作新 BO）。 */
    UINT64 h1 = 0, h2 = 0;
    Check(arena.SeedHostTestEntry(0x1000, &owner, &h1) == Result::Ok, "seed slot 0");
    Check((h1 & 0xFFFFFFFFull) == 1ull, "the first handle encodes slot 0 as low = 1");
    Check(arena.Free(h1, &owner) == Result::Ok, "free the first handle");
    Check(arena.Free(h1, &owner) == Result::Argument,
          "the old handle is dead once its slot was freed");
    Check(arena.SeedHostTestEntry(0x1000, &owner, &h2) == Result::Ok, "re-seed slot 0");
    Check((h2 & 0xFFFFFFFFull) == 1ull, "the re-seeded BO reuses slot 0");
    Check(h2 != h1, "a reused slot always gets a new generation");
    Check(arena.Free(h1, &owner) == Result::Argument,
          "a stale-generation handle is refused even though its slot is live");
    Check(arena.Free(h2, &owner) == Result::Ok, "the fresh handle still works");
    Check(arena.Live() == 0, "arena is empty after the generation checks");
}

/* ---- 组：容量常量契约 ---------------------------------------------------
 * kMaxBo 同时被两条硬约束夹住：
 *   ① token = slot + 1 会当作 clientMemoryForType 的 type 用，绝不能撞上隧道
 *      mailbox 的 0xC0DE；
 *   ② 槽位要能被 handle 的低 32 位 O(1) 反查（SlotLocked），上限之外的句柄一律拒绝。
 * 1024 → 2048 是因为多客户端（backboardd/SpringBoard/Poster/Wallpaper）同时持几百
 * 笔 BO 时 1024 会耗尽、Alloc 只能失败。SMMU 那边 kL3Slots 必须装得下 13 个插件槽
 * 的 VA 总量（1024 张 2 MiB 表 + 内核/自检低地址区余量）。 */
static VOID A650ArenaCapacityContract()
{
    Check(A650BoArena::kMaxBo == 2048, "the BO arena holds 2048 slots");
    Check(A650BoArena::kMaxBo < 0xC0DE,
          "the BO slot count stays below the tunnel mailbox type 0xC0DE");
    Check(A650SmmuPageTable::kL3Slots == 1056,
          "the SMMU L3 pool covers the 13 plugin slots (1056 tables)");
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

static VOID A650PageTableContract()
{
    A650SmmuPageTable pt;

    /* No mapping before the root table exists. */
    Check(pt.Map(0x60001000ull, 0x100000ull, 0x1000, A650SmmuPageTable::kLeafPriv) == Result::Argument, "map before alloc rejected");
    Check(pt.Alloc() == Result::Ok, "page table alloc");
    Check(pt.Alloc() == Result::Ok, "alloc is idempotent");

    const UINT64 root_pa = pt.RootPa();
    Check(root_pa != 0 && (root_pa & 0xfffull) == 0, "root PA recorded and page aligned");

    /* A mapper accepts page-aligned runs and rejects what it cannot encode. */
    Check(pt.Map(0x60001000ull, 0x100000ull, 0x2000, A650SmmuPageTable::kLeafPriv) == Result::Ok, "map two pages");
    Check(pt.Map(0x60001800ull, 0x100000ull, 0x1000, A650SmmuPageTable::kLeafPriv) == Result::Argument, "unaligned iova rejected");
    Check(pt.Map(0x60001000ull, 0x100001ull, 0x1000, A650SmmuPageTable::kLeafPriv) == Result::Argument, "unaligned pa rejected");
    Check(pt.Map(0x60001000ull, 0x100000ull, 0, A650SmmuPageTable::kLeafPriv) == Result::Argument, "empty range rejected");

    /* 叶子权限位契约：默认映射用 AP=0b00（EL1 专属），显式请求时用 AP[1]=1。
     * GMU 侧一直用前者且真机可工作；CP 取指可能需要后者，两者不能混为一谈。 */
    Check(A650SmmuPageTable::kLeafPriv == 0xE03ull, "privileged leaf bits are 0xE03");
    Check(A650SmmuPageTable::kLeafUnpriv == 0xE43ull, "unprivileged leaf bits are 0xE43");
    Check((A650SmmuPageTable::kLeafPriv & ~A650SmmuPageTable::kLeafUnpriv) == 0,
          "unpriv leaf differs only by AP[1](bit6)");
    Check((A650SmmuPageTable::kLeafUnpriv & 0x40ull) != 0, "unpriv leaf sets AP[1]");

    /* ---- GAP-10：LeafUnprivFor(writeback, shareability) 契约 ----
     * 硬件口径：MAIR0 = 0x0000ff44（小端）⇒ Attr0 = 0x44 Normal NC、Attr1 = 0xFF
     * Normal WB-RWA。叶子 [4:2]=AttrIndx、[9:8]=SH。
     *   (0, 2) = valid|AP[1]|AF|nG|AttrIndx0|SH=outer = 0xE43（= 旧 kLeafUnpriv，逐位回归）
     *   (1, 3) = 同上但 AttrIndx1|SH=inner      = 0xF47
     * 这两条锁住“wb/share 真的编码进叶子”，也锁住 MAIR 字节序没被写反。 */
    Check(A650SmmuPageTable::LeafUnprivFor(0, 2) == 0xE43ull,
          "LeafUnprivFor(0,2) == 0xE43 (Normal NC + outer shareable)");
    Check(A650SmmuPageTable::LeafUnprivFor(1, 3) == 0xF47ull,
          "LeafUnprivFor(1,3) == 0xF47 (Normal WB-RWA + inner shareable)");
    Check(A650SmmuPageTable::LeafUnprivFor(0, 2) == A650SmmuPageTable::kLeafUnpriv,
          "LeafUnprivFor(0,2) is bit-identical to the pre-GAP-10 kLeafUnpriv");
    Check(A650SmmuPageTable::LeafUnprivFor(1, 2) == 0xE47ull,
          "LeafUnprivFor(1,2) sets AttrIndx=1 only");
    Check(((A650SmmuPageTable::LeafUnprivFor(1, 3) >> 2) & 0x7ull) == 1ull,
          "writeback=1 selects MAIR attr1 (AttrIndx=1)");
    Check(((A650SmmuPageTable::LeafUnprivFor(0, 3) >> 2) & 0x7ull) == 0ull,
          "writeback=0 selects MAIR attr0 (AttrIndx=0)");
    Check(((A650SmmuPageTable::LeafUnprivFor(1, 3) >> 8) & 0x3ull) == 3ull,
          "SH[9:8] carries shareability");
    /* 两个叶子只在 AttrIndx / SH 上不同：不能顺手改动 AP/AF/nG（那会改变访问权限）。 */
    const UINT64 maskOther = ~((0x7ull << 2) | (0x3ull << 8));
    Check((A650SmmuPageTable::LeafUnprivFor(0, 2) & maskOther) ==
              (A650SmmuPageTable::LeafUnprivFor(1, 3) & maskOther),
          "wb/share only touch AttrIndx and SH bits");

    /* Contract: a mapped iova's L1 slot holds a valid table descriptor and an
     * iova that was never mapped leaves its slot empty. (Deeper levels are not
     * reachable through the product API, so the mapped PA itself cannot be
     * asserted here; see the report's gap note about Lookup().) */
    UINT64 *root = pt.Root();
    Check(root != nullptr, "root table exposed");
    Check((root[(0x60001000ull >> 30) & 0x1ff] & 3ull) == 3ull,
          "mapped iova has a valid L1 table descriptor");
    Check(root[(0x20000000ull >> 30) & 0x1ff] == 0, "unmapped L1 slot stays empty");

    /* Remapping an already-mapped range must update it, not fail. */
    Check(pt.Map(0x60001000ull, 0x200000ull, 0x2000, A650SmmuPageTable::kLeafPriv) == Result::Ok, "remap same range");

    pt.Free();
    Check(pt.Root() == nullptr && pt.RootPa() == 0, "free releases the root table");
}

/* VTCR is decoded by the hardware field by field: assert that the encoder
 * derives every field from the ID2 nibbles and keeps a 4K, 3-level, WBWA-walk
 * stage 2, instead of pinning a whole-register constant. */
static VOID CheckVtcr(UINT32 id2, UINT32 ias, UINT32 ps, const CHAR8 *what)
{
    const UINT32 vtcr = A650Smmu::VtcrFromId2(id2);
    Check((vtcr & kVtcrRes1) != 0, what);
    Check((vtcr & kVtcrT0szMask) == (64u - ias), what);
    Check(((vtcr >> kVtcrSl0Shift) & kVtcrSl0Mask) == 1u, what);
    Check(((vtcr >> kVtcrTg0Shift) & kVtcrTg0Mask) == kVtcrTg0_4k, what);
    Check(((vtcr >> kVtcrPsShift) & kVtcrPsMask) == ps, what);
    Check(((vtcr >> kVtcrSh0Shift) & kVtcrSh0Mask) == 3u, what);
    Check(((vtcr >> kVtcrIrgn0Shift) & kVtcrIrgn0Mask) == 1u, what);
    Check(((vtcr >> kVtcrOrgn0Shift) & kVtcrOrgn0Mask) == 1u, what);
}

static VOID VtcrEncoding()
{
    /* ID2[3:0] = IAS, ID2[7:4] = OAS; PS 0 = 32, 1 = 36, 2 = 40, 3 = 42. */
    CheckVtcr(0x22, 40, 2, "VTCR 40/40-bit");
    CheckVtcr(0x00, 32, 0, "VTCR 32/32-bit");
    CheckVtcr(0x11, 36, 1, "VTCR 36/36-bit");
    CheckVtcr(0x33, 42, 3, "VTCR 42/42-bit");
    /* Reserved size codes have no legal VTCR. */
    Check(A650Smmu::VtcrFromId2(0xff) == 0, "reserved IAS has no VTCR");
    Check(A650Smmu::VtcrFromId2(0x2f) == 0, "reserved OAS has no VTCR");
}

/* CP poisoned_ latch: first RingKick timeout latches poisoned_ and calls
 * RingTimeoutDiag once; subsequent submits return Result::Fault immediately
 * without writing CP_RB_WPTR or wrapping the ring. */
static VOID A650CpPoisonLatch()
{
    struct FakeCpIo final : GpuIo {
        UINT32 last_wptr = 0;
        UINT32 wptr_writes = 0;
        UINT32 diag_reads = 0;
        Result Map(const GpuPlatformData &) override { return Result::Ok; }
        VOID Unmap() override {}
        UINT32 Read(Window w, UINT32 off) override
        {
            if (w == Window::Gpu && off == regs::kCpRbRptr * 4) return last_wptr;
            if (w == Window::Gpu && off == regs::kCpIntStatus * 4) ++diag_reads;
            if (w == Window::Gmu && off == regs::kGmuAhbFenceStatus * 4) return 0;
            return 0;
        }
        VOID Write(Window w, UINT32 off, UINT32 v) override
        {
            if (w == Window::Gpu && off == regs::kCpRbWptr * 4) {
                last_wptr = v;
                ++wptr_writes;
            }
        }
        VOID Barrier() override {}
        VOID DelayUs(UINT32) override {}
    };

    FakeCpIo io;
    MockSmmu smmu;
    GpuPlatformData data{};
    static const UINT8 kFakeSqe[16] = {
        0x01, 0x00, 0x00, 0x00,
        0x11, 0x22, 0x33, 0x44,
        0x55, 0x66, 0x77, 0x88,
        0x99, 0xaa, 0xbb, 0xcc,
    };
    data.sqe_firmware = kFakeSqe;
    data.sqe_firmware_bytes = sizeof(kFakeSqe);

    A650Cp cp(io, smmu, data);
    GpuCp &iface = cp;
    Check(cp.Init() == Result::Ok, "A650Cp::Init succeeds with fake IO");
    Check(!cp.IsPoisoned(), "CP starts unpoisoned");

    const UINT32 wptr_after_init = io.wptr_writes;
    const UINT32 diag_after_init = io.diag_reads;
    const UINT64 iova = 0x70001000ull;
    const UINT32 bytes = 64u;
    UINT32 fence_out = 0;

    /* First submit times out because nothing updates memptrs[0]; must latch poisoned_. */
    Check(iface.SubmitIbs(&iova, &bytes, 1, 7, &fence_out) == Result::Timeout,
          "first stalled SubmitIbs returns Timeout");
    Check(cp.IsPoisoned(), "CP is poisoned after first RingKick timeout");
    Check(io.wptr_writes == wptr_after_init + 1, "first stalled submit wrote WPTR once");
    Check(io.diag_reads == diag_after_init + 1, "RingTimeoutDiag ran once on first timeout");

    /* Subsequent submits must fail fast with Fault, without touching WPTR or diag. */
    const UINT32 wptr_after_hang = io.wptr_writes;
    const UINT32 diag_after_hang = io.diag_reads;
    for (UINT32 i = 0; i < 8; i++) {
        Check(iface.SubmitIbs(&iova, &bytes, 1, 8 + i, &fence_out) == Result::Fault,
              "subsequent SubmitIbs while poisoned returns Fault");
    }
    const UINT32 nop_pkt[1] = {0x70000000u};
    Check(iface.SubmitDirect(nop_pkt, 1) == Result::Fault,
          "SubmitDirect while poisoned returns Fault");
    Check(io.wptr_writes == wptr_after_hang, "poisoned CP does not write WPTR again");
    Check(io.diag_reads == diag_after_hang, "poisoned CP does not re-run RingTimeoutDiag");
}

/* ---- M5：异步提交（dagu-gpu-async）的 host 契约 --------------------------------------
 * 三个用例分别钉住三条红线：
 *   1. 异步提交真的立刻返（不调 WaitFence、不跑 RingTimeoutDiag），进度由 FenceProgress 给；
 *   2. 环满时 Busy **不消耗序号**（空号死锁），且不污染 poisoned_；
 *   3. 未 Init 的 CP 必须拒绝给出进度（false），而不是报“已完成”。 */

/* 假 IO：rptr 追上最后写入的 WPTR（Init 的 ME_INIT 存活判据），GMU AHB fence 永远“未 fence”，
 * 并统计 kCpIntStatus 的读数作为“RingTimeoutDiag 真的跑过”的判据。 */
struct ProgressCpIo final : GpuIo {
    UINT32 last_wptr = 0;
    UINT32 wptr_writes = 0;
    UINT32 diag_reads = 0;
    Result Map(const GpuPlatformData &) override { return Result::Ok; }
    VOID Unmap() override {}
    UINT32 Read(Window w, UINT32 off) override
    {
        if (w == Window::Gpu && off == regs::kCpRbRptr * 4) return last_wptr;
        if (w == Window::Gpu && off == regs::kCpIntStatus * 4) ++diag_reads;
        return 0;   /* GMU AHB_FENCE_STATUS = 0 → 永远未 fence，WPTR 写入一次成功 */
    }
    VOID Write(Window w, UINT32 off, UINT32 v) override
    {
        if (w == Window::Gpu && off == regs::kCpRbWptr * 4) {
            last_wptr = v;
            ++wptr_writes;
        }
    }
    VOID Barrier() override {}
    VOID DelayUs(UINT32) override {}
};

static GpuPlatformData CpTestData()
{
    /* 16 字节假 SQE（首 4 字节是 header，LoadSqe 跳过它后逐词回读校验）。 */
    static const UINT8 kFakeSqe[16] = {
        0x01, 0x00, 0x00, 0x00,
        0x11, 0x22, 0x33, 0x44,
        0x55, 0x66, 0x77, 0x88,
        0x99, 0xaa, 0xbb, 0xcc,
    };
    GpuPlatformData data{};
    data.sqe_firmware = kFakeSqe;
    data.sqe_firmware_bytes = sizeof(kFakeSqe);
    return data;
}

static VOID A650CpAsyncSubmitReturnsImmediately()
{
    ProgressCpIo io;
    MockSmmu smmu;
    GpuPlatformData data = CpTestData();
    A650Cp cp(io, smmu, data);
    GpuCp &iface = cp;
    Check(cp.Init() == Result::Ok, "async: A650Cp::Init succeeds with fake IO");
    Check(!cp.AsyncEnabled(), "async: submit mode is synchronous by default");

    const UINT32 diag_after_init = io.diag_reads;
    cp.SetAsyncForTest(true);
    Check(cp.AsyncEnabled(), "async: SetAsyncForTest turns async submit on");

    const UINT64 iova = 0x70001000ull;
    const UINT32 bytes = 64u;
    UINT32 fence_out = 0;
    const Result r = iface.SubmitIbs(&iova, &bytes, 1, 0u, &fence_out);
    Check(r == Result::Ok, "async: SubmitIbs returns Ok without waiting for the fence");
    Check(fence_out != 0u, "async: SubmitIbs still hands out a fence number");
    Check(io.diag_reads == diag_after_init, "async: async submit does not run RingTimeoutDiag");
    Check(io.wptr_writes > 0u, "async: async submit pushed CP_RB_WPTR");

    UINT32 issued = 0, retired = 0;
    Check(cp.FenceProgress(&issued, &retired), "async: FenceProgress available after submit");
    Check(issued == fence_out, "async: issued is the fence that was handed out");
    Check(retired == 0u, "async: nothing retired yet (CP has not written memptrs.fence)");
    Check(iface.WaitFenceTimeout(fence_out, 0ull) == Result::Timeout,
          "async: polling wait reports not retired yet");
    Check(cp.FenceProgress(&issued, &retired) && retired == 0u,
          "async: FenceProgress still reports not retired");

    cp.HostWriteFenceForTest(fence_out);
    Check(iface.WaitFence(fence_out) == Result::Ok,
          "async: WaitFence sees the fence once the CP writes it");
    Check(cp.FenceProgress(&issued, &retired), "async: FenceProgress available after retire");
    Check(issued == fence_out && retired == fence_out,
          "async: issued == retired after the CP wrote the fence");
    Check(!cp.IsPoisoned(), "async: a successful async submit does not poison the CP");
}

static VOID A650CpAsyncRingBusyDoesNotBurnSeq()
{
    ProgressCpIo io;
    MockSmmu smmu;
    GpuPlatformData data = CpTestData();
    A650Cp cp(io, smmu, data);
    GpuCp &iface = cp;
    Check(cp.Init() == Result::Ok, "ring busy: A650Cp::Init succeeds");
    cp.SetAsyncForTest(true);

    const UINT64 iova = 0x70001000ull;
    const UINT32 bytes = 64u;
    UINT32 fence_out = 0;
    UINT32 ok_submits = 0;
    Result r = Result::Ok;
    /* 32 KiB 环 = 8192 dwords，一次单 IB 提交占 18 词：一直提到环满为止。 */
    for (UINT32 i = 0; i < 1000u; i++) {
        r = iface.SubmitIbs(&iova, &bytes, 1, 0u, &fence_out);
        if (r != Result::Ok) break;
        ok_submits++;
    }
    Check(r == Result::Busy, "ring busy: a full ring makes SubmitIbs return Busy");
    Check(ok_submits > 100u, "ring busy: the ring really was filled by successful submits");

    UINT32 issued_before = 0, retired_before = 0;
    Check(cp.FenceProgress(&issued_before, &retired_before),
          "ring busy: FenceProgress still available while full");
    for (UINT32 i = 0; i < 4u; i++) {
        Check(iface.SubmitIbs(&iova, &bytes, 1, 0u, &fence_out) == Result::Busy,
              "ring busy: every retry while full is Busy");
    }
    UINT32 issued_after = 0, retired_after = 0;
    Check(cp.FenceProgress(&issued_after, &retired_after),
          "ring busy: FenceProgress available after the retries");
    Check(issued_after == issued_before, "ring busy: Busy does not advance the issued sequence");
    Check(!cp.IsPoisoned(), "ring busy: a full ring does not poison the CP");

    /* 腾空：让 CP 消费到 wptr_，下一次提交必须重新成功且 issued 前进（证明序号从未浪费）。 */
    cp.HostDrainRingForTest();
    const Result again = iface.SubmitIbs(&iova, &bytes, 1, 0u, &fence_out);
    Check(again == Result::Ok, "ring busy: after the CP drains the ring, submit succeeds again");
    Check(fence_out > issued_after, "ring busy: the next successful submit advances the sequence");
}

/* ---- 组 1/3：异步停滞诊断与熔断（dagu-gpu-async=1 的核心缺口）--------------------
 * 异步提交没人等 fence：CP 挂死后既没有 WaitFence 超时，也没有任何日志。契约：
 *   ① issued 前进、retired 在 kAsyncStallNs 内一动不动 → 锁存 poisoned_ + 诊断一次；
 *   ② 该次提交返回 **Timeout**（不是 Busy：Busy 会被当瞬态重试，把挂死藏起来）；
 *   ③ 之后所有提交立刻 Fault（不再写 WPTR、不再重复诊断）；
 *   ④ 首次有未退休提交只落时间戳，绝不第一笔就误判；
 *   ⑤ 纯轮询客户端（WaitFenceTimeout(seq, 0)）同样能触发熔断。 */
static VOID A650CpAsyncStallTripsBreaker()
{
    ProgressCpIo io;
    MockSmmu smmu;
    GpuPlatformData data = CpTestData();
    A650Cp cp(io, smmu, data);
    GpuCp &iface = cp;
    Check(cp.Init() == Result::Ok, "stall: A650Cp::Init succeeds with fake IO");
    Check(!cp.IsPoisoned(), "stall: CP starts unpoisoned");

    const UINT32 diag_after_init = io.diag_reads;
    cp.SetAsyncForTest(true);
    /* 拨表：停滞判据要跨过 kAsyncStallNs，host 单测不能（也不应该）真等 1 秒。 */
    cp.HostSetNowNsForTest(1000000000ull);

    const UINT64 iova = 0x70001000ull;
    const UINT32 bytes = 64u;
    UINT32 fence_out = 0;

    /* ④ 第一笔：issued 前进、retired 还是 0 —— 这是"起点"，绝不能被判成停滞。 */
    Check(iface.SubmitIbs(&iova, &bytes, 1, 0u, &fence_out) == Result::Ok,
          "stall: the first async submit succeeds");
    Check(!cp.IsPoisoned(), "stall: the first pending submit is not a stall");
    Check(io.diag_reads == diag_after_init, "stall: no RingTimeoutDiag on the first submit");

    /* 推进时间越过门限，仍然没有任何人写 memptrs.fence。 */
    cp.HostSetNowNsForTest(3000000000ull);
    const UINT32 wptr_before_trip = io.wptr_writes;
    Check(iface.SubmitIbs(&iova, &bytes, 1, 0u, &fence_out) == Result::Timeout,
          "stall: a stalled async submit returns Timeout (never Busy)");
    Check(cp.IsPoisoned(), "stall: the stalled CP is latched poisoned");
    Check(io.diag_reads == diag_after_init + 1u, "stall: RingTimeoutDiag ran exactly once");
    Check(io.wptr_writes == wptr_before_trip + 1u,
          "stall: the stalled submit still pushed CP_RB_WPTR once");

    /* ③ 熔断后：快速失败，不再碰 WPTR，也不再重复诊断。 */
    const UINT32 wptr_after_trip = io.wptr_writes;
    const UINT32 diag_after_trip = io.diag_reads;
    for (UINT32 i = 0; i < 4u; i++) {
        Check(iface.SubmitIbs(&iova, &bytes, 1, 0u, &fence_out) == Result::Fault,
              "stall: submits after the breaker trips return Fault");
    }
    Check(io.wptr_writes == wptr_after_trip, "stall: a poisoned CP does not write WPTR");
    Check(io.diag_reads == diag_after_trip, "stall: a poisoned CP does not re-run the diag");
    Check(iface.WaitFenceTimeout(fence_out, 0ull) == Result::Fault,
          "stall: a polling wait on a poisoned CP reports Fault");

    /* ⑤ 纯轮询客户端：只调 WaitFenceTimeout(seq, 0) 也必须把挂死报出来。 */
    ProgressCpIo io2;
    GpuPlatformData data2 = CpTestData();
    A650Cp cp2(io2, smmu, data2);
    GpuCp &iface2 = cp2;
    Check(cp2.Init() == Result::Ok, "stall: poll-only CP Init succeeds");
    cp2.SetAsyncForTest(true);
    cp2.HostSetNowNsForTest(1000000000ull);
    UINT32 poll_fence = 0;
    Check(iface2.SubmitIbs(&iova, &bytes, 1, 0u, &poll_fence) == Result::Ok,
          "stall: poll-only first submit succeeds");
    cp2.HostSetNowNsForTest(3000000000ull);
    Check(iface2.WaitFenceTimeout(poll_fence, 0ull) == Result::Fault,
          "stall: poll-only wait reports Fault instead of polling forever");
    Check(cp2.IsPoisoned(), "stall: poll-only wait trips the breaker");
}

/* ---- 组 2a：rptr 越界 fail-closed --------------------------------------------------
 * 越界 rptr 不是"环空"。旧代码按 in_ring = 0 处理，接着就会把新包写进 CP 还没读的
 * 槽里（环内容被踩坏 = 不可恢复的 CP hang）。契约：返回 Fault、锁存 poisoned_、
 * wptr_ 与环槽一个字节都不动、WPTR 不写、序号不消耗、诊断只跑一次（锁外）。 */
static VOID A650CpRptrOutOfRangeFailsClosed()
{
    ProgressCpIo io;
    MockSmmu smmu;
    GpuPlatformData data = CpTestData();
    A650Cp cp(io, smmu, data);
    GpuCp &iface = cp;
    Check(cp.Init() == Result::Ok, "rptr: A650Cp::Init succeeds with fake IO");
    cp.SetAsyncForTest(true);

    UINT32 *ring = cp.HostRingForTest();
    Check(ring != nullptr, "rptr: the ring buffer view is available");
    /* 环内容快照：fail-closed 的一部分契约就是"一个槽都不许被覆写"。 */
    constexpr UINT32 kSnap = 64u;
    UINT32 before[kSnap];
    for (UINT32 i = 0; i < kSnap; i++) before[i] = ring[i];

    cp.HostSetRptrForTest(0xffffffffu);   /* CP 不可能回出的 rptr */
    const UINT32 wptr_before = cp.Wptr();
    const UINT32 wptr_writes_before = io.wptr_writes;
    const UINT32 diag_before = io.diag_reads;

    const UINT64 iova = 0x70001000ull;
    const UINT32 bytes = 64u;
    UINT32 fence_out = 0;
    const Result r = iface.SubmitIbs(&iova, &bytes, 1, 0u, &fence_out);
    Check(r != Result::Ok, "rptr: an out-of-range rptr never lets a submit succeed");
    Check(r == Result::Fault, "rptr: an out-of-range rptr is reported as Fault (fail-closed)");
    Check(cp.IsPoisoned(), "rptr: an out-of-range rptr latches poisoned_");
    Check(cp.Wptr() == wptr_before, "rptr: wptr did not advance (nothing was enqueued)");
    Check(io.wptr_writes == wptr_writes_before, "rptr: CP_RB_WPTR was not written");
    Check(fence_out == 0u, "rptr: no fence number was handed out");
    Check(io.diag_reads == diag_before + 1u, "rptr: RingTimeoutDiag ran once, out of lock");

    BOOL intact = true;
    for (UINT32 i = 0; i < kSnap; i++) {
        if (ring[i] != before[i]) intact = false;
    }
    Check(intact, "rptr: no ring slot was overwritten");

    /* 环状态已不可信：同一 CP 上后续提交立刻 Fault。 */
    Check(iface.SubmitIbs(&iova, &bytes, 1, 0u, &fence_out) == Result::Fault,
          "rptr: every later submit fails fast with Fault");
}

/* ---- 组 2b：WriteWptrFenced 持续 fenced 时不得报假 Ok -------------------------------
 * GMU fenced 期间写 CP_RB_WPTR 是**静默丢弃**的（参考实现 writeWptr 的 200 次重试就是
 * 为这个存在的）。旧代码重试到上限后 return Ok，调用方于是抬高 issued_seq_，
 * "号发出去、fence 永远不来"。契约：回 Timeout，且 issued 不前进。 */
struct FencedWptrCpIo final : GpuIo {
    UINT32 last_wptr = 0;
    UINT32 wptr_writes = 0;
    Result Map(const GpuPlatformData &) override { return Result::Ok; }
    VOID Unmap() override {}
    UINT32 Read(Window w, UINT32 off) override
    {
        if (w == Window::Gpu && off == regs::kCpRbRptr * 4) return last_wptr;
        /* GMU AHB_FENCE_STATUS 的 bit0 = fenced：永远置位 = WPTR 永远写不出去。 */
        if (w == Window::Gmu && off == regs::kGmuAhbFenceStatus * 4) return 1u;
        return 0;
    }
    VOID Write(Window w, UINT32 off, UINT32 v) override
    {
        if (w == Window::Gpu && off == regs::kCpRbWptr * 4) {
            last_wptr = v;
            ++wptr_writes;
        }
    }
    VOID Barrier() override {}
    VOID DelayUs(UINT32) override {}
};

static VOID A650CpWptrFencedFailsInsteadOfOk()
{
    FencedWptrCpIo io;
    MockSmmu smmu;
    GpuPlatformData data = CpTestData();
    A650Cp cp(io, smmu, data);
    GpuCp &iface = cp;
    /* ME_INIT 走的是直写 CP_RB_WPTR（不经 fenced 协议）+ 等 rptr，所以 Init 仍能成功。 */
    Check(cp.Init() == Result::Ok, "wptr: A650Cp::Init succeeds with fake IO");
    cp.SetAsyncForTest(true);

    UINT32 issued_before = 123, retired_before = 456;
    Check(cp.FenceProgress(&issued_before, &retired_before),
          "wptr: FenceProgress is available before the submit");
    Check(issued_before == 0u, "wptr: nothing issued right after Init");

    const UINT64 iova = 0x70001000ull;
    const UINT32 bytes = 64u;
    UINT32 fence_out = 0;
    const Result r = iface.SubmitIbs(&iova, &bytes, 1, 0u, &fence_out);
    Check(r == Result::Timeout,
          "wptr: a permanently fenced CP_RB_WPTR write makes SubmitIbs return Timeout");
    Check(!cp.IsPoisoned(), "wptr: a dropped WPTR write alone does not poison the CP");

    UINT32 issued_after = 123, retired_after = 456;
    Check(cp.FenceProgress(&issued_after, &retired_after),
          "wptr: FenceProgress is available after the failed submit");
    Check(issued_after == 0u, "wptr: the issued watermark did not advance on a dropped write");
    Check(cp.WptrRetries() > 0, "wptr: the fenced retry counter recorded the attempts");
}

/* ---- 组 4：未 Init 时的 WaitFenceTimeout 必须返回 Argument 而不是段错 -----------------
 * Turnip 会在 GPU 还没起来的窗口里就发 WaitFence；旧代码直接对 memptrs_.cpu（nullptr）
 * 做指针运算 + 解引用。 */
static VOID A650CpWaitFenceTimeoutUnready()
{
    ProgressCpIo io;
    MockSmmu smmu;
    GpuPlatformData data = CpTestData();
    A650Cp cp(io, smmu, data);
    GpuCp &iface = cp;

    Check(!cp.Ready(), "unready wait: CP is not ready before Init");
    Check(iface.WaitFenceTimeout(1, 0ull) == Result::Argument,
          "unready wait: polling wait returns Argument (no null dereference)");
    Check(iface.WaitFenceTimeout(1, 1000000000ull) == Result::Argument,
          "unready wait: blocking wait returns Argument too");
    Check(!cp.FenceProgress(nullptr, nullptr),
          "unready wait: an unready CP still reports no trustworthy progress");

    /* 没有 Init 就不该有任何副作用：准备就绪后同一接口正常工作。 */
    Check(cp.Init() == Result::Ok, "unready wait: Init still succeeds afterwards");
    Check(cp.Ready(), "unready wait: CP is ready after Init");
}

static VOID A650CpFenceProgressUnready()
{
    ProgressCpIo io;
    MockSmmu smmu;
    GpuPlatformData data = CpTestData();
    A650Cp cp(io, smmu, data);

    UINT32 issued = 123, retired = 456;
    Check(!cp.Ready(), "fence progress: CP is not ready before Init");
    Check(!cp.FenceProgress(&issued, &retired), "fence progress: an unready CP reports false");
    Check(issued == 123 && retired == 456,
          "fence progress: false must not fabricate progress");
    Check(!cp.FenceProgress(nullptr, nullptr), "fence progress: NULL outputs are tolerated");

    Check(cp.Init() == Result::Ok, "fence progress: Init succeeds");
    Check(cp.Ready(), "fence progress: CP is ready after Init");
    Check(cp.FenceProgress(&issued, &retired), "fence progress: a ready CP reports true");
    Check(issued == 0u && retired == 0u,
          "fence progress: no sequence issued or retired right after Init");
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


/* ======================================================================== *
 * GAP-22 Phase 1：双 context bank 拆分 + 按需页表池 + 硬件探针
 * ======================================================================== */

static constexpr UINT32 kSplitId0 = 0x4c017e06u;   /* NUMSMRG = 6、无 EXIDS（真机读回值） */
static constexpr UINT32 kSplitId1 = 0x20000005u;   /* NUMCB  = 5（ID1[7:0]） */

static GpuPlatformData SmmuTestData()
{
    GpuPlatformData data = MockData();
    data.bytes[(UINT32)Window::Smmu] = 0x10000;
    return data;
}

/* ID/全局寄存器的“上电后”快照：sACR 带 CACHE_LOCK、sCR0 全 1、SMR 有 handoff 值。 */
static VOID SmmuPresetIdleState(MockRegIo &io)
{
    io.Preset(Window::Smmu, kSmmuId0, kSplitId0);
    io.Preset(Window::Smmu, kSmmuId1, kSplitId1);
    io.Preset(Window::Smmu, kSmmuId2, 0u);
    io.Preset(Window::Smmu, kSmmuSAcr, kSmmuAcrCacheLock | 0x1u);
    io.Preset(Window::Smmu, kSmmuSCr0, 0xffffffffu);
    io.Preset(Window::Smmu, kSmmuSmrBase, 0xdeadbeefu);
}

static UINT64 SmmuReadTtbr0(MockRegIo &io, UINT32 bank)
{
    const UINT32 cb = SmmuCbOffset(bank);
    return ((UINT64)io.Value(Window::Smmu, cb + kCbTtbr0Hi) << 32) |
           (UINT64)io.Value(Window::Smmu, cb + kCbTtbr0Lo);
}

static UINT32 SmmuS2crCbndx(MockRegIo &io, UINT32 index)
{
    return io.Value(Window::Smmu, kSmmuS2crBase + index * 4) & 0xffu;
}

/* 1) 双 CB 的 S2CR 路由 + 两个地址空间互不可见。 */
static VOID A650SmmuSplitRouting()
{
    MockRegIo io;
    SmmuPresetIdleState(io);
    GpuPlatformData data = SmmuTestData();
    A650Smmu smmu(io, data);

    Check(smmu.Start() == Result::Ok, "split: smmu start");
    Check(smmu.IsSplitCb(), "split: cb1 probe enables the dual context banks");
    Check(smmu.AsidBits() == 16u, "split: probe reports a 16-bit ASID");
    Check(smmu.InitContext() == Result::Ok, "split: init context");

    /* 路由（v115：4 条带 mask 的条目，索引 = 条目序号而不是 stream ID）：
     *   SMR[0]={0,0x401} → CB0、SMR[1]={2,0x400} → CB0（GPU/CP）
     *   SMR[2]={4,0x400} → CB1、SMR[3]={5,0x400} → CB1（GMU）
     * SMR[4..5] 保持"不匹配 + FAULT"。 */
    for (UINT32 i = 0; i < 2u; i++) {
        Check(SmmuS2crCbndx(io, i) == 0u, "split: GPU/CP streams route to CB0");
    }
    for (UINT32 i = 2u; i < 4u; i++) {
        Check(SmmuS2crCbndx(io, i) == 1u, "split: GMU streams route to CB1");
    }
    for (UINT32 i = 4u; i < 6u; i++) {
        Check(io.Value(Window::Smmu, kSmmuSmrBase + i * 4) == 0u,
              "split: unused SMR slot stays invalid");
        const UINT32 s2cr = io.Value(Window::Smmu, kSmmuS2crBase + i * 4);
        Check(((s2cr >> kS2crTypeShift) & kS2crTypeMask) == kS2crTypeFault,
              "split: unused S2CR stays FAULT");
    }

    Check(smmu.MapVm(kGmuVm, 0x4000ull, 0x200000ull, 0x4000) == Result::Ok,
          "split: map the GMU icache window in the GMU address space");
    Check(smmu.MapVm(kGmuVm, 0x60000000ull, 0x300000ull, 0x4000) == Result::Ok,
          "split: map the GMU dummy page in the GMU address space");
    UINT64 gmu_leaf = 0, kernel_leaf = 0;
    Check(smmu.DescribeVm(kGmuVm, 0x4000ull, &gmu_leaf) == Result::Ok && gmu_leaf != 0,
          "split: the GMU mapping is visible through the GMU address space");
    Check(smmu.DescribeVm(kKernelVm, 0x4000ull, &kernel_leaf) == Result::Ok && kernel_leaf == 0,
          "split: the GMU mapping is invisible to the kernel address space");
    Check(smmu.VmTtbr0ForTest(kGmuVm) != smmu.VmTtbr0ForTest(kKernelVm),
          "split: the two banks use different root tables");
    smmu.Stop();
}

/* 2) CB1 的完整编程序列（与 CB0 逐字段同构，但根表/ASID 来自 gmu_vm_）。 */
static VOID A650SmmuCb1Programming()
{
    MockRegIo io;
    SmmuPresetIdleState(io);
    GpuPlatformData data = SmmuTestData();
    A650Smmu smmu(io, data);

    Check(smmu.Start() == Result::Ok && smmu.IsSplitCb(), "cb1 prog: split is active");
    Check(smmu.InitContext() == Result::Ok, "cb1 prog: init context");

    const UINT32 cb1 = SmmuCbOffset(kSmmuCbGmu);
    Check(io.Value(Window::Smmu, SmmuCbarOffset(kSmmuCbGmu)) == kCbarStage1Bypass,
          "cb1 prog: CBAR1 = 0x1f300 (stage-1 translate, stage-2 bypass)");
    Check(io.Value(Window::Smmu, SmmuCba2rOffset(kSmmuCbGmu)) == kCba2rVa64,
          "cb1 prog: CBA2R1 = 1 (AArch64)");
    Check(io.Value(Window::Smmu, cb1 + kCbTcr2) == kTcr2Asid16Ps36,
          "cb1 prog: CB1.TCR2 = 0x38011");
    Check(io.Value(Window::Smmu, cb1 + kCbTcr) == kTcrStage1Va32,
          "cb1 prog: CB1.TCR = 0x80802020");
    Check(io.Value(Window::Smmu, cb1 + kCbMair0) == kMair0NcWb,
          "cb1 prog: CB1.MAIR0 = 0xff44");
    Check(io.Value(Window::Smmu, cb1 + kCbSctlr) == kSctlrStage1Enable,
          "cb1 prog: CB1.SCTLR = 0x1167");
    Check((io.Value(Window::Smmu, cb1 + kCbActlr) & kCbActlrCpre) == 0u,
          "cb1 prog: CB1.ACTLR.CPRE is cleared");

    const UINT64 ttbr0 = SmmuReadTtbr0(io, kSmmuCbGmu);
    Check(ttbr0 != 0 && (ttbr0 & 0xfffull) == 0,
          "cb1 prog: CB1.TTBR0 points at a 4K-aligned root table");
    Check((ttbr0 >> 48) == 1ull, "cb1 prog: CB1.TTBR0 carries ASID 1");
    Check(ttbr0 == smmu.VmTtbr0ForTest(kGmuVm),
          "cb1 prog: CB1.TTBR0 is gmu_vm_'s ASID<<48|RootPa");
    smmu.Stop();
}

/* 3) 探针失败 → fail-closed 单 CB0：绝不写任何 cbndx=1 路由。 */
static VOID A650SmmuCb1ProbeFailClosed()
{
    const UINT32 cb1 = SmmuCbOffset(kSmmuCbGmu);
    for (UINT32 mode = 0; mode < 2u; mode++) {
        MockRegIo io;
        SmmuPresetIdleState(io);
        if (mode == 0u) {
            /* CBAR(1) 读回 0：CB1 的寄存器块根本不存在/被固件锁住。 */
            io.Override(Window::Smmu, SmmuCbarOffset(kSmmuCbGmu), 0u);
        } else {
            /* TTBR0 读回 0：CB1 存在但页表基址寄存器不可写。 */
            io.Override(Window::Smmu, cb1 + kCbTtbr0Lo, 0u);
            io.Override(Window::Smmu, cb1 + kCbTtbr0Hi, 0u);
        }
        GpuPlatformData data = SmmuTestData();
        A650Smmu smmu(io, data);

        Check(smmu.ProbeCb1AndAsid() == Result::SmmuFailed,
              "fail-closed: the probe reports SmmuFailed on a dead CB1");
        Check(smmu.AsidBits() == 0u, "fail-closed: no ASID width claimed after a failed probe");
        Check(smmu.Start() == Result::Ok, "fail-closed: start still succeeds on single CB0");
        Check(!smmu.IsSplitCb(), "fail-closed: IsSplitCb() is false");
        Check(smmu.InitContext() == Result::Ok, "fail-closed: init context on CB0");
        for (UINT32 i = 0; i < 6u; i++) {
            Check(SmmuS2crCbndx(io, i) == 0u,
                  "fail-closed: every stream stays on CB0, zero cbndx=1 residue");
        }
        Check(smmu.MapVm(kGmuVm, 0x4000ull, 0x200000ull, 0x4000) == Result::Ok,
              "fail-closed: the GMU map still succeeds");
        UINT64 leaf = 0;
        Check(smmu.DescribeVm(kKernelVm, 0x4000ull, &leaf) == Result::Ok && leaf != 0,
              "fail-closed: the GMU mapping falls back into the kernel VM (CB0)");
        Check(smmu.VmTtbr0ForTest(kGmuVm) == smmu.VmTtbr0ForTest(kKernelVm),
              "fail-closed: kGmuVm resolves to the kernel VM");
        smmu.Stop();
    }
}

/* 4) ASID 位宽探测：原样回读 = 16 bit；只保留低 8 位 = 8 bit。 */
static VOID A650SmmuAsidWidthProbe()
{
    {
        MockRegIo io;
        SmmuPresetIdleState(io);
        GpuPlatformData data = SmmuTestData();
        A650Smmu smmu(io, data);
        Check(smmu.ProbeCb1ForTest() == Result::Ok, "asid: probe ok with a full readback");
        Check(smmu.AsidBits() == 16u, "asid: full 0x1234 readback means 16-bit ASID");
    }
    {
        MockRegIo io;
        SmmuPresetIdleState(io);
        const UINT32 cb1 = SmmuCbOffset(kSmmuCbGmu);
        io.Override(Window::Smmu, cb1 + kCbTtbr0Lo, (UINT32)0x12345000ull);
        /* 8-bit ASID 的回读形状：0x0034_1234_5000（ASID[15:8] 丢掉了，PA 保留）。 */
        io.Override(Window::Smmu, cb1 + kCbTtbr0Hi, 0x00340000u);
        GpuPlatformData data = SmmuTestData();
        A650Smmu smmu(io, data);
        Check(smmu.ProbeCb1ForTest() == Result::Ok, "asid: probe ok with a truncated readback");
        Check(smmu.AsidBits() == 8u, "asid: 0x0034 readback means 8-bit ASID");
    }
}

/* 5) Stop() 在 split 模式下同时关两个 bank。 */
static VOID A650SmmuStopBothBanks()
{
    MockRegIo io;
    SmmuPresetIdleState(io);
    GpuPlatformData data = SmmuTestData();
    A650Smmu smmu(io, data);
    Check(smmu.Start() == Result::Ok && smmu.InitContext() == Result::Ok,
          "stop: smmu up with split active");
    const UINT32 cb0 = SmmuCbOffset(kSmmuCbGpu);
    const UINT32 cb1 = SmmuCbOffset(kSmmuCbGmu);
    Check(io.Value(Window::Smmu, cb0 + kCbSctlr) == kSctlrStage1Enable &&
              io.Value(Window::Smmu, cb1 + kCbSctlr) == kSctlrStage1Enable,
          "stop: both banks are translating before Stop()");
    smmu.Stop();
    Check(io.Value(Window::Smmu, cb0 + kCbSctlr) == 0u, "stop: CB0.SCTLR = 0");
    Check(io.Value(Window::Smmu, cb1 + kCbSctlr) == 0u, "stop: CB1.SCTLR = 0");
}

/* 6) A650PtPool：跨 chunk、乱序释放、chunk 回收、耗尽。 */
static VOID A650PtPoolChunks()
{
    A650PtPool pool;
    pool.SetMaxChunks(2);
    static PtTable tables[A650PtPool::kTablesPerChunk * 2u];
    for (UINT32 i = 0; i < A650PtPool::kTablesPerChunk * 2u; i++) {
        Check(pool.AllocTable(&tables[i]) == Result::Ok, "pt pool: table allocation across 2 chunks");
        Check(tables[i].virt != nullptr && (tables[i].pa & 0xfffull) == 0,
              "pt pool: every table is 4K aligned and backed");
    }
    Check(pool.ChunkCount() == 2u, "pt pool: 128 tables span exactly 2 chunks");
    Check(pool.UsedTables() == 128u, "pt pool: 128 tables recorded as used");
    PtTable extra{};
    Check(pool.AllocTable(&extra) == Result::MemoryFailed, "pt pool: the 129th table is refused");

    /* 乱序（步长 37 与 64 互质 → 正好是一个置换）释放第二块 chunk 的全部表：
     * 位图清位必须与释放顺序无关，最后一张落下时整块 chunk 立即回收。 */
    for (UINT32 k = 0; k < A650PtPool::kTablesPerChunk; k++) {
        const UINT32 idx = A650PtPool::kTablesPerChunk +
                           ((k * 37u) % A650PtPool::kTablesPerChunk);
        Check(pool.FreeTable(tables[idx]) == Result::Ok, "pt pool: out-of-order free accepted");
    }
    Check(pool.ChunkCount() == 1u, "pt pool: the fully free chunk is reclaimed");
    Check(pool.UsedTables() == 64u, "pt pool: used count follows the reclaimed chunk");
    Check(pool.AllocTable(&extra) == Result::Ok, "pt pool: allocation succeeds after reclaim");

    for (UINT32 i = 0; i < A650PtPool::kTablesPerChunk; i++) {
        Check(pool.FreeTable(tables[i]) == Result::Ok, "pt pool: first chunk released");
    }
    Check(pool.FreeTable(extra) == Result::Ok, "pt pool: last table released");
    Check(pool.UsedTables() == 0u, "pt pool: UsedTables() is 0 after a full release");
    Check(pool.ChunkCount() == 1u, "pt pool: one hot chunk is retained (no thrash)");
    Check(pool.PeakTables() == 128u, "pt pool: PeakTables() tracks the high-water mark");
}

/* 7) 页表按需建表：32 MiB 恰好 1 根 + 1 L2 + 16 L3 = 18 张。 */
static VOID A650SmmuPageTableOnDemand()
{
    A650PtPool pool;
    A650SmmuPageTable pt;
    pt.SetPool(&pool);
    Check(pt.Alloc() == Result::Ok, "on-demand: root table allocated");
    Check(pool.UsedTables() == 1u, "on-demand: an empty page table costs exactly one table");
    Check(pt.Map(0x80000000ull, 0x40000000ull, (BYTES)(32u << 20),
                 A650SmmuPageTable::kLeafPriv) == Result::Ok,
          "on-demand: map 32 MiB");
    Check(pool.UsedTables() == 18u, "on-demand: 32 MiB needs 1 root + 1 L2 + 16 L3 = 18 tables");
    UINT64 l1 = 0, l2 = 0, l3 = 0;
    Check(pt.Describe(0x80000000ull + (15ull << 21), &l1, &l2, &l3) == Result::Ok && l3 != 0,
          "on-demand: the last mapped 2 MiB block has a leaf");
    pt.Free();
    Check(pool.UsedTables() == 0u, "on-demand: every table goes back to the pool on Free()");
    Check(pt.Root() == nullptr && pt.RootPa() == 0, "on-demand: root is released");
}

/* 8) Map() 半途池耗尽：一个叶子都不许落盘（两遍写法）。 */
static VOID A650SmmuPageTableMidMapExhaustion()
{
    A650PtPool pool;
    pool.SetMaxChunks(1);   /* 64 张表 */
    static PtTable ballast[54];
    for (UINT32 i = 0; i < 54u; i++) {
        Check(pool.AllocTable(&ballast[i]) == Result::Ok, "mid-map: ballast allocation");
    }
    Check(pool.UsedTables() == 54u, "mid-map: 10 tables left in the pool");

    A650SmmuPageTable pt;
    pt.SetPool(&pool);
    Check(pt.Alloc() == Result::Ok, "mid-map: root table allocated");
    /* 18 MiB = 9 个 2 MiB 块：需要 1 L2 + 9 L3，但只剩 9 张表 → 第 9 张 L3 失败。 */
    Check(pt.Map(0x80000000ull, 0x40000000ull, (BYTES)(18u << 20),
                 A650SmmuPageTable::kLeafPriv) == Result::MemoryFailed,
          "mid-map: exhausting the pool makes Map() fail");
    for (UINT32 i = 0; i < 8u; i++) {
        UINT64 l1 = 0, l2 = 0, l3 = 1;
        Check(pt.Describe(0x80000000ull + ((UINT64)i << 21), &l1, &l2, &l3) == Result::Ok &&
                  l3 == 0,
              "mid-map: no half-written leaf survives the failure (zero PTE leak)");
    }
    {
        UINT64 l1 = 0, l2 = 0, l3 = 1;
        Check(pt.Describe(0x80000000ull + (8ull << 21), &l1, &l2, &l3) == Result::Ok && l3 == 0,
              "mid-map: the block whose L3 could not be built has no leaf either");
    }
    pt.Free();
    for (UINT32 i = 0; i < 54u; i++) {
        Check(pool.FreeTable(ballast[i]) == Result::Ok, "mid-map: ballast released");
    }
    Check(pool.UsedTables() == 0u, "mid-map: the pool is fully returned");
}

/* 9) 真机隔离验收 VerifyCb0Ttbr0Switch() + 双 bank 故障打印。 */
static VOID A650SmmuLiveVerifyAndFaultDump()
{
    /* 寄存器偏移契约（双 CB 拆分后每处都可能是 0x8xxx 或 0x9xxx，钉死数值）：
     * CB1 = 0x9000，故障窗口 = 0x9058/0x9060/0x9064/0x9068。 */
    Check(SmmuCbOffset(kSmmuCbGmu) == 0x9000u && kCbFsr == 0x58u && kCbFarLo == 0x60u &&
              kCbFarHi == 0x64u && kCbFsynr0 == 0x68u,
          "regs: CB1 fault window is 0x9058/0x9060/0x9064/0x9068");

    {
        MockRegIo io;
        SmmuPresetIdleState(io);
        GpuPlatformData data = SmmuTestData();
        A650Smmu smmu(io, data);
        Check(smmu.Start() == Result::Ok && smmu.InitContext() == Result::Ok,
              "live-verify: smmu up with split active");
        Check(smmu.Map(0x2000000ull, 0x400000ull, 0x1000) == Result::Ok,
              "live-verify: map the CP SQE block on CB0");

        const UINT32 cb0 = SmmuCbOffset(kSmmuCbGpu);
        const UINT32 cb1 = SmmuCbOffset(kSmmuCbGmu);
        /* CBn_FSR 是 W1C：真实硬件上 ProgramBank 的“写 0xffffffff 清粘滞位”之后
         * 读回是 0。mock 只是普通寄存器文件，这里手动把两个 bank 的 FSR 归零，
         * 让后面 CB1 无故障的断言与真机语义一致。 */
        io.Preset(Window::Smmu, cb0 + kCbFsr, 0u);
        io.Preset(Window::Smmu, cb1 + kCbFsr, 0u);
        const UINT64 asid1 = smmu.VmTtbr0ForTest(kKernelVm);
        const UINT64 root_pa = asid1 & 0xffffffffffffull;
        /* GAP-22 Phase 2：kernel_vm_ 的 ASID 是 2，探针用的是"既不是 1（CB1）也不是
         * 2（CB0 常态）"的 3 —— 2→3→2 才是一次真正的往返切换。 */
        const UINT64 asid2 = (3ull << 48) | root_pa;
        const UINT32 cb1_snapshot[6] = {
            io.Value(Window::Smmu, SmmuCbarOffset(kSmmuCbGmu)),
            io.Value(Window::Smmu, SmmuCba2rOffset(kSmmuCbGmu)),
            io.Value(Window::Smmu, cb1 + kCbTcr2),
            io.Value(Window::Smmu, cb1 + kCbTtbr0Lo),
            io.Value(Window::Smmu, cb1 + kCbTtbr0Hi),
            io.Value(Window::Smmu, cb1 + kCbSctlr),
        };

        Check(smmu.VerifyCb0Ttbr0Switch() == Result::Ok,
              "live-verify: cb0 ttbr0 ASID 2->3->2 round trip succeeds");
        Check(io.WasWritten(Window::Smmu, cb0 + kCbTtbr0Lo, (UINT32)asid2) &&
                  io.WasWritten(Window::Smmu, cb0 + kCbTtbr0Hi, (UINT32)(asid2 >> 32)),
              "live-verify: ASID 3 (probe, != CB0's 2 and != CB1's 1) was really written into CB0.TTBR0");
        Check(SmmuReadTtbr0(io, kSmmuCbGpu) == asid1,
              "live-verify: CB0.TTBR0 is restored to ASID 2");
        Check(io.Value(Window::Smmu, SmmuCbarOffset(kSmmuCbGmu)) == cb1_snapshot[0] &&
                  io.Value(Window::Smmu, SmmuCba2rOffset(kSmmuCbGmu)) == cb1_snapshot[1] &&
                  io.Value(Window::Smmu, cb1 + kCbTcr2) == cb1_snapshot[2] &&
                  io.Value(Window::Smmu, cb1 + kCbTtbr0Lo) == cb1_snapshot[3] &&
                  io.Value(Window::Smmu, cb1 + kCbTtbr0Hi) == cb1_snapshot[4] &&
                  io.Value(Window::Smmu, cb1 + kCbSctlr) == cb1_snapshot[5],
              "live-verify: switching CB0 leaves every CB1 register untouched");
        smmu.Stop();
    }

    /* 故障打印：干净的映像读两个 bank 但都不报错。 */
    {
        MockRegIo io;
        Check(!DumpSmmuFaultAll(io), "fault-dump: a clean SMMU reports no fault");
        Check(io.WasRead(Window::Smmu, 0x8058u) && io.WasRead(Window::Smmu, 0x8060u) &&
                  io.WasRead(Window::Smmu, 0x8064u) && io.WasRead(Window::Smmu, 0x8068u),
              "fault-dump: CB0's FSR/FAR/FSYNR0 are read");
        Check(io.WasRead(Window::Smmu, 0x9058u) && io.WasRead(Window::Smmu, 0x9060u) &&
                  io.WasRead(Window::Smmu, 0x9064u) && io.WasRead(Window::Smmu, 0x9068u),
              "fault-dump: CB1's FSR/FAR_LO/FAR_HI/FSYNR0 are read too");
    }
    /* CB1 故障必须被认出来：只读 CB0 的旧实现会把它报成 “smmu clean”。 */
    {
        MockRegIo io;
        io.Preset(Window::Smmu, 0x9058u, 0x3u);              /* TF | AFF */
        io.Preset(Window::Smmu, 0x9060u, 0xdeadb000u);
        io.Preset(Window::Smmu, 0x9064u, 0x1u);              /* FAR = 0x1deadb000 */
        io.Preset(Window::Smmu, 0x9068u, 0x40u);             /* IND（取指） */
        Check(DumpSmmuFaultAll(io), "fault-dump: a CB1 fault is reported");
    }
    /* CB0 故障同样要被认出来。 */
    {
        MockRegIo io;
        io.Preset(Window::Smmu, 0x8058u, 0x2u);              /* TF */
        Check(DumpSmmuFaultAll(io), "fault-dump: a CB0 fault is reported");
    }
}

/* ======================================================================== *
 * GAP-22 Phase 2：每进程（每连接）地址空间
 *   - 跨 bank 全局唯一 ASID + 单调分配器
 *   - 进程表共享内核子树 L1[1]（只读）+ 各自拥有用户窗 L1[2..3]
 *   - Submit 侧 CB0.TTBR0 切换（同 VM 快路径 / 跨 VM drain）
 *   - 单进程只发 TLBIASID，绝不 TLBIALL
 *   - A650BoArena 按 VM 隔离（跨 VM 同 VA 放行、同 VM 重叠仍拒）
 *   - 64 并发与反复 open/close 零泄漏
 * ======================================================================== */

/* 一张"既能当 SMMU、又能当 CP"的寄存器文件：写进去的能读回来（SMMU 编程/回读比对
 * 需要），并且按 CP 的语义回读 rptr/WPTR（A650Cp::Init 的 ME_INIT 存活判据）。
 * 另外记录每条写了什么 —— 这是"CB0.TTBR0 到底被写了几次"与"TLBI 用的是 ASID 还是
 * ALL"唯一能在 host 上观测到的证据。 */
struct Phase2Io final : GpuIo {
    struct Rec {
        Window w;
        UINT32 off;
        UINT32 value;
    };
    std::vector<Rec> regs;
    std::vector<Rec> writes;
    UINT32 last_wptr = 0;
    UINT32 wptr_writes = 0;
    UINT32 diag_reads = 0;
    /* 页表池观测（T1 的"TLBI 先于页表释放"判据）：写 TLBIASID 的那一刻把池里已用表
     * 数量记下来 —— 它必须等于销毁前的值，证明页表页那时还活着。 */
    const GpuSmmu *smmu_probe = nullptr;
    UINT32 tables_at_tlbi = 0xffffffffu;
    /* v116：CP 环内切表的假 CP 执行。真机上 WPTR 一推，CP 取到 0x53 包就把
     * CB0.TTBR0 换成 TTBR0。host 没有 CP，测试在 kick 之前设置"CP 这次会把 CB0
     * 写成什么"：正向 = target（探针应通过）；反向 = 旧内核表（模拟 0x53 被静默
     * 丢弃，探针应 fail-closed）。 */
    BOOL cp_exec_update = false;
    UINT64 cp_exec_ttbr0 = 0;

    Result Map(const GpuPlatformData &) override { return Result::Ok; }
    VOID Unmap() override {}
    UINT32 Read(Window w, UINT32 off) override
    {
        if (w == Window::Gpu && off == regs::kCpRbRptr * 4) return last_wptr;
        if (w == Window::Gpu && off == regs::kCpIntStatus * 4) { ++diag_reads; return 0; }
        /* GMU 窗口恒 0 = AHB 未 fence（WPTR 写一次就成功）。 */
        if (w == Window::Gmu) return 0;
        for (const auto &r : regs) {
            if (r.w == w && r.off == off) return r.value;
        }
        return 0;
    }
    VOID Write(Window w, UINT32 off, UINT32 v) override
    {
        writes.push_back({w, off, v});
        if (w == Window::Gpu && off == regs::kCpRbWptr * 4) {
            last_wptr = v;
            ++wptr_writes;
            if (cp_exec_update) {
                /* 一次 kick 只执行一次 0x53（与环里的 9 词包一一对应）。 */
                cp_exec_update = false;
                const UINT32 cb0 = SmmuCbOffset(kSmmuCbGpu);
                Preset(Window::Smmu, cb0 + kCbTtbr0Lo, (UINT32)(cp_exec_ttbr0 & 0xffffffffull));
                Preset(Window::Smmu, cb0 + kCbTtbr0Hi, (UINT32)(cp_exec_ttbr0 >> 32));
            }
        }
        if (w == Window::Smmu && off == SmmuCbOffset(kSmmuCbGpu) + kCbTlbiasid && smmu_probe) {
            tables_at_tlbi = smmu_probe->PtPoolUsedTables();
        }
        for (auto &r : regs) {
            if (r.w == w && r.off == off) { r.value = v; return; }
        }
        regs.push_back({w, off, v});
    }
    VOID Barrier() override {}
    VOID DelayUs(UINT32) override {}

    VOID Preset(Window w, UINT32 off, UINT32 v) { Write(w, off, v); }
    UINT32 Value(Window w, UINT32 off) const
    {
        for (const auto &r : regs) {
            if (r.w == w && r.off == off) return r.value;
        }
        return 0;
    }
    UINT32 CountWrites(Window w, UINT32 off) const
    {
        UINT32 n = 0;
        for (const auto &r : writes) {
            if (r.w == w && r.off == off) ++n;
        }
        return n;
    }
    BOOL WasWritten(Window w, UINT32 off, UINT32 value) const
    {
        for (const auto &r : writes) {
            if (r.w == w && r.off == off && r.value == value) return true;
        }
        return false;
    }
    /* 某次写（最后一次命中的）在写序列里的下标；-1 = 没有。 */
    INT32 LastWriteIndex(Window w, UINT32 off) const
    {
        for (INT32 i = (INT32)writes.size() - 1; i >= 0; --i) {
            if (writes[(size_t)i].w == w && writes[(size_t)i].off == off) return i;
        }
        return -1;
    }
};

static VOID Phase2PresetSmmu(Phase2Io &io)
{
    io.Preset(Window::Smmu, kSmmuId0, kSplitId0);
    io.Preset(Window::Smmu, kSmmuId1, kSplitId1);
    io.Preset(Window::Smmu, kSmmuId2, 0u);
    io.Preset(Window::Smmu, kSmmuSAcr, kSmmuAcrCacheLock | 0x1u);
    io.Preset(Window::Smmu, kSmmuSCr0, 0xffffffffu);
    io.Preset(Window::Smmu, kSmmuSmrBase, 0xdeadbeefu);
}

/* 一个已经起来的分裂 SMMU（CB0 + CB1 + 上下文使能）。 */
struct Phase2SmmuRig {
    Phase2Io io;
    GpuPlatformData data;
    A650Smmu smmu;

    Phase2SmmuRig() : data(SmmuTestData()), smmu(io, data)
    {
        Phase2PresetSmmu(io);
        (void)smmu.Start();
        (void)smmu.InitContext();
        io.smmu_probe = &smmu;
    }
};

/* 一个已经起来的分裂 SMMU + 一个跑起来的 CP（两者共用同一张寄存器文件，就像真机）。 */
struct Phase2CpRig {
    Phase2Io io;
    GpuPlatformData smmuData;
    GpuPlatformData cpData;
    A650Smmu smmu;
    A650Cp cp;

    Phase2CpRig()
        : smmuData(SmmuTestData()), cpData(CpTestData()), smmu(io, smmuData),
          cp(io, smmu, cpData)
    {
        Phase2PresetSmmu(io);
        (void)smmu.Start();
        (void)smmu.InitContext();
        io.smmu_probe = &smmu;
    }
};

/* 1) ASID 唯一性与回收顺序：30 个 VM 的 ASID 互不相同、都 >= 16、不与 1/2 冲突；
 *    销毁时 TLBIASID 必须发生在页表页归还**之前**，池用量精确回落 1。 */
static VOID A650SmmuProcVmAsidAllocator()
{
    Phase2SmmuRig rig;
    Check(rig.smmu.IsSplitCb(), "phase2 asid: dual CB is up");

    constexpr UINT32 kCount = 30u;
    UINT32 vms[kCount] = {0};
    for (UINT32 i = 0; i < kCount; i++) {
        Check(rig.smmu.CreateVm((INT32)(100 + i), "proc", &vms[i]) == Result::Ok,
              "phase2 asid: CreateVm succeeds");
        Check(vms[i] >= kFirstProcVm, "phase2 asid: vm id starts at kFirstProcVm");
    }
    Check(rig.smmu.LiveProcVmCount() == kCount, "phase2 asid: 30 live process VMs");

    /* 互不相同 + 不撞固定身份（kernel=2 / gmu=1）。 */
    for (UINT32 i = 0; i < kCount; i++) {
        const UINT32 asidi = rig.smmu.VmAsidForTest(vms[i]);
        Check(asidi >= kFirstProcVm, "phase2 asid: every process ASID is >= 16");
        Check(asidi != 1u && asidi != 2u,
              "phase2 asid: no process ASID collides with CB1 (1) or CB0 kernel (2)");
        for (UINT32 j = i + 1u; j < kCount; j++) {
            Check(asidi != rig.smmu.VmAsidForTest(vms[j]),
                  "phase2 asid: process ASIDs are globally unique");
        }
    }
    /* 根表各不相同（每连接一张）。 */
    Check(rig.smmu.VmTtbr0ForTest(vms[0]) != rig.smmu.VmTtbr0ForTest(vms[1]),
          "phase2 asid: two process VMs never share a root table");

    const UINT32 used_before = rig.smmu.PtPoolUsedTables();
    const UINT32 asid0 = rig.smmu.VmAsidForTest(vms[0]);
    /* 基线：InitContext 的 ProgramBank 自己会发两次 TLBIALL（内核/GMU 上下文编程），
     * 所以"进程 VM 从不 TLBIALL"必须相对**销毁之前**计数，而不是绝对 0。 */
    const UINT32 all_before = rig.io.CountWrites(Window::Smmu, SmmuCbOffset(kSmmuCbGpu) + kCbTlbiall);
    rig.io.tables_at_tlbi = 0xffffffffu;
    rig.smmu.DestroyVm(vms[0]);
    Check(rig.io.WasWritten(Window::Smmu, SmmuCbOffset(kSmmuCbGpu) + kCbTlbiasid, asid0),
          "phase2 asid: destroy issues TLBIASID with the VM's own ASID");
    Check(rig.io.tables_at_tlbi == used_before,
          "phase2 asid: TLBIASID happens BEFORE the page tables are returned to the pool");
    Check(rig.io.CountWrites(Window::Smmu, SmmuCbOffset(kSmmuCbGpu) + kCbTlbiall) == all_before,
          "phase2 asid: destroying a process VM never issues TLBIALL");
    Check(rig.smmu.PtPoolUsedTables() == used_before - 1u,
          "phase2 asid: exactly one root table goes back to the pool");
    Check(rig.smmu.LiveProcVmCount() == kCount - 1u, "phase2 asid: live count follows destroy");
}

/* 2) 共享内核子树 L1[1]：两张进程表的 L1[1] 都等于 kernel_vm_ 的，L1[2] 各自不同；
 *    先建 VM 再往 kernel_vm_ 映射，两张表立即可见；进程表不许写/拆内核区间；
 *    DestroyVm(A) 之后 kernel_vm_ 与 VM B 的 L1[1] 完整无损。 */
static VOID A650SmmuSharedKernelSubtree()
{
    Phase2SmmuRig rig;
    UINT32 vmA = 0, vmB = 0;
    Check(rig.smmu.CreateVm(11, "A", &vmA) == Result::Ok, "shared l1: vm A created");
    Check(rig.smmu.CreateVm(12, "B", &vmB) == Result::Ok, "shared l1: vm B created");

    /* 各自映射一块用户窗内存，逼出各自的 L2（L1[2]）。 */
    Check(rig.smmu.MapUnprivAttrsVm(vmA, 0x80000000ull, 0x400000ull, 0x1000, 0u, 2u) == Result::Ok,
          "shared l1: vm A maps in its own user window");
    Check(rig.smmu.MapUnprivAttrsVm(vmB, 0x80000000ull, 0x500000ull, 0x1000, 0u, 2u) == Result::Ok,
          "shared l1: vm B maps the SAME user VA (different page)");

    const UINT64 kern_l1 = rig.smmu.VmRootEntryForTest(kKernelVm, 1u);
    Check(kern_l1 != 0ull, "shared l1: kernel L1[1] subtree exists");
    Check(rig.smmu.VmRootEntryForTest(vmA, 1u) == kern_l1,
          "shared l1: vm A's root[1] is the kernel L2 (shared, not copied)");
    Check(rig.smmu.VmRootEntryForTest(vmB, 1u) == kern_l1,
          "shared l1: vm B's root[1] is the same kernel L2");
    Check(rig.smmu.VmRootEntryForTest(vmA, 2u) != rig.smmu.VmRootEntryForTest(vmB, 2u),
          "shared l1: each process VM owns its own L1[2] (private user window)");
    Check(rig.smmu.VmRootEntryForTest(vmA, 2u) != 0ull &&
              rig.smmu.VmRootEntryForTest(vmB, 2u) != 0ull,
          "shared l1: the private L1[2] tables are really allocated");

    /* 先建 VM、后映射内核 BO：两张进程表立即可见（共享 L2 的直接后果）。 */
    Check(rig.smmu.Map(0x70000000ull, 0x600000ull, 0x1000) == Result::Ok,
          "shared l1: map a kernel BO into the kernel window after the VMs exist");
    UINT64 leafA = 0, leafB = 0, leafK = 0;
    Check(rig.smmu.DescribeVm(vmA, 0x70000000ull, &leafA) == Result::Ok && leafA != 0ull,
          "shared l1: the new kernel mapping is immediately visible to vm A");
    Check(rig.smmu.DescribeVm(vmB, 0x70000000ull, &leafB) == Result::Ok && leafB != 0ull,
          "shared l1: ... and to vm B");
    Check(rig.smmu.DescribeVm(kKernelVm, 0x70000000ull, &leafK) == Result::Ok && leafK == leafA,
          "shared l1: the leaf is literally the same PTE (one table, not a copy)");

    /* 进程表对内核区间只读：Map / Unmap 都必须被拒（CB0 的 SQE 就在 0x61000000）。 */
    Check(rig.smmu.Map(0x61000000ull, 0x610000ull, 0x1000) == Result::Ok,
          "shared l1: map the CP SQE block in the kernel VM");
    UINT64 sqe_before = 0;
    Check(rig.smmu.DescribeVm(kKernelVm, 0x61000000ull, &sqe_before) == Result::Ok &&
              sqe_before != 0ull,
          "shared l1: the SQE leaf exists before the hostile attempt");
    Check(rig.smmu.MapVm(vmA, 0x61000000ull, 0x700000ull, 0x1000) != Result::Ok,
          "shared l1: a process VM cannot Map over the shared kernel subtree");
    rig.smmu.UnmapVm(vmA, 0x61000000ull, 0x1000);
    UINT64 sqe_after = 0;
    Check(rig.smmu.DescribeVm(kKernelVm, 0x61000000ull, &sqe_after) == Result::Ok &&
              sqe_after == sqe_before,
          "shared l1: a process VM cannot Unmap the shared kernel subtree either");

    /* 销毁 A：内核子树与 B 的视图都必须原样完好。 */
    rig.smmu.DestroyVm(vmA);
    Check(rig.smmu.VmRootEntryForTest(kKernelVm, 1u) == kern_l1,
          "shared l1: DestroyVm(A) leaves the kernel L1[1] intact");
    Check(rig.smmu.VmRootEntryForTest(vmB, 1u) == kern_l1,
          "shared l1: ... and VM B still points at it");
    UINT64 leafB_after = 0;
    Check(rig.smmu.DescribeVm(vmB, 0x70000000ull, &leafB_after) == Result::Ok &&
              leafB_after == leafB,
          "shared l1: VM B's kernel-window mapping survives A's destruction");
    rig.smmu.DestroyVm(vmB);
    Check(rig.smmu.LiveProcVmCount() == 0u, "shared l1: both VMs destroyed");
}

/* 3) 同 VM 零切表快路径：连续 20 次提交只写一次 CB0.TTBR0。 */
static VOID A650CpSameVmFastPath()
{
    Phase2CpRig rig;
    Check(rig.cp.Init() == Result::Ok, "fast path: CP init on a live SMMU");
    rig.cp.SetAsyncForTest(true);

    UINT32 vmA = 0;
    Check(rig.smmu.CreateVm(21, "fastpath", &vmA) == Result::Ok, "fast path: vm created");

    /* 计数基线取在"Init 已经把内核 TTBR0 写进去"之后。 */
    const UINT32 cb0_ttbr0_lo = SmmuCbOffset(kSmmuCbGpu) + kCbTtbr0Lo;
    const UINT32 ttbr0_writes_before = rig.io.CountWrites(Window::Smmu, cb0_ttbr0_lo);

    const UINT64 iova = 0x70001000ull;
    const UINT32 bytes = 64u;
    UINT32 fence = 0;
    for (UINT32 i = 0; i < 20u; i++) {
        const Result r = rig.cp.SubmitIbsVm(vmA, &iova, &bytes, 1u, 0u, &fence);
        Check(r == Result::Ok, "fast path: every submit to the same VM succeeds");
        /* 立刻让 fence 退休，避免异步停滞判据跨过 1 s 门限（host 上是真实时钟）。 */
        rig.cp.HostWriteFenceForTest(fence);
    }
    Check(rig.io.CountWrites(Window::Smmu, cb0_ttbr0_lo) == ttbr0_writes_before + 1u,
          "fast path: 20 submits to one VM write CB0.TTBR0 exactly once");

    UINT64 switches = 0, drain_total = 0, drain_max = 0;
    rig.cp.VmSwitchStats(&switches, &drain_total, &drain_max);
    Check(switches == 1ull, "fast path: VmSwitchStats reports exactly one switch");
    Check(rig.cp.ActiveVmForTest() == vmA, "fast path: the active VM stayed on A");
    Check(rig.smmu.ActiveVm() == vmA, "fast path: the SMMU agrees on the active VM");
    rig.cp.QuiesceAndDetachVm(vmA);
    rig.smmu.DestroyVm(vmA);
}

/* 4) 跨 VM 切表：kernel→A→B→A 共 3 次，且每次切表前上一笔 fence 都已退休。 */
static VOID A650CpCrossVmSwitching()
{
    Phase2CpRig rig;
    Check(rig.cp.Init() == Result::Ok, "cross vm: CP init");
    rig.cp.SetAsyncForTest(true);

    UINT32 vmA = 0, vmB = 0;
    Check(rig.smmu.CreateVm(31, "A", &vmA) == Result::Ok, "cross vm: vm A created");
    Check(rig.smmu.CreateVm(32, "B", &vmB) == Result::Ok, "cross vm: vm B created");

    const UINT64 iova = 0x70001000ull;
    const UINT32 bytes = 64u;
    const UINT32 cb0_ttbr0_lo = SmmuCbOffset(kSmmuCbGpu) + kCbTtbr0Lo;
    const UINT32 base = rig.io.CountWrites(Window::Smmu, cb0_ttbr0_lo);
    UINT32 fence = 0;

    const UINT32 order[3] = {vmA, vmB, vmA};
    for (UINT32 i = 0; i < 3u; i++) {
        const Result r = rig.cp.SubmitIbsVm(order[i], &iova, &bytes, 1u, 0u, &fence);
        Check(r == Result::Ok, "cross vm: submit succeeds after the previous work retired");
        /* 关键：把上一笔 fence 写回，保证下一次 EnsureVmLocked 的 drain 立刻满足。
         * 若实现没有等 fence 就切表，r == Ok 也不会暴露 —— 但 T5 用"不退休"的形态
         * 钉住了 fail-closed 那一侧。 */
        rig.cp.HostWriteFenceForTest(fence);
        Check(rig.cp.ActiveVmForTest() == order[i], "cross vm: the active VM follows the submit");
    }
    UINT64 switches = 0, drain_total = 0, drain_max = 0;
    rig.cp.VmSwitchStats(&switches, &drain_total, &drain_max);
    Check(switches == 3ull, "cross vm: kernel->A->B->A is exactly 3 switches");
    Check(rig.io.CountWrites(Window::Smmu, cb0_ttbr0_lo) == base + 3u,
          "cross vm: every switch really wrote CB0.TTBR0 once");
    Check(rig.smmu.ActiveVm() == vmA, "cross vm: SMMU active VM is A at the end");

    rig.cp.QuiesceAndDetachVm(vmA);
    rig.smmu.DestroyVm(vmA);
    rig.smmu.DestroyVm(vmB);
}

/* 5) Drain 超时 fail-closed：上一笔没退休就跨 VM → Timeout + poisoned，
 *    **且绝不把新 VM 的 TTBR0 写进 CB0**（否则包会在错误的地址空间里执行）。 */
static VOID A650CpDrainTimeoutFailClosed()
{
    Phase2CpRig rig;
    Check(rig.cp.Init() == Result::Ok, "drain timeout: CP init");
    rig.cp.SetAsyncForTest(true);

    UINT32 vmA = 0, vmB = 0;
    Check(rig.smmu.CreateVm(41, "A", &vmA) == Result::Ok, "drain timeout: vm A created");
    Check(rig.smmu.CreateVm(42, "B", &vmB) == Result::Ok, "drain timeout: vm B created");

    const UINT64 iova = 0x70001000ull;
    const UINT32 bytes = 64u;
    UINT32 fence = 0;
    Check(rig.cp.SubmitIbsVm(vmA, &iova, &bytes, 1u, 0u, &fence) == Result::Ok,
          "drain timeout: the first submit (to A) goes out");
    Check(!rig.cp.IsPoisoned(), "drain timeout: CP is healthy before the bad switch");

    const UINT64 ttbr0_b = rig.smmu.VmTtbr0ForTest(vmB);
    const UINT32 cb0_ttbr0_lo = SmmuCbOffset(kSmmuCbGpu) + kCbTtbr0Lo;
    const UINT32 cb0_ttbr0_hi = SmmuCbOffset(kSmmuCbGpu) + kCbTtbr0Hi;

    /* **不**退休 A 的 fence，直接跨到 B：drain 必然超时。 */
    const Result r = rig.cp.SubmitIbsVm(vmB, &iova, &bytes, 1u, 0u, &fence);
    Check(r == Result::Timeout, "drain timeout: the cross-VM submit fails with Timeout");
    Check(rig.cp.IsPoisoned(), "drain timeout: the CP is latched into poisoned state");
    Check(!rig.io.WasWritten(Window::Smmu, cb0_ttbr0_lo, (UINT32)ttbr0_b) &&
              !rig.io.WasWritten(Window::Smmu, cb0_ttbr0_hi, (UINT32)(ttbr0_b >> 32)),
          "drain timeout: CB0.TTBR0 was NEVER overwritten with the new VM's root");
    Check(rig.cp.ActiveVmForTest() == vmA,
          "drain timeout: the active VM stays on A (no half-switch)");
}

/* 6) A650BoArena 跨 VM 同 VA 放行 + 同 VM 重叠仍拒。 */
static VOID A650BoArenaPerVmIsolation()
{
    Phase2SmmuRig rig;
    A650BoArena arena;
    Check(arena.Init(&rig.smmu) == Result::Ok, "arena vm: init against a live SMMU");

    UINT32 vmA = 0, vmB = 0;
    Check(rig.smmu.CreateVm(51, "A", &vmA) == Result::Ok, "arena vm: vm A created");
    Check(rig.smmu.CreateVm(52, "B", &vmB) == Result::Ok, "arena vm: vm B created");

    static const UINT8 ownerA_storage = 0x11u;
    static const UINT8 ownerB_storage = 0x22u;
    const VOID *const ownerA = &ownerA_storage;
    const VOID *const ownerB = &ownerB_storage;
    UINT64 hA = 0, hB = 0;
    Check(arena.SeedHostTestEntry(0x10000, ownerA, &hA) == Result::Ok,
          "arena vm: BO A registered");
    Check(arena.SeedHostTestEntry(0x10000, ownerB, &hB) == Result::Ok,
          "arena vm: BO B registered");

    const UINT64 win = 0x80000000ull;
    const BYTES  winBytes = 0x80000000ull;
    Check(arena.Map(hA, win, 3u, 0u, 2u, ownerA, win, winBytes, vmA) == Result::Ok,
          "arena vm: VM A maps 64 KiB at 0x80000000");
    Check(arena.Map(hB, win, 3u, 0u, 2u, ownerB, win, winBytes, vmB) == Result::Ok,
          "arena vm: VM B maps the SAME VA at 0x80000000 (cross-VM is allowed)");

    UINT64 leafA = 0, leafB = 0;
    Check(rig.smmu.DescribeVm(vmA, win, &leafA) == Result::Ok && leafA != 0ull,
          "arena vm: VM A's mapping is in VM A's page table");
    Check(rig.smmu.DescribeVm(vmB, win, &leafB) == Result::Ok && leafB != 0ull,
          "arena vm: VM B's mapping is in VM B's page table");

    /* 同一 VM 内的重叠仍然必须拒绝（fl27 / C6 回归用例）。用**另一笔** BO 去撞：
     * 若用已经映射过的 hA，拒绝理由会退化成"already mapped"，测不到重叠判据。 */
    UINT64 hA2 = 0;
    Check(arena.SeedHostTestEntry(0x10000, ownerA, &hA2) == Result::Ok,
          "arena vm: a second BO for the same owner registered");
    Check(arena.Map(hA2, win + 0x8000ull, 3u, 0u, 2u, ownerA, win, winBytes, vmA) == Result::Argument,
          "arena vm: an overlapping map inside the same VM is still refused");
    Check(arena.Map(hA2, win + 0x10000ull, 3u, 0u, 2u, ownerA, win, winBytes, vmA) == Result::Ok,
          "arena vm: a non-overlapping map right after BO A is accepted");

    /* ReleaseAllFor(ownerA) 用 UnmapVm(vmA) 拆表：B 的映射必须毫发无损。 */
    Check(arena.ReleaseAllFor(ownerA, 0) == 2u, "arena vm: both of owner A's BOs released");
    UINT64 leafA2 = 0, leafB2 = 0;
    Check(rig.smmu.DescribeVm(vmA, win, &leafA2) == Result::Ok && leafA2 == 0ull,
          "arena vm: VM A's mapping is gone after ReleaseAllFor(A)");
    Check(rig.smmu.DescribeVm(vmB, win, &leafB2) == Result::Ok && leafB2 == leafB,
          "arena vm: VM B's mapping is untouched by A's teardown");
    Check(arena.ReleaseAllFor(ownerB, 0) == 1u, "arena vm: owner B's BO released");

    rig.smmu.DestroyVm(vmA);
    rig.smmu.DestroyVm(vmB);
    Check(rig.smmu.LiveProcVmCount() == 0u, "arena vm: all VMs destroyed");
}

/* 7) v115 TLBI 阶梯（够用就停，按代价从低到高）：
 *      ① 进程 VM 的全新映射**免 TLBI**（SMMUv2 不缓存"未映射"的走表结果）；
 *      ② 覆盖已有效叶子 ⇒ 一次 TLBIASID（只丢本 VM 的 ASID）；
 *      ③ <= 512 页的撤销 ⇒ VA 级 TLBIVAL（CB0+0x620，逐页 lo/hi）；
 *      ④ > 512 页的撤销 ⇒ 一次 TLBIASID；
 *    进程 VM 永不发 TLBIALL（那会把另外 63 个进程的走表结果一起作废）；
 *    内核子树被所有 ASID 共享，变更时才用 TLBIALL。 */
static VOID A650SmmuTlbiAsidOnly()
{
    Phase2SmmuRig rig;
    UINT32 vmA = 0;
    Check(rig.smmu.CreateVm(61, "tlbi", &vmA) == Result::Ok, "tlbi: vm created");
    const UINT32 asid = rig.smmu.VmAsidForTest(vmA);
    const UINT32 cb0 = SmmuCbOffset(kSmmuCbGpu);
    const UINT32 asid_reg = cb0 + kCbTlbiasid;
    const UINT32 all_reg = cb0 + kCbTlbiall;
    const UINT32 val_reg = cb0 + kCbTlbival;

    const UINT32 asid_before = rig.io.CountWrites(Window::Smmu, asid_reg);
    const UINT32 all_before = rig.io.CountWrites(Window::Smmu, all_reg);
    const UINT32 val_before = rig.io.CountWrites(Window::Smmu, val_reg);

    /* ① 首次 invalid→valid：硬件从未见过这段 VA 的翻译，0 次 TLBI。 */
    Check(rig.smmu.MapUnprivAttrsVm(vmA, 0x80000000ull, 0x700000ull, 0x1000, 0u, 2u) == Result::Ok,
          "tlbi: the first process map succeeds");
    Check(rig.io.CountWrites(Window::Smmu, asid_reg) == asid_before,
          "tlbi: a brand-new process mapping issues ZERO TLBIASID");
    Check(rig.io.CountWrites(Window::Smmu, all_reg) == all_before,
          "tlbi: a brand-new process mapping issues ZERO TLBIALL");
    Check(rig.io.CountWrites(Window::Smmu, val_reg) == val_before,
          "tlbi: a brand-new process mapping issues ZERO TLBIVAL");

    /* ② 覆盖同一页（叶子已经有效）⇒ 必须失效，且只作废本 VM 的 ASID。 */
    Check(rig.smmu.MapUnprivAttrsVm(vmA, 0x80000000ull, 0x710000ull, 0x1000, 0u, 2u) == Result::Ok,
          "tlbi: remapping over a valid leaf succeeds");
    Check(rig.io.CountWrites(Window::Smmu, asid_reg) == asid_before + 1u,
          "tlbi: overwriting a valid leaf issues exactly one TLBIASID");
    Check(rig.io.WasWritten(Window::Smmu, asid_reg, asid),
          "tlbi: TLBIASID carries the VM's own ASID");
    Check(rig.io.CountWrites(Window::Smmu, all_reg) == all_before,
          "tlbi: a process remap never issues TLBIALL");

    /* ③ 小范围撤销（<= 512 页）走 VA 级 TLBIVAL，绝不退回 TLBIALL。 */
    const UINT32 asid_at_small = rig.io.CountWrites(Window::Smmu, asid_reg);
    rig.smmu.UnmapVm(vmA, 0x80000000ull, 0x1000);
    Check(rig.io.CountWrites(Window::Smmu, val_reg) == val_before + 1u,
          "tlbi: a one-page unmap writes TLBIVAL (CB0+0x620) once");
    Check(rig.io.CountWrites(Window::Smmu, val_reg + kCbReg64Hi) ==
              rig.io.CountWrites(Window::Smmu, val_reg),
          "tlbi: every TLBIVAL writes the matching hi word (lo/hi stay paired)");
    Check(rig.io.CountWrites(Window::Smmu, all_reg) == all_before,
          "tlbi: a small process unmap never issues TLBIALL");
    Check(rig.io.CountWrites(Window::Smmu, asid_reg) == asid_at_small,
          "tlbi: a small process unmap does not fall back to TLBIASID");

    /* ④ 大范围撤销（> 512 页）改成一次 TLBIASID：512 次 MMIO 已经比一次 ASID
     * 失效更贵，再长就纯亏。这里不需要真的先映射 513 页 —— UnmapVm 只要页表
     * 层返回 Ok 就会发失效（撤销一个未映射区间是合法的 no-op）。 */
    const UINT32 asid_at_big = rig.io.CountWrites(Window::Smmu, asid_reg);
    const UINT32 val_at_big = rig.io.CountWrites(Window::Smmu, val_reg);
    rig.smmu.UnmapVm(vmA, 0x90000000ull, 513ull * 0x1000ull);
    Check(rig.io.CountWrites(Window::Smmu, asid_reg) == asid_at_big + 1u,
          "tlbi: a >512-page unmap collapses to exactly one TLBIASID");
    Check(rig.io.CountWrites(Window::Smmu, val_reg) == val_at_big,
          "tlbi: a >512-page unmap writes no TLBIVAL at all");
    Check(rig.io.WasWritten(Window::Smmu, asid_reg, asid),
          "tlbi: the range-collapsed TLBIASID carries the VM's own ASID");

    Check(rig.io.WasWritten(Window::Smmu, all_reg, 1u),
          "tlbi: TLBIALL was only ever issued by the earlier kernel-side programming");

    /* 内核 VM 的映射变更必须 TLBIALL（L1[1] 内核子树被所有进程 ASID 共享）。 */
    const UINT32 all_kernel = rig.io.CountWrites(Window::Smmu, all_reg);
    Check(rig.smmu.Map(0x70000000ull, 0x710000ull, 0x1000) == Result::Ok,
          "tlbi: kernel map succeeds");
    Check(rig.io.CountWrites(Window::Smmu, all_reg) == all_kernel + 1u,
          "tlbi: a kernel map issues TLBIALL (shared by every process ASID)");

    rig.smmu.DestroyVm(vmA);
}

/* 8) QuiesceAndDetachVm：把 CB0 从该 VM 上安全切离，DestroyVm 之后不留悬空 TTBR0。 */
static VOID A650CpQuiesceDetach()
{
    Phase2CpRig rig;
    Check(rig.cp.Init() == Result::Ok, "detach: CP init");
    rig.cp.SetAsyncForTest(true);

    UINT32 vmA = 0;
    Check(rig.smmu.CreateVm(71, "detach", &vmA) == Result::Ok, "detach: vm created");
    const UINT64 iova = 0x70001000ull;
    const UINT32 bytes = 64u;
    UINT32 fence = 0;
    Check(rig.cp.SubmitIbsVm(vmA, &iova, &bytes, 1u, 0u, &fence) == Result::Ok,
          "detach: submit to the VM");
    rig.cp.HostWriteFenceForTest(fence);
    Check(rig.cp.ActiveVmForTest() == vmA, "detach: CB0 is on the process VM");

    rig.cp.QuiesceAndDetachVm(vmA);
    const UINT32 cb0 = SmmuCbOffset(kSmmuCbGpu);
    const UINT64 ttbr0_rb = ((UINT64)rig.io.Value(Window::Smmu, cb0 + kCbTtbr0Hi) << 32) |
                            (UINT64)rig.io.Value(Window::Smmu, cb0 + kCbTtbr0Lo);
    Check(ttbr0_rb == rig.smmu.VmTtbr0ForTest(kKernelVm),
          "detach: CB0.TTBR0 is back on kernel_vm_ (same ASID, same root)");
    Check(rig.cp.ActiveVmForTest() == kKernelVm, "detach: the CP reports the kernel VM");
    Check(rig.smmu.ActiveVm() == kKernelVm, "detach: the SMMU reports the kernel VM");

    rig.smmu.DestroyVm(vmA);
    const UINT64 ttbr0_after = ((UINT64)rig.io.Value(Window::Smmu, cb0 + kCbTtbr0Hi) << 32) |
                               (UINT64)rig.io.Value(Window::Smmu, cb0 + kCbTtbr0Lo);
    Check(ttbr0_after == rig.smmu.VmTtbr0ForTest(kKernelVm),
          "detach: destroying the VM leaves no dangling TTBR0");
    Check(rig.smmu.LiveProcVmCount() == 0u, "detach: no live VM left");
}

/* 9) 64 并发全成功 + 第 65 个被拒；反复建/映射/拆 100 次零泄漏。 */
static VOID A650SmmuProcVmCapacityAndChurn()
{
    Phase2SmmuRig rig;
    UINT32 vms[kMaxProcVms] = {0};
    for (UINT32 i = 0; i < kMaxProcVms; i++) {
        const Result r = rig.smmu.CreateVm((INT32)(200 + i), "churn", &vms[i]);
        Check(r == Result::Ok, "capacity: all 64 concurrent process VMs are created");
        if (r != Result::Ok) return;
    }
    Check(rig.smmu.LiveProcVmCount() == kMaxProcVms, "capacity: 64 live VMs");
    UINT32 overflow = 0;
    const Result r65 = rig.smmu.CreateVm(999, "overflow", &overflow);
    Check(r65 == Result::MemoryFailed || r65 == Result::Busy,
          "capacity: the 65th concurrent VM is refused");
    Check(rig.smmu.LiveProcVmCount() == kMaxProcVms, "capacity: the refusal did not leak a slot");
    for (UINT32 i = 0; i < kMaxProcVms; i++) rig.smmu.DestroyVm(vms[i]);
    Check(rig.smmu.LiveProcVmCount() == 0u, "capacity: all 64 destroyed");

    /* 基线：内核子树（L1[1] 的 L2 + 根表）已经建好，之后每次 churn 必须精确回到这里。 */
    const UINT32 baseline = rig.smmu.PtPoolUsedTables();
    for (UINT32 i = 0; i < 100u; i++) {
        UINT32 vm = 0;
        if (rig.smmu.CreateVm((INT32)(300 + i), "cycle", &vm) != Result::Ok) {
            Check(false, "churn: CreateVm must succeed on every cycle");
            break;
        }
        if (rig.smmu.MapUnprivAttrsVm(vm, 0x80000000ull, 0x800000ull + (UINT64)i * 0x1000ull,
                                      0x1000, 0u, 2u) != Result::Ok) {
            Check(false, "churn: per-cycle map must succeed");
        }
        rig.smmu.UnmapVm(vm, 0x80000000ull, 0x1000);
        rig.smmu.DestroyVm(vm);
        if (rig.smmu.LiveProcVmCount() != 0u) {
            Check(false, "churn: live VM count must return to 0 every cycle");
            break;
        }
    }
    Check(rig.smmu.LiveProcVmCount() == 0u, "churn: 100 create/map/destroy cycles leak no VM");
    Check(rig.smmu.PtPoolUsedTables() == baseline,
          "churn: the page-table pool returns to its baseline (no table leak)");
}

/* ======================================================================== *
 * v115 新特性回归
 *   - MapExtentsVm：N 段一个临界区、至多一次 TLBI、中途失败整段回滚
 *   - A650SmmuPageTable：O(1) L3 索引（LUT）+ 2 MiB 段式 Unmap
 *   - WriteWptrFenced：GMU/AHB 失联（0xffffffff）1+4 次即 fail-closed
 *   - 切表栅栏：切表后首包 CP_WAIT_FOR_IDLE(0x26) + CP_WAIT_FOR_ME(0x13)
 *   - A650BoArena::LookupMany（锁内区间/归属/ASID 校验）+ care_ 索引不变式
 * ======================================================================== */

/* 10) MapExtentsVm：批量多段映射的 TLBI 账与失败回滚。 */
static VOID A650SmmuMapExtentsVm()
{
    Phase2SmmuRig rig;
    UINT32 vmA = 0;
    Check(rig.smmu.CreateVm(81, "extents", &vmA) == Result::Ok, "extents: vm created");
    const UINT32 asid = rig.smmu.VmAsidForTest(vmA);
    const UINT32 cb0 = SmmuCbOffset(kSmmuCbGpu);
    const UINT32 asid_reg = cb0 + kCbTlbiasid;
    const UINT32 all_reg = cb0 + kCbTlbiall;
    UINT64 leaf = 0;

    const UINT32 asid_before = rig.io.CountWrites(Window::Smmu, asid_reg);
    const UINT32 all_before = rig.io.CountWrites(Window::Smmu, all_reg);

    /* 三段首尾紧邻：pa/bytes 各不相同，IOVA 上必须按累计偏移落位。 */
    SmmuExtent segs[3] = {{0x700000ull, 0x10000u}, {0x900000ull, 0x20000u}, {0xC00000ull, 0x1000u}};
    Check(rig.smmu.MapExtentsVm(vmA, 0x80000000ull, segs, 3u, 0u, 2u) == Result::Ok,
          "extents: three segments map in one call");
    Check(rig.smmu.DescribeVm(vmA, 0x80000000ull, &leaf) == Result::Ok &&
              leaf == (0x700000ull | A650SmmuPageTable::kLeafUnpriv),
          "extents: segment 0 lands at the requested iova");
    Check(rig.smmu.DescribeVm(vmA, 0x80010000ull, &leaf) == Result::Ok &&
              leaf == (0x900000ull | A650SmmuPageTable::kLeafUnpriv),
          "extents: segment 1 lands right after segment 0 (contiguous iova)");
    Check(rig.smmu.DescribeVm(vmA, 0x80030000ull, &leaf) == Result::Ok &&
              leaf == (0xC00000ull | A650SmmuPageTable::kLeafUnpriv),
          "extents: segment 2 lands at the accumulated offset");
    Check(rig.io.CountWrites(Window::Smmu, asid_reg) == asid_before,
          "extents: a fresh batch issues ZERO TLBIASID (SMMUv2 caches no negatives)");
    Check(rig.io.CountWrites(Window::Smmu, all_reg) == all_before,
          "extents: a fresh batch issues ZERO TLBIALL");

    /* 覆盖同一批段（叶子已有效）：整批只发一次 TLBIASID，且带本 VM 的 ASID。 */
    SmmuExtent over[2] = {{0x1000000ull, 0x1000u}, {0x1010000ull, 0x1000u}};
    Check(rig.smmu.MapExtentsVm(vmA, 0x80000000ull, over, 2u, 1u, 3u) == Result::Ok,
          "extents: two segments remap over valid leaves");
    Check(rig.io.CountWrites(Window::Smmu, asid_reg) == asid_before + 1u,
          "extents: an overwriting batch issues exactly ONE TLBIASID");
    Check(rig.io.WasWritten(Window::Smmu, asid_reg, asid),
          "extents: the batch TLBI carries the VM's own ASID");
    Check(rig.io.CountWrites(Window::Smmu, all_reg) == all_before,
          "extents: a batch never issues TLBIALL");
    Check(rig.smmu.DescribeVm(vmA, 0x80000000ull, &leaf) == Result::Ok &&
              leaf == (0x1000000ull | A650SmmuPageTable::LeafUnprivFor(1, 3)),
          "extents: the remap encodes the new (writeback, shareability) leaf");

    /* ---- 中途失败整段回滚 ----
     * 把这张表的 L3 槽位烧到 kL3Slots-1，再交一批 2 段：第 1 段吃掉最后一个槽，
     * 第 2 段建表失败（MemoryFailed）⇒ 已映射的第 1 段也必须被撤销，绝不留
     * 指向已释放物理页的有效 PTE。 */
    const UINT32 kL3Slots = A650SmmuPageTable::kL3Slots;
    UINT32 burnt = 1u;   /* 0x80000000 那一段已经占了一张 L3 */
    for (UINT32 i = 1u; burnt + 1u < kL3Slots; ++i) {
        const UINT64 iova = 0x80000000ull + (UINT64)i * 0x200000ull;
        if (rig.smmu.MapUnprivAttrsVm(vmA, iova, 0x2000000ull + (UINT64)i * 0x1000ull,
                                      0x1000u, 0u, 2u) != Result::Ok) {
            Check(false, "extents: burning L3 slots must keep succeeding");
            break;
        }
        ++burnt;
    }
    const UINT64 failIova = 0x80000000ull + (UINT64)burnt * 0x200000ull;
    /* 第 1 段铺满一整个 2 MiB 块（吃掉最后一个 L3 槽），第 2 段落在**下一个块**：
     * 那一段的 Pass 1 必须再要一张 L3，拿不到就整批失败。 */
    SmmuExtent bad[2] = {{0x3000000ull, 0x200000u}, {0x3200000ull, 0x1000u}};
    const UINT32 asid_at_bad = rig.io.CountWrites(Window::Smmu, asid_reg);
    Check(rig.smmu.MapExtentsVm(vmA, failIova, bad, 2u, 0u, 2u) == Result::MemoryFailed,
          "extents: the 2nd segment cannot get an L3 table (MemoryFailed)");
    Check(rig.smmu.DescribeVm(vmA, failIova, &leaf) == Result::Ok && leaf == 0ull,
          "extents: a mid-batch failure rolls back the already mapped segment");
    Check(rig.smmu.DescribeVm(vmA, failIova + 0x1000ull, &leaf) == Result::Ok && leaf == 0ull,
          "extents: every page of the rolled-back segment is cleared");
    Check(rig.smmu.DescribeVm(vmA, failIova + 0x200000ull, &leaf) == Result::Ok && leaf == 0ull,
          "extents: the failing segment leaves no leaf either");
    Check(rig.io.CountWrites(Window::Smmu, asid_reg) == asid_at_bad + 1u,
          "extents: the rollback issues exactly one TLBIASID");
    Check(rig.io.CountWrites(Window::Smmu, all_reg) == all_before,
          "extents: the rollback never issues TLBIALL");

    /* 回滚只清叶子、不还表（表在 DestroyVm 时才回池）：失败段的那个块仍然没有 L3，
     * 再交一次必须**继续失败**，绝不能悄悄报 Ok（否则等于"叶子没写进去却成功"）。 */
    Check(rig.smmu.MapExtentsVm(vmA, failIova + 0x200000ull, &bad[1], 1u, 0u, 2u) ==
              Result::MemoryFailed,
          "extents: the L3 budget stays exhausted after a rollback");
    rig.smmu.DestroyVm(vmA);
    Check(rig.smmu.LiveProcVmCount() == 0u, "extents: the VM tears down cleanly");
}

/* 11) A650SmmuPageTable：O(1) L3 索引（每个 L2 槽一张 512 项 UINT16 表）+
 *     2 MiB 段式 Unmap（每段一次 FindL3，而不是逐页线性扫描）。 */
static VOID A650SmmuPageTableLut()
{
    Check(A650SmmuPageTable::kFastL1 == 4u,
          "pt lut: the O(1) window covers L1[0..3] (first 4 GiB)");
    Check(A650SmmuPageTable::kL3Slots == 1056u && A650SmmuPageTable::kL2Slots == 8u,
          "pt lut: slot capacities are unchanged");

    A650SmmuPageTable pt;
    Check(pt.Alloc() == Result::Ok, "pt lut: root allocated");
    const UINT64 priv = A650SmmuPageTable::kLeafPriv;
    UINT64 l1 = 0, l2 = 0, l3 = 0;

    Check(pt.Map(0x80000000ull, 0x1000000ull, 0x2000, priv) == Result::Ok,
          "pt lut: two pages in the first 2 MiB block");
    /* 208 个 2 MiB 块（= 208 张 L3，l3_ 会扩容若干次）：每块一页，PA 互不相同。
     * 扩容后 LUT 里存的是**下标**（不是指针），所以扩容不影响命中。 */
    BOOL bulk_ok = true;
    for (UINT32 i = 1u; i < 208u; ++i) {
        const UINT64 iova = 0x80000000ull + (UINT64)i * 0x200000ull;
        if (pt.Map(iova, 0x2000000ull + (UINT64)i * 0x200000ull, 0x1000, priv) != Result::Ok) {
            bulk_ok = false;
            break;
        }
    }
    Check(bulk_ok, "pt lut: mapping one page per 2 MiB block must succeed");
    Check(pt.Map(0x100000000ull, 0x40000000ull, 0x1000, priv) == Result::Ok,
          "pt lut: a page above 4 GiB falls back to the linear scan");

    BOOL lut_hits = true;
    for (UINT32 i = 0u; i < 208u; ++i) {
        const UINT64 iova = 0x80000000ull + (UINT64)i * 0x200000ull;
        UINT64 el1 = 0, el2 = 0, el3 = 0;
        const UINT64 want = (i == 0u) ? 0x1000000ull
                                      : (0x2000000ull + (UINT64)i * 0x200000ull);
        if (pt.Describe(iova, &el1, &el2, &el3) != Result::Ok || el3 != (want | priv)) {
            lut_hits = false;
            break;
        }
    }
    Check(lut_hits, "pt lut: every block resolves to its own leaf after the LUT grew");
    Check(pt.Describe(0x100000000ull, &l1, &l2, &l3) == Result::Ok &&
              l3 == (0x40000000ull | priv),
          "pt lut: the linear-scan fallback above 4 GiB is correct too");

    /* 2 MiB 段式 Unmap：一段只查一次 L3，只清这一段覆盖的叶子。 */
    Check(pt.Unmap(0x80000000ull, 0x400000ull) == Result::Ok, "pt lut: a 4 MiB unmap succeeds");
    Check(pt.Describe(0x80000000ull, &l1, &l2, &l3) == Result::Ok && l3 == 0ull,
          "pt lut: block 0's first leaf is cleared");
    Check(pt.Describe(0x80001000ull, &l1, &l2, &l3) == Result::Ok && l3 == 0ull,
          "pt lut: block 0's second leaf is cleared");
    Check(pt.Describe(0x80200000ull, &l1, &l2, &l3) == Result::Ok && l3 == 0ull,
          "pt lut: the next block is cleared as well");
    Check(pt.Describe(0x80400000ull, &l1, &l2, &l3) == Result::Ok && l3 != 0ull,
          "pt lut: the block past the requested range is untouched");

    /* 跨段撤销：结束点落在下一段的第 1 页之后 ⇒ 只清到那里，不能多清一页。 */
    Check(pt.Map(0x80400000ull, 0x1040000ull, 0x2000, priv) == Result::Ok,
          "pt lut: block 2 re-mapped with two pages");
    Check(pt.Map(0x80600000ull, 0x1060000ull, 0x2000, priv) == Result::Ok,
          "pt lut: block 3 mapped with two pages");
    Check(pt.Unmap(0x80400000ull, 0x201000ull) == Result::Ok,
          "pt lut: a range crossing a 2 MiB boundary unmaps");
    Check(pt.Describe(0x80400000ull, &l1, &l2, &l3) == Result::Ok && l3 == 0ull,
          "pt lut: the crossed block is cleared");
    Check(pt.Describe(0x80600000ull, &l1, &l2, &l3) == Result::Ok && l3 == 0ull,
          "pt lut: the range's last page is cleared");
    Check(pt.Describe(0x80601000ull, &l1, &l2, &l3) == Result::Ok && l3 != 0ull,
          "pt lut: the page right after the range survives");

    /* 共享内核子树（L1[1]）的叶子归 kernel_vm_ 所有：撤销必须整段拒绝。 */
    A650SmmuPageTable proc;
    Check(proc.Alloc() == Result::Ok, "pt lut: process table allocated");
    Check(proc.BindSharedL1(1u, 0x40000000ull | 3ull) == Result::Ok,
          "pt lut: the kernel subtree is bound as a shared L1 slot");
    Check(proc.Unmap(0x40000000ull, 0x1000) == Result::Argument,
          "pt lut: unmapping inside the shared kernel subtree is refused");
    Check(proc.Map(0x40000000ull, 0x100000ull, 0x1000, priv) == Result::Argument,
          "pt lut: mapping inside the shared kernel subtree is refused");
    pt.Free();
    proc.Free();
}

/* 12) WriteWptrFenced：GMU/AHB 失联（A_FENCE_STATUS 读回 0xffffffff）时只给
 *     1 次探测 + 4 次短重试就 fail-closed —— 每次读都可能卡总线，不能当 fence
 *     语义无限重写。失败要记进 WptrRetryStats().fails，且不 poison 整个 CP。 */
struct GmuLostCpIo final : GpuIo {
    UINT32 last_wptr = 0;
    UINT32 wptr_writes = 0;
    UINT32 fence_status_reads = 0;
    Result Map(const GpuPlatformData &) override { return Result::Ok; }
    VOID Unmap() override {}
    UINT32 Read(Window w, UINT32 off) override
    {
        if (w == Window::Gpu && off == regs::kCpRbRptr * 4) return last_wptr;
        /* 全 1 = GMU 窗口没映射好/已经死了。 */
        if (w == Window::Gmu && off == regs::kGmuAhbFenceStatus * 4) {
            ++fence_status_reads;
            return 0xffffffffu;
        }
        return 0;
    }
    VOID Write(Window w, UINT32 off, UINT32 v) override
    {
        if (w == Window::Gpu && off == regs::kCpRbWptr * 4) {
            last_wptr = v;
            ++wptr_writes;
        }
    }
    VOID Barrier() override {}
    VOID DelayUs(UINT32) override {}
};

static VOID A650CpWptrGmuLostFailsClosed()
{
    GmuLostCpIo io;
    MockSmmu smmu;
    GpuPlatformData data = CpTestData();
    A650Cp cp(io, smmu, data);
    GpuCp &iface = cp;
    Check(cp.Init() == Result::Ok, "gmu lost: CP init succeeds on the fake IO");
    cp.SetAsyncForTest(true);

    UINT64 writes0 = 0, retries0 = 0, fails0 = 0;
    cp.WptrRetryStats(&writes0, &retries0, &fails0);
    const UINT32 reads0 = io.fence_status_reads;
    const UINT32 wptr0 = io.wptr_writes;

    const UINT64 iova = 0x70001000ull;
    const UINT32 bytes = 64u;
    UINT32 fence = 0;
    Check(iface.SubmitIbs(&iova, &bytes, 1u, 0u, &fence) == Result::Timeout,
          "gmu lost: a dead GMU/AHB link makes the submit fail closed with Timeout");
    Check(io.fence_status_reads - reads0 == 5u,
          "gmu lost: exactly one probe plus four blind retries (1 + 4)");
    Check(io.wptr_writes == wptr0 + 1u,
          "gmu lost: the WPTR write itself is attempted once and then dropped");

    UINT64 writes1 = 0, retries1 = 0, fails1 = 0;
    cp.WptrRetryStats(&writes1, &retries1, &fails1);
    Check(fails1 == fails0 + 1ull, "gmu lost: WptrRetryStats().fails counts exactly one");
    Check(retries1 == retries0, "gmu lost: the blind path is not a fenced retry");
    Check(writes1 == writes0 + 1ull, "gmu lost: the write counter still advances");
    Check(!cp.IsPoisoned(), "gmu lost: one dropped WPTR write does not poison the CP");
    Check(cp.WptrRetries() == -1, "gmu lost: the per-call diag reads -1 (link gone)");
}

/* 13) 切表栅栏：CB0.TTBR0 刚被写过之后的首个包必须以
 *     CP_WAIT_FOR_IDLE(0x26) + CP_WAIT_FOR_ME(0x13) 开头；同 VM 的续包不得再插 0x26。 */
static VOID A650CpVmSwitchFence()
{
    Phase2CpRig rig;
    Check(rig.cp.Init() == Result::Ok, "vm fence: CP init on a live SMMU");
    rig.cp.SetAsyncForTest(true);

    UINT32 vmA = 0;
    Check(rig.smmu.CreateVm(91, "fence", &vmA) == Result::Ok, "vm fence: vm created");
    UINT32 *const ring = rig.cp.HostRingForTest();
    Check(ring != nullptr, "vm fence: the ring has a CPU view");

    const UINT64 iova = 0x70001000ull;
    const UINT32 bytes = 64u;
    UINT32 fence = 0;
    const UINT32 idle_hdr = Pm4Type7(0x26u, 0);
    const UINT32 me_hdr = Pm4Type7(0x13u, 0);

    const UINT32 start = rig.cp.Wptr();
    Check(rig.cp.SubmitIbsVm(vmA, &iova, &bytes, 1u, 0u, &fence) == Result::Ok,
          "vm fence: the first submit after the switch goes out");
    UINT32 end = rig.cp.Wptr();
    Check(end > start, "vm fence: the switched packet does not wrap the ring");
    if (end > start) {
        Check(ring[start] == idle_hdr,
              "vm fence: the first packet starts with CP_WAIT_FOR_IDLE(0x26)");
        Check(ring[start + 1u] == me_hdr,
              "vm fence: CP_WAIT_FOR_ME(0x13) follows it (kgsl order)");
        UINT32 idle_count = 0;
        for (UINT32 i = start; i < end; ++i) {
            if (ring[i] == idle_hdr) ++idle_count;
        }
        Check(idle_count == 1u, "vm fence: the switch fence appears exactly once");
    }
    rig.cp.HostWriteFenceForTest(fence);

    /* 同 VM 续包：快路径不切表 ⇒ 只保留 CP_WAIT_FOR_ME，没有多余 0x26。 */
    const UINT32 start2 = rig.cp.Wptr();
    Check(rig.cp.SubmitIbsVm(vmA, &iova, &bytes, 1u, 0u, &fence) == Result::Ok,
          "vm fence: the same-VM continuation submit goes out");
    end = rig.cp.Wptr();
    Check(end > start2, "vm fence: the continuation packet does not wrap the ring");
    if (end > start2) {
        Check(ring[start2] == me_hdr,
              "vm fence: the continuation packet starts with CP_WAIT_FOR_ME");
        UINT32 idle_count = 0;
        for (UINT32 i = start2; i < end; ++i) {
            if (ring[i] == idle_hdr) ++idle_count;
        }
        Check(idle_count == 0u,
              "vm fence: the same-VM continuation carries no extra CP_WAIT_FOR_IDLE");
    }
    rig.cp.HostWriteFenceForTest(fence);

    rig.cp.QuiesceAndDetachVm(vmA);
    rig.smmu.DestroyVm(vmA);
}

/* 14) A650BoArena::LookupMany（v115：锁内区间 + 地址空间校验）与 care_ 索引。
 *     旧签名要求调用方把 BO 基址/BO 长度/vm_id 三个数组带回内核栈（2.5 KiB），
 *     新签名只需要 vas/lens；语义必须一点不松。 */
static VOID A650BoArenaLookupMany()
{
    MockSmmu smmu;
    A650BoArena arena;
    Check(arena.Init(&smmu) == Result::Ok, "lookupmany: arena ready");
    static const UINT8 ownerTag = 0x5a;
    static const UINT8 otherTag = 0x5b;
    const VOID *const owner = &ownerTag;
    const VOID *const other = &otherTag;

    UINT64 h[3] = {0, 0, 0};
    Check(arena.SeedHostTestEntry(0x4000, owner, &h[0]) == Result::Ok, "lookupmany: BO 0 seeded");
    Check(arena.SeedHostTestEntry(0x4000, owner, &h[1]) == Result::Ok, "lookupmany: BO 1 seeded");
    Check(arena.SeedHostTestEntry(0x2000, owner, &h[2]) == Result::Ok, "lookupmany: BO 2 seeded");

    abi::SubmitBuffer req[3] = {};
    req[0].handle = h[0];
    req[0].iova = 0x1000ull;
    req[0].bytes = 0x1000ull;
    req[1].handle = h[1];
    req[1].iova = 0x0ull;
    req[1].bytes = 0x2000ull;
    req[2].handle = h[2];
    req[2].iova = 0x1000ull;
    req[2].bytes = 0x1000ull;

    UINT64 iovas[3] = {};
    UINT32 lens[3] = {};
    Check(arena.LookupMany(req, 3u, owner, kKernelVm, iovas, lens) == Result::Ok,
          "lookupmany: a batch of three resolves in one lock");
    Check(iovas[0] == 0x1000ull && lens[0] == 0x1000u,
          "lookupmany: out_iovas is the requested block start, not the BO base");
    Check(iovas[1] == 0x0ull && lens[1] == 0x2000u, "lookupmany: a zero-offset IB is legal");
    Check(iovas[2] == 0x1000ull && lens[2] == 0x1000u, "lookupmany: the last entry is filled in order");

    /* ---- 拒绝面：任何一条不满足都必须整批 Argument ---- */
    abi::SubmitBuffer bad = req[0];
    bad.handle = 0xdead0001ull;
    Check(arena.LookupMany(&bad, 1u, owner, kKernelVm, iovas, lens) == Result::Argument,
          "lookupmany: an unknown handle rejects the batch");
    Check(arena.LookupMany(req, 1u, other, kKernelVm, iovas, lens) == Result::Argument,
          "lookupmany: a foreign owner rejects the batch");
    Check(arena.LookupMany(req, 1u, owner, kFirstProcVm, iovas, lens) == Result::Argument,
          "lookupmany: a BO from another address space rejects the batch");

    bad = req[0];
    bad.bytes = 0x4000ull;    /* 0x1000 + 0x4000 > BO 的 0x4000 */
    Check(arena.LookupMany(&bad, 1u, owner, kKernelVm, iovas, lens) == Result::Argument,
          "lookupmany: an IB running past the end of its BO is refused");
    bad = req[0];
    bad.iova = 0x4000ull;
    bad.bytes = 0x1000ull;    /* 起点正好在 BO 末尾 */
    Check(arena.LookupMany(&bad, 1u, owner, kKernelVm, iovas, lens) == Result::Argument,
          "lookupmany: an IB starting at the BO end is refused");
    bad = req[0];
    bad.bytes = 0u;
    Check(arena.LookupMany(&bad, 1u, owner, kKernelVm, iovas, lens) == Result::Argument,
          "lookupmany: a zero-length IB is refused");
    bad = req[0];
    bad.bytes = 0x2ull;
    Check(arena.LookupMany(&bad, 1u, owner, kKernelVm, iovas, lens) == Result::Argument,
          "lookupmany: a non-dword-aligned IB is refused");
    Check(arena.LookupMany(req, 0u, owner, kKernelVm, iovas, lens) == Result::Argument,
          "lookupmany: an empty batch is refused");
    Check(arena.LookupMany(nullptr, 1u, owner, kKernelVm, iovas, lens) == Result::Argument,
          "lookupmany: a null buffer array is refused");

    /* 整批拒绝：第 3 条坏的，前两条不能"半通过"被提交。 */
    abi::SubmitBuffer mixed[3] = {req[0], req[1], req[2]};
    mixed[2].handle = 0xdead0002ull;
    Check(arena.LookupMany(mixed, 3u, owner, kKernelVm, iovas, lens) == Result::Argument,
          "lookupmany: one bad entry rejects the whole batch");

    /* ---- 真实映射后的 BO：IB 区间以 BO 基址为原点 ---- */
    const UINT64 base = A650BoArena::kBoWindowIova + 0x10000ull;
    Check(arena.Map(h[0], base, 1u, 1u, 3u, owner) == Result::Ok, "lookupmany: BO 0 mapped");
    abi::SubmitBuffer mapped = req[0];
    mapped.iova = base + 0x800ull;
    mapped.bytes = 0x800ull;
    Check(arena.LookupMany(&mapped, 1u, owner, kKernelVm, iovas, lens) == Result::Ok &&
              iovas[0] == base + 0x800ull && lens[0] == 0x800u,
          "lookupmany: an in-BO suballocation resolves to base + offset");
    mapped.iova = base - 0x1000ull;
    Check(arena.LookupMany(&mapped, 1u, owner, kKernelVm, iovas, lens) == Result::Argument,
          "lookupmany: an IB starting before the BO is refused");
    Check(arena.Unmap(h[0], owner) == Result::Ok, "lookupmany: BO 0 unmapped");

    /* ---- care_ 索引：登记 / 去重 / swap-remove / Free 摘除 ----
     * host 没有 BoImport，needs_cache_maint 恒 false，真实登记点不可达；这四条不变式
     * 通过 host 专用入口直接驱动（纯元数据）。 */
    Check(arena.CareCountForTest() == 0u, "care: the index starts empty");
    arena.CareSeedForTest(h[0], true);
    Check(arena.CareCountForTest() == 1u && arena.CareHasHandleForTest(h[0]),
          "care: a mapped BO is registered");
    arena.CareSeedForTest(h[0], true);
    Check(arena.CareCountForTest() == 1u, "care: re-registering the same slot is a no-op");
    arena.CareSeedForTest(h[1], true);
    Check(arena.CareCountForTest() == 2u, "care: a second BO is appended");
    arena.CareSeedForTest(h[0], false);
    Check(arena.CareCountForTest() == 1u && !arena.CareHasHandleForTest(h[0]) &&
              arena.CareHasHandleForTest(h[1]),
          "care: swap-remove drops only the requested slot");
    arena.CareSeedForTest(h[0], false);
    Check(arena.CareCountForTest() == 1u, "care: removing an absent slot is a no-op");
    Check(arena.Free(h[1]) == Result::Ok, "care: freeing a registered BO succeeds");
    Check(arena.CareCountForTest() == 0u, "care: Free() removes the slot from the index");
}

/* ---- v115b：`maint_pins` 的排他契约（Free / Unmap 必须 Busy）---------------
 * v115 真机 t=197.19s 的 panic：
 *   `panic: IOGMD: not wired for the IODMACommand @IOMemoryDescriptor.cpp:3252`
 * 根因：AcquireImportedWritesFor 在锁外还握着“段表 + prepare() 钉住的物理页”，
 * 而并发 BoFree 只做了 `md->retain()`（保对象、**不保钉页计数**）就把它 complete()
 * 了，锁外一调 getPhysicalSegment 就 panic。
 * 修法把这份引用显式化成 `Entry::maint_pins`：>0 时 Free / Unmap 一律 Busy，
 * **不摘槽、不 FreeExtents、不 complete()**，于是锁外那段读到的段表一定有效。
 * host 没有 IOKit（needs_cache_maint 恒 false、care 的真实登记点不可达），
 * 所以这里用 host 专用注入面直接钉住这条排他判据。 */
static VOID A650BoArenaMaintPins()
{
    static int owner;
    ReentrantSmmu smmu;
    A650BoArena arena;
    Check(arena.Init(&smmu) == Result::Ok, "maintpins arena ready");

    UINT64 h = 0;
    Check(arena.SeedHostTestEntry(0x4000, &owner, &h) == Result::Ok, "maintpins: seed a BO");
    const UINT64 va = A650BoArena::kBoWindowIova + 0x30000;
    Check(arena.Map(h, va, 1, 1, 3, &owner) == Result::Ok, "maintpins: the BO is mapped");
    Check(arena.MaintPinsForTest(h) == 0u,
          "maintpins: a fresh entry carries no maintenance loan");
    Check(arena.MaintPinSeedForTest(0xdeadbeefull, 1) == Result::Argument,
          "maintpins: seeding an unknown handle is refused");

    /* ★ 核心用例：maint_pins > 0 = cache 维护正在锁外引用段表与已钉页。 */
    Check(arena.MaintPinSeedForTest(h, 1) == Result::Ok, "maintpins: take a maintenance loan");
    UINT64 got = 0;
    Check(arena.Free(h, &owner) == Result::Busy,
          "maintpins: Free during cache maintenance is refused (Busy)");
    Check(arena.Live() == 1u, "maintpins: the refused Free keeps the entry alive");
    Check(arena.Lookup(h, &got, nullptr, &owner) == Result::Ok && got == va,
          "maintpins: the refused Free leaves the mapping untouched");
    Check(smmu.unmaps == 0u, "maintpins: the refused Free never reaches the SMMU");

    Check(arena.Unmap(h, &owner) == Result::Busy,
          "maintpins: Unmap during cache maintenance is refused (Busy)");
    Check(arena.Lookup(h, &got, nullptr, &owner) == Result::Ok && got == va,
          "maintpins: the refused Unmap keeps the iova (no half-torn mapping)");
    Check(smmu.unmaps == 0u, "maintpins: the refused Unmap never reaches the SMMU");
    Check(arena.MaintPinsForTest(h) == 1u,
          "maintpins: both refusals leave the loan count intact");

    /* ★ 归还租借后一切恢复正常：Unmap → Free 都成功。 */
    Check(arena.MaintPinSeedForTest(h, 0) == Result::Ok, "maintpins: return the loan");
    Check(arena.Unmap(h, &owner) == Result::Ok,
          "maintpins: Unmap succeeds after the loan is returned");
    Check(smmu.unmaps == 1u, "maintpins: the accepted Unmap reaches the SMMU");
    Check(arena.Free(h, &owner) == Result::Ok,
          "maintpins: Free succeeds after the loan is returned");
    Check(arena.Live() == 0u, "maintpins: the arena is empty");

    /* 槽位复用必须从 0 起算：否则新 BO 会继承上一笔的租借，永久 Free 不掉。 */
    UINT64 again = 0;
    Check(arena.SeedHostTestEntry(0x1000, &owner, &again) == Result::Ok,
          "maintpins: re-seed the recycled slot");
    Check(arena.MaintPinsForTest(again) == 0u, "maintpins: InsertEntry zeroes the loan count");
    Check(arena.Free(again, &owner) == Result::Ok, "maintpins: the recycled BO frees cleanly");
}

/* ======================================================================== *
 * v116（GPU Phase 2）联调契约：CP_SMMU_TABLE_UPDATE 环内切表 + SMMU 只读编码
 * ======================================================================== */

/* 统计环切片里出现了几次某个词（真机包都是数据+头混合，只有精确计数能区分
 * "前导存在"与"数据里恰好等于某个头"）。 */
static UINT32 CountRingWord(const UINT32 *ring, UINT32 begin, UINT32 end, UINT32 value)
{
    UINT32 n = 0;
    for (UINT32 i = begin; i < end; ++i) {
        if (ring[i] == value) ++n;
    }
    return n;
}

/* 1) 真实 A650Smmu 的只读编码面：VmTtbr0 / VmAsid / ReadCbTtbr0 / NoteActiveVm。
 *    这四条是 CP 环内切表的全部输入与唯一实证，任何一条编码漂移都会让包发进错误
 *    的地址空间（跨进程串显存 / 随机 translation fault）。 */
static VOID A650SmmuCpTableEncoding()
{
    /* ① 未 Start：CB0.TTBR0 是上电/固件残留值，必须按 0 报；根表未建时 VmTtbr0
     *    也必须 fail-closed 返回 0（只回 ASID 的编码会让硬件从物理 0 走表）。 */
    {
        Phase2Io io;
        GpuPlatformData data = SmmuTestData();
        A650Smmu cold(io, data);
        Check(cold.ReadCbTtbr0() == 0ull, "v116 enc: ReadCbTtbr0 is 0 before Start()");
        Check(cold.VmAsid(kKernelVm) == 2u, "v116 enc: the kernel identity is ASID 2 from construction");
        Check(cold.VmTtbr0(kKernelVm) == 0ull,
              "v116 enc: a VM without a root table encodes TTBR0 = 0 (fail-closed)");
    }

    Phase2SmmuRig rig;
    const UINT64 kern = rig.smmu.VmTtbr0(kKernelVm);
    Check(kern != 0ull, "v116 enc: the kernel TTBR0 is programmable after InitContext");
    Check(((kern >> 48) & 0xffffull) == (UINT64)rig.smmu.VmAsid(kKernelVm),
          "v116 enc: TTBR0[63:48] carries the ASID");
    Check(rig.smmu.VmAsid(kKernelVm) == 2u, "v116 enc: CB0 kernel ASID is 2");
    Check((kern & 0xfffull) == 0ull, "v116 enc: TTBR0's root PA is 4 KiB aligned");
    Check(rig.smmu.VmAsid(kGmuVm) == 1u && rig.smmu.VmTtbr0(kGmuVm) != kern,
          "v116 enc: CB1 keeps its own identity (ASID 1, different root)");

    /* ② 低编号 VM 一律折到 CB0 的 kernel_vm_（fail-safe），绝不折成 GMU；
     *    高位但未建的进程 VM 一律 0（fail-closed）。 */
    Check(rig.smmu.VmTtbr0(2u) == kern && rig.smmu.VmAsid(2u) == 2u,
          "v116 enc: a low VM id folds onto the CB0 kernel space (never onto CB1)");
    Check(rig.smmu.VmTtbr0(0xffffffffu) == 0ull,
          "v116 enc: VM 0xffffffff has no encoding (no out-of-bounds slot read)");
    Check(rig.smmu.VmTtbr0(kFirstProcVm) == 0ull && rig.smmu.VmAsid(kFirstProcVm) == 0u,
          "v116 enc: an unallocated process VM id encodes no TTBR0 (fail-closed)");

    UINT32 vmA = 0;
    Check(rig.smmu.CreateVm(0, "enc", &vmA) == Result::Ok, "v116 enc: process VM created");
    const UINT64 ttbrA = rig.smmu.VmTtbr0(vmA);
    const UINT32 asidA = rig.smmu.VmAsid(vmA);
    Check(ttbrA != 0ull && asidA >= kFirstProcVm, "v116 enc: a process VM has its own ASID >= 16");
    Check(((ttbrA >> 48) & 0xffffull) == (UINT64)asidA,
          "v116 enc: a process VM's TTBR0 also encodes its ASID in the top 16 bits");
    Check(rig.smmu.VmTtbr0ForTest(vmA) == ttbrA,
          "v116 enc: VmTtbr0 agrees with the diagnostic encoding");

    /* ③ NoteActiveVm 只改软件记录，零 MMIO。 */
    const size_t writes0 = rig.io.writes.size();
    rig.smmu.NoteActiveVm(vmA);
    Check(rig.smmu.ActiveVm() == vmA, "v116 enc: NoteActiveVm updates the software active VM");
    Check(rig.io.writes.size() == writes0,
          "v116 enc: NoteActiveVm performs zero SMMU MMIO writes");
    rig.smmu.NoteActiveVm(kGmuVm);   /* CB1 的地址空间不是 CB0 的目标 */
    Check(rig.smmu.ActiveVm() == vmA, "v116 enc: NoteActiveVm refuses the GMU (CB1) space");
    rig.smmu.NoteActiveVm(40u);      /* 不存在的高位 VM */
    Check(rig.smmu.ActiveVm() == vmA, "v116 enc: NoteActiveVm refuses an unknown VM id");
    Check(rig.io.writes.size() == writes0,
          "v116 enc: every refused NoteActiveVm is still zero-MMIO");

    /* ④ ReadCbTtbr0 是硬件的实时回读：ActivateVm 之后必须逐位等于编码值。 */
    Check(rig.smmu.ActivateVm(vmA) == Result::Ok, "v116 enc: ActivateVm(A) succeeds");
    Check(rig.smmu.ReadCbTtbr0() == ttbrA,
          "v116 enc: ReadCbTtbr0 returns exactly what was programmed");
    Check(rig.smmu.ActivateVm(kKernelVm) == Result::Ok, "v116 enc: restore the kernel VM");
    Check(rig.smmu.ReadCbTtbr0() == kern, "v116 enc: the kernel table is back on CB0");

    rig.smmu.DestroyVm(vmA);
    Check(rig.smmu.VmTtbr0(vmA) == 0ull && rig.smmu.VmAsid(vmA) == 0u,
          "v116 enc: a destroyed VM stops encoding a TTBR0 (no dangling root PA)");
}

/* 2) Cp 模式联调：环内 9 词前导的形状 / 同 VM 零前导 / 切回内核表 / 强制 CPU 回切 /
 *    计数。host 没有 PE 也没有真 SMMU 切表包，所以模式在这里显式拨到 Cp
 *    （StartupTtbrProbe 在 host 恒 false，见 A650Cp.cpp:999-1002）。 */
static VOID A650CpInRingTableSwitch()
{
    Phase2CpRig rig;
    Check(rig.cp.Init() == Result::Ok, "v116 cp: CP init on a live split SMMU");
    rig.cp.SetAsyncForTest(true);

    UINT32 vmA = 0, vmB = 0;
    Check(rig.smmu.CreateVm(61, "cp-A", &vmA) == Result::Ok, "v116 cp: VM A created");
    Check(rig.smmu.CreateVm(62, "cp-B", &vmB) == Result::Ok, "v116 cp: VM B created");
    const UINT64 ttbrA = rig.smmu.VmTtbr0(vmA);
    const UINT64 ttbrB = rig.smmu.VmTtbr0(vmB);
    const UINT64 ttbrK = rig.smmu.VmTtbr0(kKernelVm);

    rig.cp.SetTtbrSwitchMode(GpuCp::TtbrSwitchMode::Cp);
    Check(rig.cp.GetTtbrSwitchMode() == GpuCp::TtbrSwitchMode::Cp,
          "v116 cp: the CP table-switch mode is armed");

    UINT32 *const ring = rig.cp.HostRingForTest();
    Check(ring != nullptr, "v116 cp: the ring has a CPU view");
    const UINT32 idle = Pm4Type7(0x26u, 0);
    const UINT32 me = Pm4Type7(0x13u, 0);
    const UINT32 update = Pm4Type7(0x53u, 4);
    const UINT32 evwrite = Pm4Type7(kCpEventWrite, 1);
    const UINT64 iova = 0x70001000ull;
    const UINT32 bytes = 64u;
    UINT32 fence = 0;

    const UINT32 cb0_lo = SmmuCbOffset(kSmmuCbGpu) + kCbTtbr0Lo;
    const UINT32 ttbr0_writes0 = rig.io.CountWrites(Window::Smmu, cb0_lo);
    UINT64 cp0 = 0, cpu0 = 0;
    rig.cp.CpTableSwitchStats(&cp0, &cpu0);

    /* ① 跨 VM（kernel -> A）：9 词前导 + IB 包自己只剩 WAIT_FOR_ME。 */
    const UINT32 s1 = rig.cp.Wptr();
    Check(rig.cp.SubmitIbsVm(vmA, &iova, &bytes, 1u, 0u, &fence) == Result::Ok,
          "v116 cp: the first cross-VM submit goes out");
    const UINT32 e1 = rig.cp.Wptr();
    Check(e1 - s1 >= 9u, "v116 cp: the packet carries the full 9-word prologue");
    if (e1 - s1 >= 9u) {
        Check(ring[s1 + 0] == idle, "v116 cp: prologue[0] is CP_WAIT_FOR_IDLE(0x26)");
        Check(ring[s1 + 1] == me, "v116 cp: prologue[1] is CP_WAIT_FOR_ME(0x13)");
        Check(ring[s1 + 2] == update, "v116 cp: prologue[2] is CP_SMMU_TABLE_UPDATE(0x53,4)");
        Check(ring[s1 + 3] == (UINT32)(ttbrA & 0xffffffffull) &&
                  ring[s1 + 4] == (UINT32)(ttbrA >> 32),
              "v116 cp: prologue[3..4] carry the target TTBR0 (lo/hi incl. ASID)");
        Check(ring[s1 + 5] == 0u && ring[s1 + 6] == 0u,
              "v116 cp: contextidr and cb_num are zero (ASID lives in TTBR0)");
        Check(ring[s1 + 7] == me && ring[s1 + 8] == idle,
              "v116 cp: the prologue is closed by WAIT_FOR_ME + WAIT_FOR_IDLE");
        Check(ring[s1 + 9] == me,
              "v116 cp: the IB packet keeps its own WAIT_FOR_ME (prologue replaced the 2-word fence)");
        Check(ring[s1 + 10] == evwrite, "v116 cp: the IB prologue's event writes follow");
        Check(CountRingWord(ring, s1, e1, update) == 1u,
              "v116 cp: exactly one CP_SMMU_TABLE_UPDATE per cross-VM packet");
        Check(CountRingWord(ring, s1 + 9u, e1, idle) == 0u,
              "v116 cp: no second WAIT_FOR_IDLE after the prologue");
    }
    Check(rig.cp.RingVmForTest() == vmA, "v116 cp: the ring records A as the queued target VM");
    Check(rig.smmu.ActiveVm() == vmA, "v116 cp: the SMMU's software active VM follows the CP");
    Check(rig.io.CountWrites(Window::Smmu, cb0_lo) == ttbr0_writes0,
          "v116 cp: a CP table switch performs zero CPU TTBR0 writes");
    rig.cp.HostWriteFenceForTest(fence);
    UINT64 cp1 = 0, cpu1 = 0;
    rig.cp.CpTableSwitchStats(&cp1, &cpu1);
    Check(cp1 == cp0 + 1ull, "v116 cp: CpTableSwitchStats counts the CP switch");
    Check(cpu1 == cpu0, "v116 cp: no CPU switch was counted");

    /* ② 同 VM 续包：零前导、零 0x53、零 0x26。 */
    const UINT32 s2 = rig.cp.Wptr();
    Check(rig.cp.SubmitIbsVm(vmA, &iova, &bytes, 1u, 0u, &fence) == Result::Ok,
          "v116 cp: the same-VM continuation goes out");
    const UINT32 e2 = rig.cp.Wptr();
    Check(rig.cp.RingVmForTest() == vmA,
          "v116 cp: a same-VM submit leaves the queued target unchanged");
    if (e2 > s2) {
        Check(ring[s2] == me, "v116 cp: the continuation starts with WAIT_FOR_ME");
        Check(CountRingWord(ring, s2, e2, update) == 0u,
              "v116 cp: the same-VM continuation carries no CP_SMMU_TABLE_UPDATE");
        Check(CountRingWord(ring, s2, e2, idle) == 0u,
              "v116 cp: the same-VM continuation carries no WAIT_FOR_IDLE");
    }
    rig.cp.HostWriteFenceForTest(fence);
    rig.cp.CpTableSwitchStats(&cp1, &cpu1);
    Check(cp1 == cp0 + 1ull, "v116 cp: the same-VM fast path does not bump the CP switch count");

    /* ③ 跨到 B：新前导 + B 的 TTBR0。 */
    const UINT32 s3 = rig.cp.Wptr();
    Check(rig.cp.SubmitIbsVm(vmB, &iova, &bytes, 1u, 0u, &fence) == Result::Ok,
          "v116 cp: the cross-VM submit to B goes out");
    const UINT32 e3 = rig.cp.Wptr();
    if (e3 - s3 >= 9u) {
        Check(ring[s3 + 2] == update && ring[s3 + 3] == (UINT32)(ttbrB & 0xffffffffull) &&
                  ring[s3 + 4] == (UINT32)(ttbrB >> 32),
              "v116 cp: the second cross-VM packet switches to B's TTBR0");
    }
    Check(rig.cp.RingVmForTest() == vmB, "v116 cp: the ring target VM is now B");
    rig.cp.HostWriteFenceForTest(fence);
    rig.cp.CpTableSwitchStats(&cp1, &cpu1);
    Check(cp1 == cp0 + 2ull, "v116 cp: A -> B is a second CP switch");

    /* ④ 切回 kernel VM 也带前导（ring_vm_ 是判据，不是 active_vm_）。 */
    const UINT32 s4 = rig.cp.Wptr();
    Check(rig.cp.SubmitIbsVm(kKernelVm, &iova, &bytes, 1u, 0u, &fence) == Result::Ok,
          "v116 cp: the submit back to the kernel VM goes out");
    const UINT32 e4 = rig.cp.Wptr();
    if (e4 - s4 >= 9u) {
        Check(ring[s4 + 2] == update && ring[s4 + 3] == (UINT32)(ttbrK & 0xffffffffull) &&
                  ring[s4 + 4] == (UINT32)(ttbrK >> 32),
              "v116 cp: switching back to the kernel VM emits the prologue with its TTBR0");
    }
    Check(rig.cp.RingVmForTest() == kKernelVm, "v116 cp: the ring target is the kernel VM again");
    rig.cp.HostWriteFenceForTest(fence);
    rig.cp.CpTableSwitchStats(&cp1, &cpu1);
    Check(cp1 == cp0 + 3ull, "v116 cp: B -> kernel is the third CP switch");

    /* ⑤ QuiesceAndDetachVm 在 Cp 模式下**必须**用 CPU MMIO 回切内核表（没有"往环里再送
     *    一个切表包"这条路：正要关这条连接，且只有 CPU 写与"硬件此刻空闲"同步）。 */
    Check(rig.cp.SubmitIbsVm(vmA, &iova, &bytes, 1u, 0u, &fence) == Result::Ok,
          "v116 cp: re-enter A before detaching it");
    rig.cp.HostWriteFenceForTest(fence);
    Check(rig.cp.RingVmForTest() == vmA, "v116 cp: A is the queued target before the detach");
    rig.cp.QuiesceAndDetachVm(vmA);
    Check(rig.smmu.ReadCbTtbr0() == ttbrK,
          "v116 cp: QuiesceAndDetachVm forces CB0.TTBR0 back to the kernel table via CPU MMIO");
    Check(rig.cp.ActiveVmForTest() == kKernelVm && rig.cp.RingVmForTest() == kKernelVm,
          "v116 cp: the detach clears both the CPU and the ring view");
    Check(rig.cp.GetTtbrSwitchMode() == GpuCp::TtbrSwitchMode::Cp,
          "v116 cp: detaching a VM does not change the switch mode");
    Check(!rig.cp.IsPoisoned(), "v116 cp: the CP stayed healthy through the whole sequence");
    rig.cp.CpTableSwitchStats(&cp1, &cpu1);
    Check(cpu1 == cpu0 + 1ull,
          "v116 cp: the detach is counted as exactly one CPU switch (5th CP switch also counted)");
    Check(cp1 == cp0 + 4ull, "v116 cp: only the in-ring switches bump the CP counter");

    rig.smmu.DestroyVm(vmA);
    rig.smmu.DestroyVm(vmB);
}

/* 3) 实证探针：正向（假硬件回写 CB0.TTBR0 -> true，且无论成败都切回内核表）与反向
 *    fail-closed（CP 静默丢弃 0x53、回读停在旧表 -> false，停在 Cpu、不污染引擎）。 */
static VOID A650CpTableSwitchProbe()
{
    const UINT32 idle = Pm4Type7(0x26u, 0);
    const UINT32 me = Pm4Type7(0x13u, 0);
    const UINT32 update = Pm4Type7(0x53u, 4);

    /* ---- 正向 ---- */
    {
        Phase2CpRig rig;
        Check(rig.cp.Init() == Result::Ok, "v116 probe: CP init");
        UINT32 vm = 0;
        Check(rig.smmu.CreateVm(0, "ttbr-probe", &vm) == Result::Ok, "v116 probe: temp VM created");
        const UINT64 target = rig.smmu.VmTtbr0(vm);
        const UINT64 kern = rig.smmu.VmTtbr0(kKernelVm);
        Check(target != 0ull && kern != 0ull && target != kern,
              "v116 probe: the temp VM has a distinct programmable TTBR0");
        UINT64 cp0 = 0, cpu0 = 0;
        rig.cp.CpTableSwitchStats(&cp0, &cpu0);
        UINT32 *const ring = rig.cp.HostRingForTest();
        /* 假 CP：写 WPTR 时执行环里的 0x53（把 CB0.TTBR0 写成 target）。 */
        rig.cp.SetHostAutoConsumeForTest(true);
        rig.io.cp_exec_update = true;
        rig.io.cp_exec_ttbr0 = target;
        const UINT32 start = rig.cp.Wptr();

        Check(rig.cp.ProbeCpTableSwitch(vm),
              "v116 probe: a matching CB0.TTBR0 readback makes the probe pass");
        const UINT32 end = rig.cp.Wptr();
        if (end - start >= 9u) {
            Check(ring[start + 0] == idle && ring[start + 1] == me && ring[start + 2] == update &&
                      ring[start + 3] == (UINT32)(target & 0xffffffffull) &&
                      ring[start + 4] == (UINT32)(target >> 32),
                  "v116 probe: the empirical packet is the exact 9-word 0x53 sequence");
        }
        Check(rig.smmu.ReadCbTtbr0() == kern,
              "v116 probe: the kernel table is restored after a passing probe");
        Check(rig.cp.ActiveVmForTest() == kKernelVm && rig.cp.RingVmForTest() == kKernelVm,
              "v116 probe: both software views point back at the kernel VM");
        Check(rig.cp.GetTtbrSwitchMode() == GpuCp::TtbrSwitchMode::Cpu,
              "v116 probe: ProbeCpTableSwitch itself does not flip the mode (only StartupTtbrProbe does)");
        Check(!rig.cp.IsPoisoned(), "v116 probe: a passing probe leaves the engine unpoisoned");
        UINT64 cp1 = 0, cpu1 = 0;
        rig.cp.CpTableSwitchStats(&cp1, &cpu1);
        Check(cp1 == cp0 + 1ull, "v116 probe: the observed 0x53 switch is counted as one CP switch");
        Check(cpu1 == cpu0 + 1ull, "v116 probe: the restore is counted as one CPU switch");

        /* 同一编码（kernel VM）与无效 VM 都必须在**入环之前**拒绝。 */
        const UINT32 w = rig.cp.Wptr();
        Check(!rig.cp.ProbeCpTableSwitch(kKernelVm),
              "v116 probe: probing the kernel VM itself is refused (identical encodings)");
        Check(!rig.cp.ProbeCpTableSwitch(40u), "v116 probe: probing an unknown VM is refused");
        Check(rig.cp.Wptr() == w, "v116 probe: a refused probe never enqueues anything");
        rig.io.cp_exec_update = false;

        /* host 构建没有 PE / 没有真硬件：StartupTtbrProbe 必须恒 false 且不改模式。 */
        Check(!rig.cp.StartupTtbrProbe(),
              "v116 probe: StartupTtbrProbe is a no-op on host (no PE, no real CB0 write path)");
        Check(rig.cp.GetTtbrSwitchMode() == GpuCp::TtbrSwitchMode::Cpu,
              "v116 probe: the host startup probe keeps CPU mode");
        Check(rig.smmu.LiveProcVmCount() == 1u,
              "v116 probe: the host startup probe creates no temporary VM");
        rig.smmu.DestroyVm(vm);
    }

    /* ---- 反向 fail-closed ---- */
    {
        Phase2CpRig rig;
        Check(rig.cp.Init() == Result::Ok, "v116 probe-: CP init");
        UINT32 vm = 0;
        Check(rig.smmu.CreateVm(0, "ttbr-probe-neg", &vm) == Result::Ok,
              "v116 probe-: temp VM created");
        const UINT64 target = rig.smmu.VmTtbr0(vm);
        const UINT64 kern = rig.smmu.VmTtbr0(kKernelVm);
        /* 假硬件：0x53 被静默丢弃 ⇒ CB0.TTBR0 停在旧的内核表（rptr 照常前进、无 fault）。 */
        rig.cp.SetHostAutoConsumeForTest(true);
        rig.io.cp_exec_update = true;
        rig.io.cp_exec_ttbr0 = kern;

        UINT64 cp0 = 0, cpu0 = 0;
        rig.cp.CpTableSwitchStats(&cp0, &cpu0);
        const UINT32 start = rig.cp.Wptr();
        Check(!rig.cp.ProbeCpTableSwitch(vm),
              "v116 probe-: a CB0.TTBR0 readback that does not match the target fails the probe");
        Check(target != 0ull && target != kern, "v116 probe-: the target really was a different table");
        Check(rig.cp.Wptr() > start,
              "v116 probe-: the probe still tried the hardware packet (failure is not assumed)");
        Check(rig.cp.RingVmForTest() == kKernelVm && rig.cp.ActiveVmForTest() == kKernelVm,
              "v116 probe-: the failed probe rolls both software views back to the kernel VM");
        Check(!rig.cp.IsPoisoned(),
              "v116 probe-: a failed probe must not poison the engine (fallback is safe)");
        Check(rig.cp.GetTtbrSwitchMode() == GpuCp::TtbrSwitchMode::Cpu,
              "v116 probe-: the mode stays CPU after a failed probe");
        Check(rig.smmu.ReadCbTtbr0() == kern,
              "v116 probe-: the kernel table is still the active one after the failure");
        UINT64 cp1 = 0, cpu1 = 0;
        rig.cp.CpTableSwitchStats(&cp1, &cpu1);
        Check(cp1 == cp0, "v116 probe-: an unobserved switch is never counted as a CP switch");
        Check(cpu1 == cpu0 + 1ull, "v116 probe-: the CPU restore is still counted");

        Check(rig.smmu.ReadCbTtbr0() == kern,
              "v116 probe-: the kernel TTBR0 write really landed (hardware readback)");
        rig.io.cp_exec_update = false;
        rig.smmu.DestroyVm(vm);
    }
}

/* 4) SMMU P1：2 MiB Block 大页（独立实例上显式打开；默认配置一个字节都不动）。
 *    32 MiB 双对齐 -> root + 1 张 L2 / 16 个 Block / 0 张 L3；部分 Unmap 拆块后
 *    余下 511 页逐页等价；整块 Unmap 只发 TLBIASID。 */
static VOID A650SmmuLargePages()
{
    Phase2SmmuRig rig;
    const UINT32 pool_base = rig.smmu.PtPoolUsedTables();
    rig.smmu.EnableLargePages(true);
    rig.smmu.EnableL3Reclaim(true);
    Check(rig.smmu.IsSplitCb(), "v116 large: dual CB is up");

    UINT32 vm = 0;
    Check(rig.smmu.CreateVm(0, "large", &vm) == Result::Ok, "v116 large: VM created");
    const UINT32 pool_vm = rig.smmu.PtPoolUsedTables();
    Check(pool_vm == pool_base + 2u,
          "v116 large: VM creation costs the shared kernel L2 + its own root (2 tables)");

    const UINT64 va = 0x80000000ull;
    const UINT64 pa = 0x40000000ull;
    const BYTES bytes = 0x2000000ull;   /* 32 MiB = 16 x 2 MiB */
    UINT64 large0 = 0, l3r0 = 0, tval0 = 0, tasid0 = 0;
    rig.smmu.SmmuStats(&large0, &l3r0, &tval0, &tasid0);
    Check(rig.smmu.MapUnprivAttrsVm(vm, va, pa, bytes, 0u, 2u) == Result::Ok,
          "v116 large: 32 MiB maps in one call");
    Check(rig.smmu.PtPoolUsedTables() == pool_vm + 1u,
          "v116 large: 32 MiB of blocks costs exactly one L2 and zero L3 tables");
    UINT64 large1 = 0, l3r1 = 0, tval1 = 0, tasid1 = 0;
    rig.smmu.SmmuStats(&large1, &l3r1, &tval1, &tasid1);
    Check(large1 - large0 >= 16ull, "v116 large: SmmuStats reports at least 16 block mappings");

    const UINT64 attrs = A650SmmuPageTable::LeafUnprivFor(0u, 2u) & 0xffcull;
    BOOL blocksOk = true;
    for (UINT32 i = 0; i < 16u; ++i) {
        UINT64 leaf = 0;
        if (rig.smmu.DescribeVm(vm, va + (UINT64)i * 0x200000ull, &leaf) != Result::Ok ||
            (leaf & 3ull) != 1ull ||
            (leaf & 0x0000ffffffe00000ull) != (pa + (UINT64)i * 0x200000ull) ||
            (leaf & 0xffcull) != attrs) {
            blocksOk = false;
        }
    }
    Check(blocksOk, "v116 large: every 2 MiB L2 entry is a block leaf with the right PA/attrs");

    /* Describe 落在块内部（非块首）必须返回同一条 Block 描述符，绝不当 L3 指针解引用。 */
    UINT64 leaf_head = 0, leaf_inside = 0;
    Check(rig.smmu.DescribeVm(vm, va + 4ull * 0x200000ull, &leaf_head) == Result::Ok &&
              rig.smmu.DescribeVm(vm, va + 4ull * 0x200000ull + 0x1234ull, &leaf_inside) ==
                  Result::Ok,
          "v116 large: Describe works at and inside a block");
    Check(leaf_inside == leaf_head,
          "v116 large: an address inside a block describes the same block leaf (no L3 deref)");

    /* 部分 Unmap（块内第 4 KiB 页）必须拆块：余下 511 页 PA/属性逐页等价。 */
    const UINT64 block0 = pa;
    Check(rig.smmu.PtPoolUsedTables() == pool_vm + 1u, "v116 large: split baseline before the unmap");
    rig.smmu.UnmapVm(vm, va + 0x3000ull, 0x1000ull);
    Check(rig.smmu.PtPoolUsedTables() == pool_vm + 2u,
          "v116 large: a partial unmap splits the block into one L3 table");
    BOOL splitOk = true;
    UINT32 kept = 0;
    for (UINT32 k = 0; k < 512u; ++k) {
        UINT64 leaf = 0;
        if (rig.smmu.DescribeVm(vm, va + (UINT64)k * 0x1000ull, &leaf) != Result::Ok) {
            splitOk = false;
            continue;
        }
        if (k == 3u) {
            if (leaf != 0ull) splitOk = false;       /* 被撤的那一页 */
            continue;
        }
        if ((leaf & 3ull) != 3ull ||
            (leaf & 0x0000fffffffff000ull) != (block0 + (UINT64)k * 0x1000ull) ||
            (leaf & 0xffcull) != attrs) {
            splitOk = false;
        } else {
            ++kept;
        }
    }
    Check(splitOk && kept == 511u,
          "v116 large: after the split all 511 remaining pages keep their PA and attributes");

    /* 整块 Unmap：Block 的覆盖面是 2 MiB，逐页 TLBIVAL 不足 ⇒ 必须升级为一次 TLBIASID。 */
    UINT64 tv0 = 0, ta0 = 0;
    rig.smmu.SmmuStats(nullptr, nullptr, &tv0, &ta0);
    rig.smmu.UnmapVm(vm, va + 0x200000ull, 0x200000ull);   /* 第 2 个块，完整 2 MiB */
    UINT64 tv1 = 0, ta1 = 0;
    rig.smmu.SmmuStats(nullptr, nullptr, &tv1, &ta1);
    Check(ta1 == ta0 + 1ull, "v116 large: a whole-block unmap emits exactly one TLBIASID");
    Check(tv1 == tv0, "v116 large: a whole-block unmap emits zero per-page TLBIVAL");
    {
        UINT64 leaf = 1ull;
        Check(rig.smmu.DescribeVm(vm, va + 0x200000ull + 0x1000ull, &leaf) == Result::Ok &&
                  leaf == 0ull,
              "v116 large: the whole 2 MiB block is gone after the block unmap");
    }

    /* 默认配置回归：另起一个实例、**不打开**大页，同一段地址必须逐页 4 KiB 叶子。 */
    {
        Phase2SmmuRig def;
        UINT32 vm2 = 0;
        Check(def.smmu.CreateVm(0, "default", &vm2) == Result::Ok, "v116 large: default VM created");
        Check(def.smmu.MapUnprivAttrsVm(vm2, 0x80000000ull, 0x40000000ull, 0x200000ull, 0u, 2u) ==
                  Result::Ok,
              "v116 large: default (large pages off) maps 2 MiB");
        UINT64 leaf = 0;
        Check(def.smmu.DescribeVm(vm2, 0x80000000ull, &leaf) == Result::Ok &&
                  (leaf & 3ull) == 3ull,
              "v116 large: the default path still produces 4 KiB leaf descriptors (v115 behavior)");
        UINT64 n = 0;
        def.smmu.SmmuStats(&n, nullptr, nullptr, nullptr);
        Check(n == 0ull, "v116 large: the default path records no block mappings");
        def.smmu.DestroyVm(vm2);
    }

    rig.smmu.DestroyVm(vm);
    /* 销毁只归还**本 VM 自有**的表（root + L2 + 拆出来的 L3）；共享的内核 L1[1] 子树
     * 必须留给后续进程 VM，所以基线是 pool_vm - 1。再跑一轮 open/close 证明没有泄漏。 */
    Check(rig.smmu.PtPoolUsedTables() == pool_vm - 1u,
          "v116 large: destroying the VM returns its root/L2/L3 to the pool (no leak)");
    {
        UINT32 again = 0;
        Check(rig.smmu.CreateVm(0, "large-again", &again) == Result::Ok,
              "v116 large: a second VM can be created");
        Check(rig.smmu.PtPoolUsedTables() == pool_vm,
              "v116 large: the second VM reuses the shared kernel subtree (same footprint)");
        Check(rig.smmu.MapUnprivAttrsVm(again, 0x80000000ull, 0x40000000ull, 0x200000ull, 0u, 2u) ==
                  Result::Ok,
              "v116 large: the second VM maps a block");
        rig.smmu.DestroyVm(again);
        Check(rig.smmu.PtPoolUsedTables() == pool_vm - 1u,
              "v116 large: open/close cycles leave the pool at the same baseline");
    }
}

/* 5) 空 L3 回收的三步纪律（UAF 红线）：解链 → TLBI → DrainRetiredL3 才还池。
 *    用独立页表 + 外部池，直接观测"父 L2 项清零但表还在池里"。 */
static VOID A650SmmuL3Reclaim()
{
    A650PtPool pool;
    Check(pool.EnsureCapacity(16u) == Result::Ok, "v116 l3: pool pre-grow");
    A650SmmuPageTable pt;
    pt.SetPool(&pool);
    Check(pt.Alloc() == Result::Ok, "v116 l3: page table allocated");
    pt.SetReclaimEmptyL3(true);
    const UINT32 base = pool.UsedTables();

    const UINT64 va = 0x80000000ull;
    const UINT64 pa = 0x40000000ull;
    Check(pt.Map(va, pa, 0x1000ull, A650SmmuPageTable::LeafUnprivFor(0u, 2u)) == Result::Ok,
          "v116 l3: 4 KiB mapping created");
    Check(pool.UsedTables() == base + 2u, "v116 l3: mapping costs one L2 + one L3");
    Check((pt.L2EntryForTest(va) & 3ull) == 3ull,
          "v116 l3: the parent L2 entry points at the L3 table");

    Check(pt.Unmap(va, 0x1000ull) == Result::Ok, "v116 l3: the only page is unmapped");
    Check(pt.L2EntryForTest(va) == 0ull,
          "v116 l3: the empty L3 is de-linked from its parent L2 (entry cleared)");
    Check(pool.UsedTables() == base + 2u,
          "v116 l3: the de-linked table is NOT returned to the pool before TLBI");
    Check(pt.RetiredL3Pending() == 1u, "v116 l3: exactly one table waits in the retired queue");
    Check(pt.ReclaimedL3Count() == 0ull, "v116 l3: nothing is counted as reclaimed yet");

    Check(pt.DrainRetiredL3() == 1u, "v116 l3: drain retires the table after TLBI");
    Check(pt.RetiredL3Pending() == 0u && pool.UsedTables() == base + 1u,
          "v116 l3: only after the drain does the L3 table go back to the pool");
    Check(pt.ReclaimedL3Count() == 1ull, "v116 l3: the reclaim telemetry advances");

    /* 回收后同一地址可以重新映射（新 L3 而不是复用已归还的表）。 */
    Check(pt.Map(va, pa, 0x1000ull, A650SmmuPageTable::LeafUnprivFor(0u, 2u)) == Result::Ok,
          "v116 l3: remapping after reclaim succeeds");
    Check((pt.L2EntryForTest(va) & 3ull) == 3ull && pool.UsedTables() == base + 2u,
          "v116 l3: the remap allocates a fresh L3 table");
    Check(pt.Unmap(va, 0x1000ull) == Result::Ok && pt.DrainRetiredL3() == 1u,
          "v116 l3: the second cycle drains cleanly too");
    Check(pool.UsedTables() == base + 1u, "v116 l3: the pool is back to the L2-only footprint");
    pt.Free();
    Check(pool.UsedTables() == 0u, "v116 l3: Free() returns the remaining L2 + root");
}

/* 6) A650PtPool::EnsureCapacity：锁外预扩容后 FreeCount 达标，且不增加 UsedTables。 */
static VOID A650PtPoolPreGrow()
{
    A650PtPool pool;
    Check(pool.FreeCount() == 0u && pool.UsedTables() == 0u,
          "v116 ptpool: a fresh pool has no chunk and no used table");
    Check(pool.EnsureCapacity(0u) == Result::Ok, "v116 ptpool: ensure(0) is a no-op");
    Check(pool.ChunkCount() == 0u, "v116 ptpool: ensure(0) allocates nothing");

    Check(pool.EnsureCapacity(130u) == Result::Ok, "v116 ptpool: ensure(130) pre-grows");
    Check(pool.FreeCount() >= 130u, "v116 ptpool: FreeCount meets the requested minimum");
    Check(pool.UsedTables() == 0u && pool.PeakTables() == 0u,
          "v116 ptpool: pre-growing never counts as a used/peak table");

    const UINT32 free_before = pool.FreeCount();
    PtTable tables[70]{};
    BOOL allocOk = true;
    for (UINT32 i = 0; i < 70u; ++i) {
        if (pool.AllocTable(&tables[i]) != Result::Ok) allocOk = false;
    }
    Check(allocOk, "v116 ptpool: 70 tables allocate from the pre-grown chunks");
    Check(pool.UsedTables() == 70u, "v116 ptpool: UsedTables tracks the allocations");
    Check(pool.FreeCount() == free_before - 70u, "v116 ptpool: FreeCount drops by exactly 70");
    for (UINT32 i = 0; i < 70u; ++i) (void)pool.FreeTable(tables[i]);
    Check(pool.UsedTables() == 0u, "v116 ptpool: every table is returned");

    /* 上限打满：不扩容、不假装成功（锁内 AllocTable 会如实报 MemoryFailed）。 */
    A650PtPool capped;
    capped.SetMaxChunks(2u);
    Check(capped.EnsureCapacity(200u) == Result::MemoryFailed,
          "v116 ptpool: ensure() reports MemoryFailed at the chunk cap");
    Check(capped.ChunkCount() == 2u && capped.FreeCount() == 128u,
          "v116 ptpool: the capped pool stops at two chunks (128 free tables)");
    Check(capped.UsedTables() == 0u, "v116 ptpool: a failed pre-grow still uses no table");
}

/* 7) 方法 19（SubmitManifest）的 arena 侧语义：子区间定向维护 + cpu_tag Seed-Skip +
 *    方法 20 的代际。这是 v116 根治 120 fps CacheMaint 的入口，host 构建跑完整决策
 *    （只有最后的 dc civac 是空操作），所以 skip/flush 计数就是真机上的命中集合。 */
static VOID A650BoArenaScopedManifest()
{
    Check(abi::kMethodSubmitManifest == 19u && abi::kMethodGetSurfaceGen == 20u,
          "v116 manifest: method numbers match the official ABI (19/20)");
    Check(sizeof(abi::SubmitAccess) == 24u && sizeof(abi::SubmitManifest) == 4080u,
          "v116 manifest: the access record is 24 B and the manifest record is 4080 B");
    Check(((abi::kAccessFlagRead >> 30) & 3u) == 1u &&
              ((abi::kAccessFlagWrite >> 30) & 3u) == 2u &&
              (((abi::kAccessFlagRead | abi::kAccessFlagWrite) >> 30) & 3u) == 3u,
          "v116 manifest: pages_and_flags[31:30] maps to (READ, WRITE) = (bit0, bit1)");
    Check(abi::kManifestFlagKnownMask == 0x0000ff07u &&
              (abi::kManifestFlagComplete & ~abi::kManifestFlagKnownMask) == 0u,
          "v116 manifest: unknown flag bits are rejected by the known mask");

    MockSmmu smmu;
    A650BoArena arena;
    Check(arena.Init(&smmu) == Result::Ok, "v116 manifest: arena init");
    static const UINT8 owner_storage = 0x7Au;
    static const UINT8 other_storage = 0x7Bu;
    const VOID *const owner = &owner_storage;
    const VOID *const other = &other_storage;

    UINT64 hA = 0, hB = 0;
    Check(arena.ScopedSeedForTest(0x10000u, owner, 0x40000000ull, &hA) == Result::Ok,
          "v116 manifest: imported BO A seeded (16 pages)");
    Check(arena.ScopedSeedForTest(0x10000u, owner, 0x50000000ull, &hB) == Result::Ok,
          "v116 manifest: imported BO B seeded (16 pages)");
    Check(arena.Map(hA, 0x70001000ull, 3u, 0u, 2u, owner) == Result::Ok,
          "v116 manifest: A maps as a non-coherent writable import (needs cache maint)");
    Check(arena.Map(hB, 0x70020000ull, 3u, 0u, 2u, owner) == Result::Ok,
          "v116 manifest: B maps as well");
    Check(arena.CareCountForTest() == 2u, "v116 manifest: both imports enter the care index");

    UINT64 flushes = 0, skips = 0;
    arena.CacheMaintStats(&flushes, &skips);
    const UINT64 f0 = flushes, s0 = skips;

    /* ① 只报 A 的 [1,3) 页、READ、tag=0xAA：A 刷一次；没被 manifest 点名的 B 跳过。 */
    ScopedAccess pubA[1] = {{hA, 1u, 2u, 1u, 0xAAull}};
    arena.PublishImportedScoped(owner, pubA, 1u, true, true);
    arena.CacheMaintStats(&flushes, &skips);
    Check(flushes == f0 + 1ull, "v116 manifest: the submitted sub-range is flushed once");
    Check(skips == s0 + 1ull, "v116 manifest: the untouched BO is skipped (not fully flushed)");

    /* ② 同 tag、同区间、GPU 不写 ⇒ Seed-Skip（A 也跳过）。 */
    arena.PublishImportedScoped(owner, pubA, 1u, true, true);
    arena.CacheMaintStats(&flushes, &skips);
    Check(flushes == f0 + 1ull, "v116 manifest: an unchanged cpu_tag does not flush again");
    Check(skips == s0 + 3ull, "v116 manifest: the Seed-Skip counts A and B as skips");

    /* ③ GPU 这次要**写**同一区间 ⇒ 绝不能跳（CPU 脏行必须先落到 DRAM）。 */
    ScopedAccess pubW[1] = {{hA, 1u, 2u, 3u, 0xAAull}};
    arena.PublishImportedScoped(owner, pubW, 1u, true, true);
    arena.CacheMaintStats(&flushes, &skips);
    Check(flushes == f0 + 2ull, "v116 manifest: a GPU-write access is never seed-skipped");
    Check(skips == s0 + 4ull, "v116 manifest: B is still skipped");

    /* ④ tag 变了 ⇒ 必须重刷（这是"CPU 改过这批字节"的唯一信号）。 */
    ScopedAccess pubB[1] = {{hA, 1u, 2u, 1u, 0xBBull}};
    arena.PublishImportedScoped(owner, pubB, 1u, true, true);
    arena.CacheMaintStats(&flushes, &skips);
    Check(flushes == f0 + 3ull, "v116 manifest: a new cpu_tag forces a flush");

    /* ⑤ 客户端宣告没有 tag（has_cpu_tags=0）⇒ 保守路径：照刷，并清掉历史。 */
    arena.PublishImportedScoped(owner, pubB, 1u, true, false);
    arena.CacheMaintStats(&flushes, &skips);
    Check(flushes == f0 + 4ull, "v116 manifest: without cpu tags the range is always flushed");
    arena.PublishImportedScoped(owner, pubB, 1u, true, true);
    arena.CacheMaintStats(&flushes, &skips);
    Check(flushes == f0 + 5ull,
          "v116 manifest: a no-tag pass invalidates the seed history (no false skip afterwards)");

    /* ⑥ 不完整 manifest / 没有清单 ⇒ 退回 v115b 全量路径（host 是空操作），
     *    绝不能把它当成"什么都没脏"而跳过。 */
    const UINT64 f1 = flushes, s1 = skips;
    arena.PublishImportedScoped(owner, nullptr, 0u, false, false);
    arena.PublishImportedScoped(owner, pubA, 1u, false, false);
    arena.CacheMaintStats(&flushes, &skips);
    Check(flushes == f1 && skips == s1,
          "v116 manifest: incomplete/absent manifests take the full fallback (not the scoped path)");

    /* ⑦ 方法 20：只有 GPU WRITE 的退休才会推进表面代际。 */
    UINT64 genA = 99, genB = 99, genOther = 99;
    Check(arena.SurfaceGen(owner, hA, &genA) == Result::Ok && genA == 0ull,
          "v116 manifest: a fresh surface starts at generation 0");
    Check(arena.SurfaceGen(owner, hB, &genB) == Result::Ok && genB == 0ull,
          "v116 manifest: B's generation is independent");
    ScopedAccess acqA[1] = {{hA, 0u, 16u, 2u, 0ull}};
    arena.AcquireImportedScoped(owner, acqA, 1u, true);
    arena.CacheMaintStats(&flushes, &skips);
    Check(flushes == f1 + 1ull, "v116 manifest: a GPU-write retire flushes its BO");
    Check(skips == s1 + 1ull, "v116 manifest: the pure-READ BO is skipped on retire");
    Check(arena.SurfaceGen(owner, hA, &genA) == Result::Ok && genA == 1ull,
          "v116 manifest: the generation advances exactly once per retire pass");
    Check(arena.SurfaceGen(owner, hB, &genB) == Result::Ok && genB == 0ull,
          "v116 manifest: only the written surface's generation moves");
    Check(arena.SurfaceGen(other, hA, &genOther) == Result::Ok && genOther == 0ull,
          "v116 manifest: another owner cannot read our surface generation");

    /* ⑧ 纯 READ 的退休不刷、不推进代际（这正是缓存省下来的另一半）。 */
    ScopedAccess acqR[1] = {{hA, 0u, 16u, 1u, 0ull}};
    const UINT64 f2 = flushes;
    arena.AcquireImportedScoped(owner, acqR, 1u, true);
    arena.CacheMaintStats(&flushes, &skips);
    Check(flushes == f2, "v116 manifest: a READ-only retire flushes nothing");
    Check(arena.SurfaceGen(owner, hA, &genA) == Result::Ok && genA == 1ull,
          "v116 manifest: a READ-only retire does not bump the generation");

    /* 收尾：释放两条导入 BO（host 只清元数据）。 */
    Check(arena.Unmap(hA, owner) == Result::Ok && arena.Free(hA, owner) == Result::Ok,
          "v116 manifest: A unmaps and frees cleanly");
    Check(arena.Unmap(hB, owner) == Result::Ok && arena.Free(hB, owner) == Result::Ok,
          "v116 manifest: B unmaps and frees cleanly");
    Check(arena.CareCountForTest() == 0u, "v116 manifest: the care index is empty again");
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

/* 9) 退休去重 + WaitFence：同一 fence 第二次等必须 0 工作返回；水位只前进。
 *    真机上的退休环（A650Publish.cpp）只在设备构建里编译，host 用它的共用判据
 *    （A650Retire.h）+ CP 侧 WaitFence 语义把这两条契约钉死。 */
static VOID A650CpRetireDedup()
{
    /* ---- 判据本身（内核退休环用的就是这两个函数） ---- */
    Check(!RetireTargetAdvanced(5u, 5u),
          "v116 retire: the same fence means zero maintenance (0 us fast path)");
    Check(!RetireTargetAdvanced(5u, 4u), "v116 retire: an older target never re-runs");
    Check(RetireTargetAdvanced(5u, 6u), "v116 retire: a newer retired fence does work");
    Check(RetireWatermarkNext(5u, 4u) == 5u, "v116 retire: the watermark never goes backwards");
    Check(RetireWatermarkNext(5u, 6u) == 6u, "v116 retire: the watermark advances to the target");
    Check(RetireWatermarkNext(5u, 5u) == 5u, "v116 retire: an equal target is a no-op");
    /* seq 是 UINT32：回绕必须仍可比较（有符号差值）。 */
    Check(RetireTargetAdvanced(0xfffffff0u, 0x10u),
          "v116 retire: the signed compare survives a UINT32 fence wrap-around");
    Check(RetireWatermarkNext(0xfffffff0u, 0x10u) == 0x10u,
          "v116 retire: the wrapped watermark moves forward, not backward");

    /* ---- WaitFence：同一个已退休 fence 重复等待都是 Ok，且不产生新的工作 ---- */
    ProgressCpIo io;
    MockSmmu smmu;
    GpuPlatformData data = CpTestData();
    A650Cp cp(io, smmu, data);
    GpuCp &cpIf = cp;
    Check(cp.Init() == Result::Ok, "v116 retire: CP init on the fake IO");
    cp.SetAsyncForTest(true);
    cp.HostWriteFenceForTest(5u);
    Check(cpIf.WaitFence(5u) == Result::Ok, "v116 retire: waiting on a retired fence succeeds");
    Check(cpIf.WaitFence(5u) == Result::Ok,
          "v116 retire: the second wait for the same fence is also immediately Ok");
    Check(cpIf.WaitFence(3u) == Result::Ok,
          "v116 retire: an older, already retired fence is Ok (no re-wait)");
    UINT32 issued = 99, retired = 0;
    Check(cp.FenceProgress(&issued, &retired) && retired == 5u,
          "v116 retire: FenceProgress keeps reporting the same retired watermark");
    cp.HostWriteFenceForTest(6u);
    Check(cpIf.WaitFenceTimeout(6u, 0ull) == Result::Ok,
          "v116 retire: a 0-timeout poll sees the newly retired fence");
    Check(cp.FenceProgress(&issued, &retired) && retired == 6u,
          "v116 retire: the watermark advanced exactly once");
    Check(!RetireTargetAdvanced(retired, retired),
          "v116 retire: after the advance the same fence is again a no-op");

    /* v116 遥测出口在 host 上必须"存在但明确未就绪"（串口行仍可打印，不误导）。 */
    UINT64 cp_sw = 1, flushes = 1, skips = 1, jobs = 1, pubs = 1;
    UINT32 flags = 1;
    Check(!dagu_gpu_get_v116_stats(&cp_sw, &flushes, &skips, &jobs, &pubs, &flags),
          "v116 retire: the stats export reports 'no CP published' on host");
    Check(cp_sw == 0ull && flushes == 0ull && skips == 0ull && jobs == 0ull &&
              pubs == 0ull && flags == 0u,
          "v116 retire: every stats slot is zeroed before the export returns false");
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

INT32 main()
{
    AdapterCallsKit();
    PlatformDataLoader();
    ProbeDevicesOrder();
    InitOrder();
    StartGmuOrder();
    StartGmuFwTimeout();
    StartEngineOrder();
    StartEngineZapFails();
    TraceAndBreakpoint();
    BootArgsAndIo();
    A650SmmuStaticStart();
    A650SmmuSplitRouting();
    A650SmmuCb1Programming();
    A650SmmuCb1ProbeFailClosed();
    A650SmmuAsidWidthProbe();
    A650SmmuStopBothBanks();
    A650PtPoolChunks();
    A650SmmuPageTableOnDemand();
    A650SmmuPageTableMidMapExhaustion();
    A650SmmuLiveVerifyAndFaultDump();
    /* GAP-22 Phase 2：每进程地址空间 */
    A650SmmuProcVmAsidAllocator();
    A650SmmuSharedKernelSubtree();
    A650CpSameVmFastPath();
    A650CpCrossVmSwitching();
    A650CpDrainTimeoutFailClosed();
    A650BoArenaPerVmIsolation();
    A650SmmuTlbiAsidOnly();
    A650CpQuiesceDetach();
    A650SmmuProcVmCapacityAndChurn();
    /* v115 新特性回归 */
    A650SmmuMapExtentsVm();
    A650SmmuPageTableLut();
    A650CpWptrGmuLostFailsClosed();
    A650CpVmSwitchFence();
    A650BoArenaLookupMany();
    A650BoArenaMaintPins();
    A650MemoryRegions();
    A650LayoutContract();
    A650LogPolicyWaitFencePoll();
    A650BoArenaContract();
    A650BoArenaConcurrentMap();
    A650BoArenaBuildSpans();
    A650BoArenaLeaseContract();
    A650BoArenaReleaseAllFor();
    A650BoArenaSlotBounds();
    A650ArenaCapacityContract();
    A650PageTableContract();
    VtcrEncoding();
    A650CpPoisonLatch();
    A650CpAsyncSubmitReturnsImmediately();
    A650CpAsyncRingBusyDoesNotBurnSeq();
    A650CpAsyncStallTripsBreaker();
    A650CpRptrOutOfRangeFailsClosed();
    A650CpWptrFencedFailsInsteadOfOk();
    A650CpWaitFenceTimeoutUnready();
    A650CpFenceProgressUnready();
    A650IrqLifecycle();
    A650CpStatusReportsIrqCounters();
    /* v116（GPU Phase 2）：CP 环内切表 + SMMU P1 + manifest/状态页/退休去重 + trace */
    A650SmmuCpTableEncoding();
    A650CpInRingTableSwitch();
    A650CpTableSwitchProbe();
    A650SmmuLargePages();
    A650SmmuL3Reclaim();
    A650PtPoolPreGrow();
    A650BoArenaScopedManifest();
    A650StatusPageSeqlock();
    A650CpRetireDedup();
    TestTraceV116Events();
    PublishIrqStatsExport();
    TestDebugUtilV2();
    TestDebugTrace();
    if (failures) {
        std::printf("%d failure(s)\n", failures);
        return 1;
    }
    std::printf("gpu M0 host tests: ok\n");
    return 0;
}

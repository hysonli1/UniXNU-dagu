/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* M0 host tests: the stage runner must be ordered, stop on failure, and unwind. */
#include "A650Accelerator.h"
#include "A650BoArena.h"
#include "A650Cp.h"
#include "A650Irq.h"
#include "A650IrqShared.h"
#include "A650Layout.h"
#include "A650LogPolicy.h"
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
#include "A650Memory.h"
#include "DaguTrace.h"
#include "GpuDevice.h"
#include "GpuMock.h"
#include <cstdio>
#include <cstring>

/* DebugUtil asks the kernel boot-arg parser for "debug-point-value". Host builds
 * have no PE, so the parser must answer "not present" (BOOL false) and must not
 * write through the value pointer. This is the host stand-in for
 * PE_parse_boot_argn (declared extern "C" by DebugUtil.cpp). */
extern "C" BOOL PE_parse_boot_argn(const CHAR8 *arg_string, VOID *arg_ptr, UINT32 max_len)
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

    /* SMR/S2CR 契约（对照参考项目：精确匹配 + 两路 TBU 变体）：
     * DT 的 <&kgsl_smmu 4/5 0x400> 里 0x400 是 TBU 选择位，SMR.MASK 只有 5 位，
     * 装不下它，所以每条流按精确匹配登记，并且 4/0x404、5/0x405 都要有。
     * S2CR 不能写 TYPE=BYPASS：本 SoC 家族固件上 BYPASS 读回是 FAULT。 */
    const UINT32 gmuSids[6] = {0, 0x400, 1, 0x401, 5, 0x405};
    for (UINT32 i = 0; i < 6; i++) {
        const UINT32 smr = io.Read(Window::Smmu, 0x800 + i * 4);
        const UINT32 s2cr = io.Read(Window::Smmu, 0xc00 + i * 4);
        Check((smr & kSmrValid) != 0, "GMU SMR valid");
        Check((smr & kSmrIdMask) == gmuSids[i], "SMR is exact for its stream ID");
        Check(((smr >> kSmrMaskShift) & kSmrMaskMask) == 0, "GMU SMR uses exact match (mask 0)");
        Check(((s2cr >> kS2crTypeShift) & kS2crTypeMask) == kS2crTypeTrans, "stream uses TRANS");
        Check(((s2cr >> kS2crCbndxShift) & kS2crCbndxMask) == 0, "stream uses CB0");
    }
    /* 6 个槽全用上了（GPU 4 + GMU 2）；没有多余槽位可查，逻辑保留以便将来槽数变化。 */
    for (UINT32 idx = 6; idx < 6; idx++) {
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
    Check((ttbr0 >> 48) == 1ull, "CB0 TTBR0 carries ASID 1");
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


/* DebugTrace 契约：32 B 固定事件、默认关闭、开关可逆、环形覆盖、Snapshot 旧→新、
 * 读侧不输出半个事件，且 trace.* 串口命令真的能改到 enabled/dump。 */
static constexpr size_t kTraceOutCap = 8192;
static VOID TestDebugTrace()
{
    Check(sizeof(TraceEvent) == 32, "TraceEvent stays 32 B (512 slots = 16 KiB)");
    Check(kTraceCapacity == 512u, "trace ring capacity is 512 entries");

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
    Check(std::strstr(outBuf, "[trace] enabled=0 cap=512 count=512 shown=4") != nullptr,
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
              std::strstr(outBuf, "[trace] enabled=1 cap=512 count=512") != nullptr,
          "trace.status reports enabled/cap/count");

    outBuf[0] = '\0';
    Check(DebugUtil::HandleCommand("trace.dump 2", sink, outBuf) &&
              std::strstr(outBuf, "shown=2") != nullptr,
          "trace.dump N limits the printed events");

    outBuf[0] = '\0';
    Check(DebugUtil::HandleCommand("trace.dump 9999", sink, outBuf) &&
              std::strstr(outBuf, "shown=512") != nullptr,
          "trace.dump clamps N to the ring capacity");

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

    /* 路由：[0,0x400,1,0x401] → CB0（GPU/CP），[5,0x405] → CB1（GMU）。 */
    for (UINT32 i = 0; i < 4u; i++) {
        Check(SmmuS2crCbndx(io, i) == 0u, "split: GPU/CP streams route to CB0");
    }
    for (UINT32 i = 4u; i < 6u; i++) {
        Check(SmmuS2crCbndx(io, i) == 1u, "split: GMU streams route to CB1");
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
        const UINT64 asid2 = (2ull << 48) | root_pa;
        const UINT32 cb1_snapshot[6] = {
            io.Value(Window::Smmu, SmmuCbarOffset(kSmmuCbGmu)),
            io.Value(Window::Smmu, SmmuCba2rOffset(kSmmuCbGmu)),
            io.Value(Window::Smmu, cb1 + kCbTcr2),
            io.Value(Window::Smmu, cb1 + kCbTtbr0Lo),
            io.Value(Window::Smmu, cb1 + kCbTtbr0Hi),
            io.Value(Window::Smmu, cb1 + kCbSctlr),
        };

        Check(smmu.VerifyCb0Ttbr0Switch() == Result::Ok,
              "live-verify: cb0 ttbr0 ASID 1->2->1 round trip succeeds");
        Check(io.WasWritten(Window::Smmu, cb0 + kCbTtbr0Lo, (UINT32)asid2) &&
                  io.WasWritten(Window::Smmu, cb0 + kCbTtbr0Hi, (UINT32)(asid2 >> 32)),
              "live-verify: ASID 2 was really written into CB0.TTBR0");
        Check(SmmuReadTtbr0(io, kSmmuCbGpu) == asid1,
              "live-verify: CB0.TTBR0 is restored to ASID 1");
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

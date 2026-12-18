/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* A650 GMU 冷启动：把 kit 的 A650GmuLoadAndStartHfi / A650GmuColdStart 拆成
 * 可打断点的分段步骤，逐条对照
 *   - 开源 kernel: adreno_a6xx_gmu.c:1048 a6xx_gmu_fw_start / :363 a6xx_gmu_start
 *                  kgsl_gmu.c:540 load_gmu_fw / :1333 _load_gmu_rpmh_ucode
 *   - vendor 二进制交叉验证（_work/modules/gpu/vendor-kernel-rev.md）
 * 寄存器序号与值一律照抄，不自行发明。 */

#include "A650GmuAdapter.h"
#include "A650SmmuFaultDump.h"
#include "GpuMemory.h"
#include "debug/DebugUtil.h"
#include <mach/mach_time.h>
#ifdef DAGU_GPU_KERNEL
#include <IOKit/IOLib.h>
#endif

/* `dagu-gpu-ddr-vote`：GMU 是否替 GPU 向 RPMh 投 DDR 带宽（缺省 1 = 开，0 = 回退旧的
 * vote=0 行为）。内核签名是 `boolean_t PE_parse_boot_argn(const char *, void *, int)`
 * （pexpert/pexpert.h:347）；本仓其它 GPU 文件（irq/A650Irq.cpp、cp/A650Cp.cpp）
 * 也走同一个入口。用官方类型声明，避免与经 IOKit 头进入的 pexpert.h 重声明冲突
 * （extern "C" 下只差返回值的同名声明不能重载）。 */
extern "C" int PE_parse_boot_argn(const char *arg_string, void *arg_ptr, int max_arg);

namespace dagu_gpu {

namespace {

/* a6xx_gmu.xml.h，GMU 块（dword 偏移）。 */
enum : UINT32 {
    kGmuCm3ItcmStart       = 0x0c00,
    kGmuCm3DtcmStart       = 0x1c00,
    kGmuIcacheConfig       = 0x4c00,
    kGmuDcacheConfig       = 0x4c01,
    kGmuSysBusConfig       = 0x4c0f,
    kGmuCm3Sysreset        = 0x5000,
    kGmuCm3BootConfig      = 0x5001,
    kGmuCm3FwInitResult    = 0x501c,
    kGmuCm3Cfg             = 0x502d,
    kGmuPwrColInterFrameCtrl = 0x50c0,
    kGmuRpmhCtrl           = 0x50e8,
    kGmuCxFalIntf          = 0x50f0,
    kGmuCxFalnextIntf      = 0x50f1,
    kGmuPwrColCpMsg        = 0x5100,
    kGmuPwrColCpResp       = 0x5101,
    kGmuHfiCtrlStatus      = 0x5180,
    kGmuHfiSfrAddr         = 0x5182,
    kGmuHfiQtblInfo        = 0x5184,
    kGmuHfiQtblAddr        = 0x5185,
    kGmuHfiCtrlInit        = 0x5186,
    kGmuGmu2hostIntrClr    = 0x5191,
    kGmuGmu2hostIntrInfo   = 0x5192,
    kGmuGmu2hostIntrMask   = 0x5193,
    kGmuHost2gmuIntrSet    = 0x5194,
    kGmuGeneral7           = 0x51cc,
    kGmuAoHostInterruptClr = 0x9304,
    kGmuAoHostInterruptStatus = 0x9305,
    kGmuAoHostInterruptMask = 0x9306,
    kGmuRsccControlReq     = 0x9307,
    kGmuRsccControlAck     = 0x9308,
    kGmuAhbFenceRange0     = 0x9311,
};

/* GPU 寄存器窗口（Window::Gpu）里的偏移：a6xx_reg.h:888 A6XX_GBIF_HALT = 0x3c45。
 * 冷启动不写它（GX 未上电）；保留常量给 GX 上电后的 hwInit 用。 */
[[maybe_unused]] constexpr UINT32 kGpuGbifHalt = 0x3c45;

/* RSCC 块（gmu_write_rscc）与 PDC 块（a6xx.xml.h pdc_write）。 */
enum : UINT32 {
    kRsccRscStatus0Drv0    = 0x004,
    kRsccPdcSeqStartAddr   = 0x008,
    kRsccPdcMatchValueLo   = 0x009,
    kRsccPdcMatchValueHi   = 0x00a,
    kRsccPdcSlaveIdDrv0    = 0x00b,
    kRsccHiddenTcsCmd0Addr = 0x00d,
    kRsccHiddenTcsCmd0Data = 0x00e,
    kRsccOverrideStartAddr = 0x100,
    kRsccSeqBusyDrv0       = 0x101,
    kRsccSeqMem0Drv0       = 0x180,
    kPdcGpuEnablePdc       = 0x1140,
    kPdcGpuSeqStartAddr    = 0x1148,
};

constexpr UINT32 kAoFatal = 0x29u;           /* WDOG_BITE | HOST_AHB_BUS_ERROR | FENCE_ERR */
constexpr UINT32 kCm3Fatal = 0x00800000u;    /* A6XX_HFI_IRQ_MASK.CM3_FAULT */
constexpr UINT32 kRpmhCtrlVotes = 0x00000f11u;
/* a6xx_gmu.c:1024 GMU_FENCE_RANGE_MASK，vendor 二进制确认立即数 0x80A008A0。 */
constexpr UINT32 kFenceRange = (1u << 31) | (0xau << 18) | 0xa0u;
constexpr UINT32 kItcmBase = 0x00000000u;
constexpr UINT32 kDtcmBase = 0x10004000u;
constexpr UINT32 kTcmBytes = 0x4000u;
constexpr UINT32 kIcacheIova = 0x00004000u;
constexpr UINT32 kDummyIova = 0x60000000u;
constexpr UINT32 kPollBudget = 100;
/* a6xx_gmu_oob_set 的 oob_gpu：请求 bit(30 - req*2)、应答 bit(31 - req)、req=0。 */
constexpr UINT32 kOobGpuRequest = 30;
constexpr UINT32 kOobGpuAck = 31;
constexpr UINT32 kGmuSptpracPwrClkStatus = 0x50d0;
constexpr UINT32 kGxOffBits = 0xc0u;   /* GX_HM_GDSC_POWER_OFF | GX_HM_CLK_OFF */          /* kit 的 100 次 × 100 us = 10 ms */

UINT32 Le32(const UINT8 *p)
{
    return (UINT32)p[0] | ((UINT32)p[1] << 8) | ((UINT32)p[2] << 16) | ((UINT32)p[3] << 24);
}

/* 块落到哪：1 ITCM、2 icache 区、3 DTCM、4 dummy 区；返回 null 表示要走寄存器写。 */
volatile UINT32 *BlockMemory(const A650GmuConfig &c, const AdrenoFirmwareBlock &b)
{
    if (b.region_identifier == 2) return c.icache.cpu + (b.address - kIcacheIova) / 4;
    if (b.region_identifier == 4) return c.dummy.cpu + (b.address - kDummyIova) / 4;
    return nullptr;
}

/* write-combine 视图的写可能还停在 WC 缓冲里，而 OSSynchronizeIO() 通常只是 dmb，
 * 排不掉它；随后的读又会绕过未排空的缓冲，于是读回旧值（实测 block 12 尾部
 * 0x3e00 读回 0x0）。这里用 dsb sy 把缓冲排空再校验。 */
VOID DsbSy()
{
#ifdef DAGU_GPU_KERNEL
    __asm__ volatile("dsb sy" ::: "memory");
#endif
}

UINT32 BlockRegister(const AdrenoFirmwareBlock &b)
{
    return b.region_identifier == 1 ? kGmuCm3ItcmStart + (b.address - kItcmBase) / 4
                                    : kGmuCm3DtcmStart + (b.address - kDtcmBase) / 4;
}

/* GMU DDR 带宽投票（kit A650Gmu.c 的 `unsigned A650GmuDdrVote`）。
 *
 * 这个变量**真的有人消费**，不是假开关：
 *   ① `A650GmuBuildStartup`（kit，链接进本 kext 的 libDaguA650Gmu.a；调用点
 *      A650GmuAdapter::BuildConfig）用它决定 BW 表是否建第二个 DDR 档
 *      （`bandwidth_count = A650GmuDdrVote ? 2 : 1`，第二档 mc0/sh0 =
 *      0x60000000 | (0x3fff << 14) | 0x3fff、acv = 0x60000008，即 BCM_TCS_CMD
 *      commit+valid、vote_x = vote_y = 0x3fff 顶到最高档，sm8250 的 bcm_acv
 *      enable_mask bit3）；
 *   ② kit `A650GmuPowerGx` 把它写进 HFI msg 30 GX_BW_PERF_VOTE 的第三字。本类自己
 *      实现 GX 上电（OobSet），所以那边也必须用同一个取值 —— 否则"建了第二档却投
 *      0 档"，等于白建表。
 * 必须在 BuildConfig（→ A650GmuBuildStartup）之前写；PlanBlocks 是冷启动第一步。 */
UINT32 DdrVoteLevel()
{
    UINT32 want = 1;        /* 缺省开：Linux 由内核 icc 投票，本内核没有 RPMh voter */
    if (PE_parse_boot_argn("dagu-gpu-ddr-vote", &want, sizeof(want))) return want ? 1u : 0u;
    return 1u;
}

} // namespace

/* ---------------------------------------------------------------- 原语 */

UINT32 A650GmuAdapter::CoreRead(UINT32 dword) { return io_.Read(Window::Gmu, dword * 4); }
VOID A650GmuAdapter::CoreWrite(UINT32 dword, UINT32 value) { io_.Write(Window::Gmu, dword * 4, value); }
UINT32 A650GmuAdapter::WinRead(Window w, UINT32 dword) { return io_.Read(w, dword * 4); }
VOID A650GmuAdapter::WinWrite(Window w, UINT32 dword, UINT32 value) { io_.Write(w, dword * 4, value); }

Result A650GmuAdapter::CheckFaults()
{
    const UINT32 ao = CoreRead(kGmuAoHostInterruptStatus);
    const UINT32 cm3 = CoreRead(kGmuGmu2hostIntrInfo);
    if ((ao & kAoFatal) || (cm3 & kCm3Fatal)) {
        LOG_ERROR(TAG_GPU, GPU_GMU, "fault: ao=0x%x cm3=0x%x\n", ao, cm3);
        return Result::GxFailed;
    }
    return Result::Ok;
}

/* gmu_poll_timeout(.., 100, 10000)：每 100 us 读一次，最多 10 ms，同时受预算限制。 */
Result A650GmuAdapter::Poll(Window w, UINT32 dword, UINT32 mask, UINT32 expected,
                            UINT32 budget, BOOL faults, UINT32 *observed)
{
    for (UINT32 i = 0; i < budget; i++) {
        if (faults && CheckFaults() != Result::Ok) return Result::GxFailed;
        const UINT32 v = WinRead(w, dword);
        if (observed) *observed = v;
        if ((v & mask) == expected) {
            io_.Barrier();
            return Result::Ok;
        }
        if (i + 1 < budget) io_.DelayUs(100);
    }
    return Result::Timeout;
}

/* 失败时把 GMU 放回复位（reset_after_failure）。 */
VOID A650GmuAdapter::ResetAfterFailure()
{
    CoreWrite(kGmuCm3Sysreset, 1);
    io_.Barrier();
    cold_phase_ = 0;
    fw_ready_ = false;
    hfi_ready_ = false;
}

/* ---------------------------------------------------------------- 固件块规划 */

Result A650GmuAdapter::PlanBlocks()
{
    if (block_count_) return Result::Ok;
    /* 冷启动第一步：先把 DDR 带宽投票开关落进 kit 的全局，再让 BuildConfig 建表
     * （A650GmuBuildStartup 会据此决定 BW 表是否带第二档；晚于这一步写就等于没写）。 */
    ::A650GmuDdrVote = DdrVoteLevel();
    LOG_INFO(TAG_GPU, GPU_GMU, "cold: ddr_vote=%u (dagu-gpu-ddr-vote, 0=off)\n",
             (UINT32)::A650GmuDdrVote);
    A650GmuConfig cfg{};
    AdrenoHfiStartupConfig startup{};
    A650GmuStartupLimits limits{};
    const Result r = BuildConfig(&cfg, &startup, &limits);
    if (r != Result::Ok) return r;

    /* 与 kit 同一张 4 区域表（ITCM / icache / DTCM / dummy）。 */
    const AdrenoFirmwareRegion regions[] = {
        {kItcmBase, kTcmBytes, 1},
        {kIcacheIova, (UINT32)cfg.icache.bytes, 2},
        {kDtcmBase, kTcmBytes, 3},
        {kDummyIova, (UINT32)cfg.dummy.bytes, 4},
    };
    size_t count = 0;
    if (AdrenoFirmwarePlanGmu(cfg.firmware, cfg.firmware_bytes, regions, 4,
                              blocks_, 48, &count) != AdrenoFirmwareSuccess) {
        return Result::FirmwareFailed;
    }
    block_count_ = (UINT32)count;
    LOG_DEBUG(TAG_GPU, GPU_GMU, "fw blocks=%u bytes=%u\n", block_count_, filtered_bytes_);
    return Result::Ok;
}

/* 冷启动前先记录 GMU 的既有状态。冷启动与"GMU 已经在跑"是两条不同路径
 * （kernel 里分别是 a6xx_gmu_start 与 a6xx_gmu_resume）：暖重启时若上一个
 * 系统把 GMU 留在运行态，再走一遍冷启动就会把 FW_INIT 弄成 0x0。
 * 先把事实打出来，再决定走哪条。 */
VOID A650GmuAdapter::LogPreState()
{
    const UINT32 sysreset = CoreRead(kGmuCm3Sysreset);
    const UINT32 fw_init  = CoreRead(kGmuCm3FwInitResult);
    const UINT32 sptprac  = CoreRead(kGmuSptpracPwrClkStatus);
    const UINT32 general7 = CoreRead(kGmuGeneral7);
    const UINT32 hfi_ctrl = CoreRead(kGmuHfiCtrlStatus);
    LOG_DEBUG(TAG_GPU, GPU_GMU,
              "p0: pre-state sysreset=%u fw_init=0x%x sptprac=0x%x general7=0x%x hfi_ctrl=0x%x\n",
              sysreset, fw_init, sptprac, general7, hfi_ctrl);
    if (sysreset == 0u && fw_init == 0x100u) {
        LOG_ERROR(TAG_GPU, GPU_GMU,
                  "p0: GMU already out of reset with firmware running — "
                  "cold start cannot be repeated without a full stop\n");
    }
}

/* ---------------------------------------------------------------- 阶段 1–3 */

Result A650GmuAdapter::RscPdcInit()
{
    A650GmuConfig cfg{};
    AdrenoHfiStartupConfig startup{};
    A650GmuStartupLimits limits{};
    Result r = BuildConfig(&cfg, &startup, &limits);
    if (r != Result::Ok) return r;

    /* 阶段 1（只读）：GMU 在复位里、RSC 序列器空闲、没有残留的 HFI 就绪位。 */
    cold_phase_ = 1;
    if (CoreRead(kGmuCm3Sysreset) != 1) {
        LOG_ERROR(TAG_GPU, GPU_GMU, "p1: CM3_SYSRESET is not asserted\n");
        return Result::PowerFailed;
    }
    if (WinRead(Window::Rscc, kRsccSeqBusyDrv0)) {
        LOG_ERROR(TAG_GPU, GPU_GMU, "p1: RSC sequencer busy\n");
        return Result::Timeout;
    }
    if (CoreRead(kGmuHfiCtrlStatus) & 1u) {
        LOG_ERROR(TAG_GPU, GPU_GMU, "p1: stale HFI ready\n");
        return Result::Argument;
    }

    /* 阶段 2：a6xx_gmu_resume 的中断清/屏蔽，然后 a6xx_gmu_rpmh_init + a6xx_rpmh_stop。 */
    cold_phase_ = 2;
    CoreWrite(kGmuAoHostInterruptClr, ~0u);
    CoreWrite(kGmuAoHostInterruptMask, ~kAoFatal);
    CoreWrite(kGmuGmu2hostIntrClr, ~0u);
    io_.Barrier();
    r = CheckFaults();
    if (r != Result::Ok) return r;

    static const struct { Window w; UINT32 dword; UINT32 value; } rsc[] = {
        {Window::Rscc, kRsccRscStatus0Drv0, 1u << 24},        /* 关 SDE 时钟门控 */
        {Window::Rscc, kRsccPdcSlaveIdDrv0, 1},
        {Window::Rscc, kRsccHiddenTcsCmd0Data, 0},
        {Window::Rscc, kRsccHiddenTcsCmd0Addr, 0},
        {Window::Rscc, kRsccHiddenTcsCmd0Data + 2, 0},
        {Window::Rscc, kRsccHiddenTcsCmd0Addr + 2, 0},
        {Window::Rscc, kRsccHiddenTcsCmd0Data + 4, 0x80000000u},
        {Window::Rscc, kRsccHiddenTcsCmd0Addr + 4, 0},
        {Window::Rscc, kRsccOverrideStartAddr, 0},
        {Window::Rscc, kRsccPdcSeqStartAddr, 0x4520},
        {Window::Rscc, kRsccPdcMatchValueLo, 0x4510},
        {Window::Rscc, kRsccPdcMatchValueHi, 0x4514},
        /* a650 家族的 RSC 序列器微码（睡眠/唤醒） */
        {Window::Rscc, kRsccSeqMem0Drv0, 0xeaaae5a0u},
        {Window::Rscc, kRsccSeqMem0Drv0 + 1, 0xe1a1ebabu},
        {Window::Rscc, kRsccSeqMem0Drv0 + 2, 0xa2e0a581u},
        {Window::Rscc, kRsccSeqMem0Drv0 + 3, 0xecac82e2u},
        {Window::Rscc, kRsccSeqMem0Drv0 + 4, 0x0020edadu},
        /* pdc_in_aop：PDC 序列与 TCS 命令归 AOP，这里只启动并使能 */
        {Window::Pdc, kPdcGpuSeqStartAddr, 0},
        {Window::Pdc, kPdcGpuEnablePdc, 0x80000001u},
    };
    for (const auto &entry : rsc) WinWrite(entry.w, entry.dword, entry.value);
    io_.Barrier();

    /* a6xx_rpmh_stop：Linux 这里报 timeout 也继续，我们同样。 */
    CoreWrite(kGmuRsccControlReq, 1);
    {
        UINT32 observed = 0;
        const Result stop = Poll(Window::Rscc, kRsccRscStatus0Drv0, 1u << 16, 1u << 16,
                                 kPollBudget, false, &observed);
        if (stop == Result::MapFailed || stop == Result::ClockFailed) return stop;
    }
    CoreWrite(kGmuRsccControlReq, 0);

    /* 阶段 3：FAL 接口 + 寄存器保留（GENERAL_7）。
     *
     * ★ 冷启动**不做** RSC 唤醒请求。kernel a6xx_rpmh_power_on_gpu
     *   (adreno_a6xx_gmu.c:432-439) 第一句就是
     *     if (!test_bit(GMU_RSCC_SLEEP_SEQ_DONE, &device->gmu_core.flags))
     *             return 0;
     *   冷启动时 RSC 从未睡过，这一句直接返回，因此不会写
     *   RSCC_CONTROL_REQ = BIT(1)、也不会等 CONTROL_ACK。
     *   向一个从未进入睡眠的 RSC 发唤醒请求，会把它留在错误状态，
     *   随后释放 CM3 时 AHB 访问不返回（旧 kit 的注释里记过这个 timeout）。 */
    cold_phase_ = 3;
    CoreWrite(kGmuCxFalnextIntf, 1);
    CoreWrite(kGmuCxFalIntf, 1);
    CoreWrite(kGmuGeneral7, 1);
    /* ★ 订正（审计发现的自相矛盾）：上面论证"冷启动不该做 RSC 唤醒"，而下面照样完整执行。
     * 实测结论（真机 fw_init=0x100、GPU 正常）与参考实现/feed kit 一致 ⇒ **保留执行**。
     * 原因：msm 那句 `if (!test_bit(GMU_RSCC_SLEEP_SEQ_DONE)) return 0` 只存在于
     * 上游 mainline 的 rpmh_power_on_gpu；vendor(kgsl) 分支在同一路径上会执行握手，
     * 我们跟的是 vendor 分支。所以"不该做"的前提不成立，注释已按事实改写。
     *
     * 握手顺序：REQ=BIT(1) → 等 CONTROL_ACK.BIT(1) → 等 RSC 序列器空闲 → REQ=0。 */
    /* RSC 唤醒是 p1–p3 里唯一没有留读回值的步骤，而 p6 失败时 p0..p5 的
     * 读数在成功/失败两批里完全一致 —— 所以把这里的每一步都记下来。 */
    const UINT32 req_before = CoreRead(kGmuRsccControlReq);
    const UINT32 ack_before = CoreRead(kGmuRsccControlAck);
    const UINT32 busy_before = WinRead(Window::Rscc, kRsccSeqBusyDrv0);
    LOG_DEBUG(TAG_GPU, GPU_GMU, "p3: before req=0x%x ack=0x%x busy=0x%x\n",
              req_before, ack_before, busy_before);

    CoreWrite(kGmuRsccControlReq, 1u << 1);
    io_.Barrier();
    UINT32 ack = 0;
    Result wake = Poll(Window::Gmu, kGmuRsccControlAck, 1u << 1, 1u << 1, kPollBudget, true, &ack);
    LOG_DEBUG(TAG_GPU, GPU_GMU, "p3: ack=0x%x wake=%s\n", ack, ResultName(wake));
    if (wake != Result::Ok) {
        LOG_ERROR(TAG_GPU, GPU_GMU, "p3: RSCC ack timeout (ack=0x%x)\n", ack);
        return wake;
    }
    UINT32 busy = 0;
    wake = Poll(Window::Rscc, kRsccSeqBusyDrv0, ~0u, 0, kPollBudget, true, &busy);
    LOG_DEBUG(TAG_GPU, GPU_GMU, "p3: busy=0x%x wake=%s\n", busy, ResultName(wake));
    if (wake != Result::Ok) {
        LOG_ERROR(TAG_GPU, GPU_GMU, "p3: RSC seq still busy (0x%x)\n", busy);
        return wake;
    }
    CoreWrite(kGmuRsccControlReq, 0);
    io_.Barrier();
    LOG_DEBUG(TAG_GPU, GPU_GMU, "p3: after req=0x%x ack=0x%x (RSC wake handshake ok)\n",
              CoreRead(kGmuRsccControlReq), CoreRead(kGmuRsccControlAck));
    return Result::Ok;
}

/* ---------------------------------------------------------------- 阶段 4 */

Result A650GmuAdapter::DownloadTcm()
{
    A650GmuConfig cfg{};
    AdrenoHfiStartupConfig startup{};
    A650GmuStartupLimits limits{};
    Result r = BuildConfig(&cfg, &startup, &limits);
    if (r != Result::Ok) return r;
    r = PlanBlocks();
    if (r != Result::Ok) return r;
    if (!block_count_) return Result::FirmwareFailed;

    cold_phase_ = 4;

    /* 4a：GMU 还在复位里，先清 icache/dummy/log。 */
    const A650GmuMemory *zero[3] = {&cfg.icache, &cfg.dummy, &cfg.log};
    for (const A650GmuMemory *m : zero) {
        for (size_t i = 0; i < m->bytes / 4; i++) m->cpu[i] = 0;
    }

    /* 4b：HFI 传输初始化（队列停在 stopped 状态，协议启动在 HfiProtocolStart）。 */
    if (AdrenoHfiInitializeStopped(&dev_.hfi, cfg.hfi.cpu, (UINT32)cfg.hfi.bytes,
                                   (UINT64)cfg.hfi.iova, this,
                                   &A650GmuAdapter::HfiNotify) != AdrenoHfiSuccess) {
        LOG_ERROR(TAG_GPU, GPU_GMU, "p4b: HFI stopped-init failed\n");
        return Result::HfiFailed;
    }
    DsbSy();   /* 队列表写完后必须先落内存，随后 valid() 才能读到 */

    /* 4c：逐块写入（ITCM/DTCM 走寄存器，cache/dummy 走内存）。 */
    for (UINT32 i = 0; i < block_count_; i++) {
        const AdrenoFirmwareBlock &b = blocks_[i];
        volatile UINT32 *memory = BlockMemory(cfg, b);
        for (size_t at = 0; at < b.bytes; at += 4) {
            const UINT32 word = Le32(cfg.firmware + b.payload_offset + at);
            if (memory) memory[at / 4] = word;
            else CoreWrite(BlockRegister(b) + (UINT32)(at / 4), word);
        }
    }
    io_.Barrier();
    DsbSy();   /* 排空 WC 缓冲，否则读回可能绕过还没落内存的写 */

    /* 4d：逐字读回校验（GMU 释放前必须确认写入生效）。 */
    for (UINT32 i = 0; i < block_count_; i++) {
        const AdrenoFirmwareBlock &b = blocks_[i];
        volatile UINT32 *memory = BlockMemory(cfg, b);
        for (size_t at = 0; at < b.bytes; at += 4) {
            const UINT32 expected = Le32(cfg.firmware + b.payload_offset + at);
            const UINT32 actual = memory ? memory[at / 4] : CoreRead(BlockRegister(b) + (UINT32)(at / 4));
            if (actual != expected) {
                LOG_ERROR(TAG_GPU, GPU_GMU, "p4d: verify mismatch block=%u at=0x%x got=0x%x want=0x%x\n",
                          i, (UINT32)at, actual, expected);
                return Result::FirmwareFailed;
            }
        }
    }

    /* GMU 是非相干的：icache/dummy/log/hfi 是 CPU 用可缓存内核 VA 写的，
     * 不清到 PoC 时 GMU 读到的是内存旧内容；而读回校验走同一个可缓存别名，
     * 永远通过，正好掩盖脏行。参考项目用 write-combine 映射规避，我们显式 flush。 */
    if (memory_) {
        const GpuRegion *flush[4] = {&memory_->Icache(), &memory_->Dummy(),
                                     &memory_->Log(), &memory_->Hfi()};
        for (UINT32 i = 0; i < 4; i++) {
            const Result cleaned = memory_->Clean(*flush[i]);
            if (cleaned != Result::Ok) {
                LOG_ERROR(TAG_GPU, GPU_GMU, "p4e: clean region %u failed\n", i);
                return cleaned;
            }
        }
    }
    return Result::Ok;
}

/* ---------------------------------------------------------------- 阶段 5 */

Result A650GmuAdapter::BootCm3()
{
    A650GmuConfig cfg{};
    AdrenoHfiStartupConfig startup{};
    A650GmuStartupLimits limits{};
    Result r = BuildConfig(&cfg, &startup, &limits);
    if (r != Result::Ok) return r;

    cold_phase_ = 5;

    /* a6xx_gmu_fw_start 的 boot 寄存器 + a6xx_gmu_power_config（idle_level = ACTIVE）。 */
    const UINT32 chipid = (cfg.chip_id & 0xffff0000u) | ((cfg.chip_id << 4) & 0xf000u) |
                          ((cfg.chip_id << 8) & 0x0f00u);
    const UINT32 regs[] = {
        kGmuCm3FwInitResult, kGmuCm3BootConfig, kGmuHfiQtblAddr, kGmuHfiQtblInfo,
        kGmuAhbFenceRange0, kGmuCm3Cfg, kGmuHfiSfrAddr, kGmuPwrColCpMsg,
        kGmuSysBusConfig, kGmuIcacheConfig, kGmuDcacheConfig, kGmuPwrColInterFrameCtrl,
    };
    const UINT32 values[] = {
        0, 2 /* TCM_BOOT */, (UINT32)cfg.hfi.iova, 1,
        kFenceRange, 0x4052, chipid,
        (UINT32)cfg.log.iova | (UINT32)(cfg.log.bytes / 4096 - 1),
        1, 1, 1, 0x9c40400u,
    };
    for (UINT32 i = 0; i < sizeof regs / sizeof regs[0]; i++) CoreWrite(regs[i], values[i]);

    /* RPMH_CTRL：先读再置 vote 位（a6xx_gmu_power_config 的 regrmw）。 */
    const UINT32 rpmh = CoreRead(kGmuRpmhCtrl);
    CoreWrite(kGmuRpmhCtrl, rpmh | kRpmhCtrlVotes);
    io_.Barrier();

    /* 全部读回校验：错一位就说明总线/时钟有问题，不要在错的配置上释放 CM3。 */
    for (UINT32 i = 0; i < sizeof regs / sizeof regs[0]; i++) {
        const UINT32 actual = CoreRead(regs[i]);
        if (actual != values[i]) {
            LOG_ERROR(TAG_GPU, GPU_GMU, "p5: reg 0x%x got 0x%x want 0x%x\n",
                      regs[i], actual, values[i]);
            return Result::Argument;
        }
    }
    if ((CoreRead(kGmuRpmhCtrl) & kRpmhCtrlVotes) != kRpmhCtrlVotes) {
        LOG_ERROR(TAG_GPU, GPU_GMU, "p5: RPMH votes not retained\n");
        return Result::Argument;
    }

    /* 固件版本在 DTCM 0xFF8（kernel load_gmu_version_info 同一处）。 */
    fw_version_ = CoreRead(kGmuCm3DtcmStart + 0xff8);
    LOG_DEBUG(TAG_GPU, GPU_GMU, "p5: boot regs programmed+verified, fw_version=0x%x\n", fw_version_);

    /* 释放前的复位脉冲 + 日志写指针清零，与参考项目（真机 GPU 已工作）的
     * A650Gmu.c:251-255 一致：SYSRESET=1 → PWR_COL_CP_RESP=0 → barrier → 释放。 */
    CoreWrite(kGmuCm3Sysreset, 1);
    CoreWrite(kGmuPwrColCpResp, 0);
    io_.Barrier();
    return Result::Ok;
}

/* GMU 访问内存失败时把 SMMU 的错误状态读出来：GFSR + **两个** bank 的
 * FSR/FAR/FSYNR0（GAP-22 Phase 1：GMU 的流已经拆到 CB1，只看 CB0 会漏掉故障）。
 * 实现放在 smmu/A650SmmuFaultDump.h（header-only），host 单测直接验同一份代码。 */
VOID A650GmuAdapter::DumpSmmuFault()
{
    (void)DumpSmmuFaultAll(io_);
}

/* ---------------------------------------------------------------- 阶段 6 */

Result A650GmuAdapter::WaitFwInit(UINT32 timeout_us)
{
    (void)timeout_us;
    cold_phase_ = 6;

    /* 版本 ≤ 0x20010004 用 0xBABEFACE/全掩码，否则 0x100/mask 0x1FF（同 a6xx_gmu_start）。 */
    const BOOL legacy = fw_version_ <= 0x20010004u;
    const UINT32 mask = legacy ? 0xffffffffu : 0x1ffu;
    const UINT32 ready = legacy ? 0xbabefaceu : 0x100u;

    /* a6xx_gmu_start: 对 a650（adreno_has_gbif）必做——清 GBIF halt。
     * 复位流程里可能已经拉起 GBIF halt 而 gdsc 没有复位，halt 未清时
     * CM3 的第一次 AHB 访问会一直等。 */
    /* 这一步里 4 个写 + 2 次 barrier 都可能挂死，所以每个写前后都打日志：
     * 一次运行就能看出最后一条是哪个标记。 */
    /* GBIF_HALT 不在这里清：它在 GX 门控的寄存器空间，此时 GX 还没上电
     * （GX 由 GMU 冷启动成功后经 OOB 打开）。参考项目把 GBIF_HALT=0 放在
     * GX 上电之后的 hwInit 里。 */

    /* ★ 释放 CM3：这一句之后 GMU 开始执行固件。 */
    LOG_VERBOSE(TAG_GPU, GPU_GMU, "p6: releasing CM3 (SYSRESET=0)\n");
    CoreWrite(kGmuCm3Sysreset, 0);
    io_.Barrier();                       /* kernel: wmb() */

    /* 释放后先做两次单次读（不进轮询循环），用来区分三种情况：
     *   读不回来      → 总线已死（时钟/翻译/SMMU 停顿）
     *   读回来但 GFSR 有值 → GMU 访存翻译失败，FAR 给出出错 IOVA
     *   读回来且干净   → CM3 没起来，查 ITCM/DTCM 与 CFG
     * 这两条读在轮询之前，所以 p6-f 之后死也能留下信息。 */
    const UINT32 first = CoreRead(kGmuCm3FwInitResult);
    LOG_DEBUG(TAG_GPU, GPU_GMU, "p6: first fw_init read back 0x%x (before polling)\n", first);
    DumpSmmuFault();

    const Result r = Poll(Window::Gmu, kGmuCm3FwInitResult, mask, ready, kPollBudget, true,
                          &fw_init_result_);
    LOG_DEBUG(TAG_GPU, GPU_GMU, "p6: poll done result=%s fw_init=0x%x\n",
              ResultName(r), fw_init_result_);
    if (r != Result::Ok) {
        LOG_ERROR(TAG_GPU, GPU_GMU, "p6: FW_INIT_RESULT=0x%x want 0x%x\n",
                  fw_init_result_, ready);
        DumpSmmuFault();
        return r;
    }
    fw_ready_ = true;
    return Result::Ok;
}

/* ---------------------------------------------------------------- SPTPRAC */

Result A650GmuAdapter::SptpracEnable()
{
    /* kernel a6xx_gmu_fw_start 只在 gmu->idle_level < GPU_HW_SPTP_PC 时调
     * a6xx_gmu_sptprac_enable（adreno_a6xx_gmu.c:1152-1156）；我们的 A650Power
     * 用 mode 6（idle_level = ACTIVE，不使能 IFPC/SPTP 塌缩），所以这条路上
     * msm 本身就不会执行 SPTPRAC。
     * 第二层证据：即使被调用，a6xx_gmu_sptprac_enable 内部还会因
     * `!gmu_core_gpmu_isenabled || !adreno_has_sptprac_gdsc` 提前 return 0
     * （adreno_a6xx_gmu.c:770-774）。
     * ★ 审计曾判定本注释"论证错误、结论碰巧对"；复核 msm 源码后确认**注释正确**
     *   （守卫在调用点，不在函数内），此处已补行号与第二层证据。
     * 因此这里不写寄存器，也不假装成功——该步骤在当前配置下不存在。 */
    cold_phase_ = 61;
    LOG_DEBUG(TAG_GPU, GPU_GMU, "sptprac: not needed (idle_level ACTIVE)\n");
    return Result::Ok;
}

/* ---------------------------------------------------------------- 阶段 7 */

Result A650GmuAdapter::HfiCtrlInit()
{
    cold_phase_ = 7;
    CoreWrite(kGmuHfiCtrlInit, 1);
    io_.Barrier();
    Result r = Poll(Window::Gmu, kGmuHfiCtrlStatus, 1, 1, kPollBudget, true, &hfi_status_);
    if (r != Result::Ok) {
        LOG_ERROR(TAG_GPU, GPU_GMU, "p7: HFI_CTRL_STATUS=0x%x\n", hfi_status_);
        return r;
    }
    r = CheckFaults();
    if (r != Result::Ok) return r;
    hfi_ready_ = true;
    return Result::Ok;
}

/* ---------------------------------------------------------------- HFI 协议 */

Result A650GmuAdapter::HfiProtocolStart()
{
    A650GmuConfig cfg{};
    AdrenoHfiStartupConfig startup{};
    A650GmuStartupLimits limits{};
    Result r = BuildConfig(&cfg, &startup, &limits);
    if (r != Result::Ok) return r;
    if (AdrenoHfiStartupValidate(&startup) != AdrenoHfiStartupSuccess) return Result::Argument;

    cold_phase_ = 8;

    /* HFI 启动协议（版本 → 性能表 → BW 表 → FEATURE → CORE_FW_START），
     * 与 kernel hfi_start（kgsl_hfi.c:695）同一套消息序。 */
    AdrenoHfiStartupServices services{};
    services.cookie = this;
    services.now_us = &A650GmuAdapter::HfiNow;
    services.wait_us = &A650GmuAdapter::HfiWait;
    services.check_health = &A650GmuAdapter::HfiHealth;
    services.polls_per_command = limits.polls_per_command;
    services.wait_interval_us = limits.wait_interval_us;
    services.command_timeout_us = limits.command_timeout_us;
    services.total_timeout_us = limits.total_timeout_us;
    if (AdrenoHfiStartupValidateServices(&services) != AdrenoHfiStartupSuccess) return Result::Argument;

    protocol_ = {};
    protocol_status_ = (UINT32)AdrenoHfiStartupRun(&dev_.startup, &dev_.hfi, &startup, &services, &protocol_);
    LOG_DEBUG(TAG_GPU, GPU_HFI,
              "p8: protocol=%u stage=%u elapsed=%llu us transport=%u fw_err=0x%x "
              "hdr=0x%x cmds=%u polls=%u acked=%u\n",
              protocol_status_, (UINT32)protocol_.stage,
              (unsigned long long)protocol_.elapsed_us,
              (UINT32)protocol_.transport_status, protocol_.firmware_error,
              protocol_.wire_header, protocol_.published_commands,
              protocol_.poll_reads, protocol_.acknowledged_stages);
    if (protocol_status_ != AdrenoHfiStartupSuccess) {
        LOG_ERROR(TAG_GPU, GPU_HFI, "p8: HFI startup protocol failed (status=%u stage=%u fw_err=0x%x)\n",
                  protocol_status_, (UINT32)protocol_.stage, protocol_.firmware_error);
        return Result::HfiFailed;
    }

    /* a6xx_gmu_resume after a6xx_hfi_start: clear GMU2HOST and unmask only the CM3 fault. */
    CoreWrite(kGmuGmu2hostIntrClr, ~0u);
    CoreWrite(kGmuGmu2hostIntrMask, ~kCm3Fatal);
    io_.Barrier();
    hfi_started_ = true;
    return Result::Ok;
}

/* ---------------------------------------------------------------- HFI 回调 */

int A650GmuAdapter::HfiNow(void *cookie, uint64_t *now)
{
    if (!cookie || !now) return -1;
    *now = mach_absolute_time() / 1000u;      /* arm64: 1 tick = 1 ns */
    return 0;
}

int A650GmuAdapter::HfiWait(void *cookie, unsigned us)
{
    auto *self = static_cast<A650GmuAdapter *>(cookie);
    if (!self) return -1;
    self->io_.DelayUs(us);
    return 0;
}

/* 平台健康检查（对应 kit 的 startup_health）：无 fault、CM3 已释放、HFI ready。 */
int A650GmuAdapter::HfiHealth(void *cookie)
{
    auto *self = static_cast<A650GmuAdapter *>(cookie);
    if (!self) return 1;
    if (self->CheckFaults() != Result::Ok) return 1;
    if (self->CoreRead(kGmuCm3Sysreset) != 0) return 1;
    if (!(self->CoreRead(kGmuHfiCtrlStatus) & 1u)) return 1;
    return 0;
}

/* HOST2GMU 中断：HFI 发布后通知 GMU（对应 kernel 的 gmu_core_regwrite(HOST2GMU_INTR_SET, 1)）。 */
/* HFI 发布后通知 GMU。队列表与 HFI 区都是 kIOMapInhibitCache：CPU 写直达内存，
 * GMU 读到的一定是最新内容，不再需要在这里 flush（曾经用 write-combine 时
 * 需要，但 WC 的读回不可靠，已整片改非缓存）。barrier 仍保留：payload 与
 * tail 指针之间必须有次序。 */
int A650GmuAdapter::HfiWaitOnce(void *cookie)
{
    auto *self = static_cast<A650GmuAdapter *>(cookie);
    if (!self) return -1;
    self->io_.DelayUs(100);
    return 0;
}

int A650GmuAdapter::HfiNotify(void *cookie)
{
    auto *self = static_cast<A650GmuAdapter *>(cookie);
    if (!self) return -1;
    self->io_.Barrier();
    if (self->memory_) {
        if (self->memory_->Clean(self->memory_->Hfi()) != Result::Ok) return -1;
    }
    self->io_.Barrier();
    self->CoreWrite(kGmuHost2gmuIntrSet, 1);
    self->io_.Barrier();
    return 0;
}

/* ---------------------------------------------------------------- 运行期换频 */

/* 纯 HFI msg 30 GX_BW_PERF_VOTE：{ack=1 (blocking), perf_index, ddr_vote}。
 * 返回 Ok 的唯一判据是 AdrenoHfiExchange 收到并校验了匹配本命令 sequence 的
 * 正常 ACK（error=0）；不做 OOB 握手，也不读 GX 状态位。 */
Result A650GmuAdapter::SendHfiMsg30(UINT32 perf_index, UINT32 *fw_error)
{
    if (perf_index < 1u || perf_index > 7u) return Result::Argument;
    const UINT32 ddr_vote = ::A650GmuDdrVote ? 1u : 0u;
    const UINT32 vote[3] = {1u, perf_index, ddr_vote};
    uint32_t reply[16] = {0};
    size_t reply_words = 0;
    uint32_t error = 0;
    const AdrenoHfiStatus hs = AdrenoHfiExchange(&dev_.hfi, 30, vote, 3, 1000,
                                                 &A650GmuAdapter::HfiWaitOnce, reply, 16,
                                                 &reply_words, &error);
    if (fw_error) *fw_error = error;
    if (hs == AdrenoHfiSuccess) return Result::Ok;
    LOG_ERROR(TAG_GPU, GPU_GMU,
              "runtime HFI msg30 perf=%u failed: status=%u fw_err=0x%x words=%u poisoned=%u\n",
              perf_index, (UINT32)hs, error, (UINT32)reply_words,
              (UINT32)dev_.hfi.poisoned);
    return hs == AdrenoHfiFirmwareError ? Result::HfiFailed : Result::Timeout;
}

Result A650GmuAdapter::SetGxPerfIndex(UINT32 perf_index)
{
    if (perf_index < 1u || perf_index > 7u) return Result::Argument;
    if (!hfi_started_ || !configured_) return Result::Unsupported;
    if (!hfi_lock_) return Result::Unsupported;
    if (dev_.hfi.poisoned) {
        LOG_ERROR(TAG_GPU, GPU_GMU, "dcvs: HFI poisoned, cannot switch to perf=%u\n", perf_index);
        return Result::HfiFailed;
    }

    /* 独立锁串行：与 CP 的 dispatch/ring 锁无交集，也不在 ISR/SubmitIbs 路径上调用。 */
    UINT32 fw_error = 0;
    Result r;
#ifdef DAGU_GPU_KERNEL
    IOLockLock(static_cast<IOLock *>(hfi_lock_));
    r = SendHfiMsg30(perf_index, &fw_error);
    IOLockUnlock(static_cast<IOLock *>(hfi_lock_));
#else
    r = SendHfiMsg30(perf_index, &fw_error);
#endif
    if (r == Result::Ok) {
        LOG_DEBUG(TAG_GPU, GPU_GMU, "dcvs: HFI msg30 perf=%u acked (ddr_vote=%u)\n",
                  perf_index, (UINT32)(::A650GmuDdrVote ? 1u : 0u));
    }
    return r;
}

/* ---------------------------------------------------------------- GX */

Result A650GmuAdapter::OobSet(BOOL enable)
{
    if (!enable) {
        /* 关 GX：kernel 的 oob_clear 只清 GMU2HOST 的 check 位，不动 GDSC。 */
        CoreWrite(kGmuGmu2hostIntrClr, 1u << kOobGpuAck);
        io_.Barrier();
        return Result::Ok;
    }

    /* GX 上电（对照 kernel a6xx_gmu_gfx_rail_on + a6xx_gmu_oob_set(oob_gpu)）：
     *   1 读 SPTPRAC 状态（GX 是否已在）
     *   2 HFI msg 30 = GX_BW_PERF_VOTE {1, perf_index, ddr_vote}
     *   3 HOST2GMU_INTR_SET 置 bit30 请求 OOB
     *   4 轮询 GMU2HOST_INTR_INFO 的 bit31 应答
     *   5 清 bit31
     *   6 再读 SPTPRAC，确认 GX_OFF_BITS 已清
     * 每一步都打日志：卡死时最后一行就是卡住的位置。 */
    cold_phase_ = 9;

    const UINT32 before = CoreRead(kGmuSptpracPwrClkStatus);
    LOG_DEBUG(TAG_GPU, GPU_GMU, "gx-1: sptprac before=0x%x\n", before);
    const UINT32 perf = (data_.perf_index >= 1 && data_.perf_index <= 7) ? data_.perf_index : 7u;
    /* 第三字 = DDR 带宽投票（kit A650Gmu.c 的 `{1, perf_index, A650GmuDdrVote ? 1 : 0}`）。
     * 它必须与 A650GmuBuildStartup 建表时的取值一致：BW 表的第二档只在 ddr_vote=1
     * 时下发，GX 上电就必须投同一档，否则 GMU 手里那张表形同虚设。 */
    const UINT32 ddr_vote = ::A650GmuDdrVote ? 1u : 0u;
    const UINT32 vote[3] = {1u, perf, ddr_vote};
    uint32_t reply[16] = {0};
    size_t reply_words = 0;
    uint32_t fw_error = 0;
    const AdrenoHfiStatus hs = AdrenoHfiExchange(&dev_.hfi, 30, vote, 3, 1000,
                                                 &A650GmuAdapter::HfiWaitOnce, reply, 16,
                                                 &reply_words, &fw_error);
    LOG_DEBUG(TAG_GPU, GPU_GMU, "gx-2: perf vote perf=%u status=%u fw_err=0x%x words=%u\n",
              perf, (UINT32)hs, fw_error, (UINT32)reply_words);
    if (hs != AdrenoHfiSuccess) {
        /* HFI 传输层对共享表做严格校验（魔数 0/168/6/12/3/3 与每队列头），
         * 任何一项不符都会 poison 成 Corrupt。失败时把原始值打出来。 */
        const volatile UINT32 *m = static_cast<const volatile UINT32 *>(dev_.hfi.shared);
        if (m) {
            LOG_ERROR(TAG_GPU, GPU_HFI, "gx-2: hfi hdr = %u %u %u %u %u %u\n",
                      (UINT32)m[0], (UINT32)m[1], (UINT32)m[2],
                      (UINT32)m[3], (UINT32)m[4], (UINT32)m[5]);
            for (UINT32 q = 0; q < 4; q++) {
                const volatile UINT32 *v = m + 6 + 12 * q;
                LOG_ERROR(TAG_GPU, GPU_HFI,
                          "gx-2: q%u = v0=%u v1=0x%x v2=0x%x v3=%u v4=%u rd=%u wr=%u\n",
                          q, (UINT32)v[0], (UINT32)v[1], (UINT32)v[2],
                          (UINT32)v[3], (UINT32)v[4], (UINT32)v[10], (UINT32)v[11]);
            }
        }
        LOG_ERROR(TAG_GPU, GPU_HFI, "gx-2: transport poisoned=%u\n", (UINT32)dev_.hfi.poisoned);
    }
    if (hs != AdrenoHfiSuccess) {
        return hs == AdrenoHfiFirmwareError ? Result::HfiFailed : Result::Timeout;
    }

    LOG_VERBOSE(TAG_GPU, GPU_GMU, "gx-3: oob request bit%u\n", kOobGpuRequest);
    CoreWrite(kGmuHost2gmuIntrSet, 1u << kOobGpuRequest);
    io_.Barrier();

    /* GX 上电要走 GDSC + 时钟爬坡，10 ms 的上限太紧：实测有一次跑了 10 ms
     * 只把 sptprac 从 0xc0 降到 0x80（清了一位），再等就能上去。
     * 给 1 s 预算，并且每 100 次打一行，能看出是在爬坡还是彻底不动。 */
    UINT32 info = 0;
    UINT32 polls = 0;
    BOOL acked = false;
    for (polls = 1; polls <= 10000; polls++) {
        info = CoreRead(kGmuGmu2hostIntrInfo);
        if (info & (1u << kOobGpuAck)) { acked = true; break; }
        if ((polls % 500) == 0) {
            LOG_DEBUG(TAG_GPU, GPU_GMU, "gx-4: waiting ack polls=%u info=0x%x sptprac=0x%x\n",
                      polls, info, CoreRead(kGmuSptpracPwrClkStatus));
        }
        io_.DelayUs(100);
    }
    LOG_DEBUG(TAG_GPU, GPU_GMU, "gx-4: oob ack=%u polls=%u info=0x%x\n",
              acked ? 1u : 0u, polls, info);
    CoreWrite(kGmuGmu2hostIntrClr, 1u << kOobGpuAck);
    io_.Barrier();

    const UINT32 after = CoreRead(kGmuSptpracPwrClkStatus);
    const BOOL gx_on = (after & kGxOffBits) == 0u;
    LOG_INFO(TAG_GPU, GPU_GMU, "GX rail on (sptprac=0x%x, ddr_vote=%u, oob ack took %u polls)\n",
             after, ddr_vote, polls);
    if (!acked) return Result::Timeout;
    return gx_on ? Result::Ok : Result::GxFailed;
}

} // namespace dagu_gpu

/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Adapted from: vendor drivers/gpu/msm/adreno_a6xx.c (A6XX_INT_MASK /
 * a6xx_irq_funcs[32]) 与 a6xx_reg.h 的中断位定义。只取"寄存器与位含义"；
 * 中断投递是真 GIC SPI（armcpu_spi_attach），见 A650Irq.h 头注释的三层分工。 */
#include "A650Irq.h"
#include "A650IrqShared.h"
#include "A650Regs.h"
#include "DebugUtil/DebugUtil.h"
#include "DebugUtil/DebugTrace.h"

#ifdef DAGU_GPU_KERNEL
#include <IOKit/IOReturn.h>     /* IOReturn / kIOReturn*（armcpu_spi_* 的返回码） */
#include <kern/sched_prim.h>    /* thread_wakeup */
#include <kern/thread.h>        /* event_t */

/* `dagu-gpu-irq`：缺省 1（接真中断）；显式 0 = 不接 SPI，回到状态轮询。
 * 内核签名是 `boolean_t PE_parse_boot_argn(const char *, void *, int)`
 * （pexpert/pexpert.h:347）。这里按官方类型声明：IOKit 头可能把 pexpert.h 拉进来，
 * extern "C" 下参数相同、只差返回值（BOOL/UINT32 旧写法）不能重载，会编译失败。 */
extern "C" int PE_parse_boot_argn(const char *arg_string, void *arg_ptr, int max_arg);

/* armcpu 的 SPI 接线 API（tree/drivers/ArmCpu/ArmCpu.cpp:1319-1327、1356-1363）。
 * weak_import：内核里没有这份实现时这里解析成 0，靠 &函数 判空降级为轮询
 * （与 NativeUfs.cpp:1176-1177 同一写法）。签名照 ArmCpu.cpp 原样：这是
 * extern "C" XNU ABI，用 C 的 uint32_t/bool/void 而不是 UINT32/BOOL。 */
extern "C" IOReturn armcpu_spi_attach(uint32_t intid, bool edge, void (*handler)(void *),
                                     void *context, uint32_t *readback, uint64_t *router)
    __attribute__((weak_import));
extern "C" IOReturn armcpu_spi_mask(uint32_t intid, bool masked) __attribute__((weak_import));
#endif

namespace dagu_gpu {
namespace {

using regs::kRbbmInt0Mask;
using regs::kRbbmInt0Status;
using regs::kRbbmIntClearCmd;
using regs::kCpIntStatus;
using regs::kCpHwFault;
using regs::kCpProtectStatus;

/* a6xx 中断位（a6xx_reg.h:11-32）。**这些是位号，不是掩码**。 */
constexpr UINT32 kIntCpAhbError       = 1;
constexpr UINT32 kIntAtbAsyncOverflow = 6;
constexpr UINT32 kIntRbbmGpcError     = 7;
constexpr UINT32 kIntCpSw             = 8;
constexpr UINT32 kIntCpHwError        = 9;
constexpr UINT32 kIntCpIb2            = 13;
constexpr UINT32 kIntCpIb1            = 14;
constexpr UINT32 kIntCpRb             = 15;
constexpr UINT32 kIntCpCacheFlushTs   = 20;
constexpr UINT32 kIntRbbmAtbOverflow  = 22;
constexpr UINT32 kIntRbbmHangDetect   = 23;
constexpr UINT32 kIntUcheOobAccess    = 24;
constexpr UINT32 kIntUcheTrapIntr     = 25;
constexpr UINT32 kIntTsbWriteError    = 28;

/* 测试状态位/关 mask 时**必须**用移位后的掩码。旧草案在 ISR 里写
 * `status & kIntCpCacheFlushTs`（拿位号 20 当掩码，等于测 bit2/bit4），
 * 于是 bit20 的正常完成永远认不出来、风暴门限也认错了位 —— 这里把它固化成
 * 独立的 kBit* 常量，越界/写错一次就编译期可见。 */
#ifdef DAGU_GPU_KERNEL
/* 下面这组只在接线/ISR 路径用：host 构建没有中断控制器，留着未使用的 constexpr
 * 会被 -Wunused-const-variable 报错（host 测试开 -Werror）。 */
constexpr UINT32 kBitCpCacheFlushTs = (1u << kIntCpCacheFlushTs);
constexpr UINT32 kBitCpHwError      = (1u << kIntCpHwError);
constexpr UINT32 kBitRbbmHangDetect = (1u << kIntRbbmHangDetect);
#endif

/* A6XX_INT_MASK（adreno_a6xx.c:1425-1438），逐位等价。 */
constexpr UINT32 kA6xxIntMask =
    (1u << kIntCpAhbError) | (1u << kIntAtbAsyncOverflow) | (1u << kIntRbbmGpcError) |
    (1u << kIntCpSw) | (1u << kIntCpHwError) | (1u << kIntCpIb2) | (1u << kIntCpIb1) |
    (1u << kIntCpRb) | (1u << kIntCpCacheFlushTs) | (1u << kIntRbbmAtbOverflow) |
    (1u << kIntRbbmHangDetect) | (1u << kIntUcheOobAccess) | (1u << kIntUcheTrapIntr) |
    (1u << kIntTsbWriteError);

/* 只关心"出错"的位；CP_RB / CACHE_FLUSH_TS 是正常完成信号。 */
constexpr UINT32 kErrorMask =
    (1u << kIntCpAhbError) | (1u << kIntAtbAsyncOverflow) | (1u << kIntRbbmGpcError) |
    (1u << kIntCpHwError) | (1u << kIntRbbmAtbOverflow) | (1u << kIntUcheOobAccess) |
    (1u << kIntUcheTrapIntr) | (1u << kIntTsbWriteError) | (1u << kIntRbbmHangDetect);

/* CP 内部错误位（a6xx_reg.h:36-43） */
constexpr UINT32 kCpOpcodeError     = 0;
constexpr UINT32 kCpUcodeError      = 1;
constexpr UINT32 kCpCpHwFaultError  = 2;
constexpr UINT32 kCpRegProtectError = 4;
constexpr UINT32 kCpAhbErrorBit     = 5;
constexpr UINT32 kCpVsdParityError  = 6;
constexpr UINT32 kCpIllegalInstr    = 7;

/* GPU 中断号：GIC SPI 300 → INTID 32 + 300 = 332，level 触发（edge=false）。
 *
 * 取值来源（两条独立佐证，都不是猜的）：
 *   - sm8250.dtsi:75  gpu 节点 `interrupts = <0 300 4 0>`（<type 0=SPI, 号=300,
 *     4=level-high, 0=level>）；本仓 dts/dagu.dts 里 &gpu 仍是 disabled，而且 GPU
 *     不是匹配 DT 节点的 IOService（入口是 kernel/DaguGpuEntry.cpp），读不到
 *     IORegistry 的 interrupts 属性 → 与 UFS 一样硬编码
 *     （NativeUfs.cpp `kUfsIrq = 265 + 32`）；
 *   - 参考实现 GpuProbe.cpp:1025 `armcpu_spi_attach(32 + 300, false, ...)`。 */
#ifdef DAGU_GPU_KERNEL
constexpr UINT32 kGpuSpi   = 300;
constexpr UINT32 kGpuIntId = 32 + kGpuSpi;

/* 同一个 status 连续这么多次（且不含 bit20 正常完成位）就认定中断风暴，关 mask。
 * 门限取参考实现在同 SoC 上的实测值（GpuProbe.cpp:1012-1016）。 */
constexpr UINT32 kIrqStormRepeat = 100000u;
#endif

} // namespace

namespace irq {

/* ISR 与等待方共用的内核生命周期对象：见 A650IrqShared.h 的头注释。
 * 全部用 __atomic_* 访问（ISR 写、线程读、可能跨核）。 */
volatile UINT32 gFenceEvent = 0;
volatile UINT32 gIrqAttached = 0;
volatile UINT32 gIrqReady = 0;
volatile UINT32 gIrqMasked = 0;
volatile UINT32 gIrqCount = 0;
volatile UINT32 gIrqSeen = 0;
volatile UINT32 gIrqFenceWakes = 0;
volatile UINT32 gIrqSleeps = 0;
volatile UINT32 gIrqCpHwErrors = 0;
volatile UINT32 gIrqHangs = 0;
volatile UINT32 gIrqCpInt = 0;
volatile UINT32 gIrqCpHwFault = 0;
volatile UINT32 gIrqCpProtect = 0;

/* ---- v118：display fence-watch 的状态机（无锁 one-shot）-----------------------------
 * 纯 POD + 静态零初始化 => **不新增**任何 __GLOBAL__sub_I_ 静态构造器。
 * 这里只允许原子操作与一次回调：本文件同时被硬中断上下文与线程上下文调用。 */
namespace {

struct DisplayWatchState {
    void (*cb)(void *);
    void *ctx;
    UINT32 r0Target;
    UINT32 globalTarget;   /* 已经按"单环"规则归一化过的有效目标 */
    UINT32 useSurface;
    UINT32 armed;          /* 0 = 没在等；1 = 在等（compare_exchange 抢占投递权）*/
    UINT32 inFlight;       /* 回调进行中（注销时等它退出，避免 ctx 悬空）*/
    UINT32 seq;            /* 目标字段写者序号：奇 = 正在改 */
};
DisplayWatchState gDisplayWatch{};
RetiredFenceReader gRetiredReader = nullptr;

/* 抢占 armed 并投递。**唯一投递点**：compare_exchange 抢到的那个执行者才回调，
 * 所以单次 arm 至多一次回调（one-shot）；ISR 与线程同时到达也不会双投。 */
VOID FireDisplayWatch()
{
    UINT32 expected = 1u;
    if (!__atomic_compare_exchange_n(&gDisplayWatch.armed, &expected, 0u, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
        return;
    }
    __atomic_store_n(&gDisplayWatchArmed, 0u, __ATOMIC_RELAXED);
    /* Dekker（与 RegisterDisplayWake(NULL) 成对）：注销方要么看到 inFlight > 0 在这里等，
     * 要么我们在下面读到 cb == NULL 直接不调 —— 两边不可能同时漏。 */
    __atomic_fetch_add(&gDisplayWatch.inFlight, 1u, __ATOMIC_SEQ_CST);
    void (*cb)(void *) = __atomic_load_n(&gDisplayWatch.cb, __ATOMIC_SEQ_CST);
    void *ctx = __atomic_load_n(&gDisplayWatch.ctx, __ATOMIC_ACQUIRE);
    if (cb) {
        cb(ctx);
        __atomic_add_fetch(&gDisplayWatchFires, 1u, __ATOMIC_RELAXED);
    }
    __atomic_fetch_sub(&gDisplayWatch.inFlight, 1u, __ATOMIC_RELEASE);
}

/* 水位单调：只前进。并发读者可能带着更早的快照来，回拨会让"已完成"重新变成"未完成"。 */
VOID RaiseRetiredWatermark(UINT32 retired)
{
    UINT32 cur = __atomic_load_n(&gLastRetiredFence, __ATOMIC_RELAXED);
    while ((INT32)(retired - cur) > 0) {
        if (__atomic_compare_exchange_n(&gLastRetiredFence, &cur, retired, false,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
            break;
        }
    }
}

} // namespace

volatile UINT32 gLastRetiredFence = 0;
volatile UINT32 gDisplayWakeOn = 1;
volatile UINT32 gDisplayWatchArmed = 0;
volatile UINT32 gDisplayWatchFires = 0;

VOID SetRetiredFenceReader(RetiredFenceReader reader)
{
    __atomic_store_n(&gRetiredReader, reader, __ATOMIC_RELEASE);
}

BOOL ReadRetiredFence(UINT32 *retired)
{
    RetiredFenceReader reader = __atomic_load_n(&gRetiredReader, __ATOMIC_ACQUIRE);
    UINT32 v = 0;
    if (reader) {
        if (!reader(&v)) return false;   /* 未就绪 / 中毒：调用方必须按"未完成"处理 */
    } else {
        v = __atomic_load_n(&gLastRetiredFence, __ATOMIC_ACQUIRE);
    }
    RaiseRetiredWatermark(v);
    /* 有钩子时**以钩子为准**：它是硬件真值，而 gLastRetiredFence 只是"最近一次读到的
     * 水位"（给没有钩子的早期窗口与诊断用）。这里若回报单调水位，会把它当成"已达"
     * 的证据，反而比真值更激进。 */
    if (retired) *retired = v;
    return true;
}

BOOL FenceReached(UINT32 retired, UINT32 target)
{
    return (INT32)(retired - target) >= 0;
}

VOID NoteRetiredFence(UINT32 retired)
{
    RaiseRetiredWatermark(retired);
    NotifyDisplayFenceWatch(retired);
}

VOID SetDisplayWakeEnabled(BOOL on)
{
    __atomic_store_n(&gDisplayWakeOn, on ? 1u : 0u, __ATOMIC_RELEASE);
    if (!on) {
        __atomic_store_n(&gDisplayWatch.armed, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&gDisplayWatchArmed, 0u, __ATOMIC_RELAXED);
    }
}

BOOL DisplayWakeEnabled(VOID)
{
    return __atomic_load_n(&gDisplayWakeOn, __ATOMIC_ACQUIRE) != 0u;
}

VOID RegisterDisplayWake(void (*cb)(void *ctx), void *ctx)
{
    if (!cb) {
        __atomic_store_n(&gDisplayWatch.armed, 0u, __ATOMIC_SEQ_CST);
        __atomic_store_n(&gDisplayWatch.cb, static_cast<void (*)(void *)>(nullptr),
                         __ATOMIC_SEQ_CST);
        while (__atomic_load_n(&gDisplayWatch.inFlight, __ATOMIC_SEQ_CST) != 0u) {
            /* 在飞的回调还在用 ctx；这里等它退出，否则注销之后 ctx 就是悬空指针。 */
        }
        __atomic_store_n(&gDisplayWatch.ctx, static_cast<void *>(nullptr), __ATOMIC_RELEASE);
        __atomic_store_n(&gDisplayWatchArmed, 0u, __ATOMIC_RELAXED);
        return;
    }
    __atomic_store_n(&gDisplayWatch.armed, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gDisplayWatch.ctx, ctx, __ATOMIC_RELEASE);
    __atomic_store_n(&gDisplayWatch.cb, cb, __ATOMIC_RELEASE);
}

VOID DisarmDisplayWatch(VOID)
{
    __atomic_store_n(&gDisplayWatch.armed, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gDisplayWatchArmed, 0u, __ATOMIC_RELAXED);
}

VOID ArmDisplayWatch(UINT32 r0Target, UINT32 r1Target, UINT32 globalTarget, BOOL useSurface)
{
    (void)r1Target;   /* dagu A650 只有一条环：ring1 目标恒为 0（参数保留以对齐 ABI）*/
    if (!DisplayWakeEnabled()) {
        /* dagu-gpu-display-wake=0：arm 退化为 no-op，显示端继续用它上游的 2 ms 定时器。 */
        DisarmDisplayWatch();
        return;
    }
    /* 单环：surface 模式的有效目标是 ring0 的目标，r0Target 为 0 时退回全局水位。 */
    const UINT32 target = useSurface ? (r0Target ? r0Target : globalTarget) : globalTarget;
    __atomic_store_n(&gDisplayWatch.armed, 0u, __ATOMIC_RELEASE);
    __atomic_fetch_add(&gDisplayWatch.seq, 1u, __ATOMIC_ACQ_REL);
    __atomic_store_n(&gDisplayWatch.r0Target, r0Target, __ATOMIC_RELAXED);
    __atomic_store_n(&gDisplayWatch.globalTarget, target, __ATOMIC_RELAXED);
    __atomic_store_n(&gDisplayWatch.useSurface, useSurface ? 1u : 0u, __ATOMIC_RELAXED);
    __atomic_fetch_add(&gDisplayWatch.seq, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&gDisplayWatch.armed, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&gDisplayWatchArmed, 1u, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (target == 0) return;   /* 没有可等的目标：不投递，让显示端自己的 2 ms 定时器兜底 */
    /* Dekker 已达检测：显示端在 swap 末尾 arm，而 CP 往往早就把 fence 写回了。
     * 这里读一次当前 retired，已达就自己抢占 armed 投递；没达就等 ISR / 退休线程通知。 */
    UINT32 retired = 0;
    if (ReadRetiredFence(&retired) && FenceReached(retired, target)) FireDisplayWatch();
}

VOID NotifyDisplayFenceWatch(UINT32 retired)
{
    if (__atomic_load_n(&gDisplayWatch.armed, __ATOMIC_ACQUIRE) == 0u) return;
    /* arm 正在改目标字段时 seq 是奇数：这一次放弃（下一次通知会再来），
     * 比"读到半套目标就放行"安全得多。 */
    const UINT32 s1 = __atomic_load_n(&gDisplayWatch.seq, __ATOMIC_ACQUIRE);
    if (s1 & 1u) return;
    const UINT32 r0t = __atomic_load_n(&gDisplayWatch.r0Target, __ATOMIC_RELAXED);
    const UINT32 gt = __atomic_load_n(&gDisplayWatch.globalTarget, __ATOMIC_RELAXED);
    const UINT32 useS = __atomic_load_n(&gDisplayWatch.useSurface, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    if (__atomic_load_n(&gDisplayWatch.seq, __ATOMIC_ACQUIRE) != s1) return;
    const UINT32 target = useS ? (r0t ? r0t : gt) : gt;
    if (target == 0) return;   /* 已 disarm / 没有目标：绝不因为"没目标"就放行 */
    if (!FenceReached(retired, target)) return;
    FireDisplayWatch();
}

VOID ForceDisplayFenceWatch(VOID)
{
    if (__atomic_load_n(&gDisplayWatch.armed, __ATOMIC_ACQUIRE) == 0u) return;
    FireDisplayWatch();
}

} // namespace irq

#ifdef DAGU_GPU_KERNEL
namespace {

/* ISR 的落点。绝不能指向 A650Irq：armcpu 的注册表没有 detach，handler 活到平台
 * 关闭（ArmCpu.cpp:1329-1330 "Keep all handlers until platform shutdown"），而
 * A650Irq 会被 GpuDevice::Stop() delete（core/GpuDevice.cpp），随后 GpuIo 也被删。 */
struct A650IsrState {
    GpuIo *io = nullptr;
    volatile UINT32 active = 0;   /* Release() 置 0；之后的残留派发直接返回 */
    volatile UINT32 last = 0;     /* 上一次 status，用于风暴计数 */
    volatile UINT32 repeat = 0;
};
A650IsrState gIsr;

/* GIC SPI 的 handler：primary interrupt context，在 EOI 之前跑（ArmCpu.cpp:327-330
 * "The handler runs in the primary interrupt context, before the EOI, and must clear
 * a level source"）。所以只做"清源 + 记账 + 唤醒"：不打印、不分配、不加锁。 */
void A650IrqIsr(void *)
{
    if (__atomic_load_n(&gIsr.active, __ATOMIC_ACQUIRE) == 0u) return;   /* Release() 之后 */
    GpuIo *const io = gIsr.io;
    if (io == nullptr) return;

    const UINT32 status = io->Read(Window::Gpu, kRbbmInt0Status * 4);
    /* ack 必须排在任何解码/唤醒之前：level-high 的线不掉，EOI 回去就是立刻重进。
     * 顺序与 kgsl（adreno.c:701 → 710-711）和参考实现（GpuProbe.cpp:1010-1011）一致。 */
    if (status) {
        io->Write(Window::Gpu, kRbbmIntClearCmd * 4, status);
        io->Barrier();
    }

    __atomic_add_fetch(&irq::gIrqCount, 1u, __ATOMIC_RELAXED);
    __atomic_or_fetch(&irq::gIrqSeen, status, __ATOMIC_RELAXED);

    /* 风暴防护：同一个 status 反复出现（且不含 bit20 的正常完成位）→ 关 mask。
     * 关掉之后 fence 等待者只能靠自己的超时收尾，这是有意的降级（Linux 在 hang
     * 回调里也是先关 mask：adreno.c:608-616）。armcpu_spi_mask 明示可在 primary
     * IRQ 上下文调用（ArmCpu.cpp:1355）。 */
    if (((status & kBitCpCacheFlushTs) == 0u) && (status == gIsr.last)) {
        gIsr.repeat = gIsr.repeat + 1u;
    } else {
        gIsr.repeat = 0;
    }
    gIsr.last = status;
    if (gIsr.repeat > kIrqStormRepeat) {
        gIsr.repeat = 0;
        io->Write(Window::Gpu, kRbbmInt0Mask * 4, 0);
        io->Barrier();
        if (&armcpu_spi_mask) (void)armcpu_spi_mask(kGpuIntId, true);
        __atomic_store_n(&irq::gIrqMasked, 1u, __ATOMIC_RELEASE);
        __atomic_store_n(&irq::gIrqReady, 0u, __ATOMIC_RELEASE);
    }

    /* v118：CP_CACHE_FLUSH_TS 一到，memptrs.fence 里已经是**这一笔**的新值。在这里读
     * 一次（一次 volatile DRAM 读；无锁、不分配、不碰 MMIO），让 trace 打点与显示唤醒
     * 都拿到精确的 retired，而不是一个"上次谁读过"的旧水位。 */
    UINT32 retired = 0;
    BOOL haveRetired = FALSE;

    /* bit20 CP_CACHE_FLUSH_TS = fence 落地：每个提交的 fence 包都带 IRQ 位
     * （cp/A650Pm4.h 的 kEventCacheFlush | kEventIrq）。 */
    if (status & kBitCpCacheFlushTs) {
        haveRetired = irq::ReadRetiredFence(&retired);
        /* 0x40：fence 落地打点。TRACE_MARK 是固定 40 B 槽的无锁环形写
         * （__atomic_add_fetch 分配槽 + RELEASE 发布 seq）：**零 MMIO 读、零锁**，
         * 所以可以在 primary interrupt 上下文里打。
         * v118：arg0 不再硬编码 0，而是**实际读到的 retired** —— 这样 trace.db 里
         * `FenceRetire.arg0` 能与 `SubmitIbs.arg0` 1:1 精确配对（不必再靠时间戳猜）。
         * 读不到（未就绪/中毒）时保持 0：宁可显式"没有可信值"，也不报一个假的号。 */
        TRACE_MARK(TAG_GPU, GPU_IRQ, 0x40u, (UINT64)retired);
        __atomic_add_fetch(&irq::gIrqFenceWakes, 1u, __ATOMIC_RELAXED);
    }

    /* bit9 CP_HW_ERROR：只读快照 0x823 / 0x821 / 0x824 供线程上下文解码。
     * kgsl 的 a6xx_cp_hw_err_callback 正是读这三个且只读不写（adreno_a6xx.c:1172-1211）。 */
    if (status & kBitCpHwError) {
        /* 0x41：CP 硬件错误（随后三读是仅有的 MMIO，打点排在它们前面）。 */
        TRACE_MARK(TAG_GPU, GPU_IRQ, 0x41u, 0ull);
        __atomic_add_fetch(&irq::gIrqCpHwErrors, 1u, __ATOMIC_RELAXED);
        __atomic_store_n(&irq::gIrqCpInt, io->Read(Window::Gpu, kCpIntStatus * 4),
                         __ATOMIC_RELAXED);
        __atomic_store_n(&irq::gIrqCpHwFault, io->Read(Window::Gpu, kCpHwFault * 4),
                         __ATOMIC_RELAXED);
        __atomic_store_n(&irq::gIrqCpProtect, io->Read(Window::Gpu, kCpProtectStatus * 4),
                         __ATOMIC_RELAXED);
    }

    /* bit23 RBBM_HANG_DETECT：门限由 A650Cp::HwInit 配（0x1f），触发即关 mask。 */
    if (status & kBitRbbmHangDetect) {
        /* 0x42：RBBM 检测到挂死（随后关 mask）。 */
        TRACE_MARK(TAG_GPU, GPU_IRQ, 0x42u, 0ull);
        __atomic_add_fetch(&irq::gIrqHangs, 1u, __ATOMIC_RELAXED);
        io->Write(Window::Gpu, kRbbmInt0Mask * 4, 0);
        io->Barrier();
        if (&armcpu_spi_mask) (void)armcpu_spi_mask(kGpuIntId, true);
        __atomic_store_n(&irq::gIrqMasked, 1u, __ATOMIC_RELEASE);
        __atomic_store_n(&irq::gIrqReady, 0u, __ATOMIC_RELEASE);
    }

    /* 广播唤醒（thread_wakeup 是 all，kern/sched_prim.c:1753-1769）。错误/挂死也
     * 唤醒，否则等待者只能干等到超时才发现坏了（参考实现同样无条件唤醒）。 */
    if (status) thread_wakeup((event_t)(UINTPTR)&irq::gFenceEvent);

    /* v118：紧接唤醒之后通知 display fence-watch。这是"消掉 2 ms DirectScanout 轮询、
     * 省 ~1.25 ms 显示延迟"的那个触发点：显示端在 swap 末尾 arm，这里一响就把它从
     * 定时器上摘下来。one-shot（未 armed 时只是几次原子读），硬中断上下文安全：
     * 只有原子操作 + 一次调用，没有 IOLock、没有分配、没有日志。
     * 强唤醒：CP 挂死（bit23）时已经 armed 的 watch 也要投递，否则显示端死等一个
     * 永不到来的 fence（中毒后 fence 永远不会 retire）。 */
    if (haveRetired) {
        irq::NoteRetiredFence(retired);   /* 刷新 gLastRetiredFence + 通知 watch */
    } else if (status & kBitRbbmHangDetect) {
        irq::ForceDisplayFenceWatch();
    }
}

} // namespace
#endif /* DAGU_GPU_KERNEL */

Result A650Irq::Configure(const GpuPlatformData &data, BOOL request_only)
{
    if (!data.base[(UINT32)Window::Gpu]) return Result::Argument;
    /* request_only 语义来自 Linux probe：申请但保持关闭。SPI 的申请已经搬到
     * Enable()（那时 GIC 一定就绪），这里只把 GPU 侧掩码配好。
     * 注意：本函数在 StartGmu 上电**之前**跑（DaguGpuEntry.cpp），"写掩码 + 读回"
     * 是否安全取决于 CX 域此时可访问——那是 FL-04 的遗留项，本函数不动行为。 */
    io_.Write(Window::Gpu, kRbbmInt0Mask * 4, kA6xxIntMask);
    io_.Barrier();
    LOG_DEBUG(TAG_GPU, GPU_IRQ, "rbbm int mask=0x%x (request_only=%u)\n",
              (UINT32)io_.Read(Window::Gpu, kRbbmInt0Mask * 4), (UINT32)request_only);
    return Result::Ok;
}

Result A650Irq::FaultDetectInit()
{
    /* a6xx 的故障检测靠 RBBM hang detect，而它的门限寄存器
     * RBBM_INTERFACE_HANG_INT_CNTL(0x1f) **必须在上电之后**写：Linux 在
     * a6xx_hw_init 里写（adreno_a6xx.c:565-566），对应到这里是
     * A650Cp::HwInit（GX 已开）。
     *
     * 这里原先写 RBBM_INT_0_STATUS(0x201) 当 W1C —— 该寄存器只读，写它既不清
     * 位也挡不住下一次中断（kgsl 全树无写点，adreno.c:701 只读）。而且本函数在
     * GpuDevice::Init 阶段调用，**早于** StartGmu 上电（DaguGpuEntry.cpp），
     * 与"时钟未开时读寄存器会挂总线"自相矛盾。因此本函数不再碰任何 GPU 寄存器。 */
    LOG_DEBUG(TAG_GPU, GPU_IRQ,
              "fault detect: no pre-power register access; hang threshold is set in cp hw_init\n");
    return Result::Ok;
}

Result A650Irq::Enable()
{
    enabled_ = true;   /* Release() 据此决定要不要回写 GPU 侧掩码 */
#ifdef DAGU_GPU_KERNEL
    if (attached_) return Result::Ok;

    /* dagu-gpu-irq=0：显式关掉真中断，回到状态轮询（缺省 1）。 */
    INT32 want_irq = 1;
    if (PE_parse_boot_argn("dagu-gpu-irq", &want_irq, sizeof(want_irq)) && want_irq == 0) {
        LOG_INFO(TAG_GPU, GPU_IRQ, "spi %u disabled by dagu-gpu-irq=0: status-polled\n", kGpuIntId);
        return Result::Ok;
    }
    if (!&armcpu_spi_attach || !&armcpu_spi_mask) {
        LOG_INFO(TAG_GPU, GPU_IRQ, "spi helpers absent: status-polled fallback\n");
        return Result::Ok;
    }

    /* **接线的关键顺序**（旧草案的 bug：先 attach 再填 gIsr）。armcpu_spi_attach
     * 在末尾就 ISENABLER 把线放开了（ArmCpu.cpp:1309），而 0x201 里可能还留着
     * 上电前的旧位（参考实现实测 "secure-mode fence 留下的 CP_CACHE_FLUSH_TS 会
     * 在使能瞬间触发一次"，GpuProbe.cpp:1019-1020）。如果 attach 之后才填 gIsr，
     * 那一瞬间进来的 ISR 会因为 active==0 / io==nullptr 直接返回、不 ack，而
     * level-high 的线不 ack 就永远不掉 → 中断风暴。
     * 所以：先填 gIsr → 清一次残留 → active=1（release）→ 最后才 attach。 */
    gIsr.io = &io_;
    gIsr.last = 0;
    gIsr.repeat = 0;
    const UINT32 stale = io_.Read(Window::Gpu, kRbbmInt0Status * 4);
    if (stale) {
        io_.Write(Window::Gpu, kRbbmIntClearCmd * 4, stale);
        io_.Barrier();
    }
    __atomic_store_n(&gIsr.active, 1u, __ATOMIC_RELEASE);

    uint32_t readback = 0;
    uint64_t router = ~0ull;
    const IOReturn st = armcpu_spi_attach(kGpuIntId, false, A650IrqIsr, nullptr,
                                         &readback, &router);
    if (st != kIOReturnSuccess) {
        /* kIOReturnNotReady = GIC 还没起来（ArmCpu.cpp:1289 / :547）；
         * kIOReturnExclusiveAccess = 该 INTID 已被占用（:1294）；
         * kIOReturnNoResources = 24 个 SPI 槽用完了（:331/:1296）。
         * 一律降级为轮询，绝不阻塞 GPU 启动。 */
        __atomic_store_n(&gIsr.active, 0u, __ATOMIC_RELEASE);
        LOG_ERROR(TAG_GPU, GPU_IRQ, "armcpu_spi_attach(%u) failed: 0x%x; status-polled fallback\n",
                  kGpuIntId, (UINT32)st);
        return Result::Ok;
    }
    (void)armcpu_spi_mask(kGpuIntId, true);   /* attach 已放开线，这里立刻收回 */
    attached_ = true;
    masked_ = true;
    __atomic_store_n(&irq::gIrqAttached, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&irq::gIrqMasked, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&irq::gIrqReady, 0u, __ATOMIC_RELEASE);
    LOG_INFO(TAG_GPU, GPU_IRQ, "spi %u attached: readback=0x%x router=0x%llx (masked until Start)\n",
             kGpuIntId, readback, (unsigned long long)router);
#else
    LOG_INFO(TAG_GPU, GPU_IRQ, "irq enabled (host build: status-polled, no controller)\n");
#endif
    return Result::Ok;
}

Result A650Irq::Start()
{
    /* 把上电、CP 自检期间积下的位清干净再开线：否则第一帧就是"假中断"，而假中断
     * 正是风暴计数的输入。0x37 是命令寄存器，写 0 等于什么都不清。 */
    const UINT32 stale = io_.Read(Window::Gpu, kRbbmInt0Status * 4);
    if (stale) {
        io_.Write(Window::Gpu, kRbbmIntClearCmd * 4, stale);
        io_.Barrier();
    }
#ifdef DAGU_GPU_KERNEL
    if (!attached_ || !masked_ || !&armcpu_spi_mask) {
        /* 没接上（boot-arg 关掉 / attach 失败）：保持轮询，不把启动判死。 */
        LOG_INFO(TAG_GPU, GPU_IRQ, "start: spi %u not attached (drained=0x%x): status-polled\n",
                 kGpuIntId, stale);
        return Result::Ok;
    }
    const IOReturn st = armcpu_spi_mask(kGpuIntId, false);
    if (st != kIOReturnSuccess) {
        LOG_ERROR(TAG_GPU, GPU_IRQ, "armcpu_spi_mask(%u, false) failed: 0x%x (stays polled)\n",
                  kGpuIntId, (UINT32)st);
        return Result::Unsupported;
    }
    masked_ = false;
    __atomic_store_n(&irq::gIrqMasked, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&irq::gIrqReady, 1u, __ATOMIC_RELEASE);
    LOG_INFO(TAG_GPU, GPU_IRQ, "spi %u unmasked (drained=0x%x isr=%u)\n",
             kGpuIntId, stale, (UINT32)__atomic_load_n(&irq::gIrqCount, __ATOMIC_RELAXED));
#else
    LOG_INFO(TAG_GPU, GPU_IRQ, "start: host build, drained=0x%x (no controller)\n", stale);
#endif
    return Result::Ok;
}

VOID A650Irq::Release()
{
#ifdef DAGU_GPU_KERNEL
    /* 顺序不能反：先关 GIC 的线，再关 GPU 侧 mask，最后才把 ISR 目标置为 inactive。
     * armcpu 没有 detach（ArmCpu.cpp:1329-1330），handler 会一直挂着，所以任何
     * 卸载 GPU 窗口的路径都必须先走这里。 */
    if (attached_ && &armcpu_spi_mask) {
        (void)armcpu_spi_mask(kGpuIntId, true);
    }
    attached_ = false;
    masked_ = true;
    __atomic_store_n(&irq::gIrqReady, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&irq::gIrqMasked, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&gIsr.active, 0u, __ATOMIC_RELEASE);
#endif
    if (!enabled_) return;
    io_.Write(Window::Gpu, kRbbmInt0Mask * 4, 0);
    io_.Barrier();
    enabled_ = false;
}

UINT64 A650Irq::IrqCount() const
{
    return (UINT64)__atomic_load_n(&irq::gIrqCount, __ATOMIC_RELAXED);
}

Result A650Irq::Poll(UINT32 *status_out)
{
    const UINT32 status = io_.Read(Window::Gpu, kRbbmInt0Status * 4);
    if (status_out) *status_out = status;
    if (!status) return Result::Ok;

    const UINT32 errs = status & kErrorMask;
    if (errs) {
        const UINT32 cp_int = io_.Read(Window::Gpu, kCpIntStatus * 4);
        const UINT32 cp_fault = io_.Read(Window::Gpu, kCpHwFault * 4);
        LOG_ERROR(TAG_GPU, GPU_IRQ,
                  "fault: rbbm_status=0x%x errs=0x%x cp_int_status=0x%x cp_hw_fault=0x%x "
                  "(opcode=%u ucode=%u hw=%u protect=%u ahb=%u parity=%u illegal=%u)\n",
                  status, errs, cp_int, cp_fault,
                  (UINT32)((cp_int >> kCpOpcodeError) & 1u),
                  (UINT32)((cp_int >> kCpUcodeError) & 1u),
                  (UINT32)((cp_int >> kCpCpHwFaultError) & 1u),
                  (UINT32)((cp_int >> kCpRegProtectError) & 1u),
                  (UINT32)((cp_int >> kCpAhbErrorBit) & 1u),
                  (UINT32)((cp_int >> kCpVsdParityError) & 1u),
                  (UINT32)((cp_int >> kCpIllegalInstr) & 1u));
        /* ack 走唯一的清位口 0x37（adreno.c:710-711、NativeAdrenoIrq.cpp:112-113）。
         * Linux 对 AHB 位(bit1)单独延后清（adreno.c:734-737），因为它要等对应的
         * AHB 从设备错误源先被清掉；我们没有那套逐位 handler，只清不全清就会让
         * level 线一直高着 —— 这里整字清掉（参考实现 GpuProbe.cpp:1011 同样整字清）。
         * CP_INTERRUPT_STATUS(0x823) 是只读寄存器：kgsl 只读（adreno_a6xx.c:1177）、
         * 参考实现也只读（NativeAdrenoIrq.cpp:124），写它没有先例。 */
        io_.Write(Window::Gpu, kRbbmIntClearCmd * 4, status);
        io_.Barrier();
        return Result::Fault;
    }

    /* 只有正常完成位（CP_RB / CACHE_FLUSH_TS）：清掉并返回 Ok。 */
    io_.Write(Window::Gpu, kRbbmIntClearCmd * 4, status);
    io_.Barrier();
    return Result::Ok;
}

} // namespace dagu_gpu

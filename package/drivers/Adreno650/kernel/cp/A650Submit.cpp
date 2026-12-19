/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* 提交协议层：IB 提交、fence 等待、自检、时间戳与状态。
 * SK-01 从 cp/A650Cp.cpp 原样搬移，未改任何寄存器/协议行为。 */
#include "A650Cp.h"
#include "A650Abi.h"
#include "A650Layout.h"
#include "A650Pm4.h"
#include "A650Regs.h"
#include "A650DcvsCore.h"
#include "debug/DebugUtil.h"
#include "debug/DebugTrace.h"
#ifdef DAGU_GPU_KERNEL
#include <mach/mach_time.h>
#include <mach/clock_types.h>   /* NSEC_PER_USEC（osfmk/mach/clock_types.h:84） */
#include <kern/clock.h>         /* absolutetime_to_nanoseconds：tick→ns 的唯一正解 */
#include <kern/sched_prim.h>    /* assert_wait_timeout / thread_block / clear_wait */
#include <kern/thread.h>        /* current_thread */
#endif
/* ISR ↔ 提交路径的唤醒令牌与记账。**不在** kernel guard 里：Status() 在两个构建
 * 都要读 irq::gIrqCpHwErrors / gIrqHangs（host 测试也验证它），而本头不引 kern 头。 */
#include "A650IrqShared.h"
#include "A650ServiceState.h"

#ifdef DAGU_GPU_KERNEL
/* v118：`dagu-gpu-fence-sleep-us` 的读取入口。签名必须与 pexpert/pexpert.h:347 的
 * 官方声明**逐字同型** —— `boolean_t PE_parse_boot_argn(const char *, void *, int)`，
 * arm64 XNU 的 boolean_t 就是 typedef int（mach/arm/boolean.h:70）。同一条声明在
 * A650BoCache.cpp:34 已经过真机编译验证，这里只是第二个 TU 的同型副本。 */
extern "C" int PE_parse_boot_argn(const char *arg_string, void *arg_ptr, int max_arg);
#endif

namespace dagu_gpu {

/* ---- v118：fence 兜底睡眠片长（boot-arg `dagu-gpu-fence-sleep-us`）-----------
 * v117 硬编码 1 ms 一片。ISR 收到 bit20 会 thread_wakeup 立刻打断这一片，所以它只是
 * "没人来唤醒时的兜底节拍"，不是轮询周期；但 1 ms 的片长意味着即使 fence 在 50 us
 * 后退休，等待方也要先睡满那一口才会复查，用户态看到的抖动就是几百 us（120 fps
 * 一帧只有 8.3 ms）。v118 默认 250 us，并夹紧到 [50, 5000] us：
 *   - < 50 us：assert_wait_timeout/thread_block 的进出开销开始大于收益；
 *   - > 5 ms：正常帧都可能被这一片拖过一整个提交周期。
 * `=1000` 一键回退 v117。纯逻辑（FenceSleepUsClamp）两种构建都编译，host 单测直接
 * 钉住默认值与边界；boot-arg 读取只在设备构建里做（host 的 PE 桩恒答"不存在"）。 */
constexpr UINT32 kFenceSleepUsDefault = 250u;
constexpr UINT32 kFenceSleepUsMin     = 50u;
constexpr UINT32 kFenceSleepUsMax     = 5000u;

UINT32 FenceSleepUsClamp(INT32 raw)
{
    if (raw < (INT32)kFenceSleepUsMin) return kFenceSleepUsMin;
    if (raw > (INT32)kFenceSleepUsMax) return kFenceSleepUsMax;
    return (UINT32)raw;
}

namespace {
using layout::kMemptrsIova;
using layout::kScratchIova;
using regs::kCpScratch2;   /* CP_SCRATCH(2)：fence 前的 seq 诊断寄存器 */

/* v118：`dagu-gpu-fence-sleep-us` 的"只读一次"门闩（默认 250 us，边界见上面）。
 * 放在匿名命名空间里 = 本 TU 私有；纯 POD + 常量初始化，不产生静态构造器。
 * 两种构建都要有这两条（host 没有 PE，恒用默认值），所以不在 DAGU_GPU_KERNEL 里。
 * 总预算仍由调用方按实际经过时间/截止时间保证（见 WaitFence / WaitFenceTimeout）。 */
BOOL   gFenceSleepKnown = false;
UINT32 gFenceSleepUs    = kFenceSleepUsDefault;

UINT32 NextFenceSeq()
{
#ifdef DAGU_GPU_KERNEL
    return __sync_add_and_fetch(&gFenceSeq, 1u);
#else
    static UINT32 sHostFenceSeq = 0;
    return ++sHostFenceSeq;
#endif
}
#ifdef DAGU_GPU_KERNEL
/* 睡一片，醒来复查 fence；返回 true 表示 fence 已到。
 *
 * 写法照 NativeUfs.cpp:1230-1236 的完成等待：先把自己挂上事件
 * （assert_wait_timeout），再复查条件，条件已满足就 clear_wait 取消等待 ——
 * 这样"复查 → 真正睡下"之间的丢唤醒窗口被关掉（ISR 可能就在这两行之间跑了）。
 * 事件令牌用 &irq::gFenceEvent 的地址（ISR 里 thread_wakeup 同一个地址）。 */
bool FenceSleepOnce(const volatile UINT32 *fence, UINT32 seq, UINT32 slice_us)
{
    assert_wait_timeout((event_t)(UINTPTR)&irq::gFenceEvent, THREAD_UNINT,
                        slice_us ? slice_us : 1u, NSEC_PER_USEC);
    if (*fence >= seq) {
        clear_wait(current_thread(), THREAD_AWAKENED);
        return true;
    }
    __atomic_add_fetch(&irq::gIrqSleeps, 1u, __ATOMIC_RELAXED);
    thread_block(THREAD_CONTINUE_NULL);
    return *fence >= seq;
}
#endif
/* GAP-15：提交成功路径（锁外）只做两件零阻塞的事——无锁原子写时间戳；
 * 若当前生效档低于热控允许顶档，置唤醒令牌并 thread_wakeup 唤醒 DCVS 线程。
 * 绝不在 CP ring/dispatch 锁内调用，也不发送任何 HFI 消息（HFI 只在后台线程）。 */
VOID DcvsNoteSubmit(UINT64 now_ns)
{
    dcvs::NoteSubmit(now_ns);
    if (dcvs::BoostNeeded()) {
        dcvs::RequestWake();
#ifdef DAGU_GPU_KERNEL
        thread_wakeup((event_t)(UINTPTR)&dcvs::gDcvsEvent);
#endif
    }
}

} // namespace

UINT32 FenceSleepUs()
{
#ifdef DAGU_GPU_KERNEL
    if (!gFenceSleepKnown) {
        INT32 want = (INT32)kFenceSleepUsDefault;
        if (PE_parse_boot_argn("dagu-gpu-fence-sleep-us", &want, sizeof(want))) {
            gFenceSleepUs = FenceSleepUsClamp(want);
        }
        gFenceSleepKnown = true;
    }
#else
    /* host：没有 PE（test_main.cpp 的桩恒答"不存在"）⇒ 与设备缺省一致。显式碰门闩，
     * 让两种构建的分支语义一致（设备侧同样是"读不到就用默认值"）。 */
    gFenceSleepKnown = true;
#endif
    return gFenceSleepUs;
}

Result A650Cp::SelfTest()
{
    if (!ready_) return Result::Argument;
    auto *scr = static_cast<volatile UINT32 *>(scratch_.cpu);
    constexpr UINT32 kMagic = 0x5AFE1234u;
    scr[0] = 0;
    scr[1] = 0;
    io_.Barrier();
    /* CP_MEM_WRITE: 目标 GPU VA（我们自己的 scratch，同一张页表）+ 32 位数据 */
    const UINT32 pkt[4] = {
        Pm4Type7(kCpMemWrite, 3),
        (UINT32)(kScratchIova & 0xffffffffull),
        (UINT32)(kScratchIova >> 32),
        kMagic,
    };

    LOG_DEBUG(TAG_GPU, GPU_SELFTEST, "selftest: pkt=%08x %08x %08x %08x (scratch iova=0x%llx pa=0x%llx)\n",
              pkt[0], pkt[1], pkt[2], pkt[3],
              (unsigned long long)kScratchIova, (unsigned long long)scratch_.pa);
    Result r = RingSubmit(pkt, 4);
    if (r != Result::Ok) return r;

    for (UINT32 i = 0; i < kPollCount; i++) {
        if (scr[0] == kMagic) {
            LOG_INFO(TAG_GPU, GPU_SELFTEST, "CP self-test: CP_MEM_WRITE landed 0x%08x (polls=%u)\n",
                     kMagic, i + 1);
            /* 第二段：fence 时序（CP_EVENT_WRITE/CACHE_FLUSH_TS 写 memptrs.fence）。
             * 这是所有异步提交与 IOKit 完成通知的基础。 */
            return SelfTestFence();
        }
        io_.DelayUs(kPollDelayUs);
    }
    LOG_ERROR(TAG_GPU, GPU_SELFTEST, "CP self-test: CP_MEM_WRITE did not land, scratch[0]=0x%08x\n",
              (UINT32)scr[0]);
    return Result::Timeout;
}

Result A650Cp::SelfTestFence()
{
    if (!ready_) return Result::Argument;
    const UINT32 seq = 0xF00D0001u;
    Result r = SubmitFence(seq);
    if (r != Result::Ok) return r;
    LOG_DEBUG(TAG_GPU, GPU_SELFTEST, "fence 0x%08x landed at memptrs+%u\n",
              seq, kFenceOffset);
    /* P0-2：自检用的是**魔数** fence（0xF00D0001）。它留在 memptrs.fence 里，
     * 客户端 seq 从 1 单调递增，`≥ seq` 比较会让之后每个客户端 fence 都变成
     * “早已完成”的伪成功。只有启动自检用这个魔数，所以**在这里**清掉：
     * CP 已经把 fence 写进内存了，清完之后客户端 seq 从 1 起就完全单调。 */
    auto *mp = static_cast<volatile UINT32 *>(memptrs_.cpu);
    mp[kFenceOffset / 4] = 0;
    io_.Barrier();
    LOG_DEBUG(TAG_GPU, GPU_SELFTEST, "self-test fence cleared: memptrs.fence=0, next client seq starts at 1\n");
    return Result::Ok;
}

Result A650Cp::SubmitFence(UINT32 seq)
{
    if (!ready_) return Result::Argument;
    const UINT64 fence_iova = kMemptrsIova + kFenceOffset;
    const UINT32 pkt[5] = {
        Pm4Type7(kCpEventWrite, 4),
        kEventCacheFlush | kEventIrq,      /* CACHE_FLUSH_TS + 中断 */
        (UINT32)(fence_iova & 0xffffffffull),
        (UINT32)(fence_iova >> 32),
        seq,
    };
    /* **不要**在这里清零 memptrs.fence。这里曾经写 `mp[kFenceOffset/4] = 0;`
     * 来“避免把旧值当成本次完成”，代价是：每次提交都把上一次**已完成**的
     * fence 抹回 0，于是并发 WaitFence 的“≥ seq”判据失效（已完成 → 忽然未完成）、
     * 单调性被破坏，客户端看到 fence 倒退。正确做法是让 CP 写、CPU 只读；
     * 启动自检的魔数由 SelfTestFence 自己清（见上）。 */
    /* 最后一次提交的 fence 已经落在内存里；如果它的值比 seq 大，说明上一次
     * 写已经完成，`≥` 判据直接成立，不需要也不会去抹零。 */
    const Result r = RingSubmit(pkt, 5);
    if (r != Result::Ok) return r;
    return WaitFence(seq);
}

Result A650Cp::WaitFence(UINT32 seq)
{
    /* 只轮询内存里的 fence 值：CP 若把总线挂住，读寄存器会连带卡死 CPU。
     * 比较必须是 >=：CP 每完成一次提交就把 memptrs.fence 抬高，后面又提交了新的
     * 请求时，旧 fence 的精确值再也读不到（官方插件的 WaitFence 语义就是"至少到"）。 */
    auto *mp = static_cast<volatile UINT32 *>(memptrs_.cpu);
    const volatile UINT32 *const fence = mp + kFenceOffset / 4;
    if (*fence >= seq) {   /* 快速路径：已完成。SelfTest / 正常提交的成功路径零延迟。 */
        LOG_VERBOSE(TAG_GPU, GPU_CP, "fence %u already complete\n", seq);
        return Result::Ok;
    }
    /* 0x35 = fence 的真实等待（快速路径不打点：正常成功是零延迟，打点只会把
     * trace 环淹掉）。arg0 = seq。 */
    TRACE_SPAN_BEGIN(tFenceWait);
#ifdef DAGU_GPU_KERNEL
    /* 总预算 200 ms（等价旧版 RingKick 100 ms + WaitFence 100 ms 合计预算），按**实际
     * 经过的纳秒**算：正常帧由 SPI 300 微秒级唤醒，不会增加任何延迟；降级轮询档也不会
     * 提前超时。 */
    constexpr UINT64 kWaitNs = 200ull * 1000ull * 1000ull;
    UINT64 start_ns = 0;
    UINT64 now_ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &start_ns);
    now_ns = start_ns;   /* 首轮就能看到 fence 时日志不会下溢 */
    for (;;) {
        if (*fence >= seq) {
            LOG_VERBOSE(TAG_GPU, GPU_CP, "fence %u seen after %llu us\n", seq,
                        (unsigned long long)((now_ns - start_ns) / 1000ull));
            TRACE_SPAN_END(tFenceWait, TAG_GPU, GPU_CP, 0x35u, (UINT64)seq);
            return Result::Ok;
        }
        absolutetime_to_nanoseconds(mach_absolute_time(), &now_ns);
        const UINT64 elapsed_ns = now_ns - start_ns;
        if (elapsed_ns >= kWaitNs) break;
        if (__atomic_load_n(&irq::gIrqReady, __ATOMIC_ACQUIRE) &&
            __atomic_load_n(&irq::gIrqMasked, __ATOMIC_ACQUIRE) == 0u &&
            preemption_enabled()) {
            /* 中断在投递：睡一片兜底节拍（v118 片长由 dagu-gpu-fence-sleep-us 决定，
             * 默认 250 us；v117 是硬编码 1000 us），ISR 的 thread_wakeup 立刻打断它。 */
            const UINT64 left_us = (kWaitNs - elapsed_ns) / 1000ull;
            const UINT32 sleep_us = FenceSleepUs();
            UINT32 slice = sleep_us;
            if (left_us < (UINT64)sleep_us) slice = left_us ? (UINT32)left_us : 1u;
            if (FenceSleepOnce(fence, seq, slice)) {
                absolutetime_to_nanoseconds(mach_absolute_time(), &now_ns);
                LOG_VERBOSE(TAG_GPU, GPU_CP, "fence %u seen (irq wake, %llu us)\n", seq,
                            (unsigned long long)((now_ns - start_ns) / 1000ull));
                TRACE_SPAN_END(tFenceWait, TAG_GPU, GPU_CP, 0x35u, (UINT64)seq);
                return Result::Ok;
            }
        } else {
            /* 中断没接上/被风暴关掉，或当前上下文不能 block（SelfTest 在
             * StartEngine 里跑）：退回忙等一片，行为与旧代码一致。 */
            io_.DelayUs(kPollDelayUs);
        }
    }
#else
    /* host：没有时钟也不睡眠，按轮询节奏折算（只用于测试）。 */
    for (UINT32 i = 0; i < kPollCount; i++) {
        if (*fence >= seq) {
            LOG_VERBOSE(TAG_GPU, GPU_CP, "fence %u seen after %u polls\n", seq, i + 1);
            TRACE_SPAN_END(tFenceWait, TAG_GPU, GPU_CP, 0x35u, (UINT64)seq);
            return Result::Ok;
        }
        io_.DelayUs(kPollDelayUs);
    }
#endif
    LOG_ERROR(TAG_GPU, GPU_CP, "fence %u not written (memptrs.fence=0x%x)\n",
              seq, (UINT32)*fence);
    TRACE_SPAN_END(tFenceWait, TAG_GPU, GPU_CP, 0x35u, (UINT64)seq);
    return Result::Timeout;
}

Result A650Cp::WaitFenceTimeout(UINT32 seq, UINT64 timeout_ns)
{
    /* 未就绪 / memptrs 还没分配时下面就是 nullptr 上的指针运算 + 解引用（真机是数据
     * 中止，host 是段错）。这一条必须**先于**任何解引用：客户端会在 GPU 没起来的窗口
     * 里就发 WaitFence（Turnip 启动期就是如此），不能把它变成 panic。 */
    if (!ready_ || !memptrs_.cpu) return Result::Argument;
    auto *mp = static_cast<volatile UINT32 *>(memptrs_.cpu);
    const volatile UINT32 *const fence = mp + kFenceOffset / 4;
    if (!timeout_ns) {   /* 0 = 只轮询一次，不睡眠 */
        if (*fence >= seq) return Result::Ok;
        /* 纯轮询客户端（Turnip 的 vkWaitForFences 每帧用 0 超时查一次）只查不等：
         * 没有这一条，异步挂死后它只能永远看到"还没好"，熔断逻辑一次都不会跑。 */
        if (async_ && (__atomic_load_n(&poisoned_, __ATOMIC_ACQUIRE) ||
                       CheckAsyncStall(*fence))) {
            return Result::Fault;
        }
        return Result::Timeout;
    }
    /* 0x35：真正会阻塞的等待才打点（timeout_ns == 0 的“只轮询一次”已在上面返回）。 */
    TRACE_SPAN_BEGIN(tFenceWait);
    /* 上限钳制：timeout_ns 是客户端给的 u64，UINT64_MAX 表示"无限等"。
     * 直接拿它和当前时间相加会 u64 回绕 → 立刻判超时（GAP-02），所以先封顶。
     * 10 s 远大于任何一次正常提交（fence 正常是毫秒级），也不会让客户端线程
     * 无限期占着 IOKit 调用不放。 */
    constexpr UINT64 kMaxWaitNs = 10ull * 1000ull * 1000ull * 1000ull;
    const UINT64 wait_ns = timeout_ns > kMaxWaitNs ? kMaxWaitNs : timeout_ns;
#ifdef DAGU_GPU_KERNEL
    /* 用 CPU 纳秒时钟做截止时间（mach_absolute_time() 返回的是 timebase tick，
     * **不是纳秒**：tick→ns 必须过 absolutetime_to_nanoseconds()，clock.h:242）。
     * 旧代码的 `/1000u` 既不是换算，也把等待时间整体放大（1:1 timebase 下 1000 倍，
     * 125/3 ns/tick 下 ~41667 倍），100 ms 的 fence 等待会变成数十秒到数十分钟。
     * 中断在投递时按 1 ms 片睡（ISR 的 thread_wakeup 立刻打断）；否则退回忙等一片。 */
    UINT64 now_ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &now_ns);
    const UINT64 deadline = now_ns + wait_ns;
    if (*fence >= seq) {
        TRACE_SPAN_END(tFenceWait, TAG_GPU, GPU_CP, 0x35u, (UINT64)seq);
        return Result::Ok;
    }
    for (;;) {
        if (*fence >= seq) {
            TRACE_SPAN_END(tFenceWait, TAG_GPU, GPU_CP, 0x35u, (UINT64)seq);
            return Result::Ok;
        }
        absolutetime_to_nanoseconds(mach_absolute_time(), &now_ns);
        if (now_ns >= deadline) {
            TRACE_SPAN_END(tFenceWait, TAG_GPU, GPU_CP, 0x35u, (UINT64)seq);
            return Result::Timeout;
        }
        const UINT64 left_us = (deadline - now_ns) / 1000ull;
        if (__atomic_load_n(&irq::gIrqReady, __ATOMIC_ACQUIRE) &&
            __atomic_load_n(&irq::gIrqMasked, __ATOMIC_ACQUIRE) == 0u &&
            preemption_enabled()) {
            const UINT32 sleep_us = FenceSleepUs();   /* v118：默认 250 us，v117 = 1000 */
            UINT32 slice = sleep_us;
            if (left_us < (UINT64)sleep_us) slice = left_us ? (UINT32)left_us : 1u;
            if (FenceSleepOnce(fence, seq, slice)) {
                TRACE_SPAN_END(tFenceWait, TAG_GPU, GPU_CP, 0x35u, (UINT64)seq);
                return Result::Ok;
            }
        } else {
            io_.DelayUs(kPollDelayUs);
        }
    }
#else
    /* host：没有 mach 时钟，按轮询节奏折算次数（只用于测试，不追求精度）。
     * 用钳制后的 wait_ns：否则 UINT64_MAX 会折算成 ~1.8e13 轮，测试直接挂死。 */
    const UINT64 rounds = wait_ns / (UINT64)kPollDelayUs / 1000u + 1u;
    for (UINT64 i = 0; i < rounds; i++) {
        if (*fence >= seq) {
            TRACE_SPAN_END(tFenceWait, TAG_GPU, GPU_CP, 0x35u, (UINT64)seq);
            return Result::Ok;
        }
        io_.DelayUs(kPollDelayUs);
    }
    TRACE_SPAN_END(tFenceWait, TAG_GPU, GPU_CP, 0x35u, (UINT64)seq);
    return Result::Timeout;
#endif
}

/* M5：异步 fence 进度。issued = 最后成功入环的 seq（release 写、这里 acquire 读）；
 * retired = CP 写回 memptrs.fence 的值（volatile 直读，非缓存映射，不需要额外屏障）。
 * 返回 false（未就绪 / 已中毒 / memptrs 尚未分配）= “现在给不出可信进度”，调用方必须按
 * 未完成处理 —— 显示端宁停不撕，BoFree 守卫宁拒不放。 */
BOOL A650Cp::FenceProgress(UINT32 *issued, UINT32 *retired) const
{
    if (!ready_ || __atomic_load_n(const_cast<bool *>(&poisoned_), __ATOMIC_ACQUIRE) ||
        !memptrs_.cpu) {
        return false;
    }
    if (issued) {
        *issued = __atomic_load_n(const_cast<UINT32 *>(&issued_seq_), __ATOMIC_ACQUIRE);
    }
    if (retired) {
        /* CP 是 memptrs.fence 的唯一写者，CPU 只读（A650Submit.cpp 的 P0-2 注释）。
         * volatile 保证每次都从内存读，不把值缓存在寄存器里。 */
        *retired = static_cast<const volatile UINT32 *>(memptrs_.cpu)[kFenceOffset / 4];
    }
    return true;
}

Result A650Cp::Timestamp(UINT64 *ticks)
{
    if (!ticks) return Result::Argument;
    /* CP_ALWAYS_ON_COUNTER：a6xx.xml 的 dword 偏移 0x980/0x981（64 位、A6XX..A7XX），
     * 与参考实现 NativeAdrenoTimer.cpp:16-17 的 TimerCpLow/TimerCpHigh 一致。
     * 这里只做**一次**读，不进轮询循环 —— 轮询 GPU 寄存器会在 AHB 挂死时连带卡死 CPU。 */
    const UINT32 low  = io_.Read(Window::Gpu, 0x980u * 4u);
    const UINT32 high = io_.Read(Window::Gpu, 0x981u * 4u);
    *ticks = ((UINT64)high << 32) | low;
    return Result::Ok;
}

VOID A650Cp::Status(UINT64 *faults, UINT64 *suspends)
{
    /* GAP-25：faults 现在反映 ISR 真记账的硬件故障（bit9 CP_HW_ERROR）与挂死
     * （bit23 RBBM_HANG_DETECT）。官方插件用它检测"上下文丢失"，这两个计数是
     * "自开机以来硬件报过的错误数"，不是"当前上下文已丢失"的布尔值 —— 不伪造。 */
    if (faults) {
        *faults = (UINT64)__atomic_load_n(&irq::gIrqCpHwErrors, __ATOMIC_RELAXED) +
                  (UINT64)__atomic_load_n(&irq::gIrqHangs, __ATOMIC_RELAXED);
    }
    if (suspends) *suspends = 0;
}

/* 单调纳秒时钟：停滞判据唯一的时间来源。
 * 内核里 mach_absolute_time() 是 timebase tick，**必须**过 absolutetime_to_nanoseconds
 * （与 WaitFence/WaitFenceTimeout 的换算同一口径）；host 上 steady_clock 本身就是纳秒。 */
UINT64 A650Cp::NowNs() const
{
#ifdef DAGU_GPU_KERNEL
    UINT64 ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns;
#else
    /* host 单测可以拨表（HostSetNowNsForTest）：停滞判据要跨过 1 秒，
     * 测试不能（也不应该）真的等一秒。0 = 没拨表，用真实单调时钟。 */
    if (host_now_ns_) return host_now_ns_;
    return DebugTrace::NowTicks();
#endif
}

/* 异步停滞检查与熔断（M5 补强）。**调用方不得持 RingLock**：本函数内部用 RingLock
 * 保护记账状态，并在读 MMIO 的 LOG_ERROR/RingTimeoutDiag 之前释放。
 *
 * 事实基础：issued_seq_ 只在包真的进环后抬高，memptrs.fence 只由 CP 写。
 * 于是"issued 在前进、retired 一动不动"就是异步挂死唯一可靠的信号：同步路径上有人在
 * WaitFence 里等到超时并锁 poisoned_，异步路径**根本没人等**，没有这个检查就永远没人
 * 上报（客户端用 0 超时轮询也不会报）。
 *
 * 判据（只做记账，不做任何 I/O；诊断在锁外）：
 *   ① 空闲（issued == 0 || retired >= issued = 没有任何未退休提交）：更新
 *      last_retire_seen_ = retired、**清零** last_progress_ns_ = 0，返回 false。
 *      空闲时间绝不能记成"进度时间戳"——否则空闲多久，下一笔新提交一入环就会拿旧
 *      时间戳算出假 gap，把正在正常跑的 CP 误判成停滞（真机 1.48 s 空闲 → Submit #6
 *      刚入环 < 0.1 ms 就被锁死 poisoned_ 的 100% 实证假熔断根因）。
 *   ② 有未退休提交时 retired 前进 = CP 有进展：记下新水位，并把计时起点重置到
 *      现在（last_progress_ns_ = NowNs()），返回 false；
 *   ③ retired 没变、但还有未退休提交（retired < issued_seq_）：
 *      - last_progress_ns_ == 0 说明"刚出现第一笔未退休提交"，先落时间戳，
 *        **绝不**首次就判超时（否则第一帧就熔断）；
 *      - 超过 kAsyncStallNs 仍无进展 = 停滞：置 stall_diag_done_，在锁外跑一次
 *        LOG_ERROR + RingTimeoutDiag，然后回到锁内锁存 poisoned_。
 * 返回 true = 已停滞/已熔断，调用方必须立刻失败返回，不得再当正常提交。
 *
 * 并发：记账状态的读写与判断都在 RingLock 内；两个提交者同时进入极端情况下最多
 * 重跑一次诊断（stall_diag_done_ 只让一个赢家诊断），不影响正确性。 */
BOOL A650Cp::CheckAsyncStall(UINT32 retired)
{
    UINT32 diag_wptr = 0;
    bool run_diag = false;

    RingLock();
    const UINT32 issued = __atomic_load_n(&issued_seq_, __ATOMIC_ACQUIRE);
    /* ① 空闲：没有任何未退休提交。清掉计时起点并返回 —— 空闲时间不是卡死时间。 */
    if (issued == 0u || retired >= issued) {
        last_retire_seen_ = retired;
        last_progress_ns_ = 0u;
        RingUnlock();
        return false;
    }
    /* ② 有未退休提交，且 retired 前进了：CP 有进展，从现在重新计时。 */
    if (retired != last_retire_seen_) {
        last_retire_seen_ = retired;
        last_progress_ns_ = NowNs();
        RingUnlock();
        return false;
    }
    if (last_progress_ns_ == 0u) {
        last_progress_ns_ = NowNs();
        RingUnlock();
        return false;
    }
    const UINT64 now_ns = NowNs();
    if (now_ns <= last_progress_ns_) {   /* 时钟没动/回绕：不判超时 */
        RingUnlock();
        return false;
    }
    const UINT64 gap_ns = now_ns - last_progress_ns_;
    if (gap_ns <= kAsyncStallNs) {
        RingUnlock();
        return false;
    }
    if (!stall_diag_done_) {
        stall_diag_done_ = true;
        run_diag = true;
        diag_wptr = wptr_;   /* wptr_ 由 RingLock 保护，锁内取快照后再带出去 */
    }
    RingUnlock();

    if (run_diag) {
        /* 先打日志再读寄存器：诊断有可能在总线上挂死，日志不能再排在它后面。
         * 两步都在锁外（RingUnlock 之后），卡住也不会拖死别的提交者。 */
        LOG_ERROR(TAG_GPU, GPU_CP,
                  "async stall: issued=%u retired=%u wptr_=%u gap=%llu us\n",
                  issued, retired, diag_wptr, (unsigned long long)(gap_ns / 1000ull));
        RingTimeoutDiag(diag_wptr);
    }
    /* 诊断结束（锁外）后再锁存熔断位：与检查都在 RingLock 内。 */
    RingLock();
    __atomic_store_n(&poisoned_, true, __ATOMIC_RELEASE);
    RingUnlock();
    return true;
}

/* 持 RingLock 调用：推进 issued 水位。空闲 → 忙碌的跳变点（本笔提交前
 * retired >= prev_issued）必须立刻刷新异步停滞的计时起点，这样即使两次提交之间
 * 经历了任意长空闲（且期间没人调用过 CheckAsyncStall），新提交的超时计时也严格从
 * "本笔新提交入环时刻"起算。 */
VOID A650Cp::NoteIssuedLocked(UINT32 seq)
{
    const UINT32 prev_issued = __atomic_load_n(&issued_seq_, __ATOMIC_ACQUIRE);
    __atomic_store_n(&issued_seq_, seq, __ATOMIC_RELEASE);
    if (!memptrs_.cpu) return;
    const UINT32 retired =
        static_cast<const volatile UINT32 *>(memptrs_.cpu)[kFenceOffset / 4];
    if (retired >= prev_issued) {
        last_retire_seen_ = retired;
        last_progress_ns_ = NowNs();
    }
}

/* ---------------------------------------------------------------------------
 * 构造一笔 SubmitIbs 的完整 PM4 包（含切表栅栏），返回词数。
 * **必须在 dispatch_lock_ 内、EnsureVmLocked 之后调用**：只有那时 vm_just_switched_
 * 才是本次切表的真实结果（在锁外读到的很可能还是"切表前"的旧值）。
 * IB 的合法性（非 0、4 字节对齐）由调用方先校验，这里只管编码。
 * ------------------------------------------------------------------------ */
UINT32 A650Cp::BuildSubmitPacket(UINT32 *pkt, BOOL vm_fence, const UINT64 *iovas,
                                 const UINT32 *bytes, UINT32 count, UINT32 seq,
                                 UINT32 *scratch_seq_idx, UINT32 *fence_seq_idx)
{
    UINT32 n = 0;
    /* v116 Cp 模式：第一笔跨 VM 提交把 9 词 CP_SMMU_TABLE_UPDATE 前导放在**最前面**
     * （IB 之前），由 CP 在取新地址空间的 IB 之前自己切表。前导首尾各带
     * WAIT_FOR_IDLE/ME，所以它同时取代了下面 Cpu 模式的 2 词切表栅栏。
     * 这一步零 drain、零 MMIO —— 跨进程提交的 5–8 ms 停顿就消失在这里。 */
    if (cp_switch_pending_) {
        n += BuildCpTableUpdate(pkt, pending_ttbr0_);
    } else if (vm_fence) {
        /* 切表栅栏（P0）：EnsureVmLocked 刚写过 CB0.TTBR0 时，在 prologue **最前面**插
         * CP_WAIT_FOR_IDLE(0x26) + CP_WAIT_FOR_ME(0x13)。它们让 CP 的 PFP 预取与 ME 在
         * 取**新地址空间**的 IB 之前严格同步（adreno_iommu.c 在写 TTBR0 前后同样是
         * cp_wait_for_idle + cp_wait_for_me），而这两个包就是 ring 里的普通包 ——
         * 零额外 round-trip、零 MMIO。 */
        pkt[n++] = Pm4Type7(0x26u, 0);
    }
    /* CP_WAIT_FOR_ME（0x13，count=0）：kgsl 在切页表与发 IB 之前都先等 ME 空闲
     * （adreno_pm4types.h:339 的 cp_wait_for_me）。 */
    pkt[n++] = Pm4Type7(0x13u, 0);
    /* prologue：三个事件写（UCHE / CCU depth / CCU color invalidate）。 */
    for (UINT32 i = 0; i < 3; i++) {
        pkt[n++] = Pm4Type7(kCpEventWrite, 1);
        pkt[n++] = (i == 0) ? kEventUcheInvalidate
                  : (i == 1) ? kEventCcuInvalDepth : kEventCcuInvalColor;
    }
    for (UINT32 i = 0; i < count; i++) {
        /* 明确打出每个 IB 的长度：IB 传大了会把后面的 0 当 type-0 执行，CP 只报
         * opcode error 且 rptr 不推进，很难从症状反推回"长度写错了"。 */
        LOG_DEBUG(TAG_GPU, GPU_CP, "ib[%u] iova=0x%llx bytes=%u dwords=%u\n",
                  i, (unsigned long long)iovas[i], bytes[i], bytes[i] / 4);
        pkt[n++] = Pm4Type7(kCpIndirectBuffer, kIndirectPayload);
        pkt[n++] = (UINT32)(iovas[i] & 0xffffffffull);
        pkt[n++] = (UINT32)(iovas[i] >> 32);
        pkt[n++] = bytes[i] / 4;
    }
    /* 诊断（审计 P1-7）：fence 包前用 TYPE4 把 seq 写进 CP_SCRATCH(2)=0x885。
     * 编码见 A650Pm4.h 的 Pm4Type4（count 不减 1、带偶校验位）；这里
     * Pm4Type4(0x885, 1) = 0x48088501。参考实现用同一编码写同一个寄存器：
     * J716fA650Cp.c:464 / J716fA650Ring.cpp:216 emitFence。
     * 超时时 RingTimeoutDiag 读回它：等于本次 seq = CP 已走到 fence；
     * 是上一次的 seq = CP 卡在 IB 段之前。 */
    if (scratch_seq_idx) *scratch_seq_idx = n + 1;
    pkt[n++] = Pm4Type4(kCpScratch2, 1);
    pkt[n++] = seq;
    const UINT64 fence_iova = kMemptrsIova + kFenceOffset;
    pkt[n++] = Pm4Type7(kCpEventWrite, 4);
    pkt[n++] = kEventCacheFlush | kEventIrq;
    pkt[n++] = (UINT32)(fence_iova & 0xffffffffull);
    pkt[n++] = (UINT32)(fence_iova >> 32);
    if (fence_seq_idx) *fence_seq_idx = n;
    pkt[n++] = seq;
    return n;
}

Result A650Cp::SubmitIbs(const UINT64 *iovas, const UINT32 *bytes, UINT32 count,
                         UINT32 seq, UINT32 *fence_out)
{
    /* GAP-22 Phase 1/2：无 VM 参数的提交 = 内核地址空间（CB0 上的 kernel_vm_）。 */
    return SubmitIbsVm(kKernelVm, iovas, bytes, count, seq, fence_out);
}

Result A650Cp::SubmitIbsVm(UINT32 vm, const UINT64 *iovas, const UINT32 *bytes, UINT32 count,
                           UINT32 seq, UINT32 *fence_out)
{
    if (!ready_ || (count && (!iovas || !bytes))) return Result::Argument;
    /* 容量账（**每个 IB 占 4 词**，不是注释里曾经写的 3 词）：
     *   1        (CP_WAIT_FOR_IDLE，**仅切表后的首个包**，见 BuildSubmitPacket)
     * + 1        (CP_WAIT_FOR_ME)
     * + 9        (v116 CP_SMMU_TABLE_UPDATE 前导，**仅 Cp 模式跨 VM 的首个包**；
     *             它与上面两个同步词互斥，但它们各自最多出现一次，所以按最坏情况
     *             叠加取上界 —— 见下面 static_assert 的第二条栈上限)
     * + 3 x 2    (prologue 三条 CP_EVENT_WRITE，每条头+1 数据)
     * + 128 x 4  (CP_INDIRECT_BUFFER：头 + [lo, hi, dwords])
     * + 2        (CP_SCRATCH(2) TYPE4：头 + seq，诊断用，见下)
     * + 5        (fence：CP_EVENT_WRITE 头 + [event, lo, hi, seq])
     * = 536 词 = 2144 B（内核栈 2.5 KiB 预算内）。定义成具名常量并在下面
     * static_assert，改任何一项都会在编译期爆。 */
    constexpr UINT32 kMaxIbs = abi::kMaxBuffers;
    constexpr UINT32 kPktWords = 1 + 1 + 9 + 3 * 2 + kMaxIbs * (1 + kIndirectPayload) + 2 + 5;
    static_assert(kPktWords == 536, "SubmitIbs packet size drifted; update the comment above");
    /* 栈包硬上限：2.5 KiB（与 A650BoArena::LookupMany 的栈预算同一口径）。 */
    static_assert(kPktWords * 4 <= 2560, "SubmitIbs packet exceeds the 2.5 KiB stack budget");
    if (count > kMaxIbs) return Result::Argument;
    /* IB 合法性校验必须**先于任何副作用**：建包已经挪到 EnsureVmLocked（可能切表）
     * 之后，这条判据留在这里，保证坏参数不会先切一次表再报错。 */
    for (UINT32 i = 0; i < count; i++) {
        if (!bytes[i] || (bytes[i] & 3u)) return Result::Argument;   /* 必须 4 字节对齐 */
    }
    UINT32 pkt[kPktWords] = {0};
    UINT32 scratch_seq_idx = 0;
    UINT32 fence_seq_idx = 0;

    /* P0-2：**不要**清零 memptrs.fence（旧代码在此写 `mp[kFenceOffset/4] = 0;`）。
     * 每次 Submit 都把上一次已完成的 fence 抹回 0，会：① 让并发 WaitFence 的
     * “≥ seq”判据在提交瞬间由真变假（fence 倒退）；② 破坏单调语义
     * （客户端可以把 fence 当作有序时间线）。CP 是唯一写者，CPU 只读。 */
    /* **必须**在推进 ring 之前把调用方写过的 IB 内容排空：IB 在非缓存映射上写，
     * 但写仍会经过 CPU 的写缓冲。没有这个屏障，CP 可能在 IB 数据落盘前就拿到
     * ring 更新，取到旧的 IB 内容 —— 现象是"CP 停在第一个 IB 之后不动"
     * （同型机实现的原话：no maintenance the CP stopped at the end of the first IB）。
     * 参考实现提交前也是先 `dsb sy` 再写 WPTR。 */
#ifdef DAGU_GPU_KERNEL
    __asm__ __volatile__("dsb sy" ::: "memory");
#endif
    TRACE_SPAN_BEGIN(tSubmit);
    /* 谁走“直推”分支：
     *  - 内核：真中断必须在投递（gIrqReady && !gIrqMasked），完成等待靠 SPI 唤醒；
     *  - host：没有 GIC，async_ 打开时也必须能走这条分支，否则单测根本造不出
     *    “入环即返”的语义（host 上没有中断控制器）。
     * async_ 为真时本分支在入环成功后**直接返回**，不等 fence（M5 异步提交）。 */
#ifdef DAGU_GPU_KERNEL
    const BOOL irq_kick =
        (__atomic_load_n(&irq::gIrqReady, __ATOMIC_ACQUIRE) != 0u &&
         __atomic_load_n(&irq::gIrqMasked, __ATOMIC_ACQUIRE) == 0u);
#else
    const BOOL irq_kick =
        async_ || (__atomic_load_n(&irq::gIrqReady, __ATOMIC_ACQUIRE) != 0u &&
                   __atomic_load_n(&irq::gIrqMasked, __ATOMIC_ACQUIRE) == 0u);
#endif
    if (irq_kick) {
        /* M6 真中断直推路径：RingLock 内仅做“确认有空间 → 分配单调 seq → 入环 → 写 WPTR”，
         * 零忙等立刻释放 RingLock；完成等待交给锁外 WaitFence()（同步）或客户端自己的
         * WaitFence（异步）。 */
        /* GAP-22 Phase 2：切表 + 入环 + 推 WPTR 必须是一个原子步骤 —— 否则另一个
         * 连接的 EnsureVmLocked 可能在本包入环之后、CP 取指之前把 CB0.TTBR0 换走，
         * 这个包就会在**别人的**地址空间里被解释（跨进程读显存/随机 fault）。
         * 锁序：dispatch → ring，与 Map/Unmap 的 smmu→pt→pool 严格同向。 */
        DispatchLock();
        {
            const Result staged = EnsureVmLocked(vm);
            if (staged != Result::Ok) {
                DispatchUnlock();
                TRACE_SPAN_END(tSubmit, TAG_GPU, GPU_CP, 0x34u, (UINT64)seq);
                return staged;
            }
        }
        /* 包必须在切表**之后**构造：切表栅栏（CP_WAIT_FOR_IDLE）要跟着本次切表的
         * 真实结果走，而 vm_just_switched_ 只在 dispatch_lock_ 内才可信。 */
        const UINT32 n = BuildSubmitPacket(pkt, vm_just_switched_, iovas, bytes, count,
                                           seq, &scratch_seq_idx, &fence_seq_idx);
        RingLock();
        if (__atomic_load_n(&poisoned_, __ATOMIC_ACQUIRE)) {
            const UINT32 rejects = ++poison_rejects_;
            RingUnlock();
            DispatchUnlock();
            if (rejects <= 3u || (rejects % 1024u) == 0u) {
                LOG_ERROR(TAG_GPU, GPU_CP, "submit rejected: CP poisoned (rejects=%u)\n", rejects);
            }
            TRACE_SPAN_END(tSubmit, TAG_GPU, GPU_CP, 0x34u, (UINT64)seq);
            return Result::Fault;
        }
        /* 红线 #1（防空号死锁）：**先确认环里有空间再签 seq**。
         * 旧顺序是“先 NextFenceSeq() 再 RingEnqueue()”：环满（Busy）时序号已经被消耗，
         * 异步模式下调用方把 Busy 当瞬态重试，于是序号一路空转，而 memptrs.fence 只会被
         * 后来的成功提交抬高 —— 那个空号永远不会落地，等它的客户端就是死等。
         * 这里在锁内提前判空间：Busy 直接返回，**不分配 seq、不推进 gFenceSeq / issued_seq_、
         * 不记 last_* 系列（否则超时诊断会指向一次从未入环的提交）。 */
        Result r = RingSpaceFor(n);
        if (r != Result::Ok) {
            RingUnlock();
            DispatchUnlock();
            if (r == Result::Busy) {
                const UINT32 full = ++ring_full_logs_;
                if (full <= 3u || (full % 1024u) == 0u) {
                    LOG_ERROR(TAG_GPU, GPU_CP, "submit deferred: ring full (count=%u)\n", full);
                }
            } else if (r == Result::Fault) {
                /* RingSpaceFor 的 fail-closed：rptr 越界，环状态已不可信（poisoned_
                 * 已在锁内锁存）。诊断必须在锁外做 —— 读总线可能卡死。 */
                LOG_ERROR(TAG_GPU, GPU_CP,
                          "submit refused: rptr out of range (ring_dwords=%u), ring poisoned\n",
                          (UINT32)(layout::kRingBytes / 4));
                RingTimeoutDiag(wptr_);
            }
            TRACE_SPAN_END(tSubmit, TAG_GPU, GPU_CP, 0x34u, (UINT64)seq);
            return r;
        }
        if (seq == 0u) {
            seq = NextFenceSeq();
            pkt[scratch_seq_idx] = seq;
            pkt[fence_seq_idx] = seq;
        }
        last_seq_ = seq;
        last_ib_count_ = count;
        last_ib0_iova_ = count ? iovas[0] : 0ull;
        last_ib0_bytes_ = count ? bytes[0] : 0u;
        UINT32 want = 0;
        r = RingEnqueue(pkt, n, &want);
        if (r == Result::Ok) {
            io_.Barrier();
            r = WriteWptrFenced(want);
        }
        if (r == Result::Ok) {
            /* 切表栅栏/前导已随首包入环：清标志，后续包不再带 CP_WAIT_FOR_IDLE。 */
            vm_just_switched_ = false;
            /* v116：包真的进环且 WPTR 推出去了 —— 切表前导也随之排队，现在才把
             * ring_vm_ 记成新的目标 VM（失败则保持旧值，下一笔会重发前导）。 */
            CommitCpTableUpdateLocked();
            /* 只有包**真的进了环、WPTR 也推出去**之后，才抬 issued 水位（release）。
             * 读者看到 issued 即代表“这个 seq 的包一定在环里且已交给 CP”。
             * NoteIssuedLocked：若本笔之前 GPU 空闲（retired >= prev_issued），
             * 在锁内把异步停滞计时起点刷新到本笔入环时刻 —— 空闲多久都不误判。 */
            NoteIssuedLocked(seq);
        } else {
            /* 没进环：前导还留在本地 pkt 里，硬件没有任何变化 —— 撤销 pending 即可。 */
            cp_switch_pending_ = false;
            pending_ttbr0_ = 0;
            pending_vm_ = kKernelVm;
        }
        RingUnlock();
        /* 到这里“切表 + 入环 + 推 WPTR”已经完成：dispatch 锁可以放了。
         * 之后的异步停滞检查（可能跑 RingTimeoutDiag 读 MMIO）与同步 WaitFence
         * 都在锁外，绝不把 dispatch_lock_ 带进外部等待。 */
        DispatchUnlock();
        if (r != Result::Ok) {
            TRACE_SPAN_END(tSubmit, TAG_GPU, GPU_CP, 0x34u, (UINT64)seq);
            return r;
        }
        if (fence_out) *fence_out = seq;
        /* 入环+WPTR 已成功且 dispatch/ring 锁都已释放：此时才记 DCVS 时间戳并唤醒。 */
        DcvsNoteSubmit(NowNs());
        if (async_) {
            /* M5：真正异步 —— **不调用 WaitFence(seq)**。客户端拿到 fence_out 后按自己的
             * 节奏等（Turnip 在 vkQueueSubmit 尾部、显示端只查 FenceProgress）。
             *
             * 但"没人在等"也意味着"没人会报挂死"：每次异步提交顺手做一次 O(1)、
             * 零 MMIO 的停滞检查。issued 在前进而 retired 在 kAsyncStallNs 内一次都没
             * 动过 = 异步挂死，熔断（poisoned_）并**返回 Timeout 而不是 Busy** ——
             * Busy 会被调用方当瞬态重试，等于把挂死藏起来。 */
            const UINT32 retired =
                static_cast<const volatile UINT32 *>(memptrs_.cpu)[kFenceOffset / 4];
            if (CheckAsyncStall(retired)) {
                LOG_ERROR(TAG_GPU, GPU_CP, "async submit: CP stalled, submit %u failed\n", seq);
                TRACE_SPAN_END(tSubmit, TAG_GPU, GPU_CP, 0x34u, (UINT64)seq);
                return Result::Timeout;
            }
            TRACE_SPAN_END(tSubmit, TAG_GPU, GPU_CP, 0x34u, (UINT64)seq);
            return Result::Ok;
        }
        const Result wr = WaitFence(seq);
        if (wr == Result::Timeout) {
            /* 异步模式下的挂死检测：这个 seq 已经在 issued 水位里（提交成功、只是当时没人等），
             * 一旦有人在同步路径上超时，就必须把 CP 锁死并补一次诊断 —— 否则异步提交
             * 挂死后永远没人报到。同步模式照旧无条件锁存。诊断一律在锁外做。 */
            const BOOL async_issued =
                async_ && seq <= __atomic_load_n(&issued_seq_, __ATOMIC_ACQUIRE);
            RingLock();
            __atomic_store_n(&poisoned_, true, __ATOMIC_RELEASE);
            RingUnlock();
            RingTimeoutDiag(async_issued ? wptr_ : want);
        }
        TRACE_SPAN_END(tSubmit, TAG_GPU, GPU_CP, 0x34u, (UINT64)seq);
        return wr;
    }

    /* 降级/轮询路径（dagu-gpu-irq=0、attach 失败或 host 单测）：沿用原 SubmitGate 消费等待。
     * GAP-22 Phase 2：dispatch_lock 包住「EnsureVmLocked + SubmitGate」——
     * SubmitGate 会一直忙等到 CP 消费完（rptr 追上 wptr），这段时间里 CB0.TTBR0 必须
     * 钉死在本 VM 上，否则另一个连接的提交会把表切走而本包还在执行。 */
    DispatchLock();
    {
        const Result staged = EnsureVmLocked(vm);
        if (staged != Result::Ok) {
            DispatchUnlock();
            TRACE_SPAN_END(tSubmit, TAG_GPU, GPU_CP, 0x34u, (UINT64)seq);
            return staged;
        }
    }
    /* 同 irq 分支：包在切表之后构造，栅栏跟着本次切表的真实结果走。 */
    const UINT32 n = BuildSubmitPacket(pkt, vm_just_switched_, iovas, bytes, count,
                                       seq, &scratch_seq_idx, &fence_seq_idx);
    if (seq == 0u) {
        seq = NextFenceSeq();
        pkt[scratch_seq_idx] = seq;
        pkt[fence_seq_idx] = seq;
    }
    const Result r = SubmitGate(pkt, n, seq, count,
                                count ? iovas[0] : 0ull,
                                count ? bytes[0] : 0u);
    if (r == Result::Ok) {
        /* SubmitGate 返回 Ok 时 CP 已经消费完整条包（栅栏/切表前导生效），清标志；
         * 仍在 dispatch_lock_ 内。 */
        vm_just_switched_ = false;
        CommitCpTableUpdateLocked();
    } else {
        cp_switch_pending_ = false;
        pending_ttbr0_ = 0;
        pending_vm_ = kKernelVm;
    }
    DispatchUnlock();
    if (r != Result::Ok) {
        TRACE_SPAN_END(tSubmit, TAG_GPU, GPU_CP, 0x34u, (UINT64)seq);
        return r;
    }
    /* 降级路径没有中断，但 issued 水位同样只反映“已入环”：SubmitGate 返回 Ok 之前
     * 它已经等到 CP 消费（rptr 追上 wptr），所以这一步是安全的。
     * 与中断路径同样在 RingLock 内推进，并在空闲→忙碌时刷新停滞计时起点。 */
    RingLock();
    NoteIssuedLocked(seq);
    RingUnlock();
    if (fence_out) *fence_out = seq;
    /* 降级路径同样在 DispatchUnlock 之后：只写时间戳+唤醒，不碰 HFI。 */
    DcvsNoteSubmit(NowNs());
    const Result wr = WaitFence(seq);
    TRACE_SPAN_END(tSubmit, TAG_GPU, GPU_CP, 0x34u, (UINT64)seq);
    return wr;
}

Result A650Cp::SubmitDirect(const UINT32 *pkt, UINT32 dwords)
{
    if (!ready_ || !pkt || !dwords) return Result::Argument;
#ifdef DAGU_GPU_KERNEL
    __asm__ __volatile__("dsb sy" ::: "memory");
#endif
    /* RingSubmit 里已经等到 CP 消费（rptr/memptrs[0] 追上 wptr）。 */
    return RingSubmit(pkt, dwords);
}

} // namespace dagu_gpu

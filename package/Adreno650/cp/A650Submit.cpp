/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* 提交协议层：IB 提交、fence 等待、自检、时间戳与状态。
 * SK-01 从 cp/A650Cp.cpp 原样搬移，未改任何寄存器/协议行为。 */
#include "A650Cp.h"
#include "A650Abi.h"
#include "A650Layout.h"
#include "A650Pm4.h"
#include "A650Regs.h"
#include "DebugUtil/DebugUtil.h"
#include "DebugUtil/DebugTrace.h"
#ifdef DAGU_GPU_KERNEL
#include <mach/mach_time.h>
#include <kern/clock.h>                 /* absolutetime_to_nanoseconds()：tick→ns 的唯一正解 */
#endif

namespace dagu_gpu {

namespace {
using layout::kMemptrsIova;
using layout::kScratchIova;
using regs::kCpScratch2;   /* CP_SCRATCH(2)：fence 前的 seq 诊断寄存器 */
} // namespace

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
    for (UINT32 i = 0; i < kPollCount; i++) {
        if (mp[kFenceOffset / 4] >= seq) {
            LOG_VERBOSE(TAG_GPU, GPU_CP, "fence %u seen after %u polls\n", seq, i + 1);
            return Result::Ok;
        }
        io_.DelayUs(kPollDelayUs);
    }
    LOG_ERROR(TAG_GPU, GPU_CP, "fence %u not written (memptrs.fence=0x%x)\n",
              seq, (UINT32)mp[kFenceOffset / 4]);
    return Result::Timeout;
}

Result A650Cp::WaitFenceTimeout(UINT32 seq, UINT64 timeout_ns)
{
    auto *mp = static_cast<volatile UINT32 *>(memptrs_.cpu);
    if (!timeout_ns) {   /* 0 = 只轮询一次，不睡眠 */
        return mp[kFenceOffset / 4] >= seq ? Result::Ok : Result::Timeout;
    }
    /* 上限钳制：timeout_ns 是客户端给的 u64，UINT64_MAX 表示"无限等"。
     * 直接拿它和当前时间相加会 u64 回绕 → 立刻判超时（GAP-02），所以先封顶。
     * 10 s 远大于任何一次正常提交（fence 正常是毫秒级），也不会让客户端线程
     * 无限期占着 IOKit 调用不放。 */
    constexpr UINT64 kMaxWaitNs = 10ull * 1000ull * 1000ull * 1000ull;
    const UINT64 wait_ns = timeout_ns > kMaxWaitNs ? kMaxWaitNs : timeout_ns;
#ifdef DAGU_GPU_KERNEL
    /* 用 CPU 纳秒时钟做截止时间；每次只睡 kPollDelayUs，和普通等待同一节奏。
     * mach_absolute_time() 返回的是 timebase tick，**不是纳秒**：tick→ns 必须过
     * absolutetime_to_nanoseconds()（本包 service/A650UserClient.cpp:246 已在用）。
     * 旧代码的 `/1000u` 既不是换算，也把等待时间整体放大（1:1 timebase 下 1000 倍，
     * 125/3 ns/tick 下 ~41667 倍），100 ms 的 fence 等待会变成数十秒到数十分钟。 */
    UINT64 now_ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &now_ns);
    const UINT64 deadline = now_ns + wait_ns;
    for (;;) {
        if (mp[kFenceOffset / 4] >= seq) return Result::Ok;
        absolutetime_to_nanoseconds(mach_absolute_time(), &now_ns);
        if (now_ns >= deadline) return Result::Timeout;
        io_.DelayUs(kPollDelayUs);
    }
#else
    /* host：没有 mach 时钟，按轮询节奏折算次数（只用于测试，不追求精度）。
     * 用钳制后的 wait_ns：否则 UINT64_MAX 会折算成 ~1.8e13 轮，测试直接挂死。 */
    const UINT64 rounds = wait_ns / (UINT64)kPollDelayUs / 1000u + 1u;
    for (UINT64 i = 0; i < rounds; i++) {
        if (mp[kFenceOffset / 4] >= seq) return Result::Ok;
        io_.DelayUs(kPollDelayUs);
    }
    return Result::Timeout;
#endif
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
    /* 目前没有独立的 fault 中断记账：两个计数都是单调的 0。官方插件用它检测
     * "上下文丢失"，返回恒定值等价于"从未检测到丢失"，不会伪造故障。 */
    if (faults) *faults = 0;
    if (suspends) *suspends = 0;
}

Result A650Cp::SubmitIbs(const UINT64 *iovas, const UINT32 *bytes, UINT32 count,
                         UINT32 seq, UINT32 *fence_out)
{
    if (!ready_ || (count && (!iovas || !bytes))) return Result::Argument;
    /* 容量账（**每个 IB 占 4 词**，不是注释里曾经写的 3 词）：
     *   1  (CP_WAIT_FOR_ME)
     * + 3 x 2  (prologue 三条 CP_EVENT_WRITE，每条头+1 数据)
     * + 128 x 4 (CP_INDIRECT_BUFFER：头 + [lo, hi, dwords])
     * + 2      (CP_SCRATCH(2) TYPE4：头 + seq，诊断用，见下)
     * + 5      (fence：CP_EVENT_WRITE 头 + [event, lo, hi, seq])
     * = 526 词。定义成具名常量并在下面 static_assert，改任何一项都会在编译期爆。 */
    constexpr UINT32 kMaxIbs = abi::kMaxBuffers;
    constexpr UINT32 kPktWords = 1 + 3 * 2 + kMaxIbs * (1 + kIndirectPayload) + 2 + 5;
    static_assert(kPktWords == 526, "SubmitIbs packet size drifted; update the comment above");
    if (count > kMaxIbs) return Result::Argument;
    UINT32 pkt[kPktWords] = {0};
    UINT32 n = 0;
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
        if (!bytes[i] || (bytes[i] & 3u)) return Result::Argument;   /* 必须 4 字节对齐 */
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
    pkt[n++] = Pm4Type4(kCpScratch2, 1);
    pkt[n++] = seq;
    const UINT64 fence_iova = kMemptrsIova + kFenceOffset;
    pkt[n++] = Pm4Type7(kCpEventWrite, 4);
    pkt[n++] = kEventCacheFlush | kEventIrq;
    pkt[n++] = (UINT32)(fence_iova & 0xffffffffull);
    pkt[n++] = (UINT32)(fence_iova >> 32);
    pkt[n++] = seq;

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
    /* 入环 + 等 CP 消费都在 SubmitGate 的 ring 锁内；超时 MMIO 诊断在锁外，
     * 所以走到这里时锁已经放开，后面的 WaitFence 不会再挡别的提交者。 */
    TRACE_SPAN_BEGIN(tSubmit);
    const Result r = SubmitGate(pkt, n, seq, count,
                                count ? iovas[0] : 0ull,
                                count ? bytes[0] : 0u);
    if (r != Result::Ok) {
        TRACE_SPAN_END(tSubmit, TAG_GPU, GPU_TRACE, 2u, (UINT64)seq);
        return r;
    }
    if (fence_out) *fence_out = seq;
    const Result wr = WaitFence(seq);
    TRACE_SPAN_END(tSubmit, TAG_GPU, GPU_TRACE, wr == Result::Ok ? 1u : 3u, (UINT64)seq);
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

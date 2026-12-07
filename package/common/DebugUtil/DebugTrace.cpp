/*
 * DebugTrace.cpp — 轻量无锁 Trace Ring 实现
 *
 * 三条铁律：
 *   1. 零堆分配、零锁、零 libc 依赖（freestanding 内核 + host 测试同源编译）；
 *   2. 关闭时热路径只有一条 relaxed load，打开时也只有一次原子自增；
 *   3. 读侧 seq 双校验：宁可丢条目，也绝不输出半个事件。
 */
#include "DebugUtil/DebugTrace.h"

#if defined(DEBUGUTIL_HOSTED)
#include <chrono>
#include <cstdio>
#else
extern "C" int snprintf(CHAR8 *str, UINTN size, const CHAR8 *fmt, ...)
    DEBUGUTIL_PRINTFLIKE(3, 4);
#endif

/* ============================================================================
 * 状态定义（全在 BSS：16 KiB + 8 B 计数器）
 * ============================================================================ */

UINT32     DebugTrace::enabled       = 0u;
UINT32     DebugTrace::nextSeq_      = 0u;
UINT32     DebugTrace::totalRecorded_ = 0u;
TraceEvent DebugTrace::slots_[kTraceCapacity];

namespace {

/* 主频寄存器：TicksToUs 的换算基准（aarch64 才有） */
#if defined(__aarch64__)
static inline UINT64 ReadCntFrq(void)
{
    UINT64 v = 0ULL;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(v));
    return v;
}
#endif

static VOID Emit(DebugUtil::OutFn out, VOID *ctx, const CHAR8 *s)
{
    if (out != NULL && s != NULL) {
        out(ctx, s);
    }
}

/* 模块/子模块名：查 DebugTags.def 生成的元数据表，越界一律给 "?" */
static const CHAR8 *ModuleNameOf(UINT32 mod)
{
    if (mod >= static_cast<UINT32>(MODULE_MAX)) {
        return "?";
    }
    const CHAR8 *name = DebugUtil::ModuleName(static_cast<ModuleTag>(mod));
    return (name != NULL) ? name : "?";
}

static const CHAR8 *SubNameOf(UINT32 mod, UINT32 sub)
{
    if (mod >= static_cast<UINT32>(MODULE_MAX)) {
        return "?";
    }
    const DebugUtil::ModuleMeta *meta = DebugUtil::GetModuleMeta(static_cast<ModuleTag>(mod));
    if (meta == NULL || meta->subs == NULL || sub >= 64u) {
        return "?";
    }
    for (UINT32 i = 0; i < meta->subCount; ++i) {
        if (static_cast<UINT32>(meta->subs[i].bit) == sub) {
            return (meta->subs[i].name != NULL) ? meta->subs[i].name : "?";
        }
    }
    return "?";
}

/* %llx 在 host 上与内核上都是 UINT64，统一走 unsigned long long 避免格式告警 */
static inline unsigned long long U64ToULL(UINT64 v)
{
    return static_cast<unsigned long long>(v);
}

} /* namespace */

/* ============================================================================
 * 时钟
 * ============================================================================ */

UINT64 DebugTrace::NowTicks(VOID)
{
#if defined(__aarch64__)
    /* EL1 始终可读的虚拟计数（无需 boot-arg，也不受 PMU 使能影响） */
    UINT64 v = 0ULL;
    __asm__ volatile("mrs %0, cntvct_el0" : "=r"(v));
    return v;
#elif defined(DEBUGUTIL_HOSTED)
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    return static_cast<UINT64>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(now).count());
#else
    return 0ULL;
#endif
}

UINT32 DebugTrace::TicksToUs(UINT64 deltaTicks)
{
#if defined(__aarch64__)
    const UINT64 freq = ReadCntFrq();
    if (freq == 0ULL) {
        return 0u;
    }
    /* 先取整秒再算余数，两步都不会溢出（cntfrq 实际 19.2~24 MHz） */
    UINT64 us = (deltaTicks / freq) * 1000000ULL;
    us += ((deltaTicks % freq) * 1000000ULL) / freq;
    if (us > 0xFFFFFFFFULL) {
        us = 0xFFFFFFFFULL;
    }
    return static_cast<UINT32>(us);
#elif defined(DEBUGUTIL_HOSTED)
    /* host 时钟本身就是纳秒 */
    const UINT64 us = deltaTicks / 1000ULL;
    return (us > 0xFFFFFFFFULL) ? 0xFFFFFFFFu : static_cast<UINT32>(us);
#else
    (VOID)deltaTicks;
    return 0u;
#endif
}

/* ============================================================================
 * 写侧
 * ============================================================================ */

VOID DebugTrace::Enable(bool on)
{
    __atomic_store_n(&enabled, on ? 1u : 0u, __ATOMIC_RELAXED);
}

VOID DebugTrace::Clear(VOID)
{
    /* 只在 trace.off 之后调用：先清计数，再作废所有槽的 seq */
    __atomic_store_n(&nextSeq_, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&totalRecorded_, 0u, __ATOMIC_RELAXED);
    for (UINT32 i = 0; i < kTraceCapacity; ++i) {
        __atomic_store_n(&slots_[i].seq, 0u, __ATOMIC_RELAXED);
        slots_[i].ticks   = 0ULL;
        slots_[i].mod     = 0u;
        slots_[i].sub     = 0u;
        slots_[i].eventId = 0u;
        slots_[i].durUs   = 0u;
        slots_[i].arg0    = 0ULL;
    }
}

VOID DebugTrace::Record(ModuleTag mod, UINT32 sub, UINT32 eventId, UINT32 durUs, UINT64 arg0)
{
    if (!IsEnabled()) {
        return;
    }

    /* 时间戳先取：seq 分配后到现场的时间才更贴近事件时刻 */
    const UINT64 ticks = NowTicks();
    const UINT32 seq   = __atomic_add_fetch(&nextSeq_, 1u, __ATOMIC_RELAXED);
    __atomic_add_fetch(&totalRecorded_, 1u, __ATOMIC_RELAXED);

    TraceEvent *slot = &slots_[seq % kTraceCapacity];

    /* 1) 先作废旧内容（写入期间 seq==0，读侧必然跳过） */
    __atomic_store_n(&slot->seq, 0u, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);

    /* 2) 填字段：seq 之外的字段只有本写者会写 */
    slot->ticks   = ticks;
    slot->mod     = static_cast<UINT16>(mod);
    slot->sub     = static_cast<UINT16>(sub);
    slot->eventId = eventId;
    slot->durUs   = durUs;
    slot->arg0    = arg0;

    /* 3) RELEASE 发布：读到 seq 的读者一定读到完整字段 */
    __atomic_store_n(&slot->seq, seq, __ATOMIC_RELEASE);
}

/* ============================================================================
 * 读侧
 * ============================================================================ */

bool DebugTrace::LoadSlot(UINT32 seq, TraceEvent *out)
{
    if (out == NULL || seq == 0u) {
        return false;
    }

    TraceEvent *slot = &slots_[seq % kTraceCapacity];

    /* 双校验：前后两次 seq 都必须等于期望值，否则说明槽已被新事件覆盖 */
    const UINT32 s1 = __atomic_load_n(&slot->seq, __ATOMIC_ACQUIRE);
    if (s1 != seq) {
        return false;
    }

    TraceEvent tmp;
    tmp.ticks   = slot->ticks;
    tmp.seq     = s1;
    tmp.mod     = slot->mod;
    tmp.sub     = slot->sub;
    tmp.eventId = slot->eventId;
    tmp.durUs   = slot->durUs;
    tmp.arg0    = slot->arg0;

    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    const UINT32 s2 = __atomic_load_n(&slot->seq, __ATOMIC_ACQUIRE);
    if (s2 != seq) {
        return false;
    }

    *out = tmp;
    return true;
}

UINT32 DebugTrace::LatestSeq(VOID)
{
    /* 最近一条已分配（或正在分配）的 seq；0 = 环空。
     * 序号由 Clear() 归零后从 1 重新开始，因此 0 永远是"空"。 */
    if (__atomic_load_n(&totalRecorded_, __ATOMIC_ACQUIRE) == 0u) {
        return 0u;
    }
    return __atomic_load_n(&nextSeq_, __ATOMIC_ACQUIRE);
}

UINT32 DebugTrace::GetTotalCount(VOID)
{
    const UINT32 recorded = __atomic_load_n(&totalRecorded_, __ATOMIC_ACQUIRE);
    return (recorded < kTraceCapacity) ? recorded : kTraceCapacity;
}

UINT32 DebugTrace::Snapshot(TraceEvent *outBuf, UINT32 maxEntries)
{
    if (outBuf == NULL || maxEntries == 0u) {
        return 0u;
    }

    const UINT32 count = GetTotalCount();
    const UINT32 last  = LatestSeq();
    if (count == 0u || last == 0u) {
        return 0u;
    }

    const UINT32 want = (maxEntries < count) ? maxEntries : count;

    /* 从旧到新导出最后 want 条：序号区间 [last-want+1 .. last]，按偏移倒推避免回绕 */
    UINT32 written = 0u;
    for (UINT32 i = 0; i < want; ++i) {
        const UINT32 seq = last - (want - 1u - i);
        if (seq == 0u) {
            continue; /* seq 回绕后的空序号 */
        }
        if (LoadSlot(seq, &outBuf[written])) {
            ++written;
        }
    }
    return written;
}

VOID DebugTrace::Dump(UINT32 maxEntries, DebugUtil::OutFn out, VOID *ctx)
{
    if (maxEntries == 0u) {
        maxEntries = 64u;
    }
    if (maxEntries > kTraceCapacity) {
        maxEntries = kTraceCapacity;
    }

    /* 内核栈放不下 16 KiB 快照缓冲：按序号逐条读、边走边打 */
    const UINT32 count = GetTotalCount();
    const UINT32 last  = LatestSeq();
    const UINT32 want  = (maxEntries < count) ? maxEntries : count;

    CHAR8 buf[256];

    /* 头：enabled / cap / count（环内保留数） / shown（本次将打印数） */
    snprintf(buf, sizeof(buf), "[trace] enabled=%u cap=%u count=%u shown=%u\r\n",
             IsEnabled() ? 1u : 0u, kTraceCapacity, count, want);
    Emit(out, ctx, buf);

    if (want == 0u || last == 0u) {
        return;
    }

    UINT64 baseTicks = 0ULL;
    BOOL   haveBase  = false;

    for (UINT32 i = 0; i < want; ++i) {
        const UINT32 seq = last - (want - 1u - i);
        if (seq == 0u) {
            continue;
        }
        TraceEvent ev;
        if (!LoadSlot(seq, &ev)) {
            continue;
        }
        if (!haveBase) {
            baseTicks = ev.ticks;
            haveBase  = true;
        }
        /* +<us> 是相对本次 dump 第一条的时间偏移 */
        const UINT64 delta = (ev.ticks >= baseTicks) ? (ev.ticks - baseTicks) : 0ULL;
        snprintf(buf, sizeof(buf),
                 "#%u +%uus %s::%s ev=%u dur=%uus arg=0x%llx\r\n",
                 ev.seq, TicksToUs(delta),
                 ModuleNameOf(static_cast<UINT32>(ev.mod)),
                 SubNameOf(static_cast<UINT32>(ev.mod), static_cast<UINT32>(ev.sub)),
                 ev.eventId, ev.durUs, U64ToULL(ev.arg0));
        Emit(out, ctx, buf);
    }
}

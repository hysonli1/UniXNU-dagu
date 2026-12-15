/*
 * DebugTrace.cpp — 轻量无锁 Trace Ring v2 实现
 *
 * 三条铁律：
 *   1. 零堆分配、零锁、零 libc 依赖（freestanding 内核 + host 测试同源编译）；
 *   2. 关闭时热路径只有一条 relaxed load，打开时也只有一次原子自增；
 *   3. 读侧 seq 双校验：宁可丢条目，也绝不输出半个事件。
 *
 * v2 相对 v1 的差别：
 *   - 40 B 事件（ticks/arg0/durUs/tid/pid/eventId/flags/mod/sub/cpu/phase/seq），
 *     seq 挪到 +36 当发布字，4096 槽 = 160 KiB；
 *   - Record 归一到一个 TraceRecord 入口，cpu/tid/ISR 由实现按上下文安全取值
 *     （中断上下文绝不碰 current_thread）；
 *   - 新增 TicksFreq / GetTotalRecorded / GetDroppedCount / DumpPage（定宽分页 + CRC16）。
 */
#include "DebugUtil/DebugTrace.h"

#if defined(DEBUGUTIL_HOSTED)
#include <chrono>
#include <cstdio>
#include <unistd.h>                    /* getpid()：host 侧顶替 proc_selfpid() */
#else
/* 内核侧上下文取值：cpu_number() / ml_at_interrupt_context() / current_thread()。
 * 三个头都在当前 XNU 构建的 EXPORT_HDRS 里，且 KERNEL_PRIVATE / XNU_KERNEL_PRIVATE
 * 在 kext 编译线上是打开的（见 scripts/dagu/dagu-{common,usb,gop-display}.py 复用的
 * IOPlatformExpert.cpo.json）。 */
#include <kern/thread.h>               /* current_thread(), thread_tid() */
#include <kern/cpu_number.h>           /* cpu_number() */
#include <machine/machine_routines.h>  /* ml_at_interrupt_context() */

/* 当前进程 pid：bsd/sys/proc.h 声明 `extern int proc_selfpid(void)`，实现在
 * bsd/kern/kern_proc.c 里就是 `return proc_getpid(current_proc())` —— 一次线程指针
 * 解引用加 p->p_pid 读取，无锁、无分配，对 kernproc（内核线程）返回 0。
 * 不 include <sys/proc.h>（会拖进大半个 BSD 头、与 kext 编译线的 visible 集打架），
 * 用本地 extern 声明，做法与 out/.../native-legacy-display/NativeGOPPresenter.cpp 一致。
 * 已核实 kernel.macho：`_proc_selfpid` 是 (__TEXT_EXEC,__text) external，可链接。 */
extern "C" int proc_selfpid(void);

extern "C" int snprintf(CHAR8 *str, UINTN size, const CHAR8 *fmt, ...)
    DEBUGUTIL_PRINTFLIKE(3, 4);
#endif

/* ============================================================================
 * 状态定义（全在 BSS：160 KiB 槽 + 12 B 计数器；slots_ 按 cache line 对齐，
 * 避免多核写者互相把对方的行踢出 L1）
 * ============================================================================ */

UINT32     DebugTrace::enabled       = 0u;
UINT32     DebugTrace::nextSeq_      = 0u;
UINT32     DebugTrace::totalRecorded_ = 0u;
UINT32     DebugTrace::dropped_      = 0u;
alignas(64) TraceEvent DebugTrace::slots_[kTraceCapacity];

namespace {

/* 定宽 E 行的栈缓冲：最长 86 B（含 '\n'），留足余量 */
static constexpr UINT32 kTraceLineCap = 96u;
/* 页头/页尾的栈缓冲 */
static constexpr UINT32 kTraceHeadCap = 160u;

/* 主频寄存器：TicksToUs / TicksFreq 的换算基准（aarch64 才有） */
#if defined(__aarch64__)
static inline UINT64 ReadCntFrq(void)
{
    UINT64 v = 0ULL;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(v));
    return v;
}

#if !defined(DEBUGUTIL_HOSTED)
/* 记录时 IRQ 是否已关：直接读 DAIF.I（一条 MRS，不调函数、不碰 percpu） */
static inline bool IrqMasked(void)
{
    UINT64 daif = 0ULL;
    __asm__ volatile("mrs %0, daif" : "=r"(daif));
    return (daif & 0x80ULL) != 0ULL; /* DAIF.I = bit7 */
}
#endif /* !DEBUGUTIL_HOSTED */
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

/* ============================================================================
 * 上下文取值：cpu / tid / ISR / IRQ_OFF
 *
 * 规则（冻结契约）：
 *   - 先 cpu_number()，它在任何上下文都成立；
 *   - ml_at_interrupt_context() 为真 → pid = tid = 0，flags |= ISR，绝不碰 current_thread
 *     （中断里 current_thread 可能是被打断的任意线程，关联上去只会误导取证）；
 *   - 否则才 thread_tid(current_thread()) 取低 32 位。
 * host 构建三者恒 0（cpu 按契约填 0）。
 * ============================================================================ */

struct TraceContext {
    UINT32 tid;
    UINT8  cpu;
    UINT16 flags;
};

/* 非 ISR 线程上下文里的"当前进程"。只在已经确认不在中断里之后才允许调用：
 * 中断上下文没有"当前进程"这回事（current_proc() 会跟着被打断的线程走）。
 * 返回 0 的两种情况（kernproc 内核线程 / host getpid() 失败）都语义正确：
 * 这条事件就是没有用户进程归属。 */
static inline UINT32 CurrentPid(void)
{
#if defined(DEBUGUTIL_HOSTED)
    const int pid = static_cast<int>(getpid());
    return (pid > 0) ? static_cast<UINT32>(pid) : 0u;
#else
    const int pid = proc_selfpid();
    return (pid > 0) ? static_cast<UINT32>(pid) : 0u;
#endif
}

static TraceContext CaptureContext(UINT16 extraFlags)
{
    TraceContext ctx;
    ctx.tid   = 0u;
    ctx.cpu   = 0u;
    ctx.flags = static_cast<UINT16>(extraFlags & ~(kTraceFlagIsr | kTraceFlagPublished));

#if defined(DEBUGUTIL_HOSTED)
    /* host：没有 processor/thread，全部按契约填 0 */
    (VOID)ctx;
#else
    const int cpu = cpu_number();
    ctx.cpu = static_cast<UINT8>(static_cast<UINT32>(cpu) & 0xffu);

#if defined(__aarch64__)
    if (IrqMasked()) {
        ctx.flags = static_cast<UINT16>(ctx.flags | kTraceFlagIrqOff);
    }
#endif

    if (ml_at_interrupt_context()) {
        ctx.flags = static_cast<UINT16>(ctx.flags | kTraceFlagIsr);
    } else {
        thread_t thread = current_thread();
        if (thread != NULL) {
            ctx.tid = static_cast<UINT32>(thread_tid(thread));
        }
    }

    /* 中断上下文一律 pid = tid = 0（契约）：被打断的线程与这条事件没有归属关系，
     * 记上去只会让 host 侧把 ISR 的耗时算到某个进程头上。 */
    if ((ctx.flags & kTraceFlagIsr) != 0u) {
        ctx.tid = 0u;
    }
#endif
    return ctx;
}

/* CRC16-CCITT（poly=0x1021, init=0xFFFF），按字节喂，覆盖 E 行原文含 '\n' */
static UINT16 Crc16Ccitt(UINT16 crc, const CHAR8 *s, UINT32 len)
{
    for (UINT32 i = 0; i < len; ++i) {
        crc = static_cast<UINT16>(crc ^ (static_cast<UINT16>(static_cast<UINT8>(s[i])) << 8));
        for (UINT32 bit = 0; bit < 8u; ++bit) {
            if ((crc & 0x8000u) != 0u) {
                crc = static_cast<UINT16>(static_cast<UINT16>(crc << 1) ^ 0x1021u);
            } else {
                crc = static_cast<UINT16>(crc << 1);
            }
        }
    }
    return crc;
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

UINT64 DebugTrace::TicksFreq(VOID)
{
#if defined(__aarch64__)
    return ReadCntFrq();
#elif defined(DEBUGUTIL_HOSTED)
    /* host 时钟本身就是纳秒：1 tick = 1 ns */
    return 1000000000ULL;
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
    __atomic_store_n(&dropped_, 0u, __ATOMIC_RELAXED);
    for (UINT32 i = 0; i < kTraceCapacity; ++i) {
        __atomic_store_n(&slots_[i].seq, 0u, __ATOMIC_RELAXED);
        slots_[i].ticks   = 0ULL;
        slots_[i].arg0    = 0ULL;
        slots_[i].durUs   = 0u;
        slots_[i].tid     = 0u;
        slots_[i].pid     = 0u;
        slots_[i].eventId = 0u;
        slots_[i].flags   = 0u;
        slots_[i].mod     = 0u;
        slots_[i].sub     = 0u;
        slots_[i].cpu     = 0u;
        slots_[i].phase   = 0u;
    }
}

VOID DebugTrace::Record(const TraceRecord &rec)
{
    if (!IsEnabled()) {
        return;
    }

    /* 时间戳先取：seq 分配后到现场的时间才更贴近事件时刻；
     * span 由调用点给出开始 tick，这里不再覆盖。 */
    const UINT64 ticks = (rec.ticks != 0ULL) ? rec.ticks : NowTicks();
    const UINT32 seq   = __atomic_add_fetch(&nextSeq_, 1u, __ATOMIC_RELAXED);

    /* seq 回绕到 0：0 是"空槽"哨兵，这一条只能丢（2^32 条才发生一次） */
    if (seq == 0u) {
        __atomic_add_fetch(&dropped_, 1u, __ATOMIC_RELAXED);
        return;
    }
    __atomic_add_fetch(&totalRecorded_, 1u, __ATOMIC_RELAXED);

    const TraceContext ctx = CaptureContext(rec.flags);
    TraceEvent *slot = &slots_[seq % kTraceCapacity];

    /* 1) 先作废旧内容（写入期间 seq==0，读侧必然跳过） */
    __atomic_store_n(&slot->seq, 0u, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);

    /* 2) 填字段：seq 之外的字段只有本写者会写 */
    slot->ticks   = ticks;
    slot->arg0    = rec.arg0;
    slot->durUs   = rec.durUs;
    slot->tid     = ctx.tid;
    /* pid 归属三层（v116 修 v115b 真机 dump 里非 ISR 事件 pid 全 0 的问题）：
     *   1) ISR：恒 0，显式传入的 pid 也不采纳 —— 中断不属于任何进程，current_proc()
     *      只是"被打断的那个线程"，记上去会把 ISR 耗时算到无关进程头上（冻结契约）；
     *   2) 调用方显式给了 pid（TRACE_MARK_PID / 延迟退休等跨线程事件）：信调用方，
     *      只有它知道真实归属；
     *   3) 都没给：非 ISR 时按当前线程上下文补 proc_selfpid()，这是 v115b 缺失的那一步。 */
    {
        const bool isr = (ctx.flags & kTraceFlagIsr) != 0u;
        UINT32 pid = 0u;
        if (!isr) {
            pid = (rec.pid != 0u) ? rec.pid : CurrentPid();
        }
        slot->pid = pid;
    }
    slot->eventId = static_cast<UINT16>(rec.eventId);
    slot->flags   = static_cast<UINT16>(ctx.flags | kTraceFlagPublished);
    slot->mod     = static_cast<UINT8>(static_cast<UINT32>(rec.mod) & 0xffu);
    slot->sub     = static_cast<UINT8>(rec.sub & 0xffu);
    slot->cpu     = ctx.cpu;
    slot->phase   = rec.phase;

    /* 3) RELEASE 发布：读到 seq 的读者一定读到完整字段 */
    __atomic_store_n(&slot->seq, seq, __ATOMIC_RELEASE);
}

VOID DebugTrace::Record(ModuleTag mod, UINT32 sub, UINT32 eventId, UINT32 durUs, UINT64 arg0)
{
    /* v1 源码兼容入口：瞬时点 + 显式耗时 */
    TraceRecord rec = {};
    rec.mod     = mod;
    rec.sub     = static_cast<UINT8>(sub & 0xffu);
    rec.eventId = eventId;
    rec.durUs   = durUs;
    rec.arg0    = arg0;
    rec.phase   = kTracePhaseInstant;
    Record(rec);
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
    tmp.arg0    = slot->arg0;
    tmp.durUs   = slot->durUs;
    tmp.tid     = slot->tid;
    tmp.pid     = slot->pid;
    tmp.eventId = slot->eventId;
    tmp.flags   = slot->flags;
    tmp.mod     = slot->mod;
    tmp.sub     = slot->sub;
    tmp.cpu     = slot->cpu;
    tmp.phase   = slot->phase;
    tmp.seq     = s1;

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

UINT32 DebugTrace::GetTotalRecorded(VOID)
{
    return __atomic_load_n(&totalRecorded_, __ATOMIC_ACQUIRE);
}

UINT32 DebugTrace::GetDroppedCount(VOID)
{
    return __atomic_load_n(&dropped_, __ATOMIC_ACQUIRE);
}

UINT32 DebugTrace::GetLostCount(VOID)
{
    const UINT32 total = GetTotalRecorded();
    const UINT32 count = GetTotalCount();
    return (total > count) ? (total - count) : 0u;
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

    /* 内核栈放不下 160 KiB 快照缓冲：按序号逐条读、边走边打 */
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
                 static_cast<UINT32>(ev.eventId), ev.durUs, U64ToULL(ev.arg0));
        Emit(out, ctx, buf);
    }
}

VOID DebugTrace::DumpPage(UINT32 firstSeq, UINT32 maxCount, DebugUtil::OutFn out, VOID *ctx)
{
    if (out == NULL) {
        return;
    }
    if (maxCount == 0u) {
        maxCount = kTracePageMax;
    }
    if (maxCount > kTracePageMax) {
        maxCount = kTracePageMax;
    }

    const UINT64 freq    = TicksFreq();
    const UINT32 count   = GetTotalCount();
    const UINT32 total   = GetTotalRecorded();
    const UINT32 lost    = GetLostCount();
    const UINT32 dropped = GetDroppedCount();
    const UINT32 last    = LatestSeq();

    /* 环内最老的一条：last - count + 1（count == last 时正好是 1） */
    const UINT32 oldest = (last > count) ? (last - count + 1u) : 1u;
    /* first = 本页第一条的 seq：0 表示"从最老开始"；请求值比环内最老的还老（早被覆盖）
     * 时上钳到最老 —— 头行回的就是真实起点，分页脚本按 first+n 往后走不会卡死。 */
    UINT32 first = (firstSeq == 0u) ? oldest : firstSeq;
    if (first < oldest) {
        first = oldest;
    }

    /* 先收集本页要导出的 seq（≤160 个 UINT32 = 640 B 栈），头行的 n 才是准的 */
    UINT32 pageSeq[kTracePageMax];
    UINT32 planned = 0u;
    if (last != 0u && first <= last) {
        /* 只在 [first, last] 内取，且最多 maxCount 条 */
        const UINT32 room = last - first; /* 本轮可见条数 - 1 */
        const UINT32 want = (room + 1u < maxCount) ? (room + 1u) : maxCount;
        for (UINT32 i = 0; i < want; ++i) {
            const UINT32 seq = first + i;
            if (__atomic_load_n(&slots_[seq % kTraceCapacity].seq, __ATOMIC_ACQUIRE) == seq) {
                pageSeq[planned++] = seq;
            }
        }
    }

    CHAR8 head[kTraceHeadCap];
    const int headLen = snprintf(head, sizeof(head),
                                 "[trace] page v=2 cap=%u freq=%llu first=%u n=%u "
                                 "total=%u lost=%u dropped=%u\n",
                                 kTraceCapacity, U64ToULL(freq), first, planned,
                                 total, lost, dropped);
    if (headLen > 0) {
        Emit(out, ctx, head);
    }

    /* 逐条打印：定宽 86 B/行，CRC 覆盖行原文（含 '\n'，不含 '\r'） */
    UINT16 crc     = 0xFFFFu;
    UINT32 printed = 0u;
    CHAR8  line[kTraceLineCap];
    for (UINT32 i = 0; i < planned; ++i) {
        TraceEvent ev;
        if (!LoadSlot(pageSeq[i], &ev)) {
            continue; /* 这一条在本页生成过程中被覆盖掉了 */
        }
        const int len = snprintf(
            line, sizeof(line),
            "E %08x %012llx %05x %02x %02x %04x %c %08x %08x %02x %04x %016llx\n",
            static_cast<UINT32>(ev.seq),
            U64ToULL(ev.ticks & 0x0000FFFFFFFFFFFFULL),
            static_cast<UINT32>(ev.durUs & 0x000FFFFFu),
            static_cast<UINT32>(ev.mod),
            static_cast<UINT32>(ev.sub),
            static_cast<UINT32>(ev.eventId),
            static_cast<char>(ev.phase),
            ev.pid,
            ev.tid,
            static_cast<UINT32>(ev.cpu),
            static_cast<UINT32>(ev.flags),
            U64ToULL(ev.arg0));
        if (len <= 0) {
            continue;
        }
        const UINT32 used = (static_cast<UINT32>(len) < sizeof(line))
                                ? static_cast<UINT32>(len)
                                : (static_cast<UINT32>(sizeof(line)) - 1u);
        crc = Crc16Ccitt(crc, line, used);
        Emit(out, ctx, line);
        ++printed;
    }

    CHAR8 tail[kTraceHeadCap];
    const int tailLen = snprintf(tail, sizeof(tail), "[trace] end n=%u crc=0x%04x\n",
                                 printed, static_cast<UINT32>(crc));
    if (tailLen > 0) {
        Emit(out, ctx, tail);
    }
}

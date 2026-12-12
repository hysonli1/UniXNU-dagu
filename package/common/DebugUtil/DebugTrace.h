/*
 * DebugTrace.h — 轻量无锁 Trace Ring v2（取证用）
 *
 * 定位：LOG_* 是"人读的文本日志"，DebugTrace 是"机读的固定宽度事件流"。
 *   - 4096 槽 × 40 B = 160 KiB 静态 BSS（alignas(64) 防多核写者共享缓存行），
 *     零堆分配、零锁、零 libc；
 *   - 关闭时热路径只有一次 relaxed 读取（默认关闭，与 DebugUtil 一样默认静默）；
 *   - 环形覆盖写，最近的事件永远在；死机/panic 后可直接 dump 出最后一段时序。
 *
 * 用法：
 *   TRACE_MARK(TAG_GPU, GPU_IRQ, TraceEv_GPU_IRQ_FenceRetire, seq);      // 瞬时点
 *   TRACE_MARK_PID(TAG_GPU, GPU_CLIENT, ev, pid, arg);                   // 带显式 pid
 *   TRACE_SPAN_BEGIN(t0);                                                // 计时开始
 *   ... 被测代码 ...
 *   TRACE_SPAN_END(t0, TAG_GPU, GPU_BO, TraceEv_GPU_BO_WalkPages, pages); // 带耗时打点
 *   TRACE_COUNTER(TAG_GPU, GPU_CP, ev, count);                            // 计数值
 *
 * 读回（DebugConsole 串口命令 trace.*）：
 *   trace.on / trace.off / trace.clear / trace.status / trace.dump [N]
 *   trace.dump <firstSeq> <count>   ← v2 定宽分页，供 host 侧 dagu-trace.py 解码
 *
 * 并发模型（单写者友好、多写者尽力而为）：
 *   Record 用 __atomic_add_fetch 分配 seq，slot = seq % kTraceCapacity；
 *   写入前把 slot.seq 置 0（作废旧内容），字段写完后 flags 带 PUBLISHED、
 *   最后 __ATOMIC_RELEASE 发布 seq（seq 是结构里最后一个字，+36）。
 *   Snapshot / Dump / DumpPage 读侧先 ACQUIRE 校验 seq、拷完字段再校验一次，
 *   seq 变了就丢弃该槽。因此读到的事件要么完整、要么被跳过，不会出现"半个事件"。
 *
 * 时钟：
 *   aarch64 读 cntvct_el0 / cntfrq_el0（EL1 始终可读，无需 boot-arg）；
 *   DEBUGUTIL_HOSTED 用 std::chrono::steady_clock 纳秒（TicksFreq() 报 1e9）。
 */
#ifndef DEBUGTRACE_H
#define DEBUGTRACE_H

#include "types.h"
#include "DebugUtil/DebugUtil.h"

/* 槽数：4096 × 40 B = 160 KiB BSS（一条 L2 cache 行 128 B 的 1280 倍，够一次 M0 取证） */
static constexpr UINT32 kTraceCapacity = 4096u;

/* 单页导出上限：160 条 × 86 B ≈ 13.4 KiB，加头/尾仍低于 CDC 一次应答的 15360 B 门限
 * （DaguUsbCdc.cpp 在分页前检查 freeBytes()，不够就直接回 busy 而不是静默丢行）。 */
static constexpr UINT32 kTracePageMax = 160u;

/* flags：bit0 = ISR 上下文，bit1 = 记录时中断已关，bit15 = 已发布（写者最后置位） */
static constexpr UINT16 kTraceFlagIsr       = 0x0001u;
static constexpr UINT16 kTraceFlagIrqOff    = 0x0002u;
static constexpr UINT16 kTraceFlagPublished = 0x8000u;

/* phase：'X' = span（有开始 tick 与耗时），'i' = instant，'C' = counter */
static constexpr UINT8 kTracePhaseSpan    = 'X';
static constexpr UINT8 kTracePhaseInstant = 'i';
static constexpr UINT8 kTracePhaseCounter = 'C';

/* 单条事件固定 40 B：宽字段在前，seq 压到末位当发布字，无隐式 padding。
 * 字段偏移是 host 侧解码器的硬契约（scripts 里的 dagu-trace.py 按 40 B 步进切片）：
 *   +0 ticks  +8 arg0  +16 durUs  +20 tid  +24 pid  +28 eventId  +30 flags
 *   +32 mod   +33 sub  +34 cpu    +35 phase +36 seq */
struct TraceEvent {
    UINT64 ticks;    /* +0  开始绝对 tick (CNTVCT_EL0)；瞬时点 = 记录时刻 */
    UINT64 arg0;     /* +8  附加参数 */
    UINT32 durUs;    /* +16 耗时微秒；瞬时点/计数器为 0 */
    UINT32 tid;      /* +20 thread_tid() 低 32 位；ISR 与 host 为 0 */
    UINT32 pid;      /* +24 pid 归属：ISR 恒 0；显式 pid 优先；两者都没有时
                      *     由 Record 取内核 proc_selfpid()（host 为 getpid()） */
    UINT16 eventId;  /* +28 事件编号（见 TraceEvents.def） */
    UINT16 flags;    /* +30 bit0=ISR bit1=IRQ_OFF bit15=PUBLISHED */
    UINT8  mod;      /* +32 ModuleTag */
    UINT8  sub;      /* +33 子模块位号 */
    UINT8  cpu;      /* +34 cpu_number()；host 为 0 */
    UINT8  phase;    /* +35 'X'=span 'i'=instant 'C'=counter */
    UINT32 seq;      /* +36 发布序号（0=空槽），最后 RELEASE 写 */
};

static_assert(sizeof(TraceEvent) == 40,
              "TraceEvent must stay 40 B so 4096 slots cost exactly 160 KiB");
static_assert(offsetof(TraceEvent, seq) == 36,
              "seq must be the last word (+36) so its RELEASE store publishes the record");
static_assert(offsetof(TraceEvent, phase) == 35 && offsetof(TraceEvent, cpu) == 34 &&
              offsetof(TraceEvent, sub) == 33 && offsetof(TraceEvent, mod) == 32,
              "TraceEvent byte layout is a host-side contract (+32..+35)");

/* ============================================================================
 * 事件编码唯一真源：TraceEvents.def（kernel 与 host dagu-trace.py 共用）
 * ============================================================================ */
enum TraceEventId : UINT32 {
#define TRACE_EVENT(Mod, Sub, Id, Name) TraceEv_##Sub##_##Name = (Id),
#include "TraceEvents.def"
#undef TRACE_EVENT
    TraceEv_Max = 0xFFFFFFFFu
};

/* 一条待记录事件：由宏在栈上填好后交给 Record()，热路径只有一次调用。
 * ticks == 0 表示"记录时刻"；pid == 0 表示"调用方没有显式 pid" —— Record 在
 * 非 ISR 上下文会用 proc_selfpid() 补上当前进程，ISR 上下文恒 0（见 .cpp 的归属
 * 三层判据）。 */
struct TraceRecord {
    UINT64    ticks;    /* 开始 tick；0 = NowTicks() */
    UINT64    arg0;     /* 附加参数 */
    UINT32    durUs;    /* 耗时微秒（瞬时点为 0） */
    UINT32    pid;      /* 显式 pid；0 = 未指定（非 ISR 由 Record 补 proc_selfpid） */
    UINT32    eventId;  /* TraceEvents.def 的编号 */
    UINT16    flags;    /* 额外 flags（ISR/PUBLISHED 由实现独占，传了也会被清掉） */
    UINT8     phase;    /* kTracePhase* */
    UINT8     sub;      /* 子模块位号 */
    ModuleTag mod;      /* 模块 */
};

class DebugTrace {
public:
    /* 全局开关（默认 0 = 全静默）：热路径唯一读取的变量 */
    static UINT32 enabled;

    static inline bool IsEnabled()
    {
        return __atomic_load_n(&enabled, __ATOMIC_RELAXED) != 0u;
    }

    /* 开关：关闭不清空环形区，便于 panic 后先 off 再 dump */
    static VOID Enable(bool on);

    /* 清空环形区与全部计数（请在 trace.off 后调用，非并发安全） */
    static VOID Clear(VOID);

    /* 单调时钟原始 tick */
    static UINT64 NowTicks(VOID);

    /* tick 频率（Hz）：aarch64 = cntfrq_el0，host = 1e9（steady_clock 纳秒），未知 = 0 */
    static UINT64 TicksFreq(VOID);

    /* tick 差值 → 微秒（aarch64 按 cntfrq_el0 分段换算防溢出） */
    static UINT32 TicksToUs(UINT64 deltaTicks);

    /* 记录一条事件：仅 IsEnabled() 时原子分配槽并写入（先字段、最后 RELEASE 发布 seq）。
     * cpu / tid / ISR 在实现内部按上下文安全取值，调用点不需要关心。 */
    static VOID Record(const TraceRecord &rec);

    /* v1 源码兼容：等价的"瞬时点 + 显式耗时"记录（旧的 5 参数调用点不用改）。
     * ticks 取记录时刻，phase 为 'i'，durUs 原样保留。 */
    static VOID Record(ModuleTag mod, UINT32 sub, UINT32 eventId, UINT32 durUs, UINT64 arg0);

    /* 已保留事件数 = min(累计记录数, kTraceCapacity) */
    static UINT32 GetTotalCount(VOID);

    /* 累计记录数（UINT32 回绕）；不封顶，用于算"被覆盖掉多少条" */
    static UINT32 GetTotalRecorded(VOID);

    /* 因序号回绕等原因主动丢弃的记录数（正常恒 0） */
    static UINT32 GetDroppedCount(VOID);

    /* 已被环形覆盖掉的记录数 = max(累计 - 环内保留, 0) */
    static UINT32 GetLostCount(VOID);

    /* 按时间从旧到新导出最多 min(maxEntries, kTraceCapacity, count) 条有效槽，返回实际条数 */
    static UINT32 Snapshot(TraceEvent *outBuf, UINT32 maxEntries);

    /* v1 人读格式：头 + 每条 "#<seq> +<us>us <MOD>::<sub> ev=<id> dur=<us>us arg=0x<hex>" */
    static VOID Dump(UINT32 maxEntries, DebugUtil::OutFn out, VOID *ctx);

    /* v2 定宽分页（trace.dump <firstSeq> <count>）：头 + 每条 86 B 的 E 行 + 尾行 CRC。
     *   firstSeq = 0 表示"环内最老的一条"；比环内最老的还老时上钳到最老。
     *   maxCount 上限 kTracePageMax（160）。头行的 first 是**本页第一条的 seq**，
     *   头行 n = 本次计划导出的条数，尾行 n = 实际打印的条数（并发覆盖时二者会差）。
     *   分页脚本按 `next = first + n` 往后走，遇到 n = 0 即到环形末尾。
     *   CRC16-CCITT(poly=0x1021, init=0xFFFF) 覆盖全部 E 行字节（含 '\n'，不含 '\r'）。 */
    static VOID DumpPage(UINT32 firstSeq, UINT32 maxCount, DebugUtil::OutFn out, VOID *ctx);

private:
    /* 读侧：seq 双校验拷贝一个槽；槽已被覆盖/为空则返回 false */
    static bool LoadSlot(UINT32 seq, TraceEvent *out);
    /* 扫出当前最大的有效 seq（0 = 环空） */
    static UINT32 LatestSeq(VOID);

    static UINT32     nextSeq_;        /* 累计记录序号（1 起） */
    static UINT32     totalRecorded_;  /* 累计记录数（UINT32 回绕） */
    static UINT32     dropped_;        /* 丢弃计数（正常 0） */
    alignas(64) static TraceEvent slots_[kTraceCapacity];
};

/* ============================================================================
 * 强类型打点宏：Sub 必须属于 Mod，写错子模块直接编译期报错
 * ============================================================================ */

/* 纯打点：瞬时点，durUs 恒为 0，pid 由内核按上下文填 */
#define TRACE_MARK(Mod, Sub, Event, Arg0)                                       \
    do {                                                                        \
        const ::ModuleSubTrait<(Mod)>::Type dagu_trace_sub_ = (Sub);            \
        if (::DebugTrace::IsEnabled()) {                                        \
            ::TraceRecord dagu_trace_rec_ = {};                     \
            dagu_trace_rec_.mod     = (Mod);                                    \
            dagu_trace_rec_.sub     = static_cast<UINT8>(                       \
                static_cast<UINT32>(dagu_trace_sub_));                          \
            dagu_trace_rec_.eventId = static_cast<UINT32>(Event);               \
            dagu_trace_rec_.arg0    = static_cast<UINT64>(Arg0);                \
            dagu_trace_rec_.phase   = ::kTracePhaseInstant;                     \
            ::DebugTrace::Record(dagu_trace_rec_);                              \
        }                                                                       \
    } while (0)

/* 带显式 pid 的瞬时点（用户态发起、跨线程关联时用） */
#define TRACE_MARK_PID(Mod, Sub, Event, Pid, Arg0)                              \
    do {                                                                        \
        const ::ModuleSubTrait<(Mod)>::Type dagu_trace_sub_ = (Sub);            \
        if (::DebugTrace::IsEnabled()) {                                        \
            ::TraceRecord dagu_trace_rec_ = {};                     \
            dagu_trace_rec_.mod     = (Mod);                                    \
            dagu_trace_rec_.sub     = static_cast<UINT8>(                       \
                static_cast<UINT32>(dagu_trace_sub_));                          \
            dagu_trace_rec_.eventId = static_cast<UINT32>(Event);               \
            dagu_trace_rec_.pid     = static_cast<UINT32>(Pid);                 \
            dagu_trace_rec_.arg0    = static_cast<UINT64>(Arg0);                \
            dagu_trace_rec_.phase   = ::kTracePhaseInstant;                     \
            ::DebugTrace::Record(dagu_trace_rec_);                              \
        }                                                                       \
    } while (0)

/* 计数器打点：phase='C'，durUs 恒 0，值放 arg0（只讲"这一刻是多少"） */
#define TRACE_COUNTER(Mod, Sub, Event, Value)                                   \
    do {                                                                        \
        const ::ModuleSubTrait<(Mod)>::Type dagu_trace_sub_ = (Sub);            \
        if (::DebugTrace::IsEnabled()) {                                        \
            ::TraceRecord dagu_trace_rec_ = {};                     \
            dagu_trace_rec_.mod     = (Mod);                                    \
            dagu_trace_rec_.sub     = static_cast<UINT8>(                       \
                static_cast<UINT32>(dagu_trace_sub_));                          \
            dagu_trace_rec_.eventId = static_cast<UINT32>(Event);               \
            dagu_trace_rec_.arg0    = static_cast<UINT64>(Value);               \
            dagu_trace_rec_.phase   = ::kTracePhaseCounter;                     \
            ::DebugTrace::Record(dagu_trace_rec_);                              \
        }                                                                       \
    } while (0)

/* 计时开始：关闭时 Var 为 0，TRACE_SPAN_END 据此跳过（不产生虚假耗时） */
#define TRACE_SPAN_BEGIN(Var)                                                   \
    const UINT64 Var =                                                          \
        ::DebugTrace::IsEnabled() ? ::DebugTrace::NowTicks() : 0ULL

/* 计时结束并打点：ticks = 开始时刻 Var，durUs = (now - Var) 微秒，phase='X' */
#define TRACE_SPAN_END(Var, Mod, Sub, Event, Arg0)                              \
    do {                                                                        \
        const ::ModuleSubTrait<(Mod)>::Type dagu_trace_sub_ = (Sub);            \
        if ((Var) != 0ULL && ::DebugTrace::IsEnabled()) {                       \
            const UINT64 dagu_trace_now_ = ::DebugTrace::NowTicks();            \
            ::TraceRecord dagu_trace_rec_ = {};                     \
            dagu_trace_rec_.mod     = (Mod);                                    \
            dagu_trace_rec_.sub     = static_cast<UINT8>(                       \
                static_cast<UINT32>(dagu_trace_sub_));                          \
            dagu_trace_rec_.eventId = static_cast<UINT32>(Event);               \
            dagu_trace_rec_.ticks   = (Var);                                    \
            dagu_trace_rec_.durUs   = ::DebugTrace::TicksToUs(                  \
                dagu_trace_now_ - (Var));                                       \
            dagu_trace_rec_.arg0    = static_cast<UINT64>(Arg0);                \
            dagu_trace_rec_.phase   = ::kTracePhaseSpan;                        \
            ::DebugTrace::Record(dagu_trace_rec_);                              \
        }                                                                       \
    } while (0)

/* 同上，但带显式 pid */
#define TRACE_SPAN_END_PID(Var, Mod, Sub, Event, Pid, Arg0)                     \
    do {                                                                        \
        const ::ModuleSubTrait<(Mod)>::Type dagu_trace_sub_ = (Sub);            \
        if ((Var) != 0ULL && ::DebugTrace::IsEnabled()) {                       \
            const UINT64 dagu_trace_now_ = ::DebugTrace::NowTicks();            \
            ::TraceRecord dagu_trace_rec_ = {};                     \
            dagu_trace_rec_.mod     = (Mod);                                    \
            dagu_trace_rec_.sub     = static_cast<UINT8>(                       \
                static_cast<UINT32>(dagu_trace_sub_));                          \
            dagu_trace_rec_.eventId = static_cast<UINT32>(Event);               \
            dagu_trace_rec_.ticks   = (Var);                                    \
            dagu_trace_rec_.durUs   = ::DebugTrace::TicksToUs(                  \
                dagu_trace_now_ - (Var));                                       \
            dagu_trace_rec_.pid     = static_cast<UINT32>(Pid);                 \
            dagu_trace_rec_.arg0    = static_cast<UINT64>(Arg0);                \
            dagu_trace_rec_.phase   = ::kTracePhaseSpan;                        \
            ::DebugTrace::Record(dagu_trace_rec_);                              \
        }                                                                       \
    } while (0)

#endif /* DEBUGTRACE_H */

/*
 * DebugTrace.h — 轻量无锁 Trace Ring（取证用）
 *
 * 定位：LOG_* 是"人读的文本日志"，DebugTrace 是"机读的固定宽度事件流"。
 *   - 固定 512 槽 × 32 B = 16 KiB 静态 BSS，零堆分配、零锁、零 libc；
 *   - 关闭时热路径只有一次 relaxed 读取（默认关闭，与 DebugUtil 一样默认静默）；
 *   - 环形覆盖写，最近的事件永远在；死机/panic 后可直接 dump 出最后一段时序。
 *
 * 用法：
 *   TRACE_MARK(TAG_GPU, GPU_TRACE, 0x11, fence);            // 打点
 *   TRACE_SPAN_BEGIN(t0);                                   // 计时开始
 *   ... 被测代码 ...
 *   TRACE_SPAN_END(t0, TAG_GPU, GPU_TRACE, 0x12, status);   // 带耗时打点
 *
 * 读回（DebugConsole 串口命令 trace.*）：
 *   trace.on / trace.off / trace.clear / trace.status / trace.dump [N] / trace.help
 *
 * 并发模型（单写者友好、多写者尽力而为）：
 *   Record 用 __atomic_add_fetch 分配 seq，slot = seq % kTraceCapacity；
 *   写入前把 slot.seq 置 0（作废旧内容），字段写完后 __ATOMIC_RELEASE 发布 seq。
 *   Snapshot / Dump 读侧先 ACQUIRE 校验 seq、拷完字段再校验一次，seq 变了就丢弃该槽。
 *   因此读到的事件要么完整、要么被跳过，不会出现"半个事件"。
 *
 * 时钟：
 *   aarch64 读 cntvct_el0 / cntfrq_el0（EL1 始终可读，无需 boot-arg）；
 *   DEBUGUTIL_HOSTED 用 std::chrono::steady_clock 纳秒。
 */
#ifndef DEBUGTRACE_H
#define DEBUGTRACE_H

#include "types.h"
#include "DebugUtil/DebugUtil.h"

/* 槽数：512 × 32 B = 16 KiB BSS（一条 L2 cache 行 128 B 的 128 倍，够一次 M0 取证） */
static constexpr UINT32 kTraceCapacity = 512u;

/* 单条事件固定 32 B：宽字段在前，紧凑排布，无隐式 padding */
struct TraceEvent {
    UINT64 ticks;    /* NowTicks()：aarch64 = cntvct_el0，host = 单调纳秒 */
    UINT32 seq;      /* 1 起单调序号；0 表示空槽（读侧校验用） */
    UINT16 mod;      /* ModuleTag，Dump 时经 GetModuleMeta 解析名字 */
    UINT16 sub;      /* 该模块的子模块位号 */
    UINT32 eventId;  /* 调用点自定义事件编号 */
    UINT32 durUs;    /* TRACE_SPAN_* 的耗时（微秒）；TRACE_MARK 填 0 */
    UINT64 arg0;     /* 附加参数：地址 / 计数 / 返回值 */
};

static_assert(sizeof(TraceEvent) == 32,
              "TraceEvent must stay 32 B so 512 slots cost exactly 16 KiB");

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

    /* 清空环形区与计数（请在 trace.off 后调用，非并发安全） */
    static VOID Clear(VOID);

    /* 单调时钟原始 tick */
    static UINT64 NowTicks(VOID);

    /* tick 差值 → 微秒（aarch64 按 cntfrq_el0 分段换算防溢出） */
    static UINT32 TicksToUs(UINT64 deltaTicks);

    /* 记录一条事件：仅 IsEnabled() 时原子分配槽并写入（先字段、最后 RELEASE 发布 seq） */
    static VOID Record(ModuleTag mod, UINT32 sub, UINT32 eventId, UINT32 durUs, UINT64 arg0);

    /* 已保留事件数 = min(累计记录数, kTraceCapacity) */
    static UINT32 GetTotalCount(VOID);

    /* 按时间从旧到新导出最多 min(maxEntries, kTraceCapacity, count) 条有效槽，返回实际条数 */
    static UINT32 Snapshot(TraceEvent *outBuf, UINT32 maxEntries);

    /* 直接打印：头 + 每条 "#<seq> +<us>us <MOD>::<sub> ev=<id> dur=<us>us arg=0x<hex>" */
    static VOID Dump(UINT32 maxEntries, DebugUtil::OutFn out, VOID *ctx);

private:
    /* 读侧：seq 双校验拷贝一个槽；槽已被覆盖/为空则返回 false */
    static bool LoadSlot(UINT32 seq, TraceEvent *out);
    /* 扫出当前最大的有效 seq（0 = 环空） */
    static UINT32 LatestSeq(VOID);

    static UINT32     nextSeq_;        /* 累计记录序号（1 起） */
    static UINT32     totalRecorded_;  /* 累计记录数（UINT32 回绕） */
    static TraceEvent slots_[kTraceCapacity];
};

/* ============================================================================
 * 强类型打点宏：Sub 必须属于 Mod，写错子模块直接编译期报错
 * ============================================================================ */

/* 纯打点：durUs 恒为 0 */
#define TRACE_MARK(Mod, Sub, Event, Arg0)                                       \
    do {                                                                        \
        const ::ModuleSubTrait<(Mod)>::Type dagu_trace_sub_ = (Sub);            \
        if (::DebugTrace::IsEnabled()) {                                        \
            ::DebugTrace::Record((Mod),                                         \
                                 static_cast<UINT32>(dagu_trace_sub_),          \
                                 static_cast<UINT32>(Event), 0u,                \
                                 static_cast<UINT64>(Arg0));                    \
        }                                                                       \
    } while (0)

/* 计时开始：关闭时 Var 为 0，TRACE_SPAN_END 据此跳过（不产生虚假耗时） */
#define TRACE_SPAN_BEGIN(Var)                                                   \
    const UINT64 Var =                                                          \
        ::DebugTrace::IsEnabled() ? ::DebugTrace::NowTicks() : 0ULL

/* 计时结束并打点：dur = (now - Var) 微秒 */
#define TRACE_SPAN_END(Var, Mod, Sub, Event, Arg0)                              \
    do {                                                                        \
        const ::ModuleSubTrait<(Mod)>::Type dagu_trace_sub_ = (Sub);            \
        if ((Var) != 0ULL && ::DebugTrace::IsEnabled()) {                       \
            const UINT64 dagu_trace_now_ = ::DebugTrace::NowTicks();            \
            const UINT32 dagu_trace_dur_ =                                      \
                ::DebugTrace::TicksToUs(dagu_trace_now_ - (Var));               \
            ::DebugTrace::Record((Mod),                                         \
                                 static_cast<UINT32>(dagu_trace_sub_),          \
                                 static_cast<UINT32>(Event),                    \
                                 dagu_trace_dur_,                               \
                                 static_cast<UINT64>(Arg0));                    \
        }                                                                       \
    } while (0)

#endif /* DEBUGTRACE_H */

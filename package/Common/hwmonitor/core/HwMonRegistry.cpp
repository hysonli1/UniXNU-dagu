/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* HWMonitor 并发核心（v3）：定长槽表 + 句柄/generation + 每槽 SeqLock + group 运行时掩码。
 *
 * 六条不变式（单测与 MT 压测就是按它们写的断言）：
 *   1. **结构锁与数据槽彻底分离**：`gTableLock` 只在 register/unregister/建 group 时出现；
 *      publish 与 read 一次都不碰它（也就不会和结构变更互相等死）。
 *   2. **每槽独立 SeqLock**：`seq` 偶数=稳定、奇数=写入中。写侧按
 *      `store(seq, s+1, RELEASE)` → 写值 → `store(seq, s+2, RELEASE)` 提交；
 *      读侧 `s1`、拷快照、`fence(ACQUIRE)`、`s2`，相等才算拿到完整一致的一份。
 *   3. **句柄永不误指**：低 12 位 = slot_index+1，高 20 位 = generation。注册/注销都会让
 *      generation 前进一格，所以旧句柄的 publish/read 在第一次原子校验就失败 —— 槽位被
 *      复用给别的节点之后也一样。
 *   4. **注销与并发写者/回调互斥**：unregister 先在同一事务里清 used 并推进 generation
 *      （所有新 publish 立刻失败），再等本槽 `writers`/`inflight` 归零，之后才让位。
 *      槽内存永不释放（.bss 定长），所以无锁读者不会被 UAF 咬到。
 *   5. **回调节点（PULL / write_fn）在锁外执行**：进回调前 `inflight++` 并复核 generation，
 *      回调里可以安全地再调用本文件的任何 API；但不得阻塞、不得反手 unregister 自己。
 *   6. **掩码是运行时开关**：publish 关闭 → 一个字节都不写；read/read_u64/format_kv 关闭 →
 *      整条跳过，回调根本不会被调用；list 仍列出（带 enabled 列），运维要能看见"有节点但被关"。
 *
 * 0 堆、0 静态构造器：槽表/掩码表全在 .bss，全部字段由函数写入。
 */
#include "HwMonRegistry.h"

#include "../HWMonitor.h"
#include "HwMonText.h"

#if !defined(HW_MONITOR_HOST_TEST)
#include <kern/clock.h>
#include <mach/mach_time.h>
#else
#include <time.h>
#endif

namespace {

/* ------------------------------------------------------------------ 槽位表 --- */

/* 一个槽位。**结构字段**（group_idx/level/inflight/kind/perms/multi_writer/write_lock/
 * read_fn/read_u64_fn/write_fn/ctx）只在 `gTableLock` 内、且本槽 used==0 的窗口里改写；
 * **数据区**（seq/generation/writers/used/valid/updated_us/u64/i64/str/path/group/unit）
 * 由 SeqLock 保护，无锁读者只读这一片。 */
struct Slot {
    /* ---- 结构字段（低频；注册期在 used==0 窗口内写） ---- */
    UINT32 group_idx;
    UINT32 level;
    UINT32 inflight;      /* Pull/写回调在跑的个数 */
    UINT32 exclusive;     /* 1 = 结构变更中：publish/回调一律让路（见 AcquireSlotExclusive） */
    HwMonReadFn read_fn;
    HwMonReadU64Fn read_u64_fn;
    HwMonWriteFn write_fn;
    VOID *ctx;

    /* ---- SeqLock 数据区 ---- */
    volatile UINT32 seq;  /* 偶数稳定 / 奇数写入中 */
    UINT32 generation;    /* 句柄高位；注册与注销都 ++ */
    UINT32 writers;       /* 正在做写事务的个数（unregister 等它归零） */
    volatile UINT32 used; /* 1 = 已注册 */
    UINT8 kind;           /* HwMonKind */
    UINT8 perms;          /* HW_MON_PERM_* */
    UINT8 multi_writer;   /* 1 = 多写者，publish 需拿 write_lock */
    UINT8 write_lock;     /* 1 字节自旋锁（仅 multi_writer 用） */
    UINT8 valid;          /* 1 = 至少成功 publish 过一次且未被 invalidate */
    UINT8 pad1[3];
    UINT64 updated_us;    /* 最近一次 publish 的单调时钟（微秒） */
    UINT64 u64;
    INT64 i64;
    CHAR8 str[HW_MON_MAX_VALUE];
    CHAR8 path[HW_MON_MAX_PATH];
    CHAR8 group[HW_MON_MAX_GROUP];
    CHAR8 unit[HW_MON_MAX_UNIT];
};

/* group -> 运行时掩码。`used` 最后以 release 发布，所以无锁扫描不会看到半截名字。 */
struct GroupMask {
    CHAR8 name[HW_MON_MAX_GROUP_NAME];
    volatile UINT32 used;
    volatile UINT32 mask;
};

Slot gSlots[HW_MON_MAX_NODES];
GroupMask gGroups[HW_MON_MAX_GROUPS];
UINT32 gDefaultMask = HW_MON_LVL_BASIC;
UINT32 gTableLock;
HwMonClockUsFn gClockUs;

/* SeqLock 读重试上限：64 次足够扛过任何"短函数"写者；超了如实报 EBUSY，不撒谎。 */
constexpr UINT32 kSeqReadRetries = 64u;
/* 等回调退出的有界自旋（回调契约为短函数）。 */
constexpr UINT32 kIdleSpins = 1u << 20;
/* write() 的入参上限：节点写的都是 0/1、MHz、亮度这类短值，超长就是调用错误。 */
constexpr UINTN kWriteValueCap = 96u;

/* ------------------------------------------------------------------ 小工具 --- */

inline VOID CpuRelax(VOID)
{
#if defined(__aarch64__)
    __asm__ volatile("yield" ::: "memory");
#elif defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#endif
}

inline VOID LockTable(VOID)
{
    while (__atomic_exchange_n(&gTableLock, 1u, __ATOMIC_ACQUIRE) != 0u) CpuRelax();
}

inline VOID UnlockTable(VOID)
{
    __atomic_store_n(&gTableLock, 0u, __ATOMIC_RELEASE);
}

UINT64 NowUs(VOID)
{
    HwMonClockUsFn fn = __atomic_load_n(&gClockUs, __ATOMIC_ACQUIRE);
    if (fn != nullptr) return fn();
#if defined(HW_MONITOR_HOST_TEST)
    struct timespec ts;
    (VOID)clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<UINT64>(ts.tv_sec) * 1000000ULL +
           static_cast<UINT64>(ts.tv_nsec) / 1000ULL;
#else
    UINT64 ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000ULL;
#endif
}

UINT32 EffectivePerms(UINT8 perms)
{
    return (perms == 0u) ? HW_MON_PERM_R : static_cast<UINT32>(perms);
}

UINT32 NormalizeLevel(UINT32 level)
{
    return (level == 0u) ? HW_MON_LVL_BASIC : (level & HW_MON_LVL_ALL);
}

BOOL NameIsAll(const CHAR8 *name)
{
    if (name == nullptr) return true;
    return HwMonStrLen(name) == 3u && (name[0] == 'a' || name[0] == 'A') &&
           (name[1] == 'l' || name[1] == 'L') && (name[2] == 'l' || name[2] == 'L');
}

BOOL NameIsWildcard(const CHAR8 *name)
{
    return name != nullptr && name[0] == '*' && name[1] == '\0';
}

BOOL SameText(const CHAR8 *a, const CHAR8 *b)
{
    if (a == nullptr || b == nullptr) return a == b;
    UINTN i = 0;
    for (; a[i] != '\0' && b[i] != '\0'; ++i) {
        if (a[i] != b[i]) return false;
    }
    return a[i] == b[i];
}

/* ---------------------------------------------------------------- 句柄编解码 -- */

HwMonHandle MakeHandle(UINTN index, UINT32 generation)
{
    const UINT32 slot = static_cast<UINT32>(index) + 1u;
    return (generation << HW_MON_HANDLE_GEN_SHIFT) | (slot & HW_MON_HANDLE_SLOT_MASK);
}

/* 解出槽下标与 generation；非法（0 句柄 / 低 12 位为 0 / 下标越界）返回 FALSE。 */
BOOL DecodeHandle(HwMonHandle handle, UINTN *out_index, UINT32 *out_generation)
{
    const UINT32 slot = handle & HW_MON_HANDLE_SLOT_MASK;
    if (slot == 0u) return false;
    const UINTN index = static_cast<UINTN>(slot - 1u);
    if (index >= HW_MON_MAX_NODES) return false;
    if (out_index != nullptr) *out_index = index;
    if (out_generation != nullptr) {
        *out_generation = static_cast<UINT32>(handle >> HW_MON_HANDLE_GEN_SHIFT);
    }
    return true;
}

/* generation 前进一格，跳过 0 且不越过高 20 位上限（回到 1 继续用，句柄仍不会误指）。 */
UINT32 NextGeneration(UINT32 generation)
{
    UINT32 next = generation + 1u;
    if (next == 0u || next > HW_MON_HANDLE_GEN_MAX) next = 1u;
    return next;
}

/* ------------------------------------------------------------------ 掩码表 --- */

GroupMask *FindGroupLocked(const CHAR8 *name)
{
    if (name == nullptr || name[0] == '\0') return nullptr;
    const UINTN want = HwMonStrLen(name);
    for (UINTN i = 0; i < HW_MON_MAX_GROUPS; ++i) {
        if (__atomic_load_n(&gGroups[i].used, __ATOMIC_ACQUIRE) == 0u) continue;
        if (HwMonStrLen(gGroups[i].name) != want) continue;
        if (SameText(gGroups[i].name, name)) return &gGroups[i];
    }
    return nullptr;
}

GroupMask *EnsureGroupLocked(const CHAR8 *name, UINT32 mask)
{
    GroupMask *g = FindGroupLocked(name);
    if (g != nullptr) return g;
    if (name == nullptr || name[0] == '\0') return nullptr;
    if (HwMonStrLen(name) >= HW_MON_MAX_GROUP_NAME) return nullptr;
    for (UINTN i = 0; i < HW_MON_MAX_GROUPS; ++i) {
        if (__atomic_load_n(&gGroups[i].used, __ATOMIC_ACQUIRE) != 0u) continue;
        (VOID)HwMonCopyText(gGroups[i].name, sizeof(gGroups[i].name), name);
        __atomic_store_n(&gGroups[i].mask, mask, __ATOMIC_RELEASE);
        __atomic_store_n(&gGroups[i].used, 1u, __ATOMIC_RELEASE); /* used 最后发布 */
        return &gGroups[i];
    }
    return nullptr;
}

/* 无锁按名字查掩码（group 只会被追加，used 最后发布）。 */
UINT32 MaskForGroup(const CHAR8 *group)
{
    if (group == nullptr || group[0] == '\0') {
        return __atomic_load_n(&gDefaultMask, __ATOMIC_RELAXED);
    }
    const UINTN want = HwMonStrLen(group);
    for (UINTN i = 0; i < HW_MON_MAX_GROUPS; ++i) {
        if (__atomic_load_n(&gGroups[i].used, __ATOMIC_RELAXED) == 0u) continue;
        if (HwMonStrLen(gGroups[i].name) != want) continue;
        if (SameText(gGroups[i].name, group)) {
            return __atomic_load_n(&gGroups[i].mask, __ATOMIC_RELAXED);
        }
    }
    return __atomic_load_n(&gDefaultMask, __ATOMIC_RELAXED);
}

/* 槽内 group_idx -> 当前生效掩码；下标越界（注册竞态）按默认掩码处理，绝不越界读。 */
UINT32 MaskForGroupIndex(UINT32 group_idx)
{
    if (group_idx >= HW_MON_MAX_GROUPS) {
        return __atomic_load_n(&gDefaultMask, __ATOMIC_RELAXED);
    }
    if (__atomic_load_n(&gGroups[group_idx].used, __ATOMIC_RELAXED) == 0u) {
        return __atomic_load_n(&gDefaultMask, __ATOMIC_RELAXED);
    }
    return __atomic_load_n(&gGroups[group_idx].mask, __ATOMIC_RELAXED);
}

/* 无锁按 path 查槽（不拿 gTableLock）。
 *
 * 返回 HW_MON_OK（out_index / out_generation 有效）、HW_MON_ENOENT（确实没有这个 path）、
 * 或 HW_MON_EBUSY（扫到了但目标槽的 SeqLock 在 64 次重试内没稳定过）。
 * **绝不把"忙"说成"不存在"**：否则调用方会以为节点没了，update_* 甚至会重复注册一个。
 *
 * 两遍扫描：第一遍每个槽最多 kSeqReadRetries 次；一个都没找到时再扫一遍 —— 只有第二遍也
 * 确定"没有任何槽在那段时间里抖动"才回答 ENOENT。 */
INT32 FindSlotByPath(const CHAR8 *path, UINTN *out_index, UINT32 *out_generation)
{
    if (path == nullptr || path[0] == '\0') return HW_MON_EINVAL;
    const UINTN want = HwMonStrLen(path);
    if (want >= HW_MON_MAX_PATH) return HW_MON_EINVAL;

    for (UINT32 pass = 0; pass < 2u; ++pass) {
        BOOL sawUnstable = false;
        for (UINTN i = 0; i < HW_MON_MAX_NODES; ++i) {
            Slot *s = &gSlots[i];
            BOOL unstable = true;
            for (UINT32 tries = 0; tries < kSeqReadRetries; ++tries) {
                const UINT32 s1 = __atomic_load_n(&s->seq, __ATOMIC_ACQUIRE);
                if ((s1 & 1u) != 0u) {
                    CpuRelax();
                    continue;
                }
                const UINT32 used = __atomic_load_n(&s->used, __ATOMIC_RELAXED);
                const UINT32 generation = __atomic_load_n(&s->generation, __ATOMIC_RELAXED);
                BOOL match = false;
                if (used != 0u && HwMonStrLen(s->path) == want) {
                    match = SameText(s->path, path);
                }
                __atomic_thread_fence(__ATOMIC_ACQUIRE);
                const UINT32 s2 = __atomic_load_n(&s->seq, __ATOMIC_ACQUIRE);
                if (s1 != s2) {
                    CpuRelax();
                    continue;
                }
                unstable = false; /* 本槽稳定：要么命中，要么确定不是它 */
                if (match) {
                    if (out_index != nullptr) *out_index = i;
                    if (out_generation != nullptr) *out_generation = generation;
                    return HW_MON_OK;
                }
                break;
            }
            if (unstable) sawUnstable = true;
        }
        if (!sawUnstable) return HW_MON_ENOENT;
        CpuRelax();
    }
    return HW_MON_EBUSY;
}

/* ------------------------------------------------------------------ 快照 ----- */

/* 一份完整一致的槽位视图。全部字段都在同一个 SeqLock 窗口里拷出。 */
struct SlotView {
    /* 数据区（SeqLock 保护） */
    UINT32 generation;
    UINT32 group_idx;
    UINT32 level;
    UINT8 kind;
    UINT8 perms;
    UINT8 valid;
    UINT64 updated_us;
    UINT64 u64;
    INT64 i64;
    CHAR8 str[HW_MON_MAX_VALUE];
    CHAR8 path[HW_MON_MAX_PATH];
    CHAR8 group[HW_MON_MAX_GROUP];
    CHAR8 unit[HW_MON_MAX_UNIT];
    /* 回调（注册后不变；同样在窗口里拷，保证与 generation 自洽） */
    HwMonReadFn read_fn;
    HwMonReadU64Fn read_u64_fn;
    HwMonWriteFn write_fn;
    VOID *ctx;
};

/* 取一份快照。返回 HW_MON_OK / HW_MON_ENOENT（槽未使用）/ HW_MON_EBUSY（重试耗尽）。
 *
 * 注意：group_idx/level 属于结构字段，只在 used==0 的窗口里被改写；本函数只在 used!=0
 * 的快照上返回值，所以拿到的一定是某次注册之后、尚未注销的一致结构。 */
INT32 SnapshotSlot(UINTN index, SlotView *view)
{
    if (view == nullptr || index >= HW_MON_MAX_NODES) return HW_MON_EINVAL;
    Slot *s = &gSlots[index];

    for (UINT32 tries = 0; tries < kSeqReadRetries; ++tries) {
        const UINT32 s1 = __atomic_load_n(&s->seq, __ATOMIC_ACQUIRE);
        if ((s1 & 1u) != 0u) {
            CpuRelax();
            continue;
        }
        if (__atomic_load_n(&s->used, __ATOMIC_RELAXED) == 0u) return HW_MON_ENOENT;

        view->generation = s->generation;
        view->group_idx = s->group_idx;
        view->level = s->level;
        view->kind = s->kind;
        view->perms = s->perms;
        view->valid = s->valid;
        view->updated_us = s->updated_us;
        view->u64 = s->u64;
        view->i64 = s->i64;
        view->read_fn = s->read_fn;
        view->read_u64_fn = s->read_u64_fn;
        view->write_fn = s->write_fn;
        view->ctx = s->ctx;
        for (UINTN i = 0; i < HW_MON_MAX_VALUE; ++i) view->str[i] = s->str[i];
        for (UINTN i = 0; i < HW_MON_MAX_PATH; ++i) view->path[i] = s->path[i];
        for (UINTN i = 0; i < HW_MON_MAX_GROUP; ++i) view->group[i] = s->group[i];
        for (UINTN i = 0; i < HW_MON_MAX_UNIT; ++i) view->unit[i] = s->unit[i];

        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        const UINT32 s2 = __atomic_load_n(&s->seq, __ATOMIC_ACQUIRE);
        if (s1 != s2) {
            CpuRelax();
            continue;
        }
        if (__atomic_load_n(&s->used, __ATOMIC_RELAXED) == 0u) return HW_MON_ENOENT;
        return HW_MON_OK;
    }
    return HW_MON_EBUSY;
}

BOOL ViewEnabled(const SlotView *view)
{
    return (NormalizeLevel(view->level) & MaskForGroupIndex(view->group_idx)) != 0u;
}

/* ------------------------------------------------------- SeqLock 写事务 ----- */

VOID WriteBegin(Slot *s)
{
    const UINT32 seq = __atomic_load_n(&s->seq, __ATOMIC_RELAXED);
    __atomic_store_n(&s->seq, seq + 1u, __ATOMIC_RELEASE);
}

VOID WriteEnd(Slot *s, UINT32 base)
{
    __atomic_store_n(&s->seq, base + 2u, __ATOMIC_RELEASE);
}

VOID ClearValueLocked(Slot *s)
{
    s->u64 = 0u;
    s->i64 = 0;
    for (UINTN i = 0; i < HW_MON_MAX_VALUE; ++i) s->str[i] = '\0';
}

/* 结构变更的"独占窗口"。
 *
 * 与热路径（publish / 回调）的互斥用经典 Dekker 握手，两边都是 SEQ_CST：
 *   写侧：`exclusive = 1` 然后读 `writers/inflight`；
 *   热侧：`writers++/inflight++` 然后读 `exclusive`。
 * 顺序一致的全序保证至少一边能看到另一边：要么写侧等到热侧收尾，要么热侧看到 exclusive
 * 直接放弃 —— 不存在"两边都以为对方没动"的窗口。
 *
 * 自旋期间**不释放 gTableLock**（热路径根本不需要它，所以不会互相等死）；代价是回调里
 * 不能做结构变更（注册/注销）——这一点写进了 HWMonitor.h 的回调契约。 */
BOOL AcquireSlotExclusive(Slot *s)
{
    __atomic_store_n(&s->exclusive, 1u, __ATOMIC_SEQ_CST);
    for (UINT32 spin = 0; spin < kIdleSpins; ++spin) {
        if (__atomic_load_n(&s->writers, __ATOMIC_SEQ_CST) == 0u &&
            __atomic_load_n(&s->inflight, __ATOMIC_SEQ_CST) == 0u) {
            return true;
        }
        CpuRelax();
    }
    /* 迟迟等不到（有回调卡住了）：解除独占并失败，绝不带着在途写者继续改结构。 */
    __atomic_store_n(&s->exclusive, 0u, __ATOMIC_SEQ_CST);
    return false;
}

VOID ReleaseSlotExclusive(Slot *s)
{
    __atomic_store_n(&s->exclusive, 0u, __ATOMIC_SEQ_CST);
}

/* ------------------------------------------------------------------ 注册 ----- */

struct SlotSpec {
    const CHAR8 *path;
    const CHAR8 *group;
    const CHAR8 *unit;
    UINT8 kind;
    UINT8 perms;
    UINT8 multi_writer;
    UINT32 level;
    HwMonReadFn read_fn;
    HwMonReadU64Fn read_u64_fn;
    HwMonWriteFn write_fn;
    VOID *ctx;
    const CHAR8 *initial_str;
};

/* 注册/覆盖。返回句柄（失败 = HW_MON_INVALID_HANDLE）。
 *
 * 顺序（都在 gTableLock 内）：
 *   a. 事务#1：used=0, valid=0, generation=Next → 旧句柄与旧路径立刻失效；
 *   b. 等 writers/inflight 归零（此时没有别的线程在碰本槽）；
 *   c. 写结构字段 + 拷贝 path/group/unit；
 *   d. 事务#2：used=1, valid=0/1, 初值/字符串 → 新节点生效。
 */
HwMonHandle RegisterSlotLocked(const SlotSpec &spec)
{
    Slot *s = nullptr;
    for (UINTN i = 0; i < HW_MON_MAX_NODES; ++i) {
        if (__atomic_load_n(&gSlots[i].used, __ATOMIC_ACQUIRE) == 0u) continue;
        if (SameText(gSlots[i].path, spec.path)) {
            s = &gSlots[i];
            break;
        }
    }
    if (s == nullptr) {
        for (UINTN i = 0; i < HW_MON_MAX_NODES; ++i) {
            if (__atomic_load_n(&gSlots[i].used, __ATOMIC_ACQUIRE) == 0u) {
                s = &gSlots[i];
                break;
            }
        }
    }
    if (s == nullptr) return HW_MON_INVALID_HANDLE;

    GroupMask *group = EnsureGroupLocked(spec.group, __atomic_load_n(&gDefaultMask,
                                                                    __ATOMIC_RELAXED));
    const UINT32 group_idx =
        (group != nullptr)
            ? static_cast<UINT32>(group - gGroups)
            : HW_MON_MAX_GROUPS; /* 掩码表满：退化为默认掩码，节点仍然可用 */

    /* a. 拿独占窗口：等在途写者/回调收尾（期间本槽 used 仍为 1，不会被别人抢走）。 */
    if (!AcquireSlotExclusive(s)) return HW_MON_INVALID_HANDLE;

    /* b. 让旧的一代失效（若是全新槽位，这一事务只是把 used 再清一次）。 */
    const UINT32 base = __atomic_load_n(&s->seq, __ATOMIC_RELAXED);
    WriteBegin(s);
    __atomic_store_n(&s->used, 0u, __ATOMIC_RELEASE);
    s->valid = 0u;
    __atomic_store_n(&s->generation, NextGeneration(__atomic_load_n(&s->generation,
                                                                    __ATOMIC_RELAXED)),
                     __ATOMIC_RELEASE);
    WriteEnd(s, base);

    /* c. 结构字段：此刻本槽 used==0，读者只会看到"没有这个节点"。 */
    s->group_idx = group_idx;
    s->level = NormalizeLevel(spec.level);
    s->read_fn = spec.read_fn;
    s->read_u64_fn = spec.read_u64_fn;
    s->write_fn = spec.write_fn;
    s->ctx = spec.ctx;
    s->perms = static_cast<UINT8>(EffectivePerms(spec.perms));
    s->multi_writer = spec.multi_writer;
    s->write_lock = 0u;
    __atomic_store_n(&s->writers, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&s->inflight, 0u, __ATOMIC_RELEASE);
    (VOID)HwMonCopyText(s->path, sizeof(s->path), spec.path);
    (VOID)HwMonCopyText(s->group, sizeof(s->group), spec.group);
    (VOID)HwMonCopyText(s->unit, sizeof(s->unit), spec.unit);

    /* d. 事务#2：发布新的一代。注册期初值不受掩码限制（型号常量必须写得进去）。 */
    const UINT32 gen = __atomic_load_n(&s->generation, __ATOMIC_RELAXED);
    const UINT32 final_base = __atomic_load_n(&s->seq, __ATOMIC_RELAXED);
    WriteBegin(s);
    ClearValueLocked(s);
    s->kind = spec.kind;
    if (spec.initial_str != nullptr) {
        (VOID)HwMonCopyText(s->str, sizeof(s->str), spec.initial_str);
        s->valid = 1u;
        s->updated_us = NowUs();
    } else {
        s->valid = 0u;
        s->updated_us = NowUs();
    }
    __atomic_store_n(&s->used, 1u, __ATOMIC_RELEASE);
    WriteEnd(s, final_base);

    ReleaseSlotExclusive(s);
    return MakeHandle(static_cast<UINTN>(s - gSlots), gen);
}

/* 注销：事务里清 used 并推进 generation，然后等写者/回调退出。 */
BOOL UnregisterSlotLocked(Slot *s)
{
    if (!AcquireSlotExclusive(s)) return false;

    const UINT32 base = __atomic_load_n(&s->seq, __ATOMIC_RELAXED);
    WriteBegin(s);
    __atomic_store_n(&s->used, 0u, __ATOMIC_RELEASE);
    s->valid = 0u;
    __atomic_store_n(&s->generation, NextGeneration(__atomic_load_n(&s->generation,
                                                                    __ATOMIC_RELAXED)),
                     __ATOMIC_RELEASE);
    ClearValueLocked(s);
    s->kind = static_cast<UINT8>(HW_MON_U64);
    s->path[0] = '\0';
    s->group[0] = '\0';
    s->unit[0] = '\0';
    WriteEnd(s, base);

    s->read_fn = nullptr;
    s->read_u64_fn = nullptr;
    s->write_fn = nullptr;
    s->ctx = nullptr;
    ReleaseSlotExclusive(s);
    return true;
}

/* ------------------------------------------------------------ 值写入路径 ---- */

/* 写事务（调用方保证已通过 generation/掩码校验并已 writers++）。 */
VOID PublishU64Locked(Slot *s, UINT64 value)
{
    const UINT32 base = __atomic_load_n(&s->seq, __ATOMIC_RELAXED);
    WriteBegin(s);
    s->kind = static_cast<UINT8>(HW_MON_U64);
    s->u64 = value;
    s->i64 = static_cast<INT64>(value);
    s->valid = 1u;
    s->updated_us = NowUs();
    WriteEnd(s, base);
}

VOID PublishI64Locked(Slot *s, INT64 value)
{
    const UINT32 base = __atomic_load_n(&s->seq, __ATOMIC_RELAXED);
    WriteBegin(s);
    s->kind = static_cast<UINT8>(HW_MON_I64);
    s->i64 = value;
    s->u64 = static_cast<UINT64>(value);
    s->valid = 1u;
    s->updated_us = NowUs();
    WriteEnd(s, base);
}

VOID PublishStrLocked(Slot *s, const CHAR8 *value)
{
    const UINT32 base = __atomic_load_n(&s->seq, __ATOMIC_RELAXED);
    WriteBegin(s);
    s->kind = static_cast<UINT8>(HW_MON_STR);
    (VOID)HwMonCopyText(s->str, sizeof(s->str), value);
    s->valid = 1u;
    s->updated_us = NowUs();
    WriteEnd(s, base);
}

/* 句柄发布骨架：句柄 → 槽 + generation 校验 → 掩码 → writers++（SEQ_CST）→ 复核独占/gen
 * →（多写者则拿槽锁）→ 写事务 → 收尾。全程不碰 gTableLock、不查字符串。 */
template <typename PublishFn>
BOOL PublishWithHandle(HwMonHandle handle, PublishFn publish)
{
    UINTN index = 0u;
    UINT32 generation = 0u;
    if (!DecodeHandle(handle, &index, &generation)) return false;
    Slot *s = &gSlots[index];
    if (__atomic_load_n(&s->generation, __ATOMIC_ACQUIRE) != generation) return false;

    const UINT32 group_idx = s->group_idx;
    const UINT32 level = s->level;
    if ((NormalizeLevel(level) & MaskForGroupIndex(group_idx)) == 0u) return false;

    /* 与结构变更的 Dekker 握手：先登记"我在写"，再看独占旗标。 */
    __atomic_add_fetch(&s->writers, 1u, __ATOMIC_SEQ_CST);
    BOOL ok = false;
    if (__atomic_load_n(&s->exclusive, __ATOMIC_SEQ_CST) == 0u &&
        __atomic_load_n(&s->generation, __ATOMIC_ACQUIRE) == generation &&
        __atomic_load_n(&s->used, __ATOMIC_ACQUIRE) != 0u &&
        s->kind != static_cast<UINT8>(HW_MON_PULL)) {
        const BOOL multi = (s->multi_writer != 0u);
        if (multi) {
            while (__atomic_exchange_n(&s->write_lock, 1u, __ATOMIC_ACQUIRE) != 0u) CpuRelax();
        }
        /* 复核：拿到槽锁之后再确认一次（期间 generation 可能已被推进）。 */
        if (__atomic_load_n(&s->generation, __ATOMIC_ACQUIRE) == generation &&
            __atomic_load_n(&s->used, __ATOMIC_ACQUIRE) != 0u) {
            publish(s);
            ok = true;
        }
        if (multi) __atomic_store_n(&s->write_lock, 0u, __ATOMIC_RELEASE);
    }
    __atomic_sub_fetch(&s->writers, 1u, __ATOMIC_SEQ_CST);
    return ok;
}

/* ------------------------------------------------------------ 回调调用 ----- */

/* 在 inflight 保护下调 Pull 读回调。generation 变即放弃（注销/重注册正在发生）。 */
INT32 CallReadU64(UINTN index, const SlotView &view, UINT64 *out)
{
    Slot *s = &gSlots[index];
    if (view.read_u64_fn == nullptr) return HW_MON_EIO;
    for (UINT32 tries = 0; tries < kSeqReadRetries; ++tries) {
        __atomic_add_fetch(&s->inflight, 1u, __ATOMIC_SEQ_CST);
        if (__atomic_load_n(&s->exclusive, __ATOMIC_SEQ_CST) != 0u ||
            __atomic_load_n(&s->generation, __ATOMIC_ACQUIRE) != view.generation ||
            __atomic_load_n(&s->used, __ATOMIC_ACQUIRE) == 0u) {
            __atomic_sub_fetch(&s->inflight, 1u, __ATOMIC_SEQ_CST);
            CpuRelax();
            continue;
        }
        UINT64 value = 0u;
        const BOOL ok = view.read_u64_fn(view.ctx, &value);
        __atomic_sub_fetch(&s->inflight, 1u, __ATOMIC_SEQ_CST);
        if (!ok) return HW_MON_EIO;
        if (out != nullptr) *out = value;
        return HW_MON_OK;
    }
    return HW_MON_EBUSY;
}

INT32 CallReadText(UINTN index, const SlotView &view, CHAR8 *dst, UINTN cap)
{
    Slot *s = &gSlots[index];
    if (view.read_fn == nullptr) return HW_MON_EIO;
    for (UINT32 tries = 0; tries < kSeqReadRetries; ++tries) {
        __atomic_add_fetch(&s->inflight, 1u, __ATOMIC_SEQ_CST);
        if (__atomic_load_n(&s->exclusive, __ATOMIC_SEQ_CST) != 0u ||
            __atomic_load_n(&s->generation, __ATOMIC_ACQUIRE) != view.generation ||
            __atomic_load_n(&s->used, __ATOMIC_ACQUIRE) == 0u) {
            __atomic_sub_fetch(&s->inflight, 1u, __ATOMIC_SEQ_CST);
            CpuRelax();
            continue;
        }
        dst[0] = '\0';
        const UINTN got = view.read_fn(view.ctx, dst, cap - 1u);
        __atomic_sub_fetch(&s->inflight, 1u, __ATOMIC_SEQ_CST);
        const UINTN clamped = (got < cap) ? got : (cap - 1u);
        dst[clamped] = '\0';
        return HW_MON_OK;
    }
    return HW_MON_EBUSY;
}

/* 数值读取：U64/I64 直取，STR 解析有符号十进制，PULL 先 read_u64_fn 再退回解析文本。 */
INT32 ReadNumeric(UINTN index, const SlotView &view, UINT64 *out_u, INT64 *out_i)
{
    switch (static_cast<HwMonKind>(view.kind)) {
        case HW_MON_U64:
            if (out_u != nullptr) *out_u = view.u64;
            if (out_i != nullptr) *out_i = static_cast<INT64>(view.u64);
            return HW_MON_OK;
        case HW_MON_I64:
            if (out_u != nullptr) *out_u = static_cast<UINT64>(view.i64);
            if (out_i != nullptr) *out_i = view.i64;
            return HW_MON_OK;
        case HW_MON_STR: {
            UINT64 u = 0u;
            INT64 i = 0;
            if (!HwMonParseI64(view.str, &i)) {
                if (!HwMonParseU64(view.str, &u)) return HW_MON_EIO;
                i = static_cast<INT64>(u);
            } else {
                u = static_cast<UINT64>(i);
            }
            if (out_u != nullptr) *out_u = u;
            if (out_i != nullptr) *out_i = i;
            return HW_MON_OK;
        }
        case HW_MON_PULL:
        default:
            break;
    }
    if (view.read_u64_fn != nullptr) {
        UINT64 value = 0u;
        const INT32 rc = CallReadU64(index, view, &value);
        if (rc != HW_MON_OK) return rc;
        if (out_u != nullptr) *out_u = value;
        if (out_i != nullptr) *out_i = static_cast<INT64>(value);
        return HW_MON_OK;
    }
    CHAR8 tmp[24];
    const INT32 rc = CallReadText(index, view, tmp, sizeof(tmp));
    if (rc != HW_MON_OK) return rc;
    UINT64 u = 0u;
    INT64 i = 0;
    if (HwMonParseI64(tmp, &i)) {
        u = static_cast<UINT64>(i);
    } else if (!HwMonParseU64(tmp, &u)) {
        return HW_MON_EIO;
    } else {
        i = static_cast<INT64>(u);
    }
    if (out_u != nullptr) *out_u = u;
    if (out_i != nullptr) *out_i = i;
    return HW_MON_OK;
}

/* 新鲜度：valid==0 → ESTALE；max_age_ms!=0 且超窗 → ESTALE。 */
INT32 CheckFreshness(const SlotView &view, UINT64 max_age_ms, UINT64 *out_age_ms)
{
    UINT64 age_ms = 0u;
    const UINT64 now = NowUs();
    if (now > view.updated_us) age_ms = (now - view.updated_us) / 1000ULL;
    if (out_age_ms != nullptr) *out_age_ms = age_ms;
    if (view.valid == 0u) return HW_MON_ESTALE;
    if (max_age_ms != 0u && age_ms > max_age_ms) return HW_MON_ESTALE;
    return HW_MON_OK;
}

/* ------------------------------------------------------------ 文本输出 ----- */

const CHAR8 *KindName(UINT8 kind)
{
    switch (static_cast<HwMonKind>(kind)) {
        case HW_MON_U64: return "u64";
        case HW_MON_I64: return "i64";
        case HW_MON_STR: return "str";
        case HW_MON_PULL: return "pull";
        default: return "?";
    }
}

VOID PermsName(UINT8 perms, CHAR8 *buf, UINTN cap)
{
    const UINT32 p = EffectivePerms(perms);
    if ((p & HW_MON_PERM_RW) == HW_MON_PERM_RW) {
        (VOID)HwMonCopyText(buf, cap, "rw");
    } else if ((p & HW_MON_PERM_W) != 0u) {
        (VOID)HwMonCopyText(buf, cap, "w");
    } else {
        (VOID)HwMonCopyText(buf, cap, "r");
    }
}

BOOL PrefixMatch(const CHAR8 *text, const CHAR8 *prefix, UINTN prefix_len)
{
    if (prefix == nullptr || prefix_len == 0u) return true;
    if (text == nullptr) return false;
    for (UINTN i = 0; i < prefix_len; ++i) {
        if (text[i] != prefix[i]) return false;
        if (text[i] == '\0') return true;
    }
    return true;
}

/* 值字段（已转义）。 */
UINTN AppendValue(UINTN index, const SlotView &view, CHAR8 *buf, UINTN cap, UINTN pos)
{
    switch (static_cast<HwMonKind>(view.kind)) {
        case HW_MON_U64:
            return HwMonAppendU64(buf, cap, pos, view.u64);
        case HW_MON_I64:
            return HwMonAppendI64(buf, cap, pos, view.i64);
        case HW_MON_STR:
            return HwMonAppendEscaped(buf, cap, pos, view.str);
        case HW_MON_PULL:
        default:
            break;
    }
    /* 只提供 read_u64_fn 的数值 Pull 节点直接输出十进制（不加引号，供 TSV/JSON 当数值解析）。 */
    if (view.read_fn == nullptr && view.read_u64_fn != nullptr) {
        UINT64 value = 0u;
        if (CallReadU64(index, view, &value) != HW_MON_OK) return HwMonAppendText(buf, cap, pos, "-");
        return HwMonAppendU64(buf, cap, pos, value);
    }
    /* Pull 节点的文本可能自带 "\r\n" 或多行：双引号包裹并转义，保证 TSV 仍是行内一格。 */
    CHAR8 tmp[HW_MON_MAX_VALUE];
    if (CallReadText(index, view, tmp, sizeof(tmp)) != HW_MON_OK) {
        return HwMonAppendText(buf, cap, pos, "-");
    }
    UINTN len = HwMonStrLen(tmp);
    while (len > 0u && (tmp[len - 1u] == '\n' || tmp[len - 1u] == '\r')) tmp[--len] = '\0';
    pos = HwMonAppendChar(buf, cap, pos, '"');
    pos = HwMonAppendEscaped(buf, cap, pos, tmp);
    return HwMonAppendChar(buf, cap, pos, '"');
}

} /* namespace */

/* --------------------------------------------------------------- 节点 API -- */

extern "C" UINTN hw_mon_node_count(VOID)
{
    UINTN count = 0;
    for (UINTN i = 0; i < HW_MON_MAX_NODES; ++i) {
        SlotView view{};
        if (SnapshotSlot(i, &view) == HW_MON_OK) ++count;
    }
    return count;
}

extern "C" HwMonHandle hw_mon_register_value(const HwMonValueDesc *desc)
{
    if (desc == nullptr || desc->path == nullptr || desc->path[0] == '\0') {
        return HW_MON_INVALID_HANDLE;
    }
    if (HwMonStrLen(desc->path) >= HW_MON_MAX_PATH) return HW_MON_INVALID_HANDLE;
    if (desc->kind == HW_MON_PULL) return HW_MON_INVALID_HANDLE;
    if (HwMonStrLen(desc->group) >= HW_MON_MAX_GROUP) return HW_MON_INVALID_HANDLE;
    if (HwMonStrLen(desc->unit) >= HW_MON_MAX_UNIT) return HW_MON_INVALID_HANDLE;
    const UINT32 perms = EffectivePerms(desc->perms);
    if ((perms & HW_MON_PERM_W) != 0u && desc->write_fn == nullptr) {
        return HW_MON_INVALID_HANDLE;
    }

    SlotSpec spec{};
    spec.path = desc->path;
    spec.group = desc->group;
    spec.unit = desc->unit;
    spec.kind = static_cast<UINT8>(desc->kind);
    spec.perms = static_cast<UINT8>(perms);
    spec.multi_writer = (desc->multi_writer != 0u) ? 1u : 0u;
    spec.level = desc->level;
    spec.write_fn = desc->write_fn;
    spec.ctx = desc->ctx;

    LockTable();
    const HwMonHandle handle = RegisterSlotLocked(spec);
    UnlockTable();
    return handle;
}

extern "C" BOOL hw_mon_register(const HwMonNodeDesc *desc)
{
    if (desc == nullptr || desc->path == nullptr || desc->path[0] == '\0') return false;
    if (HwMonStrLen(desc->path) >= HW_MON_MAX_PATH) return false;
    if (HwMonStrLen(desc->group) >= HW_MON_MAX_GROUP) return false;
    if (HwMonStrLen(desc->unit) >= HW_MON_MAX_UNIT) return false;
    /* Pull 节点至少要有一个回调；只写节点（write-only）也合法。 */
    if (desc->kind == HW_MON_PULL && desc->read_fn == nullptr && desc->read_u64_fn == nullptr &&
        desc->write_fn == nullptr) {
        return false;
    }
    const UINT32 perms = EffectivePerms(desc->perms);
    if ((perms & HW_MON_PERM_W) != 0u && desc->write_fn == nullptr) return false;

    SlotSpec spec{};
    spec.path = desc->path;
    spec.group = desc->group;
    spec.unit = desc->unit;
    spec.kind = static_cast<UINT8>(desc->kind);
    spec.perms = static_cast<UINT8>(perms);
    spec.level = desc->level;
    spec.read_fn = desc->read_fn;
    spec.read_u64_fn = desc->read_u64_fn;
    spec.write_fn = desc->write_fn;
    spec.ctx = desc->ctx;

    LockTable();
    const HwMonHandle handle = RegisterSlotLocked(spec);
    UnlockTable();
    return handle != HW_MON_INVALID_HANDLE;
}

extern "C" BOOL hw_mon_register_str(const CHAR8 *path, const CHAR8 *group, const CHAR8 *unit,
                                    UINT32 level, const CHAR8 *value)
{
    if (path == nullptr || path[0] == '\0') return false;
    if (HwMonStrLen(path) >= HW_MON_MAX_PATH) return false;
    if (HwMonStrLen(group) >= HW_MON_MAX_GROUP) return false;
    if (HwMonStrLen(unit) >= HW_MON_MAX_UNIT) return false;

    SlotSpec spec{};
    spec.path = path;
    spec.group = group;
    spec.unit = unit;
    spec.kind = static_cast<UINT8>(HW_MON_STR);
    spec.level = level;
    spec.initial_str = (value != nullptr) ? value : "";

    LockTable();
    const HwMonHandle handle = RegisterSlotLocked(spec);
    UnlockTable();
    return handle != HW_MON_INVALID_HANDLE;
}

extern "C" BOOL hw_mon_unregister(const CHAR8 *path)
{
    UINTN index = 0u;
    if (FindSlotByPath(path, &index, nullptr) != HW_MON_OK) return false;
    LockTable();
    Slot *s = &gSlots[index];
    if (__atomic_load_n(&s->used, __ATOMIC_ACQUIRE) == 0u) {
        UnlockTable();
        return false;
    }
    const BOOL ok = UnregisterSlotLocked(s);
    UnlockTable();
    return ok;
}

extern "C" BOOL hw_mon_unregister_handle(HwMonHandle handle)
{
    UINTN index = 0u;
    UINT32 generation = 0u;
    if (!DecodeHandle(handle, &index, &generation)) return false;
    LockTable();
    Slot *s = &gSlots[index];
    if (__atomic_load_n(&s->generation, __ATOMIC_ACQUIRE) != generation ||
        __atomic_load_n(&s->used, __ATOMIC_ACQUIRE) == 0u) {
        UnlockTable();
        return false;
    }
    const BOOL ok = UnregisterSlotLocked(s);
    UnlockTable();
    return ok;
}

/* ------------------------------------------------------------ 句柄发布 ----- */

extern "C" BOOL hw_mon_handle_enabled(HwMonHandle handle)
{
    UINTN index = 0u;
    UINT32 generation = 0u;
    if (!DecodeHandle(handle, &index, &generation)) return false;
    Slot *s = &gSlots[index];
    if (__atomic_load_n(&s->generation, __ATOMIC_ACQUIRE) != generation) return false;
    const UINT32 group_idx = s->group_idx; /* 结构字段：generation 校验之后读即安全 */
    const UINT32 level = s->level;
    return (NormalizeLevel(level) & MaskForGroupIndex(group_idx)) != 0u;
}

extern "C" BOOL hw_mon_publish_u64(HwMonHandle handle, UINT64 value)
{
    return PublishWithHandle(handle, [value](Slot *s) { PublishU64Locked(s, value); });
}

extern "C" BOOL hw_mon_publish_i64(HwMonHandle handle, INT64 value)
{
    return PublishWithHandle(handle, [value](Slot *s) { PublishI64Locked(s, value); });
}

extern "C" BOOL hw_mon_publish_str(HwMonHandle handle, const CHAR8 *value)
{
    if (value == nullptr) return false;
    return PublishWithHandle(handle, [value](Slot *s) { PublishStrLocked(s, value); });
}

extern "C" BOOL hw_mon_invalidate_handle(HwMonHandle handle)
{
    return PublishWithHandle(handle, [](Slot *s) {
        const UINT32 base = __atomic_load_n(&s->seq, __ATOMIC_RELAXED);
        WriteBegin(s);
        s->valid = 0u;
        WriteEnd(s, base);
    });
}

/* ------------------------------------------------------ 路径便捷更新 ----- */

/* 查槽（找不到就按 BASIC 值槽自动注册）→ 句柄 → 走同一条无锁发布路径。 */
template <typename PublishFn>
BOOL UpdateByPath(const CHAR8 *path, const CHAR8 *group, const CHAR8 *unit, UINT8 kind,
                  PublishFn publish)
{
    if (path == nullptr || path[0] == '\0') return false;
    if (HwMonStrLen(path) >= HW_MON_MAX_PATH) return false;
    if (HwMonStrLen(group) >= HW_MON_MAX_GROUP) return false;
    if (HwMonStrLen(unit) >= HW_MON_MAX_UNIT) return false;
    UINTN index = 0u;
    UINT32 generation = 0u;
    const INT32 found = FindSlotByPath(path, &index, &generation);
    if (found == HW_MON_EBUSY) return false; /* 忙 ≠ 不存在：绝不重复注册 */
    if (found != HW_MON_OK) {
        SlotSpec spec{};
        spec.path = path;
        spec.group = group;
        spec.unit = unit;
        spec.kind = kind;
        spec.level = HW_MON_LVL_BASIC;
        LockTable();
        const HwMonHandle created = RegisterSlotLocked(spec);
        UnlockTable();
        if (created == HW_MON_INVALID_HANDLE) return false;
        return publish(created);
    }
    return publish(MakeHandle(index, generation));
}

extern "C" BOOL hw_mon_update_u64(const CHAR8 *path, const CHAR8 *group, const CHAR8 *unit,
                                  UINT64 value)
{
    return UpdateByPath(path, group, unit, static_cast<UINT8>(HW_MON_U64),
                        [value](HwMonHandle h) { return hw_mon_publish_u64(h, value); });
}

extern "C" BOOL hw_mon_update_i64(const CHAR8 *path, const CHAR8 *group, const CHAR8 *unit,
                                  INT64 value)
{
    return UpdateByPath(path, group, unit, static_cast<UINT8>(HW_MON_I64),
                        [value](HwMonHandle h) { return hw_mon_publish_i64(h, value); });
}

extern "C" BOOL hw_mon_update_str(const CHAR8 *path, const CHAR8 *group, const CHAR8 *unit,
                                  const CHAR8 *value)
{
    return UpdateByPath(path, group, unit, static_cast<UINT8>(HW_MON_STR),
                        [value](HwMonHandle h) { return hw_mon_publish_str(h, value); });
}

/* ------------------------------------------------------------ 读取路径 ----- */

/* 句柄读取：只适用于值槽（Pull 节点没有句柄）。不查 group 掩码 —— 句柄是调用方
 * 自己注册时拿到的原始访问权；需要掩码语义的消费者请走 path 版本。 */
INT32 ReadHandleNumeric(HwMonHandle handle, UINT64 max_age_ms, UINT64 *out_u, INT64 *out_i,
                        UINT64 *out_age_ms)
{
    UINTN index = 0u;
    UINT32 generation = 0u;
    if (!DecodeHandle(handle, &index, &generation)) return HW_MON_EINVAL;
    SlotView view{};
    const INT32 rc = SnapshotSlot(index, &view);
    if (rc != HW_MON_OK) return rc;
    if (view.generation != generation) return HW_MON_ESTALE;
    if (view.kind == static_cast<UINT8>(HW_MON_PULL)) return HW_MON_EINVAL;
    const INT32 fresh = CheckFreshness(view, max_age_ms, out_age_ms);
    if (fresh != HW_MON_OK) return fresh;
    return ReadNumeric(index, view, out_u, out_i);
}

INT32 ReadPathNumeric(const CHAR8 *path, UINT64 max_age_ms, BOOL force, UINT64 *out_u,
                      INT64 *out_i, UINT64 *out_age_ms)
{
    if (path == nullptr || path[0] == '\0') return HW_MON_EINVAL;
    UINTN index = 0u;
    const INT32 found = FindSlotByPath(path, &index, nullptr);
    if (found != HW_MON_OK) return found; /* ENOENT / EBUSY 原样上报 */
    SlotView view{};
    const INT32 rc = SnapshotSlot(index, &view);
    if (rc != HW_MON_OK) return rc;
    if (!force && !ViewEnabled(&view)) return HW_MON_EACCES;
    /* Pull 节点没有"发布时间"，新鲜度由回调自身负责 → 只要回调成功就算新鲜。 */
    if (view.kind != static_cast<UINT8>(HW_MON_PULL)) {
        const INT32 fresh = CheckFreshness(view, max_age_ms, out_age_ms);
        if (fresh != HW_MON_OK) return fresh;
    } else if (out_age_ms != nullptr) {
        *out_age_ms = 0u;
    }
    return ReadNumeric(index, view, out_u, out_i);
}

extern "C" BOOL hw_mon_read_u64(const CHAR8 *path, UINT64 *out)
{
    if (out == nullptr) return false;
    return ReadPathNumeric(path, 0u, false, out, nullptr, nullptr) == HW_MON_OK;
}

extern "C" BOOL hw_mon_read_i64(const CHAR8 *path, INT64 *out)
{
    if (out == nullptr) return false;
    return ReadPathNumeric(path, 0u, false, nullptr, out, nullptr) == HW_MON_OK;
}

extern "C" BOOL hw_mon_read_u64_force(const CHAR8 *path, UINT64 *out)
{
    if (out == nullptr) return false;
    return ReadPathNumeric(path, 0u, true, out, nullptr, nullptr) == HW_MON_OK;
}

extern "C" INT32 hw_mon_read_u64_fresh(const CHAR8 *path, UINT64 max_age_ms, UINT64 *out,
                                       UINT64 *out_age_ms)
{
    if (out == nullptr) return HW_MON_EINVAL;
    return ReadPathNumeric(path, max_age_ms, false, out, nullptr, out_age_ms);
}

extern "C" INT32 hw_mon_read_i64_fresh(const CHAR8 *path, UINT64 max_age_ms, INT64 *out,
                                       UINT64 *out_age_ms)
{
    if (out == nullptr) return HW_MON_EINVAL;
    return ReadPathNumeric(path, max_age_ms, false, nullptr, out, out_age_ms);
}

extern "C" INT32 hw_mon_read_handle_u64(HwMonHandle handle, UINT64 max_age_ms, UINT64 *out,
                                        UINT64 *out_age_ms)
{
    if (out == nullptr) return HW_MON_EINVAL;
    return ReadHandleNumeric(handle, max_age_ms, out, nullptr, out_age_ms);
}

extern "C" INT32 hw_mon_read_handle_i64(HwMonHandle handle, UINT64 max_age_ms, INT64 *out,
                                        UINT64 *out_age_ms)
{
    if (out == nullptr) return HW_MON_EINVAL;
    return ReadHandleNumeric(handle, max_age_ms, nullptr, out, out_age_ms);
}

/* ------------------------------------------------------------ 写入路径 ----- */

extern "C" INT32 hw_mon_write(const CHAR8 *path, const CHAR8 *val, UINTN len)
{
    if (path == nullptr || path[0] == '\0' || (val == nullptr && len != 0u)) {
        return HW_MON_EINVAL;
    }
    if (len >= kWriteValueCap) return HW_MON_EINVAL;
    CHAR8 local[kWriteValueCap];
    if (val != nullptr) {
        for (UINTN i = 0; i < len; ++i) local[i] = val[i];
    }
    local[len] = '\0';

    UINTN index = 0u;
    const INT32 found = FindSlotByPath(path, &index, nullptr);
    if (found != HW_MON_OK) return found; /* ENOENT / EBUSY 原样上报 */
    SlotView view{};
    const INT32 rc = SnapshotSlot(index, &view);
    if (rc != HW_MON_OK) return rc;
    if ((EffectivePerms(view.perms) & HW_MON_PERM_W) == 0u || view.write_fn == nullptr ||
        !ViewEnabled(&view)) {
        return HW_MON_EACCES;
    }

    Slot *s = &gSlots[index];
    for (UINT32 tries = 0; tries < kSeqReadRetries; ++tries) {
        __atomic_add_fetch(&s->inflight, 1u, __ATOMIC_SEQ_CST);
        if (__atomic_load_n(&s->exclusive, __ATOMIC_SEQ_CST) != 0u ||
            __atomic_load_n(&s->generation, __ATOMIC_ACQUIRE) != view.generation ||
            __atomic_load_n(&s->used, __ATOMIC_ACQUIRE) == 0u) {
            __atomic_sub_fetch(&s->inflight, 1u, __ATOMIC_SEQ_CST);
            CpuRelax();
            continue;
        }
        const INT32 result = view.write_fn(view.ctx, local, len);
        __atomic_sub_fetch(&s->inflight, 1u, __ATOMIC_SEQ_CST);
        return result;
    }
    return HW_MON_EBUSY;
}

/* ------------------------------------------------------------ 批量输出 ----- */

extern "C" UINTN hw_mon_list(const CHAR8 *prefix, CHAR8 *buf, UINTN cap)
{
    if (buf == nullptr || cap < 2u) return 0u;
    buf[0] = '\0';
    const UINTN prefix_len = HwMonStrLen(prefix);
    UINTN pos = 0u;

    for (UINTN i = 0; i < HW_MON_MAX_NODES && pos + 1u < cap; ++i) {
        SlotView view{};
        if (SnapshotSlot(i, &view) != HW_MON_OK) continue;
        if (!PrefixMatch(view.path, prefix, prefix_len)) continue;
        CHAR8 perms[3];
        PermsName(view.perms, perms, sizeof(perms));
        pos = HwMonAppendText(buf, cap, pos, view.path);
        pos = HwMonAppendChar(buf, cap, pos, '\t');
        pos = HwMonAppendText(buf, cap, pos, view.group);
        pos = HwMonAppendChar(buf, cap, pos, '\t');
        pos = HwMonAppendText(buf, cap, pos, view.unit);
        pos = HwMonAppendChar(buf, cap, pos, '\t');
        pos = HwMonAppendText(buf, cap, pos, KindName(view.kind));
        pos = HwMonAppendChar(buf, cap, pos, '\t');
        pos = HwMonAppendText(buf, cap, pos, perms);
        pos = HwMonAppendChar(buf, cap, pos, '\t');
        pos = HwMonAppendU64(buf, cap, pos, NormalizeLevel(view.level));
        pos = HwMonAppendChar(buf, cap, pos, '\t');
        pos = HwMonAppendChar(buf, cap, pos, ViewEnabled(&view) ? '1' : '0');
        pos = HwMonAppendChar(buf, cap, pos, '\n');
    }
    return pos;
}

extern "C" UINTN hw_mon_read(const CHAR8 *query, CHAR8 *buf, UINTN cap)
{
    if (buf == nullptr || cap < 2u) return 0u;
    buf[0] = '\0';
    const UINTN prefix_len = HwMonStrLen(query);
    UINTN pos = 0u;

    for (UINTN i = 0; i < HW_MON_MAX_NODES && pos + 1u < cap; ++i) {
        SlotView view{};
        if (SnapshotSlot(i, &view) != HW_MON_OK) continue;
        if (!ViewEnabled(&view) || !PrefixMatch(view.path, query, prefix_len)) continue;
        pos = HwMonAppendText(buf, cap, pos, view.path);
        pos = HwMonAppendChar(buf, cap, pos, '\t');
        pos = HwMonAppendText(buf, cap, pos, view.group);
        pos = HwMonAppendChar(buf, cap, pos, '\t');
        pos = HwMonAppendText(buf, cap, pos, view.unit);
        pos = HwMonAppendChar(buf, cap, pos, '\t');
        pos = AppendValue(i, view, buf, cap, pos);
        pos = HwMonAppendChar(buf, cap, pos, '\n');
    }
    return pos;
}

extern "C" UINTN hw_mon_format_kv(CHAR8 *buf, UINTN cap)
{
    if (buf == nullptr || cap < 2u) return 0u;
    UINTN pos = HwMonAppendText(buf, cap, 0u, "STATS v=3");

    for (UINTN i = 0; i < HW_MON_MAX_NODES && pos + 1u < cap; ++i) {
        SlotView view{};
        if (SnapshotSlot(i, &view) != HW_MON_OK) continue;
        /* KV 只收"当前启用"的数值节点：STR 与"只有文本回调"的 Pull 节点不进这一行。 */
        const BOOL numeric = view.kind != static_cast<UINT8>(HW_MON_STR) &&
                             (view.kind != static_cast<UINT8>(HW_MON_PULL) ||
                              view.read_u64_fn != nullptr);
        UINT64 value = 0u;
        INT64 svalue = 0;
        const BOOL ok = (ViewEnabled(&view) && numeric) ? (ReadNumeric(i, view, &value, &svalue) ==
                                                           HW_MON_OK)
                                                        : false;
        if (ok) {
            pos = HwMonAppendChar(buf, cap, pos, ' ');
            pos = HwMonAppendText(buf, cap, pos, view.path);
            pos = HwMonAppendChar(buf, cap, pos, '=');
            /* I64 的 value 是同一比特的 U64 视图：负数必须走有符号格式化，否则打印成补码。 */
            pos = (view.kind == static_cast<UINT8>(HW_MON_I64))
                      ? HwMonAppendI64(buf, cap, pos, svalue)
                      : HwMonAppendU64(buf, cap, pos, value);
        }
    }
    pos = HwMonAppendText(buf, cap, pos, "\r\n");
    return pos;
}

/* -------------------------------------------------------------- 掩码 API --- */

extern "C" BOOL hw_mon_set_mask(const CHAR8 *group_or_all, UINT32 mask)
{
    const UINT32 value = mask & HW_MON_LVL_ALL;
    if (NameIsAll(group_or_all) || NameIsWildcard(group_or_all)) {
        LockTable();
        __atomic_store_n(&gDefaultMask, value, __ATOMIC_RELEASE);
        for (UINTN i = 0; i < HW_MON_MAX_GROUPS; ++i) {
            if (__atomic_load_n(&gGroups[i].used, __ATOMIC_ACQUIRE) == 0u) continue;
            __atomic_store_n(&gGroups[i].mask, value, __ATOMIC_RELEASE);
        }
        UnlockTable();
        return true;
    }
    LockTable();
    GroupMask *g = EnsureGroupLocked(group_or_all, value);
    if (g == nullptr) {
        UnlockTable();
        return false;
    }
    __atomic_store_n(&g->mask, value, __ATOMIC_RELEASE);
    UnlockTable();
    return true;
}

extern "C" UINT32 hw_mon_get_mask(const CHAR8 *group)
{
    return MaskForGroup(group);
}

extern "C" BOOL hw_mon_enabled(const CHAR8 *group, UINT32 level)
{
    const UINT32 lvl = NormalizeLevel(level);
    return (MaskForGroup(group) & lvl) != 0u;
}

extern "C" UINTN hw_mon_format_masks(CHAR8 *buf, UINTN cap)
{
    if (buf == nullptr || cap < 2u) return 0u;
    buf[0] = '\0';
    UINTN pos = 0u;
    for (UINTN i = 0; i < HW_MON_MAX_GROUPS && pos + 1u < cap; ++i) {
        if (__atomic_load_n(&gGroups[i].used, __ATOMIC_ACQUIRE) == 0u) continue;
        pos = HwMonAppendText(buf, cap, pos, gGroups[i].name);
        pos = HwMonAppendChar(buf, cap, pos, '=');
        pos = HwMonAppendHex(buf, cap, pos,
                             __atomic_load_n(&gGroups[i].mask, __ATOMIC_RELAXED));
        pos = HwMonAppendChar(buf, cap, pos, '\n');
    }
    pos = HwMonAppendText(buf, cap, pos, "*=");
    pos = HwMonAppendHex(buf, cap, pos, __atomic_load_n(&gDefaultMask, __ATOMIC_RELAXED));
    pos = HwMonAppendChar(buf, cap, pos, '\n');
    return pos;
}

/* ------------------------------------------------------- 生命周期（测试） --- */

extern "C" VOID hw_mon_set_clock_for_test(HwMonClockUsFn fn)
{
    __atomic_store_n(&gClockUs, fn, __ATOMIC_RELEASE);
}

extern "C" VOID hw_mon_registry_reset(VOID)
{
    /* 等所有在途写者/回调退出（host 单测专用；生产路径不调用）。 */
    for (UINTN i = 0; i < HW_MON_MAX_NODES; ++i) {
        __atomic_store_n(&gSlots[i].exclusive, 1u, __ATOMIC_SEQ_CST);
        for (UINT32 spin = 0; spin < kIdleSpins; ++spin) {
            if (__atomic_load_n(&gSlots[i].writers, __ATOMIC_SEQ_CST) == 0u &&
                __atomic_load_n(&gSlots[i].inflight, __ATOMIC_SEQ_CST) == 0u) {
                break;
            }
            CpuRelax();
        }
    }
    LockTable();
    for (UINTN i = 0; i < HW_MON_MAX_NODES; ++i) {
        gSlots[i] = Slot{};
    }
    for (UINTN i = 0; i < HW_MON_MAX_GROUPS; ++i) gGroups[i] = GroupMask{};
    __atomic_store_n(&gDefaultMask, HW_MON_LVL_BASIC, __ATOMIC_RELEASE);
    UnlockTable();
}

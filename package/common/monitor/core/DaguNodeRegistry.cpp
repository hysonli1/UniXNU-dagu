/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* 节点注册中心（DaguMonitor v2.1 core）：定长槽表 + group 运行时掩码 + 锁外回调。
 *
 * 三条不变式：
 *   1. **驱动回调永远在锁外执行**（读/写都是：锁内只拷贝 {fn, ctx} 并 inflight++）。
 *      因此回调里可以安全地再调用本文件的任何 API；unregister/覆写等 inflight 归零。
 *   2. **掩码是运行时开关，不是文档**：
 *        - update_*：节点被关闭 → 直接返回 false，**一个字节都不写**；
 *        - read / read_u64 / format_kv：关闭的节点**整条跳过**，read_fn/read_u64_fn 不会被调用；
 *        - list：仍然列出（带 enabled 列），运维要能看见"有节点但被关了"。
 *   3. 0 堆、0 静态构造器：槽表/掩码表都在 .bss，全部字段由函数写入。
 */
#include "DaguNodeRegistry.h"

#include "../DaguMonitor.h"
#include "DaguMonText.h"

#if !defined(DAGU_MONITOR_HOST_TEST)
#include <kern/clock.h>
#include <mach/mach_time.h>
#include "DebugUtil/DebugUtil.h"
#endif

namespace {

/* ---------------------------------------------------------------- 槽位表 ----- */

struct Node {
    UINT32 used;
    UINT32 inflight; /* >0 表示本槽的 fn/ctx 正在锁外被使用 */
    UINT32 level;    /* DAGU_MON_LVL_* */
    UINT8 kind;      /* DaguMonKind */
    UINT8 perms;     /* DAGU_MON_PERM_*；0 视为只读 */
    UINT8 pad[2];
    DaguMonReadFn read_fn;
    DaguMonReadU64Fn read_u64_fn;
    DaguMonWriteFn write_fn;
    VOID *ctx;
    UINT64 u64;
    INT64 i64;
    CHAR8 str[DAGU_MON_MAX_VALUE];
    CHAR8 path[DAGU_MON_MAX_PATH];
    CHAR8 group[DAGU_MON_MAX_GROUP];
    CHAR8 unit[DAGU_MON_MAX_UNIT];
};

/* group -> 运行时掩码。注册节点时自动登记（不覆写已有的自定义掩码）。 */
struct GroupMask {
    UINT32 used;
    volatile UINT32 mask;
    CHAR8 name[DAGU_MON_MAX_GROUP_NAME];
};

Node gNodes[DAGU_MON_MAX_NODES];
GroupMask gGroups[DAGU_MON_MAX_GROUPS];
UINT32 gDefaultMask = DAGU_MON_LVL_BASIC;

/* 自旋锁：内核与 host 同一个实现。临界区只有几个 store / 一次槽位拷贝，绝不含 I/O 或回调。 */
UINT32 gNodeLock;

inline VOID CpuRelax(VOID)
{
#if defined(__aarch64__)
    __asm__ volatile("yield" ::: "memory");
#elif defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#endif
}

inline VOID Lock(VOID)
{
    while (__atomic_exchange_n(&gNodeLock, 1u, __ATOMIC_ACQUIRE) != 0u) CpuRelax();
}

inline VOID Unlock(VOID)
{
    __atomic_store_n(&gNodeLock, 0u, __ATOMIC_RELEASE);
}

constexpr UINT32 kIdleSpins = 1u << 20; /* 有界退避：回调按契约为短函数 */

/* 值视图：读路径拿着它出锁使用，用完必须 NodeRelease()。 */
struct NodeView {
    Node node;
    UINTN index;
    UINT32 mask;
    BOOL enabled;
};

UINT32 EffectivePerms(UINT8 perms)
{
    return (perms == 0u) ? DAGU_MON_PERM_R : static_cast<UINT32>(perms);
}

UINT32 NormalizeLevel(UINT32 level)
{
    return (level == 0u) ? DAGU_MON_LVL_BASIC : (level & DAGU_MON_LVL_ALL);
}

BOOL NameIsAll(const CHAR8 *name)
{
    if (name == nullptr) return true;
    return DaguMonStrLen(name) == 3u && (name[0] == 'a' || name[0] == 'A') &&
           (name[1] == 'l' || name[1] == 'L') && (name[2] == 'l' || name[2] == 'L');
}

BOOL NameIsWildcard(const CHAR8 *name)
{
    return name != nullptr && name[0] == '*' && name[1] == '\0';
}

GroupMask *FindGroupLocked(const CHAR8 *name)
{
    if (name == nullptr || name[0] == '\0') return nullptr;
    const UINTN want = DaguMonStrLen(name);
    for (UINTN i = 0; i < DAGU_MON_MAX_GROUPS; ++i) {
        if (gGroups[i].used == 0u) continue;
        if (DaguMonStrLen(gGroups[i].name) != want) continue;
        BOOL same = true;
        for (UINTN k = 0; k < want; ++k) {
            if (gGroups[i].name[k] != name[k]) {
                same = false;
                break;
            }
        }
        if (same) return &gGroups[i];
    }
    return nullptr;
}

GroupMask *EnsureGroupLocked(const CHAR8 *name, UINT32 mask)
{
    GroupMask *g = FindGroupLocked(name);
    if (g != nullptr) return g;
    if (name == nullptr || name[0] == '\0') return nullptr;
    if (DaguMonStrLen(name) >= DAGU_MON_MAX_GROUP_NAME) return nullptr;
    for (UINTN i = 0; i < DAGU_MON_MAX_GROUPS; ++i) {
        if (gGroups[i].used != 0u) continue;
        gGroups[i].used = 1u;
        __atomic_store_n(&gGroups[i].mask, mask, __ATOMIC_RELEASE);
        (VOID)DaguMonCopyText(gGroups[i].name, sizeof(gGroups[i].name), name);
        return &gGroups[i];
    }
    return nullptr;
}

UINT32 MaskForLocked(const CHAR8 *group)
{
    const GroupMask *g = FindGroupLocked(group);
    return (g != nullptr) ? __atomic_load_n(&g->mask, __ATOMIC_ACQUIRE) : gDefaultMask;
}

/* 不取锁的最轻查询（名字/掩码只会被追加，不会在 reset 之外被移除）。 */
UINT32 MaskForUnlocked(const CHAR8 *group)
{
    if (group == nullptr || group[0] == '\0') {
        return __atomic_load_n(&gDefaultMask, __ATOMIC_RELAXED);
    }
    const UINTN want = DaguMonStrLen(group);
    for (UINTN i = 0; i < DAGU_MON_MAX_GROUPS; ++i) {
        if (gGroups[i].used == 0u) continue;
        if (DaguMonStrLen(gGroups[i].name) != want) continue;
        BOOL same = true;
        for (UINTN k = 0; k < want; ++k) {
            if (gGroups[i].name[k] != group[k]) {
                same = false;
                break;
            }
        }
        if (same) return __atomic_load_n(&gGroups[i].mask, __ATOMIC_RELAXED);
    }
    return __atomic_load_n(&gDefaultMask, __ATOMIC_RELAXED);
}

Node *FindLocked(const CHAR8 *path)
{
    if (path == nullptr) return nullptr;
    const UINTN want = DaguMonStrLen(path);
    for (UINTN i = 0; i < DAGU_MON_MAX_NODES; ++i) {
        if (gNodes[i].used == 0u) continue;
        if (DaguMonStrLen(gNodes[i].path) != want) continue;
        BOOL same = true;
        for (UINTN k = 0; k < want; ++k) {
            if (gNodes[i].path[k] != path[k]) {
                same = false;
                break;
            }
        }
        if (same) return &gNodes[i];
    }
    return nullptr;
}

Node *FindFreeLocked(VOID)
{
    for (UINTN i = 0; i < DAGU_MON_MAX_NODES; ++i) {
        if (gNodes[i].used == 0u) return &gNodes[i];
    }
    return nullptr;
}

/* 锁内调用：等本槽的读者/写者退出（期间放锁，避免互相等死）。 */
BOOL WaitIdleLocked(Node *n)
{
    if (n->inflight == 0u) return true;
    for (UINT32 spin = 0; spin < kIdleSpins; ++spin) {
        Unlock();
        CpuRelax();
        Lock();
        if (n->inflight == 0u) return true;
    }
    return n->inflight == 0u;
}

VOID ResetValueLocked(Node *n)
{
    n->u64 = 0u;
    n->i64 = 0;
    for (UINTN i = 0; i < DAGU_MON_MAX_VALUE; ++i) n->str[i] = '\0';
}

/* 拷贝一份视图出锁；Pull 节点额外把 inflight 计数顶上去。 */
BOOL NodeSnapshot(UINTN index, NodeView *view)
{
    if (view == nullptr) return false;
    Lock();
    Node *n = &gNodes[index];
    if (n->used == 0u) {
        Unlock();
        return false;
    }
    if (n->kind == static_cast<UINT8>(DAGU_MON_PULL)) n->inflight++;
    view->node = *n;
    view->index = index;
    view->mask = MaskForLocked(n->group);
    view->enabled = (NormalizeLevel(n->level) & view->mask) != 0u;
    Unlock();
    return true;
}

VOID NodeRelease(NodeView *view)
{
    if (view == nullptr) return;
    if (view->node.kind != static_cast<UINT8>(DAGU_MON_PULL)) return;
    Lock();
    Node *n = &gNodes[view->index];
    if (n->inflight > 0u) n->inflight--;
    Unlock();
}

/* Pull 节点读文本到 dst（dst 保证 NUL 结尾）；失败返回 false。 */
BOOL NodeReadText(NodeView *view, CHAR8 *dst, UINTN cap)
{
    if (view == nullptr || dst == nullptr || cap == 0u) return false;
    dst[0] = '\0';
    const Node &n = view->node;
    if (n.kind != static_cast<UINT8>(DAGU_MON_PULL) || n.read_fn == nullptr) return false;
    const UINTN got = n.read_fn(n.ctx, dst, cap - 1u);
    const UINTN clamped = (got < cap) ? got : (cap - 1u);
    dst[clamped] = '\0';
    return true;
}

/* 数值读取：U64/I64 直取，PULL 先 read_u64_fn 再退回解析文本，STR 解析十进制。 */
BOOL NodeReadValue(NodeView *view, UINT64 *out)
{
    if (view == nullptr || out == nullptr) return false;
    const Node &n = view->node;
    switch (static_cast<DaguMonKind>(n.kind)) {
        case DAGU_MON_U64:
            *out = n.u64;
            return true;
        case DAGU_MON_I64:
            *out = static_cast<UINT64>(n.i64);
            return true;
        case DAGU_MON_STR:
            return DaguMonParseU64(n.str, out);
        case DAGU_MON_PULL:
        default:
            break;
    }
    if (n.read_u64_fn != nullptr) {
        UINT64 v = 0u;
        if (!n.read_u64_fn(n.ctx, &v)) return false;
        *out = v;
        return true;
    }
    CHAR8 tmp[24];
    if (!NodeReadText(view, tmp, sizeof(tmp))) return false;
    return DaguMonParseU64(tmp, out);
}

/* Push 一条值（内部）：注册期 initial=true 时忽略掩码（型号常量必须在任何掩码下都写进去）。 */
BOOL PushValue(const CHAR8 *path, const CHAR8 *group, const CHAR8 *unit, DaguMonKind kind,
               UINT32 level, BOOL initial, UINT64 u64, INT64 i64, const CHAR8 *str)
{
    if (path == nullptr || path[0] == '\0') return false;
    if (DaguMonStrLen(path) >= DAGU_MON_MAX_PATH) return false;
    const UINT32 lvl = NormalizeLevel(level);

    Lock();
    Node *n = FindLocked(path);
    const UINT32 mask = MaskForLocked(group);
    if (!initial && n != nullptr && (NormalizeLevel(n->level) & mask) == 0u) {
        /* 掩码关闭：no-op，绝不写值。 */
        Unlock();
        return false;
    }
    if (n == nullptr) {
        if (!initial && (lvl & mask) == 0u) {
            Unlock();
            return false;
        }
        n = FindFreeLocked();
        if (n == nullptr) {
            Unlock();
            return false;
        }
        n->level = lvl;
        n->perms = 0u;
        n->write_fn = nullptr;
        n->read_fn = nullptr;
        n->read_u64_fn = nullptr;
        n->ctx = nullptr;
        (VOID)DaguMonCopyText(n->path, sizeof(n->path), path);
        (VOID)DaguMonCopyText(n->group, sizeof(n->group), group);
        (VOID)DaguMonCopyText(n->unit, sizeof(n->unit), unit);
        (VOID)EnsureGroupLocked(group, gDefaultMask);
    } else if (!WaitIdleLocked(n)) {
        Unlock();
        return false;
    }
    if (n->used != 0u && n->kind != static_cast<UINT8>(kind)) ResetValueLocked(n);
    n->used = 1u;
    n->kind = static_cast<UINT8>(kind);
    n->u64 = u64;
    n->i64 = i64;
    if (str != nullptr) (VOID)DaguMonCopyText(n->str, sizeof(n->str), str);
    Unlock();
    return true;
}

const CHAR8 *KindName(UINT8 kind)
{
    switch (static_cast<DaguMonKind>(kind)) {
        case DAGU_MON_U64: return "u64";
        case DAGU_MON_I64: return "i64";
        case DAGU_MON_STR: return "str";
        case DAGU_MON_PULL: return "pull";
        default: return "?";
    }
}

VOID PermsName(UINT8 perms, CHAR8 *buf, UINTN cap)
{
    const UINT32 p = EffectivePerms(perms);
    if ((p & DAGU_MON_PERM_RW) == DAGU_MON_PERM_RW) {
        (VOID)DaguMonCopyText(buf, cap, "rw");
    } else if ((p & DAGU_MON_PERM_W) != 0u) {
        (VOID)DaguMonCopyText(buf, cap, "w");
    } else {
        (VOID)DaguMonCopyText(buf, cap, "r");
    }
}

BOOL PrefixMatch(const CHAR8 *path, const CHAR8 *prefix, UINTN prefix_len)
{
    if (prefix == nullptr || prefix_len == 0u) return true;
    if (path == nullptr) return false;
    for (UINTN i = 0; i < prefix_len; ++i) {
        if (path[i] != prefix[i]) return false;
        if (path[i] == '\0') return true;
    }
    return true;
}

/* 值字段（已转义）。 */
UINTN AppendValue(CHAR8 *buf, UINTN cap, UINTN pos, NodeView *view)
{
    const Node &n = view->node;
    switch (static_cast<DaguMonKind>(n.kind)) {
        case DAGU_MON_U64:
            return DaguMonAppendU64(buf, cap, pos, n.u64);
        case DAGU_MON_I64:
            return DaguMonAppendI64(buf, cap, pos, n.i64);
        case DAGU_MON_STR:
            return DaguMonAppendEscaped(buf, cap, pos, n.str);
        case DAGU_MON_PULL:
        default:
            break;
    }
    /* 只提供 read_u64_fn 的数值 Pull 节点直接输出十进制（不加引号，供 TSV/JSON 当数值解析）。 */
    if (n.read_fn == nullptr && n.read_u64_fn != nullptr) {
        UINT64 v = 0u;
        if (!n.read_u64_fn(n.ctx, &v)) return DaguMonAppendText(buf, cap, pos, "-");
        return DaguMonAppendU64(buf, cap, pos, v);
    }
    /* Pull 节点的文本可能自带 "\r\n" 或多行：双引号包裹并转义，保证 TSV 仍是行内一格。 */
    CHAR8 tmp[DAGU_MON_MAX_VALUE];
    if (!NodeReadText(view, tmp, sizeof(tmp))) return DaguMonAppendText(buf, cap, pos, "-");
    UINTN len = DaguMonStrLen(tmp);
    while (len > 0u && (tmp[len - 1u] == '\n' || tmp[len - 1u] == '\r')) tmp[--len] = '\0';
    pos = DaguMonAppendChar(buf, cap, pos, '"');
    pos = DaguMonAppendEscaped(buf, cap, pos, tmp);
    return DaguMonAppendChar(buf, cap, pos, '"');
}

#if !defined(DAGU_MONITOR_HOST_TEST)
UINT64 gLastAuditMs;

UINT64 NowMs(VOID)
{
    UINT64 ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000ULL;
}
#endif

/* 写审计：内核态 INFO，1 秒最多一条（RW 节点本来就只被人手动写，限频只为防刷屏）。 */
VOID AuditWrite(const CHAR8 *path, INT32 rc)
{
#if !defined(DAGU_MONITOR_HOST_TEST)
    const UINT64 ms = NowMs();
    if (ms - gLastAuditMs < 1000ULL && ms >= gLastAuditMs) return;
    gLastAuditMs = ms;
    LOG_INFO(TAG_CORE, CORE_MONITOR, "mon.write %s rc=%d\n", (path != nullptr) ? path : "?",
             static_cast<int>(rc));
#else
    (VOID)path;
    (VOID)rc;
#endif
}

} /* namespace */

/* ------------------------------------------------------------------ 节点 API -- */

extern "C" UINTN dagu_mon_node_count(VOID)
{
    UINTN count = 0;
    Lock();
    for (UINTN i = 0; i < DAGU_MON_MAX_NODES; ++i) {
        if (gNodes[i].used != 0u) ++count;
    }
    Unlock();
    return count;
}

extern "C" BOOL dagu_mon_register(const DaguMonNodeDesc *desc)
{
    if (desc == nullptr || desc->path == nullptr || desc->path[0] == '\0') return false;
    if (DaguMonStrLen(desc->path) >= DAGU_MON_MAX_PATH) return false;
    /* Pull 节点至少要有一个回调；只写节点（write-only）也合法。 */
    if (desc->kind == DAGU_MON_PULL && desc->read_fn == nullptr && desc->read_u64_fn == nullptr &&
        desc->write_fn == nullptr) {
        return false;
    }
    const UINT32 perms = EffectivePerms(desc->perms);
    if ((perms & DAGU_MON_PERM_W) != 0u && desc->write_fn == nullptr) return false;
    const UINT32 lvl = NormalizeLevel(desc->level);

    Lock();
    Node *n = FindLocked(desc->path);
    if (n == nullptr) n = FindFreeLocked();
    if (n == nullptr) {
        Unlock();
        return false;
    }
    if (n->used != 0u && !WaitIdleLocked(n)) {
        Unlock();
        return false;
    }
    if (n->used != 0u && n->kind != static_cast<UINT8>(desc->kind)) ResetValueLocked(n);
    if (n->used == 0u) ResetValueLocked(n);
    n->used = 1u;
    n->kind = static_cast<UINT8>(desc->kind);
    n->level = lvl;
    n->perms = static_cast<UINT8>(perms);
    n->read_fn = desc->read_fn;
    n->read_u64_fn = desc->read_u64_fn;
    n->write_fn = desc->write_fn;
    n->ctx = desc->ctx;
    (VOID)DaguMonCopyText(n->path, sizeof(n->path), desc->path);
    (VOID)DaguMonCopyText(n->group, sizeof(n->group), desc->group);
    (VOID)DaguMonCopyText(n->unit, sizeof(n->unit), desc->unit);
    (VOID)EnsureGroupLocked(desc->group, gDefaultMask);
    Unlock();
    return true;
}

extern "C" BOOL dagu_mon_register_str(const CHAR8 *path, const CHAR8 *group, const CHAR8 *unit,
                                      UINT32 level, const CHAR8 *value)
{
    if (!PushValue(path, group, unit, DAGU_MON_STR, level, true, 0u, 0, value)) return false;
    /* 注册期写入的初值不经过掩码，但节点仍按自己的 level 受运行时掩码约束。 */
    Lock();
    Node *n = FindLocked(path);
    const BOOL ok = (n != nullptr);
    Unlock();
    return ok;
}

extern "C" BOOL dagu_mon_unregister(const CHAR8 *path)
{
    if (path == nullptr || path[0] == '\0') return false;
    Lock();
    Node *n = FindLocked(path);
    if (n == nullptr) {
        Unlock();
        return false;
    }
    if (!WaitIdleLocked(n)) {
        Unlock();
        return false;
    }
    ResetValueLocked(n);
    n->used = 0u;
    n->kind = static_cast<UINT8>(DAGU_MON_U64);
    n->level = DAGU_MON_LVL_BASIC;
    n->perms = 0u;
    n->read_fn = nullptr;
    n->read_u64_fn = nullptr;
    n->write_fn = nullptr;
    n->ctx = nullptr;
    n->path[0] = '\0';
    n->group[0] = '\0';
    n->unit[0] = '\0';
    Unlock();
    return true;
}

extern "C" BOOL dagu_mon_update_u64(const CHAR8 *path, const CHAR8 *group, const CHAR8 *unit,
                                    UINT64 value)
{
    return PushValue(path, group, unit, DAGU_MON_U64, DAGU_MON_LVL_BASIC, false, value, 0, nullptr);
}

extern "C" BOOL dagu_mon_update_i64(const CHAR8 *path, const CHAR8 *group, const CHAR8 *unit,
                                    INT64 value)
{
    return PushValue(path, group, unit, DAGU_MON_I64, DAGU_MON_LVL_BASIC, false, 0u, value, nullptr);
}

extern "C" BOOL dagu_mon_update_str(const CHAR8 *path, const CHAR8 *group, const CHAR8 *unit,
                                    const CHAR8 *value)
{
    return PushValue(path, group, unit, DAGU_MON_STR, DAGU_MON_LVL_BASIC, false, 0u, 0, value);
}

extern "C" BOOL dagu_mon_read_u64_force(const CHAR8 *path, UINT64 *out)
{
    if (path == nullptr || out == nullptr) return false;
    UINTN index = 0u;
    BOOL found = false;
    Lock();
    const Node *n = FindLocked(path);
    if (n != nullptr) {
        index = static_cast<UINTN>(n - gNodes);
        found = true;
    }
    Unlock();
    NodeView view{};
    if (!found || !NodeSnapshot(index, &view)) return false;
    const BOOL ok = NodeReadValue(&view, out);
    NodeRelease(&view);
    return ok;
}

extern "C" BOOL dagu_mon_read_u64(const CHAR8 *path, UINT64 *out)
{
    if (path == nullptr || out == nullptr) return false;
    UINTN index = 0u;
    BOOL found = false;
    Lock();
    const Node *n = FindLocked(path);
    if (n != nullptr) {
        index = static_cast<UINTN>(n - gNodes);
        found = true;
    }
    Unlock();

    NodeView view{};
    if (!found || !NodeSnapshot(index, &view)) return false;
    BOOL ok = false;
    if (view.enabled) ok = NodeReadValue(&view, out);
    NodeRelease(&view);
    return ok;
}

extern "C" INT32 dagu_mon_write(const CHAR8 *path, const CHAR8 *val, UINTN len)
{
    if (path == nullptr || path[0] == '\0' || (val == nullptr && len != 0u)) {
        return DAGU_MON_EINVAL;
    }
    /* 值一律按"NUL 结尾的短串"处理：节点写的都是 0/1、MHz、亮度这类短值，超长就是调用错误。 */
    constexpr UINTN kValueCap = 96u;
    if (len >= kValueCap) return DAGU_MON_EINVAL;
    CHAR8 local[kValueCap];
    if (val != nullptr) {
        for (UINTN i = 0; i < len; ++i) local[i] = val[i];
    }
    local[len] = '\0';

    DaguMonWriteFn fn = nullptr;
    VOID *ctx = nullptr;
    Node *node = nullptr;

    Lock();
    node = FindLocked(path);
    if (node == nullptr) {
        Unlock();
        return DAGU_MON_ENOENT;
    }
    if ((EffectivePerms(node->perms) & DAGU_MON_PERM_W) == 0u || node->write_fn == nullptr ||
        (NormalizeLevel(node->level) & MaskForLocked(node->group)) == 0u) {
        Unlock();
        return DAGU_MON_EACCES;
    }
    node->inflight++;
    fn = node->write_fn;
    ctx = node->ctx;
    Unlock();

    /* 锁外调用：写回调可以安全地再调注册中心（例如回读刚写的值）。 */
    const INT32 rc = fn(ctx, local, len);

    Lock();
    if (node->inflight > 0u) node->inflight--;
    Unlock();

    AuditWrite(path, rc);
    return rc;
}

extern "C" UINTN dagu_mon_list(const CHAR8 *prefix, CHAR8 *buf, UINTN cap)
{
    if (buf == nullptr || cap < 2u) return 0u;
    buf[0] = '\0';
    const UINTN prefix_len = DaguMonStrLen(prefix);
    UINTN pos = 0u;

    for (UINTN i = 0; i < DAGU_MON_MAX_NODES && pos + 1u < cap; ++i) {
        NodeView view{};
        if (!NodeSnapshot(i, &view)) continue;
        if (!PrefixMatch(view.node.path, prefix, prefix_len)) {
            NodeRelease(&view);
            continue;
        }
        CHAR8 perms[3];
        PermsName(view.node.perms, perms, sizeof(perms));
        pos = DaguMonAppendText(buf, cap, pos, view.node.path);
        pos = DaguMonAppendChar(buf, cap, pos, '\t');
        pos = DaguMonAppendText(buf, cap, pos, view.node.group);
        pos = DaguMonAppendChar(buf, cap, pos, '\t');
        pos = DaguMonAppendText(buf, cap, pos, view.node.unit);
        pos = DaguMonAppendChar(buf, cap, pos, '\t');
        pos = DaguMonAppendText(buf, cap, pos, KindName(view.node.kind));
        pos = DaguMonAppendChar(buf, cap, pos, '\t');
        pos = DaguMonAppendText(buf, cap, pos, perms);
        pos = DaguMonAppendChar(buf, cap, pos, '\t');
        pos = DaguMonAppendU64(buf, cap, pos, NormalizeLevel(view.node.level));
        pos = DaguMonAppendChar(buf, cap, pos, '\t');
        pos = DaguMonAppendChar(buf, cap, pos, (view.enabled != false) ? '1' : '0');
        pos = DaguMonAppendChar(buf, cap, pos, '\n');
        NodeRelease(&view);
    }
    return pos;
}

extern "C" UINTN dagu_mon_read(const CHAR8 *query, CHAR8 *buf, UINTN cap)
{
    if (buf == nullptr || cap < 2u) return 0u;
    buf[0] = '\0';
    const UINTN prefix_len = DaguMonStrLen(query);
    UINTN pos = 0u;

    for (UINTN i = 0; i < DAGU_MON_MAX_NODES && pos + 1u < cap; ++i) {
        NodeView view{};
        if (!NodeSnapshot(i, &view)) continue;
        if (!view.enabled || !PrefixMatch(view.node.path, query, prefix_len)) {
            NodeRelease(&view);
            continue;
        }
        pos = DaguMonAppendText(buf, cap, pos, view.node.path);
        pos = DaguMonAppendChar(buf, cap, pos, '\t');
        pos = DaguMonAppendText(buf, cap, pos, view.node.group);
        pos = DaguMonAppendChar(buf, cap, pos, '\t');
        pos = DaguMonAppendText(buf, cap, pos, view.node.unit);
        pos = DaguMonAppendChar(buf, cap, pos, '\t');
        pos = AppendValue(buf, cap, pos, &view);
        pos = DaguMonAppendChar(buf, cap, pos, '\n');
        NodeRelease(&view);
    }
    return pos;
}

extern "C" UINTN dagu_mon_format_kv(CHAR8 *buf, UINTN cap)
{
    if (buf == nullptr || cap < 2u) return 0u;
    UINTN pos = DaguMonAppendText(buf, cap, 0u, "STATS v=2");

    for (UINTN i = 0; i < DAGU_MON_MAX_NODES && pos + 1u < cap; ++i) {
        NodeView view{};
        if (!NodeSnapshot(i, &view)) continue;
        /* KV 只收"当前启用"的数值节点：STR 与"只有文本回调"的 Pull 节点不进这一行。 */
        const BOOL numeric = view.node.kind != static_cast<UINT8>(DAGU_MON_STR) &&
                             (view.node.kind != static_cast<UINT8>(DAGU_MON_PULL) ||
                              view.node.read_u64_fn != nullptr);
        UINT64 value = 0u;
        const BOOL ok = (view.enabled && numeric) ? NodeReadValue(&view, &value) : false;
        if (ok) {
            pos = DaguMonAppendChar(buf, cap, pos, ' ');
            pos = DaguMonAppendText(buf, cap, pos, view.node.path);
            pos = DaguMonAppendChar(buf, cap, pos, '=');
            pos = DaguMonAppendU64(buf, cap, pos, value);
        }
        NodeRelease(&view);
    }
    pos = DaguMonAppendText(buf, cap, pos, "\r\n");
    return pos;
}

/* ------------------------------------------------------------------ 掩码 ------ */

extern "C" BOOL dagu_mon_set_mask(const CHAR8 *group_or_all, UINT32 mask)
{
    const UINT32 value = mask & DAGU_MON_LVL_ALL;
    Lock();
    if (NameIsAll(group_or_all) || NameIsWildcard(group_or_all)) {
        __atomic_store_n(&gDefaultMask, value, __ATOMIC_RELEASE);
        for (UINTN i = 0; i < DAGU_MON_MAX_GROUPS; ++i) {
            if (gGroups[i].used == 0u) continue;
            __atomic_store_n(&gGroups[i].mask, value, __ATOMIC_RELEASE);
        }
        Unlock();
        return true;
    }
    GroupMask *g = EnsureGroupLocked(group_or_all, value);
    if (g == nullptr) {
        Unlock();
        return false;
    }
    __atomic_store_n(&g->mask, value, __ATOMIC_RELEASE);
    Unlock();
    return true;
}

extern "C" UINT32 dagu_mon_get_mask(const CHAR8 *group)
{
    return MaskForUnlocked(group);
}

extern "C" BOOL dagu_mon_enabled(const CHAR8 *group, UINT32 level)
{
    const UINT32 lvl = NormalizeLevel(level);
    return (MaskForUnlocked(group) & lvl) != 0u;
}

extern "C" UINTN dagu_mon_format_masks(CHAR8 *buf, UINTN cap)
{
    if (buf == nullptr || cap < 2u) return 0u;
    buf[0] = '\0';
    UINTN pos = 0u;
    for (UINTN i = 0; i < DAGU_MON_MAX_GROUPS && pos + 1u < cap; ++i) {
        Lock();
        const GroupMask g = gGroups[i];
        Unlock();
        if (g.used == 0u) continue;
        pos = DaguMonAppendText(buf, cap, pos, g.name);
        pos = DaguMonAppendChar(buf, cap, pos, '=');
        pos = DaguMonAppendHex(buf, cap, pos, __atomic_load_n(&g.mask, __ATOMIC_RELAXED));
        pos = DaguMonAppendChar(buf, cap, pos, '\n');
    }
    pos = DaguMonAppendText(buf, cap, pos, "*=");
    pos = DaguMonAppendHex(buf, cap, pos, __atomic_load_n(&gDefaultMask, __ATOMIC_RELAXED));
    pos = DaguMonAppendChar(buf, cap, pos, '\n');
    return pos;
}

extern "C" VOID dagu_mon_registry_reset(VOID)
{
    for (UINTN i = 0; i < DAGU_MON_MAX_NODES; ++i) {
        for (UINT32 spin = 0; spin < kIdleSpins; ++spin) {
            if (__atomic_load_n(&gNodes[i].inflight, __ATOMIC_ACQUIRE) == 0u) break;
            CpuRelax();
        }
    }
    Lock();
    for (UINTN i = 0; i < DAGU_MON_MAX_NODES; ++i) {
        gNodes[i] = Node{};
    }
    for (UINTN i = 0; i < DAGU_MON_MAX_GROUPS; ++i) {
        gGroups[i] = GroupMask{};
    }
    __atomic_store_n(&gDefaultMask, DAGU_MON_LVL_BASIC, __ATOMIC_RELEASE);
    Unlock();
}

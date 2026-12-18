/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* DaguTrustCache.cpp —— 内核动态 TrustCache sysctl 壳（package/core/SysHook/core）。
 *
 * 只做内核侧必须的事：root 校验、sysctl 注册/读写、kalloc TrustCache_t + v2 模块、持
 * `trust_cache_rt_lock` 在 `trust_cache_mut_rt->loadableTCHead` 上挂头/摘链。字节布局、TSV
 * 解析、排序、记账全部在 DaguTrustCacheCore.h（host 单测覆盖）。
 *
 * 关键真值（已对 kernel.macho 符号核实）：
 *   - `trust_cache_mut_rt` 是指针（非 SPTM/PPL 分支编译），`trust_cache_rt_lock` 是 lck_rw_t；
 *     `query_trust_cache` / `kalloc_data` / `lck_rw_lock_exclusive` / `sysctl_register_oid` 等
 *     外部符号均在 kernel.macho 中存在。
 *   - 只改可变的 loadableTCHead；绝不写只读的 staticTCHead / engineeringTCHead。
 *   - 删除只摘链 + 记账标删除，**绝不 kfree**：AMFI 的 query token 可能仍指向已挂过链的节点，
 *     kfree 会把潜在 UAF 留给之后任何 query。
 *   - 0 静态构造器：所有状态是 .bss POD；OID 运行时注册；模块 0 __mod_init_func 槽。
 */
#include "DaguTrustCache.h"
#include "DaguTrustCacheCore.h"

#if defined(KERNEL) && !defined(DAGU_SYSHOOK_HOST_TEST)

#include <sys/errno.h>
#include <sys/sysctl.h>
#include <sys/proc.h>
#include <sys/kauth.h>
#include <sys/trust_caches.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <TrustCache/Types.h>

#include "debug/DebugUtil.h"

/* 内核私有符号（bsd/kern/kern_trustcache.c 非 SPTM/PPL 分支）：不在任何公开头里，按 C 签名声明。
 * `trust_cache_mut_rt` 是 SECURITY_READ_ONLY_LATE(TrustCacheMutableRuntime_t*) 指针变量；
 * `trust_cache_rt_lock` 是 decl_lck_rw_data(, trust_cache_rt_lock) 展开的 lck_rw_t。 */
extern "C" {
extern TrustCacheMutableRuntime_t *trust_cache_mut_rt;
extern lck_rw_t trust_cache_rt_lock;
}

SYSCTL_DECL(_kern); /* `kern` 节点的子链表 */

/* 精确 ABI 断言（TrustCache/Types.h + RawTypes.h，kernel.macho 非 SPTM/PPL 分支）：
 *   TrustCache_t: next(8) prev(8) type(1+7 pad) moduleSize(8) module(8) = 40 B, module @32；
 *   TrustCacheModule2_t: 24 B packed header；TrustCacheEntry2_t: 24 B packed。 */
static_assert(sizeof(TrustCache_t) == 40u, "TrustCache_t ABI size must be 40");
static_assert(offsetof(TrustCache_t, type) == 16u, "TrustCache_t.type offset");
static_assert(offsetof(TrustCache_t, moduleSize) == 24u, "TrustCache_t.moduleSize offset");
static_assert(offsetof(TrustCache_t, module) == 32u, "TrustCache_t.module offset");
static_assert(sizeof(TrustCacheMutableRuntime_t) == sizeof(void *), "mutable runtime is one head pointer");
static_assert(sizeof(TrustCacheModule2_t) == 24u, "TrustCacheModule2_t header is 24 B packed");
static_assert(sizeof(TrustCacheEntry2_t) == 24u, "TrustCacheEntry2_t is 24 B packed");
static_assert(offsetof(TrustCacheEntry2_t, hashType) == 20u, "entry hashType offset");
static_assert(offsetof(TrustCacheEntry2_t, flags) == 21u, "entry flags offset");
static_assert(offsetof(TrustCacheEntry2_t, constraintCategory) == 22u, "entry category offset");
static_assert(offsetof(TrustCacheEntry2_t, reserved0) == 23u, "entry reserved0 offset");

namespace {

constexpr UINTN kOidCount = 4u;

/* 全部 .bss，0 静态构造器。gSpecs/gPlan/gInBuf/gOutBuf 由 gLock 串行保护。 */
struct sysctl_oid gOid[kOidCount];
DaguTcTable gTable;
DaguTcAddPlan gPlan;
DaguTcEntrySpec gSpecs[DAGU_TC_MAX_ENTRIES];
CHAR8 gInBuf[DAGU_TC_TEXT_MAX];
CHAR8 gOutBuf[DAGU_TC_TEXT_MAX];
CHAR8 gQueryResult[DAGU_TC_QUERY_MAX];
lck_grp_t *gLockGroup;
lck_mtx_t *gLock;
UINT32 gInitState; /* 0=未注册 1=注册中 2=就绪 */

UINTN StrLen(const CHAR8 *s)
{
    UINTN n = 0u;
    while (s != nullptr && s[n] != '\0') {
        ++n;
    }
    return n;
}

VOID CopyText(CHAR8 *dst, UINTN cap, const CHAR8 *src)
{
    if (dst == nullptr || cap == 0u) {
        return;
    }
    UINTN i = 0u;
    if (src != nullptr) {
        while (src[i] != '\0' && i + 1u < cap) {
            dst[i] = src[i];
            ++i;
        }
    }
    dst[i] = '\0';
}

const CHAR8 *SkipSpaces(const CHAR8 *s)
{
    while (s != nullptr && (*s == ' ' || *s == '\t')) {
        ++s;
    }
    return s;
}

/* root 校验：严格按任务契约 kauth_cred_getuid(proc_ucred(req->p)) == 0。
 * proc_ucred 在新 SDK 标了 deprecated；本文件只是只读 uid 比对，局部关闭该告警。 */
BOOL IsRootCred(struct sysctl_req *req)
{
    if (req == nullptr || req->p == nullptr) {
        return FALSE;
    }
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    const uid_t uid = kauth_cred_getuid(proc_ucred(req->p));
#pragma clang diagnostic pop
    return (uid == (uid_t)0) ? TRUE : FALSE;
}

/* 从 newptr 拷字符串参数，去尾部 NUL/空白/换行。返回 errno（0=OK），与 HwMonSysctl 同约定。 */
int ReadStringArg(struct sysctl_req *req, CHAR8 *dst, UINTN cap)
{
    if (req->newptr == 0) {
        return EINVAL;
    }
    if (req->newlen < req->newidx) {
        return EINVAL;
    }
    const UINTN len = (UINTN)(req->newlen - req->newidx);
    if (len == 0u || len >= cap) {
        return EINVAL;
    }
    const int error = SYSCTL_IN(req, dst, len);
    if (error != 0) {
        return error;
    }
    dst[len] = '\0';
    UINTN tail = len;
    while (tail > 0u) {
        const CHAR8 c = dst[tail - 1u];
        if (c != '\0' && c != '\n' && c != '\r' && c != ' ' && c != '\t') {
            break;
        }
        dst[--tail] = '\0';
    }
    return 0;
}

int MapStatus(INT32 status)
{
    if (status == DAGU_TC_OK) {
        return 0;
    }
    if (status == DAGU_TC_ERR_FULL || status == DAGU_TC_ERR_BUFFER) {
        return ENOSPC;
    }
    if (status == DAGU_TC_ERR_NOT_FOUND) {
        return ENOENT;
    }
    return EINVAL;
}

BOOL LockState(VOID)
{
    if (__atomic_load_n(&gInitState, __ATOMIC_ACQUIRE) != 2u || gLock == nullptr) {
        return FALSE;
    }
    lck_mtx_lock(gLock);
    return TRUE;
}

VOID UnlockState(VOID)
{
    lck_mtx_unlock(gLock);
}

int EmitStatusLocked(struct sysctl_req *req)
{
    CHAR8 out[DAGU_TC_STATUS_MAX];
    const UINTN len = DaguTcFormatStatus(&gTable, out, sizeof(out));
    if (len == 0u) {
        return ENOSPC;
    }
    return SYSCTL_OUT(req, out, len);
}

/* `kern.dagu_tc_add` 写路径：解析多行 TSV → 过滤重复/检查容量/排序 → 分配并挂链。 */
int AddLocked(struct sysctl_req *req)
{
    const int readError = ReadStringArg(req, gInBuf, sizeof(gInBuf));
    if (readError != 0) {
        return readError;
    }
    const UINTN len = StrLen(gInBuf);
    UINTN count = 0u;
    INT32 status = DaguTcParseInput(gInBuf, len, gSpecs, (UINTN)DAGU_TC_MAX_ENTRIES, &count);
    if (status != DAGU_TC_OK) {
        LOG_WARN(TAG_TOOL, TOOL_CORE, "dagutc add: parse failed rc=%d len=%u\n",
                 (int)status, (unsigned)len);
        return MapStatus(status);
    }
    status = DaguTcPlanAdd(&gTable, gSpecs, count, &gPlan);
    if (status != DAGU_TC_OK) {
        LOG_WARN(TAG_TOOL, TOOL_CORE, "dagutc add: plan failed rc=%d count=%u\n",
                 (int)status, (unsigned)count);
        return MapStatus(status);
    }
    if (gPlan.count == 0u) {
        /* 整批都是已存在的活跃 CDHash：幂等成功，不分配、不挂链。 */
        LOG_DEBUG(TAG_TOOL, TOOL_CORE, "dagutc add: all %u duplicate, skipped\n",
                  (unsigned)gPlan.duplicates);
        return 0;
    }

    const UINTN moduleBytes = (UINTN)DAGU_TC_HEADER_BYTES +
                              (UINTN)DAGU_TC_ENTRY_BYTES * gPlan.count;
    const UINTN allocBytes = sizeof(TrustCache_t) + moduleBytes;
    void *raw = kalloc_data(allocBytes, Z_WAITOK_ZERO);
    if (raw == nullptr) {
        return ENOMEM;
    }
    TrustCache_t *tc = static_cast<TrustCache_t *>(raw);
    UINT8 *module = reinterpret_cast<UINT8 *>(tc) + sizeof(TrustCache_t);
    if (DaguTcBuildModule(&gPlan, module, moduleBytes) != moduleBytes) {
        kfree_data(tc, allocBytes);
        return EIO;
    }
    tc->type = static_cast<TCType_t>(gPlan.type);
    tc->moduleSize = (size_t)moduleBytes;
    tc->module = reinterpret_cast<const TrustCacheModuleBase_t *>(module);
    tc->next = nullptr;
    tc->prev = nullptr;

    lck_rw_lock_exclusive(&trust_cache_rt_lock);
    if (trust_cache_mut_rt == nullptr) {
        lck_rw_unlock_exclusive(&trust_cache_rt_lock);
        kfree_data(tc, allocBytes);
        LOG_ERROR(TAG_TOOL, TOOL_CORE, "dagutc add: trust_cache_mut_rt is NULL\n");
        return ENXIO;
    }

    /* 防御性再查链：外部（AMFI）可能在本函数 plan 之后加载了同一 CDHash。命中则按幂等成功处理，
     * 分配尚未挂链，kfree 安全（没有任何 token 指向它）。 */
    BOOL dupInChain = FALSE;
    for (TrustCache_t *n = trust_cache_mut_rt->loadableTCHead; n != nullptr; n = n->next) {
        if (n->module == nullptr) {
            continue;
        }
        const UINT8 *existing = reinterpret_cast<const UINT8 *>(n->module);
        for (UINTN i = 0u; i < gPlan.count; ++i) {
            if (DaguTcModuleContains(existing, (UINTN)n->moduleSize, gPlan.entries[i].cdhash)) {
                dupInChain = TRUE;
                break;
            }
        }
        if (dupInChain) {
            break;
        }
    }
    if (dupInChain) {
        lck_rw_unlock_exclusive(&trust_cache_rt_lock);
        kfree_data(tc, allocBytes);
        LOG_DEBUG(TAG_TOOL, TOOL_CORE, "dagutc add: duplicate already in loadable chain\n");
        return 0;
    }

    /* 挂到 loadableTCHead 头部，修好旧 head 的 prev；只碰可变链表头。 */
    DaguTcChainPush(&trust_cache_mut_rt->loadableTCHead, tc);
    const INT32 commitStatus = DaguTcCommitAdd(&gTable, &gPlan);
    lck_rw_unlock_exclusive(&trust_cache_rt_lock);
    if (commitStatus != DAGU_TC_OK) {
        /* 计划阶段已保证容量，理论不可达。若发生：摘链且**不 kfree**（可能已有 AMFI token）。 */
        lck_rw_lock_exclusive(&trust_cache_rt_lock);
        if (trust_cache_mut_rt != nullptr) {
            (VOID)DaguTcChainUnlink(&trust_cache_mut_rt->loadableTCHead, tc);
        }
        lck_rw_unlock_exclusive(&trust_cache_rt_lock);
        LOG_ERROR(TAG_TOOL, TOOL_CORE, "dagutc add: commit failed rc=%d, unlinked\n",
                  (int)commitStatus);
        return ENOSPC;
    }

    LOG_INFO(TAG_TOOL, TOOL_CORE, "dagutc add: n=%u type=0x%02x active=%u\n",
             (unsigned)gPlan.count, (unsigned)gPlan.type, (unsigned)gTable.active);
    return 0;
}

/* `kern.dagu_tc_del` 写路径：40hex → 记账找 group → 在 loadableTCHead 找节点并摘链 →
 * 把该 group 全部标 DELETED。**绝不 kfree**（避免 AMFI query token UAF）。 */
int DelLocked(struct sysctl_req *req)
{
    const int readError = ReadStringArg(req, gInBuf, sizeof(gInBuf));
    if (readError != 0) {
        return readError;
    }
    const CHAR8 *token = SkipSpaces(gInBuf);
    UINT8 cdhash[DAGU_TC_CDHASH_BYTES];
    const INT32 parseStatus = DaguTcParseCdhash(token, StrLen(token), cdhash);
    if (parseStatus != DAGU_TC_OK) {
        return EINVAL;
    }

    UINT32 group = 0u;
    if (DaguTcFindActive(&gTable, cdhash, &group) != DAGU_TC_OK) {
        return ENOENT;
    }

    TrustCache_t *node = nullptr;
    BOOL unlinked = FALSE;
    lck_rw_lock_exclusive(&trust_cache_rt_lock);
    if (trust_cache_mut_rt != nullptr) {
        for (TrustCache_t *n = trust_cache_mut_rt->loadableTCHead; n != nullptr; n = n->next) {
            if (n->module == nullptr) {
                continue;
            }
            const UINT8 *m = reinterpret_cast<const UINT8 *>(n->module);
            if (DaguTcModuleContains(m, (UINTN)n->moduleSize, cdhash)) {
                node = n;
                break;
            }
        }
        if (node != nullptr) {
            unlinked = DaguTcChainUnlink(&trust_cache_mut_rt->loadableTCHead, node);
        }
    }
    lck_rw_unlock_exclusive(&trust_cache_rt_lock);

    /* 节点可能含本批次的多条记录：全部标删除，和摘链后的实际可见性一致。 */
    const UINTN marked = DaguTcMarkGroupDeleted(&gTable, group);
    if (!unlinked) {
        LOG_WARN(TAG_TOOL, TOOL_CORE, "dagutc del: node not in loadable chain, marked=%u\n",
                 (unsigned)marked);
        return ENOENT;
    }
    LOG_INFO(TAG_TOOL, TOOL_CORE, "dagutc del: unlinked group=%u entries=%u active=%u\n",
             (unsigned)group, (unsigned)marked, (unsigned)gTable.active);
    return 0;
}

/* `kern.dagu_tc_query` 写路径：40hex → query_trust_cache(kTCQueryTypeAll) → 存最近结果。 */
int QueryLocked(struct sysctl_req *req)
{
    const int readError = ReadStringArg(req, gInBuf, sizeof(gInBuf));
    if (readError != 0) {
        return readError;
    }
    const CHAR8 *text = SkipSpaces(gInBuf);
    UINT8 cdhash[DAGU_TC_CDHASH_BYTES];
    if (DaguTcParseCdhash(text, StrLen(text), cdhash) != DAGU_TC_OK) {
        return EINVAL;
    }

    TrustCacheQueryToken_t queryToken;
    for (UINTN i = 0u; i < sizeof(queryToken); ++i) {
        reinterpret_cast<UINT8 *>(&queryToken)[i] = 0u;
    }
    const kern_return_t kr = query_trust_cache(kTCQueryTypeAll, cdhash, &queryToken);
    const BOOL hit = (kr == KERN_SUCCESS && queryToken.trustCache != nullptr) ? TRUE : FALSE;

    UINT8 tcType = 0u;
    UINT8 flags = 0u;
    UINT8 hashType = 0u;
    UINT8 category = 0u;
    if (hit) {
        tcType = (UINT8)queryToken.trustCache->type;
        const TrustCache_t *tc = queryToken.trustCache;
        const UINT8 *module = reinterpret_cast<const UINT8 *>(tc->module);
        const UINTN moduleBytes = (UINTN)tc->moduleSize;
        if (module != nullptr && queryToken.trustCacheEntry != nullptr &&
            moduleBytes >= (UINTN)DAGU_TC_HEADER_BYTES) {
            const UINTN moduleAddr = reinterpret_cast<UINTN>(module);
            const UINTN entryAddr = reinterpret_cast<UINTN>(queryToken.trustCacheEntry);
            if (entryAddr >= moduleAddr && (entryAddr - moduleAddr) < moduleBytes) {
                const UINTN off = entryAddr - moduleAddr;
                const UINT32 version = (UINT32)module[0] | ((UINT32)module[1] << 8) |
                                       ((UINT32)module[2] << 16) | ((UINT32)module[3] << 24);
                /* v2 entry: 24 B (CDHash 20 + hashType + flags + constraintCategory + reserved0)
                 * v1 entry: 22 B (CDHash 20 + hashType + flags) */
                if (version == 2u && off >= (UINTN)DAGU_TC_HEADER_BYTES &&
                    (off - (UINTN)DAGU_TC_HEADER_BYTES) % (UINTN)DAGU_TC_ENTRY_BYTES == 0u &&
                    off + (UINTN)DAGU_TC_ENTRY_BYTES <= moduleBytes) {
                    const UINT8 *entry = module + off;
                    hashType = entry[20];
                    flags = entry[21];
                    category = entry[22];
                } else if (version == 1u && off >= (UINTN)DAGU_TC_HEADER_BYTES &&
                           (off - (UINTN)DAGU_TC_HEADER_BYTES) % 22u == 0u &&
                           off + 22u <= moduleBytes) {
                    const UINT8 *entry = module + off;
                    hashType = entry[20];
                    flags = entry[21];
                }
            }
        }
    }
    (VOID)DaguTcFormatQuery(gQueryResult, sizeof(gQueryResult), hit,
                            tcType, flags, hashType, category);
    if (kr != KERN_SUCCESS && kr != KERN_NOT_FOUND) {
        LOG_WARN(TAG_TOOL, TOOL_CORE, "dagutc query: query_trust_cache kr=0x%x\n",
                 (unsigned)kr);
        return EIO;
    }
    LOG_DEBUG(TAG_TOOL, TOOL_CORE, "dagutc query: hit=%u type=0x%02x flags=0x%02x\n",
              (unsigned)hit, (unsigned)tcType, (unsigned)flags);
    return 0;
}

int AddHandler(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
    (VOID)oidp;
    (VOID)arg1;
    (VOID)arg2;
    if (req == nullptr) {
        return EINVAL;
    }
    if (req->newptr == 0) {
        if (!LockState()) {
            return ENXIO;
        }
        const int error = EmitStatusLocked(req);
        UnlockState();
        return error;
    }
    if (!IsRootCred(req)) {
        return EPERM;
    }
    if (!LockState()) {
        return ENXIO;
    }
    const int error = AddLocked(req);
    UnlockState();
    return error;
}

int ListHandler(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
    (VOID)oidp;
    (VOID)arg1;
    (VOID)arg2;
    if (req == nullptr) {
        return EINVAL;
    }
    if (req->newptr != 0) {
        return EPERM;
    }
    if (!LockState()) {
        return ENXIO;
    }
    const UINTN len = DaguTcFormatList(&gTable, gOutBuf, sizeof(gOutBuf));
    if (len == 0u && gTable.active != 0u) {
        UnlockState();
        return ENOSPC;
    }
    const int error = SYSCTL_OUT(req, gOutBuf, len);
    UnlockState();
    return error;
}

int QueryHandler(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
    (VOID)oidp;
    (VOID)arg1;
    (VOID)arg2;
    if (req == nullptr) {
        return EINVAL;
    }
    if (!LockState()) {
        return ENXIO;
    }
    int error = 0;
    if (req->newptr != 0) {
        error = QueryLocked(req);
    } else {
        const UINTN len = StrLen(gQueryResult);
        error = SYSCTL_OUT(req, gQueryResult, len);
    }
    UnlockState();
    return error;
}

int DelHandler(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
    (VOID)oidp;
    (VOID)arg1;
    (VOID)arg2;
    if (req == nullptr) {
        return EINVAL;
    }
    if (req->newptr == 0) {
        if (!LockState()) {
            return ENXIO;
        }
        const int error = EmitStatusLocked(req);
        UnlockState();
        return error;
    }
    if (!IsRootCred(req)) {
        return EPERM;
    }
    if (!LockState()) {
        return ENXIO;
    }
    const int error = DelLocked(req);
    UnlockState();
    return error;
}

VOID ZeroOid(struct sysctl_oid *o)
{
    CHAR8 *bytes = reinterpret_cast<CHAR8 *>(o);
    for (UINTN i = 0u; i < sizeof(*o); ++i) {
        bytes[i] = 0u;
    }
}

/* 与 HwMonSysctl 相同的字段约定：CTLFLAG_OID2 + SYSCTL_OID_VERSION 是硬要求（否则
 * kern_newsysctl.c 会 panic）；CTLFLAG_PERMANENT 绝不能加（它表示链接期 oid）。 */
VOID FillOid(struct sysctl_oid *o, const CHAR8 *name, int kind, const CHAR8 *descr,
             int (*handler)(struct sysctl_oid *, void *, int, struct sysctl_req *))
{
    ZeroOid(o);
    o->oid_parent = &sysctl__kern_children;
    o->oid_number = OID_AUTO;
    o->oid_kind = kind;
    o->oid_version = SYSCTL_OID_VERSION;
    o->oid_name = name;
    o->oid_handler = handler;
    o->oid_fmt = "A";
    o->oid_descr = descr;
}

} /* namespace */

extern "C" VOID dagu_trust_cache_init(VOID)
{
    UINT32 expected = 0u;
    if (!__atomic_compare_exchange_n(&gInitState, &expected, 1u, false, __ATOMIC_ACQ_REL,
                                     __ATOMIC_ACQUIRE)) {
        return; /* 已经注册过，或另一个线程正在注册 */
    }

    DebugUtil::Init();
    DebugUtil::SetMasks(TAG_TOOL, MASK_I | MASK_W | MASK_E, MASK_SUB_ALL);
    DebugUtil::ApplyBootArgs(TAG_TOOL, MASK_ALL);

    DaguTcTableReset(&gTable);
    CopyText(gQueryResult, sizeof(gQueryResult), "none\n");
    gOutBuf[0] = '\0';
    gInBuf[0] = '\0';

    if (gLock == nullptr) {
        gLockGroup = lck_grp_alloc_init("dagu.trust_cache", nullptr);
        if (gLockGroup != nullptr) {
            gLock = lck_mtx_alloc_init(gLockGroup, nullptr);
        }
    }
    if (gLock == nullptr) {
        LOG_ERROR(TAG_TOOL, TOOL_CORE, "dagutc init: lock allocation failed\n");
        __atomic_store_n(&gInitState, 0u, __ATOMIC_RELEASE);
        return;
    }

    FillOid(&gOid[0], "dagu_tc_add",
            (int)(CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2),
            "dynamic trust cache add: write TSV lines (cdhash, category, flags[, type])",
            &AddHandler);
    FillOid(&gOid[1], "dagu_tc_list",
            (int)(CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2),
            "dynamic trust cache active entries (TSV)", &ListHandler);
    FillOid(&gOid[2], "dagu_tc_query",
            (int)(CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2),
            "query trust cache by 40-hex cdhash; read last result", &QueryHandler);
    FillOid(&gOid[3], "dagu_tc_del",
            (int)(CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2),
            "unlink a loadable trust cache by 40-hex cdhash (never frees)", &DelHandler);

    for (UINTN i = 0u; i < kOidCount; ++i) {
        /* 本 XNU 的 sysctl_register_oid() 返回 void（bsd/sys/sysctl.h）：注册即结果。 */
        sysctl_register_oid(&gOid[i]);
    }
    __atomic_store_n(&gInitState, 2u, __ATOMIC_RELEASE);
    LOG_INFO(TAG_TOOL, TOOL_CORE, "dagutc init: 4 dynamic oids registered\n");
}

#else /* !KERNEL || DAGU_SYSHOOK_HOST_TEST */

extern "C" VOID dagu_trust_cache_init(VOID) {}

#endif

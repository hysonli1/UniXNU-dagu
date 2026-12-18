/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* DaguTrustCacheCore.h —— 动态 TrustCache 的**纯算法/解析/序列化**层（package/core/SysHook/core）。
 *
 * 本头零内核依赖：只 include "types.h"，不引用任何 XNU 私有类型/函数，因此 host 单测与
 * 内核壳（DaguTrustCache.cpp）复用同一份字节布局代码。内核壳只负责：sysctl 注册、root 校验、
 * kalloc、持 `trust_cache_rt_lock` 挂/摘链。
 *
 * 与 XNU / libTrustCache 精确对齐（UniXNU/.cache/xnu-work/EXTERNAL_HEADERS/TrustCache/）：
 *   - TrustCacheModule2_t: packed 24 B header (`u32 version=2`, `u8 uuid[16]`, `u32 numEntries`)，
 *     紧随 `numEntries` 个 packed 24 B `TrustCacheEntry2_t`：
 *         cdhash[20] | hashType(1) | flags(1) | constraintCategory(1) | reserved0(1)
 *   - TrustCacheEntry2_t 的 hashType 用 2（SHA256），reserved0 必须为 0。
 *   - 条目严格按 cdhash 升序（libTrustCache 的二分查找依赖该不变量）。
 *   - 0/1/2/3 是 static / engineering / legacy / DTRS 类型；动态注入只允许 loadable 类型
 *     (0x04..0x17)，默认 0x10 = kTCTypeGlobalDiskImage。
 *
 * 零静态构造器：所有函数只操作调用方给的 POD；内核侧状态放 .bss。
 */
#ifndef DAGU_TRUST_CACHE_CORE_H
#define DAGU_TRUST_CACHE_CORE_H

#include "types.h"

/* types.h 只给 BOOL 类型（C=_Bool / C++=bool）不给值；与 EDK2 / XNU 的 TRUE/FALSE 共存。 */
#ifndef TRUE
#define TRUE  ((BOOL)1)
#endif
#ifndef FALSE
#define FALSE ((BOOL)0)
#endif

/* ---------------------------------------------------------------- 容量 / 布局 ---- */
#define DAGU_TC_MAX_ENTRIES     128u   /* 记账表与单次写入的硬上限 */
#define DAGU_TC_CDHASH_BYTES    20u
#define DAGU_TC_CDHASH_HEX_LEN  40u
#define DAGU_TC_UUID_BYTES      16u
#define DAGU_TC_HEADER_BYTES    24u
#define DAGU_TC_ENTRY_BYTES     24u
#define DAGU_TC_MODULE_VERSION  2u
#define DAGU_TC_HASH_TYPE_SHA256 2u     /* TrustCacheEntry2_t.hashType: SHA256 */
#define DAGU_TC_TYPE_MIN        0x04u   /* 首个 loadable 类型（kTCTypeLTRS） */
#define DAGU_TC_TYPE_MAX        0x17u   /* 末个已知 loadable 类型（kTCTypeCryptex1GenericSupplemental） */
#define DAGU_TC_DEFAULT_TYPE    0x10u   /* kTCTypeGlobalDiskImage */
#define DAGU_TC_TEXT_MAX        8192u   /* 单次 sysctl 读写上限（128 行 * 54 B < 8192） */
#define DAGU_TC_QUERY_MAX       128u    /* query 结果缓冲上限 */
#define DAGU_TC_STATUS_MAX      64u     /* add/del 读状态缓冲上限 */

/* 记账记录状态（.bss POD） */
#define DAGU_TC_REC_FREE     0u
#define DAGU_TC_REC_ACTIVE   1u
#define DAGU_TC_REC_DELETED  2u

/* 返回值：0 成功，负数错误（内核壳映射到 errno）。 */
enum DaguTcStatus {
    DAGU_TC_OK              = 0,
    DAGU_TC_ERR_EMPTY       = -1,
    DAGU_TC_ERR_FORMAT      = -2,
    DAGU_TC_ERR_HEX         = -3,
    DAGU_TC_ERR_RANGE       = -4,
    DAGU_TC_ERR_TYPE        = -5,
    DAGU_TC_ERR_FULL        = -6,
    DAGU_TC_ERR_NOT_FOUND   = -7,
    DAGU_TC_ERR_BUFFER      = -8
};

/* 一条解析出来的待注入条目（TSV 一行的语义）。 */
typedef struct DaguTcEntrySpec {
    UINT8 cdhash[DAGU_TC_CDHASH_BYTES];
    UINT8 category;   /* constraintCategory 0..255 */
    UINT8 flags;      /* TrustCacheEntry2_t.flags 0..255 */
    UINT8 type;       /* loadable TCType_t，默认 0x10 */
} DaguTcEntrySpec;

/* 记账记录：一条 cdhash 从注入到删除的完整生命周期。删除只把 state 置 DELETED，
 * 不回收记录（最多 128 个槽；重新注入同一 cdhash 时复用该槽）。 */
typedef struct DaguTcRecord {
    UINT8 cdhash[DAGU_TC_CDHASH_BYTES];
    UINT8 category;
    UINT8 flags;
    UINT8 type;
    UINT8 state;      /* DAGU_TC_REC_* */
    UINT32 group;     /* 同一次 kern.dagu_tc_add 写入的条目共享一个 group（同一 TrustCache_t 节点） */
} DaguTcRecord;

typedef struct DaguTcTable {
    DaguTcRecord records[DAGU_TC_MAX_ENTRIES];
    UINT32 used;      /* 已占用槽（active + deleted） */
    UINT32 active;    /* 当前活跃条目数 */
    UINT32 nextGroup; /* 从 1 开始，每次成功批次 +1 */
} DaguTcTable;

/* 一次 add 的计划：过滤重复后、按 cdhash 升序排列的新条目；count==0 表示整批都是重复。 */
typedef struct DaguTcAddPlan {
    DaguTcEntrySpec entries[DAGU_TC_MAX_ENTRIES];
    UINTN count;
    UINTN duplicates;
    UINT8 type;
    UINT32 group;
} DaguTcAddPlan;

/* ---------------------------------------------------------------- 小工具 ---- */
inline VOID DaguTcZero(VOID *dst, UINTN len)
{
    UINT8 *p = reinterpret_cast<UINT8 *>(dst);
    for (UINTN i = 0u; i < len; ++i) {
        p[i] = 0u;
    }
}

inline VOID DaguTcCopy(VOID *dst, const VOID *src, UINTN len)
{
    UINT8 *d = reinterpret_cast<UINT8 *>(dst);
    const UINT8 *s = reinterpret_cast<const UINT8 *>(src);
    for (UINTN i = 0u; i < len; ++i) {
        d[i] = s[i];
    }
}

inline BOOL DaguTcSameCdhash(const UINT8 a[DAGU_TC_CDHASH_BYTES],
                             const UINT8 b[DAGU_TC_CDHASH_BYTES])
{
    for (UINTN i = 0u; i < (UINTN)DAGU_TC_CDHASH_BYTES; ++i) {
        if (a[i] != b[i]) {
            return FALSE;
        }
    }
    return TRUE;
}

inline INT32 DaguTcCompareCdhash(const UINT8 a[DAGU_TC_CDHASH_BYTES],
                                 const UINT8 b[DAGU_TC_CDHASH_BYTES])
{
    for (UINTN i = 0u; i < (UINTN)DAGU_TC_CDHASH_BYTES; ++i) {
        if (a[i] < b[i]) {
            return -1;
        }
        if (a[i] > b[i]) {
            return 1;
        }
    }
    return 0;
}

/* static(0x00)/engineering(0x01)/legacy(0x02)/DTRS(0x03) 禁止动态注入；只允许 loadable 类型。 */
inline BOOL DaguTcTypeIsLoadable(UINT8 type)
{
    return (type >= (UINT8)DAGU_TC_TYPE_MIN && type <= (UINT8)DAGU_TC_TYPE_MAX) ? TRUE : FALSE;
}

/* ---------------------------------------------------------------- 解析 ---- */
inline INT32 DaguTcHexNibble(CHAR8 c)
{
    if (c >= '0' && c <= '9') {
        return (INT32)(c - '0');
    }
    if (c >= 'a' && c <= 'f') {
        return (INT32)(c - 'a') + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return (INT32)(c - 'A') + 10;
    }
    return -1;
}

/* 严格 40 位 hex ↔ 20 字节 cdhash。长度或字符非法一律 DAGU_TC_ERR_HEX。 */
inline INT32 DaguTcParseCdhash(const CHAR8 *hex, UINTN len,
                               UINT8 out[DAGU_TC_CDHASH_BYTES])
{
    if (hex == nullptr || out == nullptr) {
        return DAGU_TC_ERR_FORMAT;
    }
    if (len != (UINTN)DAGU_TC_CDHASH_HEX_LEN) {
        return DAGU_TC_ERR_HEX;
    }
    for (UINTN i = 0u; i < (UINTN)DAGU_TC_CDHASH_BYTES; ++i) {
        const INT32 hi = DaguTcHexNibble(hex[2u * i]);
        const INT32 lo = DaguTcHexNibble(hex[2u * i + 1u]);
        if (hi < 0 || lo < 0) {
            return DAGU_TC_ERR_HEX;
        }
        out[i] = (UINT8)((hi << 4) | lo);
    }
    return DAGU_TC_OK;
}

/* 40 位小写 hex + NUL；out 至少 41 B。返回写入的字符数（40）。 */
inline UINTN DaguTcFormatCdhash(const UINT8 cdhash[DAGU_TC_CDHASH_BYTES],
                                CHAR8 out[DAGU_TC_CDHASH_HEX_LEN + 1u])
{
    static const CHAR8 kHex[] = "0123456789abcdef";
    if (cdhash == nullptr || out == nullptr) {
        return 0u;
    }
    for (UINTN i = 0u; i < (UINTN)DAGU_TC_CDHASH_BYTES; ++i) {
        out[2u * i] = kHex[(cdhash[i] >> 4) & 0x0Fu];
        out[2u * i + 1u] = kHex[cdhash[i] & 0x0Fu];
    }
    out[DAGU_TC_CDHASH_HEX_LEN] = '\0';
    return (UINTN)DAGU_TC_CDHASH_HEX_LEN;
}

/* 十进制 0..255（只接受数字，拒绝空串/符号/空白/前导 0x）。 */
inline INT32 DaguTcParseDecU8(const CHAR8 *s, UINTN len, UINT8 *out)
{
    if (s == nullptr || out == nullptr) {
        return DAGU_TC_ERR_FORMAT;
    }
    if (len == 0u || len > 3u) {
        return DAGU_TC_ERR_FORMAT;
    }
    UINT32 value = 0u;
    for (UINTN i = 0u; i < len; ++i) {
        if (s[i] < '0' || s[i] > '9') {
            return DAGU_TC_ERR_FORMAT;
        }
        value = value * 10u + (UINT32)(s[i] - '0');
    }
    if (value > 255u) {
        return DAGU_TC_ERR_RANGE;
    }
    *out = (UINT8)value;
    return DAGU_TC_OK;
}

/* type 列：`0xNN`（hex）或十进制；解析后必须是 loadable 类型。 */
inline INT32 DaguTcParseTypeToken(const CHAR8 *s, UINTN len, UINT8 *out)
{
    if (s == nullptr || out == nullptr || len == 0u) {
        return DAGU_TC_ERR_FORMAT;
    }
    UINT32 value = 0u;
    if (len >= 2u && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        if (len < 3u || len > 4u) {
            return DAGU_TC_ERR_FORMAT;
        }
        for (UINTN i = 2u; i < len; ++i) {
            const INT32 nib = DaguTcHexNibble(s[i]);
            if (nib < 0) {
                return DAGU_TC_ERR_FORMAT;
            }
            value = (value << 4) | (UINT32)nib;
        }
    } else {
        UINT8 dec = 0u;
        const INT32 rc = DaguTcParseDecU8(s, len, &dec);
        if (rc != DAGU_TC_OK) {
            return rc;
        }
        value = (UINT32)dec;
    }
    if (value > 255u) {
        return DAGU_TC_ERR_RANGE;
    }
    if (!DaguTcTypeIsLoadable((UINT8)value)) {
        return DAGU_TC_ERR_TYPE;
    }
    *out = (UINT8)value;
    return DAGU_TC_OK;
}

inline UINTN DaguTcFindTab(const CHAR8 *line, UINTN len, UINTN start)
{
    for (UINTN i = start; i < len; ++i) {
        if (line[i] == '\t') {
            return i;
        }
    }
    return len;
}

/* 解析一行 TSV：`<40hex>\t<category>\t<flags>[\t<type_hex_or_dec>]`。
 * len 不含换行；容忍行尾 '\r'（CRLF）。多余列/缺列/空列一律拒绝。 */
inline INT32 DaguTcParseLine(const CHAR8 *line, UINTN len, DaguTcEntrySpec *out)
{
    if (line == nullptr || out == nullptr) {
        return DAGU_TC_ERR_FORMAT;
    }
    if (len > 0u && line[len - 1u] == '\r') {
        --len;
    }
    if (len == 0u) {
        return DAGU_TC_ERR_EMPTY;
    }

    const UINTN t1 = DaguTcFindTab(line, len, 0u);
    if (t1 == len) {
        return DAGU_TC_ERR_FORMAT;
    }
    const UINTN t2 = DaguTcFindTab(line, len, t1 + 1u);
    if (t2 == len) {
        return DAGU_TC_ERR_FORMAT;
    }
    const UINTN t3 = DaguTcFindTab(line, len, t2 + 1u);

    const UINTN c0len = t1;
    const UINTN c1len = t2 - (t1 + 1u);
    const UINTN c2len = ((t3 == len) ? len : t3) - (t2 + 1u);
    const UINTN c3start = t3 + 1u;
    const UINTN c3len = (t3 == len) ? 0u : (len - c3start);
    if (t3 != len && DaguTcFindTab(line, len, c3start) != len) {
        return DAGU_TC_ERR_FORMAT; /* 超过 4 列 */
    }

    INT32 rc = DaguTcParseCdhash(line, c0len, out->cdhash);
    if (rc != DAGU_TC_OK) {
        return rc;
    }
    rc = DaguTcParseDecU8(line + t1 + 1u, c1len, &out->category);
    if (rc != DAGU_TC_OK) {
        return rc;
    }
    rc = DaguTcParseDecU8(line + t2 + 1u, c2len, &out->flags);
    if (rc != DAGU_TC_OK) {
        return rc;
    }
    if (t3 == len) {
        out->type = (UINT8)DAGU_TC_DEFAULT_TYPE;
        return DAGU_TC_OK;
    }
    if (c3len == 0u) {
        return DAGU_TC_ERR_FORMAT;
    }
    return DaguTcParseTypeToken(line + c3start, c3len, &out->type);
}

/* 解析一次写入的多行文本（'\n' 分隔，容忍 CRLF 与空行）。最多 cap 条。 */
inline INT32 DaguTcParseInput(const CHAR8 *text, UINTN len,
                              DaguTcEntrySpec *out, UINTN cap, UINTN *outCount)
{
    if (outCount != nullptr) {
        *outCount = 0u;
    }
    if (text == nullptr || out == nullptr || outCount == nullptr) {
        return DAGU_TC_ERR_FORMAT;
    }
    if (cap == 0u || cap > (UINTN)DAGU_TC_MAX_ENTRIES) {
        return DAGU_TC_ERR_FULL;
    }

    UINTN count = 0u;
    UINTN start = 0u;
    while (start < len) {
        UINTN end = start;
        while (end < len && text[end] != '\n') {
            ++end;
        }
        UINTN lineLen = end - start;
        if (lineLen > 0u && text[start + lineLen - 1u] == '\r') {
            --lineLen;
        }
        if (lineLen > 0u) {
            if (count >= cap) {
                *outCount = count;
                return DAGU_TC_ERR_FULL;
            }
            const INT32 rc = DaguTcParseLine(text + start, lineLen, &out[count]);
            if (rc != DAGU_TC_OK) {
                *outCount = count;
                return rc;
            }
            ++count;
        }
        if (end >= len) {
            break;
        }
        start = end + 1u;
    }
    *outCount = count;
    return (count == 0u) ? DAGU_TC_ERR_EMPTY : DAGU_TC_OK;
}

/* ---------------------------------------------------------------- 记账表 ---- */
inline VOID DaguTcTableReset(DaguTcTable *table)
{
    if (table == nullptr) {
        return;
    }
    DaguTcZero(table, sizeof(*table));
    table->nextGroup = 1u;
}

/* 过滤重复（已活跃 + 批内重复）、校验统一 type、检查容量、按 cdhash 升序排列。
 * 若整批都是已存在的 CDHash，返回 OK 且 plan->count==0（幂等成功，不挂链）。 */
inline INT32 DaguTcPlanAdd(DaguTcTable *table,
                           const DaguTcEntrySpec *in, UINTN inCount,
                           DaguTcAddPlan *plan)
{
    if (table == nullptr || in == nullptr || plan == nullptr) {
        return DAGU_TC_ERR_FORMAT;
    }
    DaguTcZero(plan, sizeof(*plan));
    if (inCount == 0u) {
        return DAGU_TC_ERR_EMPTY;
    }
    if (inCount > (UINTN)DAGU_TC_MAX_ENTRIES) {
        return DAGU_TC_ERR_FULL;
    }
    if (!DaguTcTypeIsLoadable(in[0].type)) {
        return DAGU_TC_ERR_TYPE;
    }
    for (UINTN i = 1u; i < inCount; ++i) {
        if (!DaguTcTypeIsLoadable(in[i].type) || in[i].type != in[0].type) {
            return DAGU_TC_ERR_TYPE; /* 一个 TrustCache_t 只承载一种 type */
        }
    }

    UINTN added = 0u;
    for (UINTN i = 0u; i < inCount; ++i) {
        const DaguTcEntrySpec *spec = &in[i];
        BOOL duplicate = FALSE;
        for (UINTN r = 0u; r < (UINTN)DAGU_TC_MAX_ENTRIES; ++r) {
            const DaguTcRecord *rec = &table->records[r];
            if (rec->state == (UINT8)DAGU_TC_REC_ACTIVE &&
                DaguTcSameCdhash(rec->cdhash, spec->cdhash)) {
                duplicate = TRUE;
                break;
            }
        }
        if (!duplicate) {
            for (UINTN j = 0u; j < added; ++j) {
                if (DaguTcSameCdhash(plan->entries[j].cdhash, spec->cdhash)) {
                    duplicate = TRUE;
                    break;
                }
            }
        }
        if (duplicate) {
            continue;
        }
        plan->entries[added] = *spec;
        ++added;
    }

    /* 容量：新 cdhash 若命中 DELETED 槽可原位复用，否则要一个 FREE 槽。 */
    UINTN needFree = 0u;
    for (UINTN j = 0u; j < added; ++j) {
        BOOL reuse = FALSE;
        for (UINTN r = 0u; r < (UINTN)DAGU_TC_MAX_ENTRIES; ++r) {
            const DaguTcRecord *rec = &table->records[r];
            if (rec->state == (UINT8)DAGU_TC_REC_DELETED &&
                DaguTcSameCdhash(rec->cdhash, plan->entries[j].cdhash)) {
                reuse = TRUE;
                break;
            }
        }
        if (!reuse) {
            ++needFree;
        }
    }
    const UINTN freeSlots = (UINTN)DAGU_TC_MAX_ENTRIES - (UINTN)table->used;
    if (needFree > freeSlots) {
        return DAGU_TC_ERR_FULL;
    }

    /* 插入排序：模块要求 cdhash 严格升序。 */
    for (UINTN i = 1u; i < added; ++i) {
        const DaguTcEntrySpec key = plan->entries[i];
        UINTN j = i;
        while (j > 0u &&
               DaguTcCompareCdhash(plan->entries[j - 1u].cdhash, key.cdhash) > 0) {
            plan->entries[j] = plan->entries[j - 1u];
            --j;
        }
        plan->entries[j] = key;
    }

    plan->count = added;
    plan->duplicates = inCount - added;
    plan->type = in[0].type;
    plan->group = (added > 0u) ? table->nextGroup : 0u;
    return DAGU_TC_OK;
}

/* 提交计划到记账表（在模块已成功挂链后调用）。 */
inline INT32 DaguTcCommitAdd(DaguTcTable *table, const DaguTcAddPlan *plan)
{
    if (table == nullptr || plan == nullptr) {
        return DAGU_TC_ERR_FORMAT;
    }
    if (plan->count == 0u) {
        return DAGU_TC_OK;
    }
    if (plan->count > (UINTN)DAGU_TC_MAX_ENTRIES) {
        return DAGU_TC_ERR_FULL;
    }
    UINT32 group = table->nextGroup;
    if (group == 0u) {
        group = 1u;
    }
    for (UINTN j = 0u; j < plan->count; ++j) {
        const DaguTcEntrySpec *spec = &plan->entries[j];
        DaguTcRecord *slot = nullptr;
        for (UINTN r = 0u; r < (UINTN)DAGU_TC_MAX_ENTRIES; ++r) {
            DaguTcRecord *rec = &table->records[r];
            if (rec->state == (UINT8)DAGU_TC_REC_DELETED &&
                DaguTcSameCdhash(rec->cdhash, spec->cdhash)) {
                slot = rec;
                break;
            }
        }
        if (slot == nullptr) {
            for (UINTN r = 0u; r < (UINTN)DAGU_TC_MAX_ENTRIES; ++r) {
                DaguTcRecord *rec = &table->records[r];
                if (rec->state == (UINT8)DAGU_TC_REC_FREE) {
                    slot = rec;
                    break;
                }
            }
        }
        if (slot == nullptr) {
            return DAGU_TC_ERR_FULL; /* 计划阶段已保证不会走到这里 */
        }
        if (slot->state == (UINT8)DAGU_TC_REC_FREE) {
            ++table->used;
        }
        DaguTcCopy(slot->cdhash, spec->cdhash, (UINTN)DAGU_TC_CDHASH_BYTES);
        slot->category = spec->category;
        slot->flags = spec->flags;
        slot->type = plan->type;
        slot->state = (UINT8)DAGU_TC_REC_ACTIVE;
        slot->group = group;
        ++table->active;
    }
    table->nextGroup = group + 1u;
    if (table->nextGroup == 0u) {
        table->nextGroup = 1u;
    }
    return DAGU_TC_OK;
}

/* 查找活跃条目；找到返回 OK 并写 *outGroup（可传 nullptr）。 */
inline INT32 DaguTcFindActive(const DaguTcTable *table,
                              const UINT8 cdhash[DAGU_TC_CDHASH_BYTES],
                              UINT32 *outGroup)
{
    if (table == nullptr || cdhash == nullptr) {
        return DAGU_TC_ERR_FORMAT;
    }
    for (UINTN r = 0u; r < (UINTN)DAGU_TC_MAX_ENTRIES; ++r) {
        const DaguTcRecord *rec = &table->records[r];
        if (rec->state == (UINT8)DAGU_TC_REC_ACTIVE &&
            DaguTcSameCdhash(rec->cdhash, cdhash)) {
            if (outGroup != nullptr) {
                *outGroup = rec->group;
            }
            return DAGU_TC_OK;
        }
    }
    return DAGU_TC_ERR_NOT_FOUND;
}

/* 把一个 group（同一 TrustCache_t 节点里的所有条目）全部标为 DELETED。返回标记条数。 */
inline UINTN DaguTcMarkGroupDeleted(DaguTcTable *table, UINT32 group)
{
    if (table == nullptr) {
        return 0u;
    }
    UINTN marked = 0u;
    for (UINTN r = 0u; r < (UINTN)DAGU_TC_MAX_ENTRIES; ++r) {
        DaguTcRecord *rec = &table->records[r];
        if (rec->state == (UINT8)DAGU_TC_REC_ACTIVE && rec->group == group) {
            rec->state = (UINT8)DAGU_TC_REC_DELETED;
            if (table->active > 0u) {
                --table->active;
            }
            ++marked;
        }
    }
    return marked;
}

/* ---------------------------------------------------------------- 序列化 ---- */
inline UINT64 DaguTcFnv1a64(UINT64 hash, const UINT8 *data, UINTN len)
{
    for (UINTN i = 0u; i < len; ++i) {
        hash ^= (UINT64)data[i];
        hash *= 0x100000001b3ULL;
    }
    return hash;
}

/* 确定性 UUID：对 v2 模块的版本/条数/sorted 条目内容做两路 FNV-1a-64，大端写入 16 B。
 * 同一批条目每次生成完全相同 UUID（重复加载可按 UUID 判定），不依赖时间/随机数。 */
inline VOID DaguTcDeriveUuid(const DaguTcEntrySpec *entries, UINTN count,
                             UINT8 uuid[DAGU_TC_UUID_BYTES])
{
    static const UINT64 kSeed1 = 0xcbf29ce484222325ULL;
    static const UINT64 kSeed2 = 0x84222325cbf29ce4ULL;
    UINT64 h1 = kSeed1;
    UINT64 h2 = kSeed2;

    UINT8 header[8];
    header[0] = (UINT8)DAGU_TC_MODULE_VERSION;
    header[1] = 0u;
    header[2] = 0u;
    header[3] = 0u;
    header[4] = (UINT8)(count & 0xFFu);
    header[5] = (UINT8)((count >> 8) & 0xFFu);
    header[6] = (UINT8)((count >> 16) & 0xFFu);
    header[7] = (UINT8)((count >> 24) & 0xFFu);
    h1 = DaguTcFnv1a64(h1, header, sizeof(header));
    h2 = DaguTcFnv1a64(h2, header, sizeof(header));

    if (entries != nullptr) {
        for (UINTN i = 0u; i < count; ++i) {
            const DaguTcEntrySpec *e = &entries[i];
            h1 = DaguTcFnv1a64(h1, e->cdhash, (UINTN)DAGU_TC_CDHASH_BYTES);
            h2 = DaguTcFnv1a64(h2, e->cdhash, (UINTN)DAGU_TC_CDHASH_BYTES);
            const UINT8 tail[3] = {
                (UINT8)DAGU_TC_HASH_TYPE_SHA256, e->flags, e->category
            };
            h1 = DaguTcFnv1a64(h1, tail, sizeof(tail));
            h2 = DaguTcFnv1a64(h2, tail, sizeof(tail));
        }
    }
    const UINT8 domain = 0xA5u;
    h2 = DaguTcFnv1a64(h2, &domain, 1u);

    for (UINTN i = 0u; i < 8u; ++i) {
        const UINTN shift = 56u - 8u * i;
        uuid[i] = (UINT8)((h1 >> shift) & 0xFFu);
        uuid[8u + i] = (UINT8)((h2 >> shift) & 0xFFu);
    }
    BOOL allZero = TRUE;
    for (UINTN i = 0u; i < (UINTN)DAGU_TC_UUID_BYTES; ++i) {
        if (uuid[i] != 0u) {
            allZero = FALSE;
            break;
        }
    }
    if (allZero) {
        uuid[0] = 0xDAu;
    }
}

/* 构造 TrustCacheModule2_t 字节：packed 24 B header + n × packed 24 B entry。
 * plan->entries 必须是 DaguTcPlanAdd 产出的升序唯一列表。返回写入字节数或 0。 */
inline UINTN DaguTcBuildModule(const DaguTcAddPlan *plan, UINT8 *out, UINTN cap)
{
    if (plan == nullptr || out == nullptr) {
        return 0u;
    }
    if (plan->count == 0u || plan->count > (UINTN)DAGU_TC_MAX_ENTRIES) {
        return 0u;
    }
    const UINTN bytes = (UINTN)DAGU_TC_HEADER_BYTES +
                        (UINTN)DAGU_TC_ENTRY_BYTES * plan->count;
    if (cap < bytes) {
        return 0u;
    }
    DaguTcZero(out, bytes);

    /* header: version LE, uuid[16], numEntries LE */
    out[0] = (UINT8)DAGU_TC_MODULE_VERSION;
    DaguTcDeriveUuid(plan->entries, plan->count, out + 4u);
    const UINT32 n = (UINT32)plan->count;
    out[20] = (UINT8)(n & 0xFFu);
    out[21] = (UINT8)((n >> 8) & 0xFFu);
    out[22] = (UINT8)((n >> 16) & 0xFFu);
    out[23] = (UINT8)((n >> 24) & 0xFFu);

    UINTN pos = (UINTN)DAGU_TC_HEADER_BYTES;
    for (UINTN i = 0u; i < plan->count; ++i) {
        const DaguTcEntrySpec *e = &plan->entries[i];
        DaguTcCopy(out + pos, e->cdhash, (UINTN)DAGU_TC_CDHASH_BYTES);
        out[pos + 20u] = (UINT8)DAGU_TC_HASH_TYPE_SHA256;
        out[pos + 21u] = e->flags;
        out[pos + 22u] = e->category;
        out[pos + 23u] = 0u; /* reserved0 */
        pos += (UINTN)DAGU_TC_ENTRY_BYTES;
    }
    return pos;
}

/* 校验一个已挂链 v2 模块是否包含指定 cdhash（删除摘链时定位节点用）。 */
inline BOOL DaguTcModuleContains(const UINT8 *module, UINTN moduleBytes,
                                 const UINT8 cdhash[DAGU_TC_CDHASH_BYTES])
{
    if (module == nullptr || cdhash == nullptr ||
        moduleBytes < (UINTN)DAGU_TC_HEADER_BYTES) {
        return FALSE;
    }
    const UINT32 version = (UINT32)module[0] | ((UINT32)module[1] << 8) |
                           ((UINT32)module[2] << 16) | ((UINT32)module[3] << 24);
    if (version != (UINT32)DAGU_TC_MODULE_VERSION) {
        return FALSE;
    }
    const UINT32 numEntries = (UINT32)module[20] | ((UINT32)module[21] << 8) |
                              ((UINT32)module[22] << 16) | ((UINT32)module[23] << 24);
    const UINTN payload = moduleBytes - (UINTN)DAGU_TC_HEADER_BYTES;
    if ((UINTN)numEntries > payload / (UINTN)DAGU_TC_ENTRY_BYTES) {
        return FALSE;
    }
    for (UINTN i = 0u; i < (UINTN)numEntries; ++i) {
        const UINT8 *entry = module + (UINTN)DAGU_TC_HEADER_BYTES +
                             (UINTN)DAGU_TC_ENTRY_BYTES * i;
        if (DaguTcSameCdhash(entry, cdhash)) {
            return TRUE;
        }
    }
    return FALSE;
}

/* ---------------------------------------------------------------- 文本输出 ---- */
inline UINTN DaguTcAppendText(CHAR8 *out, UINTN cap, UINTN pos,
                              const CHAR8 *text, UINTN len)
{
    if (pos + len + 1u > cap) {
        return 0u;
    }
    for (UINTN i = 0u; i < len; ++i) {
        out[pos + i] = text[i];
    }
    return pos + len;
}

inline UINTN DaguTcAppendU32(CHAR8 *out, UINTN cap, UINTN pos, UINT32 value)
{
    CHAR8 digits[10];
    UINTN n = 0u;
    if (value == 0u) {
        digits[n++] = '0';
    } else {
        while (value > 0u && n < sizeof(digits)) {
            digits[n++] = (CHAR8)('0' + (value % 10u));
            value /= 10u;
        }
    }
    if (pos + n + 1u > cap) {
        return 0u;
    }
    for (UINTN i = 0u; i < n; ++i) {
        out[pos + i] = digits[n - 1u - i];
    }
    return pos + n;
}

inline UINTN DaguTcAppendHexByte(CHAR8 *out, UINTN cap, UINTN pos, UINT8 value)
{
    static const CHAR8 kHex[] = "0123456789abcdef";
    if (pos + 2u + 1u > cap) {
        return 0u;
    }
    out[pos] = kHex[(value >> 4) & 0x0Fu];
    out[pos + 1u] = kHex[value & 0x0Fu];
    return pos + 2u;
}

/* 列出所有活跃条目：`cdhash\tcategory\tflags\ttype\n`，type 以 0xNN 输出。
 * 成功返回写入字节数（不含 NUL）并 NUL 结尾；缓冲不够返回 0。 */
inline UINTN DaguTcFormatList(const DaguTcTable *table, CHAR8 *out, UINTN cap)
{
    if (out == nullptr || cap == 0u) {
        return 0u;
    }
    out[0] = '\0';
    if (table == nullptr) {
        return 0u;
    }
    UINTN pos = 0u;
    for (UINTN r = 0u; r < (UINTN)DAGU_TC_MAX_ENTRIES; ++r) {
        const DaguTcRecord *rec = &table->records[r];
        if (rec->state != (UINT8)DAGU_TC_REC_ACTIVE) {
            continue;
        }
        CHAR8 line[64];
        UINTN lp = 0u;
        lp = DaguTcFormatCdhash(rec->cdhash, line);
        lp = DaguTcAppendText(line, sizeof(line), lp, "\t", 1u);
        if (lp == 0u) {
            out[0] = '\0';
            return 0u;
        }
        lp = DaguTcAppendU32(line, sizeof(line), lp, (UINT32)rec->category);
        if (lp == 0u) {
            out[0] = '\0';
            return 0u;
        }
        lp = DaguTcAppendText(line, sizeof(line), lp, "\t", 1u);
        if (lp == 0u) {
            out[0] = '\0';
            return 0u;
        }
        lp = DaguTcAppendU32(line, sizeof(line), lp, (UINT32)rec->flags);
        if (lp == 0u) {
            out[0] = '\0';
            return 0u;
        }
        lp = DaguTcAppendText(line, sizeof(line), lp, "\t0x", 3u);
        if (lp == 0u) {
            out[0] = '\0';
            return 0u;
        }
        lp = DaguTcAppendHexByte(line, sizeof(line), lp, rec->type);
        if (lp == 0u) {
            out[0] = '\0';
            return 0u;
        }
        lp = DaguTcAppendText(line, sizeof(line), lp, "\n", 1u);
        if (lp == 0u) {
            out[0] = '\0';
            return 0u;
        }
        if (pos + lp + 1u > cap) {
            out[0] = '\0';
            return 0u;
        }
        for (UINTN i = 0u; i < lp; ++i) {
            out[pos + i] = line[i];
        }
        pos += lp;
    }
    out[pos] = '\0';
    return pos;
}

/* add/del 读状态：`ok entries=<active> used=<used>\n`。 */
inline UINTN DaguTcFormatStatus(const DaguTcTable *table, CHAR8 *out, UINTN cap)
{
    if (out == nullptr || cap == 0u) {
        return 0u;
    }
    out[0] = '\0';
    if (table == nullptr) {
        return 0u;
    }
    UINTN pos = 0u;
    pos = DaguTcAppendText(out, cap, pos, "ok entries=", 11u);
    if (pos == 0u) {
        out[0] = '\0';
        return 0u;
    }
    pos = DaguTcAppendU32(out, cap, pos, table->active);
    if (pos == 0u) {
        out[0] = '\0';
        return 0u;
    }
    pos = DaguTcAppendText(out, cap, pos, " used=", 6u);
    if (pos == 0u) {
        out[0] = '\0';
        return 0u;
    }
    pos = DaguTcAppendU32(out, cap, pos, table->used);
    if (pos == 0u) {
        out[0] = '\0';
        return 0u;
    }
    pos = DaguTcAppendText(out, cap, pos, "\n", 1u);
    if (pos == 0u) {
        out[0] = '\0';
        return 0u;
    }
    out[pos] = '\0';
    return pos;
}

/* query 最近一次结果：命中 `hit=1 type=0xNN flags=0xNN hashType=N category=N\n`；
 * 未命中 `hit=0\n`。缓冲不够返回 0。 */
inline UINTN DaguTcFormatQuery(CHAR8 *out, UINTN cap, BOOL hit,
                               UINT8 type, UINT8 flags,
                               UINT8 hashType, UINT8 category)
{
    if (out == nullptr || cap == 0u) {
        return 0u;
    }
    out[0] = '\0';
    UINTN pos = 0u;
    if (!hit) {
        pos = DaguTcAppendText(out, cap, pos, "hit=0\n", 6u);
        if (pos == 0u) {
            out[0] = '\0';
            return 0u;
        }
        out[pos] = '\0';
        return pos;
    }
    pos = DaguTcAppendText(out, cap, pos, "hit=1 type=0x", 13u);
    if (pos == 0u) {
        out[0] = '\0';
        return 0u;
    }
    pos = DaguTcAppendHexByte(out, cap, pos, type);
    if (pos == 0u) {
        out[0] = '\0';
        return 0u;
    }
    pos = DaguTcAppendText(out, cap, pos, " flags=0x", 9u);
    if (pos == 0u) {
        out[0] = '\0';
        return 0u;
    }
    pos = DaguTcAppendHexByte(out, cap, pos, flags);
    if (pos == 0u) {
        out[0] = '\0';
        return 0u;
    }
    pos = DaguTcAppendText(out, cap, pos, " hashType=", 10u);
    if (pos == 0u) {
        out[0] = '\0';
        return 0u;
    }
    pos = DaguTcAppendU32(out, cap, pos, (UINT32)hashType);
    if (pos == 0u) {
        out[0] = '\0';
        return 0u;
    }
    pos = DaguTcAppendText(out, cap, pos, " category=", 10u);
    if (pos == 0u) {
        out[0] = '\0';
        return 0u;
    }
    pos = DaguTcAppendU32(out, cap, pos, (UINT32)category);
    if (pos == 0u) {
        out[0] = '\0';
        return 0u;
    }
    pos = DaguTcAppendText(out, cap, pos, "\n", 1u);
    if (pos == 0u) {
        out[0] = '\0';
        return 0u;
    }
    out[pos] = '\0';
    return pos;
}

/* ---------------------------------------------------------------- 链式链表 ----
 * TrustCache_t 的前两个字段是 next/prev；内核壳和 host 测试用同一个模板实现挂头/摘链，
 * 保证「摘链修 prev/next」的逻辑有单测覆盖。 */
template <typename NodeT>
inline VOID DaguTcChainPush(NodeT **head, NodeT *node)
{
    if (head == nullptr || node == nullptr) {
        return;
    }
    node->prev = nullptr;
    node->next = *head;
    if (*head != nullptr) {
        (*head)->prev = node;
    }
    *head = node;
}

template <typename NodeT>
inline BOOL DaguTcChainUnlink(NodeT **head, NodeT *node)
{
    if (head == nullptr || node == nullptr) {
        return FALSE;
    }
    if (node->prev != nullptr) {
        node->prev->next = node->next;
    } else if (*head == node) {
        *head = node->next;
    } else {
        return FALSE; /* prev 为空且不是表头：不在链上 */
    }
    if (node->next != nullptr) {
        node->next->prev = node->prev;
    }
    node->next = nullptr;
    node->prev = nullptr;
    return TRUE;
}

#endif /* DAGU_TRUST_CACHE_CORE_H */

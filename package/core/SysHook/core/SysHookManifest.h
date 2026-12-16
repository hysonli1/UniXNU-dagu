/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* SysHookManifest.h —— `hooks.manifest` 的**无堆、零信任**纯文本解析器（package/core/SysHook/core）。
 *
 * 文件固定落盘 `/private/var/ngpu/hooks.manifest`（mode 0644），位于**未挂载**的
 * `/private/var/ngpu` 根，绝不进入任何系统 union 目录。它是 Phase 1 的运行时开关：
 * 一行一条 Hook，内核按行挂载，因此以后新增用户态服务 Hook **不再改 XNU 源码、不再重编内核**。
 *
 * 格式（6 列 TAB 分隔，第 1 行魔数，空行与 `#` 注释行忽略，支持 LF / CRLF）：：
 *
 *   # SYSHOOK-MANIFEST v1
 *   name<TAB>boot_arg<TAB>src<TAB>target<TAB>keeper<TAB>probe
 *
 *   - name     仅 `[a-z0-9._-]`，1..31 B（也是 HWMonitor `hook.<name>.{stage,status}` 的路径段）；
 *   - boot_arg `-` 表示无门控；否则 `[a-zA-Z0-9._-]` 1..31 B，仍按旧语义要求 argv == 1；
 *   - src      必须以 `/private/var/ngpu/` 开头（只从 Data 侧自己的目录取内容）；
 *   - target   `/` 开头，挂载点；
 *   - keeper   挂前必须已可见的路径（证明下层没被 union 吃掉）；
 *   - probe    挂后必须可见的路径（证明上层真的叠上来了）。
 *   所有路径都不许含 `..`；target < 224 B（scratch 里 path/data 间距），其余 < 160 B。
 *
 * 为什么每个字段都要校验：这个文件来自 Data 卷，而 Data 卷是用户可写的。白名单式校验（而不是
 * "长度够了就挂"）让一份被截断/被篡改的清单最多变成"少挂几条"，不会变成"挂到任意目录"。
 * 坏行只记 `bad_lines` 并跳过，不中断其余合法条目；魔数不对则整份拒收，由 SysHookMount.cpp
 * 回退到编译进 Profile 的内置硬表（安全优先：宁可少新 Hook，不可砖机）。
 *
 * 本头是 **header-only + static inline**，因此：
 *   - host 单测可以只 include 它就测全部解析分支；
 *   - 内核侧只有 SysHookMount.cpp 一个 TU 使用它，不产生重复状态、不引入任何外部符号；
 *   - 不依赖 libc（内核 `-nostdlibinc` 下没有 <string.h>），全部手写定长遍历。
 */
#ifndef SYSHOOK_MANIFEST_H
#define SYSHOOK_MANIFEST_H

#include "types.h"
#include "SysHook.h"

/* 错误码用**负 BSD errno 数值**（与 HWMonitor 的做法一致），避免为一个 errno 引入内核头。 */
#define SYSHOOK_EOK     0
#define SYSHOOK_ENOENT  (-2)  /* 文件不存在（回退内置表） */
#define SYSHOOK_EINVAL  (-22) /* 魔数/字段非法（回退内置表） */

/* 魔数行：必须是文件第一条非空行，且其后只允许空白。 */
#define SYSHOOK_MANIFEST_MAGIC "# SYSHOOK-MANIFEST v1"

/* 一条 Hook 的六个字段。全部是定长 .bss/静态数组（内置表则是 .data 里的 const），
 * 没有任何指针，因此可以被 memcpy/整块清零，也不会在 host 与内核之间产生生命周期问题。 */
typedef struct SysHookManifestEntry {
    CHAR8 name[SYSHOOK_MAX_NAME];     /* ≤ 31 B + NUL */
    CHAR8 boot_arg[SYSHOOK_MAX_NAME]; /* "-" 或 ≤ 31 B + NUL */
    CHAR8 src[SYSHOOK_MAX_PATH];      /* "/private/var/ngpu/..." ≤ 159 B + NUL */
    CHAR8 target[SYSHOOK_MAX_POINT];  /* ≤ 223 B + NUL */
    CHAR8 keeper[SYSHOOK_MAX_PATH];   /* ≤ 159 B + NUL */
    CHAR8 probe[SYSHOOK_MAX_PATH];    /* ≤ 159 B + NUL */
} SysHookManifestEntry;

/* 解析结果统计。`magic_ok` 与返回值分开，是为了让调用方区分"整份拒收"与"部分坏行"。 */
typedef struct SysHookManifestInfo {
    UINTN count;     /* 接受并写入 entries 的条目数 */
    UINTN bad_lines; /* 因字段/列数/容量非法而跳过的行数 */
    UINTN lines;     /* 扫过的非空非注释行数（诊断用） */
    BOOL magic_ok;   /* 第一条非空行是否就是魔数 */
} SysHookManifestInfo;

/* ---------------------------------------------------------------------------------------------
 * 小工具：不引入 libc 的定长字符串/格式化。全部 static inline，未使用时不产生代码。 */

static inline VOID SysHookZero(VOID *buffer, UINTN size)
{
    UINT8 *bytes = (UINT8 *)buffer;
    UINTN i;
    for (i = 0u; i < size; i++) {
        bytes[i] = 0u;
    }
}

static inline UINTN SysHookStrLen(const CHAR8 *text)
{
    UINTN len = 0u;
    if (text == (const CHAR8 *)0) {
        return 0u;
    }
    while (text[len] != (CHAR8)0) {
        len++;
    }
    return len;
}

static inline BOOL SysHookStrEq(const CHAR8 *left, const CHAR8 *right)
{
    UINTN i = 0u;
    if (left == (const CHAR8 *)0 || right == (const CHAR8 *)0) {
        return left == right;
    }
    while (left[i] != (CHAR8)0 && left[i] == right[i]) {
        i++;
    }
    return left[i] == right[i];
}

/* 前 n 字节比较（两个串都必须至少有 n 字节可读；调用方保证 n ≤ strlen(两者)）。 */
static inline BOOL SysHookStrNEqu(const CHAR8 *left, const CHAR8 *right, UINTN n)
{
    UINTN i;
    for (i = 0u; i < n; i++) {
        if (left[i] != right[i]) {
            return FALSE;
        }
    }
    return TRUE;
}

/* 把 [text, text+len) 拷进定长 dest 并补 NUL；放不下返回 FALSE 且不写（避免半截串）。 */
static inline BOOL SysHookStore(CHAR8 *dest, UINTN cap, const CHAR8 *text, UINTN len)
{
    UINTN i;
    if (dest == (CHAR8 *)0 || cap == 0u || len >= cap) {
        return FALSE;
    }
    for (i = 0u; i < len; i++) {
        dest[i] = text[i];
    }
    dest[len] = (CHAR8)0;
    return TRUE;
}

/* 追加一个字符；缓冲预留 1 B 给结尾 NUL，写满即停（返回 FALSE，但已写内容仍合法）。 */
static inline BOOL SysHookAppendChar(CHAR8 *buf, UINTN cap, UINTN *pos, CHAR8 value)
{
    if (buf == (CHAR8 *)0 || pos == (UINTN *)0 || cap == 0u || *pos + 1u >= cap) {
        return FALSE;
    }
    buf[*pos] = value;
    *pos += 1u;
    buf[*pos] = (CHAR8)0;
    return TRUE;
}

static inline BOOL SysHookAppendStr(CHAR8 *buf, UINTN cap, UINTN *pos, const CHAR8 *text)
{
    UINTN i = 0u;
    if (text == (const CHAR8 *)0) {
        return TRUE;
    }
    while (text[i] != (CHAR8)0) {
        if (!SysHookAppendChar(buf, cap, pos, text[i])) {
            return FALSE;
        }
        i++;
    }
    return TRUE;
}

/* 十进制，支持 INT32 全范围（含 INT32_MIN：先转无符号再取负，避免 UB）。 */
static inline BOOL SysHookAppendI32(CHAR8 *buf, UINTN cap, UINTN *pos, INT32 value)
{
    CHAR8 digits[12];
    UINTN count = 0u;
    UINT32 magnitude;
    BOOL negative = FALSE;

    if (value < 0) {
        negative = TRUE;
        magnitude = (UINT32)(-(INT64)value);
    } else {
        magnitude = (UINT32)value;
    }
    do {
        digits[count] = (CHAR8)('0' + (CHAR8)(magnitude % 10u));
        count++;
        magnitude /= 10u;
    } while (magnitude != 0u && count < sizeof(digits));

    if (negative && !SysHookAppendChar(buf, cap, pos, (CHAR8)'-')) {
        return FALSE;
    }
    while (count > 0u) {
        count--;
        if (!SysHookAppendChar(buf, cap, pos, digits[count])) {
            return FALSE;
        }
    }
    return TRUE;
}

static inline BOOL SysHookAppendU64(CHAR8 *buf, UINTN cap, UINTN *pos, UINT64 value)
{
    CHAR8 digits[21];
    UINTN count = 0u;

    do {
        digits[count] = (CHAR8)('0' + (CHAR8)(value % 10u));
        count++;
        value /= 10u;
    } while (value != 0u && count < sizeof(digits));

    while (count > 0u) {
        count--;
        if (!SysHookAppendChar(buf, cap, pos, digits[count])) {
            return FALSE;
        }
    }
    return TRUE;
}

/* ---------------------------------------------------------------------------------------------
 * 字段校验（白名单式）。 */

static inline BOOL SysHookNameChar(CHAR8 c)
{
    return ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
            c == '.' || c == '_' || c == '-');
}

static inline BOOL SysHookNoControl(const CHAR8 *text, UINTN len)
{
    UINTN i;
    for (i = 0u; i < len; i++) {
        const UINT8 byte = (UINT8)text[i];
        if (byte < 0x20u || byte == 0x7Fu) {
            return FALSE;
        }
    }
    return TRUE;
}

static inline BOOL SysHookHasDotDot(const CHAR8 *text, UINTN len)
{
    UINTN i;
    for (i = 0u; i + 1u < len; i++) {
        if (text[i] == '.' && text[i + 1u] == '.') {
            return TRUE;
        }
    }
    return FALSE;
}

/* name / boot_arg：仅 [a-z0-9._-]（boot_arg 额外允许大写，见 SysHookBootArgOk）。 */
static inline BOOL SysHookNameOk(const CHAR8 *text, UINTN len)
{
    UINTN i;
    if (len == 0u || len >= SYSHOOK_MAX_NAME) {
        return FALSE;
    }
    for (i = 0u; i < len; i++) {
        if (!SysHookNameChar(text[i])) {
            return FALSE;
        }
    }
    return TRUE;
}

/* boot arg 是内核 boot-arg 名字，沿用 XNU 常见的 [a-zA-Z0-9._-]。 */
static inline BOOL SysHookBootArgOk(const CHAR8 *text, UINTN len)
{
    UINTN i;
    if (len == 1u && text[0] == '-') {
        return TRUE;
    }
    if (len == 0u || len >= SYSHOOK_MAX_NAME) {
        return FALSE;
    }
    for (i = 0u; i < len; i++) {
        const CHAR8 c = text[i];
        const BOOL lower = (c >= 'a' && c <= 'z');
        const BOOL upper = (c >= 'A' && c <= 'Z');
        if (!lower && !upper && !(c >= '0' && c <= '9') && c != '.' && c != '_' && c != '-') {
            return FALSE;
        }
    }
    return TRUE;
}

/* 路径：长度上限按字段给（src/keeper/probe < 160，target < 224），绝对路径，
 * 无 `..`，无控制字符；src 额外强制 `/private/var/ngpu/` 前缀（只从 Data 自己的目录取内容）。 */
static inline BOOL SysHookPathOk(const CHAR8 *text, UINTN len, UINTN cap, BOOL ngpu_prefix)
{
    static const CHAR8 prefix[] = "/private/var/ngpu/";
    const UINTN prefix_len = sizeof(prefix) - 1u;

    if (len == 0u || len >= cap || !SysHookNoControl(text, len)) {
        return FALSE;
    }
    if (SysHookHasDotDot(text, len)) {
        return FALSE;
    }
    if (ngpu_prefix) {
        if (len <= prefix_len || !SysHookStrNEqu(text, prefix, prefix_len)) {
            return FALSE;
        }
        return TRUE;
    }
    return text[0] == '/';
}

/* ---------------------------------------------------------------------------------------------
 * 解析主入口。
 *
 * text/text_len 是 read_file 交回来的原始字节（可不带 NUL；带 NUL 也无害）。
 * entries/cap 由调用方提供（内核侧是 24 格的 .bss 表），本函数不分配、不持有任何状态。
 * 返回 SYSHOOK_EOK 表示魔数合法（此时 info->count 可能为 0）；SYSHOOK_EINVAL 表示整份拒收
 * （魔数不对），调用方应回退内置表。 */
static inline INT32 SysHookManifestParse(const CHAR8 *text, UINTN text_len,
                                         SysHookManifestEntry *entries, UINTN cap,
                                         SysHookManifestInfo *info)
{
    static const CHAR8 magic[] = SYSHOOK_MANIFEST_MAGIC;
    const UINTN magic_len = sizeof(magic) - 1u;
    UINTN pos = 0u;
    BOOL magic_pending = TRUE;

    if (info != (SysHookManifestInfo *)0) {
        SysHookZero(info, sizeof(*info));
    }
    if (text == (const CHAR8 *)0 || entries == (SysHookManifestEntry *)0 ||
        info == (SysHookManifestInfo *)0 || cap == 0u) {
        return SYSHOOK_EINVAL;
    }

    while (pos < text_len) {
        const UINTN line_start = pos;
        UINTN line_end;
        UINTN cursor;
        UINTN field_start;
        UINTN cols = 0u;
        const CHAR8 *col[6];
        UINTN col_len[6];
        BOOL blank = TRUE;
        UINTN i;
        BOOL fields_ok;

        while (pos < text_len && text[pos] != '\n') {
            pos++;
        }
        line_end = pos;
        if (pos < text_len) {
            pos++; /* 吃掉 '\n' */
        }
        /* CRLF：只剥行尾 '\r'；列内空白保持原样（严格 6 列）。 */
        while (line_end > line_start && text[line_end - 1u] == '\r') {
            line_end--;
        }
        for (i = line_start; i < line_end; i++) {
            if (text[i] != ' ' && text[i] != '\t') {
                blank = FALSE;
                break;
            }
        }
        if (blank) {
            continue; /* 空行/纯空白行 */
        }

        if (magic_pending) {
            /* 第一条非空行必须是魔数本身；`#` 注释不能挡在它前面。 */
            if (line_end - line_start < magic_len ||
                !SysHookStrNEqu(text + line_start, magic, magic_len)) {
                return SYSHOOK_EINVAL;
            }
            cursor = line_start + magic_len;
            while (cursor < line_end &&
                   (text[cursor] == ' ' || text[cursor] == '\t' || text[cursor] == '\r')) {
                cursor++;
            }
            if (cursor != line_end) {
                return SYSHOOK_EINVAL; /* "# SYSHOOK-MANIFEST v1x" 之类 */
            }
            magic_pending = FALSE;
            info->magic_ok = TRUE;
            continue;
        }

        if (text[line_start] == '#') {
            continue; /* 注释行 */
        }

        /* 按 TAB 切列；只要不是正好 6 列就整行跳过。 */
        field_start = line_start;
        for (cursor = line_start; cursor <= line_end; cursor++) {
            if (cursor == line_end || text[cursor] == '\t') {
                if (cols < 6u) {
                    col[cols] = text + field_start;
                    col_len[cols] = cursor - field_start;
                }
                cols++;
                field_start = cursor + 1u;
            }
        }
        info->lines++;
        if (cols != 6u) {
            info->bad_lines++;
            continue;
        }

        fields_ok = SysHookNameOk(col[0], col_len[0]) &&
                    SysHookBootArgOk(col[1], col_len[1]) &&
                    SysHookPathOk(col[2], col_len[2], SYSHOOK_MAX_PATH, TRUE) &&
                    SysHookPathOk(col[3], col_len[3], SYSHOOK_MAX_POINT, FALSE) &&
                    SysHookPathOk(col[4], col_len[4], SYSHOOK_MAX_PATH, FALSE) &&
                    SysHookPathOk(col[5], col_len[5], SYSHOOK_MAX_PATH, FALSE);
        if (!fields_ok) {
            info->bad_lines++;
            continue;
        }
        if (info->count >= cap) {
            info->bad_lines++; /* 超过 SYSHOOK_MAX_MOUNTS：多余条目拒收，不覆盖前面的 */
            continue;
        }

        {
            SysHookManifestEntry *entry = &entries[info->count];
            SysHookZero(entry, sizeof(*entry));
            (VOID)SysHookStore(entry->name, sizeof(entry->name), col[0], col_len[0]);
            (VOID)SysHookStore(entry->boot_arg, sizeof(entry->boot_arg), col[1], col_len[1]);
            (VOID)SysHookStore(entry->src, sizeof(entry->src), col[2], col_len[2]);
            (VOID)SysHookStore(entry->target, sizeof(entry->target), col[3], col_len[3]);
            (VOID)SysHookStore(entry->keeper, sizeof(entry->keeper), col[4], col_len[4]);
            (VOID)SysHookStore(entry->probe, sizeof(entry->probe), col[5], col_len[5]);
            info->count++;
        }
    }

    if (magic_pending) {
        return SYSHOOK_EINVAL; /* 空文件/只有空行：没有魔数 */
    }
    return SYSHOOK_EOK;
}

/* 把一行文本按逗号切成若干 token，精确匹配 name（syshook-skip= 用）。
 * 允许 token 两侧空格（人写的 boot-arg 常带空格），空 token 忽略。 */
static inline BOOL SysHookListContains(const CHAR8 *list, UINTN list_len, const CHAR8 *name)
{
    const UINTN name_len = SysHookStrLen(name);
    UINTN pos = 0u;

    if (list == (const CHAR8 *)0 || name_len == 0u) {
        return FALSE;
    }
    while (pos < list_len) {
        UINTN start = pos;
        UINTN end;
        while (pos < list_len && list[pos] != ',') {
            pos++;
        }
        end = pos;
        if (pos < list_len) {
            pos++; /* 跳过 ',' */
        }
        while (start < end && (list[start] == ' ' || list[start] == '\t')) {
            start++;
        }
        while (end > start && (list[end - 1u] == ' ' || list[end - 1u] == '\t')) {
            end--;
        }
        if (end - start == name_len && SysHookStrNEqu(list + start, name, name_len)) {
            return TRUE;
        }
    }
    return FALSE;
}

#endif /* SYSHOOK_MANIFEST_H */

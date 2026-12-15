/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* dagu-diagd 的纯 C 内核：HTTP 请求解析、JSON 拼接、TSV/klog 转换、文件名校验。
 *
 * 这一层刻意不带任何 Apple 私有依赖（只用 libc），所以 macOS host 可以直接编译并跑单测
 * （tests/test_diagd_host.c）；dagu_diagd.mm 只负责 socket / sysctl / Foundation 胶水。
 *
 * 全部接口都有界：输入长度显式给出，输出缓冲区显式给出容量，溢出只置 diagd_sb.overflow，
 * 不会越界、不会分配内存。
 */
#ifndef DIAGD_CORE_H
#define DIAGD_CORE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define DIAGD_MAX_HEADERS 8192u  /* 单次请求头上限（含请求行） */
#define DIAGD_MAX_BODY    2048u  /* POST /api/node|/api/mask 的 body 上限（JSON） */
#define DIAGD_MAX_METHOD  8u
#define DIAGD_MAX_PATH    1024u
#define DIAGD_MAX_QUERY   1024u

#define DIAGD_VERSION  "1.0"
#define DIAGD_PLATFORM "dagu-ipados"

/* 解析出来的请求行。method/path/query 都是 NUL 结尾、已 URL decode 的文本。 */
typedef struct diagd_request {
    char method[DIAGD_MAX_METHOD];
    char path[DIAGD_MAX_PATH];
    char query[DIAGD_MAX_QUERY];
} diagd_request;

/* 有界字符串拼接器：cap 含结尾 NUL；任何一次追加放不下就只置 overflow 并停止写。 */
typedef struct diagd_sb {
    char *buf;
    size_t cap;
    size_t len;      /* 已写长度（不含 NUL） */
    int overflow;    /* 非 0 表示本次拼接被截断 */
} diagd_sb;

/* ------------------------------------------------------------------ 请求解析 */
/* 返回请求头结束（正文起点）的偏移；-1 = 头还没收全。 */
int diagd_headers_end(const char *buf, size_t len);

/* 返回 0 成功；-1 报文不完整/格式错；-2 超过 DIAGD_MAX_HEADERS；-3 非 HTTP/1.x。 */
int diagd_parse_request(const char *buf, size_t len, diagd_request *out);

/* URL decode（`+` -> 空格，`%XX`）。返回写入字节数，失败（非法转义/放不下）-1。 */
int diagd_url_decode(const char *src, size_t len, char *dst, size_t cap);

/* 取 query 中 key 的值（URL decode 后）。1=找到，0=没有，-1=值非法或放不下。 */
int diagd_query_get(const char *query, const char *key, char *dst, size_t cap);

/* ------------------------------------------------------------------ JSON */
void diagd_sb_init(diagd_sb *sb, char *buf, size_t cap);
void diagd_sb_addc(diagd_sb *sb, char c);
void diagd_sb_putmem(diagd_sb *sb, const char *src, size_t len);
void diagd_sb_puts(diagd_sb *sb, const char *src);
void diagd_sb_u64(diagd_sb *sb, uint64_t value);
/* JSON 字符串正文（不含两侧引号）：" \ 与全部 <0x20 控制字符都转义。 */
void diagd_sb_escaped(diagd_sb *sb, const char *src, size_t len);
/* 只在 diagd_is_number() 为真时调用：按 JSON 数字语法落字（前导 0 归一化）。 */
void diagd_sb_number(diagd_sb *sb, const char *src, size_t len);

/* `{"ok":false,"error":"<esc>",<tail>}`；tail 形如 `"nodes":[],"map":{}`。 */
size_t diagd_error_json(const char *message, const char *tail, char *out, size_t cap);

/* `{"ok":false,"errno":<n>,"error":"<esc>"}`：写节点/掩码被内核拒绝时的统一形状。 */
size_t diagd_errno_json(int error_number, const char *message, char *out, size_t cap);

/* `{"ok":true,"path":"…","value":"…"}`：写节点成功的回执。 */
size_t diagd_write_ok_json(const char *path, const char *value, char *out, size_t cap);

/* ------------------------------------------------------------------ 请求头 / JSON body */
/* 在请求头块里找 `name: value`（名字大小写不敏感，值去前导空白）。1=找到，0=没有，-1=放不下。 */
int diagd_header_get(const char *buf, size_t len, const char *name, char *dst, size_t cap);

/* 从 JSON body 里取 key 的字符串值（含 `\\` `\"` `\/` `\b` `\f` `\n` `\r` `\t` `\uXXXX` 反转义）。
 * allow_bare 时也接受裸的 `数字` / `true` / `false` / `null` 记号。
 * 1=取到，0=没有这个 key，-1=语法错/转义错/含控制字符/放不下。 */
int diagd_json_get(const char *json, size_t len, const char *key, int allow_bare, char *dst,
                   size_t cap);
/* 取 key 的非负整数值（只认裸十进制数字；越界或带引号返回 -1）。1=取到，0=没有，-1=错。 */
int diagd_json_get_uint(const char *json, size_t len, const char *key, uint64_t *out);

/* 写节点的字段是否可直接拼进内核的 "<path> <value>"：非空、无空白/控制字符、≤48 字节。 */
int diagd_write_field_ok(const char *text);

/* ------------------------------------------------------------------ 数值 */
/* 纯十进制整数/小数（可带一个前导 `-`）返回 1；`0x10` / `1e9` / `.5` / 空串都返回 0。 */
int diagd_is_number(const char *src, size_t len);
/* 十进制 u64（整串必须被消费）。1=成功。 */
int diagd_parse_u64(const char *src, size_t len, uint64_t *out);

/* ------------------------------------------------------------------ 内核出口转换 */
/* `path\tgroup\tunit\tvalue\n`（值按 DaguMonText.h 的 `\\`/`\t`/`\n`/`\r` 转义）
 * -> {"ok":true,"ts":…,"platform":"dagu-ipados","nodes":[…],"map":{…}}。返回写出长度。 */
size_t diagd_nodes_json(const char *tsv, size_t len, uint64_t ts, char *out, size_t cap);

/* `next=<u64> lost=<u64> len=<u64> source=<name>\n` + 正文
 * -> {"ok":true,"source":…,"next":…,"lost":…,"len":…,"text":…}。 */
size_t diagd_log_json(const char *blob, size_t len, char *out, size_t cap);

/* `path\tgroup\tunit\tkind\tperms\tlevel\tenabled\n`（v2.1；老 4 列 path/group/unit/kind 也认）
 * -> {"ok":true,"nodes":[{"path":…,"group":…,"unit":…,"kind":…,"perms":…,"level":n,"enabled":bool}]}。 */
size_t diagd_list_json(const char *tsv, size_t len, char *out, size_t cap);

/* 每行 `group=0x<hex>\n`（内核还会给一行 `*=0x<hex>` 的默认掩码）
 * -> {"ok":true,"masks":{"cpu":1,…}}。 */
size_t diagd_masks_json(const char *text, size_t len, char *out, size_t cap);

/* ------------------------------------------------------------------ 崩溃报告文件名 */
/* 只接受常规文件名：非空、无 `/`、无 `..`、无控制字符、非 `.` 开头，
 * 且以 `.ips` 或 `.ips.synced` 结尾。1=安全。 */
int diagd_safe_ips_name(const char *name);

#ifdef __cplusplus
}  /* extern "C" */
#endif

#endif /* DIAGD_CORE_H */

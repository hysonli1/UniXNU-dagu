/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* diagd_core 的实现。纯 libc，无 Apple 私有头，host/设备同一份代码。
 *
 * 类型说明：本文件是**用户态**守护进程的内核层（不是内核档案），要和 host 单测、libc、
 * Foundation 同链，因此用 C 标准宽度类型而不是 package/core/Common/types.h 的 XNU 类型。
 */
#include "diagd_core.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* ================================================================ 有界拼接 */
void diagd_sb_init(diagd_sb *sb, char *buf, size_t cap)
{
    if (sb == NULL) return;
    sb->buf = buf;
    sb->cap = cap;
    sb->len = 0;
    sb->overflow = 0;
    if (buf != NULL && cap > 0) buf[0] = '\0';
}

void diagd_sb_addc(diagd_sb *sb, char c)
{
    if (sb == NULL || sb->buf == NULL) return;
    if (sb->cap < 2u || sb->len + 2u > sb->cap) { /* 需要 c 与结尾 NUL 两个字节 */
        sb->overflow = 1;
        return;
    }
    sb->buf[sb->len++] = c;
    sb->buf[sb->len] = '\0';
}

void diagd_sb_putmem(diagd_sb *sb, const char *src, size_t len)
{
    size_t i;
    if (sb == NULL || src == NULL) return;
    for (i = 0; i < len; ++i) {
        if (sb->overflow) return;
        diagd_sb_addc(sb, src[i]);
    }
}

void diagd_sb_puts(diagd_sb *sb, const char *src)
{
    if (src == NULL) return;
    diagd_sb_putmem(sb, src, strlen(src));
}

void diagd_sb_u64(diagd_sb *sb, uint64_t value)
{
    char tmp[21];
    size_t n = 0;

    if (value == 0u) {
        tmp[n++] = '0';
    } else {
        while (value != 0u && n < sizeof(tmp)) {
            tmp[n++] = (char)('0' + (int)(value % 10u));
            value /= 10u;
        }
    }
    while (n > 0u) diagd_sb_addc(sb, tmp[--n]);
}

void diagd_sb_escaped(diagd_sb *sb, const char *src, size_t len)
{
    static const char kHex[] = "0123456789abcdef";
    size_t i;

    if (src == NULL) return;
    for (i = 0; i < len; ++i) {
        const unsigned char c = (unsigned char)src[i];
        switch (c) {
        case '"':  diagd_sb_puts(sb, "\\\""); break;
        case '\\': diagd_sb_puts(sb, "\\\\"); break;
        case '\b': diagd_sb_puts(sb, "\\b"); break;
        case '\f': diagd_sb_puts(sb, "\\f"); break;
        case '\n': diagd_sb_puts(sb, "\\n"); break;
        case '\r': diagd_sb_puts(sb, "\\r"); break;
        case '\t': diagd_sb_puts(sb, "\\t"); break;
        default:
            if (c < 0x20u) {
                diagd_sb_puts(sb, "\\u00");
                diagd_sb_addc(sb, kHex[(c >> 4) & 0x0fu]);
                diagd_sb_addc(sb, kHex[c & 0x0fu]);
            } else {
                diagd_sb_addc(sb, (char)c);
            }
            break;
        }
    }
}

void diagd_sb_number(diagd_sb *sb, const char *src, size_t len)
{
    size_t i = 0, first;

    if (src == NULL || len == 0u) {
        diagd_sb_addc(sb, '0');
        return;
    }
    if (src[0] == '-') {
        diagd_sb_addc(sb, '-');
        i = 1;
    }
    first = i;
    while (i < len && src[i] >= '0' && src[i] <= '9') ++i;
    /* 前导 0 归一化：JSON 不允许 `007`，但语义就是 7。 */
    while (first + 1u < i && src[first] == '0') ++first;
    if (first < i) {
        diagd_sb_putmem(sb, src + first, i - first);
    } else {
        diagd_sb_addc(sb, '0');
    }
    if (i < len && src[i] == '.') {
        diagd_sb_addc(sb, '.');
        diagd_sb_putmem(sb, src + i + 1u, len - i - 1u);
    }
}

size_t diagd_error_json(const char *message, const char *tail, char *out, size_t cap)
{
    diagd_sb sb;

    diagd_sb_init(&sb, out, cap);
    diagd_sb_puts(&sb, "{\"ok\":false,\"error\":\"");
    diagd_sb_escaped(&sb, message != NULL ? message : "", message != NULL ? strlen(message) : 0u);
    diagd_sb_addc(&sb, '"');
    if (tail != NULL) {
        diagd_sb_addc(&sb, ',');
        diagd_sb_puts(&sb, tail);
    }
    diagd_sb_addc(&sb, '}');
    return sb.len;
}

size_t diagd_errno_json(int error_number, const char *message, char *out, size_t cap)
{
    diagd_sb sb;

    diagd_sb_init(&sb, out, cap);
    diagd_sb_puts(&sb, "{\"ok\":false,\"errno\":");
    diagd_sb_u64(&sb, error_number > 0 ? (uint64_t)error_number : 0u);
    diagd_sb_puts(&sb, ",\"error\":\"");
    diagd_sb_escaped(&sb, message != NULL ? message : "", message != NULL ? strlen(message) : 0u);
    diagd_sb_puts(&sb, "\"}");
    return sb.len;
}

size_t diagd_write_ok_json(const char *path, const char *value, char *out, size_t cap)
{
    diagd_sb sb;

    diagd_sb_init(&sb, out, cap);
    diagd_sb_puts(&sb, "{\"ok\":true,\"path\":");
    if (path != NULL) {
        diagd_sb_addc(&sb, '"');
        diagd_sb_escaped(&sb, path, strlen(path));
        diagd_sb_addc(&sb, '"');
    } else {
        diagd_sb_puts(&sb, "\"\"");
    }
    diagd_sb_puts(&sb, ",\"value\":");
    if (value != NULL) {
        diagd_sb_addc(&sb, '"');
        diagd_sb_escaped(&sb, value, strlen(value));
        diagd_sb_addc(&sb, '"');
    } else {
        diagd_sb_puts(&sb, "\"\"");
    }
    diagd_sb_addc(&sb, '}');
    return sb.len;
}

/* ================================================================ 请求头 / JSON body */
static int hex_digit(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

int diagd_header_get(const char *buf, size_t len, const char *name, char *dst, size_t cap)
{
    const size_t name_len = name != NULL ? strlen(name) : 0u;
    size_t pos;
    int end;

    if (dst == NULL || cap == 0u || name_len == 0u) return -1;
    dst[0] = '\0';
    if (buf == NULL) return -1;
    end = diagd_headers_end(buf, len);
    if (end < 0) return -1;

    pos = 0;                                     /* 跳过请求行 */
    while (pos < (size_t)end && buf[pos] != '\n') ++pos;
    ++pos;
    while (pos < (size_t)end) {
        size_t line_end = pos, content_end, colon, i, value_at, value_len;
        int same = 1;

        while (line_end < (size_t)end && buf[line_end] != '\n') ++line_end;
        content_end = line_end;
        if (content_end > pos && buf[content_end - 1u] == '\r') --content_end;
        if (content_end == pos) break;            /* 空行 = 头结束 */
        colon = pos;
        while (colon < content_end && buf[colon] != ':') ++colon;
        if (colon < content_end && colon - pos == name_len) {
            for (i = 0; i < name_len; ++i) {
                char a = buf[pos + i], b = name[i];
                if (a >= 'A' && a <= 'Z') a = (char)(a + 32);
                if (b >= 'A' && b <= 'Z') b = (char)(b + 32);
                if (a != b) {
                    same = 0;
                    break;
                }
            }
            if (same) {
                value_at = colon + 1u;
                while (value_at < content_end && (buf[value_at] == ' ' || buf[value_at] == '\t')) {
                    ++value_at;
                }
                value_len = content_end - value_at;
                while (value_len > 0u && (buf[value_at + value_len - 1u] == ' ' ||
                                          buf[value_at + value_len - 1u] == '\t')) {
                    --value_len;
                }
                if (value_len + 1u > cap) return -1;
                memcpy(dst, buf + value_at, value_len);
                dst[value_len] = '\0';
                return 1;
            }
        }
        pos = line_end + 1u;
    }
    return 0;
}

/* 扫到 key 后面的值起点：跳过所有完整字符串，所以只在"键"位置命中，值里的同名文本不会。 */
static const char *json_find_value(const char *json, const char *end, const char *key)
{
    const size_t key_len = strlen(key);
    const char *p = json;

    while (p < end) {
        const char *start, *close, *value;
        if (*p != '"') {
            ++p;
            continue;
        }
        start = p + 1;
        close = start;
        while (close < end) {
            if (*close == '\\' && close + 1 < end) {
                close += 2;
                continue;
            }
            if (*close == '"') break;
            ++close;
        }
        if (close >= end) return NULL;            /* 字符串没闭合 */
        if ((size_t)(close - start) == key_len && memcmp(start, key, key_len) == 0) {
            value = close + 1;
            while (value < end && (*value == ' ' || *value == '\t' || *value == '\n' ||
                                   *value == '\r')) {
                ++value;
            }
            if (value < end && *value == ':') {
                ++value;
                while (value < end && (*value == ' ' || *value == '\t' || *value == '\n' ||
                                       *value == '\r')) {
                    ++value;
                }
                return value;
            }
        }
        p = close + 1;
    }
    return NULL;
}

/* 反转义一个 JSON 字符串到 dst；成功 1 并写回 after，失败 -1。 */
static int json_decode_string(const char *p, const char *end, char *dst, size_t cap,
                              const char **after)
{
    size_t j = 0;

    if (p >= end || *p != '"') return -1;
    ++p;
    while (p < end) {
        unsigned char c = (unsigned char)*p;
        if (c == '"') {
            if (j + 1u > cap) return -1;
            dst[j] = '\0';
            if (after != NULL) *after = p + 1;
            return 1;
        }
        if (c < 0x20u) return -1;                 /* 裸控制字符不是合法 JSON */
        if (c == '\\') {
            char escape;
            if (p + 1 >= end) return -1;
            escape = p[1];
            p += 2;
            switch (escape) {
            case '"':  c = '"'; break;
            case '\\': c = '\\'; break;
            case '/':  c = '/'; break;
            case 'b':  c = '\b'; break;
            case 'f':  c = '\f'; break;
            case 'n':  c = '\n'; break;
            case 'r':  c = '\r'; break;
            case 't':  c = '\t'; break;
            case 'u': {
                unsigned code = 0;
                int k;
                if (end - p < 4) return -1;
                for (k = 0; k < 4; ++k) {
                    const int hv = hex_digit(p[k]);
                    if (hv < 0) return -1;
                    code = (code << 4) | (unsigned)hv;
                }
                p += 4;
                if (code >= 0xD800u && code <= 0xDFFFu) return -1;   /* 代理对不支持 */
                if (code < 0x80u) {
                    c = (unsigned char)code;
                    break;
                }
                if (code < 0x800u) {
                    if (j + 3u > cap) return -1;
                    dst[j++] = (char)(0xC0u | (code >> 6));
                    dst[j++] = (char)(0x80u | (code & 0x3Fu));
                } else {
                    if (j + 4u > cap) return -1;
                    dst[j++] = (char)(0xE0u | (code >> 12));
                    dst[j++] = (char)(0x80u | ((code >> 6) & 0x3Fu));
                    dst[j++] = (char)(0x80u | (code & 0x3Fu));
                }
                continue;
            }
            default:
                return -1;
            }
        } else {
            ++p;
        }
        /* 解出来的控制字符一律拒绝：它们会把第二个 token 偷渡进 "<path> <value>"。 */
        if (c < 0x20u) return -1;
        if (j + 1u >= cap) return -1;
        dst[j++] = (char)c;
    }
    return -1;                                     /* 没有闭合引号 */
}

int diagd_json_get(const char *json, size_t len, const char *key, int allow_bare, char *dst,
                   size_t cap)
{
    const char *end, *value;

    if (json == NULL || key == NULL || dst == NULL || cap == 0u) return -1;
    dst[0] = '\0';
    end = json + len;
    value = json_find_value(json, end, key);
    if (value == NULL) return 0;
    if (*value == '"') return json_decode_string(value, end, dst, cap, NULL);
    if (!allow_bare) return -1;
    {
        const char *stop = value;
        size_t n;
        while (stop < end && *stop != ',' && *stop != '}' && *stop != ']' &&
               *stop != ' ' && *stop != '\t' && *stop != '\n' && *stop != '\r') {
            ++stop;
        }
        n = (size_t)(stop - value);
        if (n == 0u || n + 1u > cap) return -1;
        /* 只接受数字/true/false/null，别把任意裸文本塞进内核参数。 */
        for (size_t i = 0; i < n; ++i) {
            const char c = value[i];
            const int numeric = (c >= '0' && c <= '9') || c == '-' || c == '.';
            const int word = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
            if (!numeric && !word) return -1;
        }
        memcpy(dst, value, n);
        dst[n] = '\0';
        return 1;
    }
}

int diagd_json_get_uint(const char *json, size_t len, const char *key, uint64_t *out)
{
    const char *end, *value, *stop;
    char text[24];
    size_t n;

    if (json == NULL || key == NULL || out == NULL) return -1;
    end = json + len;
    value = json_find_value(json, end, key);
    if (value == NULL) return 0;
    if (*value == '"') return -1;                  /* mask 必须是 JSON 数字 */
    stop = value;
    while (stop < end && *stop >= '0' && *stop <= '9') ++stop;
    n = (size_t)(stop - value);
    if (n == 0u || n >= sizeof(text)) return -1;
    memcpy(text, value, n);
    text[n] = '\0';
    if (!diagd_parse_u64(text, n, out)) return -1;
    return 1;
}

int diagd_write_field_ok(const char *text)
{
    size_t i;

    if (text == NULL) return 0;
    for (i = 0; text[i] != '\0'; ++i) {
        const unsigned char c = (unsigned char)text[i];
        if (c < 0x21u || c == 0x7fu) return 0;     /* 空白/控制字符 */
        if (i >= 48u) return 0;                    /* 内核参数只有 64 字节 */
    }
    return i != 0u;
}

/* ================================================================ 数值 */
int diagd_is_number(const char *src, size_t len)
{
    size_t i = 0, digits = 0;

    if (src == NULL || len == 0u) return 0;
    if (src[0] == '-') i = 1;
    while (i < len && src[i] >= '0' && src[i] <= '9') {
        ++i;
        ++digits;
    }
    if (digits == 0u) return 0;
    if (i < len && src[i] == '.') {
        size_t frac = 0;
        ++i;
        while (i < len && src[i] >= '0' && src[i] <= '9') {
            ++i;
            ++frac;
        }
        if (frac == 0u) return 0;
    }
    return i == len;
}

int diagd_parse_u64(const char *src, size_t len, uint64_t *out)
{
    uint64_t value = 0;
    size_t i;

    if (src == NULL || len == 0u || out == NULL) return 0;
    for (i = 0; i < len; ++i) {
        uint64_t digit;
        if (src[i] < '0' || src[i] > '9') return 0;
        digit = (uint64_t)(src[i] - '0');
        if (value > (UINT64_MAX - digit) / 10u) return 0;
        value = value * 10u + digit;
    }
    *out = value;
    return 1;
}

/* ================================================================ URL */
int diagd_url_decode(const char *src, size_t len, char *dst, size_t cap)
{
    size_t i, j = 0;

    if (src == NULL || dst == NULL || cap == 0u) return -1;
    for (i = 0; i < len; ++i) {
        char c = src[i];
        if (c == '+') {
            c = ' ';
        } else if (c == '%') {
            int hi, lo;
            if (i + 2u >= len) return -1;
            hi = hex_digit(src[i + 1u]);
            lo = hex_digit(src[i + 2u]);
            if (hi < 0 || lo < 0) return -1;
            c = (char)((hi << 4) | lo);
            if (c == '\0') return -1;   /* 编码出的 NUL 会截断参数 */
            i += 2u;
        }
        if (j + 1u >= cap) return -1;
        dst[j++] = c;
    }
    dst[j] = '\0';
    return (int)j;
}

int diagd_query_get(const char *query, const char *key, char *dst, size_t cap)
{
    size_t pos = 0, key_len;

    if (dst == NULL || cap == 0u) return -1;
    dst[0] = '\0';
    if (query == NULL || key == NULL) return 0;
    key_len = strlen(key);
    while (query[pos] != '\0') {
        size_t start = pos, end;
        int eq = -1;

        for (end = start; query[end] != '\0' && query[end] != '&'; ++end) {
            if (query[end] == '=' && eq < 0) eq = (int)(end - start);
        }
        if ((size_t)(end - start) >= key_len && memcmp(query + start, key, key_len) == 0 &&
            (eq == (int)key_len || (eq < 0 && (size_t)(end - start) == key_len))) {
            const char *value = (eq >= 0) ? query + start + (size_t)eq + 1u : query + end;
            const size_t value_len = (size_t)(query + end - value);
            return diagd_url_decode(value, value_len, dst, cap) < 0 ? -1 : 1;
        }
        pos = (query[end] == '&') ? end + 1u : end;
    }
    return 0;
}

/* ================================================================ 请求解析 */
int diagd_headers_end(const char *buf, size_t len)
{
    size_t i;

    if (buf == NULL) return -1;
    for (i = 0; i + 1u < len; ++i) {
        if (buf[i] == '\n' && buf[i + 1u] == '\n') return (int)(i + 2u);
        if (i + 3u < len && buf[i] == '\r' && buf[i + 1u] == '\n' &&
            buf[i + 2u] == '\r' && buf[i + 3u] == '\n') {
            return (int)(i + 4u);
        }
    }
    return -1;
}

int diagd_parse_request(const char *buf, size_t len, diagd_request *out)
{
    size_t i = 0, method_len, target_len, pos;
    const char *target;
    int header_end;

    if (buf == NULL || out == NULL) return -1;
    out->method[0] = '\0';
    out->path[0] = '\0';
    out->query[0] = '\0';

    header_end = diagd_headers_end(buf, len);
    if (header_end < 0) {
        /* 还没收全：超限才算大，否则让调用方继续读。 */
        return (len > DIAGD_MAX_HEADERS) ? -2 : -1;
    }
    if ((size_t)header_end > DIAGD_MAX_HEADERS) return -2;

    while (i < (size_t)header_end && (buf[i] == '\r' || buf[i] == '\n')) ++i; /* 容忍前导空行 */
    method_len = 0;
    while (i < (size_t)header_end && buf[i] != ' ' && buf[i] != '\t' &&
           buf[i] != '\r' && buf[i] != '\n') {
        if (method_len + 1u >= DIAGD_MAX_METHOD) return -1;
        out->method[method_len++] = buf[i++];
    }
    out->method[method_len] = '\0';
    if (method_len == 0u) return -1;
    while (i < (size_t)header_end && (buf[i] == ' ' || buf[i] == '\t')) ++i;

    target = buf + i;
    target_len = 0;
    while (i < (size_t)header_end && buf[i] != ' ' && buf[i] != '\t' &&
           buf[i] != '\r' && buf[i] != '\n') {
        ++i;
        ++target_len;
    }
    if (target_len == 0u) return -1;
    while (i < (size_t)header_end && (buf[i] == ' ' || buf[i] == '\t')) ++i;

    /* 只认 HTTP/1.x：写死的版本号让错端口的试探一眼可见，而不是被当成合法请求。 */
    if ((size_t)header_end - i < 7u || memcmp(buf + i, "HTTP/1.", 7) != 0) return -3;

    /* 目标拆成 path / query，各自 URL decode。 */
    pos = 0;
    while (pos < target_len && target[pos] != '?') ++pos;
    if (diagd_url_decode(target, pos, out->path, sizeof(out->path)) < 0) return -1;
    if (pos < target_len) {
        if (diagd_url_decode(target + pos + 1u, target_len - pos - 1u,
                             out->query, sizeof(out->query)) < 0) {
            return -1;
        }
    }
    if (out->path[0] != '/') return -1;
    return 0;
}

/* ================================================================ TSV */
typedef struct diagd_cursor {
    const char *p;
    const char *end;
} diagd_cursor;

typedef struct diagd_row {
    char path[512];
    char group[128];
    char unit[128];
    char value[1024];
    int numeric;
} diagd_row;

/* 逐行取字段（'\t' 分隔，'\n' 结束）；返回字段数，0 表示取完。 */
static int row_fields(diagd_cursor *cur, const char **fields, size_t *lens, int max)
{
    const char *start;
    int n = 0;

    while (cur->p < cur->end && (*cur->p == '\n' || *cur->p == '\r')) ++cur->p;
    if (cur->p >= cur->end) return 0;

    start = cur->p;
    while (cur->p < cur->end) {
        const char c = *cur->p;
        if (c == '\t') {
            if (n < max) {
                fields[n] = start;
                lens[n] = (size_t)(cur->p - start);
                ++n;
            }
            ++cur->p;
            start = cur->p;
            continue;
        }
        if (c == '\n') {
            const char *stop = cur->p;
            if (stop > start && stop[-1] == '\r') --stop;
            if (n < max) {
                fields[n] = start;
                lens[n] = (size_t)(stop - start);
                ++n;
            }
            ++cur->p;
            return n;
        }
        ++cur->p;
    }
    if (n < max) { /* 末行没有 '\n' */
        fields[n] = start;
        lens[n] = (size_t)(cur->p - start);
        ++n;
    }
    return n;
}

/* 反转义 `\\` `\t` `\n` `\r`；未知转义原样保留。返回长度，截断/放不下 -1。 */
static int unescape_field(const char *src, size_t len, char *dst, size_t cap)
{
    size_t i, j = 0;

    if (dst == NULL || cap == 0u) return -1;
    for (i = 0; i < len; ++i) {
        char c = src[i];
        if (c == '\\' && i + 1u < len) {
            const char e = src[++i];
            switch (e) {
            case '\\': c = '\\'; break;
            case 't':  c = '\t'; break;
            case 'n':  c = '\n'; break;
            case 'r':  c = '\r'; break;
            default:
                if (j + 2u > cap) return -1;
                dst[j++] = '\\';
                c = e;
                break;
            }
        }
        if (j + 1u >= cap) return -1;  /* 留一个位置给 NUL */
        dst[j++] = c;
    }
    dst[j] = '\0';
    return (int)j;
}

/* 取一条合法节点行；坏行（path 空/超长）只丢自己，不断流。0=取完。 */
static int row_next(diagd_cursor *cur, diagd_row *row)
{
    while (1) {
        const char *fields[4] = { NULL, NULL, NULL, NULL };
        size_t lens[4] = { 0u, 0u, 0u, 0u };
        const int n = row_fields(cur, fields, lens, 4);

        if (n <= 0) return 0;
        row->path[0] = '\0';
        row->group[0] = '\0';
        row->unit[0] = '\0';
        row->value[0] = '\0';
        row->numeric = 0;
        if (unescape_field(fields[0], lens[0], row->path, sizeof(row->path)) < 0) continue;
        if (row->path[0] == '\0') continue;
        if (n > 1) (void)unescape_field(fields[1], lens[1], row->group, sizeof(row->group));
        if (n > 2) (void)unescape_field(fields[2], lens[2], row->unit, sizeof(row->unit));
        if (n > 3 && unescape_field(fields[3], lens[3], row->value, sizeof(row->value)) >= 0) {
            row->numeric = diagd_is_number(row->value, strlen(row->value));
        }
        return 1;
    }
}

static void put_quoted(diagd_sb *sb, const char *text)
{
    diagd_sb_addc(sb, '"');
    diagd_sb_escaped(sb, text, strlen(text));
    diagd_sb_addc(sb, '"');
}

size_t diagd_nodes_json(const char *tsv, size_t len, uint64_t ts, char *out, size_t cap)
{
    diagd_sb sb;
    diagd_cursor cur;
    diagd_row row;
    int first = 1;

    diagd_sb_init(&sb, out, cap);
    if (tsv == NULL) {
        tsv = "";
        len = 0;
    }

    diagd_sb_puts(&sb, "{\"ok\":true,\"ts\":");
    diagd_sb_u64(&sb, ts);
    diagd_sb_puts(&sb, ",\"platform\":\"" DIAGD_PLATFORM "\",\"nodes\":[");

    cur.p = tsv;
    cur.end = tsv + len;
    while (row_next(&cur, &row)) {
        if (!first) diagd_sb_addc(&sb, ',');
        first = 0;
        diagd_sb_puts(&sb, "{\"path\":");
        put_quoted(&sb, row.path);
        diagd_sb_puts(&sb, ",\"group\":");
        put_quoted(&sb, row.group);
        diagd_sb_puts(&sb, ",\"unit\":");
        put_quoted(&sb, row.unit);
        diagd_sb_puts(&sb, ",\"value\":");
        put_quoted(&sb, row.value);
        if (row.numeric) {
            diagd_sb_puts(&sb, ",\"num\":");
            diagd_sb_number(&sb, row.value, strlen(row.value));
        }
        diagd_sb_addc(&sb, '}');
    }

    diagd_sb_puts(&sb, "],\"map\":{");
    cur.p = tsv;
    cur.end = tsv + len;
    first = 1;
    while (row_next(&cur, &row)) {
        if (!first) diagd_sb_addc(&sb, ',');
        first = 0;
        put_quoted(&sb, row.path);
        diagd_sb_addc(&sb, ':');
        if (row.numeric) {
            diagd_sb_number(&sb, row.value, strlen(row.value));
        } else {
            put_quoted(&sb, row.value);
        }
    }
    diagd_sb_puts(&sb, "}}");
    return sb.len;
}

typedef struct diagd_listrow {
    char path[512];
    char group[128];
    char unit[128];
    char kind[24];
    char perms[16];
    char level[16];
    char enabled[16];
} diagd_listrow;

/* 取一条节点目录行；老 4 列（path/group/unit/kind）也认。0=取完。 */
static int list_row_next(diagd_cursor *cur, diagd_listrow *row)
{
    while (1) {
        const char *fields[7] = { NULL, NULL, NULL, NULL, NULL, NULL, NULL };
        size_t lens[7] = { 0u, 0u, 0u, 0u, 0u, 0u, 0u };
        const int n = row_fields(cur, fields, lens, 7);

        if (n <= 0) return 0;
        row->path[0] = '\0';
        row->group[0] = '\0';
        row->unit[0] = '\0';
        row->kind[0] = '\0';
        row->perms[0] = '\0';
        row->level[0] = '\0';
        row->enabled[0] = '\0';
        if (unescape_field(fields[0], lens[0], row->path, sizeof(row->path)) < 0) continue;
        if (row->path[0] == '\0') continue;
        if (n > 1) (void)unescape_field(fields[1], lens[1], row->group, sizeof(row->group));
        if (n > 2) (void)unescape_field(fields[2], lens[2], row->unit, sizeof(row->unit));
        if (n > 3) (void)unescape_field(fields[3], lens[3], row->kind, sizeof(row->kind));
        if (n > 4) (void)unescape_field(fields[4], lens[4], row->perms, sizeof(row->perms));
        if (n > 5) (void)unescape_field(fields[5], lens[5], row->level, sizeof(row->level));
        if (n > 6) (void)unescape_field(fields[6], lens[6], row->enabled, sizeof(row->enabled));
        return 1;
    }
}

/* 内核给 0/1；老格式没有这一列 -> 默认 true。 */
static int list_enabled(const char *text)
{
    if (text[0] == '\0') return 1;
    if (strcmp(text, "0") == 0 || strcmp(text, "false") == 0 || strcmp(text, "no") == 0 ||
        strcmp(text, "off") == 0) {
        return 0;
    }
    return 1;
}

size_t diagd_list_json(const char *tsv, size_t len, char *out, size_t cap)
{
    diagd_sb sb;
    diagd_cursor cur;
    diagd_listrow row;
    int first = 1;

    diagd_sb_init(&sb, out, cap);
    if (tsv == NULL) {
        tsv = "";
        len = 0;
    }
    diagd_sb_puts(&sb, "{\"ok\":true,\"nodes\":[");
    cur.p = tsv;
    cur.end = tsv + len;
    while (list_row_next(&cur, &row)) {
        uint64_t level = 0;
        if (!diagd_parse_u64(row.level, strlen(row.level), &level)) level = 0;
        if (!first) diagd_sb_addc(&sb, ',');
        first = 0;
        diagd_sb_puts(&sb, "{\"path\":");
        put_quoted(&sb, row.path);
        diagd_sb_puts(&sb, ",\"group\":");
        put_quoted(&sb, row.group);
        diagd_sb_puts(&sb, ",\"unit\":");
        put_quoted(&sb, row.unit);
        diagd_sb_puts(&sb, ",\"kind\":");
        put_quoted(&sb, row.kind);
        diagd_sb_puts(&sb, ",\"perms\":");
        put_quoted(&sb, row.perms);
        diagd_sb_puts(&sb, ",\"level\":");
        diagd_sb_u64(&sb, level);
        diagd_sb_puts(&sb, ",\"enabled\":");
        diagd_sb_puts(&sb, list_enabled(row.enabled) ? "true" : "false");
        diagd_sb_addc(&sb, '}');
    }
    diagd_sb_puts(&sb, "]}");
    return sb.len;
}

/* group 名（读掩码时内核还会给一行 `*=0x…` 的默认掩码）。 */
static int mask_name_ok(const char *name, size_t len)
{
    size_t i;
    if (len == 0u || len > 31u) return 0;
    for (i = 0; i < len; ++i) {
        const char c = name[i];
        const int alpha = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
        const int digit = c >= '0' && c <= '9';
        if (!alpha && !digit && c != '.' && c != '_' && c != '-' && c != '*') return 0;
    }
    return 1;
}

size_t diagd_masks_json(const char *text, size_t len, char *out, size_t cap)
{
    diagd_sb sb;
    size_t pos = 0;
    int first = 1;

    diagd_sb_init(&sb, out, cap);
    if (text == NULL) {
        text = "";
        len = 0;
    }
    diagd_sb_puts(&sb, "{\"ok\":true,\"masks\":{");
    while (pos < len) {
        size_t line_end = pos, name_end, eq, value_at, digits = 0;
        unsigned long long value = 0;
        int base = 10;

        while (line_end < len && text[line_end] != '\n') ++line_end;
        while (line_end > pos && (text[line_end - 1u] == '\r' || text[line_end - 1u] == ' ' ||
                                  text[line_end - 1u] == '\t')) {
            --line_end;
        }
        eq = pos;
        while (eq < line_end && text[eq] != '=') ++eq;
        name_end = eq;
        while (name_end > pos && (text[name_end - 1u] == ' ' || text[name_end - 1u] == '\t')) {
            --name_end;
        }
        if (eq >= line_end || !mask_name_ok(text + pos, name_end - pos)) {
            pos = line_end + 1u;
            continue;
        }
        value_at = eq + 1u;
        while (value_at < line_end && (text[value_at] == ' ' || text[value_at] == '\t')) ++value_at;
        if (value_at + 2u <= line_end && text[value_at] == '0' &&
            (text[value_at + 1u] == 'x' || text[value_at + 1u] == 'X')) {
            base = 16;
            value_at += 2u;
        }
        while (value_at < line_end) {
            const int hv = hex_digit(text[value_at]);
            if (hv < 0 || hv >= base) break;
            if (value > (UINT64_MAX >> 4)) return sb.len;   /* 溢出：停在这里，不写半截 */
            value = value * (unsigned)base + (unsigned)hv;
            ++value_at;
            ++digits;
        }
        if (digits == 0u) {
            pos = line_end + 1u;
            continue;
        }
        if (!first) diagd_sb_addc(&sb, ',');
        first = 0;
        diagd_sb_addc(&sb, '"');
        diagd_sb_escaped(&sb, text + pos, name_end - pos);
        diagd_sb_addc(&sb, '"');
        diagd_sb_addc(&sb, ':');
        diagd_sb_u64(&sb, (uint64_t)value);
        pos = line_end + 1u;
    }
    diagd_sb_puts(&sb, "}}");
    return sb.len;
}

/* ================================================================ klog 头 */
static int expect_lit(const char **p, const char *end, const char *lit)
{
    const size_t n = strlen(lit);

    if ((size_t)(end - *p) < n || memcmp(*p, lit, n) != 0) return 0;
    *p += n;
    return 1;
}

static int take_u64(const char **p, const char *end, uint64_t *out)
{
    const char *start = *p;
    size_t n = 0;

    while (start + n < end && start[n] >= '0' && start[n] <= '9') ++n;
    if (n == 0u || !diagd_parse_u64(start, n, out)) return 0;
    *p = start + n;
    return 1;
}

size_t diagd_log_json(const char *blob, size_t len, char *out, size_t cap)
{
    diagd_sb sb;
    const char *p, *end;
    uint64_t next = 0, lost = 0, claimed = 0;
    char source[64];
    size_t source_len = 0, body_len = 0;
    int ok;

    diagd_sb_init(&sb, out, cap);
    if (blob == NULL) {
        blob = "";
        len = 0;
    }
    p = blob;
    end = blob + len;

    ok = (len >= 8u) &&
         expect_lit(&p, end, "next=") && take_u64(&p, end, &next) &&
         expect_lit(&p, end, " lost=") && take_u64(&p, end, &lost) &&
         expect_lit(&p, end, " len=") && take_u64(&p, end, &claimed) &&
         expect_lit(&p, end, " source=");
    if (ok) {
        while (p < end && *p != '\n' && *p != '\r' && source_len + 1u < sizeof(source)) {
            source[source_len++] = *p++;
        }
        source[source_len] = '\0';
        while (p < end && *p != '\n') ++p;   /* 越过源名里放不下的其余字符 */
        if (p < end) ++p;                    /* 吃掉 '\n' */
        body_len = (size_t)(end - p);
    }

    if (!ok) {
        diagd_sb_puts(&sb, "{\"ok\":false,\"error\":\"malformed kern.hw_mon_log header\","
                           "\"source\":\"\",\"next\":0,\"lost\":0,\"len\":0,\"text\":\"\"}");
        return sb.len;
    }
    diagd_sb_puts(&sb, "{\"ok\":true,\"source\":");
    put_quoted(&sb, source);
    diagd_sb_puts(&sb, ",\"next\":");
    diagd_sb_u64(&sb, next);
    diagd_sb_puts(&sb, ",\"lost\":");
    diagd_sb_u64(&sb, lost);
    diagd_sb_puts(&sb, ",\"len\":");
    diagd_sb_u64(&sb, claimed);
    diagd_sb_puts(&sb, ",\"text\":\"");
    diagd_sb_escaped(&sb, p, body_len);
    diagd_sb_puts(&sb, "\"}");
    return sb.len;
}

/* ================================================================ 文件名 */
int diagd_safe_ips_name(const char *name)
{
    static const char *const kSuffixes[] = { ".ips.synced", ".ips" };
    size_t n, i, s;

    if (name == NULL) return 0;
    n = strlen(name);
    if (n == 0u || n > 200u) return 0;
    if (name[0] == '.') return 0;
    if (strstr(name, "..") != NULL) return 0;
    for (i = 0; i < n; ++i) {
        const unsigned char c = (unsigned char)name[i];
        if (c < 0x20u || c == 0x7fu) return 0;
        if (c == '/' || c == '\\' || c == ':') return 0;
    }
    for (s = 0; s < sizeof(kSuffixes) / sizeof(kSuffixes[0]); ++s) {
        const size_t suffix_len = strlen(kSuffixes[s]);
        if (n > suffix_len && strcmp(name + n - suffix_len, kSuffixes[s]) == 0) return 1;
    }
    return 0;
}

/* ================================================================ App 安装 / 信任账本 */
static int is_hex_string(const char *text, size_t want)
{
    size_t i;

    if (text == NULL || strlen(text) != want) return 0;
    for (i = 0; i < want; ++i) {
        if (hex_digit(text[i]) < 0) return 0;
    }
    return 1;
}

int diagd_valid_bundle_id(const char *text)
{
    size_t i, n;

    if (text == NULL) return 0;
    n = strlen(text);
    if (n == 0u || n > DIAGD_MAX_BUNDLE_ID) return 0;
    for (i = 0; i < n; ++i) {
        const unsigned char c = (unsigned char)text[i];
        const int ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                       (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
        if (!ok) return 0;
    }
    if (strstr(text, "..") != NULL) return 0;
    return 1;
}

int diagd_valid_stage_rel(const char *text)
{
    static const char kPrefix[] = "diag/_stage/";
    const size_t prefix_len = sizeof(kPrefix) - 1u;
    size_t i, n;

    if (text == NULL) return 0;
    n = strlen(text);
    if (n <= prefix_len || n > DIAGD_MAX_STAGE_REL) return 0;
    if (memcmp(text, kPrefix, prefix_len) != 0) return 0;
    if (strstr(text, "..") != NULL) return 0;
    if (text[n - 1u] == '/') return 0;
    for (i = 0; i < n; ++i) {
        const unsigned char c = (unsigned char)text[i];
        const int ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                       (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '/' ||
                       c == '-';
        if (!ok) return 0;
    }
    /* 拒绝空组件与 "." 组件（"//" 或 "/./"）；尾斜杠已在上面的长度检查里拒绝。 */
    for (i = prefix_len; i < n;) {
        size_t start = i;
        while (i < n && text[i] != '/') ++i;
        if (i == start) return 0;
        if (i - start == 1u && text[start] == '.') return 0;
        if (i < n) ++i;
    }
    return 1;
}

int diagd_valid_cdhash40(const char *text)
{
    return is_hex_string(text, 40u);
}

int diagd_valid_hex64(const char *text)
{
    return is_hex_string(text, 64u);
}

int diagd_valid_bundle_rel(const char *text)
{
    size_t i, n, start;

    if (text == NULL) return 0;
    n = strlen(text);
    if (n == 0u || n > DIAGD_MAX_STAGE_REL) return 0;
    if (text[0] == '/' || text[n - 1u] == '/') return 0;
    if (strstr(text, "..") != NULL) return 0;
    for (i = 0; i < n; ++i) {
        const unsigned char c = (unsigned char)text[i];
        if (c < 0x20u || c == 0x7fu || c == '\\' || c == ':') return 0;
    }
    start = 0;
    while (start < n) {
        size_t end = start;
        while (end < n && text[end] != '/') ++end;
        if (end == start) return 0;                        /* 空组件 "//" */
        if (end - start == 1u && text[start] == '.') return 0;
        if (end < n) {
            start = end + 1u;
            if (start == n) return 0;                      /* 尾斜杠 */
        } else {
            start = end;
        }
    }
    return 1;
}

int diagd_valid_app_path(const char *path)
{
    static const char kPrefix[] = "/private/var/containers/Bundle/Application/";
    const size_t prefix_len = sizeof(kPrefix) - 1u;
    size_t i, n, pos, components = 0, slash = 0;

    if (path == NULL) return 0;
    n = strlen(path);
    if (n <= prefix_len || n >= DIAGD_MAX_APP_PATH) return 0;
    if (memcmp(path, kPrefix, prefix_len) != 0) return 0;
    if (strstr(path, "..") != NULL) return 0;
    pos = prefix_len;
    while (pos < n) {
        const size_t start = pos;
        while (pos < n && path[pos] != '/') ++pos;
        if (pos == start) return 0;
        ++components;
        for (i = start; i < pos; ++i) {
            const unsigned char c = (unsigned char)path[i];
            const int ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                           (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
            if (!ok) return 0;
        }
        if (pos < n) {
            slash = pos;
            if (pos + 1u >= n) return 0;
            ++pos;
        }
    }
    if (components != 2u || slash == 0u) return 0;
    if (n - (slash + 1u) <= 4u) return 0;
    if (memcmp(path + n - 4u, ".app", 4u) != 0) return 0;
    return 1;
}

int diagd_normalize_app_name(const char *app_name, char *out, size_t cap)
{
    size_t i, n, stem_len;

    if (app_name == NULL || out == NULL || cap == 0u) return 0;
    n = strlen(app_name);
    if (n == 0u || n > DIAGD_MAX_APP_NAME) return 0;
    if (strstr(app_name, "..") != NULL) return 0;
    if (app_name[0] == '.') return 0;   /* 不以点开头：避免隐藏目录 / "." / ".app" */
    for (i = 0; i < n; ++i) {
        const unsigned char c = (unsigned char)app_name[i];
        const int ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                       (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
        if (!ok) return 0;
    }
    stem_len = n;
    if (n > 4u && memcmp(app_name + n - 4u, ".app", 4u) == 0) stem_len = n - 4u;
    if (stem_len == 0u || stem_len + 4u > DIAGD_MAX_APP_NAME) return 0;
    if (stem_len + 4u + 1u > cap) return 0;
    memcpy(out, app_name, stem_len);
    memcpy(out + stem_len, ".app", 4u);
    out[stem_len + 4u] = '\0';
    return 1;
}

int diagd_valid_tc_type(uint64_t tc_type)
{
    return tc_type >= 0x04u && tc_type <= 0x17u;
}

static int parse_dec_u8_field(const char *text, size_t len, unsigned *out)
{
    size_t i;
    unsigned value = 0;

    if (text == NULL || out == NULL || len == 0u || len > 3u) return 0;
    for (i = 0; i < len; ++i) {
        if (text[i] < '0' || text[i] > '9') return 0;
        value = value * 10u + (unsigned)(text[i] - '0');
    }
    if (value > 255u) return 0;
    *out = value;
    return 1;
}

static int parse_tc_type_field(const char *text, size_t len, unsigned *out)
{
    size_t i;
    unsigned value = 0;

    if (text == NULL || out == NULL || len == 0u) return 0;
    if (len >= 2u && text[0] == '0' && (text[1] == 'x' || text[1] == 'X')) {
        if (len < 3u || len > 4u) return 0;
        for (i = 2u; i < len; ++i) {
            const int nibble = hex_digit(text[i]);
            if (nibble < 0) return 0;
            value = (value << 4) | (unsigned)nibble;
        }
        if (value > 255u) return 0;
        *out = value;
        return 1;
    }
    return parse_dec_u8_field(text, len, out);
}

int diagd_trusted_parse_line(const char *line, size_t len, diagd_trusted_entry *out)
{
    const char *start;
    const char *fields[6];
    size_t lens[6];
    size_t i, end = len;
    int nf = 0;

    if (line == NULL || out == NULL) return 0;
    if (end > 0u && line[end - 1u] == '\n') --end;
    if (end > 0u && line[end - 1u] == '\r') --end;
    if (end == 0u || end > DIAGD_MAX_TRUSTED_LINE) return 0;
    start = line;
    for (i = 0; i <= end; ++i) {
        if (i == end || line[i] == '\t') {
            if (nf >= 6) return 0;
            fields[nf] = start;
            lens[nf] = (size_t)((line + i) - start);
            ++nf;
            start = line + i + 1u;
        }
    }
    if (nf != 6) return 0;
    if (lens[0] == 0u || lens[0] > DIAGD_MAX_BUNDLE_ID) return 0;
    if (lens[1] != 40u) return 0;
    if (lens[5] == 0u || lens[5] >= DIAGD_MAX_APP_PATH) return 0;
    memset(out, 0, sizeof(*out));
    memcpy(out->bundle_id, fields[0], lens[0]);
    out->bundle_id[lens[0]] = '\0';
    memcpy(out->cdhash, fields[1], 40u);
    out->cdhash[40] = '\0';
    if (!diagd_valid_bundle_id(out->bundle_id)) return 0;
    if (!diagd_valid_cdhash40(out->cdhash)) return 0;
    if (!parse_dec_u8_field(fields[2], lens[2], &out->category)) return 0;
    if (!parse_dec_u8_field(fields[3], lens[3], &out->flags)) return 0;
    if (!parse_tc_type_field(fields[4], lens[4], &out->tc_type)) return 0;
    if (!diagd_valid_tc_type((uint64_t)out->tc_type)) return 0;
    memcpy(out->app_path, fields[5], lens[5]);
    out->app_path[lens[5]] = '\0';
    if (!diagd_valid_app_path(out->app_path)) return 0;
    return 1;
}

size_t diagd_trusted_format_line(const diagd_trusted_entry *entry, char *out, size_t cap)
{
    char line[DIAGD_MAX_TRUSTED_LINE];
    int n;

    if (entry == NULL || out == NULL || cap == 0u) return 0;
    if (!diagd_valid_bundle_id(entry->bundle_id)) return 0;
    if (!diagd_valid_cdhash40(entry->cdhash)) return 0;
    if (entry->category > 255u || entry->flags > 255u) return 0;
    if (!diagd_valid_tc_type((uint64_t)entry->tc_type)) return 0;
    if (!diagd_valid_app_path(entry->app_path)) return 0;
    n = snprintf(line, sizeof(line), "%s\t%s\t%u\t%u\t%u\t%s\n", entry->bundle_id,
                 entry->cdhash, entry->category, entry->flags, entry->tc_type,
                 entry->app_path);
    if (n <= 0 || (size_t)n >= sizeof(line)) return 0;
    if ((size_t)n + 1u > cap) return 0;
    memcpy(out, line, (size_t)n + 1u);
    return (size_t)n;
}

/* keep_all 时保留全部合法行；否则按 bundle_id 匹配（keep_matching=1 保留匹配，
 * keep_matching=0 丢弃匹配）。坏行一律丢弃，输出重新规范化为标准格式。 */
static size_t trusted_copy_impl(const char *tsv, size_t len, const char *bundle_id,
                                int keep_matching, int keep_all, char *out, size_t cap)
{
    size_t pos = 0, olen = 0;

    if (out == NULL || cap == 0u) return DIAGD_LEDGER_ERROR;
    out[0] = '\0';
    if (!keep_all && (bundle_id == NULL || !diagd_valid_bundle_id(bundle_id))) {
        return DIAGD_LEDGER_ERROR;
    }
    if (tsv == NULL) {
        tsv = "";
        len = 0;
    }
    while (pos < len) {
        size_t end = pos;
        size_t line_len, with_nl;
        diagd_trusted_entry entry;

        while (end < len && tsv[end] != '\n') ++end;
        line_len = end - pos;
        with_nl = (end < len) ? line_len + 1u : line_len;
        if (diagd_trusted_parse_line(tsv + pos, with_nl, &entry)) {
            int include = keep_all;
            if (!keep_all) {
                const int match = strcmp(entry.bundle_id, bundle_id) == 0;
                include = keep_matching ? match : !match;
            }
            if (include) {
                char line[DIAGD_MAX_TRUSTED_LINE];
                const size_t n = diagd_trusted_format_line(&entry, line, sizeof(line));
                if (n == 0u) return DIAGD_LEDGER_ERROR;
                if (olen + n + 1u > cap) return DIAGD_LEDGER_ERROR;
                memcpy(out + olen, line, n);
                olen += n;
                out[olen] = '\0';
            }
        }
        pos = (end < len) ? end + 1u : end;
    }
    return olen;
}

size_t diagd_trusted_remove(const char *tsv, size_t len, const char *bundle_id,
                            char *out, size_t cap)
{
    return trusted_copy_impl(tsv, len, bundle_id, 0, 0, out, cap);
}

size_t diagd_trusted_filter(const char *tsv, size_t len, const char *bundle_id,
                            char *out, size_t cap)
{
    if (bundle_id == NULL) return trusted_copy_impl(tsv, len, NULL, 0, 1, out, cap);
    return trusted_copy_impl(tsv, len, bundle_id, 1, 0, out, cap);
}

size_t diagd_trusted_add(const char *tsv, size_t len, const diagd_trusted_entry *entry,
                         char *out, size_t cap)
{
    char line[DIAGD_MAX_TRUSTED_LINE];
    size_t n, olen;

    if (out == NULL || cap == 0u || entry == NULL) return DIAGD_LEDGER_ERROR;
    /* 不先清 out[0]：允许 out == tsv 的原地追加（先清会把输入首字节抹成 NUL）。 */
    n = diagd_trusted_format_line(entry, line, sizeof(line));
    if (n == 0u) return DIAGD_LEDGER_ERROR;
    if (tsv == NULL) {
        tsv = "";
        len = 0;
    }
    if (len + 1u > cap) return DIAGD_LEDGER_ERROR;
    if (len > 0u) memmove(out, tsv, len);   /* 允许 out == tsv 的原地追加 */
    olen = len;
    if (olen > 0u && out[olen - 1u] != '\n') {
        if (olen + 2u > cap) return DIAGD_LEDGER_ERROR;
        out[olen++] = '\n';
    }
    if (olen + n + 1u > cap) return DIAGD_LEDGER_ERROR;
    memcpy(out + olen, line, n);
    olen += n;
    out[olen] = '\0';
    return olen;
}

size_t diagd_trusted_json(const char *tsv, size_t len, char *out, size_t cap)
{
    diagd_sb sb;
    char seen[DIAGD_MAX_TRUSTED_ENTRIES][DIAGD_MAX_BUNDLE_ID + 1u];
    size_t nseen = 0, pos, i;
    int first_group = 1;

    if (out == NULL || cap == 0u) return DIAGD_LEDGER_ERROR;
    diagd_sb_init(&sb, out, cap);
    if (tsv == NULL) {
        tsv = "";
        len = 0;
    }
    diagd_sb_puts(&sb, "{\"ok\":true,\"apps\":[");
    pos = 0;
    while (pos < len) {
        size_t end = pos;
        size_t line_len, with_nl;
        diagd_trusted_entry entry;

        while (end < len && tsv[end] != '\n') ++end;
        line_len = end - pos;
        with_nl = (end < len) ? line_len + 1u : line_len;
        if (diagd_trusted_parse_line(tsv + pos, with_nl, &entry)) {
            int found = 0;
            for (i = 0; i < nseen; ++i) {
                if (strcmp(seen[i], entry.bundle_id) == 0) {
                    found = 1;
                    break;
                }
            }
            if (!found) {
                if (nseen >= DIAGD_MAX_TRUSTED_ENTRIES) return DIAGD_LEDGER_ERROR;
                memcpy(seen[nseen], entry.bundle_id, strlen(entry.bundle_id) + 1u);
                ++nseen;
            }
        }
        pos = (end < len) ? end + 1u : end;
    }
    for (i = 0; i < nseen; ++i) {
        char path[DIAGD_MAX_APP_PATH];
        char hashes[DIAGD_MAX_TRUSTED_ENTRIES][41];
        size_t nh = 0;
        int first_hash = 1;
        size_t p = 0;

        path[0] = '\0';
        while (p < len) {
            size_t end = p;
            size_t line_len, with_nl;
            diagd_trusted_entry entry;
            while (end < len && tsv[end] != '\n') ++end;
            line_len = end - p;
            with_nl = (end < len) ? line_len + 1u : line_len;
            if (diagd_trusted_parse_line(tsv + p, with_nl, &entry) &&
                strcmp(entry.bundle_id, seen[i]) == 0) {
                snprintf(path, sizeof(path), "%s", entry.app_path);
                break;
            }
            p = (end < len) ? end + 1u : end;
        }
        p = 0;
        while (p < len) {
            size_t end = p;
            size_t line_len, with_nl;
            diagd_trusted_entry entry;
            int dup = 0;
            size_t h;

            while (end < len && tsv[end] != '\n') ++end;
            line_len = end - p;
            with_nl = (end < len) ? line_len + 1u : line_len;
            if (diagd_trusted_parse_line(tsv + p, with_nl, &entry) &&
                strcmp(entry.bundle_id, seen[i]) == 0) {
                for (h = 0; h < nh; ++h) {
                    if (strcmp(hashes[h], entry.cdhash) == 0) {
                        dup = 1;
                        break;
                    }
                }
                if (!dup && nh < DIAGD_MAX_TRUSTED_ENTRIES) {
                    memcpy(hashes[nh], entry.cdhash, 41u);
                    ++nh;
                }
            }
            p = (end < len) ? end + 1u : end;
        }
        if (!first_group) diagd_sb_addc(&sb, ',');
        first_group = 0;
        diagd_sb_puts(&sb, "{\"bundle_id\":");
        put_quoted(&sb, seen[i]);
        diagd_sb_puts(&sb, ",\"path\":");
        put_quoted(&sb, path);
        diagd_sb_puts(&sb, ",\"cdhashes\":[");
        for (size_t h = 0; h < nh; ++h) {
            if (!first_hash) diagd_sb_addc(&sb, ',');
            first_hash = 0;
            put_quoted(&sb, hashes[h]);
        }
        diagd_sb_puts(&sb, "]}");
    }
    diagd_sb_puts(&sb, "]}");
    if (sb.overflow) return DIAGD_LEDGER_ERROR;
    return sb.len;
}

/* ================================================================ /api/ui/config */
int diagd_read_ui_config(const char *path, char *buf, size_t cap, size_t *out_len)
{
    struct stat st;
    size_t want, got;
    int fd;

    if (out_len != NULL) *out_len = 0u;
    if (path == NULL || buf == NULL || out_len == NULL || cap == 0u) return -1;
    fd = open(path, O_RDONLY | O_NOFOLLOW);
    if (fd < 0) {
        return (errno == ENOENT) ? 0 : -1;
    }
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0) {
        (void)close(fd);
        return -1;
    }
    if ((uint64_t)st.st_size > (uint64_t)DIAGD_UI_CONFIG_MAX || (uint64_t)st.st_size > (uint64_t)cap) {
        (void)close(fd);
        return -1;
    }
    want = (size_t)st.st_size;
    got = 0u;
    while (got < want) {
        const ssize_t n = read(fd, buf + got, want - got);
        if (n > 0) {
            got += (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) {
            (void)close(fd);
            return -1;
        }
        break; /* EOF before st_size: return what actually arrived */
    }
    (void)close(fd);
    *out_len = got;
    return 1;
}

/* ================================================================ /api/osd */
static void osd_seterr(char *err, size_t cap, const char *format, ...)
{
    va_list args;

    if (err == NULL || cap == 0u) return;
    va_start(args, format);
    (void)vsnprintf(err, cap, format, args);
    va_end(args);
}

static int osd_json_bool(const char *json, size_t len, const char *key, int *out)
{
    char text[16];
    const int rc = diagd_json_get(json, len, key, 1, text, sizeof(text));

    if (rc != 1) return 0;
    if (strcmp(text, "true") == 0) {
        *out = 1;
        return 1;
    }
    if (strcmp(text, "false") == 0) {
        *out = 0;
        return 1;
    }
    return 0;
}

static int osd_json_double(const char *json, size_t len, const char *key, double *out)
{
    char text[64];
    char *end = NULL;
    double value;
    const int rc = diagd_json_get(json, len, key, 1, text, sizeof(text));

    if (rc != 1 || text[0] == '\0') return 0;
    errno = 0;
    value = strtod(text, &end);
    if (end == NULL || end == text || *end != '\0' || !isfinite(value)) return 0;
    *out = value;
    return 1;
}

static int osd_looks_like_object(const char *json, size_t len)
{
    size_t start = 0, end = len;

    if (json == NULL || len == 0u) return 0;
    while (start < len && (json[start] == ' ' || json[start] == '\t' || json[start] == '\n' ||
                           json[start] == '\r')) {
        ++start;
    }
    while (end > start && (json[end - 1u] == ' ' || json[end - 1u] == '\t' ||
                           json[end - 1u] == '\n' || json[end - 1u] == '\r')) {
        --end;
    }
    return end > start && json[start] == '{' && json[end - 1u] == '}';
}

void diagd_osd_config_defaults(diagd_osd_config *cfg)
{
    if (cfg == NULL) return;
    memset(cfg, 0, sizeof(*cfg));
    cfg->enabled = 0;
    (void)snprintf(cfg->preset, sizeof(cfg->preset), "%s", "compact");
    cfg->scale = 1.25;
    cfg->opacity = 0.78;
    cfg->x = 0.03;
    cfg->y = 0.04;
    cfg->follow_rotation = 1;
    cfg->refresh_hz = 1;
    cfg->show_fps = 1;
    cfg->show_cpu = 1;
    cfg->show_gpu = 1;
    cfg->show_vpu = 1;
    cfg->show_power = 1;
    cfg->show_mem = 0;
}

static void osd_clamp(double *value, double low, double high, double fallback)
{
    if (!isfinite(*value)) {
        *value = fallback;
        return;
    }
    if (*value < low) *value = low;
    if (*value > high) *value = high;
}

static int osd_bool01(int value)
{
    return value != 0 ? 1 : 0;
}

/* refreshHz 统一吸附到最近档位：1 | 2 | 5 | 10 | 20（1s / 500ms / 200ms / 100ms / 50ms）。
 * 与 dagu_osd.mm 的 OsdSnapRefreshHz 保持逐条一致。 */
static int osd_refresh_hz_snap(double d)
{
    if (!isfinite(d)) return 1;
    if (d < 1.5) return 1;
    if (d < 3.5) return 2;
    if (d < 7.5) return 5;
    if (d < 15.0) return 10;
    return 20;
}

void diagd_osd_config_normalize(diagd_osd_config *cfg)
{
    if (cfg == NULL) return;
    if (strcmp(cfg->preset, "minimal") != 0 && strcmp(cfg->preset, "compact") != 0 &&
        strcmp(cfg->preset, "standard") != 0) {
        (void)snprintf(cfg->preset, sizeof(cfg->preset), "%s", "compact");
    }
    osd_clamp(&cfg->scale, 0.75, 2.0, 1.25);
    osd_clamp(&cfg->opacity, 0.30, 0.95, 0.78);
    osd_clamp(&cfg->x, 0.0, 1.0, 0.03);
    osd_clamp(&cfg->y, 0.0, 1.0, 0.04);
    cfg->refresh_hz = osd_refresh_hz_snap((double)cfg->refresh_hz);
    cfg->enabled = osd_bool01(cfg->enabled);
    cfg->follow_rotation = osd_bool01(cfg->follow_rotation);
    cfg->show_fps = osd_bool01(cfg->show_fps);
    cfg->show_cpu = osd_bool01(cfg->show_cpu);
    cfg->show_gpu = osd_bool01(cfg->show_gpu);
    cfg->show_vpu = osd_bool01(cfg->show_vpu);
    cfg->show_power = osd_bool01(cfg->show_power);
    cfg->show_mem = osd_bool01(cfg->show_mem);
}

int diagd_osd_config_parse(const char *json, size_t len, diagd_osd_config *cfg,
                           int *enabled_present)
{
    int present = 0;
    int b = 0;
    double d = 0.0;
    char preset[DIAGD_OSD_PRESET_LEN];

    if (cfg == NULL) return -1;
    diagd_osd_config_defaults(cfg);
    if (enabled_present != NULL) *enabled_present = 0;
    if (!osd_looks_like_object(json, len)) return -1;

    if (osd_json_bool(json, len, "enabled", &b)) {
        cfg->enabled = b;
        present = 1;
    }
    if (enabled_present != NULL) *enabled_present = present;

    preset[0] = '\0';
    if (diagd_json_get(json, len, "preset", 0, preset, sizeof(preset)) == 1) {
        (void)snprintf(cfg->preset, sizeof(cfg->preset), "%s", preset);
    }
    if (osd_json_double(json, len, "scale", &d)) cfg->scale = d;
    if (osd_json_double(json, len, "opacity", &d)) cfg->opacity = d;
    if (osd_json_double(json, len, "x", &d)) cfg->x = d;
    if (osd_json_double(json, len, "y", &d)) cfg->y = d;
    if (osd_json_bool(json, len, "followRotation", &b)) cfg->follow_rotation = b;
    if (osd_json_double(json, len, "refreshHz", &d)) {
        cfg->refresh_hz = osd_refresh_hz_snap(d);
    }
    if (osd_json_bool(json, len, "showFps", &b)) cfg->show_fps = b;
    if (osd_json_bool(json, len, "showCpu", &b)) cfg->show_cpu = b;
    if (osd_json_bool(json, len, "showGpu", &b)) cfg->show_gpu = b;
    if (osd_json_bool(json, len, "showVpu", &b)) cfg->show_vpu = b;
    if (osd_json_bool(json, len, "showPower", &b)) cfg->show_power = b;
    if (osd_json_bool(json, len, "showMem", &b)) cfg->show_mem = b;

    diagd_osd_config_normalize(cfg);
    return 0;
}

static void osd_sb_bool(diagd_sb *sb, int value)
{
    diagd_sb_puts(sb, value != 0 ? "true" : "false");
}

static void osd_sb_double(diagd_sb *sb, double value)
{
    char text[48];

    if (!isfinite(value)) value = 0.0;
    (void)snprintf(text, sizeof(text), "%.6g", value);
    diagd_sb_puts(sb, text);
}

size_t diagd_osd_config_json(const diagd_osd_config *cfg_in, char *out, size_t cap)
{
    diagd_osd_config cfg;
    diagd_sb sb;

    if (out == NULL || cap == 0u) return 0;
    if (cfg_in == NULL) {
        diagd_osd_config_defaults(&cfg);
    } else {
        cfg = *cfg_in;
        diagd_osd_config_normalize(&cfg);
    }
    diagd_sb_init(&sb, out, cap);
    diagd_sb_puts(&sb, "{\"enabled\":");
    osd_sb_bool(&sb, cfg.enabled);
    diagd_sb_puts(&sb, ",\"preset\":\"");
    diagd_sb_escaped(&sb, cfg.preset, strlen(cfg.preset));
    diagd_sb_puts(&sb, "\",\"scale\":");
    osd_sb_double(&sb, cfg.scale);
    diagd_sb_puts(&sb, ",\"opacity\":");
    osd_sb_double(&sb, cfg.opacity);
    diagd_sb_puts(&sb, ",\"x\":");
    osd_sb_double(&sb, cfg.x);
    diagd_sb_puts(&sb, ",\"y\":");
    osd_sb_double(&sb, cfg.y);
    diagd_sb_puts(&sb, ",\"followRotation\":");
    osd_sb_bool(&sb, cfg.follow_rotation);
    diagd_sb_puts(&sb, ",\"refreshHz\":");
    diagd_sb_u64(&sb, (uint64_t)cfg.refresh_hz);
    diagd_sb_puts(&sb, ",\"showFps\":");
    osd_sb_bool(&sb, cfg.show_fps);
    diagd_sb_puts(&sb, ",\"showCpu\":");
    osd_sb_bool(&sb, cfg.show_cpu);
    diagd_sb_puts(&sb, ",\"showGpu\":");
    osd_sb_bool(&sb, cfg.show_gpu);
    diagd_sb_puts(&sb, ",\"showVpu\":");
    osd_sb_bool(&sb, cfg.show_vpu);
    diagd_sb_puts(&sb, ",\"showPower\":");
    osd_sb_bool(&sb, cfg.show_power);
    diagd_sb_puts(&sb, ",\"showMem\":");
    osd_sb_bool(&sb, cfg.show_mem);
    diagd_sb_addc(&sb, '}');
    if (sb.overflow) return 0;
    return sb.len;
}

size_t diagd_osd_status_json(const diagd_osd_config *cfg, int daemon_installed, int enabled,
                             char *out, size_t cap)
{
    char inner[1024];
    size_t inner_len;
    diagd_sb sb;

    if (out == NULL || cap == 0u) return 0;
    inner_len = diagd_osd_config_json(cfg, inner, sizeof(inner));
    if (inner_len == 0u) return 0;
    diagd_sb_init(&sb, out, cap);
    diagd_sb_puts(&sb, "{\"ok\":true,\"daemonInstalled\":");
    osd_sb_bool(&sb, daemon_installed);
    diagd_sb_puts(&sb, ",\"enabled\":");
    osd_sb_bool(&sb, enabled);
    diagd_sb_puts(&sb, ",\"config\":");
    diagd_sb_putmem(&sb, inner, inner_len);
    diagd_sb_addc(&sb, '}');
    if (sb.overflow) return 0;
    return sb.len;
}

int diagd_osd_read_config(const char *path, diagd_osd_config *cfg)
{
    struct stat st;
    char buf[DIAGD_OSD_CONFIG_MAX + 1u];
    size_t want, got = 0u;
    int fd;
    int present = 0;

    if (cfg == NULL) return -1;
    diagd_osd_config_defaults(cfg);
    if (path == NULL) return -1;
    fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return (errno == ENOENT) ? 0 : -1;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0 ||
        (uint64_t)st.st_size > (uint64_t)DIAGD_OSD_CONFIG_MAX) {
        (void)close(fd);
        return -1;
    }
    want = (size_t)st.st_size;
    while (got < want) {
        const ssize_t n = read(fd, buf + got, want - got);
        if (n > 0) {
            got += (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) {
            (void)close(fd);
            return -1;
        }
        break;
    }
    (void)close(fd);
    if (diagd_osd_config_parse(buf, got, cfg, &present) != 0) {
        diagd_osd_config_defaults(cfg);
        return 0;
    }
    return 1;
}

/* 取 dirname（不含结尾 '/'）；没有父目录或放不下返回 0。 */
static int osd_parent_dir(const char *path, char *out, size_t cap)
{
    const char *slash;
    size_t len;

    if (path == NULL || out == NULL || cap == 0u) return 0;
    slash = strrchr(path, '/');
    if (slash == NULL || slash == path) return 0;
    len = (size_t)(slash - path);
    if (len == 0u || len >= cap) return 0;
    memcpy(out, path, len);
    out[len] = '\0';
    return 1;
}

/* 递归建目录（等价 mkdir -p）：已存在则忽略，最终必须是目录。 */
static int osd_mkdir_p(const char *dir, char *err, size_t err_cap)
{
    char tmp[PATH_MAX];
    char *p;
    struct stat st;
    size_t len;

    if (dir == NULL || dir[0] != '/') {
        osd_seterr(err, err_cap, "directory path is not absolute");
        return 0;
    }
    len = strlen(dir);
    if (len >= sizeof(tmp)) {
        osd_seterr(err, err_cap, "directory path is too long");
        return 0;
    }
    memcpy(tmp, dir, len + 1u);
    for (p = tmp + 1; *p != '\0'; ++p) {
        if (*p != '/') continue;
        *p = '\0';
        if (mkdir(tmp, 0755) != 0 && errno != EEXIST) {
            osd_seterr(err, err_cap, "mkdir %s: %s", tmp, strerror(errno));
            return 0;
        }
        *p = '/';
    }
    if (mkdir(tmp, 0755) != 0 && errno != EEXIST) {
        osd_seterr(err, err_cap, "mkdir %s: %s", tmp, strerror(errno));
        return 0;
    }
    if (stat(tmp, &st) != 0 || !S_ISDIR(st.st_mode)) {
        osd_seterr(err, err_cap, "%s is not a directory", tmp);
        return 0;
    }
    return 1;
}

/* 临时文件写完 fsync 再 rename；父目录不存在会先建。1=成功，0=失败。 */
static int osd_write_atomic(const char *path, const char *data, size_t len, char *err,
                            size_t err_cap)
{
    static unsigned long seq;
    char dir[PATH_MAX];
    char tmp[PATH_MAX];
    unsigned long serial;
    size_t sent = 0u;
    int fd;
    int saved = 0;
    int ok = 1;

    if (path == NULL || data == NULL) {
        osd_seterr(err, err_cap, "invalid write arguments");
        return 0;
    }
    if (!osd_parent_dir(path, dir, sizeof(dir))) {
        osd_seterr(err, err_cap, "cannot derive parent directory of %s", path);
        return 0;
    }
    if (!osd_mkdir_p(dir, err, err_cap)) return 0;
    serial = __atomic_add_fetch(&seq, 1ul, __ATOMIC_RELAXED);
    if (snprintf(tmp, sizeof(tmp), "%s.tmp.%d.%lu", path, (int)getpid(), serial) >=
        (int)sizeof(tmp)) {
        osd_seterr(err, err_cap, "temp path for %s is too long", path);
        return 0;
    }
    fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) {
        osd_seterr(err, err_cap, "open %s: %s", tmp, strerror(errno));
        return 0;
    }
    while (sent < len) {
        const ssize_t n = write(fd, data + sent, len - sent);
        if (n > 0) {
            sent += (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        saved = errno != 0 ? errno : EIO;
        ok = 0;
        break;
    }
    if (ok && (fchmod(fd, 0644) != 0 || fsync(fd) != 0)) {
        saved = errno;
        ok = 0;
    }
    if (close(fd) != 0 && ok) {
        saved = errno;
        ok = 0;
    }
    if (!ok) {
        (void)unlink(tmp);
        osd_seterr(err, err_cap, "write %s: %s", tmp, strerror(saved));
        return 0;
    }
    if (rename(tmp, path) != 0) {
        saved = errno;
        (void)unlink(tmp);
        osd_seterr(err, err_cap, "rename %s -> %s: %s", tmp, path, strerror(saved));
        return 0;
    }
    {
        const int dfd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (dfd >= 0) {
            (void)fsync(dfd);
            (void)close(dfd);
        }
    }
    return 1;
}

int diagd_osd_save(const char *config_path, const char *enable_path,
                   const diagd_osd_config *cfg, int enabled_present, char *err, size_t err_cap)
{
    diagd_osd_config copy;
    char inner[1024];
    char text[1100];
    size_t n;

    if (config_path == NULL || enable_path == NULL || cfg == NULL) {
        osd_seterr(err, err_cap, "invalid osd save arguments");
        return -1;
    }
    copy = *cfg;
    diagd_osd_config_normalize(&copy);
    n = diagd_osd_config_json(&copy, inner, sizeof(inner));
    if (n == 0u || n + 1u >= sizeof(text)) {
        osd_seterr(err, err_cap, "osd config JSON does not fit in the write buffer");
        return -1;
    }
    memcpy(text, inner, n);
    text[n++] = '\n';
    if (!osd_write_atomic(config_path, text, n, err, err_cap)) return -1;
    if (!enabled_present) return 0;
    if (copy.enabled) {
        if (!osd_write_atomic(enable_path, "1\n", 2u, err, err_cap)) return -1;
    } else if (unlink(enable_path) != 0 && errno != ENOENT) {
        osd_seterr(err, err_cap, "unlink %s: %s", enable_path, strerror(errno));
        return -1;
    }
    return 0;
}

/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* 有界文本/十进制小工具（header-only，static inline）。
 *
 * 为什么不用 snprintf：注册中心既编进内核档案、也编进 host 单测，两条链路的 printf 语义
 * 不完全一致（内核 snprintf 在缓冲区不足时返回"想要写的长度"），而这里的追加函数**只**
 * 回答"已经写进去多少"，因此调用方永远不需要猜。也顺带避免了 <cstdio> / XNU 头差异。
 */
#ifndef HW_MON_TEXT_H
#define HW_MON_TEXT_H

#include "types.h"

static inline UINTN HwMonStrLen(const CHAR8 *s)
{
    UINTN n = 0;
    if (s == nullptr) return 0;
    while (s[n] != '\0') ++n;
    return n;
}

/* 截断式拷贝：永远 NUL 结尾；返回 true 表示完整放得下。 */
static inline BOOL HwMonCopyText(CHAR8 *dst, UINTN cap, const CHAR8 *src)
{
    if (dst == nullptr || cap == 0u) return false;
    UINTN i = 0;
    if (src != nullptr) {
        for (; src[i] != '\0' && i + 1u < cap; ++i) dst[i] = src[i];
    }
    dst[i] = '\0';
    return src == nullptr || src[i] == '\0';
}

/* 追加到 pos 之后，返回新 pos；空间不足时停止追加（结果仍是 NUL 结尾）。 */
static inline UINTN HwMonAppendText(CHAR8 *buf, UINTN cap, UINTN pos, const CHAR8 *src)
{
    if (buf == nullptr || cap == 0u || src == nullptr) return pos;
    if (pos + 1u >= cap) return cap - 1u;
    for (UINTN i = 0; src[i] != '\0'; ++i) {
        if (pos + 1u >= cap) break;
        buf[pos++] = src[i];
    }
    buf[pos] = '\0';
    return pos;
}

static inline UINTN HwMonAppendChar(CHAR8 *buf, UINTN cap, UINTN pos, CHAR8 c)
{
    if (buf == nullptr || cap == 0u) return pos;
    if (pos + 1u >= cap) return cap - 1u;
    buf[pos++] = c;
    buf[pos] = '\0';
    return pos;
}

static inline UINTN HwMonAppendU64(CHAR8 *buf, UINTN cap, UINTN pos, UINT64 v)
{
    CHAR8 tmp[21]; /* 20 digits + NUL */
    UINTN n = 0;
    if (v == 0ULL) {
        tmp[n++] = '0';
    } else {
        while (v != 0ULL && n < sizeof(tmp) - 1u) {
            tmp[n++] = static_cast<CHAR8>('0' + static_cast<UINT8>(v % 10u));
            v /= 10u;
        }
    }
    while (n > 0u) {
        --n;
        pos = HwMonAppendChar(buf, cap, pos, tmp[n]);
    }
    return pos;
}

static inline UINTN HwMonAppendI64(CHAR8 *buf, UINTN cap, UINTN pos, INT64 v)
{
    if (v < 0) {
        pos = HwMonAppendChar(buf, cap, pos, '-');
        /* 取反走无符号，避免 INT64_MIN 的有符号溢出。 */
        const UINT64 mag = ~static_cast<UINT64>(v) + 1ULL;
        return HwMonAppendU64(buf, cap, pos, mag);
    }
    return HwMonAppendU64(buf, cap, pos, static_cast<UINT64>(v));
}

/* TSV 值转义：\ -> \\，TAB -> \t，LF -> \n，CR -> \r。 */
static inline UINTN HwMonAppendEscaped(CHAR8 *buf, UINTN cap, UINTN pos, const CHAR8 *src)
{
    if (src == nullptr) return pos;
    for (UINTN i = 0; src[i] != '\0'; ++i) {
        const CHAR8 c = src[i];
        switch (c) {
            case '\\': pos = HwMonAppendText(buf, cap, pos, "\\\\"); break;
            case '\t': pos = HwMonAppendText(buf, cap, pos, "\\t"); break;
            case '\n': pos = HwMonAppendText(buf, cap, pos, "\\n"); break;
            case '\r': pos = HwMonAppendText(buf, cap, pos, "\\r"); break;
            default: pos = HwMonAppendChar(buf, cap, pos, c); break;
        }
    }
    return pos;
}

/* 小写十六进制追加（掩码输出用）。 */
static inline UINTN HwMonAppendHex(CHAR8 *buf, UINTN cap, UINTN pos, UINT32 v)
{
    static const CHAR8 kDigits[16] = {'0', '1', '2', '3', '4', '5', '6', '7',
                                      '8', '9', 'a', 'b', 'c', 'd', 'e', 'f'};
    pos = HwMonAppendText(buf, cap, pos, "0x");
    BOOL started = false;
    for (INT32 shift = 28; shift >= 0; shift -= 4) {
        const UINT32 nibble = (v >> static_cast<UINT32>(shift)) & 0xFu;
        if (!started && nibble == 0u && shift != 0) continue;
        started = true;
        pos = HwMonAppendChar(buf, cap, pos, kDigits[nibble]);
    }
    return pos;
}

/* 十进制 / 0x 十六进制无符号解析。整串必须被消费，否则返回 false。 */
static inline BOOL HwMonParseU64(const CHAR8 *s, UINT64 *out)
{
    if (s == nullptr || out == nullptr) return false;
    UINT64 v = 0;
    UINT32 base = 10u;
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        base = 16u;
        s += 2;
    }
    UINTN digits = 0;
    for (; *s != '\0'; ++s) {
        UINT32 d;
        if (*s >= '0' && *s <= '9') {
            d = static_cast<UINT32>(*s - '0');
        } else if (base == 16u && *s >= 'a' && *s <= 'f') {
            d = static_cast<UINT32>(*s - 'a') + 10u;
        } else if (base == 16u && *s >= 'A' && *s <= 'F') {
            d = static_cast<UINT32>(*s - 'A') + 10u;
        } else {
            return false;
        }
        if (d >= base) return false;
        v = v * base + d;
        ++digits;
    }
    if (digits == 0u) return false;
    *out = v;
    return true;
}

/* 有符号十进制解析（十进制 + 可选前导 '-'；溢出用无符号幅值检测）。 */
static inline BOOL HwMonParseI64(const CHAR8 *s, INT64 *out)
{
    if (s == nullptr || out == nullptr || s[0] == '\0') return false;
    BOOL negative = false;
    if (s[0] == '-') {
        negative = true;
        ++s;
    } else if (s[0] == '+') {
        ++s;
    }
    UINT64 mag = 0u;
    if (!HwMonParseU64(s, &mag)) return false;
    if (negative) {
        if (mag > (static_cast<UINT64>(1) << 63)) return false;
        *out = (mag == (static_cast<UINT64>(1) << 63))
                   ? (-(static_cast<INT64>(1) << 62) - (static_cast<INT64>(1) << 62))
                   : -static_cast<INT64>(mag);
    } else {
        if (mag > static_cast<UINT64>(~(static_cast<UINT64>(1) << 63))) return false;
        *out = static_cast<INT64>(mag);
    }
    return true;
}

#endif /* HW_MON_TEXT_H */

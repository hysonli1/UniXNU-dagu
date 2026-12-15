/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* `mon.*` 控制台命令族 + dagu_mon_init（DaguMonitor v2 export）。
 *
 * 命令：
 *   mon.list [prefix]                 节点目录（TSV: path group unit kind）
 *   mon.read [query]                  节点快照（TSV: path group unit value），query 支持前缀
 *   mon.logs                          日志源列表
 *   mon.log [src] [cursor|tail] [max] 增量读日志（缺省 klog tail 8192）
 *   mon.help
 */
#include "DaguMonConsole.h"

#include "../DaguMonitor.h"
#include "../core/DaguLogHub.h"
#include "../core/DaguMonText.h"
#include "../core/DaguNodeRegistry.h"
#include "../providers/DaguSysProviders.h"
#include "DaguDiagSysctl.h"

namespace {

/* 控制台的一块静态工作区（128 节点满量约 35 KiB，这里截断并如实说明）。 */
constexpr UINTN kConsoleBufCap = 32u * 1024u;
constexpr UINTN kLogChunkCap = 64u * 1024u;
constexpr UINTN kLineCap = 512u;

CHAR8 gConsoleBuf[kConsoleBufCap];
UINT32 gConsoleBusy;
UINT32 gMonInited;

BOOL Claim(VOID)
{
    return __atomic_exchange_n(&gConsoleBusy, 1u, __ATOMIC_ACQ_REL) == 0u;
}

VOID Release(VOID)
{
    __atomic_store_n(&gConsoleBusy, 0u, __ATOMIC_RELEASE);
}

BOOL IsSpaceChar(CHAR8 c)
{
    return c == ' ' || c == '\t';
}

CHAR8 UpperAscii(CHAR8 c)
{
    return (c >= 'a' && c <= 'z') ? static_cast<CHAR8>(c - 'a' + 'A') : c;
}

const CHAR8 *SkipSpaces(const CHAR8 *p)
{
    if (p == nullptr) return "";
    while (*p != '\0' && IsSpaceChar(*p)) ++p;
    return p;
}

UINTN TokenLen(const CHAR8 *p)
{
    UINTN n = 0;
    while (p[n] != '\0' && !IsSpaceChar(p[n])) ++n;
    return n;
}

BOOL TokenEq(const CHAR8 *tok, UINTN len, const CHAR8 *word)
{
    UINTN i = 0;
    for (; i < len && word[i] != '\0'; ++i) {
        if (UpperAscii(tok[i]) != UpperAscii(word[i])) return false;
    }
    return i == len && word[i] == '\0';
}

VOID CopyToken(const CHAR8 *tok, UINTN len, CHAR8 *dst, UINTN cap)
{
    UINTN n = 0;
    while (n < len && n + 1u < cap) {
        dst[n] = tok[n];
        ++n;
    }
    dst[n] = '\0';
}

/* 把一段 "\n" 分隔的文本逐行发出去（每行补 "\r\n"；超长行按 kLineCap 切片）。 */
VOID EmitBlock(DaguMonPrintFn out, VOID *ctx, const CHAR8 *text)
{
    if (out == nullptr || text == nullptr) return;
    CHAR8 line[kLineCap + 3];
    UINTN n = 0;
    for (const CHAR8 *p = text;; ++p) {
        const BOOL eol = (*p == '\n' || *p == '\0');
        if (!eol) {
            if (n >= kLineCap) {
                line[kLineCap] = '\r';
                line[kLineCap + 1u] = '\n';
                line[kLineCap + 2u] = '\0';
                out(ctx, line);
                n = 0;
            }
            line[n++] = *p;
            continue;
        }
        line[n] = '\r';
        line[n + 1u] = '\n';
        line[n + 2u] = '\0';
        out(ctx, line);
        n = 0u;
        if (*p == '\0') break;
    }
}

VOID EmitOne(DaguMonPrintFn out, VOID *ctx, const CHAR8 *text)
{
    if (out == nullptr || text == nullptr) return;
    CHAR8 line[kLineCap + 3];
    UINTN n = DaguMonCopyText(line, kLineCap + 1u, text) ? DaguMonStrLen(text) : (kLineCap + 1u);
    if (n > kLineCap) n = kLineCap;
    line[n] = '\r';
    line[n + 1u] = '\n';
    line[n + 2u] = '\0';
    out(ctx, line);
}

/* 拼 "…next=<n> lost=<n> len=<n> source=<s>" 一行。 */
UINTN FormatLogHeader(CHAR8 *buf, UINTN cap, const CHAR8 *source, UINT64 next, UINT64 lost,
                      UINTN len)
{
    UINTN pos = DaguMonAppendText(buf, cap, 0u, "next=");
    pos = DaguMonAppendU64(buf, cap, pos, next);
    pos = DaguMonAppendText(buf, cap, pos, " lost=");
    pos = DaguMonAppendU64(buf, cap, pos, lost);
    pos = DaguMonAppendText(buf, cap, pos, " len=");
    pos = DaguMonAppendU64(buf, cap, pos, static_cast<UINT64>(len));
    pos = DaguMonAppendText(buf, cap, pos, " source=");
    return DaguMonAppendText(buf, cap, pos, source);
}

BOOL IsAllToken(const CHAR8 *tok, UINTN len)
{
    if (len == 3u) {
        return (UpperAscii(tok[0]) == 'A' && UpperAscii(tok[1]) == 'L' && UpperAscii(tok[2]) == 'L');
    }
    return (len == 1u && tok[0] == '*');
}

VOID PrintHelp(DaguMonPrintFn out, VOID *ctx)
{
    out(ctx, "[mon] commands: mon.list [prefix] | mon.read [query] | mon.logs |\r\n");
    out(ctx, "[mon]           mon.log [src] [cursor|tail] [max] | mon.help\r\n");
    out(ctx, "[mon]           mon.mask [group|all] [mask] | mon.write <path> <value>\r\n");
    out(ctx, "[mon] nodes: path[\\tgroup[\\tunit[\\tvalue]]; levels 1=basic 2=detail 4=debug\r\n");
}

} /* namespace */

extern "C" INT32 dagu_mon_parse_log_args(const CHAR8 *args, CHAR8 *source, UINTN source_cap,
                                         UINT64 *cursor, UINTN *max_len)
{
    if (source == nullptr || source_cap == 0u || cursor == nullptr || max_len == nullptr) {
        return DAGU_MON_EINVAL;
    }
    (VOID)DaguMonCopyText(source, source_cap, "klog");
    *cursor = DAGU_LOG_CURSOR_TAIL;
    *max_len = 8192u;

    const CHAR8 *p = SkipSpaces(args);
    if (*p == '\0') return DAGU_MON_OK;

    UINTN len = TokenLen(p);
    CHAR8 tok[24];
    CopyToken(p, len, tok, sizeof(tok));
    (VOID)DaguMonCopyText(source, source_cap, tok);

    p = SkipSpaces(p + len);
    if (*p == '\0') return DAGU_MON_OK;

    len = TokenLen(p);
    CopyToken(p, len, tok, sizeof(tok));
    if (!TokenEq(tok, DaguMonStrLen(tok), "tail")) {
        UINT64 value = 0u;
        if (!DaguMonParseU64(tok, &value)) return DAGU_MON_EINVAL;
        *cursor = value;
    }

    p = SkipSpaces(p + len);
    if (*p == '\0') return DAGU_MON_OK;

    len = TokenLen(p);
    CopyToken(p, len, tok, sizeof(tok));
    UINT64 maxValue = 0u;
    if (!DaguMonParseU64(tok, &maxValue) || maxValue == 0u) return DAGU_MON_EINVAL;
    if (maxValue > static_cast<UINT64>(kLogChunkCap)) maxValue = static_cast<UINT64>(kLogChunkCap);
    *max_len = static_cast<UINTN>(maxValue);
    return DAGU_MON_OK;
}

extern "C" VOID dagu_mon_init(VOID)
{
    if (__atomic_exchange_n(&gMonInited, 1u, __ATOMIC_ACQ_REL) != 0u) return;
    dagu_log_hub_init();          /* 内建 "klog" 日志源（私有游标） */
    dagu_sys_providers_register(); /* sys.* / cpu.* / mem.* */
    dagu_mon_sysctl_init();       /* 三个固定 runtime OID（host 上为空实现） */
}

extern "C" BOOL dagu_mon_handle_command(const CHAR8 *raw, DaguMonPrintFn out, VOID *ctx)
{
    if (raw == nullptr || out == nullptr) return false;

    const CHAR8 *p = SkipSpaces(raw);
    const UINTN len = TokenLen(p);
    if (len < 5u) return false;
    /* 只认领 `mon.` 前缀。 */
    if (UpperAscii(p[0]) != 'M' || UpperAscii(p[1]) != 'O' || UpperAscii(p[2]) != 'N' ||
        p[3] != '.') {
        return false;
    }

    const CHAR8 *args = SkipSpaces(p + len);
    CHAR8 arg[64];

    if (TokenEq(p, len, "mon.list")) {
        UINTN alen = TokenLen(args);
        CopyToken(args, alen, arg, sizeof(arg));
        if (!Claim()) {
            out(ctx, "[mon] busy\r\n");
            return true;
        }
        (VOID)dagu_mon_list((arg[0] != '\0') ? arg : nullptr, gConsoleBuf, kConsoleBufCap);
        EmitBlock(out, ctx, gConsoleBuf);
        Release();
        return true;
    }

    if (TokenEq(p, len, "mon.read")) {
        UINTN alen = TokenLen(args);
        CopyToken(args, alen, arg, sizeof(arg));
        if (!Claim()) {
            out(ctx, "[mon] busy\r\n");
            return true;
        }
        (VOID)dagu_mon_read((arg[0] != '\0') ? arg : nullptr, gConsoleBuf, kConsoleBufCap);
        EmitBlock(out, ctx, gConsoleBuf);
        Release();
        return true;
    }

    if (TokenEq(p, len, "mon.logs")) {
        if (!Claim()) {
            out(ctx, "[mon] busy\r\n");
            return true;
        }
        (VOID)dagu_mon_log_list(gConsoleBuf, kConsoleBufCap);
        EmitBlock(out, ctx, gConsoleBuf);
        Release();
        return true;
    }

    if (TokenEq(p, len, "mon.log")) {
        CHAR8 source[DAGU_MON_MAX_NAME];
        UINT64 cursor = DAGU_LOG_CURSOR_TAIL;
        UINTN maxLen = 8192u;
        const INT32 rc = dagu_mon_parse_log_args(args, source, sizeof(source), &cursor, &maxLen);
        if (rc != DAGU_MON_OK) {
            EmitOne(out, ctx, "[mon] bad args (mon.log [src] [cursor|tail] [max])");
            return true;
        }
        if (!Claim()) {
            out(ctx, "[mon] busy\r\n");
            return true;
        }
        UINT64 next = 0u;
        UINT64 lost = 0u;
        UINTN got = 0u;
        const UINTN bodyCap = (maxLen < kConsoleBufCap - 128u) ? maxLen : (kConsoleBufCap - 128u);
        const INT32 lr =
            dagu_mon_log_read(source, cursor, gConsoleBuf, bodyCap, &next, &lost, &got);
        if (lr == DAGU_MON_ENOENT) {
            Release();
            EmitOne(out, ctx, "[mon] no such log source");
            return true;
        }
        if (lr == DAGU_MON_ENODEV) {
            Release();
            EmitOne(out, ctx, "[mon] log source unavailable (kernel ring not ready)");
            return true;
        }
        if (lr != DAGU_MON_OK) {
            Release();
            EmitOne(out, ctx, "[mon] log read failed");
            return true;
        }
        CHAR8 header[96];
        (VOID)FormatLogHeader(header, sizeof(header), source, next, lost, got);
        EmitOne(out, ctx, header);
        EmitBlock(out, ctx, gConsoleBuf);
        Release();
        return true;
    }

    if (TokenEq(p, len, "mon.write")) {
        const UINTN plen = TokenLen(args);
        CHAR8 path[64];
        CopyToken(args, plen, path, sizeof(path));
        const CHAR8 *value = SkipSpaces(args + plen);
        if (path[0] == '\0' || *value == '\0') {
            EmitOne(out, ctx, "[mon] usage: mon.write <path> <value>");
            return true;
        }
        const INT32 rc = dagu_mon_write(path, value, DaguMonStrLen(value));
        CHAR8 msg[192];
        UINTN mp = DaguMonAppendText(msg, sizeof(msg), 0u, "[mon] write ");
        mp = DaguMonAppendText(msg, sizeof(msg), mp, path);
        if (rc == DAGU_MON_OK) {
            (VOID)DaguMonAppendText(msg, sizeof(msg), mp, " ok");
        } else {
            mp = DaguMonAppendText(msg, sizeof(msg), mp, " failed rc=");
            (VOID)DaguMonAppendI64(msg, sizeof(msg), mp, static_cast<INT64>(rc));
        }
        EmitOne(out, ctx, msg);
        return true;
    }

    if (TokenEq(p, len, "mon.mask")) {
        const UINTN alen = TokenLen(args);
        CHAR8 first[32];
        CopyToken(args, alen, first, sizeof(first));
        const CHAR8 *rest = SkipSpaces(args + alen);
        const UINTN rlen = TokenLen(rest);
        CHAR8 second[32];
        CopyToken(rest, rlen, second, sizeof(second));

        if (alen == 0u) {
            /* 无参数：打印全部 group 掩码。 */
            if (!Claim()) {
                out(ctx, "[mon] busy\r\n");
                return true;
            }
            (VOID)dagu_mon_format_masks(gConsoleBuf, kConsoleBufCap);
            EmitBlock(out, ctx, gConsoleBuf);
            Release();
            return true;
        }
        if (rlen == 0u) {
            /* 一个参数：查询该 group（all 或 * 打印全部）。 */
            if (IsAllToken(first, alen)) {
                if (!Claim()) {
                    out(ctx, "[mon] busy\r\n");
                    return true;
                }
                (VOID)dagu_mon_format_masks(gConsoleBuf, kConsoleBufCap);
                EmitBlock(out, ctx, gConsoleBuf);
                Release();
                return true;
            }
            CHAR8 msg[96];
            UINTN mp = DaguMonAppendText(msg, sizeof(msg), 0u, first);
            mp = DaguMonAppendChar(msg, sizeof(msg), mp, '=');
            mp = DaguMonAppendHex(msg, sizeof(msg), mp, dagu_mon_get_mask(first));
            EmitOne(out, ctx, msg);
            return true;
        }
        UINT64 mask = 0u;
        if (!DaguMonParseU64(second, &mask)) {
            EmitOne(out, ctx, "[mon] bad mask (hex like 0x3 or decimal)");
            return true;
        }
        if (!dagu_mon_set_mask(first, static_cast<UINT32>(mask))) {
            EmitOne(out, ctx, "[mon] mask table full");
            return true;
        }
        CHAR8 msg[128];
        UINTN mp = DaguMonAppendText(msg, sizeof(msg), 0u, "[mon] mask ");
        mp = DaguMonAppendText(msg, sizeof(msg), mp, first);
        mp = DaguMonAppendChar(msg, sizeof(msg), mp, '=');
        mp = DaguMonAppendHex(msg, sizeof(msg), mp, static_cast<UINT32>(mask) & DAGU_MON_LVL_ALL);
        EmitOne(out, ctx, msg);
        return true;
    }

    if (TokenEq(p, len, "mon.help") || TokenEq(p, len, "mon")) {
        PrintHelp(out, ctx);
        return true;
    }

    EmitOne(out, ctx, "[mon] unknown command (try mon.help)");
    return true;
}

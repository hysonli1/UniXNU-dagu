/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* `hwmon.*` 控制台命令族 + hw_mon_init（HWMonitor v3 export）。
 *
 * 命令：
 *   hwmon.list [prefix]                 节点目录（TSV: path group unit kind perms level enabled）
 *   hwmon.read [query]                  节点快照（TSV: path group unit value），query 支持前缀
 *   hwmon.logs                          日志源列表
 *   hwmon.log [src] [cursor|tail] [max] 增量读日志（缺省 klog tail 8192）
 *   hwmon.mask [group|all] [mask]       group 掩码
 *   hwmon.write <path> <value>          写节点
 *   hwmon.help
 */
#include "HwMonConsole.h"

#include "../HWMonitor.h"
#include "../core/HwMonLogHub.h"
#include "../core/HwMonRegistry.h"
#include "../core/HwMonText.h"
#include "../providers/HwMonSysProviders.h"
#include "HwMonSysctl.h"

namespace {

/* 控制台的一块静态工作区（128 节点满量约 35 KiB，这里截断并如实说明）。 */
constexpr UINTN kConsoleBufCap = 32u * 1024u;
constexpr UINTN kLogChunkCap = 64u * 1024u;
constexpr UINTN kLineCap = 512u;

CHAR8 gConsoleBuf[kConsoleBufCap];
UINT32 gConsoleBusy;
UINT32 gHwMonInited;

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
VOID EmitBlock(HwMonPrintFn out, VOID *ctx, const CHAR8 *text)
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

VOID EmitOne(HwMonPrintFn out, VOID *ctx, const CHAR8 *text)
{
    if (out == nullptr || text == nullptr) return;
    CHAR8 line[kLineCap + 3];
    UINTN n = HwMonCopyText(line, kLineCap + 1u, text) ? HwMonStrLen(text) : (kLineCap + 1u);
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
    UINTN pos = HwMonAppendText(buf, cap, 0u, "next=");
    pos = HwMonAppendU64(buf, cap, pos, next);
    pos = HwMonAppendText(buf, cap, pos, " lost=");
    pos = HwMonAppendU64(buf, cap, pos, lost);
    pos = HwMonAppendText(buf, cap, pos, " len=");
    pos = HwMonAppendU64(buf, cap, pos, static_cast<UINT64>(len));
    pos = HwMonAppendText(buf, cap, pos, " source=");
    return HwMonAppendText(buf, cap, pos, source);
}

BOOL IsAllToken(const CHAR8 *tok, UINTN len)
{
    if (len == 3u) {
        return (UpperAscii(tok[0]) == 'A' && UpperAscii(tok[1]) == 'L' && UpperAscii(tok[2]) == 'L');
    }
    return (len == 1u && tok[0] == '*');
}

VOID PrintHelp(HwMonPrintFn out, VOID *ctx)
{
    out(ctx, "[hwmon] commands: hwmon.list [prefix] | hwmon.read [query] | hwmon.logs |\r\n");
    out(ctx, "[hwmon]           hwmon.log [src] [cursor|tail] [max] | hwmon.help\r\n");
    out(ctx, "[hwmon]           hwmon.mask [group|all] [mask] | hwmon.write <path> <value>\r\n");
    out(ctx, "[hwmon] nodes: path[\\tgroup[\\tunit[\\tvalue]]; levels 1=basic 2=detail 4=debug\r\n");
}

/* 只认领 `hwmon.` 前缀（大小写不敏感）：返回指令名长度，0 = 不认识。 */
UINTN ClaimPrefix(const CHAR8 *p, UINTN len)
{
    static const CHAR8 kPrefix[6] = {'h', 'w', 'm', 'o', 'n', '.'};
    if (len < 7u) return 0u;
    for (UINTN i = 0; i < 6u; ++i) {
        if (UpperAscii(p[i]) != UpperAscii(kPrefix[i])) return 0u;
    }
    return len;
}

} /* namespace */

extern "C" INT32 hw_mon_parse_log_args(const CHAR8 *args, CHAR8 *source, UINTN source_cap,
                                       UINT64 *cursor, UINTN *max_len)
{
    if (source == nullptr || source_cap == 0u || cursor == nullptr || max_len == nullptr) {
        return HW_MON_EINVAL;
    }
    (VOID)HwMonCopyText(source, source_cap, "klog");
    *cursor = HW_MON_LOG_CURSOR_TAIL;
    *max_len = 8192u;

    const CHAR8 *p = SkipSpaces(args);
    if (*p == '\0') return HW_MON_OK;

    UINTN len = TokenLen(p);
    CHAR8 tok[HW_MON_MAX_NAME + 8u];
    CopyToken(p, len, tok, sizeof(tok));
    (VOID)HwMonCopyText(source, source_cap, tok);

    p = SkipSpaces(p + len);
    if (*p == '\0') return HW_MON_OK;

    len = TokenLen(p);
    CopyToken(p, len, tok, sizeof(tok));
    if (!TokenEq(tok, HwMonStrLen(tok), "tail")) {
        UINT64 value = 0u;
        if (!HwMonParseU64(tok, &value)) return HW_MON_EINVAL;
        *cursor = value;
    }

    p = SkipSpaces(p + len);
    if (*p == '\0') return HW_MON_OK;

    len = TokenLen(p);
    CopyToken(p, len, tok, sizeof(tok));
    UINT64 maxValue = 0u;
    if (!HwMonParseU64(tok, &maxValue) || maxValue == 0u) return HW_MON_EINVAL;
    if (maxValue > static_cast<UINT64>(kLogChunkCap)) maxValue = static_cast<UINT64>(kLogChunkCap);
    *max_len = static_cast<UINTN>(maxValue);
    return HW_MON_OK;
}

extern "C" VOID hw_mon_init(VOID)
{
    if (__atomic_exchange_n(&gHwMonInited, 1u, __ATOMIC_ACQ_REL) != 0u) return;
    hw_mon_log_hub_init();          /* 内建 "klog" 日志源（私有游标） */
    hw_mon_sys_providers_register(); /* sys.* / cpu.* / mem.* */
    hw_mon_sysctl_init();           /* 五个固定 runtime OID（host 上为空实现） */
}

extern "C" BOOL hw_mon_handle_command(const CHAR8 *raw, HwMonPrintFn out, VOID *ctx)
{
    if (raw == nullptr || out == nullptr) return false;

    const CHAR8 *p = SkipSpaces(raw);
    const UINTN len = TokenLen(p);
    if (ClaimPrefix(p, len) == 0u) {
        /* 允许裸 `hwmon` 当 help。 */
        return TokenEq(p, len, "hwmon") ? (PrintHelp(out, ctx), true) : false;
    }

    const CHAR8 *args = SkipSpaces(p + len);
    CHAR8 arg[HW_MON_MAX_PATH + 16u];

    if (TokenEq(p, len, "hwmon.list")) {
        UINTN alen = TokenLen(args);
        CopyToken(args, alen, arg, sizeof(arg));
        if (!Claim()) {
            out(ctx, "[hwmon] busy\r\n");
            return true;
        }
        (VOID)hw_mon_list((arg[0] != '\0') ? arg : nullptr, gConsoleBuf, kConsoleBufCap);
        EmitBlock(out, ctx, gConsoleBuf);
        Release();
        return true;
    }

    if (TokenEq(p, len, "hwmon.read")) {
        UINTN alen = TokenLen(args);
        CopyToken(args, alen, arg, sizeof(arg));
        if (!Claim()) {
            out(ctx, "[hwmon] busy\r\n");
            return true;
        }
        (VOID)hw_mon_read((arg[0] != '\0') ? arg : nullptr, gConsoleBuf, kConsoleBufCap);
        EmitBlock(out, ctx, gConsoleBuf);
        Release();
        return true;
    }

    if (TokenEq(p, len, "hwmon.logs")) {
        if (!Claim()) {
            out(ctx, "[hwmon] busy\r\n");
            return true;
        }
        (VOID)hw_mon_log_list(gConsoleBuf, kConsoleBufCap);
        EmitBlock(out, ctx, gConsoleBuf);
        Release();
        return true;
    }

    if (TokenEq(p, len, "hwmon.log")) {
        CHAR8 source[HW_MON_MAX_NAME];
        UINT64 cursor = HW_MON_LOG_CURSOR_TAIL;
        UINTN maxLen = 8192u;
        const INT32 rc = hw_mon_parse_log_args(args, source, sizeof(source), &cursor, &maxLen);
        if (rc != HW_MON_OK) {
            EmitOne(out, ctx, "[hwmon] bad args (hwmon.log [src] [cursor|tail] [max])");
            return true;
        }
        if (!Claim()) {
            out(ctx, "[hwmon] busy\r\n");
            return true;
        }
        UINT64 next = 0u;
        UINT64 lost = 0u;
        UINTN got = 0u;
        const UINTN bodyCap = (maxLen < kConsoleBufCap - 128u) ? maxLen : (kConsoleBufCap - 128u);
        const INT32 lr = hw_mon_log_read(source, cursor, gConsoleBuf, bodyCap, &next, &lost, &got);
        if (lr == HW_MON_ENOENT) {
            Release();
            EmitOne(out, ctx, "[hwmon] no such log source");
            return true;
        }
        if (lr == HW_MON_ENODEV) {
            Release();
            EmitOne(out, ctx, "[hwmon] log source unavailable (kernel ring not ready)");
            return true;
        }
        if (lr != HW_MON_OK) {
            Release();
            EmitOne(out, ctx, "[hwmon] log read failed");
            return true;
        }
        CHAR8 header[96];
        (VOID)FormatLogHeader(header, sizeof(header), source, next, lost, got);
        EmitOne(out, ctx, header);
        EmitBlock(out, ctx, gConsoleBuf);
        Release();
        return true;
    }

    if (TokenEq(p, len, "hwmon.write")) {
        const UINTN plen = TokenLen(args);
        CHAR8 path[HW_MON_MAX_PATH + 16u];
        CopyToken(args, plen, path, sizeof(path));
        const CHAR8 *value = SkipSpaces(args + plen);
        if (path[0] == '\0' || *value == '\0') {
            EmitOne(out, ctx, "[hwmon] usage: hwmon.write <path> <value>");
            return true;
        }
        const INT32 rc = hw_mon_write(path, value, HwMonStrLen(value));
        CHAR8 msg[192];
        UINTN mp = HwMonAppendText(msg, sizeof(msg), 0u, "[hwmon] write ");
        mp = HwMonAppendText(msg, sizeof(msg), mp, path);
        if (rc == HW_MON_OK) {
            (VOID)HwMonAppendText(msg, sizeof(msg), mp, " ok");
        } else {
            mp = HwMonAppendText(msg, sizeof(msg), mp, " failed rc=");
            (VOID)HwMonAppendI64(msg, sizeof(msg), mp, static_cast<INT64>(rc));
        }
        EmitOne(out, ctx, msg);
        return true;
    }

    if (TokenEq(p, len, "hwmon.mask")) {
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
                out(ctx, "[hwmon] busy\r\n");
                return true;
            }
            (VOID)hw_mon_format_masks(gConsoleBuf, kConsoleBufCap);
            EmitBlock(out, ctx, gConsoleBuf);
            Release();
            return true;
        }
        if (rlen == 0u) {
            /* 一个参数：查询该 group（all 或 * 打印全部）。 */
            if (IsAllToken(first, alen)) {
                if (!Claim()) {
                    out(ctx, "[hwmon] busy\r\n");
                    return true;
                }
                (VOID)hw_mon_format_masks(gConsoleBuf, kConsoleBufCap);
                EmitBlock(out, ctx, gConsoleBuf);
                Release();
                return true;
            }
            CHAR8 msg[96];
            UINTN mp = HwMonAppendText(msg, sizeof(msg), 0u, first);
            mp = HwMonAppendChar(msg, sizeof(msg), mp, '=');
            mp = HwMonAppendHex(msg, sizeof(msg), mp, hw_mon_get_mask(first));
            EmitOne(out, ctx, msg);
            return true;
        }
        UINT64 mask = 0u;
        if (!HwMonParseU64(second, &mask)) {
            EmitOne(out, ctx, "[hwmon] bad mask (hex like 0x3 or decimal)");
            return true;
        }
        if (!hw_mon_set_mask(first, static_cast<UINT32>(mask))) {
            EmitOne(out, ctx, "[hwmon] mask table full");
            return true;
        }
        CHAR8 msg[128];
        UINTN mp = HwMonAppendText(msg, sizeof(msg), 0u, "[hwmon] mask ");
        mp = HwMonAppendText(msg, sizeof(msg), mp, first);
        mp = HwMonAppendChar(msg, sizeof(msg), mp, '=');
        mp = HwMonAppendHex(msg, sizeof(msg), mp,
                            static_cast<UINT32>(mask) & HW_MON_LVL_ALL);
        EmitOne(out, ctx, msg);
        return true;
    }

    if (TokenEq(p, len, "hwmon.help")) {
        PrintHelp(out, ctx);
        return true;
    }

    EmitOne(out, ctx, "[hwmon] unknown command (try hwmon.help)");
    return true;
}

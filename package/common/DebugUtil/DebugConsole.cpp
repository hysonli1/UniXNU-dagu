/*
 * DebugConsole.cpp — DebugUtil 运行期热控命令解析器
 *
 * 设计要点：
 *   - 与 USB CDC 完全解耦：只通过 OutFn 回调写回文本，不依赖任何 USB 头文件；
 *   - 零 libc 字符串依赖（自备轻量解析），内核 freestanding 与 host 测试均可直接编译；
 *   - 命令与 boot-arg 风格完全一致：
 *       log.level <module> <v|d|i|w|e> <mask>
 *       log.status [module]
 *       log.list <module>
 *       log.enable <0|1>
 *       log.screen <0|1>
 *       log.help
 *       trace.on | trace.off | trace.clear | trace.status
 *       trace.dump [N] | trace.dump <firstSeq> <count> | trace.help
 *
 * trace.* 是 DebugTrace（v2：4096 槽 × 40 B = 160 KiB 静态环形事件流）的热控入口：
 *   打开打点 → 复现 → trace.dump 取回带时间戳的事件序列；
 *   一次应答装不下时用 trace.dump <firstSeq> <count> 分页取定宽 E 行（host 侧脚本解码）。
 */
#include "DebugUtil/DebugUtil.h"
#include "DebugUtil/DebugTrace.h"

#if defined(DEBUGUTIL_HOSTED)
#include <cstdio>
#else
extern "C" int snprintf(char *str, size_t size, const char *fmt, ...)
    DEBUGUTIL_PRINTFLIKE(3, 4);
#endif

namespace {

static CHAR8 ToLowerAscii(CHAR8 c)
{
    if (c >= 'A' && c <= 'Z') {
        return static_cast<CHAR8>(c - 'A' + 'a');
    }
    return c;
}

static bool IsSpace(CHAR8 c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

static bool StrEqNoCase(const CHAR8 *a, const CHAR8 *b)
{
    if (a == NULL || b == NULL) {
        return false;
    }
    while (*a != '\0' && *b != '\0') {
        if (ToLowerAscii(*a) != ToLowerAscii(*b)) {
            return false;
        }
        ++a;
        ++b;
    }
    return (*a == '\0' && *b == '\0');
}

/* 从 *cursor 提取下一个以空白分隔的 token，写入 dst[dstCap] */
static bool NextToken(const CHAR8 **cursor, CHAR8 *dst, UINTN dstCap)
{
    const CHAR8 *p = *cursor;
    while (*p != '\0' && IsSpace(*p)) {
        ++p;
    }
    if (*p == '\0') {
        *cursor = p;
        return false;
    }
    UINTN n = 0;
    while (*p != '\0' && !IsSpace(*p)) {
        if (n + 1 < dstCap) {
            dst[n++] = *p;
        }
        ++p;
    }
    if (dstCap > 0) {
        dst[n] = '\0';
    }
    *cursor = p;
    return true;
}

static bool ParseModule(const CHAR8 *name, ModuleTag *outMod)
{
    for (UINT32 m = 0; m < static_cast<UINT32>(MODULE_MAX); ++m) {
        const ModuleTag mod = static_cast<ModuleTag>(m);
        const DebugUtil::ModuleMeta *meta = DebugUtil::GetModuleMeta(mod);
        if (meta == NULL) {
            continue;
        }
        if (StrEqNoCase(name, meta->argName) || StrEqNoCase(name, meta->name)) {
            *outMod = mod;
            return true;
        }
    }
    return false;
}

static bool ParseLevel(const CHAR8 *tok, LevelIdx *outLvl)
{
    if (tok == NULL || tok[0] == '\0' || tok[1] != '\0') {
        return false;
    }
    switch (ToLowerAscii(tok[0])) {
        case 'v': *outLvl = LVL_V; return true;
        case 'd': *outLvl = LVL_D; return true;
        case 'i': *outLvl = LVL_I; return true;
        case 'w': *outLvl = LVL_W; return true;
        case 'e': *outLvl = LVL_E; return true;
        default:  return false;
    }
}

static CHAR8 LevelChar(LevelIdx lvl)
{
    static const CHAR8 kChars[LVL_COUNT] = { 'v', 'd', 'i', 'w', 'e' };
    return (static_cast<UINT32>(lvl) < static_cast<UINT32>(LVL_COUNT)) ? kChars[lvl] : '?';
}

/* 支持 0x... 十六进制、十进制，以及便捷别名 all / none */
static bool ParseMask64(const CHAR8 *tok, UINT64 *outVal)
{
    if (tok == NULL || tok[0] == '\0') {
        return false;
    }
    if (StrEqNoCase(tok, "all")) {
        *outVal = MASK_SUB_ALL;
        return true;
    }
    if (StrEqNoCase(tok, "none")) {
        *outVal = MASK_SUB_NONE;
        return true;
    }

    UINT32 base = 10u;
    const CHAR8 *p = tok;
    if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) {
        base = 16u;
        p += 2;
    }
    if (*p == '\0') {
        return false;
    }

    UINT64 val = 0ULL;
    while (*p != '\0') {
        UINT32 digit = 0;
        const CHAR8 c = *p++;
        if (c >= '0' && c <= '9') {
            digit = static_cast<UINT32>(c - '0');
        } else if (base == 16u && c >= 'a' && c <= 'f') {
            digit = static_cast<UINT32>(c - 'a' + 10);
        } else if (base == 16u && c >= 'A' && c <= 'F') {
            digit = static_cast<UINT32>(c - 'A' + 10);
        } else {
            return false;
        }
        val = val * base + digit;
    }
    *outVal = val;
    return true;
}

static VOID Emit(DebugUtil::OutFn out, VOID *ctx, const CHAR8 *s)
{
    if (out != NULL && s != NULL) {
        out(ctx, s);
    }
}

static VOID PrintModuleStatus(DebugUtil::OutFn out, VOID *ctx, ModuleTag mod)
{
    const DebugUtil::ModuleMeta *meta = DebugUtil::GetModuleMeta(mod);
    if (meta == NULL) {
        return;
    }
    CHAR8 buf[256];
    snprintf(buf, sizeof(buf),
             "  %-8s v=0x%llx d=0x%llx i=0x%llx w=0x%llx e=0x%llx\n",
             meta->argName,
             static_cast<unsigned long long>(DebugUtil::GetMask(mod, LVL_V)),
             static_cast<unsigned long long>(DebugUtil::GetMask(mod, LVL_D)),
             static_cast<unsigned long long>(DebugUtil::GetMask(mod, LVL_I)),
             static_cast<unsigned long long>(DebugUtil::GetMask(mod, LVL_W)),
             static_cast<unsigned long long>(DebugUtil::GetMask(mod, LVL_E)));
    Emit(out, ctx, buf);
}

static VOID PrintHelp(DebugUtil::OutFn out, VOID *ctx)
{
    Emit(out, ctx,
         "log commands:\n"
         "  log.level <module> <v|d|i|w|e> <hex64|all|none>\n"
         "  log.status [module]\n"
         "  log.list <module>\n"
         "  log.enable <0|1>\n"
         "  log.screen <0|1>\n");
}

static VOID PrintTraceHelp(DebugUtil::OutFn out, VOID *ctx)
{
    Emit(out, ctx,
         "trace commands:\n"
         "  trace.on                 enable the trace ring\n"
         "  trace.off                disable (keeps the ring contents)\n"
         "  trace.clear              drop all recorded events\n"
         "  trace.status             show v/enabled/cap/count/total/lost/dropped/freq\n"
         "  trace.dump [N]           human-readable, up to N events (default 64)\n"
         "  trace.dump <first> <cnt> machine page: fixed-width E lines + CRC (cnt <= 160)\n"
         "  trace.help\n");
}

} /* namespace */

bool DebugUtil::HandleCommand(const CHAR8 *line, OutFn out, VOID *ctx)
{
    if (line == NULL) {
        return false;
    }

    const CHAR8 *cur = line;
    CHAR8 cmd[64];
    if (!NextToken(&cur, cmd, sizeof(cmd))) {
        return false;
    }

    /* trace.* 与 log.* 共用本入口：先分发 trace，命不中就继续走 log 判定。
     * DebugTrace 是 160 KiB 静态环形事件流，与文本日志的 log.* 互为补充。 */
    if (ToLowerAscii(cmd[0]) == 't' &&
        ToLowerAscii(cmd[1]) == 'r' &&
        ToLowerAscii(cmd[2]) == 'a' &&
        ToLowerAscii(cmd[3]) == 'c' &&
        ToLowerAscii(cmd[4]) == 'e' &&
        cmd[5] == '.') {
        if (StrEqNoCase(cmd, "trace.help")) {
            PrintTraceHelp(out, ctx);
            return true;
        }

        if (StrEqNoCase(cmd, "trace.on")) {
            DebugTrace::Enable(true);
            Emit(out, ctx, "[trace] ok: enabled=1\n");
            return true;
        }

        if (StrEqNoCase(cmd, "trace.off")) {
            DebugTrace::Enable(false);
            Emit(out, ctx, "[trace] ok: enabled=0\n");
            return true;
        }

        if (StrEqNoCase(cmd, "trace.clear")) {
            DebugTrace::Clear();
            Emit(out, ctx, "[trace] ok: cleared\n");
            return true;
        }

        if (StrEqNoCase(cmd, "trace.status")) {
            CHAR8 buf[192];
            snprintf(buf, sizeof(buf),
                     "[trace] v=2 enabled=%u cap=%u count=%u total=%u lost=%u dropped=%u "
                     "freq=%llu\n",
                     DebugTrace::IsEnabled() ? 1u : 0u,
                     kTraceCapacity,
                     DebugTrace::GetTotalCount(),
                     DebugTrace::GetTotalRecorded(),
                     DebugTrace::GetLostCount(),
                     DebugTrace::GetDroppedCount(),
                     static_cast<unsigned long long>(DebugTrace::TicksFreq()));
            Emit(out, ctx, buf);
            return true;
        }

        if (StrEqNoCase(cmd, "trace.dump")) {
            /* 两种形态：
             *   trace.dump [N]                —— v1 人读格式（#seq +us MOD::sub ev=...）
             *   trace.dump <firstSeq> <count> —— v2 定宽分页（E 行 + CRC16），给脚本解码
             * 第一个 token 后面的第二个 token 决定形态：有第二个参数才走分页。 */
            UINT32 maxEntries = 64u;
            CHAR8  nTok[32];
            if (NextToken(&cur, nTok, sizeof(nTok))) {
                UINT64 val = 0ULL;
                if (!ParseMask64(nTok, &val) || val == 0ULL) {
                    Emit(out, ctx,
                         "[trace] usage: trace.dump [N] | trace.dump <first> <count>\n");
                    return true;
                }

                CHAR8 cTok[32];
                if (NextToken(&cur, cTok, sizeof(cTok))) {
                    UINT64 cnt = 0ULL;
                    if (!ParseMask64(cTok, &cnt) || cnt == 0ULL) {
                        Emit(out, ctx,
                             "[trace] usage: trace.dump <first> <count>  (count = 1..160)\n");
                        return true;
                    }
                    UINT32 count = (cnt > static_cast<UINT64>(kTracePageMax))
                                       ? kTracePageMax
                                       : static_cast<UINT32>(cnt);
                    /* seq 是 UINT32：超出范围的第一条直接饱和，DumpPage 对
                     * "first 比环里最新的还新" 的答案是空页（头 n=0 + 尾 crc=0xffff）。 */
                    const UINT32 firstSeq = (val > 0xFFFFFFFFULL)
                                                ? 0xFFFFFFFFu
                                                : static_cast<UINT32>(val);
                    DebugTrace::DumpPage(firstSeq, count, out, ctx);
                    return true;
                }

                maxEntries = (val > static_cast<UINT64>(kTraceCapacity))
                                 ? kTraceCapacity
                                 : static_cast<UINT32>(val);
            }
            DebugTrace::Dump(maxEntries, out, ctx);
            return true;
        }

        Emit(out, ctx, "[trace] unknown command (try trace.help)\n");
        return true;
    }

    /* 只接管 log.* 命令，其它命令交回调用方（如 USB 的 stats / shot / reboot） */
    if (!(ToLowerAscii(cmd[0]) == 'l' &&
          ToLowerAscii(cmd[1]) == 'o' &&
          ToLowerAscii(cmd[2]) == 'g' &&
          cmd[3] == '.')) {
        return false;
    }

    if (StrEqNoCase(cmd, "log.help")) {
        PrintHelp(out, ctx);
        return true;
    }

    if (StrEqNoCase(cmd, "log.status")) {
        CHAR8 modTok[64];
        CHAR8 buf[128];
        snprintf(buf, sizeof(buf),
                 "[log] enabled=%u screen=%u\n",
                 IsEnabled() ? 1u : 0u,
                 IsVideoConsoleActive() ? 1u : 0u);
        Emit(out, ctx, buf);

        if (NextToken(&cur, modTok, sizeof(modTok))) {
            ModuleTag mod = TAG_CORE;
            if (!ParseModule(modTok, &mod)) {
                Emit(out, ctx, "[log] err: unknown module\n");
                return true;
            }
            PrintModuleStatus(out, ctx, mod);
        } else {
            for (UINT32 m = 0; m < static_cast<UINT32>(MODULE_MAX); ++m) {
                PrintModuleStatus(out, ctx, static_cast<ModuleTag>(m));
            }
        }
        return true;
    }

    if (StrEqNoCase(cmd, "log.list")) {
        CHAR8 modTok[64];
        if (!NextToken(&cur, modTok, sizeof(modTok))) {
            Emit(out, ctx, "[log] usage: log.list <module>\n");
            return true;
        }
        ModuleTag mod = TAG_CORE;
        if (!ParseModule(modTok, &mod)) {
            Emit(out, ctx, "[log] err: unknown module\n");
            return true;
        }
        const ModuleMeta *meta = GetModuleMeta(mod);
        CHAR8 buf[160];
        snprintf(buf, sizeof(buf), "[log] %s (%s) sub-modules (%u):\n",
                 meta->name, meta->argName, meta->subCount);
        Emit(out, ctx, buf);
        for (UINT32 i = 0; i < meta->subCount; ++i) {
            const UINT32 bit = meta->subs[i].bit;
            snprintf(buf, sizeof(buf), "  [%2u] %-10s mask=0x%llx\n",
                     bit, meta->subs[i].name,
                     static_cast<unsigned long long>(1ULL << bit));
            Emit(out, ctx, buf);
        }
        return true;
    }

    if (StrEqNoCase(cmd, "log.level")) {
        CHAR8 modTok[64];
        CHAR8 lvlTok[16];
        CHAR8 maskTok[64];
        if (!NextToken(&cur, modTok, sizeof(modTok)) ||
            !NextToken(&cur, lvlTok, sizeof(lvlTok)) ||
            !NextToken(&cur, maskTok, sizeof(maskTok))) {
            Emit(out, ctx, "[log] usage: log.level <module> <v|d|i|w|e> <hex64|all|none>\n");
            return true;
        }

        ModuleTag mod = TAG_CORE;
        LevelIdx  lvl = LVL_I;
        UINT64    mask = 0ULL;
        if (!ParseModule(modTok, &mod)) {
            Emit(out, ctx, "[log] err: unknown module\n");
            return true;
        }
        if (!ParseLevel(lvlTok, &lvl)) {
            Emit(out, ctx, "[log] err: level must be v|d|i|w|e\n");
            return true;
        }
        if (!ParseMask64(maskTok, &mask)) {
            Emit(out, ctx, "[log] err: invalid mask\n");
            return true;
        }

        SetMask(mod, lvl, mask);
        CHAR8 buf[160];
        snprintf(buf, sizeof(buf), "[log] ok: %s.%c = 0x%llx\n",
                 GetModuleMeta(mod)->argName,
                 LevelChar(lvl),
                 static_cast<unsigned long long>(mask));
        Emit(out, ctx, buf);
        return true;
    }

    if (StrEqNoCase(cmd, "log.enable")) {
        CHAR8 valTok[32];
        UINT64 val = 0;
        if (!NextToken(&cur, valTok, sizeof(valTok)) || !ParseMask64(valTok, &val)) {
            Emit(out, ctx, "[log] usage: log.enable <0|1>\n");
            return true;
        }
        Enable(val != 0ULL);
        Emit(out, ctx, IsEnabled() ? "[log] ok: enabled=1\n" : "[log] ok: enabled=0\n");
        return true;
    }

    if (StrEqNoCase(cmd, "log.screen")) {
        CHAR8 valTok[32];
        UINT64 val = 0;
        if (!NextToken(&cur, valTok, sizeof(valTok)) || !ParseMask64(valTok, &val)) {
            Emit(out, ctx, "[log] usage: log.screen <0|1>\n");
            return true;
        }
        SetVideoConsole(val != 0ULL);
        Emit(out, ctx, IsVideoConsoleActive() ? "[log] ok: screen=1\n" : "[log] ok: screen=0\n");
        return true;
    }

    /* 未知的 log.* 子命令（例如 USB 自己的 log.on / log.off）交回调用方处理 */
    return false;
}

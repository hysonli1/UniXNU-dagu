/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* SysHookConsole.cpp —— USB 控制台的 `syshook.*` 命令族（package/core/SysHook/core）。
 *
 * 三条命令，全部只读：
 *   syshook.status    本次开机的挂载结果表（模式 + 每条 name/stage/status/skipped）
 *   syshook.sandbox   当前 OS Profile 给每个硬件角色的 NativeSandboxGrantProcess 串
 *   syshook.help      用法
 *
 * 为什么控制台要能看这些：`hook.<name>.stage/status` 是 DETAIL 级 HWMonitor 节点，默认掩码
 * 下不显示；而"某条 Hook 到底挂了没有"正是排障第一问（stage 1 = 源目录没带、5 = 成功、
 * 其它 = 失败）。syshook.status 让它在默认配置下也能一条命令看完，不必先改掩码。
 *
 * 输出是**定长缓冲**（`out/cap`）：写满就停，已写内容仍然以 NUL 结尾；返回 TRUE 表示
 * "这条命令我认领了"，与是否被截断无关。不分配、不缓存任何状态。
 */
#include "SysHook.h"
#include "core/SysHookManifest.h"

namespace {

const UINT32 kStageSuccess = 5u;
const UINT32 kStageSelfGated = 1u;

/* 行缓冲：每次只拼一行再整体追加，避免中途截断出半行。 */
struct HookOut {
    CHAR8 *buf;
    UINTN cap;
    UINTN pos;
};

VOID OutText(HookOut &out, const CHAR8 *text)
{
    (VOID)SysHookAppendStr(out.buf, out.cap, &out.pos, text);
}

VOID OutI32(HookOut &out, INT32 value)
{
    (VOID)SysHookAppendI32(out.buf, out.cap, &out.pos, value);
}

VOID OutU64(HookOut &out, UINT64 value)
{
    (VOID)SysHookAppendU64(out.buf, out.cap, &out.pos, value);
}

VOID OutLine(HookOut &out)
{
    OutText(out, "\r\n");
}

VOID PrintHelp(HookOut &out)
{
    OutText(out, "[syshook] syshook.status | syshook.sandbox | syshook.help");
    OutLine(out);
}

/* `syshook.status`：`mode` 说明用的是清单还是内置表，`failed` 只统计真失败
 * （stage 1 是源缺失的自门控跳过，不算失败；被 skip-list / boot-arg 挡下的也不在里面）。 */
VOID PrintStatus(HookOut &out)
{
    const UINTN count = SysHookMountRecordCount();
    UINTN i;
    UINTN failed = 0u;
    UINTN skipped = 0u;

    for (i = 0u; i < count; i++) {
        const CHAR8 *name = (const CHAR8 *)0;
        INT32 stage = 0;
        INT32 status = 0;
        BOOL wasSkipped = FALSE;

        if (!SysHookMountRecordAt(i, &name, &stage, &status, &wasSkipped)) {
            continue;
        }
        if (wasSkipped) {
            skipped++;
        } else if ((UINT32)stage != kStageSuccess && (UINT32)stage != kStageSelfGated) {
            failed++;
        }
    }

    OutText(out, "[syshook] mode=");
    OutText(out, SysHookMountMode());
    OutText(out, " records=");
    OutU64(out, (UINT64)count);
    OutText(out, " failed=");
    OutU64(out, (UINT64)failed);
    OutText(out, " skipped=");
    OutU64(out, (UINT64)skipped);
    OutLine(out);

    for (i = 0u; i < count; i++) {
        const CHAR8 *name = (const CHAR8 *)0;
        INT32 stage = 0;
        INT32 status = 0;
        BOOL wasSkipped = FALSE;

        if (!SysHookMountRecordAt(i, &name, &stage, &status, &wasSkipped)) {
            continue;
        }
        OutText(out, "  ");
        OutText(out, name);
        OutText(out, " stage=");
        OutI32(out, stage);
        OutText(out, " status=");
        OutI32(out, status);
        if (wasSkipped) {
            OutText(out, " skipped");
        }
        OutLine(out);
    }
}

/* 单行上限（字节，含前缀）。USB CDC 控制台会把超长整行丢掉（实机：gpu= 一行 ~480 B
 * 直接不显示），所以逗号分隔的进程串必须在逗号边界折行。80 B 对 5 个 role 的全部内容
 * 只多出几行，远小于 DaguBoardCmds 的 1024 B 缓冲。 */
const UINTN kSandboxLineWidth = 80u;

/* 追加 [text, text+len) 这一段（token 不是 NUL 结尾）。 */
VOID OutSpan(HookOut &out, const CHAR8 *text, UINTN len)
{
    UINTN i;

    for (i = 0u; i < len; i++) {
        (VOID)SysHookAppendChar(out.buf, out.cap, &out.pos, text[i]);
    }
}

/* `syshook.sandbox`：角色 → 进程串（NULL 打 "-"）。一条 role 一行起，放不下就在逗号
 * 边界折到续行（续行 = 4 空格 + 逗号，与被折内容对齐），这样每一行都短于控制台的丢弃
 * 阈值；列宽用真实写入位置算，缓冲写满时也不会算错。 */
VOID PrintSandbox(HookOut &out)
{
    static const CHAR8 *const names[SYSHOOK_ROLE_COUNT] = {
        "gpu", "backlight", "audio", "video", "sensors",
    };
    UINTN role;

    OutText(out, "[syshook] sandbox");
    OutLine(out);
    for (role = 0u; role < (UINTN)SYSHOOK_ROLE_COUNT; role++) {
        const CHAR8 *clients = dagu_syshook_sandbox_clients((SysHookSandboxRole)role);
        const CHAR8 *text = (clients != (const CHAR8 *)0) ? clients : "-";
        UINTN i = 0u;
        UINTN lineStart;

        lineStart = out.pos;   /* 列宽 = 从行首算起（含 "  role=" 前缀），与真实行长一致 */
        OutText(out, "  ");
        OutText(out, names[role]);
        OutText(out, "=");

        while (text[i] != (CHAR8)0) {
            const UINTN start = i;
            UINTN len;

            while (text[i] != (CHAR8)0 && text[i] != ',') {
                i++;
            }
            len = i - start;
            if (start != 0u) {
                /* 逗号跟着当前行；本行放不下就折行，续行先打 4 空格 + 逗号再打 token。 */
                if (out.pos - lineStart + 1u + len > kSandboxLineWidth) {
                    OutLine(out);
                    lineStart = out.pos;
                    OutText(out, "    ,");
                } else {
                    OutText(out, ",");
                }
            }
            OutSpan(out, text + start, len);
            if (text[i] == ',') {
                i++;
            }
        }
        OutLine(out);
    }
}

/* 取第一个空白之前的命令 token（控制台可能带参数/行尾）。 */
UINTN TokenLength(const CHAR8 *text)
{
    UINTN len = 0u;

    while (text[len] != (CHAR8)0 && text[len] != ' ' && text[len] != '\t' &&
           text[len] != '\r' && text[len] != '\n') {
        len++;
    }
    return len;
}

BOOL TokenIs(const CHAR8 *text, UINTN len, const CHAR8 *expected)
{
    const UINTN expectedLen = SysHookStrLen(expected);

    return len == expectedLen && SysHookStrNEqu(text, expected, expectedLen);
}

}  // namespace

extern "C" BOOL dagu_syshook_handle_command(const CHAR8 *cmd, CHAR8 *out, UINTN cap)
{
    const CHAR8 *token;
    UINTN tokenLen;
    HookOut sink;

    if (cmd == (const CHAR8 *)0 || out == (CHAR8 *)0 || cap == 0u) {
        return FALSE;
    }
    /* 只认领 `syshook.`；其余命令原样交给下一个 handler。 */
    if (!(cmd[0] == 's' && cmd[1] == 'y' && cmd[2] == 's' && cmd[3] == 'h' &&
          cmd[4] == 'o' && cmd[5] == 'o' && cmd[6] == 'k' && cmd[7] == '.')) {
        return FALSE;
    }
    token = cmd + 8u;
    tokenLen = TokenLength(token);

    out[0] = (CHAR8)0;
    sink.buf = out;
    sink.cap = cap;
    sink.pos = 0u;

    if (TokenIs(token, tokenLen, "status")) {
        PrintStatus(sink);
        return TRUE;
    }
    if (TokenIs(token, tokenLen, "sandbox")) {
        PrintSandbox(sink);
        return TRUE;
    }
    if (TokenIs(token, tokenLen, "help")) {
        PrintHelp(sink);
        return TRUE;
    }
    /* 未知子命令：认领它并给出用法（返回 TRUE），避免控制台继续往下猜。 */
    OutText(sink, "[syshook] unknown subcommand; try syshook.help");
    OutLine(sink);
    return TRUE;
}

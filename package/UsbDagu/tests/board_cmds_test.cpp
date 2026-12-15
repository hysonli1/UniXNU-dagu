/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host unit tests for Layer 2 board command manifest (package/Board/dagu/DaguBoardCmds.{h,cpp})
 * wired onto Layer 0 DaguCmdRegistry (package/Common/DebugUtil/DaguCmdRegistry.{h,cpp}).
 *
 * Linked against the real DaguBoardCmds.cpp, DaguCmdRegistry.cpp, and hosted DebugUtil
 * (DebugUtil.cpp + DebugTrace.cpp + DebugConsole.cpp with -DDEBUGUTIL_HOSTED), plus
 * deterministic stubs for the 11 optional weak-imported command families and 2 RTC exports.
 *
 * Verifies:
 *   1. Idempotent registration of all 13 external command families.
 *   2. Exact DebugUtil (`log.*`, `trace.*`) dispatch AND clean fallthrough (`FALSE`) for
 *      USB-owned `log`, `replay`, `log.on`, and `log.off`.
 *   3. Exact dispatch routing & verbatim raw-command forwarding across all 10 emit-shaped
 *      weak-imported
 *      families (`hud.`, `hwmon.`, `battery.`, `sensor.`, `audio.`, `cpu.`, `chg.`, `bt.`, `wifi.`,
 *      `video.`), plus the buffer-shaped `syshook.*` family through DaguBoardCmds' adapter.
 *   4. Full `rtc.*` surface (`rtc.status`, bare `rtc`, `rtc.set <unix_secs>` 64-bit parsing /
 *      overflow / refusal / usage, `rtc.help`, unknown `rtc.*` rejection).
 *   5. Unclaimed USB-owned and unknown commands return FALSE with zero output.
 *   6. `dagu_cmd_emit_features` and `dagu_cmd_emit_help` emit all 13 families cleanly in order.
 */
#include "Board/dagu/DaguBoardCmds.h"
#include "DebugUtil/DaguCmdRegistry.h"

#include <cstdio>
#include <cstring>

static int g_checks;
static int g_failures;

#define CHECK(cond)                                                     \
    do {                                                                \
        ++g_checks;                                                     \
        if (!(cond)) {                                                  \
            ++g_failures;                                               \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        }                                                               \
    } while (0)

#define CHECK_U32(got, want)                                                           \
    do {                                                                               \
        const UINT32 g_ = static_cast<UINT32>(got);                                    \
        const UINT32 w_ = static_cast<UINT32>(want);                                   \
        ++g_checks;                                                                    \
        if (g_ != w_) {                                                                \
            ++g_failures;                                                              \
            std::printf("FAIL %s:%d: %s got %u want %u\n", __FILE__, __LINE__, #got,  \
                        static_cast<unsigned>(g_), static_cast<unsigned>(w_));         \
        }                                                                              \
    } while (0)

#define SECTION(name) std::printf("== %s\n", name)

/* ========================================================================================= */
/* Emit sink                                                                                 */
/* ========================================================================================= */

struct Sink {
    CHAR8  buf[8192];
    UINTN  len;
    UINT32 calls;
};

static VOID sinkReset(Sink *s)
{
    s->buf[0] = '\0';
    s->len    = 0u;
    s->calls  = 0u;
}

static VOID sinkEmit(VOID *ctx, const CHAR8 *str)
{
    Sink *s = static_cast<Sink *>(ctx);
    ++s->calls;
    if (str == nullptr) {
        return;
    }
    const UINTN slen = std::strlen(str);
    if (s->len + slen < sizeof(s->buf)) {
        std::memcpy(s->buf + s->len, str, slen);
        s->len += slen;
        s->buf[s->len] = '\0';
    }
}

static BOOL sinkContains(const Sink &s, const CHAR8 *needle)
{
    return (std::strstr(s.buf, needle) != nullptr) ? TRUE : FALSE;
}

/* ========================================================================================= */
/* Stubs for the 10 optional weak-imported command families and 2 RTC exports                */
/* ========================================================================================= */

enum FamilyId : UINT32 {
    FAM_HUD = 0u,
    FAM_HWMON,
    FAM_BATTERY,
    FAM_SENSOR,
    FAM_AUDIO,
    FAM_CPU,
    FAM_CHG,
    FAM_BT,
    FAM_WIFI,
    FAM_VIDEO,
    FAM_SYSHOOK,
    FAM_COUNT
};

static UINT32      g_hits[FAM_COUNT];
static const CHAR8 *g_lastCmd[FAM_COUNT];

static VOID resetFamilyStats(VOID)
{
    for (UINT32 i = 0u; i < FAM_COUNT; ++i) {
        g_hits[i]    = 0u;
        g_lastCmd[i] = nullptr;
    }
}

static UINT32 totalFamilyHits(VOID)
{
    UINT32 sum = 0u;
    for (UINT32 i = 0u; i < FAM_COUNT; ++i) {
        sum += g_hits[i];
    }
    return sum;
}

#define DEFINE_STUB_HANDLER(fn_name, fam_id, tag)                                    \
    extern "C" BOOL fn_name(const CHAR8 *cmd, DaguCmdEmitFn emit, VOID *ctx)         \
    {                                                                                \
        ++g_hits[(fam_id)];                                                          \
        g_lastCmd[(fam_id)] = cmd;                                                   \
        if (emit != nullptr && cmd != nullptr) {                                     \
            emit(ctx, "[" tag "] ");                                                 \
            emit(ctx, cmd);                                                          \
            emit(ctx, "\r\n");                                                       \
        }                                                                            \
        return TRUE;                                                                 \
    }

DEFINE_STUB_HANDLER(dagu_hud_handle_command,     FAM_HUD,    "hud")
DEFINE_STUB_HANDLER(hw_mon_handle_command,       FAM_HWMON,  "hwmon")
DEFINE_STUB_HANDLER(dagu_battery_handle_command, FAM_BATTERY, "battery")
DEFINE_STUB_HANDLER(dagu_sensors_handle_command, FAM_SENSOR, "sensor")
DEFINE_STUB_HANDLER(dagu_audio_handle_command,   FAM_AUDIO,  "audio")
DEFINE_STUB_HANDLER(dagu_epss_handle_command,    FAM_CPU,    "cpu")
DEFINE_STUB_HANDLER(dagu_chg_handle_command,     FAM_CHG,    "chg")
DEFINE_STUB_HANDLER(dagu_bt_handle_command,      FAM_BT,     "bt")
DEFINE_STUB_HANDLER(dagu_wifi_handle_command,    FAM_WIFI,   "wifi")
DEFINE_STUB_HANDLER(dagu_video_handle_command,   FAM_VIDEO,  "video")

/* SysHook console family: the one buffer-shaped handler (`out`/`cap`, no emit), because SysHook
 * has to answer the same commands from its own host test without a registry. The adapter in
 * DaguBoardCmds.cpp turns that buffer into the emit call, so routing, the verbatim raw command and
 * the buffer->emit hop are all observable here. */
static UINT32      g_syshookHits;
static const CHAR8 *g_syshookLastCmd;
static BOOL        g_syshookDecline;   /* emulate the archive answering FALSE for a recognised name */

extern "C" BOOL dagu_syshook_handle_command(const CHAR8 *cmd, CHAR8 *out, UINTN cap)
{
    ++g_syshookHits;
    g_syshookLastCmd = cmd;
    if (cmd == nullptr || out == nullptr || cap == 0u) {
        return FALSE;
    }
    if (std::strncmp(cmd, "syshook.", 8u) != 0) {
        return FALSE;
    }
    if (g_syshookDecline != FALSE) {
        return FALSE;
    }
    std::snprintf(out, cap, "[syshook] %s\r\n", cmd);
    ++g_hits[FAM_SYSHOOK];
    return TRUE;
}

/* RTC test hooks */
static UINT32      g_rtcSnapCalls;
static UINT32      g_rtcSetCalls;
static UINT64      g_rtcLastSetSecs;
static BOOL        g_rtcEmptySnap;
static const CHAR8 *g_rtcSnapText = "[rtc] wall=1700000000 src=pm8150\r\n";

static VOID resetRtcStats(VOID)
{
    g_rtcSnapCalls   = 0u;
    g_rtcSetCalls    = 0u;
    g_rtcLastSetSecs = 0u;
    g_rtcEmptySnap   = FALSE;
}

extern "C" VOID dagu_rtc_snapshot(CHAR8 *out, UINTN cap)
{
    ++g_rtcSnapCalls;
    if (out == nullptr || cap == 0u) {
        return;
    }
    if (g_rtcEmptySnap != FALSE) {
        out[0] = '\0';
        return;
    }
    const UINTN len = std::strlen(g_rtcSnapText);
    const UINTN n   = (len + 1u < cap) ? len : (cap - 1u);
    std::memcpy(out, g_rtcSnapText, n);
    out[n] = '\0';
}

extern "C" INT32 dagu_rtc_set_wall(UINT64 unix_secs)
{
    ++g_rtcSetCalls;
    g_rtcLastSetSecs = unix_secs;
    /* Mirror package/Power/rtc epoch window: [2020-01-01, 2100-01-01). */
    if (unix_secs < 1577836800ULL || unix_secs >= 4102444800ULL) {
        return -22;
    }
    return 0;
}

/* ========================================================================================= */
/* Test 1: Idempotent registration of all 12 external command families                       */
/* ========================================================================================= */

static VOID testRegistrationIdempotency(VOID)
{
    SECTION("registration and idempotency of all 13 board command families");
    dagu_cmd_reset_for_test();
    CHECK_U32(dagu_cmd_count(), 0u);

    dagu_board_cmds_register_all();
    CHECK_U32(dagu_cmd_count(), 13u);

    /* Calling repeatedly must be a clean no-op with zero duplicate entries. */
    dagu_board_cmds_register_all();
    dagu_board_cmds_register_all();
    CHECK_U32(dagu_cmd_count(), 13u);

    /* Resetting for test and re-registering must restore all 13 families. */
    dagu_cmd_reset_for_test();
    CHECK_U32(dagu_cmd_count(), 0u);
    dagu_board_cmds_register_all();
    CHECK_U32(dagu_cmd_count(), 13u);
}

/* ========================================================================================= */
/* Test 2: DebugUtil (`log.*`, `trace.*`) vs USB-owned (`log`, `replay`, `log.on`, `log.off`)*/
/* ========================================================================================= */

static VOID testDebugFamilyAndUsbFallthrough(VOID)
{
    SECTION("debug family (log.*/trace.*) dispatch and USB fallthrough (log/replay/log.on/log.off)");
    Sink sink;

    /* Bare `log` and `replay` belong to DaguUsbCdc's daguReplayKernelLog(). */
    sinkReset(&sink);
    CHECK(dagu_cmd_dispatch("log", sinkEmit, &sink) == FALSE);
    CHECK_U32(sink.calls, 0u);

    sinkReset(&sink);
    CHECK(dagu_cmd_dispatch("replay", sinkEmit, &sink) == FALSE);
    CHECK_U32(sink.calls, 0u);

    /* `log.on` and `log.off` belong to DaguUsbCdc's live klog streaming switch. */
    sinkReset(&sink);
    CHECK(dagu_cmd_dispatch("log.on", sinkEmit, &sink) == FALSE);
    CHECK_U32(sink.calls, 0u);

    sinkReset(&sink);
    CHECK(dagu_cmd_dispatch("log.off", sinkEmit, &sink) == FALSE);
    CHECK_U32(sink.calls, 0u);

    /* DebugUtil runtime controls must dispatch through DaguCmdRegistry. */
    sinkReset(&sink);
    CHECK(dagu_cmd_dispatch("log.status", sinkEmit, &sink) == TRUE);
    CHECK(sinkContains(sink, "[log] enabled=") == TRUE);

    sinkReset(&sink);
    CHECK(dagu_cmd_dispatch("log.level gpu i 0x3", sinkEmit, &sink) == TRUE);
    CHECK(sinkContains(sink, "[log] ok: gpu.i = 0x3") == TRUE);

    sinkReset(&sink);
    CHECK(dagu_cmd_dispatch("log.help", sinkEmit, &sink) == TRUE);
    CHECK(sinkContains(sink, "log.level") == TRUE);

    sinkReset(&sink);
    CHECK(dagu_cmd_dispatch("trace.on", sinkEmit, &sink) == TRUE);
    CHECK(sinkContains(sink, "[trace] ok: enabled=1") == TRUE);

    sinkReset(&sink);
    CHECK(dagu_cmd_dispatch("trace.status", sinkEmit, &sink) == TRUE);
    CHECK(sinkContains(sink, "[trace] v=2 enabled=1") == TRUE);

    sinkReset(&sink);
    CHECK(dagu_cmd_dispatch("trace.off", sinkEmit, &sink) == TRUE);
    CHECK(sinkContains(sink, "[trace] ok: enabled=0") == TRUE);

    sinkReset(&sink);
    CHECK(dagu_cmd_dispatch("trace.clear", sinkEmit, &sink) == TRUE);
    CHECK(sinkContains(sink, "[trace] ok: cleared") == TRUE);

    sinkReset(&sink);
    CHECK(dagu_cmd_dispatch("trace.help", sinkEmit, &sink) == TRUE);
    CHECK(sinkContains(sink, "trace.dump") == TRUE);
}

/* ========================================================================================= */
/* Test 3: All 10 weak-imported external command families                                    */
/* ========================================================================================= */

static VOID testTenWeakImportedFamilies(VOID)
{
    SECTION("all 10 emit-shaped weak-imported external command families");
    Sink sink;

    struct Case {
        FamilyId    fam;
        const CHAR8 *cmd;
        const CHAR8 *wantTag;
    };

    static const Case kCases[] = {
        { FAM_HUD,    "hud.on",          "[hud] hud.on\r\n" },
        { FAM_HUD,    "hud.status",      "[hud] hud.status\r\n" },
        { FAM_HUD,    "  hud.status",    "[hud]   hud.status\r\n" },
        { FAM_HWMON,  "hwmon.list",      "[hwmon] hwmon.list\r\n" },
        { FAM_HWMON,  "hwmon.read gpu.", "[hwmon] hwmon.read gpu.\r\n" },
        { FAM_BATTERY, "battery.status",  "[battery] battery.status\r\n" },
        { FAM_BATTERY, "battery.help",    "[battery] battery.help\r\n" },
        { FAM_SENSOR, "sensor.status",   "[sensor] sensor.status\r\n" },
        { FAM_SENSOR, "sensor.lid open", "[sensor] sensor.lid open\r\n" },
        { FAM_AUDIO,  "audio.amp",       "[audio] audio.amp\r\n" },
        { FAM_AUDIO,  "audio.survey",    "[audio] audio.survey\r\n" },
        { FAM_CPU,    "cpu.freq",        "[cpu] cpu.freq\r\n" },
        { FAM_CPU,    "cpu.lut 0",       "[cpu] cpu.lut 0\r\n" },
        { FAM_CHG,    "chg.status",      "[chg] chg.status\r\n" },
        { FAM_CHG,    "chg.limit 2000",  "[chg] chg.limit 2000\r\n" },
        { FAM_BT,     "bt.status",       "[bt] bt.status\r\n" },
        { FAM_BT,     "bt.probe",        "[bt] bt.probe\r\n" },
        { FAM_WIFI,   "wifi.status",     "[wifi] wifi.status\r\n" },
        { FAM_WIFI,   "wifi.probe",      "[wifi] wifi.probe\r\n" },
        { FAM_VIDEO,  "video.status",    "[video] video.status\r\n" },
        { FAM_VIDEO,  "video.probe",     "[video] video.probe\r\n" },
    };

    for (UINTN i = 0u; i < sizeof(kCases) / sizeof(kCases[0]); ++i) {
        resetFamilyStats();
        sinkReset(&sink);
        CHECK(dagu_cmd_dispatch(kCases[i].cmd, sinkEmit, &sink) == TRUE);
        CHECK_U32(g_hits[kCases[i].fam], 1u);
        CHECK_U32(totalFamilyHits(), 1u);
        CHECK(g_lastCmd[kCases[i].fam] == kCases[i].cmd);
        CHECK(std::strcmp(sink.buf, kCases[i].wantTag) == 0);
    }
}

/* ========================================================================================= */
/* Test 3b: `syshook.*` through the buffer adapter in DaguBoardCmds.cpp                      */
/* ========================================================================================= */

static VOID testSysHookFamily(VOID)
{
    SECTION("syshook family (syshook.status/sandbox/help) through the buffer->emit adapter");
    Sink sink;

    struct Case {
        const CHAR8 *cmd;
        const CHAR8 *want;
    };

    static const Case kCases[] = {
        { "syshook.status",   "[syshook] syshook.status\r\n" },
        { "syshook.sandbox",  "[syshook] syshook.sandbox\r\n" },
        { "syshook.help",     "[syshook] syshook.help\r\n" },
        { "syshook.bogus",    "[syshook] syshook.bogus\r\n" },
    };

    for (UINTN i = 0u; i < sizeof(kCases) / sizeof(kCases[0]); ++i) {
        resetFamilyStats();
        g_syshookHits    = 0u;
        g_syshookLastCmd = nullptr;
        g_syshookDecline = FALSE;
        sinkReset(&sink);
        CHECK(dagu_cmd_dispatch(kCases[i].cmd, sinkEmit, &sink) == TRUE);
        CHECK_U32(g_syshookHits, 1u);
        CHECK_U32(g_hits[FAM_SYSHOOK], 1u);
        CHECK(g_syshookLastCmd == kCases[i].cmd);
        /* Exactly one emit call: the adapter emits SysHook's buffer verbatim, it does not chop it. */
        CHECK_U32(sink.calls, 1u);
        CHECK(std::strcmp(sink.buf, kCases[i].want) == 0);
    }

    /* A recognised `syshook.` command that SysHook itself declines must fall through cleanly
     * (adapter returns FALSE, no emit) instead of being swallowed as answered. */
    resetFamilyStats();
    g_syshookHits    = 0u;
    g_syshookDecline = TRUE;
    sinkReset(&sink);
    CHECK(dagu_cmd_dispatch("syshook.status", sinkEmit, &sink) == FALSE);
    CHECK_U32(g_syshookHits, 1u);
    CHECK_U32(totalFamilyHits(), 0u);
    CHECK_U32(sink.calls, 0u);
    g_syshookDecline = FALSE;

    /* SysHook recognises only an exact `syshook.` prefix (it does not skip leading whitespace
     * itself; the USB console hands it a trimmed line). The registry may prefix-match the padded
     * form, but the handler's honest FALSE must make the command unclaimed rather than half-answered. */
    resetFamilyStats();
    g_syshookHits = 0u;
    sinkReset(&sink);
    CHECK(dagu_cmd_dispatch("  syshook.status", sinkEmit, &sink) == FALSE);
    CHECK_U32(g_syshookHits, 1u);
    CHECK_U32(totalFamilyHits(), 0u);
    CHECK_U32(sink.calls, 0u);
}

/* ========================================================================================= */
/* Test 4: RTC command family owned by DaguBoardCmds.cpp                                     */
/* ========================================================================================= */

static VOID testRtcFamily(VOID)
{
    SECTION("rtc command family (rtc.status, bare rtc, rtc.set, rtc.help, validation)");
    Sink sink;

    /* rtc.status */
    resetRtcStats();
    sinkReset(&sink);
    CHECK(dagu_cmd_dispatch("rtc.status", sinkEmit, &sink) == TRUE);
    CHECK_U32(g_rtcSnapCalls, 1u);
    CHECK(std::strcmp(sink.buf, g_rtcSnapText) == 0);

    /* bare `rtc` alias */
    resetRtcStats();
    sinkReset(&sink);
    CHECK(dagu_cmd_dispatch("rtc", sinkEmit, &sink) == TRUE);
    CHECK_U32(g_rtcSnapCalls, 1u);
    CHECK(std::strcmp(sink.buf, g_rtcSnapText) == 0);

    /* Leading and trailing horizontal whitespace */
    resetRtcStats();
    sinkReset(&sink);
    CHECK(dagu_cmd_dispatch("  rtc.status  ", sinkEmit, &sink) == TRUE);
    CHECK_U32(g_rtcSnapCalls, 1u);
    CHECK(std::strcmp(sink.buf, g_rtcSnapText) == 0);

    /* Empty snapshot message */
    resetRtcStats();
    g_rtcEmptySnap = TRUE;
    sinkReset(&sink);
    CHECK(dagu_cmd_dispatch("rtc.status", sinkEmit, &sink) == TRUE);
    CHECK_U32(g_rtcSnapCalls, 1u);
    CHECK(std::strcmp(sink.buf, "[rtc] the driver produced no snapshot\r\n") == 0);

    /* rtc.set <valid 32-bit epoch> */
    resetRtcStats();
    sinkReset(&sink);
    CHECK(dagu_cmd_dispatch("rtc.set 1700000000", sinkEmit, &sink) == TRUE);
    CHECK_U32(g_rtcSetCalls, 1u);
    CHECK(g_rtcLastSetSecs == 1700000000ULL);
    CHECK_U32(g_rtcSnapCalls, 1u);
    CHECK(sinkContains(sink, "[rtc] system clock set to 1700000000\r\n") == TRUE);
    CHECK(sinkContains(sink, g_rtcSnapText) == TRUE);

    /* rtc.set <valid 64-bit epoch past 2^31> */
    resetRtcStats();
    sinkReset(&sink);
    CHECK(dagu_cmd_dispatch("  rtc.set   4102444799  ", sinkEmit, &sink) == TRUE);
    CHECK_U32(g_rtcSetCalls, 1u);
    CHECK(g_rtcLastSetSecs == 4102444799ULL);
    CHECK(sinkContains(sink, "[rtc] system clock set to 4102444799\r\n") == TRUE);

    /* rtc.set refused by driver (out of window -> -22) */
    resetRtcStats();
    sinkReset(&sink);
    CHECK(dagu_cmd_dispatch("rtc.set 100", sinkEmit, &sink) == TRUE);
    CHECK_U32(g_rtcSetCalls, 1u);
    CHECK(g_rtcLastSetSecs == 100ULL);
    CHECK_U32(g_rtcSnapCalls, 0u);
    CHECK(std::strcmp(sink.buf,
                      "[rtc] refused (-22): outside 2020-01-01..2100-01-01, or dagu-rtc is 0\r\n") == 0);

    /* rtc.set usage errors (missing arg, non-digits, trailing garbage, uint64 overflow) */
    static const CHAR8 *const kBadSet[] = {
        "rtc.set",
        "rtc.set   ",
        "rtc.set abc",
        "rtc.set 1700000000 extra",
        "rtc.set 9999999999999999999999999",
    };
    for (UINTN i = 0u; i < sizeof(kBadSet) / sizeof(kBadSet[0]); ++i) {
        resetRtcStats();
        sinkReset(&sink);
        CHECK(dagu_cmd_dispatch(kBadSet[i], sinkEmit, &sink) == TRUE);
        CHECK_U32(g_rtcSetCalls, 0u);
        CHECK(std::strcmp(sink.buf, "[rtc] usage: rtc.set <unix_secs>\r\n") == 0);
    }

    /* rtc.help */
    resetRtcStats();
    sinkReset(&sink);
    CHECK(dagu_cmd_dispatch("rtc.help", sinkEmit, &sink) == TRUE);
    CHECK(sinkContains(sink, "rtc.status") == TRUE);
    CHECK(sinkContains(sink, "rtc.set <unix_secs>") == TRUE);
    CHECK(sinkContains(sink, "rtc.help") == TRUE);

    /* Unrecognised rtc.* subcommands and non-boundary prefix collisions must return FALSE */
    static const CHAR8 *const kRtcReject[] = {
        "rtc.bogus",
        "rtc.setfoo",
        "rtcfoo",
    };
    for (UINTN i = 0u; i < sizeof(kRtcReject) / sizeof(kRtcReject[0]); ++i) {
        resetRtcStats();
        sinkReset(&sink);
        CHECK(dagu_cmd_dispatch(kRtcReject[i], sinkEmit, &sink) == FALSE);
        CHECK_U32(sink.calls, 0u);
    }
}

/* ========================================================================================= */
/* Test 5: Unknown and USB-owned commands return FALSE                                       */
/* ========================================================================================= */

static VOID testUnknownAndUsbCommandsReturnFalse(VOID)
{
    SECTION("unknown and USB-owned commands return FALSE");
    Sink sink;

    static const CHAR8 *const kUnclaimed[] = {
        "ping",
        "features",
        "help",
        "usb.help",
        "status",
        "info",
        "uptime",
        "usb",
        "stats",
        "stats.on 500",
        "stats.off",
        "screen.snapshot",
        "usb.desc",
        "usb.mux",
        "reboot",
        "reboot.probe",
        "poweroff",
        "bogus.cmd",
        "totally_unknown",
        "",
        "   ",
    };

    for (UINTN i = 0u; i < sizeof(kUnclaimed) / sizeof(kUnclaimed[0]); ++i) {
        resetFamilyStats();
        resetRtcStats();
        sinkReset(&sink);
        CHECK(dagu_cmd_dispatch(kUnclaimed[i], sinkEmit, &sink) == FALSE);
        CHECK_U32(totalFamilyHits(), 0u);
        CHECK_U32(g_rtcSnapCalls, 0u);
        CHECK_U32(g_rtcSetCalls, 0u);
        CHECK_U32(sink.calls, 0u);
    }

    sinkReset(&sink);
    CHECK(dagu_cmd_dispatch(nullptr, sinkEmit, &sink) == FALSE);
    CHECK_U32(sink.calls, 0u);
}

/* ========================================================================================= */
/* Test 6: `dagu_cmd_emit_features` and `dagu_cmd_emit_help`                                 */
/* ========================================================================================= */

static VOID testFeaturesAndHelpEmission(VOID)
{
    SECTION("features and help emission cover all 13 families cleanly");
    Sink sink;

    sinkReset(&sink);
    dagu_cmd_emit_features(sinkEmit, &sink);
    CHECK(sink.len > 0u);
    CHECK(sink.buf[0] != ' ');
    CHECK(sink.buf[sink.len - 1u] != ' ');
    CHECK(std::strstr(sink.buf, "  ") == nullptr);

    static const CHAR8 *const kFeatTokens[] = {
        "log.help", "log.level", "trace.status",
        "hud.status",
        "hwmon.list", "hwmon.read",
        "battery.status", "battery.help",
        "sensor.status",
        "audio.amp",
        "cpu.freq",
        "chg.status",
        "bt.probe",
        "wifi.probe",
        "video.probe",
        "rtc.status", "rtc.set", "rtc.help",
        "syshook.status", "syshook.sandbox", "syshook.help",
    };
    for (UINTN i = 0u; i < sizeof(kFeatTokens) / sizeof(kFeatTokens[0]); ++i) {
        CHECK(sinkContains(sink, kFeatTokens[i]) == TRUE);
    }

    sinkReset(&sink);
    dagu_cmd_emit_help(sinkEmit, &sink);
    CHECK_U32(sink.calls, 13u);
    CHECK(sink.len > 0u && sink.buf[sink.len - 1u] == '\n');

    static const CHAR8 *const kHelpTags[] = {
        "debug:", "hud:", "hwmon:", "battery:", "sensor:", "audio:",
        "cpu:", "chg:", "bt:", "wifi:", "video:", "rtc:", "syshook:",
    };
    for (UINTN i = 0u; i < sizeof(kHelpTags) / sizeof(kHelpTags[0]); ++i) {
        CHECK(sinkContains(sink, kHelpTags[i]) == TRUE);
    }
}

int main(void)
{
    testRegistrationIdempotency();
    testDebugFamilyAndUsbFallthrough();
    testTenWeakImportedFamilies();
    testSysHookFamily();
    testRtcFamily();
    testUnknownAndUsbCommandsReturnFalse();
    testFeaturesAndHelpEmission();

    std::printf("board_cmds_test: %d checks, %d failures\n", g_checks, g_failures);
    return (g_failures == 0) ? 0 : 1;
}

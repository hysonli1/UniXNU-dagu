/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host unit tests for package/core/Common/debug/DaguCmdRegistry.{h,cpp} (Wave 4 W4-3).
 *
 * Verifies:
 *   - Registration and dispatch routing for all 12 dagu console command families:
 *     log, trace, hud, hwmon, sensor, audio, cpu, chg, bt, wifi, video, rtc.
 *   - Leading whitespace skipping during prefix matching while passing original `cmd` verbatim.
 *   - Longest-prefix priority (e.g. `usb.mux.` over `usb.`, `log.on` over `log.`).
 *   - Comma-separated multi-prefix and exact-token matching (`log,replay` vs `log.`).
 *   - Fallback wildcard matchers (`prefix == ""` or `NULL`), tried after prefix matches.
 *   - Clean fallthrough when a matched handler returns FALSE; unclaimed commands return FALSE.
 *   - `dagu_cmd_emit_help` & `dagu_cmd_emit_features` formatting, ordering, and re-entrancy
 *     (lock released before invoking handlers and emit callbacks).
 *   - Unregister + re-register, idempotent re-register, duplicate conflict refusal, and 32-entry
 *     full-table boundary.
 */
#include "DaguCmdRegistry.h"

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

static VOID checkU32(const CHAR8 *what, UINT32 got, UINT32 want, int line)
{
    ++g_checks;
    if (got != want) {
        ++g_failures;
        std::printf("FAIL %s:%d: %s got %u want %u\n", __FILE__, line, what,
                    static_cast<unsigned>(got), static_cast<unsigned>(want));
    }
}

#define CHECK_U32(got, want) checkU32(#got, static_cast<UINT32>(got), static_cast<UINT32>(want), __LINE__)
#define SECTION(name) std::printf("== %s\n", name)

/* ========================================================================================= */
/* Test emit sink                                                                            */
/* ========================================================================================= */

struct Sink {
    CHAR8  buf[4096];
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

/* ========================================================================================= */
/* Family handlers for the 12 real dagu command families                                     */
/* ========================================================================================= */

static const CHAR8 *g_lastRawCmd;

#define DEFINE_FAMILY_HANDLER(fn_name, tag)                                        \
    static BOOL fn_name(const CHAR8 *cmd, DaguCmdEmitFn emit, VOID *ctx)           \
    {                                                                              \
        g_lastRawCmd = cmd;                                                        \
        if (emit != nullptr) {                                                     \
            emit(ctx, tag);                                                        \
            emit(ctx, ":");                                                        \
            emit(ctx, cmd);                                                        \
        }                                                                          \
        return TRUE;                                                               \
    }

DEFINE_FAMILY_HANDLER(hdlLog,    "log")
DEFINE_FAMILY_HANDLER(hdlTrace,  "trace")
DEFINE_FAMILY_HANDLER(hdlHud,    "hud")
DEFINE_FAMILY_HANDLER(hdlHwMon,  "hwmon")
DEFINE_FAMILY_HANDLER(hdlSensor, "sensor")
DEFINE_FAMILY_HANDLER(hdlAudio,  "audio")
DEFINE_FAMILY_HANDLER(hdlCpu,    "cpu")
DEFINE_FAMILY_HANDLER(hdlChg,    "chg")
DEFINE_FAMILY_HANDLER(hdlBt,     "bt")
DEFINE_FAMILY_HANDLER(hdlWifi,   "wifi")
DEFINE_FAMILY_HANDLER(hdlVideo,  "video")
DEFINE_FAMILY_HANDLER(hdlRtc,    "rtc")

/* ========================================================================================= */
/* Test 1: All 12 real dagu families + leading whitespace preservation                       */
/* ========================================================================================= */

static VOID testTwelveDaguFamilies(VOID)
{
    SECTION("all 12 dagu command families routing and whitespace preservation");
    dagu_cmd_reset_for_test();
    Sink sink;

    struct FamilySpec {
        const CHAR8     *family;
        const CHAR8     *prefix;
        const CHAR8     *help;
        const CHAR8     *features;
        DaguCmdHandlerFn handler;
        const CHAR8     *sampleCmd;
        const CHAR8     *wantPrefix;
    };

    static const FamilySpec kSpecs[12] = {
        { "log",    "log.",    "log.level / log.status / log.help",    "log.help log.level log.status", hdlLog,    "log.status",         "log:log.status" },
        { "trace",  "trace.",  "trace.on / trace.dump / trace.help",   "trace.on trace.dump trace.help",hdlTrace,  "trace.dump 32",      "trace:trace.dump 32" },
        { "hud",    "hud.",    "hud.on / hud.off / hud.pos / hud.help","hud.on hud.off hud.pos",        hdlHud,    "hud.pos tr",         "hud:hud.pos tr" },
        { "hwmon",  "hwmon.",  "hwmon.list / hwmon.read / hwmon.log",  "hwmon.list hwmon.read hwmon.log", hdlHwMon, "hwmon.list gpu",     "hwmon:hwmon.list gpu" },
        { "sensor", "sensor.", "sensor.status / sensor.lid",           "sensor.status sensor.lid",      hdlSensor, "sensor.lid open",    "sensor:sensor.lid open" },
        { "audio",  "audio.",  "audio.survey / audio.amp",             "audio.survey audio.amp",        hdlAudio,  "audio.survey run",   "audio:audio.survey run" },
        { "cpu",    "cpu.",    "cpu.freq / cpu.lut",                   "cpu.freq cpu.lut",              hdlCpu,    "cpu.lut 0",          "cpu:cpu.lut 0" },
        { "chg",    "chg.",    "chg.status / chg.limit",               "chg.status chg.limit",          hdlChg,    "chg.limit 2000",     "chg:chg.limit 2000" },
        { "bt",     "bt.",     "bt.status / bt.probe",                 "bt.status bt.probe",            hdlBt,     "bt.probe noreset",   "bt:bt.probe noreset" },
        { "wifi",   "wifi.",   "wifi.status / wifi.probe",             "wifi.status wifi.probe",        hdlWifi,   "wifi.status",        "wifi:wifi.status" },
        { "video",  "video.",  "video.status / video.probe",           "video.status video.probe",      hdlVideo,  "video.probe",        "video:video.probe" },
        { "rtc",    "rtc.",    "rtc.status / rtc.set",                 "rtc.status rtc.set",            hdlRtc,    "rtc.set 1765000000", "rtc:rtc.set 1765000000" },
    };

    for (UINT32 i = 0u; i < 12u; ++i) {
        CHECK(dagu_cmd_register(kSpecs[i].family, kSpecs[i].prefix, kSpecs[i].help,
                                kSpecs[i].features, kSpecs[i].handler) == TRUE);
    }
    CHECK_U32(dagu_cmd_count(), 12u);

    for (UINT32 i = 0u; i < 12u; ++i) {
        sinkReset(&sink);
        g_lastRawCmd = nullptr;
        CHECK(dagu_cmd_dispatch(kSpecs[i].sampleCmd, sinkEmit, &sink) == TRUE);
        CHECK(g_lastRawCmd == kSpecs[i].sampleCmd);
        CHECK(std::strcmp(sink.buf, kSpecs[i].wantPrefix) == 0);
    }

    /* Leading spaces/tabs skipped during matching, original pointer passed verbatim. */
    sinkReset(&sink);
    const CHAR8 *padded = "  \t sensor.status";
    g_lastRawCmd = nullptr;
    CHECK(dagu_cmd_dispatch(padded, sinkEmit, &sink) == TRUE);
    CHECK(g_lastRawCmd == padded);
    CHECK(std::strcmp(sink.buf, "sensor:  \t sensor.status") == 0);

    /* Unclaimed / empty / whitespace / NULL commands return FALSE. */
    sinkReset(&sink);
    CHECK(dagu_cmd_dispatch("unknown.cmd", sinkEmit, &sink) == FALSE);
    CHECK(dagu_cmd_dispatch("sensor", sinkEmit, &sink) == FALSE);
    CHECK(dagu_cmd_dispatch("", sinkEmit, &sink) == FALSE);
    CHECK(dagu_cmd_dispatch("   \t  ", sinkEmit, &sink) == FALSE);
    CHECK(dagu_cmd_dispatch(nullptr, sinkEmit, &sink) == FALSE);
    CHECK_U32(sink.calls, 0u);
}

/* ========================================================================================= */
/* Test 2: Longest-prefix priority, multi-prefix, exact token, fallback, and fallthrough     */
/* ========================================================================================= */

static UINT32 g_usbCalls;
static UINT32 g_usbMuxCalls;
static UINT32 g_logDeclineCalls;
static UINT32 g_fallback1Calls;
static UINT32 g_fallback2Calls;

static BOOL hdlUsbShort(const CHAR8 *cmd, DaguCmdEmitFn emit, VOID *ctx)
{
    ++g_usbCalls;
    emit(ctx, "usb:");
    emit(ctx, cmd);
    return TRUE;
}

static BOOL hdlUsbMuxLong(const CHAR8 *cmd, DaguCmdEmitFn emit, VOID *ctx)
{
    ++g_usbMuxCalls;
    if (std::strcmp(cmd, "usb.mux.fallthrough") == 0) {
        return FALSE; /* decline so shorter prefix gets a turn */
    }
    emit(ctx, "usb.mux:");
    emit(ctx, cmd);
    return TRUE;
}

/* Simulates real DebugConsole: claims `log.` and `trace.` except `log.on` / `log.off`. */
static BOOL hdlDebugConsoleStyle(const CHAR8 *cmd, DaguCmdEmitFn emit, VOID *ctx)
{
    ++g_logDeclineCalls;
    if (std::strcmp(cmd, "log.on") == 0 || std::strcmp(cmd, "log.off") == 0) {
        return FALSE;
    }
    emit(ctx, "dbg:");
    emit(ctx, cmd);
    return TRUE;
}

static BOOL hdlExactLogReplay(const CHAR8 *cmd, DaguCmdEmitFn emit, VOID *ctx)
{
    emit(ctx, "exact:");
    emit(ctx, cmd);
    return TRUE;
}

static BOOL hdlFallback1(const CHAR8 *cmd, DaguCmdEmitFn emit, VOID *ctx)
{
    ++g_fallback1Calls;
    if (std::strcmp(cmd, "log.on") == 0 || std::strcmp(cmd, "magic1") == 0) {
        emit(ctx, "fb1:");
        emit(ctx, cmd);
        return TRUE;
    }
    return FALSE;
}

static BOOL hdlFallback2(const CHAR8 *cmd, DaguCmdEmitFn emit, VOID *ctx)
{
    ++g_fallback2Calls;
    if (std::strcmp(cmd, "magic2") == 0) {
        emit(ctx, "fb2:");
        emit(ctx, cmd);
        return TRUE;
    }
    return FALSE;
}

static VOID testPriorityExactMultiFallbackAndFallthrough(VOID)
{
    SECTION("longest-prefix priority, multi-prefix, exact token, fallback, and fallthrough");
    dagu_cmd_reset_for_test();
    Sink sink;

    g_usbCalls        = 0u;
    g_usbMuxCalls     = 0u;
    g_logDeclineCalls = 0u;
    g_fallback1Calls  = 0u;
    g_fallback2Calls  = 0u;

    /* Register shorter prefix BEFORE longer prefix to prove length beats registration order. */
    CHECK(dagu_cmd_register("usb",     "usb.",        nullptr, nullptr, hdlUsbShort) == TRUE);
    CHECK(dagu_cmd_register("usb_mux", "usb.mux.",    nullptr, nullptr, hdlUsbMuxLong) == TRUE);
    CHECK(dagu_cmd_register("dbg",     "log.,trace.", nullptr, nullptr, hdlDebugConsoleStyle) == TRUE);
    CHECK(dagu_cmd_register("replay",  "log,replay",  nullptr, nullptr, hdlExactLogReplay) == TRUE);
    CHECK(dagu_cmd_register("fb1",     "",            nullptr, nullptr, hdlFallback1) == TRUE);
    CHECK(dagu_cmd_register("fb2",     nullptr,       nullptr, nullptr, hdlFallback2) == TRUE);

    /* Longest matching prefix wins: "usb.mux." (8) beats "usb." (4). */
    sinkReset(&sink);
    CHECK(dagu_cmd_dispatch("usb.mux.conn", sinkEmit, &sink) == TRUE);
    CHECK(std::strcmp(sink.buf, "usb.mux:usb.mux.conn") == 0);
    CHECK_U32(g_usbMuxCalls, 1u);
    CHECK_U32(g_usbCalls, 0u);

    /* Shorter prefix still handles non-mux commands. */
    sinkReset(&sink);
    CHECK(dagu_cmd_dispatch("usb.desc", sinkEmit, &sink) == TRUE);
    CHECK(std::strcmp(sink.buf, "usb:usb.desc") == 0);
    CHECK_U32(g_usbCalls, 1u);

    /* Longer prefix returning FALSE falls through to shorter prefix cleanly. */
    sinkReset(&sink);
    CHECK(dagu_cmd_dispatch("usb.mux.fallthrough", sinkEmit, &sink) == TRUE);
    CHECK(std::strcmp(sink.buf, "usb:usb.mux.fallthrough") == 0);
    CHECK_U32(g_usbMuxCalls, 2u);
    CHECK_U32(g_usbCalls, 2u);

    /* Multi-prefix "log.,trace." matches both log.* and trace.*. */
    sinkReset(&sink);
    CHECK(dagu_cmd_dispatch("log.status", sinkEmit, &sink) == TRUE);
    CHECK(std::strcmp(sink.buf, "dbg:log.status") == 0);
    sinkReset(&sink);
    CHECK(dagu_cmd_dispatch("trace.on", sinkEmit, &sink) == TRUE);
    CHECK(std::strcmp(sink.buf, "dbg:trace.on") == 0);

    /* Exact token "log,replay" matches bare "log", "log 100", "replay", but NOT "logger". */
    sinkReset(&sink);
    CHECK(dagu_cmd_dispatch("log", sinkEmit, &sink) == TRUE);
    CHECK(std::strcmp(sink.buf, "exact:log") == 0);
    sinkReset(&sink);
    CHECK(dagu_cmd_dispatch("log 100", sinkEmit, &sink) == TRUE);
    CHECK(std::strcmp(sink.buf, "exact:log 100") == 0);
    sinkReset(&sink);
    CHECK(dagu_cmd_dispatch("replay", sinkEmit, &sink) == TRUE);
    CHECK(std::strcmp(sink.buf, "exact:replay") == 0);
    sinkReset(&sink);
    CHECK(dagu_cmd_dispatch("logger", sinkEmit, &sink) == FALSE);

    /* Prefix handler declining "log.on" falls through to fallback matcher fb1. */
    sinkReset(&sink);
    CHECK(dagu_cmd_dispatch("log.on", sinkEmit, &sink) == TRUE);
    CHECK(std::strcmp(sink.buf, "fb1:log.on") == 0);

    /* Fallback matchers tried in registration order (fb1 then fb2). */
    sinkReset(&sink);
    CHECK(dagu_cmd_dispatch("magic1", sinkEmit, &sink) == TRUE);
    CHECK(std::strcmp(sink.buf, "fb1:magic1") == 0);
    sinkReset(&sink);
    const UINT32 fb1Before = g_fallback1Calls;
    const UINT32 fb2Before = g_fallback2Calls;
    CHECK(dagu_cmd_dispatch("magic2", sinkEmit, &sink) == TRUE);
    CHECK(std::strcmp(sink.buf, "fb2:magic2") == 0);
    CHECK_U32(g_fallback1Calls, fb1Before + 1u);
    CHECK_U32(g_fallback2Calls, fb2Before + 1u);

    /* When prefix AND all fallback handlers return FALSE, dispatch returns FALSE. */
    sinkReset(&sink);
    CHECK(dagu_cmd_dispatch("log.off", sinkEmit, &sink) == FALSE);
    CHECK(dagu_cmd_dispatch("unclaimed_cmd", sinkEmit, &sink) == FALSE);
}

/* ========================================================================================= */
/* Test 3: emit_help, emit_features, and lock-free handler re-entrancy                       */
/* ========================================================================================= */

static BOOL hdlMetaQuery(const CHAR8 *cmd, DaguCmdEmitFn emit, VOID *ctx)
{
    /* Re-enters registry from inside a dispatched handler: proves lock was released! */
    if (std::strcmp(cmd, "meta.help") == 0) {
        dagu_cmd_emit_help(emit, ctx);
        return TRUE;
    }
    if (std::strcmp(cmd, "meta.features") == 0) {
        dagu_cmd_emit_features(emit, ctx);
        return TRUE;
    }
    return FALSE;
}

static VOID testEmitHelpAndFeatures(VOID)
{
    SECTION("emit_help, emit_features, and re-entrant query from handler");
    dagu_cmd_reset_for_test();
    Sink sink;

    /* NULL emit is a safe no-op. */
    dagu_cmd_emit_help(nullptr, nullptr);
    dagu_cmd_emit_features(nullptr, nullptr);

    CHECK(dagu_cmd_register("sensor", "sensor.", "sensor.status sensor.help",
                            "sensor.status sensor.help", hdlSensor) == TRUE);
    CHECK(dagu_cmd_register("silent", "silent.", nullptr, "", hdlAudio) == TRUE);
    CHECK(dagu_cmd_register("cpu",    "cpu.",    "cpu.freq cpu.help\n",
                            "  cpu.freq cpu.help  ", hdlCpu) == TRUE);
    CHECK(dagu_cmd_register("meta",   "meta.",   "meta.help meta.features",
                            "meta.help meta.features", hdlMetaQuery) == TRUE);

    /* Direct emit_help: preserves registration order, skips empty, avoids double newline. */
    sinkReset(&sink);
    dagu_cmd_emit_help(sinkEmit, &sink);
    CHECK(std::strcmp(sink.buf,
                      "sensor.status sensor.help\n"
                      "cpu.freq cpu.help\n"
                      "meta.help meta.features\n") == 0);

    /* Direct emit_features: single space between non-empty families, no leading/trailing space. */
    sinkReset(&sink);
    dagu_cmd_emit_features(sinkEmit, &sink);
    CHECK(std::strcmp(sink.buf,
                      "sensor.status sensor.help cpu.freq cpu.help meta.help meta.features") == 0);

    /* Calling emit_help / emit_features from INSIDE a dispatched handler must not deadlock. */
    sinkReset(&sink);
    CHECK(dagu_cmd_dispatch("meta.help", sinkEmit, &sink) == TRUE);
    CHECK(std::strcmp(sink.buf,
                      "sensor.status sensor.help\n"
                      "cpu.freq cpu.help\n"
                      "meta.help meta.features\n") == 0);

    sinkReset(&sink);
    CHECK(dagu_cmd_dispatch("meta.features", sinkEmit, &sink) == TRUE);
    CHECK(std::strcmp(sink.buf,
                      "sensor.status sensor.help cpu.freq cpu.help meta.help meta.features") == 0);
}

/* ========================================================================================= */
/* Test 4: Unregister, idempotent re-register, validation, and 32-family full table          */
/* ========================================================================================= */

static VOID testUnregisterIdempotencyAndFullTable(VOID)
{
    SECTION("unregister, idempotent re-register, validation, and 32-family full table");
    dagu_cmd_reset_for_test();
    Sink sink;

    /* Invalid arguments refused. */
    CHECK(dagu_cmd_register(nullptr, "x.", nullptr, nullptr, hdlSensor) == FALSE);
    CHECK(dagu_cmd_register("",      "x.", nullptr, nullptr, hdlSensor) == FALSE);
    CHECK(dagu_cmd_register("x",     "x.", nullptr, nullptr, nullptr)   == FALSE);
    CHECK(dagu_cmd_register("x",     ",,,", nullptr, nullptr, hdlSensor) == FALSE);

    CHAR8 longFam[DAGU_CMD_FAMILY_MAX + 4u];
    std::memset(longFam, 'f', DAGU_CMD_FAMILY_MAX);
    longFam[DAGU_CMD_FAMILY_MAX] = '\0';
    CHECK(dagu_cmd_register(longFam, "x.", nullptr, nullptr, hdlSensor) == FALSE);

    /* Register + idempotent re-register + conflict refusal. */
    CHECK(dagu_cmd_register("bt", "bt.", "bt.help", "bt.status", hdlBt) == TRUE);
    CHECK(dagu_cmd_register("bt", "bt.", "bt.help", "bt.status", hdlBt) == TRUE);
    CHECK_U32(dagu_cmd_count(), 1u);
    /* Same family with different handler or different prefix -> refused. */
    CHECK(dagu_cmd_register("bt", "bt.", "bt.help", "bt.status", hdlWifi) == FALSE);
    CHECK(dagu_cmd_register("bt", "ble.", "bt.help", "bt.status", hdlBt) == FALSE);

    /* Unregister removes family from dispatch, count, help, and features. */
    CHECK(dagu_cmd_unregister(nullptr) == FALSE);
    CHECK(dagu_cmd_unregister("") == FALSE);
    CHECK(dagu_cmd_unregister("missing") == FALSE);
    CHECK(dagu_cmd_unregister("bt") == TRUE);
    CHECK(dagu_cmd_unregister("bt") == FALSE);
    CHECK_U32(dagu_cmd_count(), 0u);
    sinkReset(&sink);
    CHECK(dagu_cmd_dispatch("bt.status", sinkEmit, &sink) == FALSE);
    dagu_cmd_emit_features(sinkEmit, &sink);
    CHECK_U32(sink.len, 0u);

    /* After unregister, the same family name may register with a new handler. */
    CHECK(dagu_cmd_register("bt", "bt.", "bt2.help", "bt.v2", hdlWifi) == TRUE);
    CHECK_U32(dagu_cmd_count(), 1u);

    /* Fill to exact capacity (32 families) using stack-formatted strings. */
    dagu_cmd_reset_for_test();
    for (UINT32 i = 0u; i < DAGU_CMD_MAX_FAMILIES; ++i) {
        CHAR8 fam[32];
        CHAR8 pfx[32];
        std::snprintf(fam, sizeof(fam), "fam_%02u", static_cast<unsigned>(i));
        std::snprintf(pfx, sizeof(pfx), "f%02u.", static_cast<unsigned>(i));
        CHECK(dagu_cmd_register(fam, pfx, fam, fam, hdlSensor) == TRUE);
    }
    CHECK_U32(dagu_cmd_count(), DAGU_CMD_MAX_FAMILIES);

    /* 33rd distinct family refused, while idempotent re-register on full table still succeeds. */
    CHECK(dagu_cmd_register("fam_overflow", "ov.", nullptr, nullptr, hdlSensor) == FALSE);
    CHECK(dagu_cmd_register("fam_00", "f00.", "fam_00", "fam_00", hdlSensor) == TRUE);
    CHECK_U32(dagu_cmd_count(), DAGU_CMD_MAX_FAMILIES);

    /* Freeing one slot allows registering a new family. */
    CHECK(dagu_cmd_unregister("fam_15") == TRUE);
    CHECK_U32(dagu_cmd_count(), DAGU_CMD_MAX_FAMILIES - 1u);
    CHECK(dagu_cmd_register("fam_replacement", "rep.", nullptr, nullptr, hdlAudio) == TRUE);
    CHECK_U32(dagu_cmd_count(), DAGU_CMD_MAX_FAMILIES);
    sinkReset(&sink);
    CHECK(dagu_cmd_dispatch("rep.ping", sinkEmit, &sink) == TRUE);
    CHECK(std::strcmp(sink.buf, "audio:rep.ping") == 0);
}

int main(void)
{
    testTwelveDaguFamilies();
    testPriorityExactMultiFallbackAndFallthrough();
    testEmitHelpAndFeatures();
    testUnregisterIdempotencyAndFullTable();

    std::printf("cmd_registry_test: %d checks, %d failed\n", g_checks, g_failures);
    return (g_failures == 0) ? 0 : 1;
}

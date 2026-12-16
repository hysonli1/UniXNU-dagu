/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* dagu Layer 2 board console command manifest implementation (Wave 4 W4-3 Part B).
 *
 * Registers every external non-USB console command family into Layer 0
 * DaguCmdRegistry (package/core/Common/debug/DaguCmdRegistry.{h,cpp}) and owns
 * the thin `rtc.*` console command wrapper over package/drivers/Power/rtc's C exports.
 *
 * Zero IOKit, zero heap allocation, zero libc, zero static constructors:
 * every file-scope object is compile-time constant or zero-initialised .bss.
 */
#include "DaguBoardCmds.h"

#include "debug/DaguCmdRegistry.h"
#include "debug/DebugUtil.h"
/* `syshook.*` (package/core/SysHook/core/SysHookConsole.cpp): the OS-policy console family. The header
 * gives the exact signature; the declaration is repeated weak below because this manifest is the
 * one place that decides which optional archives are present in the link. */
#include "core/SysHook/SysHook.h"

/* Optional external command families linked into the kernel via
 * CONFIG_XNU_EXTRA_LD_ARCHIVES. Declared weak_import so any archive omitted
 * from a minimal build resolves to NULL and is cleanly skipped at registration
 * time, while linked archives (including boot-inert lazy probes such as
 * dagu-bt=0 / dagu-wifi=0 / dagu-video=0) register once and answer commands
 * on demand. */
extern "C" {
BOOL dagu_hud_handle_command(const CHAR8 *raw, DaguCmdEmitFn out, VOID *ctx)
    __attribute__((weak_import));
BOOL hw_mon_handle_command(const CHAR8 *raw, DaguCmdEmitFn out, VOID *ctx)
    __attribute__((weak_import));
BOOL dagu_battery_handle_command(const CHAR8 *cmd, DaguCmdEmitFn emit, VOID *ctx)
    __attribute__((weak_import));
BOOL dagu_sensors_handle_command(const CHAR8 *cmd, DaguCmdEmitFn emit, VOID *ctx)
    __attribute__((weak_import));
BOOL dagu_audio_handle_command(const CHAR8 *cmd, DaguCmdEmitFn emit, VOID *ctx)
    __attribute__((weak_import));
BOOL dagu_epss_handle_command(const CHAR8 *cmd, DaguCmdEmitFn emit, VOID *ctx)
    __attribute__((weak_import));
BOOL dagu_chg_handle_command(const CHAR8 *cmd, DaguCmdEmitFn emit, VOID *ctx)
    __attribute__((weak_import));
BOOL dagu_bt_handle_command(const CHAR8 *cmd, DaguCmdEmitFn emit, VOID *ctx)
    __attribute__((weak_import));
BOOL dagu_wifi_handle_command(const CHAR8 *cmd, DaguCmdEmitFn emit, VOID *ctx)
    __attribute__((weak_import));
BOOL dagu_video_handle_command(const CHAR8 *cmd, DaguCmdEmitFn emit, VOID *ctx)
    __attribute__((weak_import));
/* SysHook console family (`syshook.status` / `syshook.sandbox` / `syshook.help`). Different
 * signature from the families above: it writes one bounded buffer instead of emitting, because
 * SysHook must answer the same three commands from a host unit test with no registry. */
BOOL dagu_syshook_handle_command(const CHAR8 *cmd, CHAR8 *out, UINTN cap)
    __attribute__((weak_import));

/* PM8150 SPMI hardware wall clock exports (package/drivers/Power/rtc/DaguRtc.cpp). */
VOID  dagu_rtc_snapshot(CHAR8 *out, UINTN cap) __attribute__((weak_import));
INT32 dagu_rtc_set_wall(UINT64 unix_secs) __attribute__((weak_import));
} /* extern "C" */

namespace {

inline BOOL isHorizSpace(CHAR8 c)
{
    return (c == ' ' || c == '\t') ? TRUE : FALSE;
}

inline BOOL isLineTerm(CHAR8 c)
{
    return (c == '\0' || c == '\r' || c == '\n') ? TRUE : FALSE;
}

inline BOOL isTokenDelim(CHAR8 c)
{
    return (isHorizSpace(c) != FALSE || isLineTerm(c) != FALSE) ? TRUE : FALSE;
}

BOOL tokenExact(const CHAR8 *s, const CHAR8 *lit)
{
    while (*lit != '\0') {
        if (*s != *lit) {
            return FALSE;
        }
        ++s;
        ++lit;
    }
    while (isHorizSpace(*s) != FALSE) {
        ++s;
    }
    return isLineTerm(*s);
}

BOOL startsWithToken(const CHAR8 *s, const CHAR8 *lit)
{
    while (*lit != '\0') {
        if (*s != *lit) {
            return FALSE;
        }
        ++s;
        ++lit;
    }
    return isTokenDelim(*s);
}

UINTN appendStr(CHAR8 *dst, UINTN cap, UINTN pos, const CHAR8 *src)
{
    if (cap == 0u || src == nullptr) {
        return pos;
    }
    while (*src != '\0' && pos + 1u < cap) {
        dst[pos++] = *src++;
    }
    dst[pos] = '\0';
    return pos;
}

UINTN appendU64Dec(CHAR8 *dst, UINTN cap, UINTN pos, UINT64 value)
{
    CHAR8 digits[24];
    UINTN count = 0u;
    do {
        digits[count++] = static_cast<CHAR8>('0' + (value % 10u));
        value /= 10u;
    } while (value != 0u && count < sizeof(digits));

    while (count > 0u && pos + 1u < cap) {
        dst[pos++] = digits[--count];
    }
    if (cap > 0u) {
        dst[pos] = '\0';
    }
    return pos;
}

UINTN appendI32Dec(CHAR8 *dst, UINTN cap, UINTN pos, INT32 value)
{
    UINT64 mag = 0u;
    if (value < 0) {
        if (pos + 1u < cap) {
            dst[pos++] = '-';
            dst[pos] = '\0';
        }
        mag = 0u - static_cast<UINT64>(static_cast<INT64>(value));
    } else {
        mag = static_cast<UINT64>(value);
    }
    return appendU64Dec(dst, cap, pos, mag);
}

/* Parse a full 64-bit decimal run and require end-of-line after it. 64-bit on purpose:
 * "2100-01-01" is past 2^31, so a 32-bit parse would quietly refuse the top of the range
 * accepted by package/drivers/Power/rtc. */
BOOL rtcParseWall(const CHAR8 *p, UINT64 *out)
{
    while (isHorizSpace(*p) != FALSE) {
        ++p;
    }
    if (*p < '0' || *p > '9') {
        return FALSE;
    }
    UINT64 value = 0u;
    while (*p >= '0' && *p <= '9') {
        if (value > (0xFFFFFFFFFFFFFFFFULL - 9ULL) / 10ULL) {
            return FALSE;
        }
        value = value * 10ULL + static_cast<UINT64>(*p - '0');
        ++p;
    }
    while (isHorizSpace(*p) != FALSE) {
        ++p;
    }
    if (isLineTerm(*p) == FALSE) {
        return FALSE;
    }
    *out = value;
    return TRUE;
}

/* DebugUtil v2 runtime controls: log.{help,level,status,list,enable,screen} and trace.*.
 * Bare `log`, `replay`, `log.on`, and `log.off` are declined (FALSE) so the USB console's
 * own klog replay / live-stream commands handle them unchanged. */
BOOL daguBoardDebugHandleCommand(const CHAR8 *cmd, DaguCmdEmitFn emit, VOID *ctx)
{
    return DebugUtil::HandleCommand(cmd, emit, ctx) ? TRUE : FALSE;
}

/* `syshook.*` adapter: SysHook formats into a bounded buffer, the registry wants an emit callback.
 * The buffer is one kernel stack frame (the largest family renders the mount-record table) and is
 * emitted verbatim, so the text the USB console prints is SysHook's own. */
BOOL daguBoardSysHookHandleCommand(const CHAR8 *cmd, DaguCmdEmitFn emit, VOID *ctx)
{
    if (cmd == nullptr || emit == nullptr) {
        return FALSE;
    }
    CHAR8 line[1024];
    if (dagu_syshook_handle_command(cmd, line, sizeof(line)) == FALSE) {
        return FALSE;
    }
    emit(ctx, line);
    return TRUE;
}

/* PM8150 wall-clock console surface (`rtc.status` / `rtc` / `rtc.set <unix_secs>` / `rtc.help`). */
BOOL daguBoardRtcHandleCommand(const CHAR8 *raw, DaguCmdEmitFn emit, VOID *ctx)
{
    if (raw == nullptr || emit == nullptr) {
        return FALSE;
    }
    const CHAR8 *p = raw;
    while (isHorizSpace(*p) != FALSE) {
        ++p;
    }

    if (tokenExact(p, "rtc.help") != FALSE) {
        emit(ctx, "[rtc] commands: rtc.status | rtc.set <unix_secs> | rtc.help\r\n");
        emit(ctx, "[rtc] rtc.status   PM8150 counter, learned offset, computed wall time and its "
                  "source, XNU calendar, build floor, read/set counters\r\n");
        emit(ctx, "[rtc] rtc.set      set the system clock through XNU's own entry; the driver "
                  "learns the offset and never writes the PMIC\r\n");
        return TRUE;
    }
    if (tokenExact(p, "rtc.status") != FALSE || tokenExact(p, "rtc") != FALSE) {
        if (&dagu_rtc_snapshot == nullptr) {
            emit(ctx, "[rtc] the RTC object is not in this kernel (package/drivers/Power/rtc)\r\n");
            return TRUE;
        }
        CHAR8 line[384];
        line[0] = '\0';
        dagu_rtc_snapshot(line, sizeof(line));
        if (line[0] != '\0') {
            emit(ctx, line);
        } else {
            emit(ctx, "[rtc] the driver produced no snapshot\r\n");
        }
        return TRUE;
    }
    if (startsWithToken(p, "rtc.set") != FALSE) {
        if (&dagu_rtc_set_wall == nullptr) {
            emit(ctx, "[rtc] the RTC object is not in this kernel (package/drivers/Power/rtc)\r\n");
            return TRUE;
        }
        UINT64 secs = 0u;
        /* "rtc.set" alone (7 chars) reaches the parser with an empty tail -> usage error. */
        if (rtcParseWall(p + 7, &secs) == FALSE) {
            emit(ctx, "[rtc] usage: rtc.set <unix_secs>\r\n");
            return TRUE;
        }
        const INT32 rc = dagu_rtc_set_wall(secs);
        CHAR8 buf[192];
        UINTN pos = 0u;
        buf[0] = '\0';
        if (rc == 0) {
            pos = appendStr(buf, sizeof(buf), pos, "[rtc] system clock set to ");
            pos = appendU64Dec(buf, sizeof(buf), pos, secs);
            (VOID)appendStr(buf, sizeof(buf), pos, "\r\n");
            emit(ctx, buf);
            if (&dagu_rtc_snapshot != nullptr) {
                CHAR8 line[384];
                line[0] = '\0';
                dagu_rtc_snapshot(line, sizeof(line));
                if (line[0] != '\0') {
                    emit(ctx, line);
                }
            }
        } else {
            pos = appendStr(buf, sizeof(buf), pos, "[rtc] refused (");
            pos = appendI32Dec(buf, sizeof(buf), pos, rc);
            (VOID)appendStr(buf, sizeof(buf), pos,
                            "): outside 2020-01-01..2100-01-01, or dagu-rtc is 0\r\n");
            emit(ctx, buf);
        }
        return TRUE;
    }
    return FALSE;
}

VOID registerIfPresent(const CHAR8 *family, const CHAR8 *prefix, const CHAR8 *helpLine,
                       const CHAR8 *features, DaguCmdHandlerFn handler)
{
    if (handler != nullptr) {
        (VOID)dagu_cmd_register(family, prefix, helpLine, features, handler);
    }
}

} /* namespace */

extern "C" VOID dagu_board_cmds_register_all(VOID)
{
    registerIfPresent(
        "debug",
        "log.,trace.",
        "  debug: log.help / log.level <mod> <v|d|i|w|e> <mask> / log.status / log.list / "
        "log.enable / log.screen / trace.on trace.off trace.clear trace.status "
        "trace.dump [N|first count] trace.help",
        "log.help log.level log.status log.list log.enable log.screen "
        "trace.on trace.off trace.clear trace.status trace.dump trace.help",
        daguBoardDebugHandleCommand);

    registerIfPresent(
        "hud",
        "hud.",
        "  hud: hud.on hud.off hud.pos <tl|tr|bl|br> hud.status hud.help",
        "hud.on hud.off hud.pos hud.status hud.help",
        dagu_hud_handle_command);

    registerIfPresent(
        "hwmon",
        "hwmon.",
        "  hwmon: hwmon.list [prefix] / hwmon.read [query] / hwmon.logs / "
        "hwmon.log [src] [cursor|tail] [max] / hwmon.mask [group|all] [mask] / "
        "hwmon.write <path> <value> / hwmon.help",
        "hwmon.list hwmon.read hwmon.logs hwmon.log hwmon.mask hwmon.write hwmon.help",
        hw_mon_handle_command);

    registerIfPresent(
        "battery",
        "battery.",
        "  battery: battery.status / battery.help",
        "battery.status battery.help",
        dagu_battery_handle_command);

    registerIfPresent(
        "sensor",
        "sensor.",
        "  sensor: sensor.status sensor.lid <open|close|auto> "
        "sensor.orient <p|ll|lr|ud|raw X Y Z> sensor.motion <on|off|ts 0|1|2> sensor.help",
        "sensor.status sensor.lid sensor.orient sensor.motion sensor.help",
        dagu_sensors_handle_command);

    registerIfPresent(
        "audio",
        "audio.",
        "  audio: audio.survey [run] audio.amp [probe|nopulse] audio.help",
        "audio.survey audio.amp audio.help",
        dagu_audio_handle_command);

    registerIfPresent(
        "cpu",
        "cpu.",
        "  cpu: cpu.freq [<0|1|2> <mhz> | <0|1|2> idx <N> | mode <0|1|2|3> | reset] "
        "cpu.lut [0|1|2] cpu.help",
        "cpu.freq cpu.lut cpu.help",
        dagu_epss_handle_command);

    registerIfPresent(
        "chg",
        "chg.",
        "  chg: chg.status / chg.limit <mA> / chg.en <0|1> / chg.apply / chg.help",
        "chg.status chg.limit chg.en chg.apply chg.help",
        dagu_chg_handle_command);

    registerIfPresent(
        "bt",
        "bt.",
        "  bt: bt.status / bt.probe [noreset] / bt.trace [all|clear] / bt.help",
        "bt.status bt.probe bt.trace bt.help",
        dagu_bt_handle_command);

    registerIfPresent(
        "wifi",
        "wifi.",
        "  wifi: wifi.status / wifi.probe / wifi.help",
        "wifi.status wifi.probe wifi.help",
        dagu_wifi_handle_command);

    registerIfPresent(
        "video",
        "video.",
        "  video: video.status / video.probe / video.help",
        "video.status video.probe video.help",
        dagu_video_handle_command);

    registerIfPresent(
        "rtc",
        "rtc.,rtc",
        "  rtc: rtc.status / rtc.set <unix_secs> / rtc.help",
        "rtc.status rtc.set rtc.help",
        daguBoardRtcHandleCommand);

    /* SysHook owns the mount policy and the OS sandbox/Metal profile tables. Registered only when
     * the force-loaded archive is actually in the link, so `help`/`features` never advertise a
     * family whose weak import would answer nothing. */
    registerIfPresent(
        "syshook",
        "syshook.",
        "  syshook: syshook.status / syshook.sandbox / syshook.help",
        "syshook.status syshook.sandbox syshook.help",
        (&dagu_syshook_handle_command != nullptr) ? daguBoardSysHookHandleCommand : nullptr);
}

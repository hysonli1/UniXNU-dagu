#!/bin/sh
# Host unit tests for package/UsbDagu (no IOKit, no USB, no device):
#
#   1. tests/usbmux_test.cpp linked against the real DaguUsbMux.cpp:
#      pins the captured macOS usbmuxd version & SYN frames, header/TCP codecs, checksum,
#      device-side TCP state machine, session table, and 64 KiB bulk-stream reassembler.
#   2. tests/board_cmds_test.cpp linked against the real Layer 2 board command manifest
#      (package/Board/dagu/DaguBoardCmds.cpp), Layer 0 registry (DaguCmdRegistry.cpp),
#      and hosted DebugUtil (DebugUtil/DebugTrace/DebugConsole):
#      verifies all 13 external command families (including the buffer-shaped syshook.* family
#      through DaguBoardCmds' adapter), USB fallthrough for log/replay/log.on/log.off,
#      rtc.* parsing/refusal/help, unknown command rejection, and help/features emission.
#   3. C11 header probe + macho_gate.py zero-ctor / export gate on DaguBoardCmds.o.
#   4. Weak-absent link probe verifying absent optional archives are skipped cleanly and
#      missing RTC hooks report cleanly without crashing.
#
# Every source is built with -Wall -Wextra -Werror -fsanitize=address,undefined, because
# a warning or an out-of-bounds access here is one in the kernel build.
set -eu

USBDAGU=$(cd "$(dirname "$0")/.." && pwd -P)
REPO=$(cd "$USBDAGU/../.." && pwd -P)
COMMON="$REPO/package/Common"
BOARD="$REPO/package/Board/dagu"
CXX=${CXX:-clang++}
CC=${CC:-clang}
OUT=${TMPDIR:-/tmp}/dagu-usb-host-tests.$$
rm -rf "$OUT"
mkdir -p "$OUT"
trap 'rm -rf "$OUT"' EXIT INT TERM

# Same toolchain the build chain uses; fall back to the default SDK on non-macOS hosts.
if command -v xcrun >/dev/null 2>&1; then
    SDKROOT=$(xcrun --show-sdk-path)
    SYSROOT_FLAG="-isysroot $SDKROOT"
    CODESIGN_FLAG="-Wl,-adhoc_codesign"
    WEAK_LOOKUP_FLAG="-Wl,-undefined,dynamic_lookup"
else
    SDKROOT=""
    SYSROOT_FLAG=""
    CODESIGN_FLAG=""
    WEAK_LOOKUP_FLAG=""
fi

COMMON_FLAGS="-Wall -Wextra -Werror -fsanitize=address,undefined -fno-omit-frame-pointer -O1"

echo "== usb: usbmux protocol core (frames, TCP segments, state machine, stream)"
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG $COMMON_FLAGS $CODESIGN_FLAG -std=gnu++2b \
    -I"$COMMON" \
    -I"$USBDAGU" \
    "$USBDAGU/tests/usbmux_test.cpp" \
    "$USBDAGU/DaguUsbMux.cpp" \
    -o "$OUT/usbmux-test"

if ! "$OUT/usbmux-test" > "$OUT/usbmux.log" 2>&1; then
    cat "$OUT/usbmux.log"
    echo "usb: $OUT/usbmux-test FAILED" >&2
    exit 1
fi
cat "$OUT/usbmux.log"

MUX_CHECKS=$(grep -o '[0-9][0-9]* checks' "$OUT/usbmux.log" | tail -n 1 | cut -d' ' -f1)
if [ -z "$MUX_CHECKS" ]; then
    echo "usb: usbmux_test printed no check count" >&2
    exit 1
fi

echo "== usb: DaguBoardCmds + DaguCmdRegistry dispatch across all 13 external families"
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG $COMMON_FLAGS $CODESIGN_FLAG -std=gnu++2b \
    -DDEBUGUTIL_HOSTED \
    -I"$REPO/package" \
    -I"$BOARD" \
    -I"$COMMON" \
    -I"$COMMON/DebugUtil" \
    "$USBDAGU/tests/board_cmds_test.cpp" \
    "$BOARD/DaguBoardCmds.cpp" \
    "$COMMON/DebugUtil/DaguCmdRegistry.cpp" \
    "$COMMON/DebugUtil/DebugUtil.cpp" \
    "$COMMON/DebugUtil/DebugTrace.cpp" \
    "$COMMON/DebugUtil/DebugConsole.cpp" \
    -o "$OUT/board-cmds-test"

if ! "$OUT/board-cmds-test" > "$OUT/board-cmds.log" 2>&1; then
    cat "$OUT/board-cmds.log"
    echo "usb: $OUT/board-cmds-test FAILED" >&2
    exit 1
fi
cat "$OUT/board-cmds.log"

CMD_CHECKS=$(grep -o '[0-9][0-9]* checks' "$OUT/board-cmds.log" | tail -n 1 | cut -d' ' -f1)
if [ -z "$CMD_CHECKS" ]; then
    echo "usb: board_cmds_test printed no check count" >&2
    exit 1
fi

echo "== usb: DaguBoardCmds.o zero-ctor gate (macho_gate.py) and C11 header check"
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG -Wall -Wextra -Werror -fno-exceptions -fno-rtti -O1 -std=c++20 \
    -I"$REPO/package" \
    -I"$BOARD" \
    -I"$COMMON" \
    -I"$COMMON/DebugUtil" \
    -c "$BOARD/DaguBoardCmds.cpp" -o "$OUT/DaguBoardCmds.o"

cat > "$OUT/board_cmds_c11_probe.c" <<'PROBE'
#include "Board/dagu/DaguBoardCmds.h"

int main(void)
{
    VOID (*fn)(VOID) = dagu_board_cmds_register_all;
    return (fn != NULL) ? 0 : 1;
}
PROBE
# shellcheck disable=SC2086
$CC $SYSROOT_FLAG -Wall -Wextra -Werror -std=c11 \
    -I"$REPO/package" -I"$BOARD" -I"$COMMON" \
    -c "$OUT/board_cmds_c11_probe.c" -o "$OUT/board_cmds_c11_probe.o"
echo "   c11 header probe: PASS"

if [ -n "$SDKROOT" ] && command -v python3 >/dev/null 2>&1; then
    python3 - "$COMMON/gate" "$OUT/DaguBoardCmds.o" <<'GATE'
import sys
from pathlib import Path

gate_dir, obj_path = sys.argv[1], Path(sys.argv[2])
sys.dont_write_bytecode = True
sys.path.insert(0, gate_dir)
import macho_gate

macho_gate.assert_mod_init_slots(obj_path, 0)
macho_gate.assert_no_ctors(obj_path)
macho_gate.assert_required_symbols(obj_path, ["dagu_board_cmds_register_all"])
print("   macho_gate: PASS (0 __mod_init_func slots, 0 ctors, dagu_board_cmds_register_all exported)")
GATE
fi

WEAK_CHECKS=0
if [ -n "$WEAK_LOOKUP_FLAG" ]; then
    echo "== usb: weak-absent optional archives probe (only debug + rtc registered)"
    cat > "$OUT/weak_absent_test.cpp" <<'WEAKTEST'
#include "Board/dagu/DaguBoardCmds.h"
#include "DebugUtil/DaguCmdRegistry.h"

#include <cstdio>
#include <cstring>

static int g_checks;
static int g_failures;

#define CHECK(c) do { ++g_checks; if (!(c)) { ++g_failures; std::printf("FAIL %d: %s\n", __LINE__, #c); } } while (0)

struct Sink { CHAR8 buf[1024]; UINTN len; };
static VOID sinkEmit(VOID *ctx, const CHAR8 *str)
{
    Sink *s = static_cast<Sink *>(ctx);
    if (!str) return;
    UINTN n = std::strlen(str);
    if (s->len + n < sizeof(s->buf)) {
        std::memcpy(s->buf + s->len, str, n);
        s->len += n;
        s->buf[s->len] = '\0';
    }
}

int main(void)
{
    dagu_cmd_reset_for_test();
    dagu_board_cmds_register_all();
    /* Only always-present debug + rtc register; all 10 absent weak families skip cleanly.
     * syshook is the case worth pinning: its adapter is a strong local function, so the
     * registration must still be skipped when the archive behind the weak import is absent. */
    CHECK(dagu_cmd_count() == 2u);

    Sink s = {{}, 0u};
    CHECK(dagu_cmd_dispatch("sensor.status", sinkEmit, &s) == FALSE);
    CHECK(dagu_cmd_dispatch("bt.probe", sinkEmit, &s) == FALSE);
    CHECK(dagu_cmd_dispatch("wifi.probe", sinkEmit, &s) == FALSE);
    CHECK(dagu_cmd_dispatch("video.probe", sinkEmit, &s) == FALSE);
    CHECK(dagu_cmd_dispatch("syshook.status", sinkEmit, &s) == FALSE);
    CHECK(dagu_cmd_dispatch("log.status", sinkEmit, &s) == TRUE);

    s.buf[0] = '\0'; s.len = 0u;
    CHECK(dagu_cmd_dispatch("rtc.status", sinkEmit, &s) == TRUE);
    CHECK(std::strstr(s.buf, "not in this kernel") != nullptr);

    s.buf[0] = '\0'; s.len = 0u;
    CHECK(dagu_cmd_dispatch("rtc.set 1700000000", sinkEmit, &s) == TRUE);
    CHECK(std::strstr(s.buf, "not in this kernel") != nullptr);

    std::printf("weak_absent_test: %d checks, %d failures\n", g_checks, g_failures);
    return (g_failures == 0) ? 0 : 1;
}
WEAKTEST
    # shellcheck disable=SC2086
    $CXX $SYSROOT_FLAG $COMMON_FLAGS $CODESIGN_FLAG $WEAK_LOOKUP_FLAG -std=gnu++2b \
        -DDEBUGUTIL_HOSTED \
        -I"$REPO/package" \
        -I"$BOARD" \
        -I"$COMMON" \
        -I"$COMMON/DebugUtil" \
        "$OUT/weak_absent_test.cpp" \
        "$BOARD/DaguBoardCmds.cpp" \
        "$COMMON/DebugUtil/DaguCmdRegistry.cpp" \
        "$COMMON/DebugUtil/DebugUtil.cpp" \
        "$COMMON/DebugUtil/DebugTrace.cpp" \
        "$COMMON/DebugUtil/DebugConsole.cpp" \
        -o "$OUT/weak-absent-test"

    if ! "$OUT/weak-absent-test" > "$OUT/weak-absent.log" 2>&1; then
        cat "$OUT/weak-absent.log"
        echo "usb: $OUT/weak-absent-test FAILED" >&2
        exit 1
    fi
    cat "$OUT/weak-absent.log"
    WEAK_CHECKS=$(grep -o '[0-9][0-9]* checks' "$OUT/weak-absent.log" | tail -n 1 | cut -d' ' -f1)
fi

TOTAL_CHECKS=$((MUX_CHECKS + CMD_CHECKS + WEAK_CHECKS))
echo "== usb: all host test suites PASS ($TOTAL_CHECKS checks: usbmux=$MUX_CHECKS, board_cmds=$CMD_CHECKS, weak_absent=$WEAK_CHECKS)"

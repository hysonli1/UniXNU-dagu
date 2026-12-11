#!/bin/sh
# Host unit tests for package/common/qcom/DaguSpmiV5.h -- the shared SPMI v5 arbiter
# interface that Buttons, Sensors and Power/charging all call instead of re-deriving the
# PMIC arbiter addresses.
#
# One device-free suite, tests/spmi_v5_test.cpp, over a fake register file that answers the
# same four windows the board's device tree declares ("core", "chnls", "obsrvr", "cnfg").
# It pins the constants against fdt.dts:4144 and against the kernel driver's offsets, then
# exercises the command word, the PPID->APID and ownership decode, the observer read, the
# chnls write, the EE0-only write gate and the STATUS error ranking.
#
# Everything is built with -Wall -Wextra -Werror -fsanitize=address,undefined: a warning
# or an out-of-bounds access here is one in the kernel build. The header must also still
# compile as plain C11 (it is included from the kernel side as much as from a host test),
# so the script compiles it twice and fails on either.
#
# The script exits non-zero as soon as anything fails, and prints the check count the suite
# reported, so the banner never drifts from what actually ran.
set -eu

HERE=$(cd "$(dirname "$0")" && pwd -P)
QCOM=$(cd "$HERE/.." && pwd -P)
COMMON=$(cd "$QCOM/.." && pwd -P)
CXX=${CXX:-clang++}
CC=${CC:-clang}
OUT=${TMPDIR:-/tmp}/dagu-spmi-v5-host-tests.$$
rm -rf "$OUT"
mkdir -p "$OUT"
trap 'rm -rf "$OUT"' EXIT INT TERM

# Same toolchain the build chain uses; fall back to the default SDK on non-macOS hosts.
if command -v xcrun >/dev/null 2>&1; then
    SDKROOT=$(xcrun --show-sdk-path)
    SYSROOT_FLAG="-isysroot $SDKROOT"
else
    SYSROOT_FLAG=""
fi

COMMON_FLAGS="-Wall -Wextra -Werror -fsanitize=address,undefined -fno-omit-frame-pointer -O1"

echo "== spmi: DaguSpmiV5.h compiles as C11 (the kernel half includes it too)"
cat > "$OUT/c11_probe.c" <<'PROBE'
#include "DaguSpmiV5.h"

int main(void)
{
    DaguSpmiV5Bus bus;

    daguSpmiV5BusReset(&bus);
    if (daguSpmiV5Cmd(DAGU_SPMI_V5_OP_EXT_READL, 0x06U, 1U) != 0x08000060U) {
        return 1;
    }
    return (daguSpmiV5Ppid(2U, 0x1000U) == 0x210U) ? 0 : 1;
}
PROBE
# shellcheck disable=SC2086
$CC $SYSROOT_FLAG -Wall -Wextra -Werror -std=c11 -I"$COMMON" -I"$QCOM" \
    "$OUT/c11_probe.c" -o "$OUT/c11-probe"
"$OUT/c11-probe"

echo "== spmi: v5 arbiter constants, command encoding, APID/owner, observer read, chnls write, gate"
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG $COMMON_FLAGS -std=gnu++2b \
    -I"$COMMON" \
    -I"$QCOM" \
    "$HERE/spmi_v5_test.cpp" \
    -o "$OUT/spmi-v5-test"

if ! "$OUT/spmi-v5-test" > "$OUT/suite.log" 2>&1; then
    cat "$OUT/suite.log"
    echo "spmi: $OUT/spmi-v5-test FAILED" >&2
    exit 1
fi
cat "$OUT/suite.log"

CHECKS=$(grep -o '[0-9][0-9]* checks' "$OUT/suite.log" | tail -n 1 | cut -d' ' -f1)
if [ -z "$CHECKS" ]; then
    echo "spmi: spmi_v5_test printed no check count" >&2
    exit 1
fi

echo "== spmi: all host test suites PASS ($CHECKS checks)"

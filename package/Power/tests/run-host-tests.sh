#!/bin/sh
# Host unit tests for package/Power (no IOKit, no kernel, no device).
#
# Two device-free suites, both built with -Wall -Wextra -Werror and run under
# -fsanitize=address,undefined, because a warning or an out-of-bounds index here is the same
# mistake that would take the machine down once the same header is linked into the kernel:
#
#   1. power_host_test.cpp  the M0 PE_halt_restart dispatch (DaguPowerDispatch.h): every kPE*
#                           type code against every PSCI capability combination, so a panic
#                           notification can never be turned into a firmware transition.
#   2. epss_core_test.cpp   the M4-B EPSS frequency-planning core (DaguEpssCore.h): the SM8250-AC
#                           Silver/Gold/Prime LUT shapes, the maxCores-1 thermal row and the
#                           boost rows that must never be selected, cap boundaries, refusals for
#                           non-monotonic/empty/all-thermal tables, the vote/restore state
#                           machine (no-op restore before a vote, exact restore after one), the raw
#                           LUT observation `cpu.lut` prints when a decode is refused, the
#                           core_count reconcile (over-declarations only; anything that could park a
#                           core stays refused), the rounded-MHz cap boundary the device tripped on
#                           (1478.4 MHz answers a 1478 request), and the three tables the v53 probe
#                           actually read (logical LUT flag 4 on all clusters, prime cc=0x18).
#
# The script fails as soon as one suite fails or one sanitizer fires, and reports the total it
# actually ran. The M0 suite predates the counting convention below -- it prints only "ok" when
# everything passes -- so its share is counted from the source: one Check(...) call per line,
# minus the definition. Calls inside the suite's loops execute more than once, so that number is
# a floor rather than an exact execution count; the new suite reports its own.
set -eu

POWER=$(cd "$(dirname "$0")/.." && pwd -P)
REPO=$(cd "$POWER/../.." && pwd -P)
CXX=${CXX:-clang++}
OUT=${TMPDIR:-/tmp}/dagu-power-host-tests.$$
rm -rf "$OUT"
mkdir -p "$OUT"
trap 'rm -rf "$OUT"' EXIT INT TERM

# The SDK's headers on Darwin, asked for with xcrun (the same toolchain the build chain uses).
SYSROOT_FLAG=
if [ "$(uname -s)" = "Darwin" ] && command -v xcrun >/dev/null 2>&1; then
    SDK=$(xcrun --show-sdk-path 2>/dev/null || true)
    if [ -n "$SDK" ]; then
        SYSROOT_FLAG="-isysroot $SDK"
    fi
fi

COMMON_FLAGS="-Wall -Wextra -Werror -fsanitize=address,undefined -fno-omit-frame-pointer -g"

CHECKS=0

# Runs one suite that reports its own "<n> checks" summary line, echoes its output, and adds the
# count it printed. A suite that fails exits non-zero and aborts the script here, so the count is
# never taken from a partial run.
run_counted_suite() {
    if ! "$1" > "$OUT/suite.log" 2>&1; then
        cat "$OUT/suite.log"
        echo "power: $1 FAILED" >&2
        exit 1
    fi
    cat "$OUT/suite.log"
    count=$(grep -o '[0-9][0-9]* checks' "$OUT/suite.log" | tail -n 1 | cut -d' ' -f1)
    if [ -z "$count" ]; then
        echo "power: $1 printed no check count" >&2
        exit 1
    fi
    LAST_CHECK_COUNT=$count
    CHECKS=$((CHECKS + count))
}

# The M0 suite's share, see the header comment. Kept as a function so the subtraction and the
# "it must not be empty" check live in one place.
m0_check_count() {
    sites=$(grep -c 'Check(' "$POWER/tests/power_host_test.cpp")
    if [ -z "$sites" ] || [ "$sites" -le 1 ]; then
        echo "power: cannot count the M0 suite's checks" >&2
        exit 1
    fi
    echo $((sites - 1))
}

echo "== power: M0 PE_halt_restart dispatch (every kPE* value, every PSCI capability)"
M0_CHECKS=$(m0_check_count)
# DAGU_POWER_HOSTED makes DaguPowerDispatch.h supply its own copy of the kPE* enum instead of
# including <IOKit/IOPlatformExpert.h>, which is what lets this compile on the host.
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG $COMMON_FLAGS -std=c++17 -O1 -DDAGU_POWER_HOSTED \
    -I"$REPO/package/common" \
    -I"$POWER" \
    "$POWER/tests/power_host_test.cpp" \
    -o "$OUT/power-host-test"
if ! "$OUT/power-host-test" > "$OUT/m0.log" 2>&1; then
    cat "$OUT/m0.log"
    echo "power: $OUT/power-host-test FAILED" >&2
    exit 1
fi
cat "$OUT/m0.log"
echo "power: M0 dispatch suite: $M0_CHECKS check sites (loops widen the executed count)"
CHECKS=$((CHECKS + M0_CHECKS))

echo "== power: M4-B EPSS core (LUT decode, cap selection, vote/restore)"
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG $COMMON_FLAGS -std=c++17 -O1 \
    -I"$REPO/package/common" \
    -I"$POWER" \
    "$POWER/tests/epss_core_test.cpp" \
    -o "$OUT/epss-core-test"
run_counted_suite "$OUT/epss-core-test"
EPSS_CHECKS=$LAST_CHECK_COUNT

echo "== power: both host test suites PASS" \
     "($CHECKS checks: $EPSS_CHECKS EPSS + $M0_CHECKS M0 sites)"

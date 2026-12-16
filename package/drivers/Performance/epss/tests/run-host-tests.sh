#!/bin/sh
# Host unit tests for package/drivers/Performance/epss (no IOKit, no kernel, no device).
#
# Two halves of the same module are checked here, both with -Wall -Wextra -Werror under
# -fsanitize=address,undefined because a warning or an out-of-bounds index is exactly the mistake
# that would take the machine down once the same headers are linked into the kernel:
#
#   1. DaguEpssCore.h   the pure EPSS frequency-planning core: the SM8250-AC Silver/Gold/Prime LUT
#                       shapes, the maxCores-1 thermal row and the boost rows that must never be
#                       selected, cap boundaries, refusals for non-monotonic/empty/all-thermal
#                       tables, the vote/restore state machine, the raw LUT observation `cpu.lut`
#                       prints when a decode is refused, the core_count reconcile (over-declarations
#                       only; anything that could park a core stays refused), the rounded-MHz cap
#                       boundary the device tripped on (1478.4 MHz answers a 1478 request), and the
#                       three tables the v53 probe actually read.
#
#   2. DaguEpss.h       the sixteen HWMonitor slots (cpu.<0..7>.freq_mhz BASIC, cpu.<0..7>.domain
#                       DETAIL): the paths/units/levels consumers were promised, the core->cluster
#                       fan-out of one publish, the DETAIL mask gate, the refresh that makes a
#                       switched frequency visible immediately, and the all-invalid-handle and
#                       clamped-range edge cases. This links the real HwMonRegistry
#                       (package/core/Common/hwmonitor/core/HwMonRegistry.cpp) rather than a stub, so the
#                       contract is the one the kernel runs.
#
# The script fails as soon as the suite fails or a sanitizer fires, and reports the number of checks
# the suite actually ran (the suite prints its own "<n> checks" summary line).
set -eu

EPSS=$(cd "$(dirname "$0")/.." && pwd -P)
PKG=$(cd "$EPSS/../../.." && pwd -P) # package/: "core/Common/types.h" and "epss/..." both resolve from here
CXX=${CXX:-clang++}
OUT=${TMPDIR:-/tmp}/dagu-epss-host-tests.$$
rm -rf "$OUT"
mkdir -p "$OUT"
trap 'rm -rf "$OUT"' EXIT INT TERM
cd "$EPSS"

# The SDK's headers on Darwin, asked for with xcrun (the toolchain the build chain uses).
SYSROOT_FLAG=
if [ "$(uname -s)" = "Darwin" ] && command -v xcrun >/dev/null 2>&1; then
    SDK=$(xcrun --show-sdk-path 2>/dev/null || true)
    if [ -n "$SDK" ]; then
        SYSROOT_FLAG="-isysroot $SDK"
    fi
fi

# C++20 + the hwmonitor gate's enum warning: the two headers are compiled by the kernel TU with
# these flags, so the host build must not be more permissive than the one that ships.
COMMON_FLAGS="-std=c++20 -Wall -Wextra -Werror -Wdeprecated-enum-compare-conditional \
-fno-exceptions -fno-rtti -fsanitize=address,undefined -fno-omit-frame-pointer -g"

INCS="-I$PKG -I$PKG/core/Common -I$EPSS"
HOST="-DHW_MONITOR_HOST_TEST"

LINKFLAGS=""
if [ "$(uname -s)" = "Darwin" ]; then
    # An unsigned ASan-instrumented Mach-O can hang on exec instead of failing loudly.
    LINKFLAGS="-Wl,-adhoc_codesign"
fi

fail() {
    printf 'epss: %s\n' "$*" >&2
    exit 1
}

echo "== epss: core decisions + HWMonitor publication (package/drivers/Performance/epss)"
# shellcheck disable=SC2086
$CXX $COMMON_FLAGS $SYSROOT_FLAG $INCS $HOST -O1 \
    -c tests/epss_core_test.cpp -o "$OUT/epss_core_test.o" ||
    fail "compile failed: tests/epss_core_test.cpp"
# The real registry, not a mock: registering/publishing here is the same code the kernel links.
# shellcheck disable=SC2086
$CXX $COMMON_FLAGS $SYSROOT_FLAG $INCS $HOST -O1 \
    -c "$PKG/core/Common/hwmonitor/core/HwMonRegistry.cpp" -o "$OUT/HwMonRegistry.o" ||
    fail "compile failed: package/core/Common/hwmonitor/core/HwMonRegistry.cpp"
# shellcheck disable=SC2086
$CXX $COMMON_FLAGS "$OUT/epss_core_test.o" "$OUT/HwMonRegistry.o" $LINKFLAGS \
    -o "$OUT/epss_core_test" ||
    fail "link failed: epss_core_test"

if ! "$OUT/epss_core_test" > "$OUT/suite.log" 2>&1; then
    cat "$OUT/suite.log"
    fail "epss_core_test FAILED"
fi
cat "$OUT/suite.log"
count=$(grep -o '[0-9][0-9]* checks' "$OUT/suite.log" | tail -n 1 | cut -d' ' -f1)
if [ -z "$count" ] || [ "$count" -lt 100 ]; then
    fail "the suite printed no plausible check count (got '$count')"
fi

echo "== epss: PASS ($count checks; core + 16 monitor slots, ASan/UBSan clean)"
exit 0

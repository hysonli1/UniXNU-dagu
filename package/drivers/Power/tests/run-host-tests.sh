#!/bin/sh
# Host unit tests for package/drivers/Power/platform (no IOKit, no kernel, no device).
#
# One device-free suite, built with -Wall -Wextra -Werror and run under
# -fsanitize=address,undefined, because a warning or an out-of-bounds index here is the same
# mistake that would take the machine down once the same header is linked into the kernel:
#
#   power_host_test.cpp   the M0 PE_halt_restart dispatch (platform/DaguPowerDispatch.h): every
#                         kPE* type code against every PSCI capability combination, so a panic
#                         notification can never be turned into a firmware transition.
#
# The M4-B EPSS frequency-planning suite that used to live here (epss_core_test.cpp, driving
# DaguEpssCore.h) is gone together with package/drivers/Power/DaguEpss*: the directory now holds three
# things only -- platform/ (this dispatch plus the PMGR shim), battery/ (the fuel gauge, the PMIC
# reader, the power source and the hub that publishes them) and charging/ + rtc/.
#
# The script reports the count it actually ran. The M0 suite prints only "ok" when everything
# passes, so its share is counted from the source: one Check(...) call per line, minus the
# definition. Calls inside the suite's loops execute more than once, so that number is a floor
# rather than an exact execution count.
set -eu

POWER=$(cd "$(dirname "$0")/.." && pwd -P)
REPO=$(cd "$POWER/../../.." && pwd -P)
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
    -I"$REPO/package/core/Common" \
    -I"$POWER/platform" \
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

echo "== power: host test suite PASS ($CHECKS M0 check sites)"

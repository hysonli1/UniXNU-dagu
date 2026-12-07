#!/bin/sh
# Host unit tests for package/Sensors (no IOKit, no device).
set -eu

SENSORS=$(cd "$(dirname "$0")/.." && pwd -P)
REPO=$(cd "$SENSORS/../.." && pwd -P)
CXX=${CXX:-clang++}
OUT=${TMPDIR:-/tmp}/dagu-sensors-host-tests.$$
rm -rf "$OUT"
mkdir -p "$OUT"
trap 'rm -rf "$OUT"' EXIT INT TERM

SYSROOT_FLAG=
if [ "$(uname -s)" = "Darwin" ] && command -v xcrun >/dev/null 2>&1; then
    SDK=$(xcrun --show-sdk-path 2>/dev/null || true)
    if [ -n "$SDK" ]; then
        SYSROOT_FLAG="-isysroot $SDK"
    fi
fi

# 1. Pure hardware core tests (Hall debounce, dual BQ27Z561 1S2P, SMB5 decode).
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG -std=c++17 -Wall -Wextra -Werror \
    -I"$REPO/package/common" \
    -I"$SENSORS/hub" \
    -I"$SENSORS/dagu" \
    -I"$SENSORS/qcom" \
    "$SENSORS/tests/sensors_hw_test.cpp" \
    -o "$OUT/sensors-hw-test"
"$OUT/sensors-hw-test"

# 2. Sensor Hub hosted tests (snapshot/USB commands/weak hooks).
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG -std=c++17 -Wall -Wextra -Werror \
    -DDAGU_SENSORS_HOSTED -DDEBUGUTIL_HOSTED -include cstdlib \
    -I"$REPO/package/common" \
    -I"$REPO/package/common/DebugUtil" \
    -I"$SENSORS/hub" \
    "$SENSORS/tests/sensors_hub_test.cpp" \
    "$SENSORS/hub/DaguSensorHub.cpp" \
    "$REPO/package/common/DebugUtil/DebugUtil.cpp" \
    "$REPO/package/common/DebugUtil/DebugConsole.cpp" \
    "$REPO/package/common/DebugUtil/DebugTrace.cpp" \
    -o "$OUT/sensors-hub-test"
"$OUT/sensors-hub-test"

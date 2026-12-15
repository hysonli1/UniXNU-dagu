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

# ld64 refuses an undefined *weak* function reference that ELF links happily and evaluates to
# 0, so on Darwin the hub's optional hook groups (hall, power source, motion) would force every
# test to define all of them. -U marks exactly those symbols as allowed-undefined: they still
# read as address 0, which is what makes the hub's `!= nullptr` guards answer "not loaded", and
# every other symbol stays link-checked. Empty on ELF, where no help is needed.
# An unsigned arm64 binary on this host is killed at exec (STAT=U) instead of failing a check,
# which would look like a hang, so every link here carries an ad-hoc signature.
CODESIGN_FLAG=
if [ "$(uname -s)" = "Darwin" ]; then
    CODESIGN_FLAG="-Wl,-adhoc_codesign"
fi

WEAK_FLAG=
if [ "$(uname -s)" = "Darwin" ]; then
    WEAK_FLAG="-Wl,-U,_dagu_hall_set_override -Wl,-U,_dagu_power_source_match_status"
    WEAK_FLAG="$WEAK_FLAG -Wl,-U,_dagu_sensor_motion_set_orient -Wl,-U,_dagu_sensor_motion_set_raw"
    WEAK_FLAG="$WEAK_FLAG -Wl,-U,_dagu_sensor_motion_set_enabled -Wl,-U,_dagu_sensor_motion_set_ts_mode"
    WEAK_FLAG="$WEAK_FLAG -Wl,-U,_dagu_sensor_motion_get_status"
fi

# 1. Pure hardware core tests (Hall debounce, dual BQ27Z561 1S2P, SMB5 decode).
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG $CODESIGN_FLAG -std=c++17 -Wall -Wextra -Werror \
    -I"$REPO/package" \
    -I"$REPO/package/common" \
    -I"$SENSORS/hub" \
    -I"$SENSORS/dagu" \
    -I"$SENSORS/qcom" \
    "$SENSORS/tests/sensors_hw_test.cpp" \
    -o "$OUT/sensors-hw-test"
"$OUT/sensors-hw-test"

# 2. Sensor Hub hosted tests (snapshot/USB commands/weak hooks).
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG $CODESIGN_FLAG $WEAK_FLAG -std=c++17 -Wall -Wextra -Werror \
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

# 3. Motion persona (P0-4): the pure gravity/report core plus the `sensor.orient` /
#    `sensor.motion` dispatch. Links DaguSensorHub.cpp a second time, with the motion hooks
#    strongly defined by the test, so the "driver linked" branch is exercised too (section 2
#    covers the opposite case, where the hooks are absent).
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG $CODESIGN_FLAG $WEAK_FLAG -std=c++17 -Wall -Wextra -Werror \
    -DDAGU_SENSORS_HOSTED -DDEBUGUTIL_HOSTED -include cstdlib \
    -I"$REPO/package/common" \
    -I"$REPO/package/common/DebugUtil" \
    -I"$SENSORS/hub" \
    "$SENSORS/tests/sensors_motion_test.cpp" \
    "$SENSORS/hub/DaguSensorHub.cpp" \
    "$REPO/package/common/DebugUtil/DebugUtil.cpp" \
    "$REPO/package/common/DebugUtil/DebugConsole.cpp" \
    "$REPO/package/common/DebugUtil/DebugTrace.cpp" \
    -o "$OUT/sensors-motion-test"
"$OUT/sensors-motion-test"

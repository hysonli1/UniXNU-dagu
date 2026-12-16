#!/bin/sh
# Host unit tests for package/Sensors (no IOKit, no device).
#
# Layout the tests are written against (package/Sensors is sensor-only: the battery stack lives
# in package/drivers/Power/battery and must not appear here):
#   qcom/hall/        DaguHallCore.h (pure debounce + clamshell rule), collector + lid policy
#   simulated/motion/ DaguMotionCore.h (pure gravity/report layout), synthetic HID driver
#   hub/              DaguSensorTypes.h, DaguSensorHub.{h,cpp}, DaguSensorHubProbe.cpp
#   tests/            this script + the three host suites
#
# Three suites, all without a device:
#   1. sensors_hw_test.cpp      pure hall debounce + clamshell machine (headers only);
#   2. sensors_hub_test.cpp     the real DaguSensorHub.cpp, hosted, with the "driver not linked"
#                               branch: snapshot/seqlock, `sensor.*` dispatch and the four
#                               HWMonitor value slots (BASIC/DETAIL gating included);
#   3. sensors_motion_test.cpp  pure motion core + `sensor.orient` / `sensor.motion` dispatch,
#                               linking DaguSensorHub.cpp a second time with the motion hooks
#                               strongly defined.
# Suites 2 and 3 link the **real** HWMonitor registry (package/core/Common/hwmonitor/core), so the
# node registration/publish path is exercised against the same code the kernel runs.
set -eu

SENSORS=$(cd "$(dirname "$0")/.." && pwd -P)
REPO=$(cd "$SENSORS/../../.." && pwd -P)
HWMON="$REPO/package/core/Common/hwmonitor"
CXX=${CXX:-clang++}
OUT=${TMPDIR:-/tmp}/dagu-sensors-host-tests.$$
rm -rf "$OUT"
mkdir -p "$OUT"
trap 'rm -rf "$OUT"' EXIT INT TERM

fail() {
    printf 'run-host-tests: %s\n' "$*" >&2
    exit 1
}

SYSROOT_FLAG=
if [ "$(uname -s)" = "Darwin" ] && command -v xcrun >/dev/null 2>&1; then
    SDK=$(xcrun --show-sdk-path 2>/dev/null || true)
    if [ -n "$SDK" ]; then
        SYSROOT_FLAG="-isysroot $SDK"
    fi
fi

# ld64 refuses an undefined *weak* function reference that ELF links happily and evaluates to
# 0, so on Darwin the hub's optional hook group (hall, motion) would force every test to define
# all of them. -U marks exactly those symbols as allowed-undefined: they still read as address 0,
# which is what makes the hub's `!= nullptr` guards answer "not loaded", and every other symbol
# stays link-checked. Empty on ELF, where no help is needed.
# An unsigned arm64 binary on this host is killed at exec (STAT=U) instead of failing a check,
# which would look like a hang, so every link here carries an ad-hoc signature.
CODESIGN_FLAG=
WEAK_FLAG=
if [ "$(uname -s)" = "Darwin" ]; then
    CODESIGN_FLAG="-Wl,-adhoc_codesign"
    WEAK_FLAG="-Wl,-U,_dagu_hall_set_override"
    WEAK_FLAG="$WEAK_FLAG -Wl,-U,_dagu_sensor_motion_set_orient -Wl,-U,_dagu_sensor_motion_set_raw"
    WEAK_FLAG="$WEAK_FLAG -Wl,-U,_dagu_sensor_motion_set_enabled -Wl,-U,_dagu_sensor_motion_set_ts_mode"
    WEAK_FLAG="$WEAK_FLAG -Wl,-U,_dagu_sensor_motion_get_status"
fi

# 0. Residue gate: this tree is sensor-only. The fuel gauge / PMIC mirror / IOPMPowerSource and
#    the charger's reverse tick moved to package/drivers/Power/battery and package/drivers/Power/charging, and
#    the old DaguMonitor prototypes must not come back either. `run-host-tests.sh` is excluded
#    because the pattern below is part of this file.
if grep -rnE 'DaguFuelGauge|DaguPmicPower|DaguPowerSource|dagu_charging_tick|dagu_sensor_get_battery_temp_dc|DaguMonitor|dagu_mon_' \
        "$SENSORS" --exclude=run-host-tests.sh >/dev/null 2>&1; then
    grep -rnE 'DaguFuelGauge|DaguPmicPower|DaguPowerSource|dagu_charging_tick|dagu_sensor_get_battery_temp_dc|DaguMonitor|dagu_mon_' \
        "$SENSORS" --exclude=run-host-tests.sh >&2 || true
    fail "battery/monitor residue under package/Sensors (see above)"
fi
printf 'run-host-tests: residue gate clean (no battery/power-source/monitor symbols)\n'

# The HWMonitor registry is the real one the kernel links. Its own gate targets C++20 (and the
# enum-compare warning the project asks for), so it is compiled once with those flags -- the
# suites themselves stay on C++17.
printf 'run-host-tests: building HWMonitor registry once\n'
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG -std=c++20 -fno-exceptions -fno-rtti -Wall -Wextra -Werror \
    -Wdeprecated-enum-compare-conditional \
    -DHW_MONITOR_HOST_TEST \
    -I"$REPO/package/core/Common" \
    -c "$HWMON/core/HwMonRegistry.cpp" -o "$OUT/HwMonRegistry.o" \
    || fail "compile failed: $HWMON/core/HwMonRegistry.cpp"

# 1. Pure hardware core tests (hall debounce + clamshell). Headers only: no IOKit, no HWMonitor.
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG $CODESIGN_FLAG -std=c++17 -Wall -Wextra -Werror \
    -I"$REPO/package" \
    -I"$REPO/package/core/Common" \
    -I"$SENSORS/qcom/hall" \
    "$SENSORS/tests/sensors_hw_test.cpp" \
    -o "$OUT/sensors-hw-test" \
    || fail "compile failed: sensors_hw_test.cpp"
"$OUT/sensors-hw-test" || fail "sensors_hw_test failed"

# 2. Hub hosted tests: snapshot/seqlock, `sensor.*` console, HWMonitor node publication. The
#    motion hooks are deliberately absent (the weak-import branch).
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG $CODESIGN_FLAG $WEAK_FLAG -std=c++17 -Wall -Wextra -Werror \
    -DDAGU_SENSORS_HOSTED -DDEBUGUTIL_HOSTED -include cstdlib \
    -I"$REPO/package/core/Common" \
    -I"$REPO/package/core/Common/debug" \
    -I"$SENSORS/hub" \
    -I"$SENSORS/simulated/motion" \
    "$SENSORS/tests/sensors_hub_test.cpp" \
    "$SENSORS/hub/DaguSensorHub.cpp" \
    "$REPO/package/core/Common/debug/DebugUtil.cpp" \
    "$REPO/package/core/Common/debug/DebugConsole.cpp" \
    "$REPO/package/core/Common/debug/DebugTrace.cpp" \
    "$OUT/HwMonRegistry.o" \
    -o "$OUT/sensors-hub-test" \
    || fail "compile failed: sensors_hub_test.cpp"
"$OUT/sensors-hub-test" || fail "sensors_hub_test failed"

# 3. Motion persona (P0-4): the pure gravity/report core plus the `sensor.orient` /
#    `sensor.motion` dispatch. Links DaguSensorHub.cpp a second time, with the motion hooks
#    strongly defined by the test, so the "driver linked" branch is exercised too (suite 2
#    covers the opposite case).
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG $CODESIGN_FLAG $WEAK_FLAG -std=c++17 -Wall -Wextra -Werror \
    -DDAGU_SENSORS_HOSTED -DDEBUGUTIL_HOSTED -include cstdlib \
    -I"$REPO/package/core/Common" \
    -I"$REPO/package/core/Common/debug" \
    -I"$SENSORS/hub" \
    -I"$SENSORS/simulated/motion" \
    "$SENSORS/tests/sensors_motion_test.cpp" \
    "$SENSORS/hub/DaguSensorHub.cpp" \
    "$REPO/package/core/Common/debug/DebugUtil.cpp" \
    "$REPO/package/core/Common/debug/DebugConsole.cpp" \
    "$REPO/package/core/Common/debug/DebugTrace.cpp" \
    "$OUT/HwMonRegistry.o" \
    -o "$OUT/sensors-motion-test" \
    || fail "compile failed: sensors_motion_test.cpp"
"$OUT/sensors-motion-test" || fail "sensors_motion_test failed"

printf 'run-host-tests: all suites PASS (hw, hub+hwmonitor, motion)\n'

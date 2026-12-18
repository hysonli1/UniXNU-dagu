#!/bin/sh
# Host unit tests for package/Sensors (no IOKit, no device).
#
# Layout the tests are written against (package/Sensors is sensor-only: the battery stack lives
# in package/drivers/Power/battery and must not appear here):
#   qcom/hall/        DaguHallCore.h (pure debounce + clamshell rule), collector + lid policy
#   simulated/motion/ DaguMotionCore.h (pure gravity/report layout), synthetic HID driver
#   simulated/        DaguSimEnv.h (S1-A sim defaults, clamps and the AUTO/HW/SIM/OFF rule)
#   sink/             DaguSensorHidCore.h (Compass/Temperature descriptors, packing, temp-name rule),
#                     the staged IOHIDDevice sink (motion + compass + temperature)
#   hub/              DaguSensorTypes.h, DaguSensorHub.{h,cpp}, DaguSensorHubProbe.cpp
#   qcom/tsens/       DaguTsensCore.h (frozen registers, decode, three-read rule, zones)
#   qcom/adc/         DaguAdc5Core.h (PPIDs, conversion block, gains, NTC table, summary)
#   qcom/slpi/        DaguSlpiCore.h (frozen S0-D facts, six instruments, A/B/C rule),
#                     DaguSlpiProbe.{h,cpp} (the one blocking round + the shared-GLINK bridge),
#                     DaguSlpiBridgeCore.h (the SEE -> Hub/HID integer unit bridge, S3-2 Wave 1A)
#   qcom/slpi/fastrpc DaguSlpiHexFs.h (the frozen 49-file image + 128 KiB registry RAM layer),
#                     DaguSlpiFastRpc.{h,cpp} (the engine; kernel-only, never linked here)
#   tests/            this script + the eleven host suites
#
# Eight suites, all without a device:
#   1. sensors_hw_test.cpp      pure hall debounce + clamshell machine (headers only);
#   2. sensors_hub_test.cpp     the real DaguSensorHub.cpp, hosted, with the "driver not linked"
#                               branch: snapshot/seqlock, `sensor.*` dispatch, the nine HWMonitor
#                               value slots (BASIC/DETAIL gating included) and the five S1-A
#                               channels (DaguSimEnv seeding + AUTO/HW/SIM/OFF arbitration);
#   3. sensors_motion_test.cpp  pure motion core + `sensor.orient` / `sensor.motion` dispatch,
#                               linking DaguSensorHub.cpp a second time with the motion hooks
#                               strongly defined;
#   4. sensors_sink_test.cpp    pure sink core (Compass/Temperature descriptors byte for byte,
#                               scale + saturation, the report-due rule, the J120AP temperature-name
#                               red line) plus the real hub's get_effective_* / seq / source
#                               arbitration as the sink's data source.
#   5. sensors_tsens_test.cpp   pure S2-A SoC thermal core: the frozen platform constants, the
#                               SROT/TRDY bits, 12-bit two's-complement decode, the three-read
#                               median/mean rule, both plausibility windows, channel identity and
#                               the zone aggregation (headers only);
#   6. sensors_adc5_test.cpp    pure S2-B PMIC thermal core: the three PPIDs and the conversion
#                               block, the config arm rule, 64-bit code->uV, the die/charger
#                               gains, the whole 34-point NTC table (points, midpoints, clamps)
#                               and the 9-channel summary fold (headers only);
#   7. sensors_slpi_test.cpp    pure S3-0 SLPI/SSC cease-loss surface: the frozen S0-D platform
#                               facts, the QRTR v1 codec (QcomQrtr.h: header + control packet,
#                               every encoder, every defensive path) and the A/B/C verdict rule
#                               (DaguSlpiCore.h: the service directory and every instrument
#                               combination that must not reach A) -- headers only.
#   8. sensors_see_test.cpp     pure S3-1 Qualcomm SEE codec (package/soc/Qcom/ipc/QcomSee.h):
#                               the QMI 7-byte header + TLVs, the hand-written protobuf
#                               encoder/decoder for sns_client requests, event messages, SUID
#                               lists and sensor samples, the pure-integer IEEE-754 -> milli
#                               conversion, every defensive path -- and the 58-byte golden
#                               request frame, compared byte for byte against a hand-written
#                               constant (headers only; no floating point in the test either).
#  10. sensors_iobuf_test.cpp   pure S3-FastRPC Wave 1B reverse-RPC codec (qcom/slpi/fastrpc/
#                               DaguSlpiIoBuf.h): the `iobuffer` 8-byte alignment rule in both
#                               directions, the exact offsets for lengths 0/4/8/22/256, the fread
#                               2-outbuf shape (8 + 4096), round trips and every bound -- the
#                               format that made the DSP answer AEE_EBADPARM on remotectl_open.
#   9. sensors_hexfs_test.cpp    pure S3-FastRPC Wave 2 file system (qcom/slpi/fastrpc/
#                               DaguSlpiHexFs.h): the generated 49-file / 80,077-byte image, every
#                               sns_reg_config path and the three dagu device JSONs, path canon and
#                               aliases, readdir over the frozen tree, fopen_with_env's search
#                               order, the /mnt registry write loop (seek/tell/flen/truncate), the
#                               128 KiB pool compactor and every error path -- headers only.
#  11. sensors_slpi_bridge_test.cpp
#                               pure S3-2 Wave 1A unit bridge (qcom/slpi/DaguSlpiBridgeCore.h): the
#                               frozen unit contract, the accelerometer's SEE proper-acceleration ->
#                               Apple milli-g sign flip and five cardinal gravity vectors, the
#                               saturating clamp, the gyroscope's 1:1 milli-rad/s pass-through, the
#                               magnetometer copy and the milli-lux -> lux rounding/ceiling -- the
#                               exact conversions the live stream runs per sample (headers only).
# Suites 2, 3 and 4 link the **real** HWMonitor registry (package/core/Common/hwmonitor/core), so the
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
    # S3-0: the SLPI probe hooks are weak in DaguSensorHub.h for the same reason (a build may
    # not link qcom/slpi at all), so the suites that link the hub must allow them undefined.
    WEAK_FLAG="$WEAK_FLAG -Wl,-U,_dagu_slpi_get_state -Wl,-U,_dagu_slpi_probe_run"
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
    -I"$REPO/package/soc/Qcom/ipc" \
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
    -I"$REPO/package/soc/Qcom/ipc" \
    "$SENSORS/tests/sensors_motion_test.cpp" \
    "$SENSORS/hub/DaguSensorHub.cpp" \
    "$REPO/package/core/Common/debug/DebugUtil.cpp" \
    "$REPO/package/core/Common/debug/DebugConsole.cpp" \
    "$REPO/package/core/Common/debug/DebugTrace.cpp" \
    "$OUT/HwMonRegistry.o" \
    -o "$OUT/sensors-motion-test" \
    || fail "compile failed: sensors_motion_test.cpp"
"$OUT/sensors-motion-test" || fail "sensors_motion_test failed"

# 4. Sink core (S1-A Wave 2): the Compass / Temperature descriptors, the scale+pack arithmetic, the
#    report-due rule and the temperature-name red line -- plus the real DaguSensorHub.cpp as the
#    data source, so the byte-level assertions run against the same values the sink would read.
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG $CODESIGN_FLAG $WEAK_FLAG -std=c++17 -Wall -Wextra -Werror \
    -DDAGU_SENSORS_HOSTED -DDEBUGUTIL_HOSTED -include cstdlib \
    -I"$REPO/package/core/Common" \
    -I"$REPO/package/core/Common/debug" \
    -I"$SENSORS/hub" \
    -I"$SENSORS/sink" \
    -I"$SENSORS/simulated/motion" \
    -I"$REPO/package/soc/Qcom/ipc" \
    "$SENSORS/tests/sensors_sink_test.cpp" \
    "$SENSORS/hub/DaguSensorHub.cpp" \
    "$REPO/package/core/Common/debug/DebugUtil.cpp" \
    "$REPO/package/core/Common/debug/DebugConsole.cpp" \
    "$REPO/package/core/Common/debug/DebugTrace.cpp" \
    "$OUT/HwMonRegistry.o" \
    -o "$OUT/sensors-sink-test" \
    || fail "compile failed: sensors_sink_test.cpp"
"$OUT/sensors-sink-test" || fail "sensors_sink_test failed"

# 5. S2-A SoC thermals (TSENS): the pure DaguTsensCore.h surface. Headers only -- no IOKit, no
#    MMIO, no HWMonitor -- so the same decode and zone code the kernel runs is driven with
#    synthetic sensor words.
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG $CODESIGN_FLAG -std=c++17 -Wall -Wextra -Werror \
    -I"$REPO/package/core/Common" \
    -I"$SENSORS/qcom/tsens" \
    "$SENSORS/tests/sensors_tsens_test.cpp" \
    -o "$OUT/sensors-tsens-test" \
    || fail "compile failed: sensors_tsens_test.cpp"
"$OUT/sensors-tsens-test" || fail "sensors_tsens_test failed"

# 6. S2-B PMIC thermals (ADC5): the pure DaguAdc5Core.h surface, again headers only.
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG $CODESIGN_FLAG -std=c++17 -Wall -Wextra -Werror \
    -I"$REPO/package/core/Common" \
    -I"$SENSORS/qcom/adc" \
    "$SENSORS/tests/sensors_adc5_test.cpp" \
    -o "$OUT/sensors-adc5-test" \
    || fail "compile failed: sensors_adc5_test.cpp"
"$OUT/sensors-adc5-test" || fail "sensors_adc5_test failed"

# 7. S3-0 SLPI/SSC cease-loss probe: the pure surface of qcom/slpi. Headers only -- no IOKit,
#    no MMIO, no firmware, no UFS -- so the same codec and verdict code the kernel runs is
#    driven with synthetic QRTR frames and hand-built instrument states.
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG $CODESIGN_FLAG -std=c++17 -Wall -Wextra -Werror \
    -I"$REPO/package/core/Common" \
    -I"$REPO/package/soc/Qcom/ipc" \
    -I"$SENSORS/qcom/slpi" \
    "$SENSORS/tests/sensors_slpi_test.cpp" \
    -o "$OUT/sensors-slpi-test" \
    || fail "compile failed: sensors_slpi_test.cpp"
"$OUT/sensors-slpi-test" || fail "sensors_slpi_test failed"

# 8. S3-1 Wave 1 Qualcomm SEE codec: the pure QcomSee.h surface. Headers only -- no IOKit, no
#    QRTR transport, no firmware -- so the exact bytes the kernel will put on the wire are
#    pinned by a host-compiled golden frame.
$CXX $SYSROOT_FLAG $CODESIGN_FLAG -std=c++17 -Wall -Wextra -Werror \
    -I"$REPO/package/core/Common" \
    -I"$REPO/package/soc/Qcom/ipc" \
    "$SENSORS/tests/sensors_see_test.cpp" \
    -o "$OUT/sensors-see-test" \
    || fail "compile failed: sensors_see_test.cpp"
"$OUT/sensors-see-test" || fail "sensors_see_test failed"

# 9. S3-FastRPC Wave 1B/2 reverse file service: the pure DaguSlpiHexFs.h surface. Headers only --
#    no IOKit, no DMA, no GLINK -- so the exact bytes sns_reg will read are pinned on the host.
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG $CODESIGN_FLAG -std=c++17 -Wall -Wextra -Werror \
    -I"$REPO/package/core/Common" \
    -I"$SENSORS/qcom/slpi/fastrpc" \
    "$SENSORS/tests/sensors_hexfs_test.cpp" \
    -o "$OUT/sensors-hexfs-test" \
    || fail "compile failed: sensors_hexfs_test.cpp"
"$OUT/sensors-hexfs-test" || fail "sensors_hexfs_test failed"

# 10. S3-FastRPC Wave 1B: the reverse-RPC `iobuffer` codec. Headers only -- the same inline
#     functions the engine compiles -- so the byte offsets the DSP decodes are pinned here.
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG $CODESIGN_FLAG -std=c++17 -Wall -Wextra -Werror \
    -I"$REPO/package/core/Common" \
    -I"$SENSORS/qcom/slpi/fastrpc" \
    "$SENSORS/tests/sensors_iobuf_test.cpp" \
    -o "$OUT/sensors-iobuf-test" \
    || fail "compile failed: sensors_iobuf_test.cpp"
"$OUT/sensors-iobuf-test" || fail "sensors_iobuf_test failed"

# 11. S3-2 Wave 1A: the SEE -> Hub/HID integer unit bridge (qcom/slpi/DaguSlpiBridgeCore.h).
#     Headers only -- the same inline conversions the live stream calls on every sample -- so the
#     accelerometer sign flip, the five cardinal gravity vectors, the gyro pass-through and the
#     milli-lux rounding are pinned against live-device numbers without a device.
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG $CODESIGN_FLAG -std=c++17 -Wall -Wextra -Werror -fno-exceptions -fno-rtti \
    -I"$REPO/package/core/Common" \
    -I"$SENSORS/hub" \
    -I"$SENSORS/simulated/motion" \
    -I"$SENSORS/qcom/slpi" \
    "$SENSORS/tests/sensors_slpi_bridge_test.cpp" \
    -o "$OUT/sensors-slpi-bridge-test" \
    || fail "compile failed: sensors_slpi_bridge_test.cpp"
"$OUT/sensors-slpi-bridge-test" || fail "sensors_slpi_bridge_test failed"

printf 'run-host-tests: all suites PASS (hw, hub+hwmonitor, motion, sink, tsens, adc5, slpi, see, hexfs, iobuf, slpi-bridge)\n'

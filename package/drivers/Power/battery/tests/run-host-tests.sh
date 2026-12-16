#!/bin/sh
# Host unit tests for package/drivers/Power/battery (no IOKit, no kernel, no device).
#
# The battery stack is four layers, and three of them can be checked without a board:
#
#   1. tests/battery_hw_test.cpp     the two pure cores: fuel/DaguFuelGaugeCore.h (the BQ27Z561 1S2P
#                                    combine) and pmic/DaguPmicPowerCore.h (the qpnp-smb5 decode and its
#                                    read-only control mirror), plus the frozen-ABI guard on the two
#                                    sample structs DaguPowerSource was proven against.
#
#   2. tests/battery_hub_test.cpp    DaguBatteryHubCore.h against the **real** HwMonRegistry
#                                    (package/core/Common/hwmonitor/core/HwMonRegistry.cpp is linked into the
#                                    binary, not mocked): the eight value slots, the group/level table,
#                                    the BASIC-vs-DETAIL mask contract, the freshness window charging
#                                    reads (`power.battery.temp_deci_c` fresh at 9 s, ESTALE at 11 s
#                                    through the registry's injectable clock) and the failure policy that
#                                    keeps a bus glitch from being published as 0 % or "unplugged".
#
#   3. the four kernel-side TUs are gate-checked at source level: none may reference the metaclass
#      staging API (preModLoad/postModLoad -- the v11 AB-BA deadlock), and source/DaguPowerSource.cpp
#      must keep OSDefineMetaClassAndStructors so the class comes from its own __DATA,__mod_init_func
#      slot. scripts/dagu/dagu-battery.py does the object-level half of these gates (exactly one 8-byte
#      __DATA,__mod_init_func entry in DaguPowerSource.o, zero in every other object, zero
#      __GLOBAL__sub_I_*, and the strong exports).
#
# The script fails as soon as one suite fails or one sanitizer fires, and prints the total number of
# checks the suites reported.
set -eu

BATTERY=$(cd "$(dirname "$0")/.." && pwd -P)
REPO=$(cd "$BATTERY/../../../.." && pwd -P)  # package/drivers/Power/battery -> repo root
MON="$REPO/package/core/Common/hwmonitor"
CXX=${CXX:-clang++}
OUT=${TMPDIR:-/tmp}/dagu-battery-host-tests.$$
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

COMMON_FLAGS="-Wall -Wextra -Werror"
SAN_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer -g"
# package: "_Qcom/spmi/DaguSpmiV5.h" as the PMIC core includes it; common: "types.h" and
# "hwmonitor/HWMonitor.h"; battery: this module's own headers ("DaguBatteryTypes.h", "fuel/...", ...).
INCLUDES="-I$REPO/package -I$REPO/package/core/Common -I$BATTERY"

CHECKS=0

run_counted_suite() {
    if ! "$1" > "$OUT/suite.log" 2>&1; then
        cat "$OUT/suite.log"
        echo "battery: $1 FAILED" >&2
        exit 1
    fi
    cat "$OUT/suite.log"
    count=$(grep -o '[0-9][0-9]* checks' "$OUT/suite.log" | tail -n 1 | cut -d' ' -f1)
    if [ -z "$count" ]; then
        echo "battery: $1 printed no check count" >&2
        exit 1
    fi
    CHECKS=$((CHECKS + count))
}

echo "== battery: fuel gauge core + smb5 core + frozen sample ABI"
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG $COMMON_FLAGS -std=c++17 -O1 $SAN_FLAGS \
    $INCLUDES \
    "$BATTERY/tests/battery_hw_test.cpp" \
    -o "$OUT/battery-hw-test"
run_counted_suite "$OUT/battery-hw-test"

echo "== battery: hub value slots against the real HwMonRegistry (freshness + failure policy)"
# HW_MONITOR_HOST_TEST switches HwMonRegistry's clock to CLOCK_MONOTONIC (and then to the injected one),
# which is what lets this binary test the 10 s window without sleeping.
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG $COMMON_FLAGS -std=c++20 -O1 $SAN_FLAGS \
    -DHW_MONITOR_HOST_TEST \
    $INCLUDES \
    "$BATTERY/tests/battery_hub_test.cpp" \
    "$MON/core/HwMonRegistry.cpp" \
    -o "$OUT/battery-hub-test"
run_counted_suite "$OUT/battery-hub-test"

echo "== battery: kernel halves stay staging-free (no preModLoad/postModLoad, own __mod_init_func slot)"
# Comments are filtered out first: several of these files *explain* the v11 deadlock by name, which is
# wanted documentation, while a real reference would live in a code line.
staging_refs() {
    grep -n 'preModLoad\|postModLoad' "$1" 2>/dev/null \
        | grep -vE '^[0-9]+:[[:space:]]*(\*|//|/\*)' || true
}
for source in "$BATTERY/DaguBatteryHub.cpp" \
              "$BATTERY/fuel/DaguFuelGauge.cpp" \
              "$BATTERY/pmic/DaguPmicPower.cpp" \
              "$BATTERY/source/DaguPowerSource.cpp"; do
    refs=$(staging_refs "$source")
    if [ -n "$refs" ]; then
        echo "battery: $source references the metaclass staging API (the v11 AB-BA deadlock):" >&2
        echo "$refs" >&2
        exit 1
    fi
done
# The class must come from the early-boot slot, not from a runtime staging call.
if ! grep -q 'OSDefineMetaClassAndStructors(DaguPowerSource, IOPMPowerSource)' \
        "$BATTERY/source/DaguPowerSource.cpp"; then
    echo "battery: DaguPowerSource.cpp lost its OSDefineMetaClassAndStructors" >&2
    exit 1
fi
echo "battery: no object references preModLoad/postModLoad; DaguPowerSource keeps its metaclass"

echo "== battery: the stack is independent of package/Sensors"
# The whole point of the move: no battery TU or header may reach back into the sensor hub.
# Only real include directives count: the doc comments do mention the old paths on purpose, so the
# pattern is anchored on '#' + include.
if grep -rn '^[[:space:]]*#include.*\(Sensors\|DaguSensorTypes\.h\|DaguSensorHub\.h\)' \
        "$BATTERY" --include='*.h' --include='*.cpp' >/dev/null 2>&1; then
    echo "battery: a battery source still includes package/Sensors; the split is not complete" >&2
    grep -rn '^[[:space:]]*#include.*\(Sensors\|DaguSensorTypes\.h\|DaguSensorHub\.h\)' \
        "$BATTERY" --include='*.h' --include='*.cpp' >&2
    exit 1
fi
echo "battery: no battery source includes a package/Sensors header"

echo "== battery: all host tests PASS ($CHECKS checks, staging and split gates clean)"

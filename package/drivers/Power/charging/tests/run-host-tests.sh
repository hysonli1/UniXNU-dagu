#!/bin/sh
# Host unit tests for package/drivers/Power/charging (no IOKit, no kernel, no device).
#
# Three device-free things happen here, all with -Wall -Wextra -Werror, because a warning or an
# out-of-bounds index in the decision core is the same mistake that would draw too much current once
# the same header is linked into the kernel:
#
#   1. tests/charging_host_tests.cpp  the M5 decision engine (DaguChargingCore.h), built and run under
#                                     -fsanitize=address,undefined: the 50 mA/LSB encoder, the four
#                                     port rows, the SDP 500 mA floor, the 3000 mA hard clamp, both
#                                     SW JEITA directions with their hysteresis, the write whitelist,
#                                     the ordered plan, an end-to-end run of the real executor against a
#                                     fake SPMI register file (order, masked read-modify-write,
#                                     readback verification, refusal, transport errors), and the
#                                     battery temperature path against the **real** HwMonRegistry
#                                     (fresh / stale ESTALE / absent ENOENT / invalidated / implausible
#                                     / sub-zero), which is the safety edge the rework is about. The
#                                     registry is linked in, not mocked: HwMonRegistry.cpp's injectable
#                                     clock makes the 10 s window an exact test input.
#
#   2. DaguCharging.cpp is type-checked with -fsyntax-only against the compile-only stubs under
#      tests/stubs (IOKit's IOLocks/IOLib surface, kern/thread.h's two thread exports, pexpert's
#      PE_parse_boot_argn). It is never linked: the point is that the kernel half keeps compiling, since a
#      typo in the arbiter access, the supervisor thread or the console family would otherwise only be
#      found by a full kernel build.
#
#   3. The same kernel half is compiled to a real object and scanned for a static constructor
#      (__mod_init_func / __GLOBAL__sub_I_*). The archive this lands in is force-loaded into the
#      kernel, and a C++ static initializer there runs before anything has set up the memory the
#      initializer would touch -- the property DaguPmicPower.cpp also has to keep.
#
# The script fails as soon as one step fails or one sanitizer fires, and prints the number of checks
# the suite reported so the banner never drifts from what actually ran.
set -eu

CHG=$(cd "$(dirname "$0")/.." && pwd -P)
REPO=$(cd "$CHG/../../../.." && pwd -P)  # package/drivers/Power/charging -> repo root
CXX=${CXX:-clang++}
OUT=${TMPDIR:-/tmp}/dagu-charging-host-tests.$$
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
# __printflike is XNU's <sys/cdefs.h> spelling of the printf format attribute; the host has no such
# macro, so it is supplied here instead of being ifdef'd out of the driver.
PRINTFLIKE='-D__printflike(a,b)=__attribute__((format(printf,a,b)))'
# The kernel build of this archive passes -Wno-unused-parameter (the arbiter's callbacks have fixed
# signatures); mirror it so the type-check exercises the same warning set the real build does.
KERNEL_FLAGS="$PRINTFLIKE -Wno-unused-parameter -Wno-c99-designator -Wno-reorder-init-list"
INCLUDES="-I$REPO/package -I$REPO/package/core/Common -I$CHG"
MON="$REPO/package/core/Common/hwmonitor"

echo "== chg: M5 charging core (encoder, port rows, SDP floor, clamp, SW JEITA, whitelist, plan)"
# ASan + UBSan: an out-of-bounds plan index or a signed overflow here is the same mistake that would
# send a bad current to the charger on the board.
# shellcheck disable=SC2086
# The registry is a C++20 TU (it uses designated initialisers); the suite is C++17, and the two standards
# mix inside one binary without an ABI problem because neither crosses the boundary with a template or an
# inline function -- HWMonitor.h is a plain C ABI.
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG $COMMON_FLAGS -std=c++20 -O1 -g -fsanitize=address,undefined \
    -fno-omit-frame-pointer -DHW_MONITOR_HOST_TEST \
    $INCLUDES \
    "$CHG/tests/charging_host_tests.cpp" \
    "$MON/core/HwMonRegistry.cpp" \
    -o "$OUT/charging-core-test"

if ! "$OUT/charging-core-test" > "$OUT/suite.log" 2>&1; then
    cat "$OUT/suite.log"
    echo "chg: $OUT/charging-core-test FAILED" >&2
    exit 1
fi
cat "$OUT/suite.log"

CHECKS=$(grep -o '[0-9][0-9]* checks' "$OUT/suite.log" | tail -n 1 | cut -d' ' -f1)
if [ -z "$CHECKS" ]; then
    echo "chg: charging_host_tests printed no check count" >&2
    exit 1
fi

echo "== chg: kernel half type-checks (DaguCharging.cpp, -fsyntax-only against tests/stubs)"
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG $COMMON_FLAGS -std=c++17 -fsyntax-only \
    $KERNEL_FLAGS \
    -I"$CHG/tests/stubs" \
    $INCLUDES \
    "$CHG/DaguCharging.cpp"
echo "chg: DaguCharging.cpp type-checks (stubs: IOKit/IOLocks.h, IOKit/IOLib.h, kern/thread.h, " \
     "pexpert/pexpert.h)"

echo "== chg: kernel half carries no static constructor (no __mod_init_func, no __GLOBAL__sub_I_)"
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG $COMMON_FLAGS -std=c++17 -O2 -c \
    $KERNEL_FLAGS \
    -fno-exceptions -fno-rtti \
    -I"$CHG/tests/stubs" \
    $INCLUDES \
    "$CHG/DaguCharging.cpp" \
    -o "$OUT/DaguCharging.o"

# nm -m prints the Mach-O section name for every symbol; ctor_count counts the initializer entries.
if command -v nm >/dev/null 2>&1; then
    CTORS=$(nm -m "$OUT/DaguCharging.o" 2>/dev/null | grep -c '__mod_init_func' || true)
    GLOBALS=$(nm "$OUT/DaguCharging.o" 2>/dev/null | grep -c '__GLOBAL__sub_I_' || true)
else
    echo "chg: nm not found; cannot scan the object for static constructors" >&2
    exit 1
fi
if [ "$CTORS" -ne 0 ] || [ "$GLOBALS" -ne 0 ]; then
    echo "chg: DaguCharging.o carries a static constructor (__mod_init_func=$CTORS " \
         "__GLOBAL__sub_I_=$GLOBALS)" >&2
    exit 1
fi
echo "chg: DaguCharging.o has no __mod_init_func entry and no __GLOBAL__sub_I_* symbol"

echo "== chg: the temperature comes from HWMonitor, not from a package/Sensors weak hook"
# The rework's whole point: no weak import of the sensor hub's temperature hook, and the slot read is the
# HWMonitor freshness API. scripts/dagu/dagu-charging.py proves the same thing on the real object (the
# archive must *import* _hw_mon_read_i64_fresh and must not reference the old hook at all).
# Comments are filtered out: DaguChargingCore.h *documents* the weak hook it replaced, which is wanted, while
# a real reference would live in a code line (a declaration, or the call).
hook_refs=$(grep -n 'dagu_sensor_get_battery_temp_dc' \
                "$CHG/DaguCharging.cpp" "$CHG/DaguChargingCore.h" "$CHG/DaguCharging.h" 2>/dev/null \
            | grep -vE '^[^:]+:[0-9]+:[[:space:]]*(\*|//|/\*)' || true)
if [ -n "$hook_refs" ]; then
    echo "chg: the charger still references dagu_sensor_get_battery_temp_dc" >&2
    echo "$hook_refs" >&2
    exit 1
fi
if ! grep -q 'hw_mon_read_i64_fresh' "$CHG/DaguChargingCore.h"; then
    echo "chg: DaguChargingCore.h does not read the temperature through hw_mon_read_i64_fresh" >&2
    exit 1
fi
if ! grep -q 'power.battery.temp_deci_c' "$CHG/DaguChargingCore.h"; then
    echo "chg: DaguChargingCore.h lost the power.battery.temp_deci_c contract" >&2
    exit 1
fi
echo "chg: temperature read is HWMonitor-only (slot power.battery.temp_deci_c, 10 s freshness window)"

echo "== chg: all host tests PASS ($CHECKS checks, kernel half type-checked and ctor-free)"

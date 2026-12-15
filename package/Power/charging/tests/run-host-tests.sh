#!/bin/sh
# Host unit tests for package/Power/charging (no IOKit, no kernel, no device).
#
# Three device-free things happen here, all with -Wall -Wextra -Werror, because a warning or an
# out-of-bounds index in the decision core is the same mistake that would draw too much current once
# the same header is linked into the kernel:
#
#   1. tests/charging_host_tests.cpp  the M5 decision engine (DaguChargingCore.h), built and run under
#                                     -fsanitize=address,undefined: the 50 mA/LSB encoder, the four
#                                     port rows, the SDP 500 mA floor, the 3000 mA hard clamp, both
#                                     SW JEITA directions with their hysteresis, the write whitelist,
#                                     the ordered plan, and an end-to-end run of the real executor
#                                     against a fake SPMI register file (order, masked read-modify-
#                                     write, readback verification, refusal, transport errors).
#
#   2. DaguCharging.cpp is type-checked with -fsyntax-only against the compile-only stubs under
#      tests/stubs (IOKit's IOMemoryDescriptor and IOLocks surface, pexpert's PE_parse_boot_argn).
#      It is never linked: the point is that the kernel half keeps compiling, since a typo in the
#      arbiter access or the console family would otherwise only be found by a full kernel build.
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
REPO=$(cd "$CHG/../../.." && pwd -P)  # package/Power/charging -> repo root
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
INCLUDES="-I$REPO/package -I$REPO/package/common -I$CHG"

echo "== chg: M5 charging core (encoder, port rows, SDP floor, clamp, SW JEITA, whitelist, plan)"
# ASan + UBSan: an out-of-bounds plan index or a signed overflow here is the same mistake that would
# send a bad current to the charger on the board.
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG $COMMON_FLAGS -std=c++17 -O1 -g -fsanitize=address,undefined \
    -fno-omit-frame-pointer \
    $INCLUDES \
    "$CHG/tests/charging_host_tests.cpp" \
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
echo "chg: DaguCharging.cpp type-checks (stubs: IOKit/IOMemoryDescriptor.h, IOKit/IOLocks.h, " \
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

echo "== chg: all host tests PASS ($CHECKS checks, kernel half type-checked and ctor-free)"

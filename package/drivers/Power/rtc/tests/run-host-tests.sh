#!/bin/sh
# Host unit tests for package/drivers/Power/rtc (no IOKit, no kernel, no device).
#
# Three device-free things happen here, all with -Wall -Wextra -Werror, because a warning or an
# out-of-bounds index in the time core is the same mistake that would take the machine's clock (and
# every timer that depends on it) down once the same header is linked into the kernel:
#
#   1. tests/rtc_host_tests.cpp  the RTC core (DaguRtcCore.h), built and run under
#                                -fsanitize=address,undefined: the [2020, 2100) clamp, the
#                                little-endian counter decode, the two-read torn-read rule with its
#                                retry budget (a torn first pair must be recovered, a counter that
#                                keeps jumping must be refused), RTC_ENABLE before the counter, the
#                                counter/offset/build-epoch resolution order, settime offset
#                                arithmetic with its negative case, the 32-bit offset-word
#                                encode/decode with its EMPTY and out-of-window refusals, and a
#                                boot-then-one-settime sequence that must stay monotonic.
#
#   2. DaguRtc.cpp is type-checked with -fsyntax-only against the compile-only stubs under
#      tests/stubs (IOKit's IOMemoryDescriptor surface, pexpert's PE_parse_boot_argn, kern/clock.h's
#      two calendar entries). It is never linked: the point is that the kernel half keeps
#      compiling, since a typo in the arbiter access or the console line would otherwise only be
#      found by a full kernel build.
#
#   3. The same kernel half is compiled to a real object and scanned for a static constructor
#      (__mod_init_func / __GLOBAL__sub_I_*). libDaguPowerReset.a is force-loaded into the kernel,
#      and a C++ static initializer there runs before anything has set up the memory it would
#      touch -- the property platform/DaguPlatformReset.cpp, battery/DaguPowerSource.cpp (whose one
#      deliberate slot is the metaclass registration) and charging/DaguCharging.cpp also keep.
#
# The script fails as soon as one step fails or one sanitizer fires, and prints the number of checks
# the suite reported so the banner never drifts from what actually ran.
set -eu

RTC=$(cd "$(dirname "$0")/.." && pwd -P)
REPO=$(cd "$RTC/../../../.." && pwd -P)  # package/drivers/Power/rtc -> repo root
CXX=${CXX:-clang++}
OUT=${TMPDIR:-/tmp}/dagu-rtc-host-tests.$$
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
# The real archive compile passes the kernel build's own epoch; here a fixed one keeps the test
# deterministic (and the file has to compile with and without the define, which it does).
BUILD_EPOCH=1796947000
INCLUDES="-I$REPO/package -I$REPO/package/core/Common -I$RTC -I$RTC/tests/stubs"

echo "== rtc: PM8150 core (epoch clamp, torn read, offset/floor resolution, offset word)"
# ASan + UBSan: a signed overflow or an out-of-bounds index here is the same mistake that would
# publish a wrong wall time on the board.
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG $COMMON_FLAGS -std=c++17 -O1 -g -fsanitize=address,undefined \
    -fno-omit-frame-pointer \
    -I"$REPO/package/core/Common" -I"$RTC" \
    "$RTC/tests/rtc_host_tests.cpp" \
    -o "$OUT/rtc-core-test"

if ! "$OUT/rtc-core-test" > "$OUT/suite.log" 2>&1; then
    cat "$OUT/suite.log"
    echo "rtc: $OUT/rtc-core-test FAILED" >&2
    exit 1
fi
cat "$OUT/suite.log"

CHECKS=$(grep -o '[0-9][0-9]* checks' "$OUT/suite.log" | tail -n 1 | cut -d' ' -f1)
if [ -z "$CHECKS" ]; then
    echo "rtc: rtc_host_tests printed no check count" >&2
    exit 1
fi

echo "== rtc: kernel half type-checks (DaguRtc.cpp, -fsyntax-only against tests/stubs)"
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG $COMMON_FLAGS -std=c++17 -fsyntax-only \
    $KERNEL_FLAGS \
    -DDAGU_RTC_BUILD_EPOCH=$BUILD_EPOCH \
    $INCLUDES \
    "$RTC/DaguRtc.cpp"
echo "rtc: DaguRtc.cpp type-checks (stubs: IOKit/IOMemoryDescriptor.h, pexpert/pexpert.h, " \
     "kern/clock.h)"

echo "== rtc: kernel half carries no static constructor (no __mod_init_func, no __GLOBAL__sub_I_)"
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG $COMMON_FLAGS -std=c++17 -O2 -c \
    $KERNEL_FLAGS \
    -fno-exceptions -fno-rtti \
    -DDAGU_RTC_BUILD_EPOCH=$BUILD_EPOCH \
    $INCLUDES \
    "$RTC/DaguRtc.cpp" \
    -o "$OUT/DaguRtc.o"

# nm -m prints the Mach-O section name for every symbol; ctor_count counts the initializer entries.
if command -v nm >/dev/null 2>&1; then
    CTORS=$(nm -m "$OUT/DaguRtc.o" 2>/dev/null | grep -c '__mod_init_func' || true)
    GLOBALS=$(nm "$OUT/DaguRtc.o" 2>/dev/null | grep -c '__GLOBAL__sub_I_' || true)
else
    echo "rtc: nm not found; cannot scan the object for static constructors" >&2
    exit 1
fi
if [ "$CTORS" -ne 0 ] || [ "$GLOBALS" -ne 0 ]; then
    echo "rtc: DaguRtc.o carries a static constructor (__mod_init_func=$CTORS " \
         "__GLOBAL__sub_I_=$GLOBALS)" >&2
    exit 1
fi
echo "rtc: DaguRtc.o has no __mod_init_func entry and no __GLOBAL__sub_I_* symbol"

# The exports the rest of the kernel refers to must exist in the object, or the console and
# DaguPlatformReset.cpp would silently fall back to their weak-import null and the clock would stay
# at the kernel build date.
if command -v nm >/dev/null 2>&1; then
    for SYMBOL in _dagu_rtc_init _dagu_rtc_set_wall _dagu_rtc_snapshot; do
        if ! nm -g "$OUT/DaguRtc.o" 2>/dev/null | grep -q " $SYMBOL\$"; then
            echo "rtc: DaguRtc.o does not define $SYMBOL" >&2
            exit 1
        fi
    done
    echo "rtc: DaguRtc.o defines dagu_rtc_init / dagu_rtc_set_wall / dagu_rtc_snapshot"
fi

echo "== rtc: all host tests PASS ($CHECKS checks, kernel half type-checked and ctor-free)"

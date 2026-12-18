#!/bin/sh
# Host unit tests for package/core/SysHook (no device, no kernel, no XNU headers).
#
# What is checked here: the whole kernel-side half of SysHook -- the `hooks.manifest` parser, the
# mount loop that replaces the four dagu-*-mount XNU patches, the emergency gates (`syshook=0`,
# `syshook-skip=`), and the two cross-module contracts (the `hook.*` HWMonitor nodes and the
# 16-character sandbox whitelist). Everything runs against a fake `SysHookKernelOps` and the REAL
# HwMonRegistry (package/core/Common/hwmonitor/core/HwMonRegistry.cpp), because the failure that matters
# is a boot-time one: a bad manifest that mounts nothing, a `..` path handed to the kernel mount, or
# a whitelist entry the sandbox matcher can never see.
#
# -Wall -Wextra -Werror under ASan+UBSan: the same headers are force-loaded into the kernel, so a
# warning here or an out-of-bounds index there is what takes the machine down before launchd.
#
# The suite prints its own "<n> checks" summary; this script fails as soon as the suite fails.
set -eu

SYSHOOK=$(cd "$(dirname "$0")/.." && pwd -P)
PKG=$(cd "$SYSHOOK/.." && pwd -P) # package/core: "Common/types.h" and "hwmonitor/..." resolve via COMMON
COMMON="$PKG/Common"
CXX=${CXX:-clang++}
OUT=${TMPDIR:-/tmp}/dagu-syshook-host-tests.$$
rm -rf "$OUT"
mkdir -p "$OUT"
trap 'rm -rf "$OUT"' EXIT INT TERM
cd "$SYSHOOK"

# The SDK's headers on Darwin, asked for with xcrun (the toolchain the build chain uses).
SYSROOT_FLAG=
if [ "$(uname -s)" = "Darwin" ] && command -v xcrun >/dev/null 2>&1; then
    SDK=$(xcrun --show-sdk-path 2>/dev/null || true)
    if [ -n "$SDK" ]; then
        SYSROOT_FLAG="-isysroot $SDK"
    fi
fi

# C++20 is the kernel TU's standard (`-std=gnu++2b` in the XNU record); the host build must not be
# more permissive than the one that ships. -fno-exceptions/-fno-rtti mirror the archive build.
COMMON_FLAGS="-std=c++20 -Wall -Wextra -Werror -Wdeprecated-enum-compare-conditional \
-fno-exceptions -fno-rtti -fsanitize=address,undefined -fno-omit-frame-pointer -g"

# `types.h` and `hwmonitor/HWMonitor.h` come from package/core/Common; the module's own headers from the
# package root. Those two roots are the entire include surface (zero XNU private headers).
INCS="-iquote $COMMON -I$COMMON -I$SYSHOOK"
HOST="-DHW_MONITOR_HOST_TEST -DDAGU_SYSHOOK_HOST_TEST"

LINKFLAGS=""
if [ "$(uname -s)" = "Darwin" ]; then
    # An unsigned ASan-instrumented Mach-O can hang on exec instead of failing loudly.
    LINKFLAGS="-Wl,-adhoc_codesign"
fi

fail() {
    printf 'syshook: %s\n' "$*" >&2
    exit 1
}

compile() {
    src=$1
    obj=$2
    # shellcheck disable=SC2086
    $CXX $COMMON_FLAGS $SYSROOT_FLAG $INCS $HOST -O1 -c "$src" -o "$obj" ||
        fail "compile failed: $src"
}

echo "== syshook: manifest parser + mount loop + HWMonitor nodes (package/core/SysHook)"
compile tests/test_syshook.cpp "$OUT/test_syshook.o"
compile core/SysHookMount.cpp "$OUT/SysHookMount.o"
compile core/SysHookConsole.cpp "$OUT/SysHookConsole.o"
compile profiles/SysHookProfileIpados17.cpp "$OUT/SysHookProfileIpados17.o"
# The real registry, not a mock: registering/publishing here is the same code the kernel links.
compile "$COMMON/hwmonitor/core/HwMonRegistry.cpp" "$OUT/HwMonRegistry.o"

# shellcheck disable=SC2086
$CXX $COMMON_FLAGS "$OUT/test_syshook.o" "$OUT/SysHookMount.o" "$OUT/SysHookConsole.o" \
    "$OUT/SysHookProfileIpados17.o" "$OUT/HwMonRegistry.o" $LINKFLAGS \
    -o "$OUT/test_syshook" ||
    fail "link failed: test_syshook"

if ! "$OUT/test_syshook" > "$OUT/suite.log" 2>&1; then
    cat "$OUT/suite.log"
    fail "test_syshook FAILED"
fi
cat "$OUT/suite.log"
count=$(grep -o '[0-9][0-9]* checks' "$OUT/suite.log" | tail -n 1 | cut -d' ' -f1)
if [ -z "$count" ] || [ "$count" -lt 150 ]; then
    fail "the suite printed no plausible check count (got '$count'; expected >= 150)"
fi

echo "== syshook: dynamic trust cache core (TSV parser + v2 module bytes + table + chain, ASan/UBSan clean)"
compile tests/test_trust_cache.cpp "$OUT/test_trust_cache.o"

# shellcheck disable=SC2086
$CXX $COMMON_FLAGS "$OUT/test_trust_cache.o" $LINKFLAGS -o "$OUT/test_trust_cache" ||
    fail "link failed: test_trust_cache"

if ! "$OUT/test_trust_cache" > "$OUT/tc-suite.log" 2>&1; then
    cat "$OUT/tc-suite.log"
    fail "test_trust_cache FAILED"
fi
cat "$OUT/tc-suite.log"
tc_count=$(grep -o '[0-9][0-9]* checks' "$OUT/tc-suite.log" | tail -n 1 | cut -d' ' -f1)
if [ -z "$tc_count" ] || [ "$tc_count" -lt 100 ]; then
    fail "trust cache suite printed no plausible check count (got '$tc_count'; expected >= 100)"
fi

echo "== syshook: PASS ($count syshook checks + $tc_count trust-cache checks; ASan/UBSan clean)"
exit 0

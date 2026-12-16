#!/bin/sh
# Host unit tests for package/UfsDisk (no device, no kernel, no XNU private headers).
#
# What is checked here, in three binaries built from the REAL production sources:
#   tests/test_gpt_and_fence      -- inner 512 B GPT at LBA 40, header/entry CRC32 rejection,
#                                    legacy SHNGROOT rejection, LUN 0..7 outer GPT scan +
#                                    unixnu 47 GiB/1 GiB split + native_ufs_part_* ABI, and the
#                                    47 GiB + 1 GiB WriteFence (out-of-range, straddle, non-LUN-0,
#                                    32-bit overflow, overlapping registration).
#   tests/test_block_plan         -- exhaustive 512 B -> 4 KiB three-phase decomposition and the
#                                    64-bit stripe mask, byte-exact conservation.
#   tests/test_engine_concurrency -- 16 pthreads x >= 6000 mixed operations against a simulated 4 KiB
#                                    disk through UfsBlockEngine + UfsStripeLock + UfsDmaPool, with
#                                    per-sector generation/CRC tear detection, a two-writer RMW
#                                    handoff (lost-update detector), DMA pool leak checks, and the
#                                    "aligned LBA-40 path performs zero RMW" assertion.
#
# -Wall -Wextra -Werror and ASan+UBSan: the same engine sources are compiled by the kernel build, so a
# warning here or an out-of-bounds RMW bounce there is what corrupts a user's root volume.
#
# macOS runs these binaries under the execution monitor, which refuses unsigned ad-hoc Mach-O: each
# binary gets `codesign --force --sign -` before it is executed.
set -eu

TESTS=$(cd "$(dirname "$0")" && pwd -P)
UFSDISK=$(cd "$TESTS/.." && pwd -P)
PKG=$(cd "$UFSDISK/../.." && pwd -P) # package/: "types.h" lives in package/core/Common
COMMON="$PKG/core/Common"
ENGINE="$UFSDISK/engine"
INCLUDE="$UFSDISK/include"
CXX=${CXX:-clang++}
OUT=${TMPDIR:-/tmp}/dagu-ufsdisk-host-tests.$$
rm -rf "$OUT"
mkdir -p "$OUT"
trap 'rm -rf "$OUT"' EXIT INT TERM

# The SDK headers, asked for with xcrun (the toolchain the build chain uses).
SYSROOT_FLAG=
if [ "$(uname -s)" = "Darwin" ] && command -v xcrun >/dev/null 2>&1; then
    SDK=$(xcrun --show-sdk-path 2>/dev/null || true)
    if [ -n "$SDK" ]; then
        SYSROOT_FLAG="-isysroot $SDK"
    fi
fi

COMMON_FLAGS="-std=c++20 -Wall -Wextra -Werror -Wno-unused-parameter -fno-exceptions -fno-rtti \
-fsanitize=address,undefined -fno-omit-frame-pointer -g"

# The engine is header-only-dependency clean: include/, engine/ and package/core/Common are the whole
# include surface. UFSDISK_HOST_TEST selects pthread + posix_memalign over IOLock + IOBufferMemory.
INCS="-I$INCLUDE -I$ENGINE -iquote $COMMON -I$COMMON"
HOST="-DUFSDISK_HOST_TEST=1"

LINKFLAGS=""
if [ "$(uname -s)" = "Darwin" ]; then
    # An unsigned ASan-instrumented Mach-O can hang on exec instead of failing loudly.
    LINKFLAGS="-Wl,-adhoc_codesign"
fi

fail() {
    printf 'ufsdisk: %s\n' "$*" >&2
    exit 1
}

compile() {
    src=$1
    obj=$2
    # shellcheck disable=SC2086
    $CXX $COMMON_FLAGS $SYSROOT_FLAG $INCS $HOST -O1 -c "$src" -o "$obj" ||
        fail "compile failed: $src"
}

sign_and_run() {
    name=$1
    binary=$2
    if [ "$(uname -s)" = "Darwin" ] && command -v codesign >/dev/null 2>&1; then
        codesign --force --sign - "$binary" >/dev/null 2>&1 ||
            fail "codesign failed: $binary"
    fi
    if ! "$binary" > "$OUT/$name.log" 2>&1; then
        cat "$OUT/$name.log" >&2
        fail "$name FAILED"
    fi
    # The suite log goes to stdout, but this function's stdout is captured for the count, so the
    # log itself is echoed on stderr (still visible, still ordered with the phase banners).
    cat "$OUT/$name.log" >&2
    count=$(grep -Eo '[0-9]+ checks?' "$OUT/$name.log" | tail -n 1 | cut -d' ' -f1)
    if [ -z "$count" ] || [ "$count" -lt 20 ]; then
        fail "$name printed no plausible check count (got '$count')"
    fi
    printf '%s' "$count"
}

echo "== ufsdisk: inner GPT + write fence + partition scan (engine/UfsPartitionTable.cpp)"
compile "$TESTS/test_gpt_and_fence.cpp" "$OUT/test_gpt_and_fence.o"
compile "$ENGINE/UfsPartitionTable.cpp" "$OUT/UfsPartitionTable.o"
# shellcheck disable=SC2086
$CXX $COMMON_FLAGS "$OUT/test_gpt_and_fence.o" "$OUT/UfsPartitionTable.o" $LINKFLAGS \
    -o "$OUT/test_gpt_and_fence" || fail "link failed: test_gpt_and_fence"
N1=$(sign_and_run test_gpt_and_fence "$OUT/test_gpt_and_fence")

echo "== ufsdisk: 512 B -> 4 KiB plan + stripe mask (include/UfsBlockPlan.h)"
compile "$TESTS/test_block_plan.cpp" "$OUT/test_block_plan.o"
# shellcheck disable=SC2086
$CXX $COMMON_FLAGS "$OUT/test_block_plan.o" $LINKFLAGS -o "$OUT/test_block_plan" ||
    fail "link failed: test_block_plan"
N2=$(sign_and_run test_block_plan "$OUT/test_block_plan")

echo "== ufsdisk: 16-thread block engine, RMW vs aligned bulk (engine/UfsBlockEngine.cpp)"
compile "$TESTS/test_engine_concurrency.cpp" "$OUT/test_engine_concurrency.o"
compile "$ENGINE/UfsStripeLock.cpp" "$OUT/UfsStripeLock.o"
compile "$ENGINE/UfsDmaPool.cpp" "$OUT/UfsDmaPool.o"
compile "$ENGINE/UfsBlockEngine.cpp" "$OUT/UfsBlockEngine.o"
# shellcheck disable=SC2086
$CXX $COMMON_FLAGS "$OUT/test_engine_concurrency.o" "$OUT/UfsStripeLock.o" "$OUT/UfsDmaPool.o" \
    "$OUT/UfsBlockEngine.o" $LINKFLAGS -o "$OUT/test_engine_concurrency" ||
    fail "link failed: test_engine_concurrency"
N3=$(sign_and_run test_engine_concurrency "$OUT/test_engine_concurrency")

TOTAL=$((N1 + N2 + N3))
if [ "$TOTAL" -lt 3000 ]; then
    fail "suspiciously few checks in total (got $TOTAL; expected >= 3000)"
fi

echo "== ufsdisk: PASS: $TOTAL checks (3 suites: gpt+fence $N1, plan $N2, engine $N3; ASan/UBSan clean)"
exit 0

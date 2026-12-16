#!/bin/sh
# Host unit tests for package/Touch: the first register-level suite for Hx83121.c, the Himax
# HX83121A protocol layer (bus framing, chip-ID probe with its safe-mode fallback, and the 68-byte
# touch event packet).
#
# Three gates:
#
#   1. tests/touch_test.cpp linked against the real Hx83121.c and the real QcomGeniSpi.c +
#      QcomGeniSe.c (package/soc/Qcom/geni), over a register-level model of the QPUV3 serial engine in
#      FIFO mode with an HX83121A register bank behind it, built with
#      -fsanitize=address,undefined. The suite pins the frame layout on the wire (F3 read phases,
#      F2 write phases, the 4-byte little-endian address latch, the read-control write, the 71-byte
#      event fetch), the probe's accept / safe-mode / retry / NODEV logic, the packet decode and
#      every guard (all-zero packet, checksum, release frame, out-of-range coordinate, count nibble
#      wider than the point slots), plus the timeout recovery when the bus stops answering;
#   2. no object carries a static constructor -- Hx83121.c and the GENI units are called from probe
#      threads that run before any IOKit class is registered, so a __mod_init_func slot would be a
#      boot-order bug. Both spellings are gated (the local __GLOBAL__sub_I_* symbol and the section
#      size);
#   3. every `.c` unit also compiles in the kernel's freestanding dialect (C11, -ffreestanding
#      -nostdlibinc) with -fsyntax-only: the touch path pulls in qcom/geni/QcomGeniSpi.h and
#      DaguTouchBoard.h, and none of them may grow a libc dependency.
#
# Everything host-side is built with -Wall -Wextra -Werror, and the link carries
# -Wl,-adhoc_codesign: an unsigned arm64 binary on this host is killed at exec (STAT=U) instead of
# failing a check, which would look like a hang.
set -eu

HERE=$(cd "$(dirname "$0")" && pwd -P)
TOUCH=$(cd "$HERE/.." && pwd -P)
PKG=$(cd "$TOUCH/../.." && pwd -P)          # package
COMMON="$PKG/core/Common"
MMIO="$COMMON/mmio"
GENI="$PKG/soc/Qcom/geni"
QCOMCOMMON="$PKG/soc/Qcom"
CXX=${CXX:-clang++}
CC=${CC:-clang}
OUT=${TMPDIR:-/tmp}/dagu-touch-host-tests.$$
rm -rf "$OUT"
mkdir -p "$OUT"
trap 'rm -rf "$OUT"' EXIT INT TERM

# Same toolchain the build chain uses; fall back to the default SDK on non-macOS hosts.
if command -v xcrun >/dev/null 2>&1; then
    SDKROOT=$(xcrun --show-sdk-path)
    SYSROOT_FLAG="-isysroot $SDKROOT"
    # An ASan-instrumented arm64 binary needs an ad-hoc signature to be executable on this host.
    CODESIGN_FLAG="-Wl,-adhoc_codesign"
else
    SYSROOT_FLAG=""
    CODESIGN_FLAG=""
fi

COMMON_FLAGS="-Wall -Wextra -Werror -O1"
CXX_FLAGS="$COMMON_FLAGS -fno-exceptions -fno-rtti -std=c++20"
CC_FLAGS="$COMMON_FLAGS -std=c11"
# -I$PKG is what makes Hx83121.h's "_Qcom/geni/QcomGeniSpi.h" resolve exactly as it does in the
# kernel build; -I$MMIO mirrors package/soc/Qcom/pinctrl's "mmio/DaguMmio.h" search the same way.
INCLUDES="-I$PKG -I$COMMON -I$MMIO -I$GENI -I$QCOMCOMMON -I$TOUCH"
SOURCES="$TOUCH/Hx83121.c $GENI/QcomGeniSe.c $GENI/QcomGeniSpi.c"

echo "== touch: build the units (C11 for the .c files, C++20 for the suite)"
for src in $SOURCES; do
    # shellcheck disable=SC2086
    $CC $SYSROOT_FLAG $CC_FLAGS $INCLUDES -c "$src" -o "$OUT/$(basename "$src" .c).o"
done

echo "== touch: Hx83121A probe and event packet over the GENI SPI register model ($HERE/touch_test.cpp)"
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG $CXX_FLAGS $CODESIGN_FLAG $INCLUDES \
    -fsanitize=address,undefined -fno-omit-frame-pointer \
    "$HERE/touch_test.cpp" \
    "$OUT/Hx83121.o" "$OUT/QcomGeniSe.o" "$OUT/QcomGeniSpi.o" \
    -o "$OUT/touch-test"

if ! "$OUT/touch-test" > "$OUT/suite.log" 2>&1; then
    cat "$OUT/suite.log"
    echo "touch: $OUT/touch-test FAILED" >&2
    exit 1
fi
cat "$OUT/suite.log"

CHECKS=$(grep -o '[0-9][0-9]* checks' "$OUT/suite.log" | tail -n 1 | cut -d' ' -f1)
if [ -z "$CHECKS" ]; then
    echo "touch: touch_test printed no check count" >&2
    exit 1
fi

echo "== touch: no translation unit carries a static constructor"
TOOLCHAIN_PREFIX=""
if command -v xcrun >/dev/null 2>&1; then
    TOOLCHAIN_PREFIX="xcrun "
fi
for obj in "$OUT/Hx83121.o" "$OUT/QcomGeniSe.o" "$OUT/QcomGeniSpi.o"; do
    # `nm -a`, not `nm -g`: a static initializer is a *local* symbol, so a global-only listing
    # would never see the very thing this gate is about.
    # shellcheck disable=SC2086
    if ${TOOLCHAIN_PREFIX}nm -a "$obj" | grep -q '__GLOBAL__sub_I'; then
        echo "touch: $(basename "$obj") defines __GLOBAL__sub_I_* (static constructor); it must not" >&2
        exit 1
    fi
    if command -v xcrun >/dev/null 2>&1; then
        if xcrun otool -l "$obj" | grep -A4 '__mod_init_func' |
                grep -Eq 'size 0x0*[1-9a-fA-F]'; then
            echo "touch: $(basename "$obj") has a __DATA,__mod_init_func slot; it must not" >&2
            exit 1
        fi
    fi
done
echo "   ctor gate: PASS (no __GLOBAL__sub_I_*, no __mod_init_func slot)"

echo "== touch: the .c units compile in the kernel dialect (-ffreestanding -nostdlibinc, C11)"
for src in $SOURCES; do
    # shellcheck disable=SC2086
    if ! $CC $SYSROOT_FLAG -std=c11 -ffreestanding -nostdlibinc -Wall -Wextra -Werror \
            $INCLUDES -fsyntax-only "$src" > "$OUT/freestanding.log" 2>&1; then
        cat "$OUT/freestanding.log"
        echo "touch: $(basename "$src") does not compile freestanding" >&2
        exit 1
    fi
    if grep -q 'warning:' "$OUT/freestanding.log"; then
        cat "$OUT/freestanding.log"
        echo "touch: $(basename "$src") freestanding build is not warning-free" >&2
        exit 1
    fi
done
echo "   kernel dialect: PASS (0 warnings, 0 errors)"

echo "== touch: all host test suites PASS ($CHECKS checks)"
echo "   static constructors: 0 (nm/otool gate)"
echo "   kernel dialect:      PASS"

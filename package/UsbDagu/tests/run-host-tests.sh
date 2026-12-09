#!/bin/sh
# Host unit tests for package/UsbDagu's usbmux logic core (no IOKit, no USB, no device).
#
# One device-free suite, tests/usbmux_test.cpp, linked against the real DaguUsbMux.cpp
# exactly as the kernel will compile it (the file has no KERNEL guard because it has no
# kernel half at all).  The suite pins the two frames captured from macOS usbmuxd on the
# wire -- the 20-byte version negotiation frame and the 36-byte SYN to port 62078 -- and
# then exercises the header codec, the TCP segment codec and checksum, the device-side
# state machine (SYN/SYN-ACK/ACK/data/FIN/RST), the four-slot session table and the
# 64 KiB bulk-stream reassembler.
#
# Every source is built with -Wall -Wextra -Werror -fsanitize=address,undefined, because
# a warning or an out-of-bounds access here is one in the kernel build.  The script
# returns non-zero as soon as the suite fails and prints the check count the suite
# reported, so the banner never drifts from what actually ran.
set -eu

USBDAGU=$(cd "$(dirname "$0")/.." && pwd -P)
REPO=$(cd "$USBDAGU/../.." && pwd -P)
CXX=${CXX:-clang++}
OUT=${TMPDIR:-/tmp}/dagu-usb-mux-host-tests.$$
rm -rf "$OUT"
mkdir -p "$OUT"
trap 'rm -rf "$OUT"' EXIT INT TERM

# Same toolchain the build chain uses; fall back to the default SDK on non-macOS hosts.
if command -v xcrun >/dev/null 2>&1; then
    SDKROOT=$(xcrun --show-sdk-path)
    SYSROOT_FLAG="-isysroot $SDKROOT"
else
    SYSROOT_FLAG=""
fi

COMMON_FLAGS="-Wall -Wextra -Werror -fsanitize=address,undefined -fno-omit-frame-pointer -O1"

echo "== usb: usbmux protocol core (frames, TCP segments, state machine, stream)"
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG $COMMON_FLAGS -std=gnu++2b \
    -I"$REPO/package/common" \
    -I"$USBDAGU" \
    "$USBDAGU/tests/usbmux_test.cpp" \
    "$USBDAGU/DaguUsbMux.cpp" \
    -o "$OUT/usbmux-test"

if ! "$OUT/usbmux-test" > "$OUT/suite.log" 2>&1; then
    cat "$OUT/suite.log"
    echo "usb: $OUT/usbmux-test FAILED" >&2
    exit 1
fi
cat "$OUT/suite.log"

CHECKS=$(grep -o '[0-9][0-9]* checks' "$OUT/suite.log" | tail -n 1 | cut -d' ' -f1)
if [ -z "$CHECKS" ]; then
    echo "usb: usbmux_test printed no check count" >&2
    exit 1
fi

echo "== usb: all host test suites PASS ($CHECKS checks)"

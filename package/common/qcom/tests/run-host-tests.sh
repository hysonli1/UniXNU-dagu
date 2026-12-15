#!/bin/sh
# Host unit tests for the shared qcom layer as this tree's include paths still see it:
# package/common/qcom/DaguSpmiV5.h and package/common/qcom/DaguRpmh.h are the forwarders that
# keep `#include "qcom/..."` working for Buttons, Sensors, Power/charging, UsbDagu, Media/Audio
# and Media/Video; the implementations live in package/qcom/{spmi,rpmh} (wave 1) and are what
# these suites exercise. DaguSpmiV5.h is header-only; the RPMh module -- the AOP cmd-db parser,
# the leased Active TCS slots of APPS RSC DRV-2, and the per-client ARC level aggregation -- is
# compiled here from its one canonical source, package/qcom/rpmh/DaguRpmh.cpp. The forwarder TU
# package/common/qcom/DaguRpmh.cpp is deliberately gone: two objects of one module would be two
# owners of the TCS slot bitmap.
#
# Two device-free suites:
#   1. tests/spmi_v5_test.cpp, over a fake register file that answers the same four windows the
#      board's device tree declares ("core", "chnls", "obsrvr", "cnfg"). It pins the constants
#      against fdt.dts:4144 and against the kernel driver's offsets, then exercises the command
#      word, the PPID->APID and ownership decode, the observer read, the chnls write, the
#      EE0-only write gate and the STATUS error ranking.
#   2. tests/rpmh_test.cpp, linked against the real DaguRpmh.cpp, over a flat fake DRV-2
#      register file (offsets relative to 0x18220000) and a synthetic cmd-db image: the
#      database parser and its level-index rule, the TCS register sequence, slot leasing under
#      contention (both slots busy -> nothing written), a send timeout, the max-of-clients
#      aggregation, the batch all-or-nothing rule, and the "above the whole table is refused,
#      never clamped" boundary.
#
# Everything is built with -Wall -Wextra -Werror -fsanitize=address,undefined: a warning
# or an out-of-bounds access here is one in the kernel build. The header must also still
# compile as plain C11 (it is included from the kernel side as much as from a host test),
# so the script compiles it twice and fails on either.
#
# The script exits non-zero as soon as anything fails, and prints the check count the suite
# reported, so the banner never drifts from what actually ran.
set -eu

HERE=$(cd "$(dirname "$0")" && pwd -P)
QCOM=$(cd "$HERE/.." && pwd -P)
COMMON=$(cd "$QCOM/.." && pwd -P)
RPMH=$(cd "$COMMON/../qcom/rpmh" && pwd -P)
CXX=${CXX:-clang++}
CC=${CC:-clang}
OUT=${TMPDIR:-/tmp}/dagu-spmi-v5-host-tests.$$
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

COMMON_FLAGS="-Wall -Wextra -Werror -fsanitize=address,undefined -fno-omit-frame-pointer -O1"

echo "== spmi: DaguSpmiV5.h compiles as C11 (the kernel half includes it too)"
cat > "$OUT/c11_probe.c" <<'PROBE'
#include "DaguSpmiV5.h"

int main(void)
{
    DaguSpmiV5Bus bus;

    daguSpmiV5BusReset(&bus);
    if (daguSpmiV5Cmd(DAGU_SPMI_V5_OP_EXT_READL, 0x06U, 1U) != 0x08000060U) {
        return 1;
    }
    return (daguSpmiV5Ppid(2U, 0x1000U) == 0x210U) ? 0 : 1;
}
PROBE
# shellcheck disable=SC2086
$CC $SYSROOT_FLAG -Wall -Wextra -Werror -std=c11 -I"$COMMON" -I"$QCOM" \
    "$OUT/c11_probe.c" -o "$OUT/c11-probe"
"$OUT/c11-probe"

echo "== spmi: v5 arbiter constants, command encoding, APID/owner, observer read, chnls write, gate"
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG $COMMON_FLAGS -std=gnu++2b \
    -I"$COMMON" \
    -I"$QCOM" \
    "$HERE/spmi_v5_test.cpp" \
    -o "$OUT/spmi-v5-test"

if ! "$OUT/spmi-v5-test" > "$OUT/suite.log" 2>&1; then
    cat "$OUT/suite.log"
    echo "spmi: $OUT/spmi-v5-test FAILED" >&2
    exit 1
fi
cat "$OUT/suite.log"

CHECKS=$(grep -o '[0-9][0-9]* checks' "$OUT/suite.log" | tail -n 1 | cut -d' ' -f1)
if [ -z "$CHECKS" ]; then
    echo "spmi: spmi_v5_test printed no check count" >&2
    exit 1
fi

echo "== rpmh: cmd-db parser, Active TCS leasing/contention/timeout, ARC aggregation"
# The unit under test is the real package/qcom/rpmh/DaguRpmh.cpp, the one implementation. There is
# no package/common/qcom/DaguRpmh.cpp any more: that transitional forwarder TU is gone so nothing
# can compile a second object of the same module, and this script names the canonical file
# directly. Built without -DKERNEL, so the IOKit backend is out and the suite injects its own
# register file through RpmhBackend: if the pure half (or the transaction code) ever grew a
# kernel-only dependency, this link fails.
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG $COMMON_FLAGS -std=gnu++2b $CODESIGN_FLAG \
    -I"$COMMON" \
    -I"$QCOM" \
    "$HERE/rpmh_test.cpp" \
    "$RPMH/DaguRpmh.cpp" \
    -o "$OUT/rpmh-test"

if ! "$OUT/rpmh-test" > "$OUT/rpmh.log" 2>&1; then
    cat "$OUT/rpmh.log"
    echo "rpmh: $OUT/rpmh-test FAILED" >&2
    exit 1
fi
cat "$OUT/rpmh.log"

RPMH_CHECKS=$(grep -o '[0-9][0-9]* checks' "$OUT/rpmh.log" | tail -n 1 | cut -d' ' -f1)
if [ -z "$RPMH_CHECKS" ]; then
    echo "rpmh: rpmh_test printed no check count" >&2
    exit 1
fi

echo "== rpmh: DaguRpmh.o carries no static constructor"
# The module is called from UsbDagu's earliest probe thread and from drivers that run before any
# IOKit class is registered, so a __mod_init_func slot (or a __GLOBAL__sub_I_*) would be a boot
# order bug, not a style issue. Gate both spellings on the object the kernel links.
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG -Wall -Wextra -Werror -O1 -std=gnu++2b \
    -I"$COMMON" \
    -I"$QCOM" \
    -c "$RPMH/DaguRpmh.cpp" -o "$OUT/DaguRpmh.o"

TOOLCHAIN_PREFIX=""
if command -v xcrun >/dev/null 2>&1; then
    TOOLCHAIN_PREFIX="xcrun "
fi
# `nm -a`, not `nm -g`: a static initializer is a *local* symbol, so a global-only listing would
# never see the very thing this gate is about.
# shellcheck disable=SC2086
if ${TOOLCHAIN_PREFIX}nm -a "$OUT/DaguRpmh.o" | grep -q '__GLOBAL__sub_I'; then
    echo "rpmh: DaguRpmh.o defines __GLOBAL__sub_I_* (static constructor); it must not" >&2
    exit 1
fi
if command -v xcrun >/dev/null 2>&1; then
    # The section table is the only reliable statement about __DATA,__mod_init_func: sizes matter,
    # not names, because one slot is one 8-byte function pointer (otool prints addr BEFORE size).
    if xcrun otool -l "$OUT/DaguRpmh.o" | grep -A4 '__mod_init_func' |
            grep -Eq 'size 0x0*[1-9a-fA-F]'; then
        echo "rpmh: DaguRpmh.o has a __DATA,__mod_init_func slot; it must not" >&2
        exit 1
    fi
fi

echo "== qcom: all host test suites PASS ($CHECKS spmi checks, $RPMH_CHECKS rpmh checks)"

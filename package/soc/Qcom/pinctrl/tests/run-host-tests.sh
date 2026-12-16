#!/bin/sh
# Host unit tests for package/soc/Qcom/pinctrl: QcomTlmm.h (the pin geometry and the ctl word's
# fields) and QcomTlmm.cpp (the per-page windows and the read-modify-write).
#
# Four gates, in the order a mistake should be caught:
#
#   1. tests/tlmm_test.cpp linked against the real QcomTlmm.cpp and the real DaguMmio.cpp, over
#      bound fake pages, with -fsanitize=address,undefined. The load-bearing case is the ctl RMW:
#      every fake page starts at 0xFFFFFC00 (the reserved/egpio residue this SoC reads back), and
#      every configuration has to leave it there while replacing bits 9:0. PULL_UP == 3 is
#      asserted both as a constant and through this board's own ctl words (0x003 / 0x007 / 0x201 /
#      0x3C3), because "pull-up is 2" was bug D6-2 and a constant that is only checked against
#      itself would not catch a recurrence.
#   2. QcomTlmm.o carries no static constructor: the pad windows are opened from probe threads
#      that run before IOKit registers anything.
#   3. The header compiles as plain C (it is a macro/field table plus an extern "C" surface, and
#      the tree has `.c` units -- Touch/GeniSpi.c -- that may include it).
#   4. QcomTlmm.cpp compiles against the REAL XNU kernel headers with -DKERNEL, 0 warnings and 0
#      errors, using the flags XNU's own build recorded. That is what keeps the kernel half (the
#      IOMemoryDescriptor mapper path inside DaguMmio) honest without a kernel build. SKIPs when
#      no build record exists, like package/core/Common/mmio's suite.
#
# Everything is -Wall -Wextra -Werror, and the link carries -Wl,-adhoc_codesign: an unsigned arm64
# binary on this host is killed at exec instead of failing a check, which would look like a hang.
set -eu

HERE=$(cd "$(dirname "$0")" && pwd -P)
TLMM=$(cd "$HERE/.." && pwd -P)
QCOM=$(cd "$TLMM/.." && pwd -P)
PACKAGE=$(cd "$QCOM/../.." && pwd -P)
COMMON=$(cd "$PACKAGE/core/Common" && pwd -P)
MMIO="$COMMON/mmio"
DAGUPKG=$(cd "$COMMON/../../.." && pwd -P)   # UniXNU-dagu
CXX=${CXX:-clang++}
CC=${CC:-clang}
OUT=${TMPDIR:-/tmp}/dagu-qcom-tlmm-host-tests.$$
rm -rf "$OUT"
mkdir -p "$OUT"
trap 'rm -rf "$OUT"' EXIT INT TERM

SYSROOT_FLAG=
CODESIGN_FLAG=
if command -v xcrun >/dev/null 2>&1; then
    SDKROOT=$(xcrun --show-sdk-path)
    SYSROOT_FLAG="-isysroot $SDKROOT"
    CODESIGN_FLAG="-Wl,-adhoc_codesign"
fi

COMMON_FLAGS="-Wall -Wextra -Werror -fno-exceptions -fno-rtti -O1"
PLAIN_FLAGS="-Wall -Wextra -Werror -fno-exceptions -fno-rtti -O1"
# package/core/Common carries types.h; package/soc/Qcom is what makes "pinctrl/QcomTlmm.h" resolve the way
# a driver writes it; package itself is what package/Wifi and package/Sensors compile against.
INCLUDES="-I$COMMON -I$QCOM -I$PACKAGE"

echo "== qcom/pinctrl: geometry, ctl encode and the RMW (host, bound pages)"
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG $COMMON_FLAGS -std=c++20 $CODESIGN_FLAG $INCLUDES \
    -fsanitize=address,undefined -fno-omit-frame-pointer \
    "$HERE/tlmm_test.cpp" \
    "$TLMM/QcomTlmm.cpp" \
    "$MMIO/DaguMmio.cpp" \
    -o "$OUT/tlmm-test"

if ! "$OUT/tlmm-test" > "$OUT/suite.log" 2>&1; then
    cat "$OUT/suite.log"
    echo "soc/Qcom/pinctrl: $OUT/tlmm-test FAILED" >&2
    exit 1
fi
cat "$OUT/suite.log"

CHECKS=$(grep -o '[0-9][0-9]* checks' "$OUT/suite.log" | tail -n 1 | cut -d' ' -f1)
if [ -z "$CHECKS" ]; then
    echo "soc/Qcom/pinctrl: tlmm_test printed no check count" >&2
    exit 1
fi

echo "== qcom/pinctrl: QcomTlmm.h compiles as C and the surface is a C ABI"
cat > "$OUT/c_probe.c" <<'PROBE'
#include "pinctrl/QcomTlmm.h"

int main(void)
{
    UINT32 ctl = 0u;
    BOOL high = FALSE;

    /* Geometry and the field layout, read from a `.c` unit. */
    if (QCOM_TLMM_BASE != 0x0F000000ull) return 1;
    if (QCOM_TLMM_NORTH != 0x00900000u) return 2;
    if (QCOM_TLMM_PULL_UP != 3u) return 3;
    if (QCOM_TLMM_CFG_MASK != 0x3FFu) return 4;
    if (qcomTlmmPinBase(QCOM_TLMM_NORTH, 20u) != 0x0F914000ull) return 5;
    if (qcomTlmmEncodeCtl(0u, QCOM_TLMM_PULL_UP, QCOM_TLMM_DRV_2MA, FALSE) != 0x003u) return 6;
    if (qcomTlmmCtlApply(0xFFFFFC00u, 0u, QCOM_TLMM_PULL_UP, QCOM_TLMM_DRV_2MA, FALSE) != 0xFFFFFC03u)
        return 7;
    if (qcomTlmmTileValid(QCOM_TLMM_SOUTH) != TRUE) return 8;

    /* The extern "C" surface: a wrong declaration would not link. No page is bound in this probe
     * and the host has no mapper, so every call has to fail rather than pretend. */
    if (qcomTlmmConfig(QCOM_TLMM_NORTH, 20u, 0u, QCOM_TLMM_PULL_UP, QCOM_TLMM_DRV_2MA, FALSE) != FALSE)
        return 9;
    if (qcomTlmmSetOut(QCOM_TLMM_NORTH, 20u, TRUE) != FALSE) return 10;
    if (qcomTlmmReadIn(QCOM_TLMM_NORTH, 20u, &high) != FALSE) return 11;
    if (qcomTlmmReadCtl(QCOM_TLMM_NORTH, 20u, &ctl) != FALSE) return 12;
    return 0;
}
PROBE
# shellcheck disable=SC2086
$CC $SYSROOT_FLAG -Wall -Wextra -Werror -std=c11 $INCLUDES -c "$OUT/c_probe.c" -o "$OUT/c_probe.o"
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG $PLAIN_FLAGS -std=c++20 $INCLUDES -c "$TLMM/QcomTlmm.cpp" -o "$OUT/qcomtlmm-c11.o"
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG $PLAIN_FLAGS -std=c++20 -I"$COMMON" -I"$MMIO" -c "$MMIO/DaguMmio.cpp" -o "$OUT/daummio-c11.o"
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG -Wl,-adhoc_codesign "$OUT/c_probe.o" "$OUT/qcomtlmm-c11.o" "$OUT/daummio-c11.o" \
    -o "$OUT/c-probe"
"$OUT/c-probe"
echo "   C probe: PASS"

echo "== qcom/pinctrl: QcomTlmm.o carries no static constructor"
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG $PLAIN_FLAGS -std=c++20 $INCLUDES -c "$TLMM/QcomTlmm.cpp" -o "$OUT/QcomTlmm.o"

TOOLCHAIN_PREFIX=""
if command -v xcrun >/dev/null 2>&1; then
    TOOLCHAIN_PREFIX="xcrun "
fi
# `nm -a`, not `nm -g`: a static initializer is a *local* symbol.
# shellcheck disable=SC2086
if ${TOOLCHAIN_PREFIX}nm -a "$OUT/QcomTlmm.o" | grep -q '__GLOBAL__sub_I'; then
    echo "soc/Qcom/pinctrl: QcomTlmm.o defines __GLOBAL__sub_I_* (static constructor); it must not" >&2
    exit 1
fi
if command -v xcrun >/dev/null 2>&1; then
    if xcrun otool -l "$OUT/QcomTlmm.o" | grep -A4 '__mod_init_func' |
            grep -Eq 'size 0x0*[1-9a-fA-F]'; then
        echo "soc/Qcom/pinctrl: QcomTlmm.o has a __DATA,__mod_init_func slot; it must not" >&2
        exit 1
    fi
fi
for sym in _qcomTlmmConfig _qcomTlmmSetOut _qcomTlmmReadIn _qcomTlmmReadCtl; do
    # shellcheck disable=SC2086
    if ! ${TOOLCHAIN_PREFIX}nm -g "$OUT/QcomTlmm.o" | grep -q " $sym\$"; then
        echo "soc/Qcom/pinctrl: QcomTlmm.o does not export $sym (extern \"C\" ABI broken)" >&2
        exit 1
    fi
done
echo "   ctor gate: PASS (no __GLOBAL__sub_I_*, no __mod_init_func slot; C ABI intact)"

echo "== qcom/pinctrl: QcomTlmm.cpp against the real XNU kernel headers (-DKERNEL, -fsyntax-only)"
KERNEL_RESULT="SKIP (no XNU build record under $DAGUPKG/out)"
CC_JSON=$(find "$DAGUPKG/out" -maxdepth 12 -name compile_commands.json 2>/dev/null |
              head -n 1 || true)
if [ -n "$CC_JSON" ] && command -v python3 >/dev/null 2>&1; then
    META_DIR=$(find "$(dirname "$CC_JSON")" -name meta_features.h -maxdepth 4 2>/dev/null |
                   head -n 1 || true)
    if [ -n "$META_DIR" ]; then
        META_DIR=$(dirname "$META_DIR")
    fi
    if python3 - "$CC_JSON" "$TLMM/QcomTlmm.cpp" "$COMMON" "$MMIO" "$PACKAGE" "$META_DIR" "$CXX" \
            "$OUT/kernel-syntax-check.sh" <<'FLAGS'
import json
import shlex
import sys

cc_json, src, common_dir, mmio_dir, package_dir, meta_dir, cxx, out_script = sys.argv[1:9]
records = json.load(open(cc_json))

command = None
for entry in records:
    cmd = entry.get("command") or " ".join(entry.get("arguments") or [])
    if not cmd or not entry.get("file", "").endswith(".cpp"):
        continue
    if "-nostdlibinc" not in cmd or " -D KERNEL" not in cmd:
        continue
    command = cmd
    break

if command is None:
    sys.exit(3)

command = command.replace("CONFIG_NMBCLUSTERS=((1024 * 256) / MCLBYTES)",
                          "CONFIG_NMBCLUSTERS=1024")
tokens = shlex.split(command)

DROP_WITH_ARG = ("-o", "-c", "-Xclang", "-mlinker-version")
DROP_ALONE = ("--driver-mode=g++", "-Weverything", "-O2", "-momit-leaf-frame-pointer")
DROP_PREFIX = ("-W", "-fsanitize", "-g", "-fmerge-all-constants", "-ftrivial",
               "-fsigned-bitfields", "-fno-c++-static-destructors")

argv = [cxx]
index = 1
while index < len(tokens):
    token = tokens[index]
    if token in DROP_WITH_ARG:
        index += 2
        continue
    if token.endswith(".cpp") or token.endswith(".cpo") or token in DROP_ALONE:
        index += 1
        continue
    if token.startswith(DROP_PREFIX):
        index += 1
        continue
    argv.append(token)
    index += 1

argv += ["-Wno-incompatible-sysroot", "-I", common_dir, "-I", mmio_dir, "-I", package_dir]
if meta_dir:
    argv += ["-I", meta_dir]
argv += ["-fsyntax-only", src]


def quote(arg):
    return "'" + arg.replace("'", "'\\''") + "'"


with open(out_script, "w") as handle:
    handle.write("#!/bin/sh\nexec " + " ".join(quote(arg) for arg in argv) + "\n")
FLAGS
    then
        if sh "$OUT/kernel-syntax-check.sh" > "$OUT/kernel.log" 2>&1; then
            WARNINGS=$(grep -c 'warning:' "$OUT/kernel.log" || true)
            ERRORS=$(grep -c 'error:' "$OUT/kernel.log" || true)
            if [ "$WARNINGS" != "0" ] || [ "$ERRORS" != "0" ]; then
                cat "$OUT/kernel.log"
                echo "soc/Qcom/pinctrl: kernel syntax check not clean (warnings=$WARNINGS errors=$ERRORS)" >&2
                exit 1
            fi
            KERNEL_RESULT="PASS (0 warnings, 0 errors; flags from $CC_JSON)"
        else
            cat "$OUT/kernel.log"
            echo "soc/Qcom/pinctrl: QcomTlmm.cpp does not compile against the XNU kernel headers" >&2
            exit 1
        fi
    else
        KERNEL_RESULT="SKIP (no kernel C++ TU found in $CC_JSON)"
    fi
elif [ -n "$CC_JSON" ]; then
    KERNEL_RESULT="SKIP (python3 not available to read $CC_JSON)"
fi
echo "   kernel headers: $KERNEL_RESULT"

echo "== qcom/pinctrl: all host test suites PASS ($CHECKS checks)"

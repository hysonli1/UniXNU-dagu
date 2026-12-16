#!/bin/sh
# Host unit tests for package/soc/Qcom/clk: KonaClkTable.h (the GCC offset/vote/GDSC table) and
# QcomClk.cpp (the vote RMW, the branch halt wait, the GDSC sequence).
#
# Four gates, in the order a mistake should be caught:
#
#   1. tests/clk_test.cpp linked against the real QcomClk.cpp and the real DaguMmio.cpp, over a
#      fake register file and an Io model, with -fsanitize=address,undefined. The vote cases are
#      the load-bearing ones: 0x52008 enables every QUP engine on the SoC at once, so "the
#      neighbour's bit survived" is asserted twice (additive, then idempotent), and a readback
#      that lost the bits has to be reported as a failure rather than as a vote.
#   2. QcomClk.o carries no static constructor. The module is reached from probe threads that run
#      before IOKit registers anything, so a __mod_init_func slot would be a boot-order bug. Both
#      spellings are gated: the local __GLOBAL__sub_I_* symbol and the section size.
#   3. The header compiles as plain C (KonaClkTable.h is a macro table; QcomClk.h is extern "C"),
#      which is what lets a `.c` unit in this tree include them.
#   4. QcomClk.cpp compiles against the REAL XNU kernel headers with -DKERNEL, 0 warnings and 0
#      errors, using the flags XNU's own build recorded (compile_commands.json). That is what keeps
#      the kernel half honest without a kernel build: the host suite can only exercise the injected
#      window. SKIPs when no build record exists, like package/core/Common/mmio's suite.
#
# Everything is -Wall -Wextra -Werror, and the link carries -Wl,-adhoc_codesign: an unsigned arm64
# binary on this host is killed at exec instead of failing a check, which would look like a hang.
#
# The script exits non-zero as soon as anything fails and prints the check count the suite
# reported, so the banner never drifts from what actually ran.
set -eu

HERE=$(cd "$(dirname "$0")" && pwd -P)
CLKDIR=$(cd "$HERE/.." && pwd -P)
QCOM=$(cd "$CLKDIR/.." && pwd -P)
PACKAGE=$(cd "$QCOM/../.." && pwd -P)
COMMON=$(cd "$PACKAGE/core/Common" && pwd -P)
MMIO="$COMMON/mmio"
DAGUPKG=$(cd "$COMMON/../../.." && pwd -P)   # UniXNU-dagu
CXX=${CXX:-clang++}
CC=${CC:-clang}
OUT=${TMPDIR:-/tmp}/dagu-qcom-clk-host-tests.$$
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
# package/core/Common carries types.h; package/soc/Qcom is what makes "clk/QcomClk.h" resolve the
# same way a driver writes it; package itself is the layer root.
INCLUDES="-I$COMMON -I$QCOM -I$PACKAGE"

echo "== qcom/clk: the table and the three GCC sequences (host, fake device)"
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG $COMMON_FLAGS -std=c++20 $CODESIGN_FLAG $INCLUDES \
    -fsanitize=address,undefined -fno-omit-frame-pointer \
    "$HERE/clk_test.cpp" \
    "$CLKDIR/QcomClk.cpp" \
    "$MMIO/DaguMmio.cpp" \
    -o "$OUT/clk-test"

if ! "$OUT/clk-test" > "$OUT/suite.log" 2>&1; then
    cat "$OUT/suite.log"
    echo "soc/Qcom/clk: $OUT/clk-test FAILED" >&2
    exit 1
fi
cat "$OUT/suite.log"

CHECKS=$(grep -o '[0-9][0-9]* checks' "$OUT/suite.log" | tail -n 1 | cut -d' ' -f1)
if [ -z "$CHECKS" ]; then
    echo "soc/Qcom/clk: clk_test printed no check count" >&2
    exit 1
fi

echo "== qcom/clk: the table header is plain C and QcomClk.h is a C ABI"
cat > "$OUT/c_probe.c" <<'PROBE'
#include "clk/KonaClkTable.h"
#include "clk/QcomClk.h"

int main(void)
{
    DaguMmioWindow win = DAGU_MMIO_WINDOW_INIT;
    QcomRegIo io;
    BOOL high = FALSE;

    /* The table is macros and one inline: a .c unit can read it with no link dependency. */
    if (QCOM_GCC_APCS_CLOCK_BRANCH_ENA_VOTE != 0x52008u) return 1;
    if (qcomGccAbs(QCOM_GCC_GDSCR_PCIE_0) != 0x0016B004ull) return 2;
    if (kQcomClkPcie0Branches[0].offset != QCOM_GCC_PCIE_0_SLV_AXI_CBCR) return 3;
    if (kQcomGdscRows[0].absolute != 0x0016B004ull) return 4;
    if (qcomClkBranchRunning(0u, FALSE) != TRUE) return 5;
    if (QCOM_CBCR_CLK_OFF != 0x80000000u) return 6;

    /* The sequence surface is declared extern "C": these take the address, so a C++-mangled
     * declaration would not link (and a missing one would not compile). */
    io.ctx = &win;
    io.rd32 = 0;
    io.wr32 = 0;
    io.udelay = 0;
    if (qcomGccVoteSet(QCOM_GCC_APCS_CLOCK_BRANCH_ENA_VOTE, QCOM_GCC_VOTE_PCIE0_ALL, 0) != FALSE) return 7;
    if (qcomClkEnableBranch(&win, QCOM_GCC_PCIE_0_SLV_AXI_CBCR, FALSE, 4u, 0) != FALSE) return 8;
    if (qcomGdscSet(&win, QCOM_GCC_GDSCR_PCIE_0, TRUE, 4u, 0) != FALSE) return 9;
    if (qcomGccWindow() != NULL) return 10;   /* no mapper in a host C probe */
    (void)high;
    return 0;
}
PROBE
# Link the C probe against the C++ objects in two steps: the probe itself must be compiled by the C
# compiler (that is the check), but the objects it calls are C++ TUs.
# shellcheck disable=SC2086
$CC $SYSROOT_FLAG -Wall -Wextra -Werror -std=c11 $INCLUDES -c "$OUT/c_probe.c" -o "$OUT/c_probe.o"
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG $PLAIN_FLAGS -std=c++20 $INCLUDES -c "$CLKDIR/QcomClk.cpp" -o "$OUT/qcomclk-c11.o"
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG $PLAIN_FLAGS -std=c++20 -I"$COMMON" -I"$MMIO" -c "$MMIO/DaguMmio.cpp" -o "$OUT/daummio-c11.o"
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG -Wl,-adhoc_codesign "$OUT/c_probe.o" "$OUT/qcomclk-c11.o" "$OUT/daummio-c11.o" \
    -o "$OUT/c-probe"
"$OUT/c-probe"
echo "   C probe: PASS"

echo "== qcom/clk: QcomClk.o carries no static constructor"
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG $PLAIN_FLAGS -std=c++20 $INCLUDES -c "$CLKDIR/QcomClk.cpp" -o "$OUT/QcomClk.o"

TOOLCHAIN_PREFIX=""
if command -v xcrun >/dev/null 2>&1; then
    TOOLCHAIN_PREFIX="xcrun "
fi
# `nm -a`, not `nm -g`: a static initializer is a *local* symbol, so a global-only listing would
# never see the very thing this gate is about.
# shellcheck disable=SC2086
if ${TOOLCHAIN_PREFIX}nm -a "$OUT/QcomClk.o" | grep -q '__GLOBAL__sub_I'; then
    echo "soc/Qcom/clk: QcomClk.o defines __GLOBAL__sub_I_* (static constructor); it must not" >&2
    exit 1
fi
if command -v xcrun >/dev/null 2>&1; then
    # The section table is the only reliable statement about __DATA,__mod_init_func: sizes matter,
    # not names, because one slot is one 8-byte function pointer.
    if xcrun otool -l "$OUT/QcomClk.o" | grep -A4 '__mod_init_func' |
            grep -Eq 'size 0x0*[1-9a-fA-F]'; then
        echo "soc/Qcom/clk: QcomClk.o has a __DATA,__mod_init_func slot; it must not" >&2
        exit 1
    fi
fi
# Every entry point must be an extern "C" symbol: the C probe and the C++ drivers link by these
# exact names, with no C++ mangling in between.
for sym in _qcomGccVoteSet _qcomGccVoteSetIo _qcomGccWindow _qcomClkEnableBranch \
           _qcomClkEnableBranchIo _qcomClkBranchRunning _qcomGdscSet _qcomGdscSetIo; do
    # shellcheck disable=SC2086
    if ! ${TOOLCHAIN_PREFIX}nm -g "$OUT/QcomClk.o" | grep -q " $sym\$"; then
        echo "soc/Qcom/clk: QcomClk.o does not export $sym (extern \"C\" ABI broken)" >&2
        exit 1
    fi
done
echo "   ctor gate: PASS (no __GLOBAL__sub_I_*, no __mod_init_func slot; C ABI intact)"

echo "== qcom/clk: QcomClk.cpp against the real XNU kernel headers (-DKERNEL, -fsyntax-only)"
KERNEL_RESULT="SKIP (no XNU build record under $DAGUPKG/out)"
CC_JSON=$(find "$DAGUPKG/out" -maxdepth 12 -name compile_commands.json 2>/dev/null |
              head -n 1 || true)
if [ -n "$CC_JSON" ] && command -v python3 >/dev/null 2>&1; then
    META_DIR=$(find "$(dirname "$CC_JSON")" -name meta_features.h -maxdepth 4 2>/dev/null |
                   head -n 1 || true)
    if [ -n "$META_DIR" ]; then
        META_DIR=$(dirname "$META_DIR")
    fi
    if python3 - "$CC_JSON" "$CLKDIR/QcomClk.cpp" "$COMMON" "$MMIO" "$PACKAGE" "$META_DIR" "$CXX" \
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
                echo "soc/Qcom/clk: kernel syntax check not clean (warnings=$WARNINGS errors=$ERRORS)" >&2
                exit 1
            fi
            KERNEL_RESULT="PASS (0 warnings, 0 errors; flags from $CC_JSON)"
        else
            cat "$OUT/kernel.log"
            echo "soc/Qcom/clk: QcomClk.cpp does not compile against the XNU kernel headers" >&2
            exit 1
        fi
    else
        KERNEL_RESULT="SKIP (no kernel C++ TU found in $CC_JSON)"
    fi
elif [ -n "$CC_JSON" ]; then
    KERNEL_RESULT="SKIP (python3 not available to read $CC_JSON)"
fi
echo "   kernel headers: $KERNEL_RESULT"

echo "== qcom/clk: all host test suites PASS ($CHECKS checks)"

#!/bin/sh
# Host unit tests for package/soc/Qcom/spmi -- the one shared SPMI PMIC arbiter v5 for this board.
#
# Four device-free steps, all -Wall -Wextra -Werror, because a warning here is a warning in the
# kernel build and an out-of-bounds index is a wrong PMIC register:
#
#   1. DaguSpmiV5.h compiles as plain C11. The header is included from kernel C++ and from the
#      board's C units alike, so a C++-only construct (a reference, a default member initialiser,
#      an unguarded `extern "C"`) has to fail here rather than in a build.
#
#   2. tests/spmi_test.cpp, linked against the REAL DaguSpmiV5.cpp, over a fake register file that
#      answers the four windows this board's device tree declares. Built with ASan+UBSan. It pins
#      the constants (including the 0x26000 "cnfg" size every private copy had drifted from), the
#      transaction lock (balanced, and held across the whole transaction rather than one register
#      access), ReadBytes 1..8 bytes in one transfer plus the chunked path, ReadStable's
#      two-equal-reads rule and its UNSTABLE refusal, the unchanged R6 write gate, and the shared
#      singleton's accessors.
#
#   3. The same DaguSpmiV5.cpp compiled to a real object and scanned for a static constructor
#      (__mod_init_func / __GLOBAL__sub_I_*), like DaguRpmh.o and DaguMmio.o. The bus is brought up
#      from drivers/Usb's earliest probe thread and from drivers that run before any IOKit class
#      exists, so a C++ static initialiser there is a boot-order bug, not a style issue. The C
#      symbol names are checked at the same time: this object is what every PMIC consumer in the
#      tree links against, and a mangled name would make them all fail to link at kernel build
#      time instead of here.
#
#   4. DaguSpmiV5.cpp against the real XNU kernel headers (-DKERNEL, -fsyntax-only), using the
#      flags XNU recorded for one of its own IOKit C++ translation units. That is what checks the
#      kernel half -- IODelay, OSSynchronizeIO, ADDR_TO_PTR/PTR_TO_ADDR and the DaguMmioWindow
#      surface -- instead of a hand-copied approximation of them.
#
# The script exits non-zero as soon as anything fails and prints the check count the suite
# reported, so the banner can never drift from what actually ran.
set -eu

HERE=$(cd "$(dirname "$0")" && pwd -P)
SPMI=$(cd "$HERE/.." && pwd -P)
PKG=$(cd "$SPMI/../../.." && pwd -P)          # package/
DEVICE=$(cd "$PKG/.." && pwd -P)           # UniXNU-dagu/
DAGUPKG="$DEVICE"                        # repository root
COMMON="$PKG/core/Common"
MMIO="$COMMON/mmio"
CXX=${CXX:-clang++}
CC=${CC:-clang}
OUT=${TMPDIR:-/tmp}/dagu-spmi-host-tests.$$
rm -rf "$OUT"
mkdir -p "$OUT"
trap 'rm -rf "$OUT"' EXIT INT TERM

# Same toolchain the build chain uses; fall back to the default SDK on non-macOS hosts.
CODESIGN_FLAG=""
SYSROOT_FLAG=""
if command -v xcrun >/dev/null 2>&1; then
    SDKROOT=$(xcrun --show-sdk-path)
    SYSROOT_FLAG="-isysroot $SDKROOT"
    # An ASan-instrumented arm64 binary needs an ad-hoc signature to be executable on this host.
    CODESIGN_FLAG="-Wl,-adhoc_codesign"
fi

COMMON_FLAGS="-Wall -Wextra -Werror -fsanitize=address,undefined -fno-omit-frame-pointer -O1"
# The kernel build of this unit passes -Wno-unused-parameter (the arbiter callbacks have fixed
# signatures: every one takes the opaque context even when it does not use it). Mirror it so the
# check exercises the same warning set the real build does.
KERNEL_WARN="-Wno-unused-parameter"
INCLUDES="-I$COMMON -I$MMIO -I$SPMI"

echo "== spmi: build the host object (no -DKERNEL: the pure half only)"
# The unit under test is the real package/soc/Qcom/spmi/DaguSpmiV5.cpp, built WITHOUT -DKERNEL so the
# IOKit half is out and the suite injects its own register file through DaguSpmiV5Bus: if the pure
# half ever grew a kernel-only dependency, this link fails.
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG $COMMON_FLAGS -std=gnu++2b $KERNEL_WARN $INCLUDES -c \
    "$SPMI/DaguSpmiV5.cpp" -o "$OUT/DaguSpmiV5.o"

echo "== spmi: DaguSpmiV5.h compiles as C11 and links against the C ABI"
# The header is included from kernel C++ and from this board's C units alike, so a C++-only
# construct (a reference, a default member initialiser, an unguarded `extern "C"`) has to fail
# here rather than in a build; and the shared-bus accessors have to be callable, which is only
# true when the object really exports them with C linkage.
cat > "$OUT/c11_probe.c" <<'PROBE'
#include "DaguSpmiV5.h"

int main(void)
{
    DaguSpmiV5Bus bus;
    UINT8 bytes[8];

    daguSpmiV5BusReset(&bus);
    if (bus.lock != NULL || bus.unlock != NULL) {
        return 1;
    }
    if (daguSpmiV5Cmd(DAGU_SPMI_V5_OP_EXT_READL, 0x06U, 1U) != 0x08000060U) {
        return 2;
    }
    /* The multi-byte and stable entry points have to be callable from C, which is only true when
     * the header is C and not just C-compatible-looking. */
    (void)daguSpmiV5ReadBytes(&bus, 0U, 0x00U, bytes, 4U);
    (void)daguSpmiV5ReadStable(&bus, 0U, 0x00U, bytes, 1U, 0U);
    (void)daguSpmiV5SharedBus();
    (void)daguSpmiV5SharedReady();
    return (daguSpmiV5Ppid(2U, 0x1000U) == 0x210U) ? 0 : 3;
}
PROBE
# shellcheck disable=SC2086
# The object it links against is sanitizer-instrumented, so the C link has to pull the runtimes in
# too; that is the same instrumented object the suite uses, which is the point (one build, no
# second copy of the unit under test with different flags).
$CC $SYSROOT_FLAG -Wall -Wextra -Werror -std=c11 -fsanitize=address,undefined $INCLUDES \
    "$OUT/c11_probe.c" "$OUT/DaguSpmiV5.o" $CODESIGN_FLAG -o "$OUT/c11-probe"
"$OUT/c11-probe"
echo "   C11: PASS (header compiles as C11, shared bus links)"

echo "== spmi: shared bus, lock balance, ReadBytes 1..8B/chunked, ReadStable, R6 write gate"
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG $COMMON_FLAGS -std=gnu++2b $KERNEL_WARN $INCLUDES \
    "$HERE/spmi_test.cpp" "$OUT/DaguSpmiV5.o" $CODESIGN_FLAG -o "$OUT/spmi-test"

if ! "$OUT/spmi-test" > "$OUT/suite.log" 2>&1; then
    cat "$OUT/suite.log"
    echo "spmi: $OUT/spmi-test FAILED" >&2
    exit 1
fi
cat "$OUT/suite.log"

CHECKS=$(grep -o '[0-9][0-9]* checks' "$OUT/suite.log" | tail -n 1 | cut -d' ' -f1)
if [ -z "$CHECKS" ]; then
    echo "spmi: spmi_test printed no check count" >&2
    exit 1
fi

echo "== spmi: DaguSpmiV5.o carries no static constructor and exports the C ABI"
# A module called from drivers/Usb's earliest probe thread must not need a static initialiser, and
# every PMIC consumer links these exact C names.
# A SEPARATE, uninstrumented object: an ASan build puts its own module_ctor in
# __DATA,__mod_init_func, which would make this gate fail for the sanitizer's reason instead of for
# the file's. The gate is about what the kernel links, so it is compiled the way the kernel compiles
# it: no sanitizers, no exceptions, no RTTI.
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG -Wall -Wextra -Werror -O2 -std=gnu++2b $KERNEL_WARN \
    -fno-exceptions -fno-rtti $INCLUDES \
    -c "$SPMI/DaguSpmiV5.cpp" -o "$OUT/DaguSpmiV5-gate.o"

if command -v nm >/dev/null 2>&1; then
    if nm -a "$OUT/DaguSpmiV5-gate.o" | grep -q '__GLOBAL__sub_I'; then
        echo "spmi: DaguSpmiV5.o defines __GLOBAL__sub_I_* (static constructor); it must not" >&2
        exit 1
    fi
    if command -v xcrun >/dev/null 2>&1; then
        # The section table is the only reliable statement about __DATA,__mod_init_func: sizes
        # matter, not names, because one slot is one 8-byte function pointer.
        if xcrun otool -l "$OUT/DaguSpmiV5-gate.o" | grep -A4 '__mod_init_func' |
                grep -Eq 'size 0x0*[1-9a-fA-F]'; then
            echo "spmi: DaguSpmiV5.o has a __DATA,__mod_init_func slot; it must not" >&2
            exit 1
        fi
    fi
    for SYMBOL in _daguSpmiV5SharedBus _daguSpmiV5SharedReady _daguSpmiV5SharedVersion \
                  _daguSpmiV5SharedApidCount _daguSpmiV5SharedFindApid; do
        if ! nm -g "$OUT/DaguSpmiV5-gate.o" 2>/dev/null | grep -q " $SYMBOL\$"; then
            echo "spmi: DaguSpmiV5.o does not define $SYMBOL (extern \"C\" ABI broken)" >&2
            exit 1
        fi
    done
    echo "   ctor gate: PASS (no __GLOBAL__sub_I_*, no __mod_init_func slot; C ABI intact)"
else
    echo "spmi: nm not found; cannot scan the object for static constructors" >&2
    exit 1
fi

echo "== spmi: DaguSpmiV5.cpp against the real XNU kernel headers (-DKERNEL, -fsyntax-only)"
# The kernel half is only checked by a compiler that has the kernel's own headers. We reuse the
# exact flags XNU recorded for one of its IOKit C++ TUs, so the check tracks the kernel's real
# -std / -fapple-kext / -nostdlibinc / -D set. The only flags added are our include dirs, the
# meta_features.h directory the record expects, and -Wno-incompatible-sysroot (a driver warning
# about the macOS sysroot being passed to an iOS -target, not a statement about this file).
KERNEL_RESULT="SKIP (no XNU build record under $DAGUPKG/out)"
CC_JSON=$(find "$DEVICE/out" -maxdepth 12 -name compile_commands.json 2>/dev/null |
              head -n 1 || true)
if [ -n "$CC_JSON" ] && command -v python3 >/dev/null 2>&1; then
    XNU_OBJ=$(dirname "$CC_JSON")
    META_DIR=$(find "$XNU_OBJ" -name meta_features.h -maxdepth 4 2>/dev/null | head -n 1 || true)
    if [ -n "$META_DIR" ]; then
        META_DIR=$(dirname "$META_DIR")
    fi
    if python3 - "$CC_JSON" "$SPMI/DaguSpmiV5.cpp" "$COMMON" "$MMIO" "$SPMI" "$META_DIR" "$CXX" \
            "$OUT/kernel-syntax-check.sh" <<'FLAGS'
import json
import shlex
import sys

cc_json, src, common_dir, mmio_dir, spmi_dir, meta_dir, cxx, out_script = sys.argv[1:9]
records = json.load(open(cc_json))

command = None
for entry in records:
    cmd = entry.get("command") or " ".join(entry.get("arguments") or [])
    if not cmd or not entry.get("file", "").endswith(".cpp"):
        continue
    # A kernel C++ TU: -nostdlibinc and -D KERNEL are what make it one.
    if "-nostdlibinc" not in cmd or " -D KERNEL" not in cmd:
        continue
    command = cmd
    break

if command is None:
    sys.exit(3)

# The one define whose value contains spaces is split by shlex; it is unused by this file and
# re-spelling it as a plain integer keeps the tokeniser honest.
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

argv += ["-Wno-incompatible-sysroot", "-Wno-unused-parameter",
         "-I", common_dir, "-I", mmio_dir, "-I", spmi_dir]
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
                echo "spmi: kernel syntax check not clean (warnings=$WARNINGS errors=$ERRORS)" >&2
                exit 1
            fi
            KERNEL_RESULT="PASS (0 warnings, 0 errors; flags from $CC_JSON)"
        else
            cat "$OUT/kernel.log"
            echo "spmi: DaguSpmiV5.cpp does not compile against the XNU kernel headers" >&2
            exit 1
        fi
    else
        KERNEL_RESULT="SKIP (no kernel C++ TU found in $CC_JSON)"
    fi
elif [ -n "$CC_JSON" ]; then
    KERNEL_RESULT="SKIP (python3 not available to read $CC_JSON)"
fi
echo "   kernel headers: $KERNEL_RESULT"

echo "== spmi: all host tests PASS ($CHECKS checks)"

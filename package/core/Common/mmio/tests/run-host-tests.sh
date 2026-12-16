#!/bin/sh
# Host unit tests for package/core/Common/mmio: DaguMmio.h (the typed 32/64-bit register accessors,
# the one-byte TAS lock, the bounds/alignment guards and the bounded poll) and DaguMmio.cpp (the
# three-state idempotent window map).
#
# Four gates, in the order a mistake should be caught:
#
#   1. the header compiles as plain C11 -- it is included from `.c` units and from the kernel
#      C++, so a C++-only construct (reinterpret_cast, nullptr in a C path) would only show up
#      after the kernel build started;
#   2. tests/mmio_test.cpp linked against the real DaguMmio.cpp, over a fake register file, with
#      -fsanitize=address,undefined: every accessor, every guard, every lock transition and the
#      whole mapOnce state machine;
#   3. DaguMmio.o carries no static constructor -- the module is used from probe threads that run
#      before any IOKit class is registered, so a __mod_init_func slot would be a boot-order bug.
#      Both spellings are gated: the local __GLOBAL__sub_I_* symbol and the section size (one
#      8-byte function pointer per initializer);
#   4. the same .cpp compiles against the REAL XNU kernel headers with -DKERNEL, 0 warnings and
#      0 errors. This is what keeps the IOKit half (IOMemoryDescriptor::withPhysicalAddress +
#      createMappingInTask(kernel_task, ...), the kIOMap* cache options) honest without booting
#      the device: the host suite can only ever exercise the injected-mapper path. The gate uses
#      the flags XNU's own build recorded in compile_commands.json, so it cannot drift from the
#      kernel's real -std / -fapple-kext / -nostdlibinc / include set. When no such build record
#      exists (fresh checkout, never built), the gate reports SKIP instead of failing.
#
# Everything host-side is built with -Wall -Wextra -Werror, and the link carries
# -Wl,-adhoc_codesign: an unsigned arm64 binary on this host is killed at exec (STAT=U) instead
# of failing a check, which would look like a hang.
#
# The script exits non-zero as soon as anything fails and prints the check count the suite
# reported, so the banner never drifts from what actually ran.
set -eu

HERE=$(cd "$(dirname "$0")" && pwd -P)
MMIO=$(cd "$HERE/.." && pwd -P)
COMMON=$(cd "$MMIO/.." && pwd -P)
DAGUPKG=$(cd "$COMMON/../../.." && pwd -P)   # UniXNU-dagu
CXX=${CXX:-clang++}
CC=${CC:-clang}
OUT=${TMPDIR:-/tmp}/dagu-mmio-host-tests.$$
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

COMMON_FLAGS="-Wall -Wextra -Werror -fno-exceptions -fno-rtti -O1"
INCLUDES="-I$COMMON -I$MMIO"

echo "== mmio: DaguMmio.h compiles as C11 (the same header the kernel C++ includes)"
cat > "$OUT/c11_probe.c" <<'PROBE'
#include "DaguMmio.h"

int main(void)
{
    UINT32 regs[8];
    DaguMmioWindow win = DAGU_MMIO_WINDOW_INIT;
    DaguMmioLock lock = DAGU_MMIO_LOCK_INIT;
    UINT32 i;

    for (i = 0u; i < 8u; ++i) regs[i] = 0u;

    /* The lock is a .bss byte: acquire, observe, release. */
    daguMmioLockAcquire(&lock);
    if (daguMmioLockHeld(&lock) == FALSE) return 1;
    daguMmioLockRelease(&lock);
    if (daguMmioLockHeld(&lock) != FALSE) return 2;

    /* Every accessor is inline, so this links with no DaguMmio.o at all -- which is the point:
     * a `.c` unit and the kernel C++ use the identical code. */
    win.phys = 0x1000u;
    win.bytes = (UINT32)sizeof(regs);
    win.va = (volatile UINT8 *)regs;

    daguMmioWr32(&win, 0u, 0x12345678u);
    if (daguMmioRd32(&win, 0u) != 0x12345678u) return 3;

    /* 8 bytes at offset 4 of an 8-word window is unaligned: rejected. */
    if (daguMmioAccessOk(&win, 4u, 8u) != FALSE) return 4;

    daguMmioBarrierFull();
    daguMmioBarrierWrite();
    if (daguMmioPoll32(&win, 0u, 0xFFu, 0x78u, 4u, 0u, NULL, NULL) != TRUE) return 5;

    /* DAGU_MMIO_CACHE_INHIBIT must be 0: a window that never set flags is a device window. */
    return (win.flags == DAGU_MMIO_CACHE_INHIBIT) ? 0 : 6;
}
PROBE
# shellcheck disable=SC2086
$CC $SYSROOT_FLAG -Wall -Wextra -Werror -std=c11 $INCLUDES \
    "$OUT/c11_probe.c" -o "$OUT/c11-probe"
"$OUT/c11-probe"
echo "   c11 probe: PASS"

echo "== mmio: lock, accessors, guards, RMW, poll, mapOnce ($COMMON/mmio/tests/mmio_test.cpp)"
# The unit under test is the real package/core/Common/mmio/DaguMmio.cpp, built WITHOUT -DKERNEL so the
# IOKit half is out and the suite injects its mapper / binds fake registers. If the mapping code
# ever grew a kernel-only dependency (an IOKit header, kernel_task), this link fails.
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG $COMMON_FLAGS -std=c++20 $CODESIGN_FLAG $INCLUDES \
    -fsanitize=address,undefined -fno-omit-frame-pointer \
    "$HERE/mmio_test.cpp" \
    "$MMIO/DaguMmio.cpp" \
    -o "$OUT/mmio-test"

if ! "$OUT/mmio-test" > "$OUT/suite.log" 2>&1; then
    cat "$OUT/suite.log"
    echo "mmio: $OUT/mmio-test FAILED" >&2
    exit 1
fi
cat "$OUT/suite.log"

CHECKS=$(grep -o '[0-9][0-9]* checks' "$OUT/suite.log" | tail -n 1 | cut -d' ' -f1)
if [ -z "$CHECKS" ]; then
    echo "mmio: mmio_test printed no check count" >&2
    exit 1
fi

echo "== mmio: DaguMmio.o carries no static constructor, and exports the C ABI"
# Built exactly as the kernel would see it (minus -DKERNEL: the ctor question is about the object
# the kernel links, and the host/bind half is dead code there -- but the initialiser slot, if any,
# would come from the file scope and be identical either way).
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG -Wall -Wextra -Werror -O1 -std=c++20 -fno-exceptions -fno-rtti $INCLUDES \
    -c "$MMIO/DaguMmio.cpp" -o "$OUT/DaguMmio.o"

# `nm -a`, not `nm -g`: a static initializer is a *local* symbol, so a global-only listing would
# never see the very thing this gate is about.
TOOLCHAIN_PREFIX=""
if command -v xcrun >/dev/null 2>&1; then
    TOOLCHAIN_PREFIX="xcrun "
fi
# shellcheck disable=SC2086
if ${TOOLCHAIN_PREFIX}nm -a "$OUT/DaguMmio.o" | grep -q '__GLOBAL__sub_I'; then
    echo "mmio: DaguMmio.o defines __GLOBAL__sub_I_* (static constructor); it must not" >&2
    exit 1
fi
if command -v xcrun >/dev/null 2>&1; then
    # The section table is the only reliable statement about __DATA,__mod_init_func: sizes matter,
    # not names, because one slot is one 8-byte function pointer (otool prints addr BEFORE size).
    if xcrun otool -l "$OUT/DaguMmio.o" | grep -A4 '__mod_init_func' |
            grep -Eq 'size 0x0*[1-9a-fA-F]'; then
        echo "mmio: DaguMmio.o has a __DATA,__mod_init_func slot; it must not" >&2
        exit 1
    fi
fi
# The four mapping entry points must be extern "C" symbols: a C consumer (and the host test's
# header probe) links them by these exact names, with no C++ mangling in between.
for sym in _daguMmioMapOnce _daguMmioUnmap _daguMmioSetMapper _daguMmioBindHostWindow; do
    # shellcheck disable=SC2086
    if ! ${TOOLCHAIN_PREFIX}nm -gU "$OUT/DaguMmio.o" | grep -q " $sym\$"; then
        echo "mmio: DaguMmio.o does not export $sym (extern \"C\" ABI broken)" >&2
        exit 1
    fi
done
echo "   ctor gate: PASS (no __GLOBAL__sub_I_*, no __mod_init_func slot; C ABI intact)"

echo "== mmio: DaguMmio.cpp against the real XNU kernel headers (-DKERNEL, -fsyntax-only)"
# The IOKit half -- IOMemoryDescriptor::withPhysicalAddress, createMappingInTask(kernel_task, ...),
# the kIOMap* cache options and their types -- is only checked by a compiler that has the kernel's
# own headers. We reuse the exact flags XNU recorded for one of its IOKit C++ TUs, so the check
# tracks the kernel's real -std / -fapple-kext / -nostdlibinc / -D set instead of a hand-copied
# approximation. The only flags added are our two include dirs, the meta_features.h directory the
# record expects, and -Wno-incompatible-sysroot (a driver warning about the macOS sysroot being
# passed to an iOS -target, not a statement about this file).
KERNEL_RESULT="SKIP (no XNU build record under $DAGUPKG/out)"
CC_JSON=$(find "$DAGUPKG/out" -maxdepth 12 -name compile_commands.json 2>/dev/null |
              head -n 1 || true)
if [ -n "$CC_JSON" ] && command -v python3 >/dev/null 2>&1; then
    XNU_OBJ=$(dirname "$CC_JSON")
    META_DIR=$(find "$XNU_OBJ" -name meta_features.h -maxdepth 4 2>/dev/null | head -n 1 || true)
    if [ -n "$META_DIR" ]; then
        META_DIR=$(dirname "$META_DIR")
    fi
    if python3 - "$CC_JSON" "$MMIO/DaguMmio.cpp" "$COMMON" "$MMIO" "$META_DIR" "$CXX" \
            "$OUT/kernel-syntax-check.sh" <<'FLAGS'
import json
import shlex
import sys

cc_json, src, common_dir, mmio_dir, meta_dir, cxx, out_script = sys.argv[1:8]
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

argv += ["-Wno-incompatible-sysroot", "-I", common_dir, "-I", mmio_dir]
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
                echo "mmio: kernel syntax check not clean (warnings=$WARNINGS errors=$ERRORS)" >&2
                exit 1
            fi
            KERNEL_RESULT="PASS (0 warnings, 0 errors; flags from $CC_JSON)"
        else
            cat "$OUT/kernel.log"
            echo "mmio: DaguMmio.cpp does not compile against the XNU kernel headers" >&2
            exit 1
        fi
    else
        KERNEL_RESULT="SKIP (no kernel C++ TU found in $CC_JSON)"
    fi
elif [ -n "$CC_JSON" ]; then
    KERNEL_RESULT="SKIP (python3 not available to read $CC_JSON)"
fi
echo "   kernel headers: $KERNEL_RESULT"

echo "== mmio: all host test suites PASS ($CHECKS checks)"
echo "   static constructors: 0 (nm/otool gate)"
echo "   kernel headers:      $KERNEL_RESULT"

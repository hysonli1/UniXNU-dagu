#!/bin/sh
# Host unit tests for package/core/Common/fs: the read-only FAT16/FAT32 reader (DaguFatFs) and the
# thin firmware reader on top of it (DaguFirmware). Pure C11, no IOKit, no device, no globals
# in the units under test.
#
# Four gates, in the order a mistake should be caught:
#
#   1. both headers compile as plain C11 -- DaguFatFs.h is included from `.c` units and
#      DaguFirmware.h is header-only `static inline`, so a C++-only construct would only show
#      up after the kernel build started;
#   2. tests/fs_test.cpp linked against the real DaguFatFs.c over two synthetic in-memory
#      volumes (FAT32 with 4096-byte sectors and a cluster-chain root, FAT16 with 512-byte
#      sectors and a fixed root), with -fsanitize=address,undefined: every mount/lookup/read/
#      list path, the fragmented chains, the failing block device, the out-of-range cluster
#      and the self-referencing directory chain, then both DaguFirmware adapters;
#   3. DaguFatFs.o carries no static constructor -- the unit is used from probe threads that
#      run before any IOKit class is registered, so a __mod_init_func slot would be a
#      boot-order bug -- and it exports the C ABI names the callers link by;
#   4. the unit compiles in the kernel's dialect (-ffreestanding -nostdlibinc, C11) and, when
#      XNU's own build record is present under out/, against the REAL kernel headers with
#      -fsyntax-only and 0 warnings / 0 errors. The record supplies the real -arch /
#      -mkernel / -nostdlibinc / -D set; our include roots go in as -iquote so
#      package/core/Common/types.h wins over the kernel's flat EXPORT_HDRS types.h. No record
#      means the last gate reports SKIP instead of failing.
#
# Everything host-side is built with -Wall -Wextra -Werror, and the link carries
# -Wl,-adhoc_codesign: an unsigned arm64 binary on this host is killed at exec (STAT=U)
# instead of failing a check, which would look like a hang.
#
# The script exits non-zero as soon as anything fails and prints the check count the suite
# reported, so the banner never drifts from what actually ran.
set -eu

HERE=$(cd "$(dirname "$0")" && pwd -P)
FS=$(cd "$HERE/.." && pwd -P)
COMMON=$(cd "$FS/.." && pwd -P)          # package/core/Common (types.h, fs)
DAGUPKG=$(cd "$COMMON/../../.." && pwd -P)  # UniXNU-dagu
CXX=${CXX:-clang++}
CC=${CC:-clang}
OUT=${TMPDIR:-/tmp}/dagu-fs-host-tests.$$
rm -rf "$OUT"
mkdir -p "$OUT"
trap 'rm -rf "$OUT"' EXIT INT TERM

# Same toolchain the build chain uses; fall back to the default SDK on non-macOS hosts.
if command -v xcrun >/dev/null 2>&1; then
    SDKROOT=$(xcrun --show-sdk-path)
    SYSROOT_FLAG="-isysroot $SDKROOT"
    # An ASan-instrumented arm64 binary needs an ad-hoc signature to be executable here.
    CODESIGN_FLAG="-Wl,-adhoc_codesign"
else
    SYSROOT_FLAG=""
    CODESIGN_FLAG=""
fi

CC_FLAGS="-Wall -Wextra -Werror -O1 -std=c11"
CXX_FLAGS="-Wall -Wextra -Werror -O1 -std=c++20 -fno-exceptions -fno-rtti"
INCLUDES="-I$COMMON -I$FS"
SOURCES="$FS/DaguFatFs.c"

echo "== fs: build the unit (C11, -Wall -Wextra -Werror)"
# shellcheck disable=SC2086
$CC $SYSROOT_FLAG $CC_FLAGS $INCLUDES -c "$FS/DaguFatFs.c" -o "$OUT/DaguFatFs.o"

echo "== fs: DaguFatFs.h and DaguFirmware.h compile and link as C11"
cat > "$OUT/c11_probe.c" <<'PROBE'
#include "DaguFatFs.h"
#include "DaguFirmware.h"

/* The header-only firmware adapter must be usable from a `.c` unit with no extra symbol:
 * this probe links against DaguFatFs.o alone, so a non-inline helper in DaguFirmware.h
 * would fail here. */
static UINT8 scratch[64];
static UINT8 blob[4];

int main(void)
{
    DaguFatVolume volume;
    DaguFatFile file;
    DaguFirmwareReader reader;
    DaguFirmwareFatCtx fat;
    DaguFirmwareMemCtx mem;
    DaguFirmwareMemEntry table;
    UINT32 size = 0u;
    UINT32 got = 0u;

    /* Null-object paths: the error codes are pinned without touching memory. */
    if (dagu_fat_mount(0, 0, 0, 0u, 0u) != DaguFatBadArg) return 1;
    if (dagu_fat_find_path(0, "x", 0) != DaguFatBadArg) return 2;
    if (dagu_fat_read_file(0, 0, 0u, 0, 0u) != DaguFatBadArg) return 3;
    if (dagu_fat_list_dir(0, 0, 0, 0) != DaguFatBadArg) return 4;

    table.name = "blob";
    table.data = blob;
    table.size = (UINT32)sizeof(blob);
    daguFirmwareMemInit(&reader, &mem, &table, 1u);
    if (daguFirmwareSize(&reader, "blob", &size) != DAGU_FW_OK) return 5;
    if (size != sizeof(blob)) return 6;
    if (daguFirmwareRead(&reader, "blob", 0u, scratch, sizeof(scratch), &got) != DAGU_FW_OK) {
        return 7;
    }
    if (got != sizeof(blob)) return 8;
    if (daguFirmwareSize(&reader, "not-there", &size) != DAGU_FW_ERR_NOT_FOUND) return 9;
    if (daguFirmwareRead(&reader, "blob", 4u, scratch, 1u, &got) != DAGU_FW_OK) return 10;

    /* Both adapters must be assignable to the same reader without a cast. */
    volume.read_blocks = 0;
    daguFirmwareFatInit(&reader, &fat, &volume, "image");
    if (daguFirmwareSize(&reader, "x", &size) != DAGU_FW_ERR_IO &&
        daguFirmwareSize(&reader, "x", &size) != DAGU_FW_ERR_ARG) {
        return 11;
    }
    file.attr = 0u;
    if ((file.attr & 0x10u) != 0u) return 12;
    return 0;
}
PROBE
# shellcheck disable=SC2086
$CC $SYSROOT_FLAG $CC_FLAGS $INCLUDES "$OUT/c11_probe.c" "$OUT/DaguFatFs.o" \
    $CODESIGN_FLAG -o "$OUT/c11-probe"
"$OUT/c11-probe"
echo "   c11 probe: PASS"

echo "== fs: FAT32, FAT16 and both firmware adapters ($HERE/fs_test.cpp)"
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG $CXX_FLAGS $INCLUDES \
    -fsanitize=address,undefined -fno-omit-frame-pointer \
    "$HERE/fs_test.cpp" "$OUT/DaguFatFs.o" $CODESIGN_FLAG -o "$OUT/fs-test"

if ! "$OUT/fs-test" > "$OUT/suite.log" 2>&1; then
    cat "$OUT/suite.log"
    echo "fs: $OUT/fs-test FAILED" >&2
    exit 1
fi
cat "$OUT/suite.log"

CHECKS=$(grep -o '[0-9][0-9]* checks' "$OUT/suite.log" | tail -n 1 | cut -d' ' -f1)
if [ -z "$CHECKS" ]; then
    echo "fs: fs_test printed no check count" >&2
    exit 1
fi

echo "== fs: DaguFatFs.o carries no static constructor, and exports the C ABI"
TOOLCHAIN_PREFIX=""
if command -v xcrun >/dev/null 2>&1; then
    TOOLCHAIN_PREFIX="xcrun "
fi
# `nm -a`, not `nm -g`: a static initializer is a *local* symbol, so a global-only listing
# would never see the very thing this gate is about.
# shellcheck disable=SC2086
if ${TOOLCHAIN_PREFIX}nm -a "$OUT/DaguFatFs.o" | grep -q '__GLOBAL__sub_I'; then
    echo "fs: DaguFatFs.o defines __GLOBAL__sub_I_* (static constructor); it must not" >&2
    exit 1
fi
if command -v xcrun >/dev/null 2>&1; then
    if xcrun otool -l "$OUT/DaguFatFs.o" | grep -A4 '__mod_init_func' |
            grep -Eq 'size 0x0*[1-9a-fA-F]'; then
        echo "fs: DaguFatFs.o has a __DATA,__mod_init_func slot; it must not" >&2
        exit 1
    fi
fi
for sym in _dagu_fat_mount _dagu_fat_find_path _dagu_fat_read_file _dagu_fat_list_dir; do
    # shellcheck disable=SC2086
    if ! ${TOOLCHAIN_PREFIX}nm -gU "$OUT/DaguFatFs.o" | grep -q " $sym\$"; then
        echo "fs: DaguFatFs.o does not export $sym (extern \"C\" ABI broken)" >&2
        exit 1
    fi
done
echo "   ctor gate: PASS (no __GLOBAL__sub_I_*, no __mod_init_func slot; C ABI intact)"

echo "== fs: the unit compiles in the kernel dialect (-ffreestanding -nostdlibinc, C11)"
# DaguFatFs.c intentionally uses <string.h> (memset/memcpy), which the kernel's own
# EXPORT_HDRS provides; -nostdlibinc removes the host's libc headers, so the gate supplies a
# shim declaring exactly those entry points. Passing this proves nothing else from hosted C
# is needed.
mkdir -p "$OUT/freestanding"
cat > "$OUT/freestanding/string.h" <<'SHIM'
/* Test shim: the libc functions the unit calls. The kernel supplies the real declarations
 * through its EXPORT_HDRS string.h; this file exists only so that -nostdlibinc can be used
 * as a real "no hosted headers" gate. */
#ifndef DAGU_FS_TEST_STRING_H
#define DAGU_FS_TEST_STRING_H
#include <stddef.h>
void *memset(void *dst, int value, size_t count);
void *memcpy(void *dst, const void *src, size_t count);
#endif
SHIM
for src in $SOURCES; do
    # shellcheck disable=SC2086
    if ! $CC $SYSROOT_FLAG $CC_FLAGS -ffreestanding -nostdlibinc \
            -I "$OUT/freestanding" $INCLUDES -fsyntax-only "$src" \
            > "$OUT/freestanding.log" 2>&1; then
        cat "$OUT/freestanding.log"
        echo "fs: $(basename "$src") does not compile freestanding" >&2
        exit 1
    fi
    if grep -q 'warning:' "$OUT/freestanding.log"; then
        cat "$OUT/freestanding.log"
        echo "fs: $(basename "$src") freestanding build is not warning-free" >&2
        exit 1
    fi
done
echo "   kernel dialect: PASS (0 warnings, 0 errors)"

echo "== fs: the unit against the real XNU kernel headers (-fsyntax-only, -DKERNEL)"
KERNEL_RESULT="SKIP (no XNU build record under $DAGUPKG/out)"
CC_JSON=$(find "$DAGUPKG/out" -maxdepth 12 -name compile_commands.json 2>/dev/null |
              head -n 1 || true)
STARTUP_JSON=""
if [ -z "$CC_JSON" ]; then
    STARTUP_JSON=$(find "$DAGUPKG/out" -maxdepth 14 -name startup.o.json 2>/dev/null |
                       head -n 1 || true)
fi
if { [ -n "$CC_JSON" ] || [ -n "$STARTUP_JSON" ]; } && command -v python3 >/dev/null 2>&1; then
    if python3 - "$CC_JSON" "$STARTUP_JSON" "$OUT/kernel-syntax-check.sh" \
            "$COMMON" "$FS" "$CXX" <<'FLAGS'
import json
import os
import shlex
import sys

cc_json, startup_json, out_script, common_dir, fs_dir, cxx = sys.argv[1:7]


def tokens_of(entry):
    if entry.get("arguments"):
        return list(entry["arguments"])
    command = entry.get("command") or ""
    # The one define whose value contains spaces survives only in `command` form; it is
    # unused by this file and re-spelling it keeps the tokeniser honest.
    command = command.replace("CONFIG_NMBCLUSTERS=((1024 * 256) / MCLBYTES)",
                              "CONFIG_NMBCLUSTERS=1024")
    return shlex.split(command)


def is_kernel_c(entry):
    if not entry.get("file", "").endswith(".c"):
        return False
    tokens = tokens_of(entry)
    return "-nostdlibinc" in tokens and "KERNEL" in tokens


def read_records():
    """compile_commands.json is a list; startup.o.json holds one XNU-build record per
    object, so the first well-formed object is read with raw_decode."""
    if cc_json:
        try:
            return json.load(open(cc_json))
        except (OSError, ValueError):
            return []
    if not startup_json:
        return []
    text = open(startup_json).read()
    decoder = json.JSONDecoder()
    records = []
    index = 0
    while index < len(text):
        while index < len(text) and text[index] in " \t\r\n":
            index += 1
        if index >= len(text):
            break
        try:
            object_value, index = decoder.raw_decode(text, index)
        except ValueError:
            break
        if isinstance(object_value, dict):
            records.append(object_value)
    return records


record = None
argv = None
for entry in read_records():
    if is_kernel_c(entry):
        record = entry
        argv = tokens_of(entry)
        break

if record is None or argv is None:
    sys.exit(3)

DROP_WITH_ARG = ("-o", "-c", "-Xclang", "-mlinker-version")
DROP_ALONE = ("--driver-mode=g++", "-Weverything", "-O2", "-momit-leaf-frame-pointer")
DROP_PREFIX = ("-W", "-fsanitize", "-g", "-fmerge-all-constants", "-ftrivial",
               "-fsigned-bitfields", "-fno-c++-static-destructors")

# -iquote first: it is searched before every -I, so package/core/Common/types.h wins over the
# kernel's flat EXPORT_HDRS types.h no matter what the record's own -I list contains.
flags = [cxx, "-iquote", common_dir, "-iquote", fs_dir, "-I", common_dir, "-I", fs_dir]
index = 1
while index < len(argv):
    token = argv[index]
    if token in DROP_WITH_ARG:
        index += 2
        continue
    if token.endswith(".c") or token.endswith(".cpp") or token.endswith(".cpo") or token in DROP_ALONE:
        index += 1
        continue
    if token.startswith(DROP_PREFIX):
        index += 1
        continue
    flags.append(token)
    index += 1
flags += ["-Wno-incompatible-sysroot", "-fsyntax-only"]


def quote(arg):
    return "'" + arg.replace("'", "'\\''") + "'"


workdir = record.get("directory") or os.getcwd()
with open(out_script, "w") as handle:
    handle.write("#!/bin/sh\ncd " + quote(workdir) + " || exit 1\n")
    handle.write("exec " + " ".join(quote(arg) for arg in flags) + " \"$@\"\n")
FLAGS
    then
        if sh "$OUT/kernel-syntax-check.sh" $SOURCES > "$OUT/kernel.log" 2>&1; then
            WARNINGS=$(grep -c 'warning:' "$OUT/kernel.log" || true)
            ERRORS=$(grep -c 'error:' "$OUT/kernel.log" || true)
            if [ "$WARNINGS" != "0" ] || [ "$ERRORS" != "0" ]; then
                cat "$OUT/kernel.log"
                echo "fs: kernel syntax check not clean (warnings=$WARNINGS errors=$ERRORS)" >&2
                exit 1
            fi
            if [ -n "$CC_JSON" ]; then
                KERNEL_RESULT="PASS (0 warnings, 0 errors; flags from $(basename "$CC_JSON"))"
            else
                KERNEL_RESULT="PASS (0 warnings, 0 errors; flags from $(basename "$STARTUP_JSON"))"
            fi
        else
            cat "$OUT/kernel.log"
            echo "fs: the unit does not compile against the XNU kernel headers" >&2
            exit 1
        fi
    else
        KERNEL_RESULT="SKIP (no kernel C record in the build records)"
    fi
elif [ -n "$CC_JSON" ]; then
    KERNEL_RESULT="SKIP (python3 not available to read $CC_JSON)"
fi
echo "   kernel headers: $KERNEL_RESULT"

echo "== fs: all host test suites PASS ($CHECKS checks)"
echo "   static constructors: 0 (nm/otool gate)"
echo "   kernel dialect:      PASS"
echo "   kernel headers:      $KERNEL_RESULT"

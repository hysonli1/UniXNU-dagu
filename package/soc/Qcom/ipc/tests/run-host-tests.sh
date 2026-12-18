#!/bin/sh
# Host unit tests for package/soc/Qcom/ipc: the portable Qualcomm IPC layer (SMEM, SMP2P,
# GLINK over shared memory and the QMP mailbox). No IOKit, no device, no client-protocol
# knowledge: the four units are pure C11 and are compiled here exactly as the kernel build
# will.
#
# Five gates, in the order a mistake should be caught:
#
#   1. the headers compile and link as plain C11 -- they are included from `.c` units as
#      much as from the kernel C++, so a C++-only construct in QcomSmem.h / QcomSmp2p.h /
#      QcomGlink.h / QcomQmp.h / QcomFastRpc.h would only show up after the kernel build
#      started;
#   2. tests/ipc_test.cpp linked against the real QcomSmem.c + QcomSmp2p.c + QcomGlink.c +
#      QcomQmp.c with -fsanitize=address,undefined: the SMEM TOC/partition/item walks,
#      the SMP2P item layout and bit protocol, the GLINK loopback (VERSION, OPEN under a
#      generic channel name, intent exchange, multi-chunk assembly, backpressure, FIFO
#      wrap, corrupt stream) and the QMP probe/handshake/message paths; tests/fastrpc_test.cpp
#      pins the FastRPC wire format byte for byte (40-byte smq_msg golden frames, the
#      12/16/24-byte reply family, the metadata triple block and the packed sc word);
#   3. no object carries a static constructor -- these units are called from probe threads
#      that run before any IOKit class is registered, so a __mod_init_func slot (or a
#      __GLOBAL__sub_I_*) would be a boot-order bug, not a style issue -- and every C ABI
#      symbol the callers link by name is exported;
#   4. each `.c` compiles in the kernel's dialect (-ffreestanding -nostdlibinc, C11). The
#      only stand-in is a `string.h` shim declaring the three libc entry points the units
#      call (the kernel's own EXPORT_HDRS supplies the real one), so the gate proves the
#      units need nothing else from hosted C;
#   5. the same `.c` files compile against the REAL XNU kernel headers with -fsyntax-only,
#      using the flags XNU's own build recorded in compile_commands.json (or startup.o.json
#      when that is the only record), so the check tracks the real -arch / -mkernel /
#      -nostdlibinc / -D set instead of a hand-copied approximation. Our include roots are
#      passed as -iquote -- searched before every -I -- because the kernel's flat
#      EXPORT_HDRS also carries a `types.h` (bsd/sys/types.h) and package/core/Common/types.h
#      must win, exactly as it does in the driver build. When no build record exists the
#      gate reports SKIP instead of failing.
#
# Everything host-side is built with -Wall -Wextra -Werror, and the link carries
# -Wl,-adhoc_codesign: an unsigned arm64 binary on this host is killed at exec (STAT=U)
# instead of failing a check, which would look like a hang.
#
# The script exits non-zero as soon as anything fails and prints the check count the suite
# reported, so the banner never drifts from what actually ran.
set -eu

HERE=$(cd "$(dirname "$0")" && pwd -P)
IPC=$(cd "$HERE/.." && pwd -P)
QCOM=$(cd "$IPC/.." && pwd -P)
COMMON=$(cd "$QCOM/../../core/Common" && pwd -P)   # package/core/Common (types.h)
DAGUPKG=$(cd "$COMMON/../../.." && pwd -P)    # UniXNU-dagu
CXX=${CXX:-clang++}
CC=${CC:-clang}
OUT=${TMPDIR:-/tmp}/dagu-qcom-ipc-host-tests.$$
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
INCLUDES="-I$COMMON -I$IPC"
SOURCES="$IPC/QcomSmem.c $IPC/QcomSmp2p.c $IPC/QcomGlink.c $IPC/QcomQmp.c"
OBJECTS="$OUT/QcomSmem.o $OUT/QcomSmp2p.o $OUT/QcomGlink.o $OUT/QcomQmp.o"

echo "== ipc: build the four units (C11, -Wall -Wextra -Werror)"
for src in $SOURCES; do
    # shellcheck disable=SC2086
    $CC $SYSROOT_FLAG $CC_FLAGS $INCLUDES -c "$src" -o "$OUT/$(basename "$src" .c).o"
done
echo "   4 objects under $OUT"

echo "== ipc: the four headers compile and link as C11"
cat > "$OUT/c11_probe.c" <<'PROBE'
#include "QcomSmem.h"
#include "QcomSmp2p.h"
#include "QcomGlink.h"
#include "QcomQmp.h"
#include "QcomFastRpc.h"

/* Every unit is linked in and every public entry point is referenced by name, so this
 * probe is also the link-time statement that the headers and the objects agree. */
int main(void)
{
    QcomSmem smem;
    QcomSmemPartition partition;
    QcomSmp2p smp2p;
    QcomQmp qmp;
    QcomGlinkFifo no_fifo;
    UINT32 offset = 0u;
    UINT32 size = 0u;
    UINT32 bits = 0u;
    UINT32 value = 0u;
    UINT32 changed = 0u;

    /* Null-object paths: no memory is touched, the error codes are pinned. */
    smem.base = 0;
    smem.size = 0u;
    if (qcom_smem_partition(&smem, QCOM_SMEM_HOST_APPS, 2u, &partition) != QcomSmemNoTable) {
        return 1;
    }
    if (qcom_smem_find(0, 0, 0u, &offset, &size) != QcomSmemNoTable) return 2;
    if (qcom_smem_alloc(0, 0, 0u, 0u) != QcomSmemNoTable) return 3;

    smp2p.out = 0;
    smp2p.in = 0;
    if (qcom_smp2p_check_in(0, 0u, 0u) != QcomSmp2pBadArg) return 4;
    if (qcom_smp2p_add_entry(&smp2p, 0) != QcomSmp2pBadArg) return 5;
    if (qcom_smp2p_find_in(&smp2p, "x") != QcomSmp2pMissing) return 6;
    if (qcom_smp2p_in_bits(&smp2p, "x", 0u, &bits) != QcomSmp2pMissing) return 7;
    if (qcom_smp2p_service(&smp2p, "x", &value, &changed) != 0) return 8;
    if (qcom_smp2p_raise(&smp2p, 0, 0u, 0, 0) != 0) return 9;
    if (qcom_smp2p_clear(&smp2p, 0, 0u, 0, 0) != 0) return 10;
    if (qcom_smp2p_update(&smp2p, 0, 0u, 0u) != 0) return 11;
    if (qcom_smp2p_out_value(&smp2p, 0) != 0u) return 12;
    if (qcom_smp2p_in_value(&smp2p, 0) != 0u) return 13;
    qcom_smp2p_init_out(0, 0, 0u, 0u);

    if (qcom_glink_poll(0) != QcomGlinkArgument) return 14;
    if (qcom_glink_send(0, 0, 0, 0u) != QcomGlinkArgument) return 15;
    if (qcom_glink_channel(0, 0, 0u, 0u, 0, 0, 0, 0u) != 0) return 16;
    if (qcom_glink_rx_avail(0) != 0u || qcom_glink_tx_avail(0) != 0u) return 17;
    no_fifo.head = 0;
    no_fifo.tail = 0;
    no_fifo.data = 0;
    no_fifo.length = 0u;
    qcom_glink_init(0, no_fifo, no_fifo, 0, 0);
    qcom_glink_set_rx(0, 0, 0u);
    qcom_glink_stats(0, 0, 0);

    if (qcom_qmp_probe(0, 0u, 0) != QcomQmpBadDescriptor) return 18;
    qcom_qmp_init(&qmp, 0, 0u, 0, 0);
    if (qcom_qmp_step(&qmp) != QcomQmpBadDescriptor) return 19;
    if (qcom_qmp_send(&qmp, "x") != QcomQmpBusy) return 20;
    qcom_qmp_abandon(&qmp);
    if (qcom_qmp_is_open(&qmp) != 0) return 21;

    /* The constants the callers reason about. */
    if (QCOM_SMP2P_ITEM_BYTES != 20u + 20u * 16u) return 22;
    if (QCOM_GLINK_DESC_BYTES != 16u) return 23;
    if (QCOM_QMP_MESSAGE != 100u) return 24;
    if (QcomGlinkAgain != -1 || QcomSmp2pMissing != -5 || QcomSmemMissing != -7) return 25;

    /* QcomFastRpc.h is C11 too: its error enum, its constants and its static inlines. */
    if (QCOM_FASTRPC_MSG_BYTES != 40u || QCOM_FASTRPC_RSP_V1_BYTES != 12u) return 26;
    if (QCOM_FASTRPC_INTENT_BYTES != 0x64u || QCOM_FASTRPC_INTENT_COUNT != 0x40u) return 27;
    if (QCOM_FASTRPC_SC_INIT_ATTACH_SNS != 0x00010000u) return 28;
    if (QCOM_FASTRPC_SC_REMOTECTL_OPEN != 0x00020100u) return 29;
    if (QcomFastRpcArgument != -1 || QcomFastRpcNoSpace != -2) return 30;
    if (qcom_fastrpc_meta_bytes(3u) != 120u) return 31;
    if (qcom_fastrpc_pa_in_iova_pool(0x80000000ULL, 0x1000ULL) != TRUE) return 32;
    return 0;
}
PROBE
# shellcheck disable=SC2086
$CC $SYSROOT_FLAG $CC_FLAGS $INCLUDES "$OUT/c11_probe.c" $OBJECTS \
    $CODESIGN_FLAG -o "$OUT/c11-probe"
"$OUT/c11-probe"
echo "   c11 probe: PASS"

echo "== ipc: SMEM, SMP2P, GLINK loopback and QMP ($HERE/ipc_test.cpp)"
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG $CXX_FLAGS $INCLUDES \
    -fsanitize=address,undefined -fno-omit-frame-pointer \
    "$HERE/ipc_test.cpp" $OBJECTS $CODESIGN_FLAG -o "$OUT/ipc-test"

if ! "$OUT/ipc-test" > "$OUT/suite.log" 2>&1; then
    cat "$OUT/suite.log"
    echo "ipc: $OUT/ipc-test FAILED" >&2
    exit 1
fi
cat "$OUT/suite.log"

CHECKS=$(grep -o '[0-9][0-9]* checks' "$OUT/suite.log" | tail -n 1 | cut -d' ' -f1)
if [ -z "$CHECKS" ]; then
    echo "ipc: ipc_test printed no check count" >&2
    exit 1
fi

echo "== ipc: FastRPC wire format ($HERE/fastrpc_test.cpp)"
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG $CXX_FLAGS $INCLUDES \
    -fsanitize=address,undefined -fno-omit-frame-pointer \
    "$HERE/fastrpc_test.cpp" $CODESIGN_FLAG -o "$OUT/fastrpc-test"

if ! "$OUT/fastrpc-test" > "$OUT/fastrpc.log" 2>&1; then
    cat "$OUT/fastrpc.log"
    echo "ipc: $OUT/fastrpc-test FAILED" >&2
    exit 1
fi
cat "$OUT/fastrpc.log"

FASTRPC_CHECKS=$(grep -o '[0-9][0-9]* checks' "$OUT/fastrpc.log" | tail -n 1 | cut -d' ' -f1)
if [ -z "$FASTRPC_CHECKS" ]; then
    echo "ipc: fastrpc_test printed no check count" >&2
    exit 1
fi

echo "== ipc: no unit carries a static constructor, and the C ABI is intact"
TOOLCHAIN_PREFIX=""
if command -v xcrun >/dev/null 2>&1; then
    TOOLCHAIN_PREFIX="xcrun "
fi
for obj in $OBJECTS; do
    # `nm -a`, not `nm -g`: a static initializer is a *local* symbol, so a global-only
    # listing would never see the very thing this gate is about.
    # shellcheck disable=SC2086
    if ${TOOLCHAIN_PREFIX}nm -a "$obj" | grep -q '__GLOBAL__sub_I'; then
        echo "ipc: $(basename "$obj") defines __GLOBAL__sub_I_* (static constructor); it must not" >&2
        exit 1
    fi
    if command -v xcrun >/dev/null 2>&1; then
        # The section table is the only reliable statement about __DATA,__mod_init_func:
        # one slot is one 8-byte function pointer (otool prints addr BEFORE size).
        if xcrun otool -l "$obj" | grep -A4 '__mod_init_func' |
                grep -Eq 'size 0x0*[1-9a-fA-F]'; then
            echo "ipc: $(basename "$obj") has a __DATA,__mod_init_func slot; it must not" >&2
            exit 1
        fi
    fi
done
# The exported C names every caller links by: a C consumer resolves exactly these, with no
# C++ mangling in between.
for sym in _qcom_smem_partition _qcom_smem_find _qcom_smem_alloc _qcom_smem_read32 \
           _qcom_smem_write32 _qcom_smp2p_init_out _qcom_smp2p_add_entry \
           _qcom_smp2p_update _qcom_smp2p_out_value _qcom_smp2p_check_in \
           _qcom_smp2p_find_in _qcom_smp2p_in_value _qcom_smp2p_in_bits \
           _qcom_smp2p_service _qcom_smp2p_raise _qcom_smp2p_clear \
           _qcom_glink_desc_fifos _qcom_glink_init _qcom_glink_set_rx \
           _qcom_glink_channel _qcom_glink_poll _qcom_glink_send _qcom_glink_stats \
           _qcom_glink_rx_avail _qcom_glink_tx_avail \
           _qcom_qmp_probe _qcom_qmp_init _qcom_qmp_step _qcom_qmp_send _qcom_qmp_abandon; do
    found=0
    for obj in $OBJECTS; do
        # shellcheck disable=SC2086
        if ${TOOLCHAIN_PREFIX}nm -gU "$obj" 2>/dev/null | grep -q " $sym\$"; then
            found=1
        fi
    done
    if [ "$found" = "0" ]; then
        echo "ipc: no object exports $sym (extern \"C\" ABI broken)" >&2
        exit 1
    fi
done
echo "   ctor gate: PASS (no __GLOBAL__sub_I_*, no __mod_init_func slot; C ABI intact)"

echo "== ipc: the .c units compile in the kernel dialect (-ffreestanding -nostdlibinc, C11)"
# The units intentionally use <string.h> (memset/memcpy/memmove), which the kernel's own
# EXPORT_HDRS provides; -nostdlibinc removes the host's libc headers, so the gate supplies
# a shim declaring exactly those entry points. Passing this proves nothing else from
# hosted C is needed.
mkdir -p "$OUT/freestanding"
cat > "$OUT/freestanding/string.h" <<'SHIM'
/* Test shim: the three libc functions the units call. The kernel supplies the real
 * declarations through its EXPORT_HDRS string.h; this file exists only so that
 * -nostdlibinc can be used as a real "no hosted headers" gate. */
#ifndef DAGU_IPC_TEST_STRING_H
#define DAGU_IPC_TEST_STRING_H
#include <stddef.h>
void *memset(void *dst, int value, size_t count);
void *memcpy(void *dst, const void *src, size_t count);
void *memmove(void *dst, const void *src, size_t count);
#endif
SHIM
for src in $SOURCES; do
    # shellcheck disable=SC2086
    if ! $CC $SYSROOT_FLAG $CC_FLAGS -ffreestanding -nostdlibinc \
            -I "$OUT/freestanding" $INCLUDES -fsyntax-only "$src" \
            > "$OUT/freestanding.log" 2>&1; then
        cat "$OUT/freestanding.log"
        echo "ipc: $(basename "$src") does not compile freestanding" >&2
        exit 1
    fi
    if grep -q 'warning:' "$OUT/freestanding.log"; then
        cat "$OUT/freestanding.log"
        echo "ipc: $(basename "$src") freestanding build is not warning-free" >&2
        exit 1
    fi
done
echo "   kernel dialect: PASS (0 warnings, 0 errors)"

echo "== ipc: the .c units against the real XNU kernel headers (-fsyntax-only, -DKERNEL)"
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
            "$COMMON" "$IPC" "$CXX" <<'FLAGS'
import json
import os
import shlex
import sys

cc_json, startup_json, out_script, common_dir, ipc_dir, cxx = sys.argv[1:7]


def tokens_of(entry):
    if entry.get("arguments"):
        return list(entry["arguments"])
    command = entry.get("command") or ""
    # The one define whose value contains spaces survives only in `command` form; it is
    # unused by these files and re-spelling it keeps the tokeniser honest.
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
flags = [cxx, "-iquote", common_dir, "-iquote", ipc_dir, "-I", common_dir, "-I", ipc_dir]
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
                echo "ipc: kernel syntax check not clean (warnings=$WARNINGS errors=$ERRORS)" >&2
                exit 1
            fi
            if [ -n "$CC_JSON" ]; then
                KERNEL_RESULT="PASS (0 warnings, 0 errors; flags from $(basename "$CC_JSON"))"
            else
                KERNEL_RESULT="PASS (0 warnings, 0 errors; flags from $(basename "$STARTUP_JSON"))"
            fi
        else
            cat "$OUT/kernel.log"
            echo "ipc: the .c units do not compile against the XNU kernel headers" >&2
            exit 1
        fi
    else
        KERNEL_RESULT="SKIP (no kernel C record in the build records)"
    fi
elif [ -n "$CC_JSON" ]; then
    KERNEL_RESULT="SKIP (python3 not available to read $CC_JSON)"
fi
echo "   kernel headers: $KERNEL_RESULT"

echo "== ipc: all host test suites PASS (ipc_test=$CHECKS + fastrpc_test=$FASTRPC_CHECKS checks)"
echo "   static constructors: 0 (nm/otool gate)"
echo "   kernel dialect:      PASS"
echo "   kernel headers:      $KERNEL_RESULT"

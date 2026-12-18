#!/bin/sh
# Host unit tests for package/soc/Qcom/scm -- the shared QcomScm / QcomMdt / QcomPas base that the GPU
# ZAP (PAS 13), the video core (PAS 9) and the ADSP (PAS 1) all boot through.
#
# Five device-free steps, all -Wall -Wextra -Werror, because a warning here is a warning in the
# kernel build and a wrong PAS argument is a region TrustZone locks for the wrong length:
#
#   1. The headers compile as plain C11 and link against the C ABI. QcomScm.h/QcomMdt.h/QcomPas.h
#      are included from kernel C++ and from this board's C units alike, so a C++-only construct
#      (a reference, a default member initialiser, an unguarded `extern "C"`) has to fail here
#      rather than in a build.
#
#   2. tests/scm_test.cpp, linked against the REAL QcomScm.cpp + QcomPas.cpp + QcomMdt.c, over
#      injected SMC and physical-memory backends, built with ASan+UBSan. It pins:
#        * one `smc #0` per call with interrupts MASKED and the V2_EBUSY 30 ms backoff with them
#          ENABLED (D4-2), the INTERRUPTED continuation, and the global lock admitting a single
#          caller at a time (a competitor gets -EBUSY without emitting an SMC) (D4-1);
#        * the exact PAS function/argument words and the qcom_scm-64.c "x0 and x1 both zero" rule;
#        * ELF32 and ELF64 program headers, split `.mdt` + provider, monolithic `.elf`, the
#          metadata blob both ways, and every malformed header the parser must refuse;
#        * the four policy axes for the three measured consumers (GPU ZAP / IRIS2 / ADSP), one
#          carveout mapping taken and released before PAS_AUTH_AND_RESET, block memcpy writes,
#          the PoC clean, and PAS_SHUTDOWN.
#
#   3. The three real objects scanned for a static constructor (__mod_init_func /
#      __GLOBAL__sub_I_*), like DaguRpmh.o and DaguMmio.o. QcomScm.o owns the only `smc #0` in the
#      tree and is linked into the force-loaded qcom archive; QcomPas.o runs during bring-up,
#      before any IOKit class exists, so a C++ static initialiser there is a boot-order bug.
#
#   4. The same sources against the real XNU kernel headers (-DKERNEL, -fsyntax-only), using the
#      flags XNU recorded for one of its own IOKit C++ TUs (and for a C TU for QcomMdt.c). That is
#      what checks IOSleep/ml_set_interrupts_enabled and the <IOKit/IOLib.h> half, instead of a
#      hand-copied approximation of them.
#
#   5. `smc #0` lives in exactly one place: QcomScm.cpp. The gate below states it, so a future
#      copy-paste into a consumer fails here.
#
# The script exits non-zero as soon as anything fails and prints the check count the suite
# reported, so the banner can never drift from what actually ran.
set -eu

HERE=$(cd "$(dirname "$0")" && pwd -P)
SCM=$(cd "$HERE/.." && pwd -P)
PKG=$(cd "$SCM/../../.." && pwd -P)          # package/
DEVICE=$(cd "$PKG/.." && pwd -P)          # UniXNU-dagu/
COMMON="$PKG/core/Common"
CXX=${CXX:-clang++}
CC=${CC:-clang}
OUT=${TMPDIR:-/tmp}/dagu-qcom-scm-host-tests.$$
rm -rf "$OUT"
mkdir -p "$OUT"
trap 'rm -rf "$OUT"' EXIT INT TERM

CODESIGN_FLAG=""
SYSROOT_FLAG=""
if command -v xcrun >/dev/null 2>&1; then
    SDKROOT=$(xcrun --show-sdk-path)
    SYSROOT_FLAG="-isysroot $SDKROOT"
    # An ASan-instrumented arm64 binary needs an ad-hoc signature to be executable on this host.
    CODESIGN_FLAG="-Wl,-adhoc_codesign"
fi

COMMON_FLAGS="-Wall -Wextra -Werror -fsanitize=address,undefined -fno-omit-frame-pointer -O1"
KERNEL_WARN="-Wno-unused-parameter"
INCLUDES="-I$COMMON -I$SCM"

echo "== scm: build the host objects (no -DKERNEL: the pure half only)"
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG $COMMON_FLAGS -std=gnu++2b $KERNEL_WARN $INCLUDES \
    -c "$SCM/QcomScm.cpp" -o "$OUT/QcomScm.o"
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG $COMMON_FLAGS -std=gnu++2b $KERNEL_WARN $INCLUDES \
    -c "$SCM/QcomPas.cpp" -o "$OUT/QcomPas.o"
# shellcheck disable=SC2086
$CC $SYSROOT_FLAG $COMMON_FLAGS -std=c11 $KERNEL_WARN $INCLUDES \
    -c "$SCM/QcomMdt.c" -o "$OUT/QcomMdt.o"

echo "== scm: the three headers compile as C11 and link against the C ABI"
cat > "$OUT/c11_probe.c" <<'PROBE'
#include "QcomScm.h"
#include "QcomMdt.h"
#include "QcomPas.h"

struct fake_mdt {
    unsigned char bytes[64];
};

static int probe_read(void *context, UINT64 offset, void *to, BYTES length)
{
    (void)context;
    (void)offset;
    (void)to;
    (void)length;
    return -1;
}

int main(void)
{
    QcomScmResult result;
    QcomMdtImage image;
    QcomMdtPiece piece;
    QcomPasPolicy policy;
    QcomPasResult pas;
    QcomMdtReadFn read = &probe_read;
    int rc;

    if (QcomScmFn(QCOM_SCM_SVC_PIL, QCOM_SCM_PAS_INIT_IMAGE) != 0x42000201U) {
        return 1;
    }
    if (QcomScmArgs(2U, QCOM_SCM_VAL, QCOM_SCM_RW, 0U) != 0x82U) {
        return 2;
    }
    if (QcomIpccId(QCOM_IPCC_CLIENT_LPASS, QCOM_IPCC_SIGNAL_SMP2P) != 0x30002U) {
        return 3;
    }
    if (QCOM_MDT_TYPE_HASH != (2U << 24) || QCOM_MDT_MAX_SEGMENTS != 64U) {
        return 4;
    }
    /* The structs have to be usable from C: no member functions, no default initialisers. */
    policy.metaPolicy = QCOM_PAS_META_CARVEOUT_TAIL;
    policy.tailMetaBytes = 0x10000U;
    policy.retainMeta = 0;
    result.status = 0;
    pas.status = QcomPasOk;
    rc = qcom_mdt_parse(&image, 0x1000U, read, 0);
    if (rc == QcomMdtOk) {
        return 5; /* the stub reader refuses, so a success here means the parser ignored it */
    }
    if (qcom_mdt_piece_layout(&image, 0U, &piece) != QcomMdtOutside) {
        return 6;
    }
    if (qcomPasStatusName(QcomPasOutOfRange) == 0) {
        return 7;
    }
    if (kQcomPasZapPolicy.memSetupPolicy != QCOM_PAS_MEM_SETUP_IF_RELOC) {
        return 8;
    }
    if (kQcomPasAdspPolicy.memSetupPolicy != QCOM_PAS_MEM_SETUP_ALWAYS_CARVEOUT) {
        return 9;
    }
    return (qcomScmBusyState() == 0U) ? 0 : 10;
}
PROBE
# shellcheck disable=SC2086
# The object it links against is sanitizer-instrumented, so the C link has to pull the runtimes in
# too; that is the same instrumented object the suite uses, which is the point.
$CC $SYSROOT_FLAG -Wall -Wextra -Werror -std=c11 -fsanitize=address,undefined $INCLUDES \
    "$OUT/c11_probe.c" "$OUT/QcomScm.o" "$OUT/QcomPas.o" "$OUT/QcomMdt.o" $CODESIGN_FLAG \
    -o "$OUT/c11-probe"
"$OUT/c11-probe"
echo "   C11: PASS (headers compile as C11, the C ABI links)"

echo "== scm: SCM lock/backoff/interrupts, ELF32+ELF64 MDT, PAS policy matrix"
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG $COMMON_FLAGS -std=gnu++2b $KERNEL_WARN $INCLUDES \
    "$HERE/scm_test.cpp" "$OUT/QcomScm.o" "$OUT/QcomPas.o" "$OUT/QcomMdt.o" $CODESIGN_FLAG \
    -o "$OUT/scm-test"

if ! "$OUT/scm-test" > "$OUT/suite.log" 2>&1; then
    cat "$OUT/suite.log"
    echo "scm: $OUT/scm-test FAILED" >&2
    exit 1
fi
cat "$OUT/suite.log"

CHECKS=$(grep -o '[0-9][0-9]* checks' "$OUT/suite.log" | tail -n 1 | cut -d' ' -f1)
if [ -z "$CHECKS" ]; then
    echo "scm: scm_test printed no check count" >&2
    exit 1
fi

echo "== scm: the three objects carry no static constructor and export the C ABI"
# A SEPARATE, uninstrumented build: an ASan build puts its own module_ctor in
# __DATA,__mod_init_func, which would make this gate fail for the sanitizer's reason instead of for
# the file's. This is compiled the way the kernel compiles it: no sanitizers, no exceptions, no RTTI.
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG -Wall -Wextra -Werror -O2 -std=gnu++2b $KERNEL_WARN \
    -fno-exceptions -fno-rtti $INCLUDES -c "$SCM/QcomScm.cpp" -o "$OUT/QcomScm-gate.o"
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG -Wall -Wextra -Werror -O2 -std=gnu++2b $KERNEL_WARN \
    -fno-exceptions -fno-rtti $INCLUDES -c "$SCM/QcomPas.cpp" -o "$OUT/QcomPas-gate.o"
# shellcheck disable=SC2086
$CC $SYSROOT_FLAG -Wall -Wextra -Werror -O2 -std=c11 $KERNEL_WARN $INCLUDES \
    -c "$SCM/QcomMdt.c" -o "$OUT/QcomMdt-gate.o"

if command -v nm >/dev/null 2>&1; then
    for OBJECT in QcomScm QcomPas QcomMdt; do
        if nm -a "$OUT/$OBJECT-gate.o" | grep -q '__GLOBAL__sub_I'; then
            echo "scm: $OBJECT.o defines __GLOBAL__sub_I_* (static constructor); it must not" >&2
            exit 1
        fi
        if command -v xcrun >/dev/null 2>&1; then
            if xcrun otool -l "$OUT/$OBJECT-gate.o" | grep -A4 '__mod_init_func' |
                    grep -Eq 'size 0x0*[1-9a-fA-F]'; then
                echo "scm: $OBJECT.o has a __DATA,__mod_init_func slot; it must not" >&2
                exit 1
            fi
        fi
    done
    for SYMBOL in _qcomScmCall _qcomScmBusyState _qcomScmPasInitImage _qcomScmPasMemSetup \
                  _qcomScmPasAuthAndReset _qcomScmPasShutdown _qcomScmPasIsSupported \
                  _qcomScmCallX5 _qcomScmAssignMem _qcomScmSetRawX5ForTest \
                  _qcomPasLoad _qcomPasShutdown _qcomPasStatusName \
                  _qcom_mdt_parse _qcom_mdt_parse_buffer _qcom_mdt_metadata \
                  _qcom_mdt_metadata_buffer _qcom_mdt_piece_layout _qcom_mdt_check_carveout \
                  _kQcomPasZapPolicy _kQcomPasVenusPolicy _kQcomPasAdspPolicy; do
        if ! (nm -g "$OUT/QcomScm-gate.o"; nm -g "$OUT/QcomPas-gate.o"; \
              nm -g "$OUT/QcomMdt-gate.o") 2>/dev/null | grep -q " $SYMBOL\$"; then
            echo "scm: no object defines $SYMBOL (extern \"C\" ABI broken)" >&2
            exit 1
        fi
    done
    echo "   ctor gate: PASS (no __GLOBAL__sub_I_*, no __mod_init_func slot; C ABI intact)"
else
    echo "scm: nm not found; cannot scan the objects for static constructors" >&2
    exit 1
fi

echo "== scm: against the real XNU kernel headers (-DKERNEL, -fsyntax-only)"
# The kernel half is only checked by a compiler that has the kernel's own headers. We reuse the
# exact flags XNU recorded for one of its own IOKit C++ TUs (and of its own C TUs), so the check
# tracks the kernel's real -std / -fapple-kext / -nostdlibinc / -D set. The only flags added are
# our include dirs, the meta_features.h directory the record expects, and
# -Wno-incompatible-sysroot (a driver warning about the macOS sysroot being passed to an iOS
# -target, not a statement about these files).
KERNEL_RESULT="SKIP (no XNU build record under $DEVICE/out)"
CC_RECORD_REL="build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/osfmk/DEVELOPMENT/startup.o.json"
CXX_RECORD_REL="build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json"
RECORD_ROOT=$(find "$DEVICE/out" -maxdepth 12 -name compile_commands.json 2>/dev/null |
                  head -n 1 || true)
if [ -n "$RECORD_ROOT" ] && command -v python3 >/dev/null 2>&1; then
    XNU_OBJ=$(dirname "$RECORD_ROOT")
    META_DIR=$(find "$XNU_OBJ" -maxdepth 4 -name meta_features.h 2>/dev/null | head -n 1 || true)
    if [ -n "$META_DIR" ]; then
        META_DIR=$(dirname "$META_DIR")
    fi
    KERNEL_OK=1
    for PAIR in "cpp:$CXX_RECORD_REL:QcomScm.cpp" "cpp:$CXX_RECORD_REL:QcomPas.cpp" \
                "c:$CC_RECORD_REL:QcomMdt.c"; do
        KIND=${PAIR%%:*}
        REST=${PAIR#*:}
        RECORD_REL=${REST%%:*}
        SOURCE=${REST#*:}
        RECORD="$XNU_OBJ/${RECORD_REL#build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/}"
        if [ ! -f "$RECORD" ]; then
            KERNEL_RESULT="SKIP (no $RECORD)"
            KERNEL_OK=0
            continue
        fi
        if python3 - "$RECORD" "$SCM/$SOURCE" "$KIND" "$COMMON" "$SCM" "$META_DIR" "$CXX" "$CC" \
                "$OUT/kernel-$SOURCE.sh" <<'FLAGS'
import json
import shlex
import sys

record_path, src, kind, common_dir, scm_dir, meta_dir, cxx, cc, out_script = sys.argv[1:10]
# The XNU records are written as one object followed by a trailing comma (the dagu-*.py builders
# strip it the same way).
record = json.loads(open(record_path).read().strip().rstrip(","))

argv = None
for entry in (record if isinstance(record, list) else [record]):
    values = entry.get("arguments")
    if values is None:
        command = entry.get("command")
        if not command:
            continue
        values = shlex.split(command)
    # Same TU shape as the record: the kernel C++ one carries -nostdlibinc and -D KERNEL, the C
    # one carries -D KERNEL only.
    joined = " ".join(values)
    if "-nostdlibinc" not in joined and kind == "cpp":
        continue
    if " KERNEL" not in joined and "-DKERNEL" not in joined:
        continue
    # The one define whose value contains spaces is split by shlex; it is unused by these files
    # and re-spelling it as a plain integer keeps the tokeniser honest.
    values = [value.replace("CONFIG_NMBCLUSTERS=((1024 * 256) / MCLBYTES)",
                            "CONFIG_NMBCLUSTERS=1024") for value in values]
    argv = values
    break

if argv is None:
    sys.exit(3)

driver = cxx if kind == "cpp" else cc
DROP_WITH_ARG = ("-o", "-c", "-Xclang", "-mlinker-version")
DROP_ALONE = ("--driver-mode=g++", "-Weverything", "-O2", "-momit-leaf-frame-pointer")
DROP_PREFIX = ("-W", "-fsanitize", "-g", "-fmerge-all-constants", "-ftrivial",
               "-fsigned-bitfields", "-fno-c++-static-destructors")

out = [driver]
index = 1
while index < len(argv):
    token = argv[index]
    if token in DROP_WITH_ARG:
        index += 2
        continue
    if (token.endswith(".cpp") or token.endswith(".cpo") or token.endswith(".o.json")
            or token.endswith(".c") or token == "-nostdlibinc"):
        index += 1
        continue
    if token in DROP_ALONE or token.startswith(DROP_PREFIX):
        index += 1
        continue
    out.append(token)
    index += 1

# -iquote, so package/core/Common/types.h wins over the record's -I roots: osfmk/libsa/types.h has the
# same basename and would otherwise shadow it (the same rule dagu-qcom.py documents).
out += ["-Wno-incompatible-sysroot", "-Wno-unused-parameter",
        "-iquote", common_dir, "-iquote", scm_dir]
if meta_dir:
    out += ["-I", meta_dir]
out += ["-fsyntax-only", src]


def quote(arg):
    return "'" + arg.replace("'", "'\\''") + "'"


with open(out_script, "w") as handle:
    handle.write("#!/bin/sh\nexec " + " ".join(quote(arg) for arg in out) + "\n")
FLAGS
        then
            if sh "$OUT/kernel-$SOURCE.sh" > "$OUT/kernel-$SOURCE.log" 2>&1; then
                WARNINGS=$(grep -c 'warning:' "$OUT/kernel-$SOURCE.log" || true)
                ERRORS=$(grep -c 'error:' "$OUT/kernel-$SOURCE.log" || true)
                if [ "$WARNINGS" != "0" ] || [ "$ERRORS" != "0" ]; then
                    cat "$OUT/kernel-$SOURCE.log"
                    echo "scm: kernel syntax check for $SOURCE not clean (warnings=$WARNINGS errors=$ERRORS)" >&2
                    exit 1
                fi
                echo "   kernel headers: $SOURCE OK (0 warnings, 0 errors)"
            else
                cat "$OUT/kernel-$SOURCE.log"
                echo "scm: $SOURCE does not compile against the XNU kernel headers" >&2
                exit 1
            fi
        else
            echo "scm: could not extract kernel flags for $SOURCE from $RECORD" >&2
            exit 1
        fi
    done
    [ "$KERNEL_OK" -eq 1 ] && KERNEL_RESULT="PASS (0 warnings, 0 errors; flags from $RECORD_ROOT)"
elif [ -n "$RECORD_ROOT" ]; then
    KERNEL_RESULT="SKIP (python3 not available to read $RECORD_ROOT)"
fi
echo "   kernel headers: $KERNEL_RESULT"

echo "== scm: 'smc #0' exists in exactly one file in this unit"
SMCS=$(grep -rl 'smc #0' "$SCM"/*.cpp "$SCM"/*.c 2>/dev/null || true)
if [ "$SMCS" != "$SCM/QcomScm.cpp" ]; then
    echo "scm: 'smc #0' must live in QcomScm.cpp only; found: ${SMCS:-none}" >&2
    exit 1
fi
echo "   smc gate: PASS (only QcomScm.cpp issues smc #0)"

echo "== scm: all host tests PASS ($CHECKS checks)"

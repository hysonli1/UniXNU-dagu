#!/bin/sh
# Host unit tests for package/soc/Qcom/geni: the shared GENI serial-engine core (QcomGeniSe), the I2C
# protocol driver (QcomGeniI2c: the non-blocking event-driven state machine) plus its synchronous
# transaction layer (QcomGeniI2cBus: the 400 kHz fallback, the per-SE lock and the bounded
# poll/quiesce the three board drivers used to duplicate), and the SPI master (QcomGeniSpi: FIFO
# and SE-DMA paths).
#
# Four gates, in the order a mistake should be caught:
#
#   1. every header compiles as plain C11 -- they are included from `.c` units as much as from the
#      kernel C++, so a C++-only construct in QcomGeniSe.h/QcomGeniI2c.h/QcomGeniI2cBus.h/
#      QcomGeniSpi.h would only show up after the kernel build started;
#   2. tests/geni_test.cpp linked against the real QcomGeniSe.c + QcomGeniI2c.c + QcomGeniI2cBus.cpp
#      + QcomGeniSpi.c, over a register-level model of a GENI engine in FIFO mode (protocol id,
#      FIFO geometry, watermark/last/done interrupts, cancel with and without acknowledgement,
#      FIFO underrun, SE DMA with cache callbacks and the RX canary), with
#      -fsanitize=address,undefined. The covers SE init/packing/cancel-abort, the I2C state machine,
#      the three I2C device shapes (KTZ8866 8+8, BQ27Z561 8+16 LE, CS35L41 4-byte BE + 8/4) and the
#      SPI PIO and DMA paths including the timeout/quiesce recovery;
#   3. no object carries a static constructor: these units are called from probe threads that run
#      before any IOKit class is registered, so a __mod_init_func slot would be a boot-order bug.
#      Both spellings are gated (the local __GLOBAL__sub_I_* symbol and the section size);
#   4. each `.c` compiles in the kernel's dialect (-ffreestanding -nostdlibinc, C11) with
#      -fsyntax-only, and -- when a kernel build record exists under out/ -- with the flags XNU's
#      own build recorded, which is the only way to check the real kernel headers without booting.
#
# Everything host-side is built with -Wall -Wextra -Werror, and the link carries
# -Wl,-adhoc_codesign: an unsigned arm64 binary on this host is killed at exec (STAT=U) instead of
# failing a check, which would look like a hang.
#
# The script exits non-zero as soon as anything fails and prints the check count the suite
# reported, so the banner never drifts from what actually ran.
set -eu

HERE=$(cd "$(dirname "$0")" && pwd -P)
GENI=$(cd "$HERE/.." && pwd -P)
QCOM=$(cd "$GENI/.." && pwd -P)
COMMON=$(cd "$QCOM/../../core/Common" && pwd -P)   # package/core/Common (types.h, mmio)
DAGUPKG=$(cd "$COMMON/../../.." && pwd -P)    # UniXNU-dagu
MMIO="$COMMON/mmio"
CXX=${CXX:-clang++}
CC=${CC:-clang}
OUT=${TMPDIR:-/tmp}/dagu-qcom-geni-host-tests.$$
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
INCLUDES="-I$COMMON -I$MMIO -I$GENI"
SOURCES="$GENI/QcomGeniSe.c $GENI/QcomGeniI2c.c $GENI/QcomGeniSpi.c"

echo "== geni: build the units (C11 for the .c files, C++20 for the transaction layer)"
# clang++ would silently treat a .c input as C++, and the C11 dialect is part of what is being
# checked, so the protocol cores are compiled by the C driver and only linked by the C++ one.
for src in $SOURCES; do
    # shellcheck disable=SC2086
    $CC $SYSROOT_FLAG $CC_FLAGS $INCLUDES -c "$src" -o "$OUT/$(basename "$src" .c).o"
done
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG $CXX_FLAGS $INCLUDES -c "$GENI/QcomGeniI2cBus.cpp" -o "$OUT/QcomGeniI2cBus.o"

echo "== geni: the four headers compile and link as C11 (the kernel C++ includes them the same way)"
cat > "$OUT/c11_probe.c" <<'PROBE'
#include "QcomGeniSe.h"
#include "QcomGeniI2c.h"
#include "QcomGeniI2cBus.h"
#include "QcomGeniSpi.h"

static UINT32 regs[0x1000 / 4];
static UINT32 probe_rd(VOID *ctx, UINT32 off) { (void)ctx; return regs[off / 4]; }
static VOID probe_wr(VOID *ctx, UINT32 off, UINT32 v) { (void)ctx; regs[off / 4] = v; }

int main(void)
{
    QcomGeniIo io = {0, probe_rd, probe_wr};
    QcomGeniI2c i2c = {0};
    QcomGeniSpi spi = {0};
    QcomGeniI2cBus bus = {0};
    QcomGeniI2cBusConfig cfg = QCOM_I2C_BUS_CONFIG_INIT;
    static UINT8 buf[4];

    /* The shared window is the one the protocol drivers index. */
    if (SE_GENI_M_CMD0 != 0x600u || SE_GENI_FW_REVISION != 0x68u) return 1;
    if (QCOM_GENI_SE_FW_REVISION != SE_GENI_FW_REVISION) return 2;
    if (qcomGeniSeProtoFromRevision(QCOM_GENI_PROTO_I2C << QCOM_GENI_FW_PROTO_SHIFT) !=
        QCOM_GENI_PROTO_I2C)
        return 3;

    /* Every entry point must be declared with C linkage and plain types. */
    qcom_geni_se_io_init(&io, QCOM_GENI_IRQ_M_EN);
    qcom_geni_se_select_fifo(&io, QCOM_GENI_PROTO_SPI);
    qcom_geni_se_config_packing(&io, 8u, 4u, 1);
    qcom_geni_se_cancel_m_cmd(&io);
    qcom_geni_se_abort_m_cmd(&io);
    qcom_geni_se_irq_clear(&io);
    if (qcom_geni_se_get_proto(&io) != 0u) return 4;

    i2c.phase = QcomGeniI2cIdle;
    if (qcom_geni_i2c_busy(&i2c) != 0) return 5;
    if (qcom_geni_i2c_event(&i2c, 0u) != QcomGeniI2cPending) return 6;

    spi.curSpeedHz = 0;
    if (qcom_geni_spi_transfer(&spi, buf, buf, 1u, 0) != GENI_ERR_PARAM) return 7;

    if (qcom_i2c_bus_xfer(&bus, 0x11u, buf, 1u, 0, 0u) != QCOM_I2C_ERR_NOTREADY) return 8;
    (void)cfg;
    return (QCOM_I2C_SCL_COUNTERS_400K == 0x702818u) ? 0 : 9;
}
PROBE
# shellcheck disable=SC2086
$CC $SYSROOT_FLAG $CC_FLAGS $INCLUDES -c "$OUT/c11_probe.c" -o "$OUT/c11_probe.o"
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG $CODESIGN_FLAG "$OUT/c11_probe.o" \
    "$OUT/QcomGeniSe.o" "$OUT/QcomGeniI2c.o" "$OUT/QcomGeniSpi.o" "$OUT/QcomGeniI2cBus.o" \
    -o "$OUT/c11-probe"
"$OUT/c11-probe"
echo "   c11 probe: PASS (SE core, I2C, I2C bus and SPI headers from a C translation unit)"

echo "== geni: SE core, I2C state machine, I2C bus (3 device shapes) and SPI PIO/DMA ($HERE/geni_test.cpp)"
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG $CXX_FLAGS $CODESIGN_FLAG $INCLUDES \
    -fsanitize=address,undefined -fno-omit-frame-pointer \
    "$HERE/geni_test.cpp" \
    "$OUT/QcomGeniSe.o" "$OUT/QcomGeniI2c.o" "$OUT/QcomGeniSpi.o" "$OUT/QcomGeniI2cBus.o" \
    -o "$OUT/geni-test"

if ! "$OUT/geni-test" > "$OUT/suite.log" 2>&1; then
    cat "$OUT/suite.log"
    echo "geni: $OUT/geni-test FAILED" >&2
    exit 1
fi
cat "$OUT/suite.log"

CHECKS=$(grep -o '[0-9][0-9]* checks' "$OUT/suite.log" | tail -n 1 | cut -d' ' -f1)
if [ -z "$CHECKS" ]; then
    echo "geni: geni_test printed no check count" >&2
    exit 1
fi

echo "== geni: no translation unit carries a static constructor"
# The units are called from probe threads that run before any IOKit class is registered, so a
# __mod_init_func slot (or a __GLOBAL__sub_I_*) would be a boot-order bug, not a style issue.
TOOLCHAIN_PREFIX=""
if command -v xcrun >/dev/null 2>&1; then
    TOOLCHAIN_PREFIX="xcrun "
fi
CTOR_OBJECTS="$OUT/QcomGeniSe.o $OUT/QcomGeniI2c.o $OUT/QcomGeniSpi.o $OUT/QcomGeniI2cBus.o"
for obj in $CTOR_OBJECTS; do
    # `nm -a`, not `nm -g`: a static initializer is a *local* symbol, so a global-only listing
    # would never see the very thing this gate is about.
    # shellcheck disable=SC2086
    if ${TOOLCHAIN_PREFIX}nm -a "$obj" | grep -q '__GLOBAL__sub_I'; then
        echo "geni: $(basename "$obj") defines __GLOBAL__sub_I_* (static constructor); it must not" >&2
        exit 1
    fi
    if command -v xcrun >/dev/null 2>&1; then
        if xcrun otool -l "$obj" | grep -A4 '__mod_init_func' |
                grep -Eq 'size 0x0*[1-9a-fA-F]'; then
            echo "geni: $(basename "$obj") has a __DATA,__mod_init_func slot; it must not" >&2
            exit 1
        fi
    fi
done
# The shared core is the C ABI the protocol drivers (and the later BT UART) link by name.
for sym in _qcom_geni_se_get_proto _qcom_geni_se_io_init _qcom_geni_se_select_fifo \
           _qcom_geni_se_config_packing _qcom_geni_se_cancel_m_cmd _qcom_geni_se_abort_m_cmd \
           _qcom_geni_i2c_prepare _qcom_geni_i2c_poll _qcom_geni_i2c_timeout \
           _qcom_geni_spi_init _qcom_geni_spi_transfer _qcom_i2c_bus_init _qcom_i2c_bus_xfer; do
    found=0
    for obj in $CTOR_OBJECTS; do
        # shellcheck disable=SC2086
        if ${TOOLCHAIN_PREFIX}nm -gU "$obj" 2>/dev/null | grep -q " $sym\$"; then
            found=1
        fi
    done
    if [ "$found" = "0" ]; then
        echo "geni: no object exports $sym (extern \"C\" ABI broken)" >&2
        exit 1
    fi
done
echo "   ctor gate: PASS (no __GLOBAL__sub_I_*, no __mod_init_func slot; C ABI intact)"

echo "== geni: the .c units compile in the kernel dialect (-ffreestanding -nostdlibinc, C11)"
for src in $SOURCES; do
    # shellcheck disable=SC2086
    if ! $CC $SYSROOT_FLAG -std=c11 -ffreestanding -nostdlibinc -Wall -Wextra -Werror \
            $INCLUDES -fsyntax-only "$src" > "$OUT/freestanding.log" 2>&1; then
        cat "$OUT/freestanding.log"
        echo "geni: $(basename "$src") does not compile freestanding" >&2
        exit 1
    fi
    if grep -q 'warning:' "$OUT/freestanding.log"; then
        cat "$OUT/freestanding.log"
        echo "geni: $(basename "$src") freestanding build is not warning-free" >&2
        exit 1
    fi
done
echo "   kernel dialect: PASS (0 warnings, 0 errors)"

echo "== geni: the .c units against the real XNU kernel headers (-fsyntax-only, -DKERNEL)"
# The flags come from a kernel build record, so the check tracks XNU's real -arch / -mkernel /
# -nostdlibinc / -D set instead of a hand-copied approximation. Two adjustments are needed and
# both are deliberate:
#   - the record's own -I list is searched BEFORE ours by clang, and the kernel's flat
#     EXPORT_HDRS also carries a `types.h` (bsd/sys/types.h). Our include roots are therefore
#     prepended, so package/core/Common/types.h wins the quote-include lookup -- the same order the
#     real driver build uses;
#   - the record cd's into its object directory (`-I .` and `-include meta_features.h` are
#     relative to it), so the generated script does the same.
KERNEL_RESULT="SKIP (no XNU build record under $DAGUPKG/out)"
CC_JSON=$(find "$DAGUPKG/out" -maxdepth 12 -name compile_commands.json 2>/dev/null | head -n 1 || true)
if [ -n "$CC_JSON" ] && command -v python3 >/dev/null 2>&1; then
    if python3 - "$CC_JSON" "$OUT/kernel-syntax-check.sh" "$COMMON" "$MMIO" "$GENI" "$CXX" <<'FLAGS'
import json
import os
import sys

cc_json, out_script, common_dir, mmio_dir, geni_dir, cxx = sys.argv[1:7]
records = json.load(open(cc_json))


def tokens_of(entry):
    if entry.get("arguments"):
        return list(entry["arguments"])
    command = entry.get("command") or ""
    # The one define whose value contains spaces survives only in `command` form.
    command = command.replace("CONFIG_NMBCLUSTERS=((1024 * 256) / MCLBYTES)",
                              "CONFIG_NMBCLUSTERS=1024")
    return command.split()


# A kernel C translation unit: -nostdlibinc (freestanding) plus the KERNEL define.
record = None
argv = None
for entry in records:
    tokens = tokens_of(entry)
    if not tokens or "-nostdlibinc" not in tokens or "KERNEL" not in tokens:
        continue
    if not entry.get("file", "").endswith(".c"):
        continue
    record = entry
    argv = tokens
    break

if record is None or argv is None:
    sys.exit(3)

DROP_WITH_ARG = ("-o", "-c", "-Xclang", "-mlinker-version")
DROP_ALONE = ("--driver-mode=g++", "-Weverything", "-O2", "-momit-leaf-frame-pointer")
DROP_PREFIX = ("-W", "-fsanitize", "-g", "-fmerge-all-constants", "-ftrivial",
               "-fsigned-bitfields", "-fno-c++-static-destructors")

flags = [cxx, "-I", common_dir, "-I", mmio_dir, "-I", geni_dir]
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
                echo "geni: kernel syntax check not clean (warnings=$WARNINGS errors=$ERRORS)" >&2
                exit 1
            fi
            KERNEL_RESULT="PASS (0 warnings, 0 errors; flags from $(basename "$CC_JSON"))"
        else
            cat "$OUT/kernel.log"
            echo "geni: the .c units do not compile against the XNU kernel headers" >&2
            exit 1
        fi
    else
        KERNEL_RESULT="SKIP (no kernel C record in $CC_JSON)"
    fi
fi
echo "   kernel headers: $KERNEL_RESULT"

echo "== geni: all host test suites PASS ($CHECKS checks)"
echo "   static constructors: 0 (nm/otool gate)"
echo "   kernel headers:      $KERNEL_RESULT"

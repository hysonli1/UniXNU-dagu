#!/bin/sh
# Host verification suite for package/core/Board/ (Wave 4 W4-1 Part A + W4-2 Part B):
#   DaguPinMap.h, DaguBusMap.h, DaguSmmuMap.h, DaguPasMap.h, DaguPowerMap.h,
#   DaguBoardInit.h, DaguBoardInit.cpp.
#
# Five gates, all -Wall -Wextra -Werror:
#   1. tests/board_map_test.cpp in strict C++20 (-fno-exceptions -fno-rtti -fsanitize=address,undefined
#      -Wl,-adhoc_codesign), linked with package/soc/Qcom/scm/{QcomPas.cpp,QcomScm.cpp,QcomMdt.c},
#      asserting exact compile-time & runtime identity against every host-safe live driver header
#      and exhaustive pairwise conflict freedom across pins, QUP SEs, I2C slaves, SMMU streams,
#      PAS regions, SPMI PPIDs, RPMh rails and reserved memory.
#   2. tests/board_init_test.cpp in strict C++20 (+ ASan/UBSan), linked with DaguBoardInit.cpp
#      (-DDAGU_BOARD_INIT_HOST_TEST=1) + package/core/Common/init/DaguInitTable.cpp, proving exact
#      L0->L1->L2->L3->L4->L6 execution order through run_bsd()/run_peripherals()/run_late_gpu(),
#      idempotency, optional weak-import omission, and A1/A2/A3/A5/D8-3.
#   3. Plain C11 probe (-std=c11 -Wall -Wextra -Werror) including all 5 map headers + DaguBoardInit.h
#      to guarantee C ABI and C-unit compatibility.
#   4. Zero static constructor gate (nm -a + otool -l __mod_init_func + macho_gate.py) on BOTH a C++20
#      map probe TU AND the real production DaguBoardInit.cpp (without DAGU_BOARD_INIT_HOST_TEST).
#   5. Real XNU kernel header syntax check (-DKERNEL -fsyntax-only) on both the map probe and
#      DaguBoardInit.cpp when compile_commands.json is present under out/, SKIP otherwise.
set -eu

HERE=$(cd "$(dirname "$0")" && pwd -P)
DAGUBOARD=$(cd "$HERE/.." && pwd -P)
BOARD=$(cd "$DAGUBOARD/.." && pwd -P)
PACKAGE=$(cd "$BOARD/.." && pwd -P)
COMMON="$PACKAGE/core/Common"
MMIO="$COMMON/mmio"
QCOM="$PACKAGE/soc/Qcom"
SCM="$QCOM/scm"
DAGUPKG=$(cd "$PACKAGE/.." && pwd -P)
GATE="$DAGUPKG/scripts/dagu/macho_gate.py"
CXX=${CXX:-clang++}
CC=${CC:-clang}
OUT=${TMPDIR:-/tmp}/dagu-board-maps-host-tests.$$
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
INCLUDES="-I$COMMON -I$PACKAGE -I$QCOM -I$MMIO -I$PACKAGE/drivers/Video/include -I$PACKAGE/drivers/Sensors/hub -I$PACKAGE/drivers/Power/battery"

echo "== board/dagu: exact driver cross-check & exhaustive conflict suite (C++20 + ASan/UBSan)"
# Compile QcomMdt.c as C11 first so C++ flags do not apply to it.
# shellcheck disable=SC2086
$CC $SYSROOT_FLAG -Wall -Wextra -Werror -std=c11 -O1 -fsanitize=address,undefined \
    -fno-omit-frame-pointer -I"$COMMON" -I"$SCM" \
    -c "$SCM/QcomMdt.c" -o "$OUT/QcomMdt.o"
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG $COMMON_FLAGS -std=c++20 $CODESIGN_FLAG $INCLUDES -I"$SCM" \
    -DDAGU_VIDEO_HOST_TEST=1 \
    -fsanitize=address,undefined -fno-omit-frame-pointer \
    "$HERE/board_map_test.cpp" \
    "$SCM/QcomPas.cpp" \
    "$SCM/QcomScm.cpp" \
    "$OUT/QcomMdt.o" \
    -o "$OUT/board-map-test"

if ! "$OUT/board-map-test" > "$OUT/suite.log" 2>&1; then
    cat "$OUT/suite.log"
    echo "core/Board: $OUT/board-map-test FAILED" >&2
    exit 1
fi
cat "$OUT/suite.log"

CHECKS=$(grep -o '[0-9][0-9]* checks' "$OUT/suite.log" | tail -n 1 | cut -d' ' -f1)
if [ -z "$CHECKS" ]; then
    echo "core/Board: board_map_test printed no check count" >&2
    exit 1
fi

echo "== board/dagu: boot init manifest order, idempotency & redline suite (C++20 + ASan/UBSan)"
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG $COMMON_FLAGS -std=c++20 $CODESIGN_FLAG $INCLUDES -I"$COMMON/init" \
    -DDAGU_BOARD_INIT_HOST_TEST=1 \
    -fsanitize=address,undefined -fno-omit-frame-pointer \
    "$HERE/board_init_test.cpp" \
    "$DAGUBOARD/DaguBoardInit.cpp" \
    "$COMMON/init/DaguInitTable.cpp" \
    -o "$OUT/board-init-test"

if ! "$OUT/board-init-test" > "$OUT/init-suite.log" 2>&1; then
    cat "$OUT/init-suite.log"
    echo "core/Board: $OUT/board-init-test FAILED" >&2
    exit 1
fi
cat "$OUT/init-suite.log"

INIT_CHECKS=$(grep -o '[0-9][0-9]* checks' "$OUT/init-suite.log" | tail -n 1 | cut -d' ' -f1)
if [ -z "$INIT_CHECKS" ]; then
    echo "core/Board: board_init_test printed no check count" >&2
    exit 1
fi

echo "== board/dagu: all 5 map headers + DaguBoardInit.h compile as strict C11 (-Wall -Wextra -Werror)"
cat > "$OUT/c_probe.c" <<'PROBE'
#include "core/Board/DaguPinMap.h"
#include "core/Board/DaguBusMap.h"
#include "core/Board/DaguSmmuMap.h"
#include "core/Board/DaguPasMap.h"
#include "core/Board/DaguPowerMap.h"
#include "core/Board/DaguBoardInit.h"

int main(void)
{
    if (ARRAY_SIZE(kDaguBoardPins) != DAGU_BOARD_PIN_COUNT) return 1;
    if (ARRAY_SIZE(kDaguLpiPins) != DAGU_BOARD_LPI_PIN_COUNT) return 2;
    if (ARRAY_SIZE(kDaguBoardQupSe) != DAGU_BOARD_QUP_SE_COUNT) return 3;
    if (ARRAY_SIZE(kDaguBoardI2cDevices) != DAGU_BOARD_I2C_DEVICE_COUNT) return 4;
    if (ARRAY_SIZE(kDaguAppsSmmuStreams) != DAGU_BOARD_APPS_SMMU_STREAM_COUNT) return 5;
    if (ARRAY_SIZE(kDaguGpuSmmuStreams) != DAGU_BOARD_GPU_SMMU_STREAM_COUNT) return 6;
    if (ARRAY_SIZE(kDaguPasRegions) != DAGU_BOARD_PAS_REGION_COUNT) return 7;
    if (ARRAY_SIZE(kDaguSpmiPeripherals) != DAGU_BOARD_SPMI_PERIPH_COUNT) return 8;
    if (ARRAY_SIZE(kDaguRpmhRails) != DAGU_BOARD_RPMH_RAIL_COUNT) return 9;
    if (ARRAY_SIZE(kDaguReservedMemory) != DAGU_BOARD_RESERVED_MEM_COUNT) return 10;
    if (daguBoardPinPhys(&kDaguBoardPins[0]) != 0x0F18B000ULL) return 11;
    if (daguBoardSmmuStreamsOverlap(0x0820u, 0x0402u, 0x0821u, 0x0400u) != FALSE) return 12;
    if (DAGU_BOARD_INIT_HOOK_COUNT != 19u) return 13;
    if (sizeof(DaguBoardInitHooks) != 19u * sizeof(DaguInitFn)) return 14;
    return 0;
}
PROBE
# shellcheck disable=SC2086
$CC $SYSROOT_FLAG -Wall -Wextra -Werror -std=c11 $CODESIGN_FLAG $INCLUDES \
    "$OUT/c_probe.c" -o "$OUT/c-probe"
"$OUT/c-probe"
echo "   C11 probe: PASS"

echo "== board/dagu: zero static constructor gate (C++20 objects)"
cat > "$OUT/ctor_probe.cpp" <<'CTOR'
#include "core/Board/DaguPinMap.h"
#include "core/Board/DaguBusMap.h"
#include "core/Board/DaguSmmuMap.h"
#include "core/Board/DaguPasMap.h"
#include "core/Board/DaguPowerMap.h"

extern "C" UINT64 dagu_board_maps_anchor(void)
{
    return daguBoardPinPhys(&kDaguBoardPins[0]) ^ kDaguBoardQupSe[0].base ^
           (UINT64)kDaguAppsSmmuStreams[0].sid ^ kDaguPasRegions[0].carveoutPhys ^
           (UINT64)kDaguSpmiPeripherals[0].ppid ^ (UINT64)kDaguRpmhRails[0].minValue ^
           kDaguReservedMemory[0].physBase;
}
CTOR
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG $COMMON_FLAGS -std=c++20 $INCLUDES -c "$OUT/ctor_probe.cpp" -o "$OUT/ctor_probe.o"
# Compile real production DaguBoardInit.cpp (WITHOUT DAGU_BOARD_INIT_HOST_TEST) for zero-ctor audit.
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG $COMMON_FLAGS -std=c++20 $INCLUDES -I"$COMMON/init" -I"$QCOM/smmu" \
    -c "$DAGUBOARD/DaguBoardInit.cpp" -o "$OUT/DaguBoardInit.o"

TOOLCHAIN_PREFIX=""
if command -v xcrun >/dev/null 2>&1; then
    TOOLCHAIN_PREFIX="xcrun "
fi
for OBJ in "$OUT/ctor_probe.o" "$OUT/DaguBoardInit.o"; do
    # shellcheck disable=SC2086
    if ${TOOLCHAIN_PREFIX}nm -a "$OBJ" | grep -Eq '(__GLOBAL__sub_I|_GLOBAL__I_)'; then
        echo "core/Board: $(basename "$OBJ") defines a static constructor; it must not" >&2
        exit 1
    fi
    if command -v xcrun >/dev/null 2>&1; then
        if xcrun otool -l "$OBJ" | grep -A4 '__mod_init_func' |
                grep -Eq 'size 0x0*[1-9a-fA-F]'; then
            echo "core/Board: $(basename "$OBJ") has a __DATA,__mod_init_func slot; it must not" >&2
            exit 1
        fi
    fi
done
if command -v python3 >/dev/null 2>&1 && command -v xcrun >/dev/null 2>&1 &&
        [ -f "$GATE" ]; then
    python3 - "$(dirname "$GATE")" "$OUT/DaguBoardInit.o" <<'GATE'
import sys
from pathlib import Path
sys.path.insert(0, sys.argv[1])
import macho_gate
obj = Path(sys.argv[2])
macho_gate.assert_no_ctors(obj, "DaguBoardInit production TU")
macho_gate.assert_required_symbols(obj, [
    "dagu_board_init_register_all",
    "dagu_board_init_run_early",
    "dagu_board_init_run_bsd",
    "dagu_board_init_run_peripherals",
    "dagu_board_init_run_late_gpu",
])
GATE
fi
echo "   ctor gate: PASS (ctor_probe.o + DaguBoardInit.o: 0 __GLOBAL__sub_I_*, 0 __mod_init_func slots)"

echo "== board/dagu: headers & DaguBoardInit.cpp against real XNU kernel headers (-DKERNEL, -fsyntax-only)"
KERNEL_RESULT="SKIP (no XNU build record under $DAGUPKG/out)"
CC_JSON=$(find "$DAGUPKG/out" -maxdepth 12 -name compile_commands.json 2>/dev/null |
              head -n 1 || true)
if [ -n "$CC_JSON" ] && command -v python3 >/dev/null 2>&1; then
    META_DIR=$(find "$(dirname "$CC_JSON")" -name meta_features.h -maxdepth 4 2>/dev/null |
                   head -n 1 || true)
    if [ -n "$META_DIR" ]; then
        META_DIR=$(dirname "$META_DIR")
    fi
    if python3 - "$CC_JSON" "$OUT/ctor_probe.cpp" "$DAGUBOARD/DaguBoardInit.cpp" \
            "$COMMON" "$MMIO" "$PACKAGE" "$QCOM/smmu" "$META_DIR" "$CXX" \
            "$OUT/kernel-syntax-check.sh" <<'FLAGS'
import json
import shlex
import sys

cc_json, src_map, src_init, common_dir, mmio_dir, package_dir, smmu_dir, meta_dir, cxx, out_script = sys.argv[1:11]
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

argv += ["-Wno-incompatible-sysroot", "-I", common_dir, "-I", mmio_dir,
         "-I", package_dir, "-I", smmu_dir]
if meta_dir:
    argv += ["-I", meta_dir]
argv += ["-fsyntax-only"]


def quote(arg):
    return "'" + arg.replace("'", "'\\''") + "'"


base = " ".join(quote(arg) for arg in argv)
with open(out_script, "w") as handle:
    handle.write("#!/bin/sh\nset -e\n"
                 + base + " " + quote(src_map) + "\n"
                 + base + " " + quote(src_init) + "\n")
FLAGS
    then
        if sh "$OUT/kernel-syntax-check.sh" > "$OUT/kernel.log" 2>&1; then
            WARNINGS=$(grep -c 'warning:' "$OUT/kernel.log" || true)
            ERRORS=$(grep -c 'error:' "$OUT/kernel.log" || true)
            if [ "$WARNINGS" != "0" ] || [ "$ERRORS" != "0" ]; then
                cat "$OUT/kernel.log"
                echo "core/Board: kernel syntax check not clean (warnings=$WARNINGS errors=$ERRORS)" >&2
                exit 1
            fi
            KERNEL_RESULT="PASS (0 warnings, 0 errors; flags from $CC_JSON)"
        else
            cat "$OUT/kernel.log"
            echo "core/Board: headers or DaguBoardInit.cpp do not compile against the XNU kernel headers" >&2
            exit 1
        fi
    else
        KERNEL_RESULT="SKIP (no kernel C++ TU found in $CC_JSON)"
    fi
elif [ -n "$CC_JSON" ]; then
    KERNEL_RESULT="SKIP (python3 not available to read $CC_JSON)"
fi
echo "   kernel headers: $KERNEL_RESULT"

TOTAL_CHECKS=$((CHECKS + INIT_CHECKS))
echo "== core/Board: all host test suites PASS (board_map_test=$CHECKS + board_init_test=$INIT_CHECKS = $TOTAL_CHECKS checks)"

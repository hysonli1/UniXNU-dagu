#!/bin/sh
# Host unit tests for package/core/Common/init: DaguInitTable.{h,cpp} (Wave 4 W4-2).
#
# Four gates:
#   1. DaguInitTable.h compiles and links against DaguInitTable.o as plain C11;
#   2. init_table_test.cpp + DaguInitTable.cpp with -fsanitize=address,undefined and strict
#      -Wall -Wextra -Werror -fno-exceptions -fno-rtti;
#   3. macho_gate.py zero-ctor + required extern "C" export verification on DaguInitTable.o;
#   4. DaguInitTable.cpp syntax/compile check against the real XNU kernel headers
#      (IOPlatformExpert.cpo.json / compile_commands.json) when present under out/.
set -eu

HERE=$(cd "$(dirname "$0")" && pwd -P)
INIT_DIR=$(cd "$HERE/.." && pwd -P)
COMMON=$(cd "$INIT_DIR/.." && pwd -P)
DAGUPKG=$(cd "$COMMON/../../.." && pwd -P)
GATE="$DAGUPKG/scripts/dagu/macho_gate.py"
CXX=${CXX:-clang++}
CC=${CC:-clang}
OUT=${TMPDIR:-/tmp}/dagu-init-host-tests.$$
rm -rf "$OUT"
mkdir -p "$OUT"
trap 'rm -rf "$OUT"' EXIT INT TERM

if command -v xcrun >/dev/null 2>&1; then
    SDKROOT=$(xcrun --show-sdk-path)
    SYSROOT_FLAG="-isysroot $SDKROOT"
    CODESIGN_FLAG="-Wl,-adhoc_codesign"
else
    SYSROOT_FLAG=""
    CODESIGN_FLAG=""
fi

COMMON_FLAGS="-Wall -Wextra -Werror -fno-exceptions -fno-rtti -O1"
INCLUDES="-I$COMMON -I$INIT_DIR"

echo "== init: build DaguInitTable.o (-Wall -Wextra -Werror -fno-exceptions -fno-rtti)"
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG $COMMON_FLAGS -std=c++20 $INCLUDES \
    -c "$INIT_DIR/DaguInitTable.cpp" -o "$OUT/DaguInitTable.o"

echo "== init: DaguInitTable.h compiles and links as plain C11"
cat > "$OUT/c11_probe.c" <<'PROBE'
#include "DaguInitTable.h"

static UINT32 g_c11_order[2];
static UINT32 g_c11_idx;

static VOID c11_l0(VOID) { g_c11_order[g_c11_idx++] = 1u; }
static VOID c11_l6(VOID) { g_c11_order[g_c11_idx++] = 2u; }

int main(void)
{
    DaguInitEntry tbl[2];
    DaguInitRecord rec;

    tbl[0].name     = "c11.gpu";
    tbl[0].level    = DAGU_INIT_L6_LATE_GPU;
    tbl[0].priority = 10u;
    tbl[0].fn       = c11_l6;
    tbl[0].flags    = DAGU_INIT_FLAG_OPTIONAL;

    tbl[1].name     = "c11.core";
    tbl[1].level    = DAGU_INIT_L0_CORE;
    tbl[1].priority = 10u;
    tbl[1].fn       = c11_l0;
    tbl[1].flags    = DAGU_INIT_FLAG_NONE;

    dagu_init_reset_for_test();
    if (dagu_init_register_table(tbl, 2u) != TRUE) return 1;
    if (dagu_init_entry_count() != 2u) return 2;
    if (dagu_init_run_all() != 2u) return 3;
    if (g_c11_idx != 2u || g_c11_order[0] != 1u || g_c11_order[1] != 2u) return 4;
    if (dagu_init_has_run("c11.core") != TRUE) return 5;
    if (dagu_init_get_record(0u, &rec) != TRUE || rec.ran != TRUE) return 6;
    if (dagu_init_level_name(DAGU_INIT_L1_SOC) == NULL) return 7;
    return 0;
}
PROBE
# shellcheck disable=SC2086
$CC $SYSROOT_FLAG -Wall -Wextra -Werror -std=c11 $CODESIGN_FLAG $INCLUDES \
    "$OUT/c11_probe.c" "$OUT/DaguInitTable.o" -o "$OUT/c11-probe"
"$OUT/c11-probe"
echo "   c11 probe: PASS"

echo "== init: full host unit test suite with ASan+UBSan ($HERE/init_table_test.cpp)"
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG $COMMON_FLAGS -std=c++20 $CODESIGN_FLAG $INCLUDES \
    -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer \
    "$HERE/init_table_test.cpp" \
    "$INIT_DIR/DaguInitTable.cpp" \
    -o "$OUT/init-table-test"

if ! "$OUT/init-table-test" > "$OUT/suite.log" 2>&1; then
    cat "$OUT/suite.log"
    echo "init: $OUT/init-table-test FAILED" >&2
    exit 1
fi
cat "$OUT/suite.log"

CHECKS=$(grep -o '[0-9][0-9]* checks' "$OUT/suite.log" | tail -n 1 | cut -d' ' -f1)
if [ -z "$CHECKS" ]; then
    echo "init: init_table_test printed no check count" >&2
    exit 1
fi

echo "== init: macho_gate.py zero-ctor and extern \"C\" export check on DaguInitTable.o"
python3 - "$(dirname "$GATE")" "$OUT/DaguInitTable.o" <<'GATE'
import sys
from pathlib import Path

gate_dir, obj_path = sys.argv[1], Path(sys.argv[2])
sys.path.insert(0, gate_dir)
import macho_gate

macho_gate.assert_mod_init_slots(obj_path, 0)
macho_gate.assert_no_ctors(obj_path)
macho_gate.assert_required_symbols(obj_path, [
    "dagu_init_register",
    "dagu_init_register_table",
    "dagu_init_run_level",
    "dagu_init_run_range",
    "dagu_init_run_all",
    "dagu_init_entry_count",
    "dagu_init_get_record",
    "dagu_init_has_run",
    "dagu_init_level_name",
    "dagu_init_reset_for_test",
])
print("   macho_gate: PASS (0 __mod_init_func slots, 0 ctors, 10 C ABI exports intact)")
GATE

echo "== init: DaguInitTable.cpp against real XNU kernel headers (-DKERNEL)"
KERNEL_RESULT="SKIP (no XNU build record under $DAGUPKG/out)"
CPO_JSON=$(find "$DAGUPKG/out" -maxdepth 14 -name IOPlatformExpert.cpo.json 2>/dev/null |
               head -n 1 || true)
CC_JSON=""
if [ -z "$CPO_JSON" ]; then
    CC_JSON=$(find "$DAGUPKG/out" -maxdepth 12 -name compile_commands.json 2>/dev/null |
                  head -n 1 || true)
fi
if { [ -n "$CPO_JSON" ] || [ -n "$CC_JSON" ]; } && command -v python3 >/dev/null 2>&1; then
    if python3 - "$CPO_JSON" "$CC_JSON" "$INIT_DIR/DaguInitTable.cpp" "$COMMON" "$INIT_DIR" \
            "$OUT/DaguInitTable-kernel.o" "$OUT/kernel-compile.sh" <<'FLAGS'
import json
import os
import shlex
import sys

cpo_json, cc_json, src, common_dir, init_dir, out_obj, out_script = sys.argv[1:8]

record = None
tokens = None
if cpo_json:
    record = json.loads(open(cpo_json).read().strip().rstrip(","))
    tokens = list(record["arguments"])
elif cc_json:
    for entry in json.load(open(cc_json)):
        cmd = entry.get("command") or " ".join(entry.get("arguments") or [])
        if not cmd or not entry.get("file", "").endswith(".cpp"):
            continue
        if "-nostdlibinc" not in cmd or "KERNEL" not in cmd:
            continue
        record = entry
        if entry.get("arguments"):
            tokens = list(entry["arguments"])
        else:
            cmd = cmd.replace("CONFIG_NMBCLUSTERS=((1024 * 256) / MCLBYTES)",
                              "CONFIG_NMBCLUSTERS=1024")
            tokens = shlex.split(cmd)
        break

if record is None or tokens is None:
    sys.exit(3)

argv = []
index = 0
src_file = record.get("file", "")
while index < len(tokens):
    val = tokens[index]
    if val == src_file:
        argv.append(src)
    elif val == "-o":
        argv += ["-o", out_obj]
        index += 1
    elif val in ("-MF", "-MJ"):
        index += 1
    elif val == "-Xclang" and index + 1 < len(tokens) and tokens[index + 1].startswith("-W"):
        index += 1
    elif not val.startswith("-W") and val not in ("-MD", "-MP"):
        argv.append(val)
    index += 1

argv += [
    "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
    "-fno-exceptions", "-fno-rtti",
    "-I", common_dir, "-I", init_dir,
]

def quote(arg):
    return "'" + arg.replace("'", "'\\''") + "'"

workdir = record.get("directory") or os.getcwd()
with open(out_script, "w") as handle:
    handle.write("#!/bin/sh\ncd " + quote(workdir) + " || exit 1\n")
    handle.write("exec " + " ".join(quote(a) for a in argv) + "\n")
FLAGS
    then
        if sh "$OUT/kernel-compile.sh" > "$OUT/kernel.log" 2>&1; then
            WARNINGS=$(grep -c 'warning:' "$OUT/kernel.log" || true)
            ERRORS=$(grep -c 'error:' "$OUT/kernel.log" || true)
            if [ "$WARNINGS" != "0" ] || [ "$ERRORS" != "0" ]; then
                cat "$OUT/kernel.log"
                echo "init: kernel compile not clean (warnings=$WARNINGS errors=$ERRORS)" >&2
                exit 1
            fi
            python3 - "$(dirname "$GATE")" "$OUT/DaguInitTable-kernel.o" <<'KGATE'
import sys
from pathlib import Path
sys.path.insert(0, sys.argv[1])
import macho_gate
obj = Path(sys.argv[2])
macho_gate.assert_mod_init_slots(obj, 0)
macho_gate.assert_no_ctors(obj)
KGATE
            RECORD_NAME=$(basename "${CPO_JSON:-$CC_JSON}")
            KERNEL_RESULT="PASS (0 warnings, 0 errors, 0 kernel ctors; flags from $RECORD_NAME)"
        else
            cat "$OUT/kernel.log"
            echo "init: DaguInitTable.cpp failed against XNU kernel headers" >&2
            exit 1
        fi
    else
        KERNEL_RESULT="SKIP (no kernel C++ TU found in build records)"
    fi
fi
echo "   kernel headers: $KERNEL_RESULT"

echo "== init: all host test suites PASS ($CHECKS checks)"
echo "   static constructors: 0 (macho_gate)"
echo "   kernel headers:      $KERNEL_RESULT"

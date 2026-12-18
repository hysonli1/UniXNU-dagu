#!/bin/sh
# Host unit tests for package/drivers/Performance/thermal (no IOKit, no kernel, no device).
#
# What is checked here, all with -Wall -Wextra -Werror under -fsanitize=address,undefined:
#
#   1. tests/thermal_core_test.cpp -- DaguThermalCore.h (the pure weighted-skin formula, the
#      partial-sensor normalisation and weight>=500 gate, the conservative 1766/1978/670
#      fallback, every Gold/Prime/GPU rung with its trig/clr deadband, the strictStock GPU
#      triggers, and the TSENS chip hard ceilings incl. fail-safe latching) plus DaguThermal.h
#      linked against the REAL HwMonRegistry (package/core/Common/hwmonitor/core/HwMonRegistry.cpp)
#      -- exactly 4 "perf" slots with their paths/units/types/levels, DETAIL opened on the
#      "sensor" group, the six input reads incl. the 0.1 C -> mC battery conversion, the four
#      published values, the DETAIL mask gate, the seqlock caps cache, and fallback/recovery.
#      DaguThermal.cpp is linked as the real TU (not a copy); DebugUtil.cpp is built in its
#      DEBUGUTIL_HOSTED mode so the same DebugUtil v2 logging path compiles and links.
#
#   2. DaguThermal.cpp is type-checked with -fsyntax-only against the real XNU headers when a
#      kernel compile record exists under out/ (the W1-T3 approach: reuse the recorded XNU
#      compile command with -W* replaced by -Wall -Wextra -Werror), falling back to a host
#      -fsyntax-only check on a clean checkout with no out/ tree.
#
#   3. The same TU is compiled to a real object and scanned for static constructors
#      (__mod_init_func / __GLOBAL__sub_I_*) and forbidden raw console imports (_kprintf,
#      _IOLog -- logs must go through DebugUtil v2). The archive this lands in is force-loaded
#      into the kernel, so a static initializer there would run before the memory it touches is
#      set up.
#
# The script fails as soon as the suite fails, a sanitizer fires, or a gate trips, and prints the
# number of checks the suite actually ran.
set -eu

THERMAL=$(cd "$(dirname "$0")/.." && pwd -P)
PKG=$(cd "$THERMAL/../../.." && pwd -P)   # package/
REPO=$(cd "$PKG/.." && pwd -P)            # repo root
COMMON="$PKG/core/Common"
CXX=${CXX:-clang++}
OUT=${TMPDIR:-/tmp}/dagu-thermal-host-tests.$$
rm -rf "$OUT"
mkdir -p "$OUT"
trap 'rm -rf "$OUT"' EXIT INT TERM

# The SDK's headers on Darwin, asked for with xcrun (the toolchain the build chain uses).
SYSROOT_FLAG=
LINKFLAGS=
if [ "$(uname -s)" = "Darwin" ]; then
    # An unsigned ASan-instrumented Mach-O can hang on exec instead of failing loudly.
    LINKFLAGS="-Wl,-adhoc_codesign"
    if command -v xcrun >/dev/null 2>&1; then
        SDK=$(xcrun --show-sdk-path 2>/dev/null || true)
        if [ -n "$SDK" ]; then
            SYSROOT_FLAG="-isysroot $SDK"
        fi
    fi
fi

STRICT="-std=c++20 -Wall -Wextra -Werror -fno-exceptions -fno-rtti"
SAN="-fsanitize=address,undefined -fno-omit-frame-pointer -O1 -g"
INCS="-I$PKG -I$COMMON -I$THERMAL"
HOSTDEFS="-DHW_MONITOR_HOST_TEST -DDEBUGUTIL_HOSTED"

fail() {
    printf 'thermal: %s\n' "$*" >&2
    exit 1
}

echo "== thermal: core policy + real HWMonitor shell (4 perf slots, ASan/UBSan)"
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG $STRICT $SAN $INCS $HOSTDEFS $LINKFLAGS \
    "$THERMAL/tests/thermal_core_test.cpp" \
    "$COMMON/hwmonitor/core/HwMonRegistry.cpp" \
    "$THERMAL/DaguThermal.cpp" \
    "$COMMON/debug/DebugUtil.cpp" \
    -o "$OUT/thermal_core_test" ||
    fail "compile/link failed: thermal host suite"

if ! "$OUT/thermal_core_test" > "$OUT/suite.log" 2>&1; then
    cat "$OUT/suite.log"
    fail "thermal_core_test FAILED"
fi
cat "$OUT/suite.log"
count=$(grep -Eo '[0-9]+ checks' "$OUT/suite.log" | tail -n 1 | cut -d' ' -f1)
if [ -z "$count" ] || [ "$count" -lt 200 ]; then
    fail "the suite printed no plausible check count (got '$count')"
fi

echo "== thermal: DaguThermal.cpp kernel syntax check (-Wall -Wextra -Werror)"
CPO_JSON=$(find "$REPO/out" -maxdepth 12 -name IOPlatformExpert.cpo.json 2>/dev/null | head -n 1 || true)
if [ -n "$CPO_JSON" ] && command -v python3 >/dev/null 2>&1; then
    python3 - "$CPO_JSON" "$REPO" "$THERMAL" "$OUT" <<'PY'
import json
import pathlib
import subprocess
import sys

cpo_path, repo_str, thermal_str, out_str = sys.argv[1:5]
rec = json.loads(pathlib.Path(cpo_path).read_text().strip().rstrip(","))
repo = pathlib.Path(repo_str)
thermal = pathlib.Path(thermal_str)
out = pathlib.Path(out_str)

flags = ["-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter", "-fno-exceptions", "-fno-rtti"]
includes = ["-I", str(repo / "package"), "-I", str(repo / "package/core/Common"), "-I", str(thermal)]

values = rec["arguments"]
cmd, i = [], 0
while i < len(values):
    v = values[i]
    if v == rec["file"]:
        cmd.append(str(thermal / "DaguThermal.cpp"))
    elif v in ("-MF", "-MJ"):
        i += 1
    elif v == "-Xclang" and i + 1 < len(values) and values[i + 1].startswith("-W"):
        i += 1
    elif not v.startswith("-W") and v not in ("-MD", "-MP"):
        cmd.append(v)
    i += 1
cmd += flags + includes

# Drop -c and the -o pair, then ask for a syntax-only pass.
syntax_cmd, i = [], 0
while i < len(cmd):
    if cmd[i] == "-o":
        i += 2
        continue
    if cmd[i] == "-c":
        i += 1
        continue
    syntax_cmd.append(cmd[i])
    i += 1
syntax_cmd.append("-fsyntax-only")

r = subprocess.run(syntax_cmd, cwd=rec["directory"], capture_output=True, text=True)
if r.returncode != 0 or "warning:" in (r.stdout + r.stderr):
    sys.stderr.write("thermal: DaguThermal.cpp XNU syntax check failed:\n" + r.stdout + r.stderr)
    sys.exit(1)
PY
    echo "thermal: DaguThermal.cpp type-checks against real XNU headers (via $CPO_JSON)"
else
    # Fallback for a clean checkout without an XNU build under out/: no XNU header is included
    # by this TU (types.h + DebugUtil.h + HWMonitor.h only), so a strict host syntax check still
    # exercises every declaration it uses.
    # shellcheck disable=SC2086
    $CXX $SYSROOT_FLAG $STRICT -Wno-unused-parameter -fsyntax-only $INCS "$THERMAL/DaguThermal.cpp" ||
        fail "fallback syntax check failed: DaguThermal.cpp"
    echo "thermal: DaguThermal.cpp type-checks (no XNU compile record under out/; host syntax check)"
fi

echo "== thermal: no static constructor, no raw console logging"
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG $STRICT $HOSTDEFS $INCS -O2 -c "$THERMAL/DaguThermal.cpp" \
    -o "$OUT/DaguThermal.o" ||
    fail "object compile failed: DaguThermal.cpp"

if command -v nm >/dev/null 2>&1; then
    CTORS=$(nm -m "$OUT/DaguThermal.o" 2>/dev/null | grep -c '__mod_init_func' || true)
    GLOBALS=$(nm "$OUT/DaguThermal.o" 2>/dev/null | grep -c '__GLOBAL__sub_I_' || true)
else
    fail "nm not found; cannot scan the object for static constructors"
fi
if [ "$CTORS" -ne 0 ] || [ "$GLOBALS" -ne 0 ]; then
    fail "DaguThermal.o carries a static constructor (__mod_init_func=$CTORS __GLOBAL__sub_I_=$GLOBALS)"
fi
echo "   zero-ctor: PASS (0 __mod_init_func slots, 0 __GLOBAL__sub_I_* symbols)"

if command -v nm >/dev/null 2>&1; then
    if nm -u "$OUT/DaguThermal.o" 2>/dev/null | grep -Eq '[[:space:]]_(kprintf|IOLog)$'; then
        nm -u "$OUT/DaguThermal.o" | grep -E '[[:space:]]_(kprintf|IOLog)$' >&2
        fail "DaguThermal.o imports raw console logging; use DebugUtil v2"
    fi
fi
echo "   logging: PASS (no kprintf/IOLog import; DebugUtil v2 only)"

# The core header must stay free of IOKit/XNU includes so the host suite proves it is pure.
if grep -n '#include[[:space:]]*[<"]IOKit\|#include[[:space:]]*[<"]kern\|#include[[:space:]]*[<"]mach\|#include[[:space:]]*[<"]pexpert' \
        "$THERMAL/DaguThermalCore.h" "$THERMAL/DaguThermal.h" "$THERMAL/DaguThermal.cpp"; then
    fail "thermal headers/TU must not include IOKit, kern, mach or pexpert"
fi
echo "   purity: PASS (no IOKit/kern/mach/pexpert includes)"

echo "== thermal: all host tests PASS ($count checks, kernel syntax checked, ctor-free)"

#!/bin/sh
# Host unit tests for package/soc/Qcom/smmu:
#   - IoSmmuPgtable.{h,cpp}: ARMv8 4K 3-level LPAE Stage-1 page-table format, engine & auditor (W3-1)
#   - QcomAppsSmmu.{h,cpp}: single-authority SM8250 Apps SMMU (0x15000000) controller (W3-2)
#
# Steps:
#   1. Compile & run tests/pgtable_test.cpp (ASan + UBSan).
#   2. Compile & run tests/apps_smmu_test.cpp linked against QcomAppsSmmu.cpp + DaguMmio.cpp
#      (ASan + UBSan).
#   3. Compile IoSmmuPgtable.cpp and QcomAppsSmmu.cpp uninstrumented in both -std=c++17 and
#      -std=gnu++2b with -Wall -Wextra -Werror -fno-exceptions -fno-rtti and gate 0 static
#      constructors via scripts/dagu/macho_gate.py + exported symbol checks.
#   4. Syntax-check QcomAppsSmmu.cpp and IoSmmuPgtable.cpp against the real XNU kernel headers
#      (-DKERNEL, -fsyntax-only, 0 warnings / 0 errors) when a build record exists.
set -eu

HERE=$(cd "$(dirname "$0")" && pwd -P)
SMMU=$(cd "$HERE/.." && pwd -P)
QCOM=$(cd "$SMMU/.." && pwd -P)
PACKAGE=$(cd "$QCOM/../.." && pwd -P)
COMMON=$(cd "$PACKAGE/core/Common" && pwd -P)
MMIO="$COMMON/mmio"
DAGUPKG=$(cd "$PACKAGE/.." && pwd -P)
GATE="$DAGUPKG/scripts/dagu/macho_gate.py"
CXX=${CXX:-clang++}
OUT=${TMPDIR:-/tmp}/dagu-qcom-smmu-host-tests.$$
rm -rf "$OUT"
mkdir -p "$OUT"
trap 'rm -rf "$OUT"' EXIT INT TERM

CODESIGN_FLAG=""
SYSROOT_FLAG=""
if command -v xcrun >/dev/null 2>&1; then
    SDKROOT=$(xcrun --show-sdk-path)
    SYSROOT_FLAG="-isysroot $SDKROOT"
    CODESIGN_FLAG="-Wl,-adhoc_codesign"
fi

INCS="-I$COMMON -I$MMIO -I$SMMU -I$PACKAGE"
SANITIZE_FLAGS="-Wall -Wextra -Werror -fno-exceptions -fno-rtti -fsanitize=address,undefined -fno-omit-frame-pointer -O1"

echo "== smmu: build & run pgtable_test (ASan + UBSan)"
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG $SANITIZE_FLAGS -std=gnu++2b $CODESIGN_FLAG \
    $INCS \
    "$HERE/pgtable_test.cpp" \
    "$SMMU/IoSmmuPgtable.cpp" \
    -o "$OUT/pgtable-test"

if ! "$OUT/pgtable-test" > "$OUT/pgtable.log" 2>&1; then
    cat "$OUT/pgtable.log"
    echo "smmu: $OUT/pgtable-test FAILED" >&2
    exit 1
fi
cat "$OUT/pgtable.log"

PGTABLE_CHECKS=$(grep -o '[0-9][0-9]* checks' "$OUT/pgtable.log" | tail -n 1 | cut -d' ' -f1)
if [ -z "$PGTABLE_CHECKS" ]; then
    echo "smmu: pgtable_test printed no check count" >&2
    exit 1
fi

echo "== smmu: build & run apps_smmu_test (ASan + UBSan)"
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG $SANITIZE_FLAGS -std=gnu++2b $CODESIGN_FLAG \
    $INCS \
    "$HERE/apps_smmu_test.cpp" \
    "$SMMU/QcomAppsSmmu.cpp" \
    "$MMIO/DaguMmio.cpp" \
    -o "$OUT/apps-smmu-test"

if ! "$OUT/apps-smmu-test" > "$OUT/apps_smmu.log" 2>&1; then
    cat "$OUT/apps_smmu.log"
    echo "smmu: $OUT/apps-smmu-test FAILED" >&2
    exit 1
fi
cat "$OUT/apps_smmu.log"

APPS_CHECKS=$(grep -o '[0-9][0-9]* checks' "$OUT/apps_smmu.log" | tail -n 1 | cut -d' ' -f1)
if [ -z "$APPS_CHECKS" ]; then
    echo "smmu: apps_smmu_test printed no check count" >&2
    exit 1
fi

echo "== smmu: compile-check IoSmmuPgtable.cpp & QcomAppsSmmu.cpp (C++17 & gnu++2b) + macho_gate zero-ctor gate"
# Uninstrumented kernel-style builds: ASan injects its own __mod_init_func constructor.
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG -Wall -Wextra -Werror -fno-exceptions -fno-rtti -O2 -std=c++17 \
    $INCS -c "$SMMU/IoSmmuPgtable.cpp" -o "$OUT/IoSmmuPgtable-cpp17.o"
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG -Wall -Wextra -Werror -fno-exceptions -fno-rtti -O2 -std=gnu++2b \
    $INCS -c "$SMMU/IoSmmuPgtable.cpp" -o "$OUT/IoSmmuPgtable.o"
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG -Wall -Wextra -Werror -fno-exceptions -fno-rtti -O2 -std=c++17 \
    $INCS -c "$SMMU/QcomAppsSmmu.cpp" -o "$OUT/QcomAppsSmmu-cpp17.o"
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG -Wall -Wextra -Werror -fno-exceptions -fno-rtti -O2 -std=gnu++2b \
    $INCS -c "$SMMU/QcomAppsSmmu.cpp" -o "$OUT/QcomAppsSmmu.o"

python3 - "$(dirname "$GATE")" \
    "$OUT/IoSmmuPgtable.o" "$OUT/IoSmmuPgtable-cpp17.o" \
    "$OUT/QcomAppsSmmu.o" "$OUT/QcomAppsSmmu-cpp17.o" <<'GATE'
import sys
from pathlib import Path

gate_dir = sys.argv[1]
sys.path.insert(0, gate_dir)
import macho_gate

pgtable_objs = [Path(sys.argv[2]), Path(sys.argv[3])]
apps_objs = [Path(sys.argv[4]), Path(sys.argv[5])]

for obj in pgtable_objs:
    macho_gate.assert_mod_init_slots(obj, 0)
    macho_gate.assert_no_ctors(obj)
    syms = "\n".join(sorted(macho_gate.defined_symbols(obj)))
    for required in ("IoSmmuPgtable", "IoSmmuAudit", "IoSmmuStatusName"):
        if required not in syms:
            raise SystemExit(f"smmu: {obj.name} missing required symbol fragment {required}")

for obj in apps_objs:
    macho_gate.assert_mod_init_slots(obj, 0)
    macho_gate.assert_no_ctors(obj)
    syms = "\n".join(sorted(macho_gate.defined_symbols(obj)))
    for required in (
        "QcomAppsSmmu",
        "Adopt",
        "AttachBypass",
        "DetachBypass",
        "CreateTranslateDomain",
        "DestroyTranslateDomain",
        "InvalidateDomainTlb",
        "InvalidateDomainIova",
        "ReadFaultDiag",
        "ClearFault",
        "GetGeometry",
        "ReadSnapshot",
        "ReadReg32",
        "QcomSmmuStatusName",
    ):
        if required not in syms:
            raise SystemExit(f"smmu: {obj.name} missing required symbol fragment {required}")

print("   macho_gate: PASS (0 __mod_init_func slots, 0 static constructors on IoSmmuPgtable.o & QcomAppsSmmu.o)")
GATE

echo "== smmu: syntax-check against real XNU kernel headers (-DKERNEL, -fsyntax-only)"
KERNEL_RESULT="SKIP (no XNU build record under $DAGUPKG/out)"
RECORD_JSON=$(find "$DAGUPKG/out" -maxdepth 12 -name IOPlatformExpert.cpo.json 2>/dev/null |
                  head -n 1 || true)
if [ -n "$RECORD_JSON" ] && command -v python3 >/dev/null 2>&1; then
    if python3 - "$RECORD_JSON" "$COMMON" "$MMIO" "$SMMU" "$PACKAGE" "$CXX" \
            "$SMMU/IoSmmuPgtable.cpp" "$SMMU/QcomAppsSmmu.cpp" \
            "$OUT/kernel-syntax-check.sh" <<'FLAGS'
import json
import shlex
import sys
from pathlib import Path

record_json, common_dir, mmio_dir, smmu_dir, package_dir, cxx, src1, src2, out_script = sys.argv[1:10]
record = json.loads(Path(record_json).read_text().strip().rstrip(","))
tokens = record.get("arguments") or shlex.split(record.get("command") or "")
cwd = record.get("directory") or "."

DROP_WITH_ARG = ("-o", "-c", "-MF", "-MJ", "-Xclang", "-mlinker-version")
DROP_ALONE = ("--driver-mode=g++", "-Weverything", "-O2", "-momit-leaf-frame-pointer")
DROP_PREFIX = ("-W", "-fsanitize", "-g", "-fmerge-all-constants", "-ftrivial",
               "-fsigned-bitfields", "-fno-c++-static-destructors")

base = [cxx]
index = 1
while index < len(tokens):
    token = tokens[index]
    if token in DROP_WITH_ARG:
        index += 2
        continue
    if token == record.get("file") or token.endswith(".cpp") or token.endswith(".cpo") or token in DROP_ALONE:
        index += 1
        continue
    if token.startswith(DROP_PREFIX):
        index += 1
        continue
    base.append(token)
    index += 1

base += [
    "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
    "-Wno-incompatible-sysroot",
    "-iquote", common_dir,
    "-iquote", mmio_dir,
    "-iquote", smmu_dir,
    "-iquote", package_dir,
    "-fsyntax-only",
]

def quote(arg):
    return "'" + arg.replace("'", "'\\''") + "'"

with open(out_script, "w") as handle:
    handle.write("#!/bin/sh\nset -eu\n")
    handle.write("cd " + quote(cwd) + "\n")
    for src in (src1, src2):
        handle.write(" ".join(quote(arg) for arg in (base + [src])) + "\n")
FLAGS
    then
        if sh "$OUT/kernel-syntax-check.sh" > "$OUT/kernel.log" 2>&1; then
            WARNINGS=$(grep -c 'warning:' "$OUT/kernel.log" || true)
            ERRORS=$(grep -c 'error:' "$OUT/kernel.log" || true)
            if [ "$WARNINGS" != "0" ] || [ "$ERRORS" != "0" ]; then
                cat "$OUT/kernel.log"
                echo "smmu: kernel syntax check not clean (warnings=$WARNINGS errors=$ERRORS)" >&2
                exit 1
            fi
            KERNEL_RESULT="PASS (0 warnings, 0 errors; flags from $RECORD_JSON)"
        else
            cat "$OUT/kernel.log"
            echo "smmu: kernel header syntax check FAILED" >&2
            exit 1
        fi
    fi
fi
echo "   kernel headers: $KERNEL_RESULT"

TOTAL_CHECKS=$((PGTABLE_CHECKS + APPS_CHECKS))
echo "== qcom/smmu: all host tests PASS (pgtable=$PGTABLE_CHECKS + apps_smmu=$APPS_CHECKS = $TOTAL_CHECKS checks, zero-ctor gate clean)"

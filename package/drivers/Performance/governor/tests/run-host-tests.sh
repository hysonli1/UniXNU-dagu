#!/bin/sh
# Host unit tests for package/drivers/Performance/governor (no IOKit, no kernel, no device).
#
# What this gate checks:
#   1. source hygiene: the pure core/header/driver use types.h spellings (no naked uint*_t /
#      size_t), the debug v2 LOG_* family (no kprintf / legacy LOG_S_*);
#   2. dvfs_core_test.cpp: the full DVFS policy state machine -- idle decay, immediate ramp-up
#      (55% utilization target), >= 70% hispeed, 1.5 s touch floor and expiry, thermal hard
#      clamp, conservative fallback, 50 MHz dead band and the never-above-2842 MHz invariant -- compiled with
#      -Wall -Wextra -Werror + ASan/UBSan;
#   3. zero static constructors: -Wglobal-constructors/-Wexit-time-destructors on the test TU,
#      an nm check for __GLOBAL__sub_I_ / __mod_init_func, and a self-test TU proving that the
#      detector really fires.
set -eu

GOV=$(cd "$(dirname "$0")/.." && pwd -P)
PKG=$(cd "$GOV/../../.." && pwd -P) # package/: "core/Common/types.h" resolves from here
CXX=${CXX:-clang++}
OUT=${TMPDIR:-/tmp}/dagu-cpu-dvfs-host-tests.$$
rm -rf "$OUT"
mkdir -p "$OUT"
trap 'rm -rf "$OUT"' EXIT INT TERM

SYSROOT_FLAG=
if [ "$(uname -s)" = "Darwin" ] && command -v xcrun >/dev/null 2>&1; then
    SDK=$(xcrun --show-sdk-path 2>/dev/null || true)
    if [ -n "$SDK" ]; then
        SYSROOT_FLAG="-isysroot $SDK"
    fi
fi

# Same flags as the kernel TU plus the host policies the other driver test gates use.
COMMON_FLAGS="-std=c++20 -Wall -Wextra -Werror -Wdeprecated-enum-compare-conditional \
-Wglobal-constructors -Wexit-time-destructors -fno-exceptions -fno-rtti \
-fsanitize=address,undefined -fno-omit-frame-pointer -g"
INCS="-I$PKG -I$PKG/core/Common -I$GOV"

LINKFLAGS=""
if [ "$(uname -s)" = "Darwin" ]; then
    # An unsigned ASan-instrumented Mach-O can hang on exec instead of failing loudly.
    LINKFLAGS="-Wl,-adhoc_codesign"
fi

fail() {
    printf 'governor: %s\n' "$*" >&2
    exit 1
}

cd "$GOV"

# ---------------------------------------------------------------------------------------------
# 1. Source hygiene gates (AGENTS.md 3.1: types.h types, debug v2 only, pure core self-contained).
# ---------------------------------------------------------------------------------------------
for f in DaguCpuDvfsCore.h DaguCpuDvfs.h DaguCpuDvfs.cpp; do
    [ -f "$f" ] || fail "missing source: $f"
done

bad=$(grep -nE '\bkprintf\b|LOG_S_|(^|[^A-Za-z0-9_])(u?int(8|16|32|64)_t|size_t)([^A-Za-z0-9_]|$)' \
      DaguCpuDvfsCore.h DaguCpuDvfs.h DaguCpuDvfs.cpp || true)
if [ -n "$bad" ]; then
    printf '%s\n' "$bad" >&2
    fail "banned token in governor sources (use types.h types + debug v2 LOG_*)"
fi
if ! grep -q '#include "types.h"' DaguCpuDvfsCore.h; then
    fail "DaguCpuDvfsCore.h must include types.h"
fi
if grep -nE '#include *[<"](IOKit|mach|kern|pexpert|.*DaguThermal)' DaguCpuDvfsCore.h; then
    fail "DaguCpuDvfsCore.h must stay pure (no IOKit/XNU/Thermal include)"
fi
echo "== governor: source hygiene clean (types.h, debug v2, pure core)"

# ---------------------------------------------------------------------------------------------
# 2. Compile the test TU (header-only core is inline in it) with -Werror + ASan/UBSan.
# ---------------------------------------------------------------------------------------------
# shellcheck disable=SC2086
$CXX $COMMON_FLAGS $SYSROOT_FLAG $INCS -O1 \
    -c tests/dvfs_core_test.cpp -o "$OUT/dvfs_core_test.o" ||
    fail "compile failed: tests/dvfs_core_test.cpp"

# ---------------------------------------------------------------------------------------------
# 3. Zero static constructors: nm gate + compiler gate + detector self-test.
# ---------------------------------------------------------------------------------------------
ctors=$(nm -pa "$OUT/dvfs_core_test.o" 2>/dev/null \
        | grep -E '__GLOBAL__sub_I_|__mod_init_func|_GLOBAL__I_' || true)
if [ -n "$ctors" ]; then
    printf '%s\n' "$ctors" >&2
    fail "dvfs_core_test.o emits static constructors (__GLOBAL__sub_I_/__mod_init_func)"
fi

cat > "$OUT/ctor-selftest.cpp" <<'EOF'
/* Self-test: this TU must have a dynamic initializer, proving the detector fires. */
struct DvfsCtorProbe {
    DvfsCtorProbe();
    int value;
};
DvfsCtorProbe::DvfsCtorProbe() : value(7) {}
DvfsCtorProbe gDvfsCtorProbe;
int DvfsCtorSelfTest(void) { return gDvfsCtorProbe.value; }
EOF
# shellcheck disable=SC2086
$CXX -std=c++20 -fno-exceptions -fno-rtti $SYSROOT_FLAG -c "$OUT/ctor-selftest.cpp" \
    -o "$OUT/ctor-selftest.o" || fail "ctor self-test compile failed"
if ! nm -pa "$OUT/ctor-selftest.o" 2>/dev/null \
        | grep -qE '__GLOBAL__sub_I_|__mod_init_func|_GLOBAL__I_'; then
    fail "static-ctor gate self-test failed: a TU with a dynamic initializer was not detected"
fi
echo "== governor: static-ctor gate clean (0 ctors; self-test OK)"

# ---------------------------------------------------------------------------------------------
# 4. Link + run.
# ---------------------------------------------------------------------------------------------
# shellcheck disable=SC2086
$CXX $COMMON_FLAGS $SYSROOT_FLAG "$OUT/dvfs_core_test.o" $LINKFLAGS \
    -o "$OUT/dvfs_core_test" || fail "link failed: dvfs_core_test"

if ! "$OUT/dvfs_core_test" > "$OUT/suite.log" 2>&1; then
    cat "$OUT/suite.log"
    fail "dvfs_core_test FAILED"
fi
cat "$OUT/suite.log"

count=$(grep -o '[0-9][0-9]* checks' "$OUT/suite.log" | tail -n 1 | cut -d' ' -f1)
if [ -z "$count" ] || [ "$count" -lt 500 ]; then
    fail "the suite printed no plausible check count (got '$count')"
fi

echo "== governor: PASS ($count checks; ASan/UBSan clean, 0 static ctors)"
exit 0

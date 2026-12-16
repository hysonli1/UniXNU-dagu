#!/bin/sh
# package/core/Common/hwmonitor/tests/run-host-tests.sh —— HWMonitor v3 host 侧门禁
#
# 四件事，全部在 host 上跑通（不需要设备、不需要 IOKit/XNU 头）：
#   1. 用交付契约的旗标（C++20 / -Wall -Wextra -Werror / -Wdeprecated-enum-compare-conditional）
#      编译 hwmonitor 的每一个可 host 编译的 TU（core/ export/ providers/ hud/）；
#   2. 对每个 .o 做 **0 静态构造器** 门禁（nm 的 __GLOBAL__sub_I_* / __mod_init_func /
#      _GLOBAL__I_），并额外用 scripts/dagu/macho_gate.py 的 Mach-O 段表门禁复核
#      （__mod_init_func 槽数必须为 0；工具在位才跑，不在位如实说明）；
#      同时用一个"故意带动态初始化"的 TU 自检探针证明检测器真的会响；
#   3. 编译并运行 tests/test_hwmonitor.cpp（全功能，含句柄/generation/新鲜度/命令族）；
#   4. 编译并运行 tests/test_hwmonitor_mt.cpp（真多线程：4 读 + 2 写 + 1 注册 churn）。
#
# 用法：直接执行本脚本（可从任意目录调用）。
set -eu

MON=$(cd "$(dirname "$0")/.." && pwd -P)
PKG=$(cd "$MON/.." && pwd -P) # package/core/Common：让 "types.h" 与 "hwmonitor/..." 都能解析
DAGUPKG=$(cd "$PKG/../../.." && pwd -P) # UniXNU-dagu
GATE="$DAGUPKG/scripts/dagu/macho_gate.py"
CXX=${CXX:-clang++}
OUT=${TMPDIR:-/tmp}/hwmonitor-host-tests.$$
rm -rf "$OUT"
mkdir -p "$OUT"
trap 'rm -rf "$OUT"' EXIT INT TERM

# macOS host：用当前 SDK，避免 libc++ 头与命令行工具链版本错配。
SYSROOT_FLAGS=""
if [ "$(uname -s)" = "Darwin" ]; then
    SDK=$(xcrun --show-sdk-path 2>/dev/null || true)
    [ -n "$SDK" ] && SYSROOT_FLAGS="-isysroot $SDK"
fi

# C++20 + 用户要求的枚举比较告警，全部 -Werror。
CXXFLAGS="-std=c++20 -fno-exceptions -fno-rtti -Wall -Wextra -Werror -Wdeprecated-enum-compare-conditional"
INCS="-I$PKG"
HOST="-DHW_MONITOR_HOST_TEST"

# hwmonitor 的 TU 清单（新增文件请加在这里：门禁才会覆盖到）。
SOURCES="core/HwMonRegistry.cpp core/KlogRing.cpp core/HwMonLogHub.cpp \
export/HwMonConsole.cpp export/HwMonSysctl.cpp providers/HwMonSysProviders.cpp \
hud/DaguHud.cpp"

fail() {
    printf 'run-host-tests: %s\n' "$*" >&2
    exit 1
}

note() {
    printf 'run-host-tests: %s\n' "$*"
}

cd "$MON"
note "hwmonitor=$MON"
note "cxx=$CXX ($CXXFLAGS)"

# ---------------------------------------------------------------------------
# 0. 命名门禁：新模块里不许残留旧 v2 符号/宏（旧目录已删除，靠这条防回潮）
# ---------------------------------------------------------------------------
if grep -rn 'dagu_mon\|DAGU_MON\|DaguMon' \
        --include='*.h' --include='*.c' --include='*.cpp' --include='*.mm' "$MON" >/dev/null 2>&1; then
    grep -rn 'dagu_mon\|DAGU_MON\|DaguMon' \
        --include='*.h' --include='*.c' --include='*.cpp' --include='*.mm' "$MON" >&2 || true
    fail "legacy DaguMonitor names under hwmonitor/ (must be hw_mon_/HW_MON_/HwMon*)"
fi
note "naming gate: no legacy dagu_mon/DAGU_MON/DaguMon tokens under hwmonitor/"

# ---------------------------------------------------------------------------
# 1. 编译 + 0 静态构造器门禁
# ---------------------------------------------------------------------------
OBJECTS=""
for src in $SOURCES; do
    [ -f "$src" ] || fail "missing source: $src"
    obj="$OUT/$(basename "$src" .cpp).o"
    # shellcheck disable=SC2086
    $CXX $CXXFLAGS $SYSROOT_FLAGS $INCS $HOST -c "$src" -o "$obj" ||
        fail "compile failed: $src"
    ctors=$(nm -pa "$obj" 2>/dev/null | grep -E '__GLOBAL__sub_I_|__mod_init_func|_GLOBAL__I_' || true)
    if [ -n "$ctors" ]; then
        printf '%s\n' "$ctors" >&2
        fail "$src emits static constructors; core must stay POD + .bss"
    fi
    note "static-ctor gate: $(basename "$src") clean"
    OBJECTS="$OBJECTS $obj"
done

# Mach-O 段表复核：nm 看不到 __mod_init_func 的段名，这里从 section table 直接数槽数。
if [ -f "$GATE" ] && command -v python3 >/dev/null 2>&1; then
    for obj in $OBJECTS; do
        slots=$(python3 "$GATE" --slots "$obj") || fail "macho_gate --slots failed: $obj"
        [ "$slots" = "0" ] || fail "$(basename "$obj") has $slots __mod_init_func slot(s), want 0"
        syms=$(python3 "$GATE" --ctors "$obj") || fail "macho_gate --ctors failed: $obj"
        if [ "$syms" != "no static constructors" ]; then
            printf '%s\n' "$syms" >&2
            fail "$(basename "$obj") has static constructors (macho_gate)"
        fi
    done
    note "macho_gate: 0 __mod_init_func slots and 0 ctors in all $(echo $SOURCES | wc -w | tr -d ' ') objects"
else
    note "macho_gate: skipped (tool not present at $GATE)"
fi

# 探针自检：没有它，"干净"也可能只是 grep 写错了。
cat > "$OUT/ctor-selftest.cpp" <<'EOF'
/* 自检：volatile 读参与初值 => 一定有动态初始化。 */
static volatile int g_seed = 1;
namespace { int g_sentinel = g_seed + 1; }
int HwMonCtorSelfTestValue() { return g_sentinel; }
EOF
# shellcheck disable=SC2086
$CXX $CXXFLAGS $SYSROOT_FLAGS -c "$OUT/ctor-selftest.cpp" -o "$OUT/ctor-selftest.o"
if ! nm -pa "$OUT/ctor-selftest.o" 2>/dev/null | grep -qE '__GLOBAL__sub_I_|__mod_init_func'; then
    fail "static-ctor gate self-test failed: a TU with a dynamic initializer was not detected"
fi
note "static-ctor gate: self-test OK (detector really fires)"

# ---------------------------------------------------------------------------
# 2. 单测：编译 + 链接 + 运行
# ---------------------------------------------------------------------------
LINKFLAGS=""
if [ "$(uname -s)" = "Darwin" ]; then
    # host 上刚链出来的 Mach-O 没有代码签名时 exec 会挂住（不是报错），加 ad-hoc 签名。
    LINKFLAGS="-Wl,-adhoc_codesign"
fi

# shellcheck disable=SC2086
$CXX $CXXFLAGS $SYSROOT_FLAGS $INCS $HOST -c tests/test_hwmonitor.cpp \
    -o "$OUT/test_hwmonitor.o" || fail "compile failed: tests/test_hwmonitor.cpp"
# shellcheck disable=SC2086
$CXX "$OUT/test_hwmonitor.o" $OBJECTS $LINKFLAGS -o "$OUT/test_hwmonitor" ||
    fail "link failed: tests/test_hwmonitor.cpp"
"$OUT/test_hwmonitor" || fail "test_hwmonitor failed"

# ---------------------------------------------------------------------------
# 3. 多线程并发压测：4 读 + 2 写 + 1 register/unregister churn
# ---------------------------------------------------------------------------
# shellcheck disable=SC2086
$CXX $CXXFLAGS $SYSROOT_FLAGS $INCS $HOST -pthread -c tests/test_hwmonitor_mt.cpp \
    -o "$OUT/test_hwmonitor_mt.o" || fail "compile failed: tests/test_hwmonitor_mt.cpp"
# shellcheck disable=SC2086
$CXX "$OUT/test_hwmonitor_mt.o" $OBJECTS $LINKFLAGS -pthread -o "$OUT/test_hwmonitor_mt" ||
    fail "link failed: tests/test_hwmonitor_mt.cpp"
"$OUT/test_hwmonitor_mt" || fail "test_hwmonitor_mt failed"

note "hwmonitor host tests: ok (2 suites, $(echo $SOURCES | wc -w | tr -d ' ') TUs gated, 0 static ctors, MT stress clean)"
exit 0

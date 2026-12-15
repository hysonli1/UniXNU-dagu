#!/bin/sh
# package/common/monitor/tests/run-host-tests.sh —— DaguMonitor v2 host 侧门禁
#
# 三件事，全部在 host 上跑通（不需要设备、不需要 IOKit/XNU 头）：
#   1. 用交付契约的旗标（C++20 / -Wall -Wextra -Werror / -Wdeprecated-enum-compare-conditional）
#      编译 monitor 的每一个可 host 编译的 TU（core/ export/ providers/ hud/）；
#   2. 对每个 .o 做 **0 静态构造器** 门禁（__GLOBAL__sub_I_* / __mod_init_func / _GLOBAL__I_），
#      并用一个"故意带动态初始化"的 TU 自检探针真的会响；
#   3. 编译并运行 tests/test_dagu_monitor.cpp（节点/Klog/日志中心/控制台/HUD）。
#
# 用法：直接执行本脚本（可从任意目录调用）。
set -eu

MON=$(cd "$(dirname "$0")/.." && pwd -P)
PKG=$(cd "$MON/.." && pwd -P) # package/common：让 "types.h" 与 "monitor/..." 都能解析
CXX=${CXX:-clang++}
OUT=${TMPDIR:-/tmp}/dagu-monitor-host-tests.$$
rm -rf "$OUT"
mkdir -p "$OUT"
trap 'rm -rf "$OUT"' EXIT INT TERM

# C++20 + 用户要求的枚举比较告警，全部 -Werror。
CXXFLAGS="-std=c++20 -fno-exceptions -fno-rtti -Wall -Wextra -Werror -Wdeprecated-enum-compare-conditional"
INCS="-I$PKG"
HOST="-DDAGU_MONITOR_HOST_TEST"

# monitor 的 TU 清单（新增文件请加在这里：门禁才会覆盖到）。
SOURCES="core/DaguNodeRegistry.cpp core/KlogRing.cpp core/DaguLogHub.cpp \
export/DaguMonConsole.cpp export/DaguDiagSysctl.cpp providers/DaguSysProviders.cpp \
hud/DaguHud.cpp"

fail() {
    printf 'run-host-tests: %s\n' "$*" >&2
    exit 1
}

note() {
    printf 'run-host-tests: %s\n' "$*"
}

cd "$MON"
note "monitor=$MON"
note "cxx=$CXX ($CXXFLAGS)"

# ---------------------------------------------------------------------------
# 1. 编译 + 0 静态构造器门禁
# ---------------------------------------------------------------------------
OBJECTS=""
for src in $SOURCES; do
    [ -f "$src" ] || fail "missing source: $src"
    obj="$OUT/$(basename "$src" .cpp).o"
    $CXX $CXXFLAGS $INCS $HOST -c "$src" -o "$obj" ||
        fail "compile failed: $src"
    ctors=$(nm -pa "$obj" 2>/dev/null | grep -E '__GLOBAL__sub_I_|__mod_init_func|_GLOBAL__I_' || true)
    if [ -n "$ctors" ]; then
        printf '%s\n' "$ctors" >&2
        fail "$src emits static constructors; core must stay POD + .bss"
    fi
    note "static-ctor gate: $(basename "$src") clean"
    OBJECTS="$OBJECTS $obj"
done

# 探针自检：没有它，"干净"也可能只是 grep 写错了。
cat > "$OUT/ctor-selftest.cpp" <<'EOF'
/* 自检：volatile 读参与初值 => 一定有动态初始化。 */
static volatile int g_seed = 1;
namespace { int g_sentinel = g_seed + 1; }
int MonitorCtorSelfTestValue() { return g_sentinel; }
EOF
$CXX $CXXFLAGS -c "$OUT/ctor-selftest.cpp" -o "$OUT/ctor-selftest.o"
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

$CXX $CXXFLAGS $INCS $HOST -c tests/test_dagu_monitor.cpp -o "$OUT/test_dagu_monitor.o" ||
    fail "compile failed: tests/test_dagu_monitor.cpp"
$CXX "$OUT/test_dagu_monitor.o" $OBJECTS $LINKFLAGS -o "$OUT/test_dagu_monitor" ||
    fail "link failed: tests/test_dagu_monitor.cpp"

"$OUT/test_dagu_monitor" || fail "test_dagu_monitor failed"

note "monitor host tests: ok (1 suite, $(echo $SOURCES | wc -w | tr -d ' ') TUs gated, 0 static ctors)"
exit 0

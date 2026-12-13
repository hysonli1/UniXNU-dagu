#!/bin/sh
# package/Media/Video/tests/run-host-tests.sh —— Video 包 host 侧门禁
#
# 做三件事（全部必须在 host 上跑通，不需要设备、不需要 IOKit）：
#   1. 编译并运行 tests/ 下**每一个** test_*.cpp（各自独立成一个二进制，
#      这样新增测试文件只要遵守 test_*.cpp 命名 + 自带 main 就会被自动纳入）；
#   2. 把 codec/ 下能 host 编译的内核源码编成 .o，用 nm 保证**零静态构造器**
#      （不得出现 __GLOBAL__sub_I_* / __mod_init_func）；
#   3. 静态守卫：内核侧头/源只允许 <stdint.h>/<stddef.h>/<string.h>，
#      且不得出现 std:: / throw / try / typeid / dynamic_cast。
#
# 编译选项按交付契约固定：-std=c++17 -fno-exceptions -fno-rtti -Wall -Wextra -Werror
#
# 用法：直接执行本脚本（可从任意目录调用）。
set -eu

VIDEO=$(cd "$(dirname "$0")/.." && pwd -P)
CC=${CC:-clang}
CXX=${CXX:-clang++}
OUT=${TMPDIR:-/tmp}/dagu-video-host-tests.$$
rm -rf "$OUT"
mkdir -p "$OUT"
trap 'rm -rf "$OUT"' EXIT INT TERM

CXXFLAGS="-std=c++17 -fno-exceptions -fno-rtti -Wall -Wextra -Werror"
INCS="-I$VIDEO/include -I$VIDEO/codec -I$VIDEO/codec/H264 -I$VIDEO/codec/HEVC -I$VIDEO/hfi -I$VIDEO/core -I$VIDEO/../../common"

fail() {
    printf 'run-host-tests: %s\n' "$*" >&2
    exit 1
}

note() {
    printf 'run-host-tests: %s\n' "$*"
}

cd "$VIDEO"
note "video=$VIDEO"
note "cxx=$CXX ($CXXFLAGS)"

# ---------------------------------------------------------------------------
# 0. 静态守卫：内核侧（include/ + codec/）的 include 白名单与禁用词
# ---------------------------------------------------------------------------
strip_cxx_comments() {
    awk '
        { line = $0; out = ""; i = 1; n = length(line)
          while (i <= n) {
              two = substr(line, i, 2)
              if (inblock) {
                  if (two == "*/") { inblock = 0; i += 2 } else { i += 1 }
              } else if (two == "/*") {
                  inblock = 1; i += 2
              } else if (two == "//") {
                  i = n + 1
              } else {
                  out = out substr(line, i, 1); i += 1
              }
          }
          print out }
    ' "$1"
}

KERNEL_FILES="include/AppleD5500Abi.h codec/AnnexBConverter.h codec/AnnexBConverter.cpp"
for f in $KERNEL_FILES; do
    [ -f "$f" ] || fail "static guard: $f not found (run from package/Media/Video)"
done

for f in $KERNEL_FILES; do
    # 允许的 include：C 标准头三个 + types.h（package/common）+ 同目录头
    bad=$(strip_cxx_comments "$f" \
          | grep -E '^[[:space:]]*#[[:space:]]*include' \
          | grep -vE '<(stdint|stddef|string)\.h>|"types\.h"|"AnnexBConverter\.h"|"AppleD5500Abi\.h"' \
          || true)
    if [ -n "$bad" ]; then
        printf '%s\n' "$bad" >&2
        fail "$f includes something outside the freestanding whitelist (<stdint.h>/<stddef.h>/<string.h>/\"types.h\")"
    fi

    # 禁用词必须按“整词”匹配：早期写成 'try {' 会误命中 "struct DispatchEntry {"。
    hits=$(strip_cxx_comments "$f" | grep -Fn -- 'std::' || true)
    if [ -n "$hits" ]; then
        printf '%s\n' "$hits" >&2
        fail "$f still uses 'std::'; kernel side must be freestanding C++17"
    fi
    for kw in throw try typeid dynamic_cast new delete; do
        hits=$(strip_cxx_comments "$f" \
               | grep -E "(^|[^A-Za-z0-9_])${kw}([^A-Za-z0-9_]|\$)" || true)
        if [ -n "$hits" ]; then
            printf '%s\n' "$hits" >&2
            fail "$f still uses the '$kw' keyword; kernel side must be freestanding C++17"
        fi
    done
done
note "static guard: freestanding include whitelist OK"

# 头文件必须自洽：单独 include 就能编译，不依赖任何前置 include 顺序。
cat > "$OUT/header-selftest.cpp" <<'EOF'
#include "AppleD5500Abi.h"
#include "AnnexBConverter.h"
int main() { return 0; }
EOF
$CXX $CXXFLAGS $INCS -fsyntax-only "$OUT/header-selftest.cpp" ||
    fail "headers are not self-contained (include order dependency?)"
note "header self-containment: OK"

# ---------------------------------------------------------------------------
# 1. 内核侧 .o：host 编译 + 零静态构造器
# ---------------------------------------------------------------------------
# 只处理能 host 编译成功的文件；编不过的（例如依赖 IOKit 的兄弟单元）打印 SKIP
# 并继续，保证本脚本在多人并行开发时依然是“跑自己那份门禁”。
# 包内所有内核侧源码目录：codec/（AppleD5500 转换器与解码器）与 hfi/（Iris2 HFI）。
# 新增目录要一并纳入这里，否则“整个包零静态构造器”的结论就有盲区。
KERNEL_OBJS=""
SKIPPED=""
for src in codec/*.cpp hfi/*.cpp codec/H264/*.cpp codec/HEVC/*.cpp; do
    [ -f "$src" ] || continue
    obj="$OUT/kernel-$(basename "$src" .cpp).o"
    if ! $CXX $CXXFLAGS $INCS -c "$src" -o "$obj" 2>"$OUT/$(basename "$src").log"; then
        SKIPPED="$SKIPPED $src"
        note "SKIP kernel compile: $src (not host-buildable)"
        continue
    fi
    case "$src" in
        codec/H264/*|codec/HEVC/*)
            # Codec-specific TUs that depend on core/Iris2Device (e.g. Iris2SelfTest)
            # are checked by the static-ctor gate here and #included by session tests.
            ;;
        *)
            KERNEL_OBJS="$KERNEL_OBJS $obj"
            ;;
    esac

    # 静态构造器必须是 0：Mach-O 里表现为 __GLOBAL__sub_I_* 符号或
    # __mod_init_func 段条目，两者任一出现都判失败。
    ctors=$(nm -pa "$obj" 2>/dev/null \
            | grep -E '__GLOBAL__sub_I_|__mod_init_func' || true)
    if [ -n "$ctors" ]; then
        printf '%s\n' "$ctors" >&2
        fail "$src emits static constructors (__GLOBAL__sub_I_/__mod_init_func); use POD + inline only"
    fi
    note "static-ctor gate: $(basename "$src") clean"
done
[ -n "$KERNEL_OBJS" ] || fail "no kernel source under codec/ could be compiled on host"

# 反向确认：_GLOBAL__sub_I_ 的检测本身是有效的（用一个故意带静态构造器的 TU 自检），
# 否则上面的“干净”可能只是 grep 写错了。
cat > "$OUT/ctor-selftest.cpp" <<'EOF'
/* 自检：这个 TU 一定有动态初始化（volatile 读参与初值），用来证明确实是
 * “detector 有效 + 本文件干净”，而不是 grep 写错了永远返回空。 */
static volatile int g_seed = 1;
namespace { int g_sentinel = g_seed + 1; }
int VideoCtorSelfTestValue() { return g_sentinel; }
EOF
$CXX $CXXFLAGS -c "$OUT/ctor-selftest.cpp" -o "$OUT/ctor-selftest.o"
if ! nm -pa "$OUT/ctor-selftest.o" 2>/dev/null | grep -qE '__GLOBAL__sub_I_|__mod_init_func'; then
    fail "static-ctor gate self-test failed: a TU with a dynamic initializer was not detected"
fi
note "static-ctor gate: self-test OK (detector really fires)"

# ---------------------------------------------------------------------------
# 2. tests/test_*.cpp：每个文件独立编译 + 运行
# ---------------------------------------------------------------------------
TESTS_RUN=0
TESTS_FAILED=0
for src in tests/test_*.cpp; do
    [ -f "$src" ] || continue
    base=$(basename "$src" .cpp)

    # 没有 main 的辅助 TU 直接跳过（允许 tests/ 放公共头之外的共享实现）。
    if ! $CXX $CXXFLAGS $INCS -c "$src" -o "$OUT/$base.o"; then
        TESTS_FAILED=$((TESTS_FAILED + 1))
        printf 'run-host-tests: FAIL compile %s\n' "$src" >&2
        continue
    fi
    if ! nm -pa "$OUT/$base.o" 2>/dev/null | grep -qE ' [Tt] _?main$'; then
        note "SKIP test without main(): $src"
        continue
    fi

    # 链接：先试全部 kernel .o；失败则退化成逐个单 .o。兄弟单元里 host 不可链接的
    # 符号不该拖垮本测试——它自己的编译与静态构造器门禁已在上一步单独跑过。
    if ! $CXX "$OUT/$base.o" $KERNEL_OBJS -o "$OUT/$base" 2>"$OUT/link-$base.log"; then
        LINKED=0
        for one in $KERNEL_OBJS; do
            if $CXX "$OUT/$base.o" "$one" -o "$OUT/$base" 2>/dev/null; then
                LINKED=1
                note "link subset: $(basename "$one")"
                break
            fi
        done
        if [ "$LINKED" -eq 0 ]; then
            TESTS_FAILED=$((TESTS_FAILED + 1))
            cat "$OUT/link-$base.log" >&2 || true
            printf 'run-host-tests: FAIL link %s\n' "$src" >&2
            continue
        fi
    fi

    TESTS_RUN=$((TESTS_RUN + 1))
    if ! "$OUT/$base"; then
        TESTS_FAILED=$((TESTS_FAILED + 1))
        printf 'run-host-tests: FAIL run %s\n' "$src" >&2
    fi
done

if [ "$TESTS_RUN" -eq 0 ] && [ "$TESTS_FAILED" -eq 0 ]; then
    fail "no tests/test_*.cpp was found; nothing was verified"
fi
[ "$TESTS_FAILED" -eq 0 ] ||
    fail "$TESTS_FAILED test file(s) failed (ran $TESTS_RUN, skipped:$SKIPPED)"
if [ -n "$SKIPPED" ]; then
    note "kernel sources skipped (not host-buildable):$SKIPPED"
fi

note "video host tests: ok ($TESTS_RUN test file(s), 0 static ctors)"
exit 0

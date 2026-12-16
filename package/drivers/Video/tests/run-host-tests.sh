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
# `-I package` (two levels up) is what resolves the shared base's public headers as
# "_Qcom/scm/QcomPas.h": core/Iris2Pas.cpp boots through package/soc/Qcom/scm, and the kernel build
# gets the same include root from dagu-media-video.py.
INCS="-I$VIDEO/include -I$VIDEO/codec -I$VIDEO/codec/H264 -I$VIDEO/codec/HEVC -I$VIDEO/hfi -I$VIDEO/core -I$VIDEO/services -I$VIDEO/../../core/Common -I$VIDEO/../../soc/Qcom -I$VIDEO/../../soc/Qcom/smmu -I$VIDEO/../../core/Common/mmio -I$VIDEO/../.."

# 链接期开关：host 上刚链接出来的 Mach-O 若一个代码签名都没有，exec 会**挂住**（不是返回
# 错误，而是永远停在 exec 里：m2-iris2-session-runner 首次踩到，用两行 int main(){} 复现）。
# 加 ld 的 ad-hoc 签名（Xcode 调试构建的默认行为）即可正常执行。只作用于本脚本链接并运行的
# host 测试二进制，不影响任何编译产物，也不改变被测代码的语义。
LINKFLAGS=""
if [ "$(uname -s)" = "Darwin" ]; then
    LINKFLAGS="-Wl,-adhoc_codesign"
fi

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
    # 允许的 include：C 标准头三个 + types.h（package/core/Common）+ 同目录头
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
# M2 Wave 3 追加的三个 TU（core/Iris2SessionRunner.cpp、services/DaguVideoSurface.cpp、
# services/AppleD5500Core.cpp）走同一个循环：它们的“零静态构造器”结论与 codec/ 同等对待。
# services/ 的两个 TU 用 -DDAGU_VIDEO_HOST_TEST 编译——该开关正是 tests/*.cpp #include 它们
# 时用的那一个，不开它 DaguVideoSurface.cpp 会去引 <IOKit/...> 而只能 SKIP。
# services/AppleD5500.cpp 不在其中：它是 IOKit 服务 TU，故意带一个 __mod_init_func 条目，
# 由 scripts/dagu/dagu-media-video-service.py 单独门禁。
KERNEL_OBJS=""
SKIPPED=""
GATED=0
# M5.1 Wave 1/2 追加两个纯逻辑 TU：VtParavirtWire.cpp（vtpv 头/原子/bplist/AVCC）与
# VtParavirtCore.cpp（,ver=3 会话状态机）。两者都被 tests/test_vtparavirt_{wire,core}.cpp
# 直接 #include，所以和 Iris2SessionRunner 等一样只做门禁、不进 KERNEL_OBJS。
GATE_ONLY="core/Iris2SessionRunner.cpp services/DaguVideoSurface.cpp services/AppleD5500Core.cpp services/VtParavirtWire.cpp services/VtParavirtCore.cpp"
for src in codec/*.cpp hfi/*.cpp codec/H264/*.cpp codec/HEVC/*.cpp $GATE_ONLY; do
    [ -f "$src" ] || continue
    obj="$OUT/kernel-$(basename "$src" .cpp).o"
    case "$src" in
        services/*) host_macro="-DDAGU_VIDEO_HOST_TEST" ;;
        *)          host_macro="" ;;
    esac
    if ! $CXX $CXXFLAGS $INCS $host_macro -c "$src" -o "$obj" 2>"$OUT/$(basename "$src").log"; then
        SKIPPED="$SKIPPED $src"
        note "SKIP kernel compile: $src (not host-buildable)"
        continue
    fi
    # 只做门禁、不进 KERNEL_OBJS 的 TU：它们被 tests/*.cpp 直接 #include（Iris2SelfTest、
    # Iris2SessionRunner、DaguVideoSurface、AppleD5500Core 都是这样），再整份链接进同一个二进制
    # 就会重符号，所以这里只负责“门禁覆盖到”，链接部分交给各自的测试文件。
    gate_only=0
    case "$src" in codec/H264/*|codec/HEVC/*) gate_only=1 ;; esac
    for name in $GATE_ONLY; do
        if [ "$name" = "$src" ]; then gate_only=1; fi
    done
    if [ "$gate_only" -eq 0 ]; then
        KERNEL_OBJS="$KERNEL_OBJS $obj"
    fi
    GATED=$((GATED + 1))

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
# 1c. v144：codec/SpsParser.cpp 必须真的被编进来、必须干净、必须连进 sel0 的测试
# ---------------------------------------------------------------------------
# services/AppleD5500Core.cpp 的 sel0 现在调用 ParseSpsForCodec / AdmitStream /
# FillCreateDecodeDeviceOutFromSps，而这三个函数的**唯一**定义在 codec/SpsParser.cpp
# （VideoCodecCaps.h 只有声明）。它已经在上面 codec/*.cpp 的循环里过了零静态构造器门禁；
# 这里再显式断言三件事，避免哪天循环漏掉它却不报错：
#   a) 它真的编译出了 .o（host 可编）；
#   b) 那个 .o 里没有 __GLOBAL__sub_I_/__mod_init_func；
#   c) test_apple_d5500 的最终二进制里确实带这三个符号（即真的链接进去了）。
case " $SKIPPED " in
    *" codec/SpsParser.cpp "*)
        fail "codec/SpsParser.cpp is not host-buildable; the v144 sel0 SPS gate cannot be verified" ;;
esac
[ -f "$OUT/kernel-SpsParser.o" ] ||
    fail "codec/SpsParser.cpp was not compiled into the kernel object set"
if nm -pa "$OUT/kernel-SpsParser.o" 2>/dev/null | grep -qE '__GLOBAL__sub_I_|__mod_init_func'; then
    fail "codec/SpsParser.cpp emits static constructors (must be POD + inline only)"
fi
note "v144 SPS gate: codec/SpsParser.cpp compiled, 0 static ctors"

# ---------------------------------------------------------------------------
# v150: package/soc/Qcom/rpmh/DaguRpmh.cpp —— Video 的 OPP 电压投票走它
# ---------------------------------------------------------------------------
# core/Iris2Power.cpp 的内核后端用 VoteArcBatch(RpmhClient::kVideo)/ClearClientVotes
# 投 mmcx.lvl + mx.lvl，core/DaguVideoEntry.cpp 的 `video.opp` 用 QueryResource/GetStats
# 打印 cmd-db 与聚合表。内核里 DaguRpmh.o 由 libDaguCommon.a 提供（force_load）；host 上
# 这个脚本要自己编一份，否则 test_iris2_session.cpp（它 #include DaguVideoEntry.cpp 与
# Iris2Device.cpp）链接时缺符号。与其余 TU 同一道零静态构造器门禁。
COMMON="$VIDEO/../.."
$CXX $CXXFLAGS $INCS -c "$COMMON/soc/Qcom/rpmh/DaguRpmh.cpp" -o "$OUT/kernel-DaguRpmh.o" ||
    fail "package/soc/Qcom/rpmh/DaguRpmh.cpp is not host-buildable"
ctors=$(nm -pa "$OUT/kernel-DaguRpmh.o" 2>/dev/null \
        | grep -E '__GLOBAL__sub_I_|__mod_init_func' || true)
if [ -n "$ctors" ]; then
    printf '%s\n' "$ctors" >&2
    fail "DaguRpmh.cpp emits static constructors (must stay POD + .bss only)"
fi
KERNEL_OBJS="$KERNEL_OBJS $OUT/kernel-DaguRpmh.o"
note "v150 RPMh gate: DaguRpmh.o compiled, 0 static ctors, linked into every test"

# ---------------------------------------------------------------------------
# v153: package/soc/Qcom/scm -- the shared PAS base core/Iris2Pas.cpp boots through
# ---------------------------------------------------------------------------
# QcomScm.cpp is the tree's only SMC issuer; QcomMdt.c and QcomPas.cpp are the parser and the
# loader it calls. They are built here (not linked in from an archive) because the host tests
# #include core/Iris2Pas.cpp, and Iris2Pas's PAS sequence needs these symbols at link time. Same
# zero-static-constructor gate as every other kernel TU, and they are NOT folded into
# libDaguVideo.a: dagu-media-video.py's SOURCES list must stay free of them (Batch B builds
# package/soc/Qcom/scm into libDaguQcom.a, which the kernel force-loads once).
SCMDIR="$VIDEO/../../soc/Qcom/scm"
for SRC in "$SCMDIR/QcomScm.cpp" "$SCMDIR/QcomPas.cpp"; do
    [ -f "$SRC" ] || fail "package/soc/Qcom/scm/$SRC missing (core/Iris2Pas.cpp boots through it)"
    OBJ="$OUT/kernel-$(basename "$SRC" .cpp).o"
    $CXX $CXXFLAGS $INCS -c "$SRC" -o "$OBJ" ||
        fail "$SRC is not host-buildable"
    ctors=$(nm -pa "$OBJ" 2>/dev/null | grep -E '__GLOBAL__sub_I_|__mod_init_func' || true)
    if [ -n "$ctors" ]; then
        printf '%s\n' "$ctors" >&2
        fail "$SRC emits static constructors"
    fi
    KERNEL_OBJS="$KERNEL_OBJS $OBJ"
done
[ -f "$SCMDIR/QcomMdt.c" ] || fail "package/soc/Qcom/scm/QcomMdt.c missing"
$CC $CXXFLAGS -std=c11 $INCS -c "$SCMDIR/QcomMdt.c" -o "$OUT/kernel-QcomMdt.o" ||
    fail "package/soc/Qcom/scm/QcomMdt.c is not host-buildable"
ctors=$(nm -pa "$OUT/kernel-QcomMdt.o" 2>/dev/null | grep -E '__GLOBAL__sub_I_|__mod_init_func' || true)
if [ -n "$ctors" ]; then
    printf '%s\n' "$ctors" >&2
    fail "package/soc/Qcom/scm/QcomMdt.c emits static constructors"
fi
KERNEL_OBJS="$KERNEL_OBJS $OUT/kernel-QcomMdt.o"
note "v153 qcom/scm gate: QcomScm.o/QcomPas.o/QcomMdt.o compiled, 0 static ctors, linked into every test"

# ---------------------------------------------------------------------------
# Wave 3 W3-2: package/soc/Qcom/smmu + package/core/Common/mmio -- core/Iris2Smmu.cpp
# ---------------------------------------------------------------------------
# Iris2Smmu delegates all Apps SMMU register ownership / localized TLBI to QcomAppsSmmu and all
# 4K 3-level LPAE page-table logic to IoSmmuPgtable (backed by DaguMmio). In the kernel they live
# in libDaguQcom.a / libDaguCommon.a; on host we compile them with -DDAGU_MMIO_HOST=1, enforce the
# zero-static-constructor gate, and link them into the Video host tests.
SMMUDIR="$VIDEO/../../soc/Qcom/smmu"
MMIODIR="$VIDEO/../../core/Common/mmio"
for SRC in "$MMIODIR/DaguMmio.cpp" "$SMMUDIR/IoSmmuPgtable.cpp" "$SMMUDIR/QcomAppsSmmu.cpp"; do
    [ -f "$SRC" ] || fail "$SRC missing (core/Iris2Smmu.cpp delegates through it)"
    OBJ="$OUT/kernel-$(basename "$SRC" .cpp).o"
    $CXX $CXXFLAGS -DDAGU_MMIO_HOST=1 $INCS -c "$SRC" -o "$OBJ" ||
        fail "$SRC is not host-buildable"
    ctors=$(nm -pa "$OBJ" 2>/dev/null | grep -E '__GLOBAL__sub_I_|__mod_init_func' || true)
    if [ -n "$ctors" ]; then
        printf '%s\n' "$ctors" >&2
        fail "$SRC emits static constructors"
    fi
    KERNEL_OBJS="$KERNEL_OBJS $OBJ"
done
note "W3-2 qcom/smmu gate: DaguMmio.o/IoSmmuPgtable.o/QcomAppsSmmu.o compiled (-DDAGU_MMIO_HOST=1), 0 static ctors, linked into every test"

# ---------------------------------------------------------------------------
# 1b. IOKit 服务侧的 host 桩：core/DaguVideoEntry.cpp 以 weak_import 引用
#     services/AppleD5500.cpp 的 publish/published/stats。内核里由
#     libDaguVideoService.a 的 -force_load 解析，host 上那份 TU 引 <IOKit/...> 编不了，
#     而 ld64 不允许可执行文件里留悬空的 weak 引用（会直接 symbol(s) not found）。
#     所以这里给三个符号各自一个 **weak 定义**：测试文件里已有的强定义照旧胜出，
#     没定义的测试拿到安全的 no-op（published=FALSE、stats 全 0），
#     哪天真把服务档案链接进来也不会重符号。
# ---------------------------------------------------------------------------
cat > "$OUT/host-service-stubs.cpp" <<'EOF'
/* Generated by run-host-tests.sh -- weak stand-ins for the IOKit service TUs. */
#include "AppleD5500.h"
#include "VtParavirtService.h"

extern "C" {

__attribute__((weak)) VOID dagu_video_service_publish(VOID)
{
}

__attribute__((weak)) BOOL dagu_video_service_published(VOID)
{
    return 0;   /* FALSE; types.h has no FALSE on the host side */
}

__attribute__((weak)) VOID dagu_video_service_stats(UINT32 *out_published, UINT32 *out_opens,
                                                   UINT32 *out_active, UINT32 *out_frames,
                                                   UINT32 *out_errors)
{
    if (out_published != nullptr) *out_published = 0u;
    if (out_opens != nullptr) *out_opens = 0u;
    if (out_active != nullptr) *out_active = 0u;
    if (out_frames != nullptr) *out_frames = 0u;
    if (out_errors != nullptr) *out_errors = 0u;
}

/* M5.1 Wave 3: services/VtParavirtService.cpp exports the same three shapes for the VideoToolbox
 * paravirtualization service, plus the module's shared Iris2 hardware lock (defined by
 * AppleD5500.cpp on the device). core/DaguVideoEntry.cpp weak-imports all of them; the host build
 * has neither archive, so they resolve here to "not published, no counters" and the console keeps
 * answering. `linked` in DaguVideoEntry.cpp stays 0 because the host branch does not call them. */
__attribute__((weak)) VOID dagu_video_enc_service_config(BOOL enable_hevc, UINT32 max_sessions)
{
    (VOID)enable_hevc;
    (VOID)max_sessions;
}

__attribute__((weak)) VOID dagu_video_enc_service_publish(VOID)
{
}

__attribute__((weak)) BOOL dagu_video_enc_service_published(VOID)
{
    return 0;   /* FALSE; types.h has no FALSE on the host side */
}

__attribute__((weak)) VOID dagu_video_enc_service_stats(UINT32 *out_published, UINT32 *out_opens,
                                                       UINT32 *out_active, UINT32 *out_frames,
                                                       UINT32 *out_errors)
{
    if (out_published != nullptr) *out_published = 0u;
    if (out_opens != nullptr) *out_opens = 0u;
    if (out_active != nullptr) *out_active = 0u;
    if (out_frames != nullptr) *out_frames = 0u;
    if (out_errors != nullptr) *out_errors = 0u;
}

/* The one Iris2 hardware lock: inert on the host (the kernel definition lives in AppleD5500.cpp and
 * serialises Iris2Device's real HFI/SMMU/OPP state, none of which exists in a host test). */
__attribute__((weak)) VOID dagu_video_hw_lock(VOID)
{
}

__attribute__((weak)) VOID dagu_video_hw_unlock(VOID)
{
}
}
EOF
$CXX $CXXFLAGS $INCS -c "$OUT/host-service-stubs.cpp" -o "$OUT/host-service-stubs.o" ||
    fail "host service stubs did not compile (services/AppleD5500.h changed?)"
note "host service stubs: weak publish/published/stats (+ M5.1 enc service + hw lock) compiled"

# ---------------------------------------------------------------------------
# 2. tests/test_*.cpp：每个文件独立编译 + 运行
# ---------------------------------------------------------------------------
TESTS_RUN=0
TESTS_FAILED=0
for src in tests/test_*.cpp; do
    [ -f "$src" ] || continue
    base=$(basename "$src" .cpp)

    # 没有 main 的辅助 TU 直接跳过（允许 tests/ 放公共头之外的共享实现）。
    if ! $CXX $CXXFLAGS -DDAGU_MMIO_HOST=1 $INCS -c "$src" -o "$OUT/$base.o"; then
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
    if ! $CXX "$OUT/$base.o" $KERNEL_OBJS "$OUT/host-service-stubs.o" $LINKFLAGS -o "$OUT/$base" 2>"$OUT/link-$base.log"; then
        LINKED=0
        for one in $KERNEL_OBJS; do
            if $CXX "$OUT/$base.o" "$one" "$OUT/host-service-stubs.o" $LINKFLAGS -o "$OUT/$base" 2>/dev/null; then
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

# v144：正方向断言 —— sel0 的 SPS 依赖真的在这个测试二进制里（不是"链接器没报错"而已）。
if [ -x "$OUT/test_apple_d5500" ]; then
    for sym in ParseSpsForCodec AdmitStream FillCreateDecodeDeviceOutFromSps; do
        if ! nm -pa "$OUT/test_apple_d5500" 2>/dev/null | grep -q " T .*${sym}"; then
            fail "test_apple_d5500 does not carry $sym: codec/SpsParser.cpp is not linked into the sel0 path"
        fi
    done
    note "v144 SPS gate: test_apple_d5500 links ParseSpsForCodec/AdmitStream/Fill..."
fi

if [ "$TESTS_RUN" -eq 0 ] && [ "$TESTS_FAILED" -eq 0 ]; then
    fail "no tests/test_*.cpp was found; nothing was verified"
fi
[ "$TESTS_FAILED" -eq 0 ] ||
    fail "$TESTS_FAILED test file(s) failed (ran $TESTS_RUN, skipped:$SKIPPED)"
if [ -n "$SKIPPED" ]; then
    note "kernel sources skipped (not host-buildable):$SKIPPED"
fi

note "video host tests: ok ($TESTS_RUN test file(s), $GATED TU(s) gated, 0 static ctors)"
exit 0

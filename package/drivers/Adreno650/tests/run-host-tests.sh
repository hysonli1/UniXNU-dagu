#!/bin/sh
# Host tests: no IOKit, no device.
#
# Everything the tests build against is resolved from the UniXNU-dagu tree, so
# the script fails with an explicit message when a checkout is missing instead
# of handing clang a non-existent -I path:
#
#   A650 kit : out/feeds/*/kits/Sm8250Platform           (preferred: built feed)
#              ../../refs/dagu/UniXNU-sm8250-common/kits/Sm8250Platform
#                                                          (fallback: reference checkout)
#   firmware : ../UniXNU/kits/AdrenoFirmware                 (AdrenoFirmware/AdrenoHfi headers)
set -eu

GPU=$(cd "$(dirname "$0")/.." && pwd -P)
REPO=$(cd "$GPU/../../.." && pwd -P)
CC=${CC:-clang}
CXX=${CXX:-clang++}
OUT=${TMPDIR:-/tmp}/dagu-gpu-host-tests.$$
rm -rf "$OUT"
mkdir -p "$OUT"
trap 'rm -rf "$OUT"' EXIT INT TERM

fail() {
    printf 'run-host-tests: %s\n' "$*" >&2
    exit 1
}

cd "$GPU"

# --- A650 kit: feed build first, then the read-only reference checkout. ------
KIT=
for kit in "$REPO"/out/feeds/*/kits/Sm8250Platform \
           "$REPO"/../../refs/dagu/UniXNU-sm8250-common/kits/Sm8250Platform; do
    if [ -f "$kit/A650GmuPower.c" ] && [ -f "$kit/A650Gmu.c" ]; then
        KIT=$kit
        break
    fi
done
[ -n "$KIT" ] || fail "A650 kit not found; looked for:
  $REPO/out/feeds/*/kits/Sm8250Platform
  $REPO/../../refs/dagu/UniXNU-sm8250-common/kits/Sm8250Platform
(a directory containing A650Gmu.c and A650GmuPower.c)"

# --- AdrenoFirmware: HFI startup/votes sources and their headers. ------------
FW="$REPO/../UniXNU/kits/AdrenoFirmware"
[ -f "$FW/AdrenoFirmware.h" ] && [ -f "$FW/AdrenoHfiStartup.h" ] && [ -f "$FW/AdrenoHfiVotes.h" ] ||
    fail "AdrenoFirmware not found or incomplete: $FW
(need AdrenoFirmware.h, AdrenoHfiStartup.h, AdrenoHfiVotes.h)"

printf 'run-host-tests: kit=%s\n' "$KIT"
printf 'run-host-tests: fw=%s\n' "$FW"

# --- Kit-backed power adapter (C ABI, compiled as C). ------------------------
$CC -std=c11 -Wall -Wextra -Werror -I"$KIT" \
    -c "$KIT/A650GmuPower.c" -o "$OUT/A650GmuPower.o"

# --- Core host tests: 6 TU (test_main + one TU per domain: SMMU, CP, BO,
# publish/platform, DCVS). The domains are linked into one binary so the historical
# "gpu M0 host tests: ok" contract and the -Werror gate stay unchanged.
# -include cstdlib: package/core/Common/debug/DebugUtil.cpp calls abort() in its
# DEBUGUTIL_HOSTED branch without including <cstdlib>; that is product code
# (out of scope here), so the host build supplies the declaration.
$CXX -std=c++17 -Wall -Wextra -Werror \
    -Iinclude -Ikernel -Ikernel/board -Ikernel/smmu -Ikernel/memory -Ikernel/gmu \
    -Ikernel/cp -Ikernel/irq -Ikernel/zap -Idiag -Itests -Iservices -Iservices/bo \
    -I"$KIT" -I"$FW" -I"$GPU/../.." -I"$GPU/../../core/Common" \
    tests/test_main.cpp tests/test_smmu.cpp tests/test_cp.cpp tests/test_bo.cpp \
    tests/test_publish.cpp tests/test_dcvs.cpp \
    kernel/GpuPlatformData.cpp kernel/GpuDevice.cpp \
    kernel/board/A650Power.cpp kernel/smmu/A650Smmu.cpp kernel/smmu/A650SmmuPageTable.cpp \
    kernel/smmu/A650PtPool.cpp kernel/memory/A650Memory.cpp \
    kernel/board/A650PlatformData.cpp kernel/board/A650Io.cpp kernel/board/A650Hwcg.cpp \
    diag/DaguTrace.cpp kernel/irq/A650Irq.cpp kernel/cp/A650Cp.cpp kernel/cp/A650Ring.cpp \
    kernel/cp/A650Submit.cpp services/A650Publish.cpp services/A650UserClient.cpp \
    diag/A650Diag.cpp services/bo/A650BoArena.cpp services/bo/A650BoCache.cpp \
    ../../core/Common/debug/DebugUtil.cpp ../../core/Common/debug/DebugConsole.cpp \
    ../../core/Common/debug/DebugTrace.cpp \
    ../../soc/Qcom/smmu/IoSmmuPgtable.cpp \
    -DDEBUGUTIL_HOSTED -include cstdlib \
    "$OUT/A650GmuPower.o" -o "$OUT/gpu-host-tests"
"$OUT/gpu-host-tests"

# --- 静态守卫：v110 内存模型（页只能由 IOMemoryDescriptor 自己持有）----------
# 旧实现是 IOMallocContiguous() 拿内核页 + withPhysicalAddress()/withAddressRanges()
# 造一份不绑 vm_object 的描述符映进用户态：用户 PTE 指着裸物理页，Jetsam Corpse 的
# taskDied 跳过 unmap 后释放页就是 pmap_assert_free panic（v109 真机 291 s）。
# 这三个 API 一旦回流就说明内存模型被改回去了，所以在 host 测试里直接钉死。
# 检测前必须过滤注释：源码里的历史说明（"不再有 IOFreeContiguous"）本身会命中这些词。
# Phase 3 拆分后 BO 竞技场有两个编译单元，守卫对两者都跑。
ARENA=services/bo/A650BoArena.cpp
CACHE=services/bo/A650BoCache.cpp
[ -f "$ARENA" ] || fail "static guard: $ARENA not found (run from package/Adreno650)"
[ -f "$CACHE" ] || fail "static guard: $CACHE not found (run from package/Adreno650)"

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

for source in "$ARENA" "$CACHE"; do
    for forbidden in 'IOFreeContiguous(' 'IOMallocContiguous(' 'withPhysicalAddress(' \
                     'MaintainByDescriptor'; do
        hits=$(strip_cxx_comments "$source" | grep -Fn -- "$forbidden" || true)
        if [ -n "$hits" ]; then
            printf '%s\n' "$hits" >&2
            fail "$source still calls $forbidden; v110 requires IOBufferMemoryDescriptor-owned pages"
        fi
    done
done

# --- GMU startup table test (kit + firmware HFI startup/votes, C ABI). -------
# tests/gmu_startup_host_test.c already stubs AdrenoFirmwarePlanGmu and the
# AdrenoHfi send/poll/exchange calls because AdrenoHfi.c is AArch64-only
# (#error on host). The one symbol it does not stub is
# AdrenoHfiInitializeStopped, which A650Gmu.c references from
# A650GmuLoadAndStartHfi (a path this test never runs). The kit test file is
# not ours to edit, so the host link stub is generated here.
cat > "$OUT/hfi-host-stub.c" <<'EOF'
/* Host-only link stub: AdrenoHfi.c cannot compile off AArch64. */
#include "AdrenoHfi.h"
AdrenoHfiStatus AdrenoHfiInitializeStopped(AdrenoHfi *hfi, volatile uint32_t *shared,
    size_t shared_bytes, uint64_t iova, void *cookie, int (*notify)(void *))
{
    (void)hfi; (void)shared; (void)shared_bytes; (void)iova; (void)cookie; (void)notify;
    return (AdrenoHfiStatus)1;
}
EOF
$CC -std=c11 -Wall -Wextra -I"$KIT" -I"$FW" \
    tests/gmu_startup_host_test.c "$KIT/A650Gmu.c" \
    "$FW/AdrenoHfiStartup.c" "$FW/AdrenoHfiVotes.c" "$OUT/hfi-host-stub.c" \
    -o "$OUT/gmu_startup_host_test"
"$OUT/gmu_startup_host_test"

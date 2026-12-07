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
REPO=$(cd "$GPU/../.." && pwd -P)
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

# --- Core host tests (stage runner, board adapters, memory, SMMU, page table).
# -include cstdlib: package/common/DebugUtil/DebugUtil.cpp calls abort() in its
# DEBUGUTIL_HOSTED branch without including <cstdlib>; that is product code
# (out of scope here), so the host build supplies the declaration.
$CXX -std=c++17 -Wall -Wextra -Werror \
    -Iinclude -Icore -Ipower -Ismmu -Imemory -Igmu -Iboard -Idiag -Itests -Icp -Iirq -Iservice \
    -I"$KIT" -I"$FW" -I"$GPU/.." -I"$GPU/../common" \
    tests/gpu_host_tests.cpp core/GpuPlatformData.cpp core/GpuDevice.cpp \
    power/A650Power.cpp smmu/A650Smmu.cpp smmu/A650SmmuPageTable.cpp memory/A650Memory.cpp \
    board/A650PlatformData.cpp board/A650Io.cpp board/A650Hwcg.cpp \
    diag/DaguTrace.cpp irq/A650Irq.cpp cp/A650Cp.cpp cp/A650Ring.cpp cp/A650Submit.cpp \
    service/A650Publish.cpp service/A650UserClient.cpp diag/A650Diag.cpp service/A650BoArena.cpp \
    ../common/DebugUtil/DebugUtil.cpp ../common/DebugUtil/DebugConsole.cpp \
    ../common/DebugUtil/DebugTrace.cpp \
    -DDEBUGUTIL_HOSTED -include cstdlib \
    "$OUT/A650GmuPower.o" -o "$OUT/gpu-host-tests"
"$OUT/gpu-host-tests"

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

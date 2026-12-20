#!/bin/sh
# Host unit tests for package/drivers/Display DaguDispFpsTracker.h (no IOKit, no device).
#
# Three device-free gates, all with -Wall -Wextra -Werror:
#   1. DaguDispFpsTracker.h compiles standalone in strict C++20 and C11;
#   2. tests/test_dagu_disp_fps_tracker.cpp covers the 1 s sliding-window FPS algorithm
#      (empty/60 Hz/120 Hz ring wrap/idle/single frame/clock backwards/stale recovery),
#      built with ASan+UBSan and linked against the REAL HWMonitor registry
#      (package/core/Common/hwmonitor/core/HwMonRegistry.cpp) to prove the three node
#      descriptors (disp.fps / disp.frame_us / disp.retire_count) fit the registry
#      capacities and register successfully;
#   3. the three node paths/units stay inside HW_MON_MAX_PATH/GROUP/UNIT.
#
# The display glue itself is kernel-only (IOKit); it is not built here.
set -eu

HERE=$(cd "$(dirname "$0")" && pwd -P)
DISPLAY=$(cd "$HERE/.." && pwd -P)
PKG=$(cd "$DISPLAY/../.." && pwd -P)      # package/
COMMON="$PKG/core/Common"
CXX=${CXX:-clang++}
CC=${CC:-clang}
OUT=${TMPDIR:-/tmp}/dagu-display-host-tests.$$
rm -rf "$OUT"
mkdir -p "$OUT"
trap 'rm -rf "$OUT"' EXIT INT TERM

SYSROOT_FLAG=""
CODESIGN_FLAG=""
if [ "$(uname -s)" = "Darwin" ]; then
    CODESIGN_FLAG="-Wl,-adhoc_codesign"
    if command -v xcrun >/dev/null 2>&1; then
        SDK=$(xcrun --show-sdk-path 2>/dev/null || true)
        if [ -n "$SDK" ]; then
            SYSROOT_FLAG="-isysroot $SDK"
        fi
    fi
fi

STRICT_CXX="-std=c++20 -fno-exceptions -fno-rtti -Wall -Wextra -Werror -Wdeprecated-enum-compare-conditional"
STRICT_C="-std=c11 -Wall -Wextra -Werror"
SANITIZE="-fsanitize=address,undefined -fno-omit-frame-pointer -O1 -g"

echo "== display: DaguDispFpsTracker.h standalone strict C++20 and C11 compile check"
cat > "$OUT/probe.cpp" <<'EOF'
#include "DaguDispFpsTracker.h"
int display_fps_probe_cpp20(DaguDispFpsTracker *tracker, UINT64 now_ns)
{
    DaguDispFpsSample sample{};
    dagu_disp_fps_tracker_record(tracker, now_ns);
    dagu_disp_fps_tracker_sample(tracker, now_ns, &sample);
    return (int)sample.fps;
}
EOF
cat > "$OUT/probe.c" <<'EOF'
#include "DaguDispFpsTracker.h"
int display_fps_probe_c11(DaguDispFpsTracker *tracker, UINT64 now_ns)
{
    DaguDispFpsSample sample;
    dagu_disp_fps_tracker_record(tracker, now_ns);
    dagu_disp_fps_tracker_sample(tracker, now_ns, &sample);
    return (int)sample.fps;
}
EOF
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG $STRICT_CXX -I"$DISPLAY" -I"$COMMON" -c "$OUT/probe.cpp" -o "$OUT/probe_cxx20.o"
# shellcheck disable=SC2086
$CC $SYSROOT_FLAG $STRICT_C -I"$DISPLAY" -I"$COMMON" -c "$OUT/probe.c" -o "$OUT/probe_c11.o"
echo "   standalone header: PASS (C++20 -fno-exceptions -fno-rtti and C11)"

echo "== display: host unit tests (ASan+UBSan, real HWMonitor registry contract)"
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG $STRICT_CXX $SANITIZE -DHW_MONITOR_HOST_TEST -I"$COMMON" \
    -c "$COMMON/hwmonitor/core/HwMonRegistry.cpp" -o "$OUT/HwMonRegistry.o"
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG $STRICT_CXX $SANITIZE $CODESIGN_FLAG -DHW_MONITOR_HOST_TEST \
    -I"$DISPLAY" -I"$COMMON" \
    "$HERE/test_dagu_disp_fps_tracker.cpp" "$OUT/HwMonRegistry.o" -o "$OUT/test"
"$OUT/test"

echo "== display: all host tests PASS"

#!/bin/sh
# Host unit tests for package/Audio (no IOKit, no device).
#
# Four device-free suites, 757 checks in total:
#   1. audio_ipc_fat_test.cpp    the Phase A/A2 protocol and storage cores: SMEM TOC and the
#                                APPS<->ADSP partition, SMP2P layout, the AOSS QMP read-only
#                                descriptor and state machine, the ELF32 MDT relocation math
#                                against the 37 MiB carveout, and the FAT32/FAT16 reader (plus
#                                the retail NON-HLOS image when it is present).  339 checks.
#   2. audio_amp_test.cpp        the CS35L41 register core and the real package/Backlight/
#                                GeniI2c.c against a fake serial engine: this pins the exact
#                                frame the amplifier probe issues.  93 checks.
#   3. audio_glink_apr_test.cpp  the GLINK state machine over a loopback pair of SMEM FIFOs
#                                (VERSION/OPEN/intents/TX_DATA/RX_DONE, a corrupt stream) and
#                                the APR v2 + Q6AFE/Q6ADM/Q6ASM wire layouts, including the
#                                Phase B probe packet and both of its legal answers. 232 checks.
#   4. audio_cmddb_test.cpp      the SM8250 command database (144-byte header, 24-byte
#                                entries, per-resource ARC level table) and the level-to-index
#                                rule the ADSP proxy vote depends on.  93 checks.
#
# Every suite is built with -Wall -Wextra -Werror against the host SDK, because a warning
# here is a warning in the kernel build (scripts/dagu/dagu-audio.py compiles the same sources
# with the XNU record's flags). The script returns non-zero as soon as one assertion fails.
set -eu

AUDIO=$(cd "$(dirname "$0")/.." && pwd -P)
REPO=$(cd "$AUDIO/../.." && pwd -P)
CC=${CC:-clang}
CXX=${CXX:-clang++}
OUT=${TMPDIR:-/tmp}/dagu-audio-host-tests.$$
rm -rf "$OUT"
mkdir -p "$OUT"
trap 'rm -rf "$OUT"' EXIT INT TERM

# The SDK's headers, asked for with xcrun (the same toolchain the build chain uses).
SDKROOT=$(xcrun --show-sdk-path)
SYSROOT_FLAG="-isysroot $SDKROOT"

COMMON_FLAGS="-Wall -Wextra -Werror"

echo "== audio: protocol/storage cores"
# shellcheck disable=SC2086
$CC $SYSROOT_FLAG $COMMON_FLAGS -std=c11 -O1 \
    -I"$REPO/package/common" \
    -I"$AUDIO/board" \
    -I"$AUDIO/ipc" \
    -I"$AUDIO/storage" \
    -c "$AUDIO/ipc/QcomSmem.c" -o "$OUT/QcomSmem.o"
# shellcheck disable=SC2086
$CC $SYSROOT_FLAG $COMMON_FLAGS -std=c11 -O1 \
    -I"$REPO/package/common" -I"$AUDIO/board" -I"$AUDIO/ipc" \
    -c "$AUDIO/ipc/QcomSmp2p.c" -o "$OUT/QcomSmp2p.o"
# shellcheck disable=SC2086
$CC $SYSROOT_FLAG $COMMON_FLAGS -std=c11 -O1 \
    -I"$REPO/package/common" -I"$AUDIO/board" -I"$AUDIO/ipc" \
    -c "$AUDIO/ipc/QcomQmp.c" -o "$OUT/QcomQmp.o"
# shellcheck disable=SC2086
$CC $SYSROOT_FLAG $COMMON_FLAGS -std=c11 -O1 \
    -I"$REPO/package/common" -I"$AUDIO/board" -I"$AUDIO/ipc" \
    -c "$AUDIO/ipc/QcomMdt.c" -o "$OUT/QcomMdt.o"
# shellcheck disable=SC2086
$CC $SYSROOT_FLAG $COMMON_FLAGS -std=c11 -O1 \
    -I"$REPO/package/common" -I"$AUDIO/board" -I"$AUDIO/storage" \
    -c "$AUDIO/storage/DaguFatFs.c" -o "$OUT/DaguFatFs.o"
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG $COMMON_FLAGS -std=c++17 -O1 \
    -I"$REPO/package/common" \
    -I"$AUDIO/board" \
    -I"$AUDIO/ipc" \
    -I"$AUDIO/storage" \
    "$AUDIO/tests/audio_ipc_fat_test.cpp" \
    "$OUT/QcomSmem.o" "$OUT/QcomSmp2p.o" "$OUT/QcomQmp.o" "$OUT/QcomMdt.o" \
    "$OUT/DaguFatFs.o" \
    -o "$OUT/audio-ipc-fat-test"
"$OUT/audio-ipc-fat-test"

echo "== audio: CS35L41 + GENI I2C"
# The amplifier probe drives the real GENI I2C state machine, so GeniI2c.c is compiled here
# exactly as package/Backlight ships it (not a host-side stand-in).
# shellcheck disable=SC2086
$CC $SYSROOT_FLAG $COMMON_FLAGS -std=c11 -O1 \
    -I"$REPO/package/common" \
    -I"$AUDIO/amp" \
    -I"$REPO/package/Backlight" \
    -c "$AUDIO/amp/DaguCs35l41Core.c" -o "$OUT/DaguCs35l41Core.o"
# shellcheck disable=SC2086
$CC $SYSROOT_FLAG $COMMON_FLAGS -std=c11 -O1 \
    -I"$REPO/package/common" -I"$REPO/package/Backlight" \
    -c "$REPO/package/Backlight/GeniI2c.c" -o "$OUT/GeniI2c.o"
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG $COMMON_FLAGS -std=c++17 -O1 \
    -I"$REPO/package/common" \
    -I"$AUDIO/amp" \
    -I"$REPO/package/Backlight" \
    "$AUDIO/tests/audio_amp_test.cpp" \
    "$OUT/GeniI2c.o" "$OUT/DaguCs35l41Core.o" \
    -o "$OUT/audio-amp-test"
"$OUT/audio-amp-test"

echo "== audio: GLINK + APR v2 protocol cores (loopback FIFOs, APR/Q6 builders)"
# The GLINK engine and the APR codec are pure C11 with no IOKit: the loopback test binds both
# sides of one four-word descriptor, so the whole VERSION/OPEN/intent/TX_DATA path runs here.
# shellcheck disable=SC2086
$CC $SYSROOT_FLAG $COMMON_FLAGS -std=c11 -O1 \
    -I"$REPO/package/common" -I"$AUDIO/board" -I"$AUDIO/ipc" \
    -c "$AUDIO/ipc/QcomGlink.c" -o "$OUT/QcomGlink.o"
# shellcheck disable=SC2086
$CC $SYSROOT_FLAG $COMMON_FLAGS -std=c11 -O1 \
    -I"$REPO/package/common" -I"$AUDIO/board" -I"$AUDIO/ipc" \
    -c "$AUDIO/ipc/DaguQ6Apr.c" -o "$OUT/DaguQ6Apr.o"
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG $COMMON_FLAGS -std=c++17 -O1 \
    -I"$REPO/package/common" -I"$AUDIO/board" -I"$AUDIO/ipc" \
    "$AUDIO/tests/audio_glink_apr_test.cpp" \
    "$OUT/QcomGlink.o" "$OUT/DaguQ6Apr.o" \
    -o "$OUT/audio-glink-apr-test"
"$OUT/audio-glink-apr-test"

echo "== audio: RPMh command database (144-byte header, ARC level tables)"
# DaguRpmhVote.cpp is compiled without DAGU_AUDIO_KERNEL, which is what keeps the survey, the
# RPMh vote and the SMMU code out of this binary: a parser that grew an IOKit or MMIO
# dependency would stop this translation unit from compiling.
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG $COMMON_FLAGS -std=c++17 -O1 \
    -I"$REPO/package/common" -I"$AUDIO/board" -I"$AUDIO/dsp" \
    "$AUDIO/tests/audio_cmddb_test.cpp" \
    "$AUDIO/dsp/DaguRpmhVote.cpp" \
    -o "$OUT/audio-cmddb-test"
"$OUT/audio-cmddb-test"

echo "== audio: all 4 host test suites PASS (339 + 93 + 232 + 93 = 757 checks)"

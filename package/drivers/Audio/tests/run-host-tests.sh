#!/bin/sh
# Host unit tests for package/Media/Audio (no IOKit, no device).
#
# Twelve device-free suites. Every one ends with its own summary line ("<n> checks" for eleven of
# them, "<n> passed, <m> failed" for the amplifier suite) and this script parses that count, so
# the banner below reports what actually ran instead of a hard-coded total that drifts every
# time a suite grows:
#   1. audio_ipc_fat_test.cpp    the Phase A/A2 protocol and storage cores, now the shared units
#                                package/soc/Qcom/ipc (SMEM/SMP2P/QMP), package/soc/Qcom/scm (MDT, plus the
#                                SCM/PAS pair the archive imports) and package/core/Common/fs (FAT): SMEM
#                                TOC and the APPS<->ADSP partition, SMP2P layout, the AOSS QMP read-only
#                                descriptor and state machine, the ELF32 MDT relocation math
#                                against the 37 MiB carveout, and the FAT32/FAT16 reader (plus
#                                the retail NON-HLOS image when it is present).
#   2. audio_amp_test.cpp        the CS35L41 register core and the real GENI stack
#                                (package/soc/Qcom/geni: QcomGeniSe.c, QcomGeniI2c.c,
#                                QcomGeniI2cBus.cpp) against a fake serial engine: this pins the
#                                exact frame the amplifier probe issues, both through the state
#                                machine and through the QcomGeniI2cBus calls the probe makes,
#                                plus the Tertiary TDM (6.144 MHz BCLK / DSP_A) init, power-up and
#                                power-down programs and their encodings.
#   3. audio_glink_apr_test.cpp  the GLINK state machine over a loopback pair of SMEM FIFOs
#                                (VERSION/OPEN/intents/TX_DATA/RX_DONE, a corrupt stream), the
#                                APR v2 + Q6AFE/Q6ADM/Q6ASM wire layouts including the Phase B
#                                probe packet and both of its legal answers, and the Phase E
#                                capture builders (CODEC_DMA TX config for 1ch debug and 2ch HAL
#                                mask 0x03, remote LPASS HW vote/devote, ASM read session,
#                                READ_DONE_V2, and the LIVE_REC ADM open).
#   4. audio_cmddb_test.cpp      the SM8250 command database (144-byte header, 24-byte
#                                entries, per-resource ARC level table) and the level-to-index
#                                rule the ADSP proxy vote depends on.
#   5. audio_tone_test.cpp       the Phase C playback path: the AFE_SVC_CMD_SET_PARAM clock
#                                set (0x204, 6,144,000 Hz), the 4-channel / 4-slot / 32-bit
#                                tertiary TDM frame and its {0,4,8,12} slot mapping, the ADM/ASM
#                                frames at 4 channels (including the 36-bit DMA address), the
#                                channel_mask 4-channel generator, and the engine's published
#                                geometry/ABI.
#   6. audio_abi_test.cpp        the DaguAudioAbi.h contract hal/DaguAudioPlugIn.c and the
#                                kernel user client both compile against: structure sizes, field
#                                offsets (static_assert), the three control-page regions, 'DGAU'
#                                byte order and every duplicated constant.
#   7. audio_stream_test.cpp     the Phase D/E streaming engine's pure half, linked as a real
#                                DaguAudioStream.cpp: the 4ch hardware permutation map_quad_to_tdm4
#                                ([BL,BR,TL,TR] -> [BR,BL,TL,TR]), consume_ring_to_tdm4 (4ch
#                                ring, wrap, 64-bit frame counter, underrun padding, no stale
#                                bytes), produce_stereo_to_ring (native 2ch capture ring, wrap,
#                                boundaries), ticks_per_frame_q32 and the ABI v2 geometry
#                                (512 KiB out ring / 256 KiB in ring / 1920 B 2ch period).
#   8. audio_mic_test.cpp        the Phase E microphone path's pure half, linked as a real
#                                DaguAudioMic.cpp: the Bolero DMIC_CTL / TX mux / DECN path
#                                register encodings, TX_VOL_CTL 0 dB (the +12 dB fix), the
#                                native dual-mic channel order (DEC0=AMIC5, DEC1=AMIC1), the LPI
#                                pad words, DEC/MUX offsets, the ADC clamp, the capture geometry
#                                and the DaguAudioMicSampleStats accumulator `audio.mic` feeds.
#   9. audio_wcd_test.cpp        the Phase E SoundWire/WCD938x core's pure half, linked as a real
#                                DaguSwrWcd.cpp: SWRM command packing, the 50x2 -> 50x16 frame
#                                control words and SSP period, DP port address math, update_bits,
#                                MICBIAS / 1.5 dB-per-code ADC gain encodings, chip ID, SWR TX
#                                clock-rate nibbles, ANA_TX_CHn enables, the AMIC mux (single and
#                                concurrent masks), the full dagu ADC route table (ADC2 ->
#                                MICBIAS4), the dual-mic ADC plan and its 16-write SWR DP
#                                register sequence, and every DaguSwrWcd.h register constant.
#  10. audio_plugin_test.c      the userland AudioServerPlugIn's J120 SubPortPolicy contract,
#                                linked with DaguAudioPlugIn.c and a fake control page/input ring:
#                                the 4*N-byte device 'ssrc' array (default 1-ch 'imi1', 8 B dual
#                                -> 2-ch, 4 B 'imi2' -> 1-ch from ring ch1, invalid/duplicate IDs
#                                rejected), the device-level 'sfmt'/'slay' geometry and the
#                                device/stream/control PropertiesChanged notification set, the
#                                1-ch/2-ch kInStream format list and negotiation, the preferred
#                                stereo/layout, and lock-free ReadInput sample routing (including
#                                missing-frame zeros, IN_RUNNING-off silence and clamp edges).
#  11. audio_cs35l41_dsp_test.cpp the CS35L41 Halo DSP firmware/tuning/calibration core,
#                                linked with DaguCs35l41DspCore.c: CSFW/WMFW/WMDR headers,
#                                24-bit XM unpacking and region addressing, MPU writes, the
#                                calibration checksum, malformed-input rejection and the real
#                                cs35l41 firmware files when present.
#  12. audio_acdb_test.cpp      the Qualcomm QCMSNDDB ACDB parser, linked with DaguAcdbParser.c:
#                                ACFP headers, container/chunk scanning, device/global property
#                                lookups, topology mapping, AMDB dynamic-module detection,
#                                param_hdr_v3 packing, corrupt-input rejection and the real
#                                dagu ACDB blobs under firmware/acdbdata/.
# Every suite is built with -Wall -Wextra -Werror against the host SDK, because a warning
# here is a warning in the kernel build (scripts/dagu/dagu-media-audio.py compiles the same sources
# with the XNU record's flags). The script returns non-zero as soon as one assertion fails.
set -eu

AUDIO=$(cd "$(dirname "$0")/.." && pwd -P)
REPO=$(cd "$AUDIO/../../.." && pwd -P)
CC=${CC:-clang}
CXX=${CXX:-clang++}
OUT=${TMPDIR:-/tmp}/dagu-audio-host-tests.$$
rm -rf "$OUT"
mkdir -p "$OUT"
trap 'rm -rf "$OUT"' EXIT INT TERM

# The SDK's headers, asked for with xcrun (the same toolchain the build chain uses).
SDKROOT=$(xcrun --show-sdk-path)
SYSROOT_FLAG="-isysroot $SDKROOT"
# An unsigned arm64 binary on this host is killed at exec (STAT=U) instead of failing a check,
# which would look like a hang, so every link here carries an ad-hoc signature.
CODESIGN_FLAG="-Wl,-adhoc_codesign"

COMMON_FLAGS="-Wall -Wextra -Werror"

# Total checks the suites report; each run_suite() call adds the count it parsed.
CHECKS=0

# Runs one suite, echoes its output, and accumulates the check count its own summary line
# reports. The suites use two shapes -- "<n> checks" (optionally prefixed by "PASS", "all" or a
# name) and the amplifier suite's "<n> passed, <m> failed" -- so both are recognised; the last
# matching line wins because that is the summary. A suite that fails exits non-zero and aborts
# the script here, so the count parsed below always comes from a clean run and is never zero.
run_suite() {
    if ! "$1" > "$OUT/suite.log" 2>&1; then
        cat "$OUT/suite.log"
        echo "audio: $1 FAILED" >&2
        exit 1
    fi
    cat "$OUT/suite.log"
    count=$(grep -o '[0-9][0-9]* checks' "$OUT/suite.log" | tail -n 1 | cut -d' ' -f1)
    if [ -z "$count" ]; then
        count=$(grep -o '[0-9][0-9]* passed' "$OUT/suite.log" | tail -n 1 | cut -d' ' -f1)
    fi
    if [ -z "$count" ]; then
        echo "audio: $1 printed no check count" >&2
        exit 1
    fi
    CHECKS=$((CHECKS + count))
}
echo "== audio: protocol/storage cores (package/soc/Qcom + package/core/Common/fs)"
# Wave 2 moved the five cores these suites pin out of Media/Audio: SMEM/SMP2P/QMP are
# package/soc/Qcom/ipc, the MDT parser and the SCM/PAS pair are package/soc/Qcom/scm, the FAT reader is
# package/core/Common/fs. They are compiled here as they ship (the same units libDaguQcom.a and
# libDaguCommon.a build), so the test never sees a private copy that only exists for the test.
# shellcheck disable=SC2086
$CC $SYSROOT_FLAG $COMMON_FLAGS -std=c11 -O1 \
    -I"$REPO/package" -I"$REPO/package/core/Common" -I"$REPO/package/soc/Qcom/ipc" \
    -I"$AUDIO/board" -I"$AUDIO/ipc" \
    -c "$REPO/package/soc/Qcom/ipc/QcomSmem.c" -o "$OUT/QcomSmem.o"
# shellcheck disable=SC2086
$CC $SYSROOT_FLAG $COMMON_FLAGS -std=c11 -O1 \
    -I"$REPO/package" -I"$REPO/package/core/Common" -I"$REPO/package/soc/Qcom/ipc" \
    -I"$AUDIO/board" -I"$AUDIO/ipc" \
    -c "$REPO/package/soc/Qcom/ipc/QcomSmp2p.c" -o "$OUT/QcomSmp2p.o"
# shellcheck disable=SC2086
$CC $SYSROOT_FLAG $COMMON_FLAGS -std=c11 -O1 \
    -I"$REPO/package" -I"$REPO/package/core/Common" -I"$REPO/package/soc/Qcom/ipc" \
    -I"$AUDIO/board" -I"$AUDIO/ipc" \
    -c "$REPO/package/soc/Qcom/ipc/QcomQmp.c" -o "$OUT/QcomQmp.o"
# shellcheck disable=SC2086
$CC $SYSROOT_FLAG $COMMON_FLAGS -std=c11 -O1 \
    -I"$REPO/package" -I"$REPO/package/core/Common" -I"$REPO/package/soc/Qcom/scm" \
    -c "$REPO/package/soc/Qcom/scm/QcomMdt.c" -o "$OUT/QcomMdt.o"
# shellcheck disable=SC2086
$CC $SYSROOT_FLAG $COMMON_FLAGS -std=c11 -O1 \
    -I"$REPO/package" -I"$REPO/package/core/Common" -I"$REPO/package/core/Common/fs" \
    -c "$REPO/package/core/Common/fs/DaguFatFs.c" -o "$OUT/DaguFatFs.o"
# The SCM/PAS pair is linked in as well: DagAudio imports _qcomScm* / _qcomPas*, and a host build
# of those two units is the cheapest proof that the ABI the archive imports is really there.
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG $COMMON_FLAGS -std=gnu++2b -O1 \
    -I"$REPO/package" -I"$REPO/package/core/Common" -I"$REPO/package/soc/Qcom/scm" \
    -c "$REPO/package/soc/Qcom/scm/QcomScm.cpp" -o "$OUT/QcomScm.o"
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG $COMMON_FLAGS -std=gnu++2b -O1 \
    -I"$REPO/package" -I"$REPO/package/core/Common" -I"$REPO/package/soc/Qcom/scm" \
    -c "$REPO/package/soc/Qcom/scm/QcomPas.cpp" -o "$OUT/QcomPas.o"
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG $CODESIGN_FLAG $COMMON_FLAGS -std=c++17 -O1 \
    -I"$REPO/package" \
    -I"$REPO/package/core/Common" \
    -I"$REPO/package/soc/Qcom/scm" \
    -I"$REPO/package/soc/Qcom/ipc" \
    -I"$REPO/package/core/Common/fs" \
    -I"$AUDIO/board" \
    -I"$AUDIO/ipc" \
    "$AUDIO/tests/audio_ipc_fat_test.cpp" \
    "$OUT/QcomSmem.o" "$OUT/QcomSmp2p.o" "$OUT/QcomQmp.o" "$OUT/QcomMdt.o" \
    "$OUT/DaguFatFs.o" "$OUT/QcomScm.o" "$OUT/QcomPas.o" \
    -o "$OUT/audio-ipc-fat-test"
run_suite "$OUT/audio-ipc-fat-test"

echo "== audio: CS35L41 + GENI I2C (package/soc/Qcom/geni)"
# The amplifier probe drives the real GENI stack, so the units libDaguQcom.a builds are compiled
# here exactly as they ship (scripts/dagu/dagu-qcom.py) -- not a host-side stand-in, and not a
# private copy of the transaction layer.
# shellcheck disable=SC2086
$CC $SYSROOT_FLAG $COMMON_FLAGS -std=c11 -O1 \
    -I"$REPO/package/core/Common" \
    -I"$AUDIO/amp" \
    -c "$AUDIO/amp/DaguCs35l41Core.c" -o "$OUT/DaguCs35l41Core.o"
# shellcheck disable=SC2086
$CC $SYSROOT_FLAG $COMMON_FLAGS -std=c11 -O1 \
    -I"$REPO/package/core/Common" -I"$REPO/package/core/Common/mmio" -I"$REPO/package/soc/Qcom/geni" \
    -c "$REPO/package/soc/Qcom/geni/QcomGeniSe.c" -o "$OUT/QcomGeniSe.o"
# shellcheck disable=SC2086
$CC $SYSROOT_FLAG $COMMON_FLAGS -std=c11 -O1 \
    -I"$REPO/package/core/Common" -I"$REPO/package/core/Common/mmio" -I"$REPO/package/soc/Qcom/geni" \
    -c "$REPO/package/soc/Qcom/geni/QcomGeniI2c.c" -o "$OUT/QcomGeniI2c.o"
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG $CODESIGN_FLAG $COMMON_FLAGS -std=c++17 -O1 \
    -I"$REPO/package/core/Common" -I"$REPO/package/core/Common/mmio" -I"$REPO/package/soc/Qcom/geni" \
    -I"$AUDIO/amp" \
    "$AUDIO/tests/audio_amp_test.cpp" \
    "$REPO/package/soc/Qcom/geni/QcomGeniI2cBus.cpp" \
    "$OUT/QcomGeniSe.o" "$OUT/QcomGeniI2c.o" "$OUT/DaguCs35l41Core.o" \
    -o "$OUT/audio-amp-test"
run_suite "$OUT/audio-amp-test"

echo "== audio: GLINK + APR v2 protocol cores (loopback FIFOs, APR/Q6 builders)"
# The GLINK engine and the APR codec are pure C11 with no IOKit: the loopback test binds both
# sides of one four-word descriptor, so the whole VERSION/OPEN/intent/TX_DATA path runs here.
# The engine is package/soc/Qcom/ipc/QcomGlink.c (libDaguQcom.a); DaguQ6Apr.c is the APR client on top
# of it and owns qcom_glink_open_apr(), the "apr_audio_svc" channel and its 512 B x 8 intent pool.
# shellcheck disable=SC2086
$CC $SYSROOT_FLAG $COMMON_FLAGS -std=c11 -O1 \
    -I"$REPO/package" -I"$REPO/package/core/Common" -I"$REPO/package/soc/Qcom/ipc" \
    -I"$AUDIO/board" -I"$AUDIO/ipc" \
    -c "$REPO/package/soc/Qcom/ipc/QcomGlink.c" -o "$OUT/QcomGlink.o"
# shellcheck disable=SC2086
$CC $SYSROOT_FLAG $COMMON_FLAGS -std=c11 -O1 \
    -I"$REPO/package" -I"$REPO/package/core/Common" -I"$REPO/package/soc/Qcom/ipc" \
    -I"$AUDIO/board" -I"$AUDIO/ipc" \
    -c "$AUDIO/ipc/DaguQ6Apr.c" -o "$OUT/DaguQ6Apr.o"
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG $CODESIGN_FLAG $COMMON_FLAGS -std=c++17 -O1 \
    -I"$REPO/package" -I"$REPO/package/core/Common" -I"$REPO/package/soc/Qcom/ipc" \
    -I"$AUDIO/board" -I"$AUDIO/ipc" \
    "$AUDIO/tests/audio_glink_apr_test.cpp" \
    "$OUT/QcomGlink.o" "$OUT/DaguQ6Apr.o" \
    -o "$OUT/audio-glink-apr-test"
run_suite "$OUT/audio-glink-apr-test"

echo "== audio: RPMh command database (144-byte header, ARC level tables)"
# DaguRpmhVote.cpp is compiled without DAGU_AUDIO_KERNEL, which is what keeps the survey, the
# RPMh vote and the SMMU code out of this binary: a parser that grew an IOKit or MMIO
# dependency would stop this translation unit from compiling.
#
# The real package/soc/Qcom/rpmh/DaguRpmh.cpp is linked in because the parser forwards to
# dagu_qcom::ParseCmdDbEntry / LookupLevelIndex (one database geometry for Audio, UsbDagu and
# Video) and the level-index rule lives there. Built without -DKERNEL, that unit contains its
# pure half only: if those two functions ever grew a kernel dependency, this link would fail.
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG $CODESIGN_FLAG $COMMON_FLAGS -std=c++17 -O1 \
    -I"$REPO/package" -I"$REPO/package/core/Common" \
    -I"$AUDIO/board" -I"$AUDIO/dsp" \
    "$AUDIO/tests/audio_cmddb_test.cpp" \
    "$AUDIO/dsp/DaguRpmhVote.cpp" \
    "$REPO/package/soc/Qcom/rpmh/DaguRpmh.cpp" \
    -o "$OUT/audio-cmddb-test"
run_suite "$OUT/audio-cmddb-test"

echo "== audio: Phase C tone engine (TDM frame, clock set, 4-channel generator)"
# DaguQ6Apr.c again, this time with the Phase C half: AFE_SVC_CMD_SET_PARAM clock set,
# the 4-channel TDM frame and the channel_mask generator. The GLINK engine object from suite 3 is
# linked in because DaguQ6Apr.c also defines qcom_glink_open_apr() (it calls qcom_glink_channel). DaguAudioTone.cpp itself is the
# IOKit half (MMIO + IOBufferMemoryDescriptor) and only its header is compiled here, which is
# what pins the engine's published geometry and ABI without pulling in the kernel.
# shellcheck disable=SC2086
$CC $SYSROOT_FLAG $COMMON_FLAGS -std=c11 -O1 \
    -I"$REPO/package" -I"$REPO/package/core/Common" -I"$REPO/package/soc/Qcom/ipc" \
    -I"$AUDIO/board" -I"$AUDIO/ipc" \
    -c "$AUDIO/ipc/DaguQ6Apr.c" -o "$OUT/DaguQ6Apr-tone.o"
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG $CODESIGN_FLAG $COMMON_FLAGS -std=c++17 -O1 \
    -I"$REPO/package" -I"$REPO/package/core/Common" -I"$REPO/package/soc/Qcom/ipc" \
    -I"$AUDIO/board" -I"$AUDIO/ipc" -I"$AUDIO/dsp" \
    "$AUDIO/tests/audio_tone_test.cpp" \
    "$OUT/DaguQ6Apr-tone.o" "$OUT/QcomGlink.o" \
    -o "$OUT/audio-tone-test"
run_suite "$OUT/audio-tone-test"

echo "== audio: DaguAudioAbi.h contract (sizes, offsets, control-page regions, constants)"
# Suite 6 is header-only: DaguAudioAbi.h is the single contract, so the test needs no object.
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG $CODESIGN_FLAG $COMMON_FLAGS -std=c++17 -O1 \
    -I"$REPO/package/core/Common" \
    -I"$AUDIO/board" \
    "$AUDIO/tests/audio_abi_test.cpp" \
    -o "$OUT/audio-abi-test"
run_suite "$OUT/audio-abi-test"

echo "== audio: Phase D/E stream engine (4ch TDM permutation, 2ch capture ring, host-clock ticks)"
# DaguAudioStream.cpp is linked as shipped: without KERNEL/DAGU_AUDIO_KERNEL the IOKit half is
# compiled out, so this pins the three helpers the period loop calls and nothing else.
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG $CODESIGN_FLAG $COMMON_FLAGS -std=c++17 -O1 \
    -I"$REPO/package/core/Common" \
    -I"$AUDIO/board" \
    -I"$AUDIO/dsp" \
    "$AUDIO/tests/audio_stream_test.cpp" \
    "$AUDIO/dsp/DaguAudioStream.cpp" \
    -o "$OUT/audio-stream-test"
run_suite "$OUT/audio-stream-test"

echo "== audio: Phase E microphone path (0 dB TX gain, dual-mic order, LPI pads, capture stats)"
# DaguAudioMic.cpp is linked as shipped: without KERNEL/DAGU_AUDIO_KERNEL the IOKit/APR half is
# compiled out, so this pins the register arithmetic and the sample accumulator the `audio.mic`
# capture loop feeds, and nothing else.
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG $CODESIGN_FLAG $COMMON_FLAGS -std=c++17 -O1 \
    -I"$REPO/package/core/Common" \
    -I"$AUDIO/dsp" \
    "$AUDIO/tests/audio_mic_test.cpp" \
    "$AUDIO/dsp/DaguAudioMic.cpp" \
    -o "$OUT/audio-mic-test"
run_suite "$OUT/audio-mic-test"

echo "== audio: WCD938x + SoundWire v1.5 core (SWRM, dual-mic plan/DP sequence, ADC routes)"
# DaguSwrWcd.cpp is linked as shipped: without KERNEL/DAGU_AUDIO_KERNEL only the pure register
# arithmetic exists, which is exactly what `audio.wcd` reports over and DaguAudioMic.cpp drives.
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG $CODESIGN_FLAG $COMMON_FLAGS -std=c++17 -O1 \
    -I"$REPO/package/core/Common" \
    -I"$AUDIO/dsp" \
    "$AUDIO/tests/audio_wcd_test.cpp" \
    "$AUDIO/dsp/DaguSwrWcd.cpp" \
    -o "$OUT/audio-wcd-test"
run_suite "$OUT/audio-wcd-test"

echo "== audio: DaguAudioPlugIn userland contract (dynamic 1/2-ch mic, ssrc array, sfmt/slay)"
# The plug-in is compiled into the test translation unit against a fake DaguAudioControl page
# and input ring, so the real property handlers and DoIOOperation ReadInput run with no IOKit
# service. It pins the 4*N-byte 'ssrc' array and the device/stream notifications J120's
# SubPortPolicy waits for when its active mic count switches between 1 and 2.
# shellcheck disable=SC2086
$CC $SYSROOT_FLAG $CODESIGN_FLAG $COMMON_FLAGS -std=c11 -O1 \
    -I"$REPO/package/core/Common" \
    -I"$AUDIO/board" \
    "$AUDIO/tests/audio_plugin_test.c" \
    -framework CoreFoundation -framework CoreAudio -framework IOKit \
    -o "$OUT/audio-plugin-test"
run_suite "$OUT/audio-plugin-test"

echo "== audio: CS35L41 Halo DSP firmware core (CSFW/WMFW/WMDR parsing, 24-bit unpack, calibration)"
# DaguCs35l41DspCore.c is the pure-C parser/emitter half: no IOKit, no MMIO, no logging.
# shellcheck disable=SC2086
$CC $SYSROOT_FLAG $COMMON_FLAGS -std=c11 -O1 \
    -I"$REPO/package/core/Common" \
    -I"$AUDIO/amp" \
    -c "$AUDIO/amp/DaguCs35l41DspCore.c" -o "$OUT/DaguCs35l41DspCore.o"
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG $CODESIGN_FLAG $COMMON_FLAGS -std=c++17 -O1 \
    -I"$REPO/package/core/Common" \
    -I"$AUDIO/amp" \
    "$AUDIO/tests/audio_cs35l41_dsp_test.cpp" \
    "$OUT/DaguCs35l41DspCore.o" \
    -o "$OUT/audio-cs35l41-dsp-test"
run_suite "$OUT/audio-cs35l41-dsp-test"

echo "== audio: Qualcomm ACDB parser (ACFP/QCMSNDDB, topology map, param_hdr_v3)"
# DaguAcdbParser.c is freestanding: no IOKit, no heap allocation, no static constructors.
# shellcheck disable=SC2086
$CC $SYSROOT_FLAG $COMMON_FLAGS -std=c11 -O1 \
    -I"$REPO/package/core/Common" \
    -I"$AUDIO/dsp" \
    -c "$AUDIO/dsp/DaguAcdbParser.c" -o "$OUT/DaguAcdbParser.o"
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG $CODESIGN_FLAG $COMMON_FLAGS -std=c++17 -O1 \
    -I"$REPO/package/core/Common" \
    -I"$AUDIO/dsp" \
    "$AUDIO/tests/audio_acdb_test.cpp" \
    "$OUT/DaguAcdbParser.o" \
    -o "$OUT/audio-acdb-test"
run_suite "$OUT/audio-acdb-test"

echo "== audio: all 12 host test suites PASS ($CHECKS checks)"

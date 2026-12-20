/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Phase E/F on dagu (Xiaomi Pad 6, SM8250-AC): the WCD938x analog microphone path -- four
 * on-board AMICs -> ADC1..4 -> SoundWire v1.5 `swr2 @ 0x03230000` -> Bolero TX macro DEC0/DEC1 --
 * the native 2ch HAL capture and the single-mic `audio.mic` diagnostic.
 *
 * What this unit owns
 * -------------------
 *   APPS memory (32 KiB physically contiguous, < 4 GiB)
 *     -> Q6ASM session 2 / stream 1 (OPEN_READ_V3, MEM_MAP, ENC_CFG_PCM_V2, RUN_V2, READ_V2 x N,
 *        one READ_DONE_V2 event per 10 ms period)
 *       -> Q6ADM COPP (DEVICE_OPEN_V5 LIVE_REC, MATRIX_MAP_V5 session 2 -> COPP)
 *         -> Q6AFE port 0xB037 (TX_CODEC_DMA_TX_3, CODEC_DMA_CONFIG 48 kHz / 16-bit)
 *            HAL capture: 2 ch / active channel mask 0x03 (DEC0 + DEC1)
 *            `audio.mic` debug: 1 ch / active channel mask 0x01 (DEC0 only)
 *           -> Bolero TX macro DEC0/DEC1: ADC_MUXn_CFG1 = SWR_MIC,
 *              ADC_MUXn_CFG0 = smic_mux_text[adc + 1], TX_PATH_CFG0 = AMIC
 *              (ADC_DMIC_SEL = 0, 75 Hz HPF), TX_VOL_CTL = 0x00 (0 dB)
 *             -> TX SoundWire master `swr2 @ 0x03230000` (frame 50 x 16, master DP2/DP3)
 *               -> WCD938x TX slave: MICBIAS1..4 at 2750 mV, analog gain code 12 (+18.0 dB)
 *                 -> the four on-board analog MEMS capsules.
 *
 * HAL capture channel order (J120 native dual mic, DaguAudioAbi.h):
 *   ch0 = Top/AMIC5: WCD ADC4 (INP5), MICBIAS3, SWR ADC3 -> Bolero DEC0
 *   ch1 = Main/AMIC1: WCD ADC1 (INP1), MICBIAS1, SWR ADC0 -> Bolero DEC1
 * `audio.mic <0..3> <ms>` still selects one codec ADC into DEC0 for single-microphone calibration.
 *
 * The board has no Bolero digital microphones: the four capsules are analog and reach the TX macro
 * through the codec. `DaguSwrWcd` (package/Audio/dsp/DaguSwrWcd.cpp) owns everything from the LPI
 * pads GPIO 0/1/2 (`tx_swr_clk` / `tx_swr_data1` / `tx_swr_data2`) down to the codec's ADC, so this
 * unit only chooses which ADC each Bolero decimator listens to. The LPI GPIO 6/7/8/9 DMIC pads are left untouched
 * (empty copper), and the DMIC register encodings below stay because the host tests pin them and
 * another board may wire the pads.
 *
 * The hardware differences from the j716f reference board (J716fAdspProbe.cpp:1882-2030)
 * ------------------------------------------------------------------------------------------
 *   1. There is NO PMIC `DMIC_EN` / `DMIC_SEL` GPIO on dagu, and no DMIC on the LPI pads either.
 *      The reference pulls PM8150B GPIO 12 low (enable, active-low) and GPIO 1 high (select) over
 *      SPMI before it touches the macros; dagu's stock DT has no such property (no `qcom,dmic-*`
 *      PMIC pin, no `pm8150b-gpios` entry for the codec), so there is nothing to program and this
 *      unit must not send SPMI writes to a PMIC pin that the board does not describe. The pads
 *      this path needs are GPIO 0/1/2 (TX SoundWire clock/data), programmed by DaguSwrWcd, and
 *      the four MICBIAS rails (2750 mV, `qcom,cdc-micbiasN-mv`) are the codec's own, written over
 *      SoundWire.
 *   2. The capture DMA addresses are the same `pa | (1 << 32)` stream-tagged form as Phase C
 *      (36-bit stream address through the bypassed apps-SMMU), not an ion handle.
 *
 * Why the votes come first
 * ------------------------
 * 0x032x0000 (TX macro) and 0x03370000 (VA macro) are LPASS hardware blocks owned by the ADSP:
 * until the ADSP grants the remote LPASS vote for MACRO_BLOCK and DCODEC_BLOCK, an APPS write to
 * those windows can fault the ADSP or be silently dropped by the block gating. The two
 * AFE_CMD_LPASS_HW_VOTE commands (macro block 3, dcodec block 4) must therefore be acknowledged
 * before step 5 maps a single macro page, and a cold ADSP answers them with
 * APR_BASIC_RSP_RESULT status 22 (ADSP_ENOTREADY) for up to ~2.5 s, so both are retried.
 * The same status-22 retry guards the first Bolero MCLK vote: the v16b Phase D bring-up lost
 * 2.5 s to exactly that answer on a cold AFE.
 *
 * Register map (all verified against the stock DT / lpass-tx-macro.c / lpass-va-macro.c)
 * ---------------------------------------------------------------------------------------
 *   LPI TLMM, stride 0x1000: +0x00 CTL (func 1 = 0x04, 8 mA = 0xC0, OE = 0x200), +0x04 VAL.
 *     GPIO 0/1/2 (TX SoundWire clock/data) belong to DaguSwrWcd. GPIO 6/7/8/9 (DMIC01 clk/data,
 *     DMIC23 clk/data) are NOT driven on dagu: the copper is empty, so `configLpiPins` is gone
 *     from DaguAudioMic.cpp and only the pure pad encodings below remain (host-test pinned).
 *   VA macro: CORE_ID_0..2 0xC0/0xC4/0xC8, MCLK_CONTROL 0x00, FS_CNT_CONTROL 0x04,
 *             TOP_CFG0 0x80 (bit 1 = FS_BROADCAST_EN), DMIC_CFG 0x94 (bit 7 = RESET_ALL_DMICS),
 *             DMIC0_CTL 0x84 / DMIC1_CTL 0x88 (bit 0 = ENABLE, bits 3:1 = DIV).
 *   TX macro: MCLK_CONTROL 0x00, FS_CNT_CONTROL 0x04, FREQ_MCLK 0x90,
 *             DEC0 base 0x0400 = 0x0400 + 0x80 * 0 (PATH_CTL +0, PATH_CFG0 +4, VOL_CTL +0xC,
 *             PATH_SEC2 +0x18), ADC mux base 0x0110 = 0x0100 + 8 * 2 (CFG0 +0, CFG1 +4).
 *   TX mux:   ADC_MUX2_CFG1 (+0x0114) bits 1:0 = source, 0 = MSM_DMIC and 1 = SWR_MIC;
 *             ADC_MUX2_CFG0 (+0x0110) bits 3:0 = SWR_MIC0..3, i.e. the codec's ADC1..4.
 *   TX path:  TX2_TX_PATH_CFG0 (+0x0504) bit 7 = ADC_DMIC_SEL, so 0 = AMIC/SWR_MIC path.
 * Host testability (D-019)
 * ------------------------
 * Everything in the first half of this header is pure arithmetic on the register values above;
 * package/Audio/tests/audio_mic_test.cpp compiles package/Audio/dsp/DaguAudioMic.cpp without
 * KERNEL/DAGU_AUDIO_KERNEL and pins every encoding, so the MMIO sequence cannot drift from what
 * the host test verifies. The IOKit/APR half is compiled out on the host, exactly like
 * DaguAudioStream.cpp and DaguAudioTone.cpp.
 *
 * D-019: "types.h" spellings only, DebugUtil v2 only, no static constructor. */
#ifndef DAGU_AUDIO_MIC_H
#define DAGU_AUDIO_MIC_H

#include "types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- single-mic diagnostic capture geometry (`audio.mic`): 10 ms, one 16-bit mono channel ----
 * 48 kHz / 100 = 480 frames per 10 ms, x 1 channel x 2 bytes = 960 bytes per DMA slot.
 * Eight slots rotate in the 32 KiB temporary buffer; four reads stay in flight. 200 periods =
 * the 2.0 s default diagnostic capture. The HAL 2ch path lives in DaguAudioStream.cpp and uses
 * 1920-byte periods (480 frames x 2 ch x 2 B). */
#define DAGU_AUDIO_MIC_DMA_BYTES       0x8000u  /* 32 KiB physically contiguous, < 4 GiB */
#define DAGU_AUDIO_MIC_PERIOD_MS       10u
#define DAGU_AUDIO_MIC_SLOT_BYTES      960u     /* 480 frames x 1 ch x 16 bit */
#define DAGU_AUDIO_MIC_SLOTS           8u
#define DAGU_AUDIO_MIC_IN_FLIGHT       4u
#define DAGU_AUDIO_MIC_SESSION         2u       /* ASM session 2: the capture session */
#define DAGU_AUDIO_MIC_STREAM          1u
#define DAGU_AUDIO_MIC_DSP_SID_SHIFT   32u
#define DAGU_AUDIO_MIC_DSP_STREAM      1u       /* DAGU_ADSP_SMMU_SID & 0xf */

/* Duration of the diagnostic capture, clamped to a range that is long enough to see a level and
 * short enough that a stuck read cannot hang the console command for minutes. */
#define DAGU_AUDIO_MIC_MIN_MS          200u
#define DAGU_AUDIO_MIC_MAX_MS          5000u
#define DAGU_AUDIO_MIC_DEFAULT_MS      2000u
/* The loop deadline is the capture duration plus this slack: the ADSP delivers the last reads a
 * few ms late, but a capture that runs away must not keep the buffer pinned. */
#define DAGU_AUDIO_MIC_DEADLINE_SLACK_MS 1500u

/* Return codes of this unit. Positive values are never returned. */
enum {
    DaguAudioMicOk = 0,
    DaguAudioMicArgument = -1,   /* a null output, or a duration/decimator out of range */
    DaguAudioMicNotOpen = -2,    /* the APR link is not open and the ADSP could not be booted */
    DaguAudioMicNoMemory = -3,   /* the 32 KiB contiguous DMA buffer is unavailable */
    DaguAudioMicVote = -4,       /* a remote LPASS hardware vote was refused */
    DaguAudioMicClock = -5,      /* VA_CORE_MCLK / TX_CORE_MCLK never came up */
    DaguAudioMicMap = -6,        /* an LPI TLMM / VA macro / TX macro window could not be mapped */
    DaguAudioMicLinkError = -7,  /* the transport failed (send, reply timeout or foreign opcode) */
    DaguAudioMicAdspError = -8,  /* the ADSP answered a command with a non-zero status */
    DaguAudioMicNoDma = -9,      /* the ADSP never mapped the buffer or never reported a read */
    DaguAudioMicDma = -10,       /* a READ_DONE_V2 event carried a non-zero status */
    DaguAudioMicTimeout = -11,   /* the capture deadline passed before every period arrived */
    DaguAudioMicBusy = -16,      /* the stream engine is capturing, or another mic test owns it */
    DaguAudioMicCodec = -17,     /* the WCD938x side refused (see `audio.wcd` for its stage/rc) */
};

/* Where a call is (and, negated, where it stopped when rc != 0). Setup occupies 1..9 and the
 * diagnostic capture continues 10..20, so one number says the whole story. */
enum {
    DaguAudioMicStageIdle = 0,
    DaguAudioMicStageLink = 1,       /* "apr_audio_svc" open (boot the ADSP if needed) */
    DaguAudioMicStageMacroVote = 2,  /* AFE LPASS HW VOTE, MACRO_BLOCK = 3 */
    DaguAudioMicStageDcodecVote = 3, /* AFE LPASS HW VOTE, DCODEC_BLOCK = 4 */
    DaguAudioMicStageClocks = 4,     /* VA_CORE / VA_CORE_2X / TX_CORE / TX_CORE_NPL MCLKs */
    DaguAudioMicStageMaps = 5,       /* LPI TLMM + VA macro + TX macro windows */
    DaguAudioMicStageSwrWcd = 6,      /* LPI GPIO 0/1/2, swr2 master, WCD938x probe+init */
    DaguAudioMicStageVaMacro = 7,     /* VA macro FSGEN + DMIC0/1 2.4 MHz clocks */
    DaguAudioMicStageTxMacro = 8,     /* TX macro MCLK + FS counter */
    DaguAudioMicStageDmic = 9,        /* DEC0/DEC1 -> SWR_MIC(ADCn), AMIC cfg, 0 dB */
    DaguAudioMicStageCdcCfg = 10,    /* AFE CODEC_DMA_CONFIG on port 0xB037 */
    DaguAudioMicStageStart = 11,     /* AFE DEVICE_START */
    DaguAudioMicStageAdmOpen = 12,   /* ADM DEVICE_OPEN_V5 (LIVE_REC) */
    DaguAudioMicStageAsmOpen = 13,   /* ASM OPEN_READ_V3 session 2 */
    DaguAudioMicStageMemMap = 14,    /* ASM SHARED_MEM_MAP_REGIONS */
    DaguAudioMicStageFormat = 15,    /* ASM ENC_CFG_PCM_V2 (1 ch, 16 bit, 48 kHz) */
    DaguAudioMicStageMatrix = 16,    /* ADM MATRIX_MAP_V5 MATRIX_AUDIO_TX */
    DaguAudioMicStageRun = 17,       /* ASM SESSION_RUN_V2 */
    DaguAudioMicStageRead = 18,      /* the READ_V2 loop */
    DaguAudioMicStageTeardown = 19,
    DaguAudioMicStageDone = 20,
};

/* ---- pure Bolero / LPI register encoding ----------------------------------------------------
 *
 * The five mask helpers take the current register value and apply only the fields they own, so
 * the reserved bits another driver (or the boot loader) left set are never clobbered. */

/* CDC_DMIC_CTL fields: bit 0 ENABLE, bits 3:1 DIV (2 = 2.4 MHz). */
UINT32 dagu_bolero_dmic_ctl_value(UINT32 div_code, BOOL enable);

/* CDC_TX_INP_MUX_ADC_MUX2_CFG0 bits 7:4 = DMIC input 1..4; 0 is "no input", so DMIC index n
 * maps to n + 1. An out-of-range index falls back to DMIC0 (the clamp contract). */
UINT32 dagu_bolero_tx_mux_cfg0_update(UINT32 prev, UINT32 dmic_idx);

/* CDC_TX_INP_MUX_ADC_MUX2_CFG1 bits 1:0 = ADC input source; 0 = MSM_DMIC. */
UINT32 dagu_bolero_tx_mux_cfg1_update(UINT32 prev);

/* CDC_TX2_TX_PATH_CTL: bits 5:0 = clock enable (bit 5) + mute (bit 4) + rate code (0x04 =
 * 48 kHz). Everything above bit 5 is preserved. */
UINT32 dagu_bolero_tx_path_ctl_value(UINT32 prev, BOOL clk_en, BOOL mute);

/* CDC_TX2_TX_PATH_CFG0: bit 7 ADC_DMIC_SEL = 1, bits 6:5 HPF (1 = 75 Hz), bit 2/1 cleared
 * (ADC_MODE = default). 0xA0 is the resulting fixed part. */
UINT32 dagu_bolero_tx_path_cfg0_update(UINT32 prev);

/* CDC_TXx_TX_VOL_CTL: signed 8-bit 1 dB/code digital gain (0x00 = 0 dB, 0x0C = +12 dB, 0xAC =
 * -84 dB, the value the vendor's mute helper writes). Clamped to [-128, +127]. The stock dagu
 * endfire capture paths leave TX_DEC0/1 Volume at 84 = 0 dB; the +12 dB the driver used to
 * hard-code is what amplified the codec noise floor 4x. */
UINT32 dagu_bolero_tx_vol_ctl_value(INT32 gain_db);

/* ---- the SWR_MIC side of the same two registers (the path `audio.mic` actually drives) --------
 *
 * DEC0 can listen to either the four Bolero DMIC pads or the WCD938x over `swr2`. The three helpers
 * below are the WCD938x half: they own exactly the fields the DMIC helpers own, so switching a
 * decimator between the two sources never touches a reserved bit. */

/* CDC_TX_INP_MUX_ADC_MUX2_CFG1 bits 1:0 = 1: SWR_MIC instead of MSM_DMIC (the DMIC helper writes
 * 0 into the same field). 0x1 is the vendor's `SWR_MIC` enum value. */
UINT32 dagu_bolero_tx_mux_cfg1_swr_mic(UINT32 prev);

/* CDC_TX_INP_MUX_ADC_MUX2_CFG0 bits 3:0, indexed by the vendor's `smic_mux_text[]`
 * (tx-macro.c:1383-1387). The field is ONE-BASED: 0 = ZERO (no input at all), 1..4 = ADC0..ADC3
 * = the WCD938x's ADC1..ADC4, 5..12 = SWR_DMIC0..SWR_DMIC7. `adc_idx` here is dagu's 0-based
 * ADC number, so the written value is `adc_idx + 1`; an out-of-range index clamps to ADC0 (1),
 * the same clamp contract the DMIC helper uses. */
UINT32 dagu_bolero_tx_mux_cfg0_swr_mic(UINT32 prev, UINT32 adc_idx);

/* CDC_TX2_TX_PATH_CFG0 for an analog mic: bit 7 ADC_DMIC_SEL = 0 (AMIC, not a DMIC pad), bits 6:5
 * HPF = 1 (75 Hz), bits 2:1 ADC_MODE = 0. 0x20 is the resulting fixed part; 0xE6 is everything
 * this function owns. */
UINT32 dagu_bolero_tx_path_cfg0_amic(UINT32 prev);

/* LPI TLMM pad encodings: func 1 = 0x04, 8 mA = 0xC0, output enable = 0x200, VAL bit 1 = high. */
UINT32 dagu_bolero_lpi_clk_cfg(VOID);  /* 0x2C4: func1 | 8 mA | OE */
UINT32 dagu_bolero_lpi_clk_val(VOID);  /* 0x002: OUT_HIGH */
UINT32 dagu_bolero_lpi_data_cfg(VOID); /* 0x0C4: func1 | 8 mA | input */

/* Decimator register offsets: DEC n occupies 0x0400 + 0x80 * n, its ADC mux 0x0100 + 8 * n. */
UINT32 dagu_bolero_tx_dec_offset(UINT32 dec_idx);
UINT32 dagu_bolero_tx_mux_offset(UINT32 dec_idx);

/* ADC index clamp used by the console helper and by the hardware entry points (0..3). The same
 * 0..3 window the DMIC path used, now naming WCD938x ADC1..ADC4. */
UINT32 dagu_audio_mic_clamp_dmic(UINT32 idx);

/* ---- native dual-mic HAL capture (2ch, J120 order) ---------------------------------------- */
#define DAGU_AUDIO_MIC_DUAL_ADC_TOP    3u   /* AMIC5: WCD ADC4 (INP5), MICBIAS3, SWR ADC3 */
#define DAGU_AUDIO_MIC_DUAL_ADC_MAIN   0u   /* AMIC1: WCD ADC1 (INP1), MICBIAS1, SWR ADC0 */
#define DAGU_AUDIO_MIC_DUAL_ADC_MASK   ((1u << DAGU_AUDIO_MIC_DUAL_ADC_TOP) | \
                                        (1u << DAGU_AUDIO_MIC_DUAL_ADC_MAIN))
/* WCD938x analog gain is 1.5 dB/code (0..20 = 0..+30.0 dB). The default is code 12 = +18.0 dB,
 * the measured sweet spot under the iPadOS J120 DSP chain (whose ~+20 dB digital makeup made
 * stock Android's code 20 = +30.0 dB read +12 dB hotter); `audio.mic gain [0..20]` tunes it
 * live. */
#define DAGU_AUDIO_MIC_DUAL_GAIN_CODE  12u
#define DAGU_AUDIO_MIC_DUAL_DECIMATORS 2u

/* Which codec ADC (0..3) the dual-mic pair routes into Bolero DEC `dec_idx`:
 * DEC0 -> ADC3 (AMIC5/Top, ch0), DEC1 -> ADC0 (AMIC1/Main, ch1). 0xFF for any other decimator. */
UINT32 dagu_audio_mic_dual_adc_for_dec(UINT32 dec_idx);

/* ---- sample statistics (pure: the capture loop feeds every 10 ms period through this) ---- */
typedef struct {
    UINT32 samples;   /* total 16-bit samples accumulated */
    UINT32 nonzero;   /* samples that were not digital silence */
    INT32 peak;       /* largest |sample| seen (32768 for -32768) */
    INT32 min_val;    /* most negative sample (32767 until the first sample) */
    INT32 max_val;    /* most positive sample (-32768 until the first sample) */
    UINT64 sum_abs;   /* sum of |sample|, 64-bit so a long capture cannot wrap */
    INT32 mean_abs;   /* sum_abs / samples, recomputed on every accumulate */
} DaguAudioMicSampleStats;

/* Reset to the empty-accumulator state: min_val = 32767, max_val = -32768, everything else 0. */
VOID dagu_audio_mic_stats_init(DaguAudioMicSampleStats *st);

/* Feed `count` little-endian 16-bit samples. abs(-32768) is evaluated in INT32 (32768), so the
 * full-scale negative sample cannot overflow a signed 16-bit negation. */
VOID dagu_audio_mic_stats_accumulate(DaguAudioMicSampleStats *st, const INT16 *pcm,
                                     UINT32 count);

#if defined(KERNEL) || defined(DAGU_AUDIO_KERNEL)

/* The module's cached hardware state. `stage` is the DaguAudioMicStage* the last setup reached
 * (negated on failure), the two handles are the ADSP's opaque LPASS vote clients. */
typedef struct {
    BOOL ready;               /* macros configured, swr2 + WCD938x up, at least one DEC routed */
    INT32 stage;              /* DaguAudioMicStage*, negated when that step failed */
    INT32 last_rc;            /* 0 or the last failure of setup/select */
    UINT32 dmic_idx;          /* single-mic DEC0 ADC (0..3); for dual, the DEC0/Top ADC (3) */
    UINT32 va_core_id;        /* VA macro CORE_ID_0..2, packed 0x00ID0ID1ID2 */
    UINT32 clk_mask;          /* bit i = clock i at 19.2 MHz, bit i+4 = it fell back to 9.6 MHz */
    UINT32 macro_vote_handle; /* AFE LPASS HW VOTE client handle for MACRO_BLOCK */
    UINT32 dcodec_vote_handle;/* ... for DCODEC_BLOCK */
    BOOL dual;                /* TRUE while DEC0+DEC1 hold the 2ch pair (ch0=AMIC5, ch1=AMIC1) */
    UINT32 adc_mask;          /* bit n = WCD ADC(n+1) enabled; 0x9 for the dual-mic pair */
    UINT32 gain_code;         /* WCD938x analog gain code (12 = +18.0 dB default, tunable 0..20) */
} DaguAudioMicHwState;

/* One diagnostic capture (`audio.mic`): `rc` is the DaguAudioMic* code, `stats` is what the
 * samples actually looked like. asked/got are the READ_V2 commands sent and their completions,
 * bytes the number of PCM bytes accumulated, elapsed_ms the wall time of the whole call. */
typedef struct {
    INT32 rc;
    INT32 stage;              /* DaguAudioMicStage*, negated when that step failed */
    UINT32 dmic_idx;
    UINT32 va_core_id;
    UINT32 clk_mask;
    UINT32 asked;
    UINT32 got;
    UINT32 bytes;
    UINT32 elapsed_ms;
    DaguAudioMicSampleStats stats;
} DaguAudioMicTestResult;

/* Boots the ADSP if the link is not open, takes the two LPASS hardware votes, enables the four
 * Bolero MCLKs (19.2 MHz, per-clock fallback to 9.6 MHz), maps the LPI TLMM / VA macro / TX macro
 * windows, brings up `swr2` plus the WCD938x (DaguSwrWcd) and routes WCD938x ADC `adc_idx + 1` into
 * DEC0 over SWR_MIC, unmuted.
 * Idempotent: a ready module only switches the codec channel and the decimator when the index
 * changed. A WCD938x failure returns DaguAudioMicCodec with the probe's own stage/rc left in
 * `audio.wcd`. */
INT32 dagu_audio_mic_hw_setup(UINT32 dmic_idx);

/* Native HAL capture: brings the same macros/codec up if needed, then enables both WCD938x
 * ADCs at once (ADC4/AMIC5 + ADC1/AMIC1, MICBIAS3+MICBIAS1, gain code 12 = +18.0 dB) and routes
 * SWR ADC3 -> DEC0 (ch0 Top) and SWR ADC0 -> DEC1 (ch1 Main), 0 dB digital, both unmuted.
 * Idempotent; replaces a previous single-mic selection instead of inheriting it. */
INT32 dagu_audio_mic_hw_setup_dual(VOID);

/* Selects WCD938x ADC 0..3 into DEC0 (clamped), setting the hardware up on the first call.
 * This is the `audio.mic` single-microphone diagnostic and always returns to 1ch DEC0 mode. */
INT32 dagu_audio_mic_select_dmic(UINT32 dmic_idx);

/* Runtime WCD938x analog ADC gain tuning (`audio.mic gain [0..20]`): code 0..20 = 0..+30.0 dB at
 * 1.5 dB/code, clamped. The configured default is DAGU_AUDIO_MIC_DUAL_GAIN_CODE (12 = +18.0 dB).
 * get returns the configured code; set stores it and, when the mic path is live, rewrites
 * ANA_TX_CHn[4:0] on every active ADC without reprogramming the DP ports. */
UINT32 dagu_audio_mic_get_gain_code(VOID);
INT32 dagu_audio_mic_set_gain_code(UINT32 gain_code);

/* TRUE once the macros are configured, the WCD938x is up and DEC0 is live. */
BOOL dagu_audio_mic_hw_ready(VOID);

/* Copies the cached hardware state into *out (null is ignored). */
VOID dagu_audio_mic_get_hw_state(DaguAudioMicHwState *out);

/* The diagnostic capture: 2 s of raw 48 kHz / 16-bit / mono PCM from codec ADC `adc_idx`, reduced
 * to the sample statistics (zeros, DC level, peak, min/max, nonzero count). duration_ms is clamped
 * to [200, 5000] (0 = 2000). Refuses with DaguAudioMicBusy while the Phase D stream engine is
 * capturing or a second test owns the path. The heart of `audio.mic`. */
INT32 dagu_audio_mic_capture_test(UINT32 dmic_idx, UINT32 duration_ms,
                                  DaguAudioMicTestResult *out);

/* The cached result of the last capture_test (never null; Idle before the first call). */
const DaguAudioMicTestResult *dagu_audio_mic_last_result(VOID);

#endif /* KERNEL || DAGU_AUDIO_KERNEL */

#ifdef __cplusplus
}
#endif

#endif /* DAGU_AUDIO_MIC_H */

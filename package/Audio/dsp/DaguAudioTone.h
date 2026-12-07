/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Phase C on dagu (Xiaomi Pad 6, SM8250-AC): play a sine tone out of the tertiary TDM port
 * (0x9020) with a CS35L41-compatible bit clock, through the ADSP's own DMA path.
 *
 * The signal chain this unit owns, top to bottom:
 *
 *   APPS memory (64 KiB physically contiguous, < 4 GiB)
 *     -> Q6ASM session 1 / stream 1 (OPEN_WRITE_V3, MEM_MAP, MEDIA_FMT_UPD_V2, RUN_V2,
 *        DATA_WRITE_V2 x N, one WRITE_DONE_V2 event per buffer)
 *       -> Q6ADM COPP (DEVICE_OPEN_V5 with NULL_COPP_TOPOLOGY, MATRIX_MAP_V5 session 1 -> COPP)
 *         -> Q6AFE port 0x9020 (AFE_PARAM_ID_TDM_CONFIG, SLOT_MAPPING_CONFIG, DEVICE_START)
 *           -> LPASS TDM clock 0x204 (Q6AFE_LPASS_CLK_ID_TER_TDM_IBIT) at 6.144 MHz
 *             -> TLMM WEST GPIO 133/134/135/137 -> the four CS35L41 on the TDM bus.
 *
 * Frame: 48 kHz, 4 slots x 32-bit = 6.144 MHz BCLK, 16-bit samples inside 32-bit slots, so the
 * slot mapping offsets are {0, 4, 8, 12} bytes (msm-dai-q6-v2.c:9552 derives the slot mask as
 * offset / (slot_width / 8), i.e. 0xf for those four).
 *
 * Why the amplifier callback exists (this is the point of the _with_amp entry point)
 * ---------------------------------------------------------------------------------
 * A CS35L41 locks its internal PLL to the incoming BCLK/FS; powering it up before the clock runs
 * leaves it unlocked (no output, or a click when the clock finally starts). So the order has to
 * be: enable the TDM clock and start the port (BCLK live) -> power the amplifier up -> move
 * audio -> power it down -> stop the port and the clock. `on_bclk_ready` runs exactly after
 * AFE DEVICE_START succeeded and `on_before_stop` right before the ASM/ADM/AFE teardown, with
 * the DMA stream already drained, so no transition lands on a running amplifier.
 *
 * D-019: "types.h" spellings only, DebugUtil v2 only, no static constructor. */
#ifndef DAGU_AUDIO_TONE_H
#define DAGU_AUDIO_TONE_H

#include "types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- the tertiary TDM frame (see the file comment) ---- */
#define DAGU_AUDIO_TONE_PORT          0x9020u   /* TERT_TDM_RX0; == DAI 36896 */
#define DAGU_AUDIO_TONE_SAMPLE_RATE   48000u
#define DAGU_AUDIO_TONE_SLOTS         4u
#define DAGU_AUDIO_TONE_SLOT_WIDTH    32u
#define DAGU_AUDIO_TONE_BITS          16u
#define DAGU_AUDIO_TONE_CHANNELS      4u
#define DAGU_AUDIO_TONE_BCLK_HZ       (DAGU_AUDIO_TONE_SAMPLE_RATE * DAGU_AUDIO_TONE_SLOTS * \
                                       DAGU_AUDIO_TONE_SLOT_WIDTH) /* 6,144,000 Hz */
#define DAGU_AUDIO_TONE_CLK_ID        0x204u    /* Q6AFE_LPASS_CLK_ID_TER_TDM_IBIT */

/* One DMA buffer, four periods in flight (the reference board's geometry):
 * 64 KiB = 8192 frames of 4 x 16-bit = 170.7 ms; one 16 KiB period = 2048 frames = 42.7 ms. */
#define DAGU_AUDIO_TONE_DMA_BYTES     0x10000u
#define DAGU_AUDIO_TONE_PERIODS       4u
#define DAGU_AUDIO_TONE_PERIOD_BYTES  (DAGU_AUDIO_TONE_DMA_BYTES / DAGU_AUDIO_TONE_PERIODS)
#define DAGU_AUDIO_TONE_FRAME_BYTES   (DAGU_AUDIO_TONE_CHANNELS * 2u)
#define DAGU_AUDIO_TONE_PERIOD_FRAMES (DAGU_AUDIO_TONE_PERIOD_BYTES / DAGU_AUDIO_TONE_FRAME_BYTES)

/* The DSP address of a DMA buffer is `pa | (sid << 32)`: the low 4 bits of the SMMU SID tell
 * the ADSP which of the ION/q6asm streams the address belongs to (msm_audio_ion / q6asm-dai). */
#define DAGU_AUDIO_TONE_DSP_SID_SHIFT 32u
#define DAGU_AUDIO_TONE_DSP_STREAM    1u        /* DAGU_ADSP_SMMU_SID & 0xf */

/* Defaults: a 440 Hz tone on all four slots, 1.5 s, -12 dBFS, inverted sync (the stock DT). */
#define DAGU_AUDIO_TONE_DEFAULT_FREQ_HZ 440u
#define DAGU_AUDIO_TONE_DEFAULT_MS      1500u
#define DAGU_AUDIO_TONE_DEFAULT_PEAK    8192u
#define DAGU_AUDIO_TONE_MAX_MS          30000u
#define DAGU_AUDIO_TONE_ALL_CHANNELS    0xFu

/* Return codes. Positive values are never returned: an ADSP rejection is reported as
 * DaguAudioToneAdspError with the stage's own status in the matching result field. */
enum {
    DaguAudioToneOk = 0,
    DaguAudioToneArgument = -1,  /* a null output, or a frequency/duration out of range */
    DaguAudioToneBusy = -2,      /* another play call owns the engine */
    DaguAudioToneNotOpen = -3,   /* the APR link is not open (run `audio.boot` first) */
    DaguAudioToneNoMemory = -4,  /* the 64 KiB physically contiguous buffer is unavailable */
    DaguAudioTonePins = -5,      /* the TLMM window or its read-back did not match */
    DaguAudioToneLinkError = -6, /* the transport failed (send or reply timeout) */
    DaguAudioToneAdspError = -7, /* the ADSP answered a command with a non-zero status */
    DaguAudioToneAmpFailed = -8, /* on_bclk_ready reported a failure (the path is torn down) */
    DaguAudioToneNoDma = -9,     /* the ADSP never mapped the buffer / never reported a write */
};

/* Where the call is (and, negated, where it stopped when rc != 0). The order is the wire order. */
enum {
    DaguAudioToneStageIdle = 0,
    DaguAudioToneStagePins = 1,    /* TLMM WEST 133/134/135/137 muxed */
    DaguAudioToneStageClock = 2,   /* AFE_SVC_CMD_SET_PARAM clk 0x204 = 6.144 MHz */
    DaguAudioToneStageTdm = 3,     /* AFE_PARAM_ID_TDM_CONFIG 4ch/4slot/32bit/16bit */
    DaguAudioToneStageSlots = 4,   /* AFE_PARAM_ID_PORT_SLOT_MAPPING_CONFIG {0,4,8,12} */
    DaguAudioToneStageStart = 5,   /* AFE_PORT_CMD_DEVICE_START: BCLK is live from here */
    DaguAudioToneStageAmp = 6,     /* on_bclk_ready returned: the PLL can lock */
    DaguAudioToneStageAdmOpen = 7, /* ADM DEVICE_OPEN_V5 (NULL_COPP_TOPOLOGY) */
    DaguAudioToneStageAsmOpen = 8, /* ASM OPEN_WRITE_V3 */
    DaguAudioToneStageMemMap = 9,  /* ASM SHARED_MEM_MAP_REGIONS: mem_map_handle */
    DaguAudioToneStageFormat = 10, /* ASM MEDIA_FMT_UPDATE_V2 (PCM_V2, 4 ch) */
    DaguAudioToneStageMap = 11,    /* ADM MATRIX_MAP_V5 session 1 -> COPP */
    DaguAudioToneStageRun = 12,    /* ASM SESSION_RUN_V2 */
    DaguAudioToneStageWrite = 13,  /* the DATA_WRITE_V2 loop */
    DaguAudioToneStageTeardown = 14,
    DaguAudioToneStageDone = 15,
};

typedef struct DaguAudioToneParams {
    UINT32 freq_hz;      /* 20..20000; DAGU_AUDIO_TONE_DEFAULT_FREQ_HZ when 0 */
    UINT32 duration_ms;  /* 1..DAGU_AUDIO_TONE_MAX_MS; default when 0 */
    UINT32 channel_mask; /* bit 0..3 = TDM slot 0..3 carry the tone, the others stay silent;
                          * 0 means all four (a mask that silences everything is never useful) */
    UINT32 peak;         /* 0..16384 (-6 dBFS ceiling); default when 0 */
    BOOL invert_sync;    /* TRUE = AFE_PORT_TDM_SYNC_INVERT, the stock DT's frame */
} DaguAudioToneParams;

/* One stage status per command the ADSP answered (0 = accepted), plus the DMA report. */
typedef struct DaguAudioToneResult {
    INT32 rc;            /* DaguAudioTone* */
    INT32 stage;         /* DaguAudioToneStage*; negated when that step failed */
    UINT32 afe_clk_st;
    UINT32 afe_tdm_st;
    UINT32 afe_slot_st;
    UINT32 afe_start_st;
    UINT32 adm_open_st;
    UINT32 adm_map_st;
    UINT32 asm_open_st;
    UINT32 asm_mmap_st;
    UINT32 asm_fmt_st;
    UINT32 asm_run_st;
    UINT32 mem_handle;
    UINT32 writes_sent;
    UINT32 writes_done;
    UINT32 elapsed_ms;   /* wall time of the whole call */
    UINT64 dma_pa;       /* the 36-bit address handed to the ADSP: pa | (stream << 32) */
} DaguAudioToneResult;

/* Fills *out with the defaults above (440 Hz, 1.5 s, all four slots, 8192, inverted sync). */
VOID dagu_audio_tone_default_params(DaguAudioToneParams *out);

/* Plays the tone and tears the whole path down again; the result carries one status per stage.
 * Fails with DaguAudioToneNotOpen unless `audio.boot` opened "apr_audio_svc" first. This is the
 * entry point for a test that has no amplifier control (or has already powered it up). */
INT32 dagu_audio_tone_play(const DaguAudioToneParams *params, DaguAudioToneResult *out);

/* Same, with the amplifier hooks described in the file comment:
 *   on_bclk_ready(*context)  called once the TDM port is started and its BCLK runs. A non-zero
 *                            return is reported as DaguAudioToneAmpFailed (the port is still
 *                            stopped cleanly).
 *   on_before_stop(*context) called after the last DMA buffer completed and before ASM CLOSE,
 *                            AFE DEVICE_STOP and the clock is disabled. Never called when the
 *                            port never started.
 * Both may be 0. Neither is called with a lock held.
 *
 * The amplifier side of the board already exposes exactly these two operations
 * (package/Audio/amp/DaguAudioAmpProbe.h), so the wiring is:
 *
 *   INT32 up(VOID *ctx)   { return dagu_audio_amp_power_up(mask, slots, -6, FALSE, 0) == 0
 *                                  ? 0 : -1; }
 *   VOID  down(VOID *ctx) { (VOID)dagu_audio_amp_power_down(mask); }
 *   dagu_audio_tone_play_with_amp(&params, up, down, 0, &res);
 *
 * `invert_fsync` handed to the amplifier must be DaguAudioToneParams::invert_sync: the AFE's
 * ctrl_invert_sync_pulse and the CS35L41's FSYNC polarity have to describe the same frame, or
 * the chip locks to the wrong edge. */
INT32 dagu_audio_tone_play_with_amp(const DaguAudioToneParams *params,
                                    INT32 (*on_bclk_ready)(VOID *context),
                                    VOID (*on_before_stop)(VOID *context), VOID *context,
                                    DaguAudioToneResult *out);

/* The result of the last play call (never null; all zeros before the first one). */
const DaguAudioToneResult *dagu_audio_tone_last_result(VOID);

#ifdef __cplusplus
}
#endif
#endif /* DAGU_AUDIO_TONE_H */

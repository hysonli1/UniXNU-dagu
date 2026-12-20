/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* CS35L41 Halo DSP kernel loader for dagu (Xiaomi Pad 6).
 *
 * The pure parser/emitter half lives in DaguCs35l41DspCore.{h,c}; this header is the
 * runtime contract the amplifier probe and the `audio.amp` console family share:
 *
 *   - the firmware pack is read lazily on the first amplifier power-up (never during the
 *     early boot dagu_audio_amp_probe_run survey), in <= 8192-byte dagu_cat() slices into
 *     one static 64 KiB buffer (the verified pack is 55,500 bytes), then validated by
 *     dagu_cs35l41_dsp_parse_csfw() / parse_wmfw() / parse_wmdr();
 *   - `dagu-audio-amp-dsp` is parsed once, lazily:
 *       absent       -> policy mask 0xF (all four amplifiers may load the DSP)
 *       0            -> bypass all four (verified ASP RX1 -> DAC PCM1 path)
 *       1..0xF       -> bitmask, bit0=BR, bit1=BL, bit2=TL, bit3=TR; 0xF = all four
 *       (values above 0xF are masked to their low four bits);
 *   - every hardware access goes through DaguCs35l41DspIo so the loader itself has no
 *     I2C, MMIO or IOKit dependency and the host tests can drive it with a fake bus;
 *   - any failure during a cold load or warm resume stops the Halo core, forces
 *     DAC_PCM1_SRC back to ASPRX1 (0x08) and lets the normal amplifier power-up proceed:
 *     audio always keeps the verified direct-to-DAC bypass.
 *
 * Types: "types.h" spellings only (no bare uint*_t/size_t in this header). No static C++
 * constructors: every file-scope object in the .cpp is a zero-initialised POD. */
#ifndef DAGU_CS35L41_DSP_H
#define DAGU_CS35L41_DSP_H
#include "types.h"
#ifdef __cplusplus
extern "C" {
#endif

#define DAGU_CS35L41_DSP_AMP_COUNT 4u
#define DAGU_CS35L41_DSP_POLICY_ALL 0xFu
#define DAGU_CS35L41_DSP_POLICY_SHIFT 0u
#define DAGU_CS35L41_DSP_POLICY_MASK 0xFu

/* Verified on-disk pack: 128-byte CSFW header + WMFW + 4 WMDR bins + calibration. */
#define DAGU_CS35L41_DSP_FW_PATH "/private/var/ngpu/audio-fw/cs35l41-fw.bin"
#define DAGU_CS35L41_DSP_PACK_MAX_BYTES 65536u
#define DAGU_CS35L41_DSP_READ_CHUNK_BYTES 8192u
#define DAGU_CS35L41_DSP_BLOCK_MAX_BYTES 4080u

/* Return codes (0 = success, all failures negative so `if (rc)` is the whole check). */
#define DAGU_CS35L41_DSP_OK 0
#define DAGU_CS35L41_DSP_ERR_ARGS (-1)
#define DAGU_CS35L41_DSP_ERR_NOT_LOADED (-2)
#define DAGU_CS35L41_DSP_ERR_EMPTY (-3)
#define DAGU_CS35L41_DSP_ERR_PARSE (-4)
#define DAGU_CS35L41_DSP_ERR_IO (-5)
#define DAGU_CS35L41_DSP_ERR_HW (-6)
#define DAGU_CS35L41_DSP_ERR_TIMEOUT (-7)
#define DAGU_CS35L41_DSP_ERR_NO_LOADER (-8)
#define DAGU_CS35L41_DSP_ERR_STATE (-9) /* HALO_STATE != RUN (internal: cold load next) */

/* Per-amplifier loader state. FAILED means the last cold load/warm resume fell back to
 * ASPRX1 bypass; UNLOADED means no firmware is expected in the Halo core (reset or never
 * loaded); PAUSED keeps the loaded firmware across playback sessions; RUNNING is active. */
typedef enum {
    DaguCsDspAmpUnloaded = 0,
    DaguCsDspAmpRunning = 1,
    DaguCsDspAmpPaused = 2,
    DaguCsDspAmpFailed = 3
} DaguCs35l41DspAmpState;

/* One amplifier's loader telemetry. `loads` counts cold loads, `resumes` warm resumes and
 * `fallbacks` iron-fallback events. */
typedef struct {
    DaguCs35l41DspAmpState state;
    BOOL cal_valid;
    UINT32 cal_r;
    UINT32 halo_state;
    UINT32 cal_set_status;
    UINT32 cal_r_selected;
    UINT32 dac_src;
    INT32 last_rc;
    UINT32 loads;
    UINT32 resumes;
    UINT32 fallbacks;
} DaguCs35l41DspAmpStatus;

/* Pack + policy + four per-amplifier records, a plain snapshot for `audio.amp dsp status`. */
typedef struct {
    BOOL pack_attempted;
    BOOL pack_loaded;
    BOOL pack_empty;      /* valid CSFW placeholder, flags == 0 */
    UINT32 pack_size;     /* bytes actually read */
    UINT32 pack_flags;    /* CSFW flags */
    INT32 pack_errno;     /* dagu_cat() errno (0 when the read completed) */
    INT32 pack_status;    /* DaguCsDspStatus from the parser (0 == DaguCsDspOk) */
    UINT32 fw_id;
    UINT32 fw_ver;
    UINT32 policy_mask;
    DaguCs35l41DspAmpStatus amp[DAGU_CS35L41_DSP_AMP_COUNT];
} DaguCs35l41DspStatus;

/* Hardware callbacks supplied by DaguAudioAmpProbe.cpp (QcomGeniI2cBus). read32/write32
 * are the 4-byte big-endian register transfers; writeBlock is one {be32(reg), data[len]}
 * transfer with len <= DAGU_CS35L41_DSP_BLOCK_MAX_BYTES (4080). All callbacks return TRUE
 * on success. ctx is opaque and passed through. */
typedef struct DaguCs35l41DspIo {
    VOID *ctx;
    BOOL (*read32)(VOID *ctx, UINT32 reg, UINT32 *value);
    BOOL (*write32)(VOID *ctx, UINT32 reg, UINT32 value);
    BOOL (*writeBlock)(VOID *ctx, UINT32 reg, const UINT8 *data, UINT32 len);
    VOID (*delayUs)(VOID *ctx, UINT32 us);
    VOID (*sleepMs)(VOID *ctx, UINT32 ms);
} DaguCs35l41DspIo;

/* ---- policy -----------------------------------------------------------------------------
 * get_policy_mask() parses `dagu-audio-amp-dsp` once (absent = 0xF) and returns the low
 * four bits. set_policy_mask() overrides the mask at runtime (also masked to four bits). */
UINT32 dagu_cs35l41_dsp_get_policy_mask(VOID);
VOID dagu_cs35l41_dsp_set_policy_mask(UINT32 mask);

/* Snapshot of pack/policy/per-amp telemetry; out may be NULL (no-op). */
VOID dagu_cs35l41_dsp_get_status(DaguCs35l41DspStatus *out);

/* Console commands (Wave 2C). mask bits 0..3 select amps; mask 0 selects all four (the
 * same convention as dagu_audio_amp_power_down). cmd_reload marks the selected amps
 * UNLOADED and, through DaguAudioAmpProbe, immediately cold-loads those currently powered
 * up (others load on their next power-up). cmd_reset stops the Halo core and restores
 * DAC_PCM1_SRC = ASPRX1 (0x08) on the selected amps. */
INT32 dagu_cs35l41_dsp_cmd_reload(UINT32 mask);
INT32 dagu_cs35l41_dsp_cmd_reset(UINT32 mask);

/* ---- probe integration ------------------------------------------------------------------ */
/* Ensures the amp is running the Halo firmware. Cold loads UNLOADED/FAILED amps, warm
 * resumes PAUSED amps (re-programs the RX sources/monitors, sends RESUME and switches
 * DAC_PCM1_SRC to DSP1TX1), and re-arms an already RUNNING amp. On any failure it stops
 * the core, forces DAC_PCM1_SRC back to ASPRX1, logs one warning, marks the amp FAILED and
 * returns a negative error -- the caller's normal power-up then proceeds in bypass. */
INT32 dagu_cs35l41_dsp_ensure_running(UINT32 amp_index, const DaguCs35l41DspIo *io);

/* Called right before the existing power-down program: a RUNNING amp gets PAUSE (1) in
 * DSP_VIRT1_MBOX_1 and becomes PAUSED (firmware stays loaded for the next session). */
VOID dagu_cs35l41_dsp_pause_if_running(UINT32 amp_index, const DaguCs35l41DspIo *io);

/* Reset helper used by dagu_audio_amp_dsp_reset(): stop the Halo core, force
 * DAC_PCM1_SRC = ASPRX1 and mark the amp UNLOADED. */
INT32 dagu_cs35l41_dsp_stop_amp(UINT32 amp_index, const DaguCs35l41DspIo *io);

/* Reload helper used by dagu_audio_amp_dsp_reload(): mark UNLOADED, and if the chip is
 * still powered (PWR_CTRL1.GLOBAL_EN set) immediately cold load it. */
INT32 dagu_cs35l41_dsp_reload_amp(UINT32 amp_index, const DaguCs35l41DspIo *io);

/* Live telemetry refresh for `audio.amp dsp status`: reads DAC_PCM1_SRC, HALO_STATE,
 * CAL_R_SELECTED and CAL_SET_STATUS when the pack is loaded. Never changes the state. */
INT32 dagu_cs35l41_dsp_refresh_amp(UINT32 amp_index, const DaguCs35l41DspIo *io);

/* Host-test / in-memory hook: parse a CSFW pack already in memory (copies it into the
 * loader's static buffer) instead of reading DAGU_CS35L41_DSP_FW_PATH. */
INT32 dagu_cs35l41_dsp_load_image(const UINT8 *data, UINT32 len);

#ifdef __cplusplus
}
#endif
#endif /* DAGU_CS35L41_DSP_H */

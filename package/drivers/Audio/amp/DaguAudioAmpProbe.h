/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Read-only bring-up survey of the four CS35L41 speakers on dagu (Xiaomi Pad 6).
 *
 * The probe never writes a register in the survey: it votes the QUPv3 wrap0 branches on, muxes
 * the two I2C pin pairs and the four reset lines, optionally pulses each reset line, prepares each
 * serial engine in FIFO mode and reads DEVID (0x00) / REVID (0x04) over 4-byte big-endian
 * transfers. A bus that the boot loader did not leave running the I2C firmware, or whose
 * GENI_IF_DISABLE says disabled, is recorded and skipped rather than waited on, so a dead
 * amplifier can never hold the boot.
 *
 * DaguAudioAmpProbe.cpp owns the engine windows (DaguMmio) and the only logging; the GCC vote, the
 * pads and the I2C transactions are package/_Qcom/clk, package/_Qcom/pinctrl and package/_Qcom/geni
 * (QcomGeniI2cBus), so no transfer layer is compiled into this archive. */
#ifndef DAGU_AUDIO_AMP_PROBE_H
#define DAGU_AUDIO_AMP_PROBE_H
#include "types.h"
#include "DaguCs35l41Dsp.h"
#ifdef __cplusplus
extern "C" {
#endif

#define DAGU_AUDIO_AMP_BUS_COUNT 2u
#define DAGU_AUDIO_AMP_COUNT 4u

/* One speaker: identity from the board layout, plus what the last survey found. */
typedef struct DaguCs35l41Info {
    const CHAR8 *name;  /* "BR" / "BL" / "TL" / "TR" */
    UINT8 bus;          /* 0 = qupv3_se1_i2c @ 0x00984000, 1 = qupv3_se3_i2c @ 0x0098C000 */
    UINT8 addr;         /* 7-bit I2C address */
    UINT8 reset_gpio;   /* TLMM GPIO number (tile is decided by the probe) */
    BOOL present;       /* DEVID read back and matched */
    INT32 rc;           /* 0 = probed, negative = the I2C read did not complete */
    UINT32 devid;       /* DAGU_CS35L41_REG_DEVID as read */
    UINT32 revid;       /* DAGU_CS35L41_REG_REVID as read */
} DaguCs35l41Info;

/* One bus: what the serial engine looked like before any transfer. */
typedef struct DaguAudioAmpBusInfo {
    UINT64 base;      /* GENI window base (0x00984000 / 0x0098C000) */
    BOOL prepared;    /* qcom_i2c_bus_init() accepted the engine (I2C firmware, clock, timing) */
    UINT32 proto_clk; /* proto << 24 | GENI_SER_M_CLK_CFG, as QcomGeniI2cBus prepared it */
    UINT32 fw_rev;    /* GENI_FW_REVISION (0x68) */
    UINT32 if_dis;    /* GENI_IF_DISABLE (0x64) */
    UINT32 scl_raw;   /* GENI_SCL_COUNTERS (0x278) */
} DaguAudioAmpBusInfo;

typedef struct DaguAudioAmpSurvey {
    BOOL probed; /* a survey has run */
    DaguAudioAmpBusInfo bus[DAGU_AUDIO_AMP_BUS_COUNT];
    DaguCs35l41Info amp[DAGU_AUDIO_AMP_COUNT];
    UINT32 present_mask; /* bit i = amp[i].present */
} DaguAudioAmpSurvey;

/* Runs one survey into *out (or the module's own copy when out is NULL). pulse_reset
 * drives each reset line low 5 ms then high 15 ms before reading it; pass FALSE when the
 * boot loader is known to have released the amplifiers already. Never spins unbounded and
 * never panics on a missing engine. */
VOID dagu_audio_amp_probe_run(BOOL pulse_reset, DaguAudioAmpSurvey *out);

/* The survey of the last dagu_audio_amp_probe_run(); before the first run this reports
 * probed = FALSE with the four board identities filled in. Never NULL. */
const DaguAudioAmpSurvey *dagu_audio_amp_last_survey(VOID);

/* ---- Phase C: Tertiary TDM power-up / power-down / register dump -------------------------
 *
 * One amplifier's state after a play command, plus the few registers that decide whether it
 * is really audible: PWR_CTRL1 (GLOBAL_EN), IRQ1_STATUS1 (PUP_DONE and the protection flags),
 * PLL_CLK_CTRL (6.144 MHz BCLK code), SP_FORMAT (DSP_A / 32-bit slot / FSYNC polarity),
 * SP_FRAME_RX_SLOT (this amp's slot) and AMP_DIG_VOL_CTRL (-18 dB default). */
typedef struct DaguAudioAmpChipState {
    const CHAR8 *name; /* "BR" / "BL" / "TL" / "TR" */
    UINT8 bus;         /* 0 = qupv3_se1_i2c, 1 = qupv3_se3_i2c */
    UINT8 addr;        /* 7-bit I2C address */
    UINT8 rx_slot;     /* TDM slot this amplifier listens to */
    BOOL enabled;      /* this call left GLOBAL_EN set */
    BOOL pup_done;     /* IRQ1_STATUS1.PUP_DONE read back set (or PDN_DONE for a power-down) */
    INT32 rc;          /* 0 = done, negative = DAGU_AUDIO_AMP_ERR_* */
    UINT32 pwr_ctrl1;  /* 0x2014 */
    UINT32 irq1_st1;   /* 0x10010 */
    UINT32 pll_ctrl;   /* 0x2C04 */
    UINT32 sp_fmt;     /* 0x4808 */
    UINT32 rx_slot_reg;/* 0x4820 */
    UINT32 vol_reg;    /* 0x6000 */
} DaguAudioAmpChipState;

typedef struct DaguAudioAmpPlayState {
    UINT32 requested_mask; /* bit i = amp[i] was asked for (bit0 BR, bit1 BL, bit2 TL, bit3 TR) */
    UINT32 active_mask;    /* bit i = amp[i] reached GLOBAL_EN and answered on the bus */
    INT32 gain_db;         /* digital PCM volume that was programmed */
    BOOL invert_fsync;     /* FSYNC polarity that was programmed */
    UINT32 bclk_hz;        /* PLL reference clock that was programmed */
    DaguAudioAmpChipState chip[DAGU_AUDIO_AMP_COUNT];
} DaguAudioAmpPlayState;

/* Why a chip's rc is negative. A timeout is reported, never retried blind. */
#define DAGU_AUDIO_AMP_OK 0
#define DAGU_AUDIO_AMP_ERR_BUS (-1)  /* the bus did not come up or a transfer failed */
#define DAGU_AUDIO_AMP_ERR_PUP (-2)  /* GLOBAL_EN was set but PUP_DONE never rose */
#define DAGU_AUDIO_AMP_ERR_PDN (-3)  /* GLOBAL_EN was cleared but PDN_DONE never rose */
#define DAGU_AUDIO_AMP_ERR_ARGS (-4) /* nothing selected / no slot table */

/* Powers the chips in amp_mask up on Tertiary TDM (48 kHz, 6.144 MHz BCLK, DSP_A, 16-bit
 * words in 32-bit slots): probe preparation if no survey has run yet, per chip the TDM init
 * program, the pup patch and GLOBAL_EN, then up to 50 ms of PUP_DONE polling and a read-back
 * of the diagnostic registers into out->chip[i]. slots[] is the slot of BR, BL, TL, TR
 * (NULL = 0,1,2,3); gain_db clamps to -60..0; chips outside amp_mask are left powered down.
 * *out may be NULL. Returns 0 when every selected chip reached PUP_DONE. */
INT32 dagu_audio_amp_power_up(UINT32 amp_mask, const UINT8 slots[4], INT32 gain_db,
                              BOOL invert_fsync, DaguAudioAmpPlayState *out);

/* Mutes and powers the chips in amp_mask down (mask 0 means all four, the default), waits up
 * to 50 ms for PDN_DONE and leaves every selected chip muted with GLOBAL_EN clear. */
INT32 dagu_audio_amp_power_down(UINT32 amp_mask);

/* Read-only: fills out with the four board identities and the key registers of every chip
 * that answers, without writing anything. Returns 0 when at least one chip answered. */
INT32 dagu_audio_amp_dump_regs(DaguAudioAmpPlayState *out);

/* ---- Halo DSP console helpers (DaguCs35l41Dsp.h) ---------------------------------------
 * These open the I2C buses through the same BusSet/ensureBus preparation the survey and
 * power-up use. mask bits 0..3 select amps; mask 0 selects all four.
 *   reset:  stop the Halo core and restore DAC_PCM1_SRC = ASPRX1 (0x08) on each selected amp.
 *   reload: mark selected amps UNLOADED and, for amps still powered (GLOBAL_EN set), cold
 *           load the DSP immediately; the rest load on their next power-up.
 *   refresh_status: read live HALO_STATE / CAL_R_SELECTED / CAL_SET_STATUS / DAC_PCM1_SRC
 *           for every amp that has a loaded/failed state, then snapshot the loader status
 *           into *out (out may be NULL). */
INT32 dagu_audio_amp_dsp_reset(UINT32 mask);
INT32 dagu_audio_amp_dsp_reload(UINT32 mask);
INT32 dagu_audio_amp_dsp_refresh_status(DaguCs35l41DspStatus *out);

#ifdef __cplusplus
}
#endif
#endif /* DAGU_AUDIO_AMP_PROBE_H */

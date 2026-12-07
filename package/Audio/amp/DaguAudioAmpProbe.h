/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Read-only bring-up survey of the four CS35L41 speakers on dagu (Xiaomi Pad 6).
 *
 * The probe never writes a register: it votes the QUPv3 wrap0 branches on, muxes the two
 * I2C pin pairs and the four reset lines, optionally pulses each reset line, prepares each
 * serial engine in FIFO mode and reads DEVID (0x00) / REVID (0x04) over 4-byte big-endian
 * transfers. A bus that the boot loader did not leave running the I2C firmware, or whose
 * GENI_IF_DISABLE says disabled, is recorded and skipped rather than waited on, so a dead
 * amplifier can never hold the boot.
 *
 * DaguAudioAmpProbe.cpp owns the MMIO half (IOMemoryMap, IODelay) and the only logging. */
#ifndef DAGU_AUDIO_AMP_PROBE_H
#define DAGU_AUDIO_AMP_PROBE_H
#include "types.h"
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
    BOOL prepared;    /* geni_i2c_prepare() accepted the engine */
    UINT32 proto_clk; /* proto << 24 | GENI_M_CLK_CFG, as left by the boot loader */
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

#ifdef __cplusplus
}
#endif
#endif /* DAGU_AUDIO_AMP_PROBE_H */

/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Cirrus Logic CS35L41 smart-amplifier protocol core for dagu (Xiaomi Pad 6).
 *
 * The board carries four CS35L41 on two QUPv3 wrap0 I2C busses:
 *   bus 0  qupv3_se1_i2c @ 0x00984000   BR @ 0x40 (reset TLMM 6)   BL @ 0x41 (reset TLMM 62)
 *   bus 1  qupv3_se3_i2c @ 0x0098C000   TL @ 0x41 (reset TLMM 78)  TR @ 0x43 (reset TLMM 144)
 * Each register access is a 4-byte big-endian register address write (stop condition
 * held) followed by a 4-byte big-endian read, or a 4+4 byte write; the DEVID constant
 * below is the one the boot loader / Android kernel reads back.
 *
 * This unit is pure: no IOKit, no MMIO, no logging, no globals. The hardware half lives
 * in DaguAudioAmpProbe.cpp and the register transfers in package/_Qcom/geni (QcomGeniI2cBus).
 * Everything here is plain C so the host tests compile it directly.
 *
 * Register map and patch sequences: mainline sound/soc/codecs/cs35l41.c and
 * include/sound/cs35l41.h; board boost values (1000 nH, 15 uF, 4000 mA) from the stock
 * DTB and _work/modules/audio/s0-facts.md §2.3. ASP direct-to-DAC needs no .wmfw. */
#ifndef DAGU_CS35L41_CORE_H
#define DAGU_CS35L41_CORE_H
#include "types.h"
#ifdef __cplusplus
extern "C" {
#endif

/* ---- register offsets (32-bit address space) ---- */
#define DAGU_CS35L41_REG_DEVID 0x00000000u
#define DAGU_CS35L41_REG_REVID 0x00000004u
#define DAGU_CS35L41_REG_SFT_RESET 0x00000020u
#define DAGU_CS35L41_REG_TEST_KEY_CTL 0x00000040u
#define DAGU_CS35L41_REG_PWR_CTRL1 0x00002014u
#define DAGU_CS35L41_REG_PWR_CTRL2 0x00002018u
#define DAGU_CS35L41_REG_PWR_CTRL3 0x0000201Cu
#define DAGU_CS35L41_REG_PUP_PATCH_REG 0x00002084u
#define DAGU_CS35L41_REG_PLL_CLK_CTRL 0x00002C04u
#define DAGU_CS35L41_REG_GLOBAL_CLK_CTRL 0x00002C0Cu
#define DAGU_CS35L41_REG_BSTCVRT_VCTRL1 0x00003800u
#define DAGU_CS35L41_REG_BSTCVRT_PEAK_CUR 0x00003808u
#define DAGU_CS35L41_REG_BSTCVRT_COEFF 0x00003810u
#define DAGU_CS35L41_REG_BSTCVRT_SLOPE_LBST 0x00003814u
#define DAGU_CS35L41_REG_SP_ENABLES 0x00004800u
#define DAGU_CS35L41_REG_SP_RATE_CTRL 0x00004804u
#define DAGU_CS35L41_REG_SP_FORMAT 0x00004808u
#define DAGU_CS35L41_REG_SP_HIZ_CTRL 0x0000480Cu
#define DAGU_CS35L41_REG_SP_FRAME_RX_SLOT 0x00004820u
#define DAGU_CS35L41_REG_SP_TX_WL 0x00004830u
#define DAGU_CS35L41_REG_SP_RX_WL 0x00004840u
#define DAGU_CS35L41_REG_DAC_PCM1_SRC 0x00004C00u
#define DAGU_CS35L41_REG_AMP_DIG_VOL_CTRL 0x00006000u
#define DAGU_CS35L41_REG_AMP_GAIN_CTRL 0x00006C04u
#define DAGU_CS35L41_REG_AMP_OUT_MUTE 0x00002024u
#define DAGU_CS35L41_REG_IRQ1_STATUS1 0x00010010u
#define DAGU_CS35L41_REG_IRQ1_MASK1 0x00010020u
#define DAGU_CS35L41_REG_IRQ1_MASK2 0x00010024u
#define DAGU_CS35L41_REG_IRQ1_MASK3 0x00010028u
#define DAGU_CS35L41_REG_IRQ1_MASK4 0x0001002Cu
#define DAGU_CS35L41_REG_IRQ1_RAW_STATUS1 0x00010090u
#define DAGU_CS35L41_REG_IRQ1_RAW_STATUS2 0x00010094u
#define DAGU_CS35L41_REG_IRQ1_RAW_STATUS3 0x00010098u
#define DAGU_CS35L41_REG_IRQ1_RAW_STATUS4 0x0001009Cu

/* ---- device identity ---- */
#define DAGU_CS35L41_DEVID_EXPECTED 0x00035A40u
#define DAGU_CS35L41_DEVID_MASK 0x00FFFFF0u
/* REVID has no fixed expected value (A0/A1/B0/B2 all ship); the probe only reports it. */

/* ---- bits and field values ---- */
#define DAGU_CS35L41_PWR_CTRL1_GLOBAL_EN BIT(0)
#define DAGU_CS35L41_PWR_CTRL2_AMP_EN BIT(0)
#define DAGU_CS35L41_PWR_CTRL2_BST_EN_MASK ((UINT32)0x3u << 4)
#define DAGU_CS35L41_PWR_CTRL2_BST_EN_INT ((UINT32)0x2u << 4) /* internal boost */
#define DAGU_CS35L41_SP_ENABLES_ASP_RX1_EN BIT(16)
#define DAGU_CS35L41_IRQ1_PUP_DONE BIT(24)
#define DAGU_CS35L41_IRQ1_PDN_DONE BIT(23)
/* IRQ1_RAW_STATUS3/4: PLL lock state and OTP boot completion (k81 cs35l41.h). */
#define DAGU_CS35L41_IRQ1_RAW3_PLL_LOCK BIT(1)
#define DAGU_CS35L41_IRQ1_RAW3_PLL_UNLOCK BIT(4)
#define DAGU_CS35L41_IRQ1_RAW3_OTP_BOOT_ERR BIT(31)
#define DAGU_CS35L41_IRQ1_RAW4_OTP_BOOT_DONE BIT(1)
#define DAGU_CS35L41_DAC_PCM1_SRC_ASPRX1 0x08u /* ASP RX1 straight into DAC PCM1 */
#define DAGU_CS35L41_DAC_PCM1_SRC_MASK 0x0000007Fu
#define DAGU_CS35L41_ASP_SDOUT_HIZ 0x03u

/* ---- board boost: 1000 nH, 15 uF, 4000 mA ---- */
#define DAGU_CS35L41_BST_COEFF ((UINT32)(0x24u << 8) | 0x24u)     /* K1/K2 for 15 uF */
#define DAGU_CS35L41_BST_SLOPE_LBST ((UINT32)(0x75u << 8))        /* 1000 nH slope, lbst 0 */
#define DAGU_CS35L41_BST_SLOPE_LBST_MASK 0x0000FF03u
#define DAGU_CS35L41_BST_COEFF_MASK 0x0000FFFFu
#define DAGU_CS35L41_BST_PEAK_CUR_4000MA 0x40u /* ((4000-1600)/50)+0x10 */
#define DAGU_CS35L41_BST_PEAK_CUR_MASK 0x0000007Fu

/* ---- safe PCM gain / serial-port setup (48 kHz, I2S slave, 16-bit) ---- */
#define DAGU_CS35L41_SAFE_PCM_GAIN 9u
#define DAGU_CS35L41_MAX_PCM_GAIN 17u
#define DAGU_CS35L41_SP_FORMAT_MASK 0xFF000755u
#define DAGU_CS35L41_SP_FORMAT_VALUE ((UINT32)(16u << 24) | (2u << 8)) /* 16-bit WL, I2S */
#define DAGU_CS35L41_SP_RX_WL_16 16u
#define DAGU_CS35L41_GLOBAL_CLK_48K 0x03u

/* ---- power-up / power-down patch constants (mainline cs35l41.c) ---- */
#define DAGU_CS35L41_TEST_KEY_1 0x00000055u
#define DAGU_CS35L41_TEST_KEY_2 0x000000AAu
#define DAGU_CS35L41_TEST_KEY_3 0x000000CCu
#define DAGU_CS35L41_TEST_KEY_4 0x00000033u
#define DAGU_CS35L41_PUP_PATCH 0x002F1AA0u
#define DAGU_CS35L41_PDN_PATCH 0x002F1AA3u
#define DAGU_CS35L41_PUP_PATCH_STEPS 5u
#define DAGU_CS35L41_PDN_PATCH_STEPS 5u

/* A register program is short by construction; the TDM init is the longest at 27 steps. */
#define DAGU_CS35L41_MAX_STEPS 48u

/* One program step. UPDATE is read-modify-write of (value & mask); WRITE ignores mask;
 * READ stores the register (no value); DELAY_MS sleeps value milliseconds. */
enum {
    DAGU_CS35L41_OP_READ = 0,
    DAGU_CS35L41_OP_WRITE = 1,
    DAGU_CS35L41_OP_UPDATE = 2,
    DAGU_CS35L41_OP_DELAY_MS = 3,
};

typedef struct {
    UINT8 op;
    UINT32 reg;
    UINT32 mask;
    UINT32 value;
} DaguCs35l41Step;

/* 32-bit big-endian codec used by every transfer on these busses. */
VOID dagu_cs35l41_be32_encode(UINT8 out[4], UINT32 value);
UINT32 dagu_cs35l41_be32_decode(const UINT8 in[4]);

/* TRUE when the DEVID read back matches the CS35L41 family ((val & 0x00FFFFF0) == 0x00035A40). */
BOOL dagu_cs35l41_devid_valid(UINT32 devid);

/* Program builders: at most capacity steps are written, the number written is returned
 * (0 for a NULL out or capacity 0). A short capacity truncates the tail, never overruns.
 * slot: TDM/ASP RX slot of this amplifier; pcm_gain: 0..DAGU_CS35L41_MAX_PCM_GAIN, clamped. */
UINT32 dagu_cs35l41_init_program(DaguCs35l41Step *out, UINT32 capacity, UINT32 slot,
                                 UINT32 pcm_gain);
UINT32 dagu_cs35l41_pup_patch_program(DaguCs35l41Step *out, UINT32 capacity);
UINT32 dagu_cs35l41_pdn_patch_program(DaguCs35l41Step *out, UINT32 capacity);
UINT32 dagu_cs35l41_pup_program(DaguCs35l41Step *out, UINT32 capacity);
UINT32 dagu_cs35l41_pdn_program(DaguCs35l41Step *out, UINT32 capacity);
UINT32 dagu_cs35l41_status_program(DaguCs35l41Step *out, UINT32 capacity);

/* ---- Tertiary TDM: 48 kHz, 4 slots x 32-bit slots = 6.144 MHz BCLK, DSP_A, 16-bit words.
 *
 * Every constant below was read out of the dagu stock vendor driver
 * (asoc/codecs/cs35l41/cs35l41.c + cs35l41.h) and its tables, not guessed:
 *   PLL refclk table      6144000 -> 0x28, 3072000 -> 0x21, 1536000 -> 0x1B
 *   PLL_CLK_CTRL (0x2C04) REFCLK_FREQ = code << 5, CLK_SEL = 0 (SCLK/BCLK), CLK_EN = bit 4,
 *                         OPENLOOP = bit 11 (pulse 1 then 0), FORCE_EN = bit 16
 *   SP_RATE_CTRL (0x4804) bits 5:0 carry the same refclk code (the k81 driver restores
 *                         exactly `update_bits(SP_RATE_CTRL, 0x3F, extclk_cfg)`)
 *   SP_FORMAT (0x4808)    RX/TX slot width 0x20 (32 bit) << 24 / << 16, ASP_FMT 0 = DSP_A
 *                         (its 1-bit data delay is what the DTB's `data-delay = <1>` asks for),
 *                         LRCLK_INV bit 2 (`invert-sync = <1>`), SCLK/LRCLK master = 0 (slave)
 *   AMP_DIG_VOL (0x6000)  11-bit two's complement at bits 13:3, 0.125 dB/LSB, 0 dB = 0x000;
 *                         bits 2:0 are the soft-ramp enum (4 = 4 ms, 7 = 30 ms).
 *                         ALSA confirms it: SOC_SINGLE_SX_TLV(reg, shift 3, min 0x4CF, max 0x391)
 *                         writes (value + 0x4CF) & 0x7FF, so -18 dB becomes field 0x770. */

#define DAGU_CS35L41_TDM_RATE_HZ 48000u
#define DAGU_CS35L41_TDM_SLOTS 4u
#define DAGU_CS35L41_TDM_SLOT_BITS 32u
#define DAGU_CS35L41_TDM_WORD_BITS 16u

#define DAGU_CS35L41_BCLK_6144K 6144000u
#define DAGU_CS35L41_BCLK_3072K 3072000u
#define DAGU_CS35L41_BCLK_1536K 1536000u

#define DAGU_CS35L41_REFCLK_6144K 0x28u
#define DAGU_CS35L41_REFCLK_3072K 0x21u
#define DAGU_CS35L41_REFCLK_1536K 0x1Bu

#define DAGU_CS35L41_PLL_REFCLK_FREQ_MASK 0x000007E0u
#define DAGU_CS35L41_PLL_REFCLK_FREQ_SHIFT 5u
#define DAGU_CS35L41_PLL_CLK_SEL_MASK 0x00000007u
#define DAGU_CS35L41_PLL_CLK_SEL_SCLK 0u
#define DAGU_CS35L41_PLL_CLK_EN 0x00000010u
#define DAGU_CS35L41_PLL_OPENLOOP 0x00000800u
#define DAGU_CS35L41_PLL_FORCE_EN 0x00010000u
#define DAGU_CS35L41_PLL_CLK_CTRL_MASK 0x000107F7u

#define DAGU_CS35L41_SP_FORMAT_RX_WIDTH_SHIFT 24u
#define DAGU_CS35L41_SP_FORMAT_TX_WIDTH_SHIFT 16u
#define DAGU_CS35L41_SP_FORMAT_ASP_FMT_SHIFT 8u
#define DAGU_CS35L41_SP_FORMAT_ASP_FMT_MASK 0x00000700u
#define DAGU_CS35L41_ASP_WIDTH_32 0x20u
#define DAGU_CS35L41_ASP_FMT_DSP_A 0x0u
#define DAGU_CS35L41_SP_FORMAT_SCLK_INV 0x00000040u
#define DAGU_CS35L41_SP_FORMAT_SCLK_FRC 0x00000020u
#define DAGU_CS35L41_SP_FORMAT_SCLK_MSTR 0x00000010u
#define DAGU_CS35L41_SP_FORMAT_LRCLK_INV 0x00000004u
#define DAGU_CS35L41_SP_FORMAT_LRCLK_FRC 0x00000002u
#define DAGU_CS35L41_SP_FORMAT_LRCLK_MSTR 0x00000001u
#define DAGU_CS35L41_SP_FORMAT_TDM_MASK 0xFFFF0777u
/* DSP_A, 32-bit slot width in both directions; only the FSYNC polarity is board-specific. */
#define DAGU_CS35L41_SP_FORMAT_TDM \
    (((UINT32)DAGU_CS35L41_ASP_WIDTH_32 << DAGU_CS35L41_SP_FORMAT_RX_WIDTH_SHIFT) | \
     ((UINT32)DAGU_CS35L41_ASP_WIDTH_32 << DAGU_CS35L41_SP_FORMAT_TX_WIDTH_SHIFT) | \
     ((UINT32)DAGU_CS35L41_ASP_FMT_DSP_A << DAGU_CS35L41_SP_FORMAT_ASP_FMT_SHIFT))
#define DAGU_CS35L41_SP_FRAME_RX_SLOT_MASK 0x0000003Fu

#define DAGU_CS35L41_AMP_OUT_MUTE_EN BIT(0)

#define DAGU_CS35L41_AMP_DIG_VOL_MASK 0x00003FFFu
#define DAGU_CS35L41_AMP_DIG_VOL_SHIFT 3u
#define DAGU_CS35L41_AMP_DIG_VOL_FIELD_MASK 0x000007FFu
#define DAGU_CS35L41_AMP_DIG_VOL_FIELD_WRAP 2048u /* 11-bit two's complement */
#define DAGU_CS35L41_AMP_DIG_VOL_STEPS_PER_DB 8u  /* 0.125 dB per LSB */
#define DAGU_CS35L41_AMP_DIG_VOL_MUTE_FIELD 0x4CFu /* one step below -102 dB */
#define DAGU_CS35L41_AMP_DIG_VOL_RAMP_4MS 0x4u
#define DAGU_CS35L41_AMP_DIG_VOL_RAMP_30MS 0x7u
#define DAGU_CS35L41_GAIN_MIN_DB (-60)
#define DAGU_CS35L41_GAIN_MAX_DB 0
#define DAGU_CS35L41_SAFE_GAIN_DB (-18)

/* IRQ1_STATUS1 (0x10010) protection flags: an amp that raises one of these was never made
 * audible on this board before, so the caller reports them instead of retrying blindly. */
#define DAGU_CS35L41_IRQ1_BST_SHORT_ERR 0x00000100u
#define DAGU_CS35L41_IRQ1_BST_OVP_ERR 0x00000040u
#define DAGU_CS35L41_IRQ1_BST_DCM_UVP_ERR 0x00000080u
#define DAGU_CS35L41_IRQ1_TEMP_WARN 0x00008000u
#define DAGU_CS35L41_IRQ1_TEMP_ERR 0x00020000u
#define DAGU_CS35L41_IRQ1_AMP_SHORT_ERR 0x80000000u
#define DAGU_CS35L41_IRQ1_ERR_MASK                                        \
    (DAGU_CS35L41_IRQ1_BST_SHORT_ERR | DAGU_CS35L41_IRQ1_BST_OVP_ERR |    \
     DAGU_CS35L41_IRQ1_BST_DCM_UVP_ERR | DAGU_CS35L41_IRQ1_TEMP_WARN |    \
     DAGU_CS35L41_IRQ1_TEMP_ERR | DAGU_CS35L41_IRQ1_AMP_SHORT_ERR)

/* One amplifier's TDM position. gain_db is clamped to -60..0 dB, never boosted: a positive
 * value would add gain to an already hot speaker path. */
typedef struct {
    UINT8 rx_slot;      /* 0..3 (Tertiary TDM slot); values above 3 clamp to 3 */
    INT32 gain_db;      /* digital PCM volume, DAGU_CS35L41_GAIN_MIN_DB..MAX, default -18 */
    BOOL invert_fsync;  /* TRUE for `qcom,msm-cpudai-tdm-invert-sync = <1>` (board default) */
    UINT32 bclk_hz;     /* 6144000 (board), 3072000 and 1536000 also accepted */
} DaguCs35l41TdmConfig;

/* PLL_CLK_CTRL / SP_RATE_CTRL encodings for one BCLK rate; an unknown rate falls back to the
 * board's 6.144 MHz so a typo cannot leave the PLL tuned to nothing. */
UINT32 dagu_cs35l41_pll_clk_ctrl(UINT32 bclk_hz);
UINT32 dagu_cs35l41_sp_rate_code(UINT32 bclk_hz);
/* SP_FORMAT for DSP_A / 32-bit slots / slave, with the FSYNC polarity applied. */
UINT32 dagu_cs35l41_sp_format(BOOL invert_fsync);
/* AMP_DIG_VOL_CTRL for gain_db, clamped to -60..0 dB; 0.125 dB/LSB, 4 ms soft ramp. */
UINT32 dagu_cs35l41_vol_reg_from_db(INT32 gain_db);
/* AMP_DIG_VOL_CTRL's mute code (fade, 30 ms ramp). */
UINT32 dagu_cs35l41_vol_reg_mute(VOID);

/* Tertiary TDM programs, same "capacity is a hard bound" contract as the Phase A builders.
 * init  : identity, mute, boost, ASP format/rate/slot, PLL, DAC source, volume, unmute.
 * power_up  : ASP RX1 enable, pup patch, AMP_EN, GLOBAL_EN (the caller polls PUP_DONE).
 * power_down: mute, fade, GLOBAL_EN off, AMP_EN off, pdn patch, ASP RX1 off (then PDN_DONE). */
UINT32 dagu_cs35l41_build_tdm_init(const DaguCs35l41TdmConfig *cfg, DaguCs35l41Step *steps,
                                   UINTN cap);
UINT32 dagu_cs35l41_build_power_up(const DaguCs35l41TdmConfig *cfg, DaguCs35l41Step *steps,
                                   UINTN cap);
UINT32 dagu_cs35l41_build_power_down(const DaguCs35l41TdmConfig *cfg, DaguCs35l41Step *steps,
                                     UINTN cap);

#ifdef __cplusplus
}
#endif
#endif /* DAGU_CS35L41_CORE_H */

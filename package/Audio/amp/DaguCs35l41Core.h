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
 * in DaguAudioAmpProbe.cpp and the register transfers in package/Backlight/GeniI2c.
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
#define DAGU_CS35L41_REG_SP_FORMAT 0x00004808u
#define DAGU_CS35L41_REG_SP_HIZ_CTRL 0x0000480Cu
#define DAGU_CS35L41_REG_SP_FRAME_RX_SLOT 0x00004820u
#define DAGU_CS35L41_REG_SP_RX_WL 0x00004840u
#define DAGU_CS35L41_REG_DAC_PCM1_SRC 0x00004C00u
#define DAGU_CS35L41_REG_AMP_DIG_VOL_CTRL 0x00006000u
#define DAGU_CS35L41_REG_AMP_GAIN_CTRL 0x00006C04u
#define DAGU_CS35L41_REG_IRQ1_STATUS1 0x00010010u
#define DAGU_CS35L41_REG_IRQ1_MASK1 0x00010020u
#define DAGU_CS35L41_REG_IRQ1_MASK2 0x00010024u
#define DAGU_CS35L41_REG_IRQ1_MASK3 0x00010028u
#define DAGU_CS35L41_REG_IRQ1_MASK4 0x0001002Cu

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

/* A register program is short by construction; init is the longest at 25 steps. */
#define DAGU_CS35L41_MAX_STEPS 32u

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

#ifdef __cplusplus
}
#endif
#endif /* DAGU_CS35L41_CORE_H */

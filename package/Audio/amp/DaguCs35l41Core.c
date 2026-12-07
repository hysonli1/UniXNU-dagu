/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* CS35L41 protocol core: see DaguCs35l41Core.h. Pure C, no dependencies beyond types.h,
 * no logging, no global state. */
#include "DaguCs35l41Core.h"

VOID dagu_cs35l41_be32_encode(UINT8 out[4], UINT32 value)
{
    if (!out) return;
    out[0] = (UINT8)(value >> 24);
    out[1] = (UINT8)(value >> 16);
    out[2] = (UINT8)(value >> 8);
    out[3] = (UINT8)(value & 0xFFu);
}

UINT32 dagu_cs35l41_be32_decode(const UINT8 in[4])
{
    if (!in) return 0u;
    return ((UINT32)in[0] << 24) | ((UINT32)in[1] << 16) | ((UINT32)in[2] << 8) |
           (UINT32)in[3];
}

BOOL dagu_cs35l41_devid_valid(UINT32 devid)
{
    return (devid & DAGU_CS35L41_DEVID_MASK) == DAGU_CS35L41_DEVID_EXPECTED;
}

/* Append-only program builder. A NULL buffer or a full capacity stops appends; the count
 * returned is always the number actually written. */
typedef struct {
    DaguCs35l41Step *steps;
    UINT32 capacity;
    UINT32 count;
} Program;

static VOID emit(Program *p, UINT8 op, UINT32 reg, UINT32 mask, UINT32 value)
{
    if (!p->steps || p->count >= p->capacity) return;
    p->steps[p->count].op = op;
    p->steps[p->count].reg = reg;
    p->steps[p->count].mask = mask;
    p->steps[p->count].value = value;
    p->count++;
}

static VOID emit_read(Program *p, UINT32 reg) { emit(p, DAGU_CS35L41_OP_READ, reg, 0u, 0u); }

static VOID emit_write(Program *p, UINT32 reg, UINT32 value)
{
    emit(p, DAGU_CS35L41_OP_WRITE, reg, 0u, value);
}

static VOID emit_update(Program *p, UINT32 reg, UINT32 mask, UINT32 value)
{
    emit(p, DAGU_CS35L41_OP_UPDATE, reg, mask, value & mask);
}

static VOID emit_delay(Program *p, UINT32 ms) { emit(p, DAGU_CS35L41_OP_DELAY_MS, 0u, 0u, ms); }

/* Mainline cs35l41_pup_patch(): unlock, write the patch word, lock again. */
static VOID emit_pup_patch(Program *p)
{
    emit_write(p, DAGU_CS35L41_REG_TEST_KEY_CTL, DAGU_CS35L41_TEST_KEY_1);
    emit_write(p, DAGU_CS35L41_REG_TEST_KEY_CTL, DAGU_CS35L41_TEST_KEY_2);
    emit_write(p, DAGU_CS35L41_REG_PUP_PATCH_REG, DAGU_CS35L41_PUP_PATCH);
    emit_write(p, DAGU_CS35L41_REG_TEST_KEY_CTL, DAGU_CS35L41_TEST_KEY_3);
    emit_write(p, DAGU_CS35L41_REG_TEST_KEY_CTL, DAGU_CS35L41_TEST_KEY_4);
}

static VOID emit_pdn_patch(Program *p)
{
    emit_write(p, DAGU_CS35L41_REG_TEST_KEY_CTL, DAGU_CS35L41_TEST_KEY_1);
    emit_write(p, DAGU_CS35L41_REG_TEST_KEY_CTL, DAGU_CS35L41_TEST_KEY_2);
    emit_write(p, DAGU_CS35L41_REG_PUP_PATCH_REG, DAGU_CS35L41_PDN_PATCH);
    emit_write(p, DAGU_CS35L41_REG_TEST_KEY_CTL, DAGU_CS35L41_TEST_KEY_3);
    emit_write(p, DAGU_CS35L41_REG_TEST_KEY_CTL, DAGU_CS35L41_TEST_KEY_4);
}

UINT32 dagu_cs35l41_init_program(DaguCs35l41Step *out, UINT32 capacity, UINT32 slot,
                                 UINT32 pcm_gain)
{
    Program p = {out, capacity, 0u};
    if (pcm_gain > DAGU_CS35L41_MAX_PCM_GAIN) pcm_gain = DAGU_CS35L41_MAX_PCM_GAIN;
    slot &= 0x3Fu;

    /* Identify first: the probe path reads the same two registers. */
    emit_read(&p, DAGU_CS35L41_REG_DEVID);
    emit_read(&p, DAGU_CS35L41_REG_REVID);

    /* The host polls IRQ1_STATUS1; mask every IRQ1 line so nothing else fires. */
    emit_write(&p, DAGU_CS35L41_REG_IRQ1_MASK1, 0xFFFFFFFFu);
    emit_write(&p, DAGU_CS35L41_REG_IRQ1_MASK2, 0xFFFFFFFFu);
    emit_write(&p, DAGU_CS35L41_REG_IRQ1_MASK3, 0xFFFFFFFFu);
    emit_write(&p, DAGU_CS35L41_REG_IRQ1_MASK4, 0xFFFFFFFFu);

    /* Internal boost: 1000 nH / 15 uF / 4000 mA peak (dagu stock DTB). */
    emit_update(&p, DAGU_CS35L41_REG_BSTCVRT_COEFF, DAGU_CS35L41_BST_COEFF_MASK,
                DAGU_CS35L41_BST_COEFF);
    emit_update(&p, DAGU_CS35L41_REG_BSTCVRT_SLOPE_LBST, DAGU_CS35L41_BST_SLOPE_LBST_MASK,
                DAGU_CS35L41_BST_SLOPE_LBST);
    emit_update(&p, DAGU_CS35L41_REG_BSTCVRT_PEAK_CUR, DAGU_CS35L41_BST_PEAK_CUR_MASK,
                DAGU_CS35L41_BST_PEAK_CUR_4000MA);
    emit_update(&p, DAGU_CS35L41_REG_PWR_CTRL2, DAGU_CS35L41_PWR_CTRL2_BST_EN_MASK,
                DAGU_CS35L41_PWR_CTRL2_BST_EN_INT);

    /* Unused SDOUT slots high-Z (stock cirrus,asp-sdout-hiz = 3). */
    emit_update(&p, DAGU_CS35L41_REG_SP_HIZ_CTRL, 0x00000003u, DAGU_CS35L41_ASP_SDOUT_HIZ);

    /* I2S slave, 16-bit RX word length, 48 kHz. */
    emit_update(&p, DAGU_CS35L41_REG_SP_FORMAT, DAGU_CS35L41_SP_FORMAT_MASK,
                DAGU_CS35L41_SP_FORMAT_VALUE);
    emit_update(&p, DAGU_CS35L41_REG_SP_RX_WL, 0x0000003Fu, DAGU_CS35L41_SP_RX_WL_16);
    emit_update(&p, DAGU_CS35L41_REG_GLOBAL_CLK_CTRL, 0x0000001Fu, DAGU_CS35L41_GLOBAL_CLK_48K);

    /* PLL locked to the 1.536 MHz SCLK of 48 kHz / 16-bit / 2 ch (openloop tune, then lock). */
    emit_update(&p, DAGU_CS35L41_REG_PLL_CLK_CTRL, 0x00000800u, 0x00000800u);  /* OPENLOOP */
    emit_update(&p, DAGU_CS35L41_REG_PLL_CLK_CTRL, 0x000007E0u, 0x1Bu << 5);   /* REFCLK */
    emit_update(&p, DAGU_CS35L41_REG_PLL_CLK_CTRL, 0x00000010u, 0x00000000u);  /* PLL_CLK_EN=0 */
    emit_update(&p, DAGU_CS35L41_REG_PLL_CLK_CTRL, 0x00000007u, 0x00000000u);  /* sel = SCLK */
    emit_update(&p, DAGU_CS35L41_REG_PLL_CLK_CTRL, 0x00000800u, 0x00000000u);  /* OPENLOOP=0 */
    emit_update(&p, DAGU_CS35L41_REG_PLL_CLK_CTRL, 0x00000010u, 0x00000010u);  /* PLL_CLK_EN=1 */

    /* ASP RX1 straight into DAC PCM1 (no Halo DSP/.wmfw), this amplifier's slot, safe gain. */
    emit_update(&p, DAGU_CS35L41_REG_DAC_PCM1_SRC, DAGU_CS35L41_DAC_PCM1_SRC_MASK,
                DAGU_CS35L41_DAC_PCM1_SRC_ASPRX1);
    emit_update(&p, DAGU_CS35L41_REG_SP_FRAME_RX_SLOT, 0x0000003Fu, slot);
    emit_update(&p, DAGU_CS35L41_REG_AMP_GAIN_CTRL, 0x000003E0u, pcm_gain << 5);
    /* 0 dB digital volume, 4 ms soft ramp. */
    emit_update(&p, DAGU_CS35L41_REG_AMP_DIG_VOL_CTRL, 0x00003FFFu, 0x00000004u);

    return p.count;
}

UINT32 dagu_cs35l41_pup_patch_program(DaguCs35l41Step *out, UINT32 capacity)
{
    Program p = {out, capacity, 0u};
    emit_pup_patch(&p);
    return p.count;
}

UINT32 dagu_cs35l41_pdn_patch_program(DaguCs35l41Step *out, UINT32 capacity)
{
    Program p = {out, capacity, 0u};
    emit_pdn_patch(&p);
    return p.count;
}

UINT32 dagu_cs35l41_pup_program(DaguCs35l41Step *out, UINT32 capacity)
{
    Program p = {out, capacity, 0u};
    /* Unmute the ASP receiver, then the datasheet patch, then amp and global enable. */
    emit_update(&p, DAGU_CS35L41_REG_SP_ENABLES, DAGU_CS35L41_SP_ENABLES_ASP_RX1_EN,
                DAGU_CS35L41_SP_ENABLES_ASP_RX1_EN);
    emit_pup_patch(&p);
    emit_update(&p, DAGU_CS35L41_REG_PWR_CTRL2, DAGU_CS35L41_PWR_CTRL2_AMP_EN,
                DAGU_CS35L41_PWR_CTRL2_AMP_EN);
    emit_update(&p, DAGU_CS35L41_REG_PWR_CTRL1, DAGU_CS35L41_PWR_CTRL1_GLOBAL_EN,
                DAGU_CS35L41_PWR_CTRL1_GLOBAL_EN);
    emit_delay(&p, 5u);
    emit_read(&p, DAGU_CS35L41_REG_IRQ1_STATUS1);
    emit_write(&p, DAGU_CS35L41_REG_IRQ1_STATUS1, DAGU_CS35L41_IRQ1_PUP_DONE);
    return p.count;
}

UINT32 dagu_cs35l41_pdn_program(DaguCs35l41Step *out, UINT32 capacity)
{
    Program p = {out, capacity, 0u};
    emit_update(&p, DAGU_CS35L41_REG_PWR_CTRL1, DAGU_CS35L41_PWR_CTRL1_GLOBAL_EN, 0u);
    emit_delay(&p, 5u);
    emit_write(&p, DAGU_CS35L41_REG_IRQ1_STATUS1, DAGU_CS35L41_IRQ1_PDN_DONE);
    emit_update(&p, DAGU_CS35L41_REG_PWR_CTRL2, DAGU_CS35L41_PWR_CTRL2_AMP_EN, 0u);
    emit_pdn_patch(&p);
    emit_update(&p, DAGU_CS35L41_REG_SP_ENABLES, DAGU_CS35L41_SP_ENABLES_ASP_RX1_EN, 0u);
    return p.count;
}

UINT32 dagu_cs35l41_status_program(DaguCs35l41Step *out, UINT32 capacity)
{
    Program p = {out, capacity, 0u};
    emit_read(&p, DAGU_CS35L41_REG_DEVID);
    emit_read(&p, DAGU_CS35L41_REG_REVID);
    emit_read(&p, DAGU_CS35L41_REG_IRQ1_STATUS1);
    emit_read(&p, DAGU_CS35L41_REG_PWR_CTRL1);
    return p.count;
}

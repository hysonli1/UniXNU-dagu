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
    UINTN capacity;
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

/* ---- Tertiary TDM (DSP_A, 6.144 MHz BCLK, 48 kHz, 16-bit words in 32-bit slots) ---- */

UINT32 dagu_cs35l41_sp_rate_code(UINT32 bclk_hz)
{
    /* The stock vendor driver's cs35l41_pll_sysclk[]: 6144000 -> 0x28, 3072000 -> 0x21,
     * 1536000 -> 0x1B. The k81 driver restores this same code into SP_RATE_CTRL bits 5:0. */
    switch (bclk_hz) {
        case DAGU_CS35L41_BCLK_3072K:
            return DAGU_CS35L41_REFCLK_3072K;
        case DAGU_CS35L41_BCLK_1536K:
            return DAGU_CS35L41_REFCLK_1536K;
        case DAGU_CS35L41_BCLK_6144K:
        default:
            return DAGU_CS35L41_REFCLK_6144K;
    }
}

UINT32 dagu_cs35l41_pll_clk_ctrl(UINT32 bclk_hz)
{
    /* cs35l41_component_set_sysclk() ends with: OPENLOOP = 0, REFCLK_FREQ = code,
     * CLK_EN = 1, CLK_SEL = 0 (SCLK is the BCLK pin), FORCE_EN = 1. */
    const UINT32 code = dagu_cs35l41_sp_rate_code(bclk_hz);
    return (code << DAGU_CS35L41_PLL_REFCLK_FREQ_SHIFT) |
           ((UINT32)DAGU_CS35L41_PLL_CLK_SEL_SCLK << 0) | DAGU_CS35L41_PLL_CLK_EN |
           DAGU_CS35L41_PLL_FORCE_EN;
}

UINT32 dagu_cs35l41_sp_format(BOOL invert_fsync)
{
    const UINT32 format = DAGU_CS35L41_SP_FORMAT_TDM;
    return invert_fsync ? (format | DAGU_CS35L41_SP_FORMAT_LRCLK_INV) : format;
}

UINT32 dagu_cs35l41_vol_reg_from_db(INT32 gain_db)
{
    INT32 db = gain_db;
    if (db > DAGU_CS35L41_GAIN_MAX_DB) db = DAGU_CS35L41_GAIN_MAX_DB;
    if (db < DAGU_CS35L41_GAIN_MIN_DB) db = DAGU_CS35L41_GAIN_MIN_DB;
    /* 0.125 dB per LSB in an 11-bit two's complement field: -18 dB -> -144 -> 0x770. */
    const INT32 steps = db * (INT32)DAGU_CS35L41_AMP_DIG_VOL_STEPS_PER_DB;
    const UINT32 field =
        ((UINT32)(steps + (INT32)DAGU_CS35L41_AMP_DIG_VOL_FIELD_WRAP)) &
        DAGU_CS35L41_AMP_DIG_VOL_FIELD_MASK;
    return (field << DAGU_CS35L41_AMP_DIG_VOL_SHIFT) | DAGU_CS35L41_AMP_DIG_VOL_RAMP_4MS;
}

UINT32 dagu_cs35l41_vol_reg_mute(VOID)
{
    return (DAGU_CS35L41_AMP_DIG_VOL_MUTE_FIELD << DAGU_CS35L41_AMP_DIG_VOL_SHIFT) |
           DAGU_CS35L41_AMP_DIG_VOL_RAMP_30MS;
}

/* Board defaults when the caller passes nothing. */
static DaguCs35l41TdmConfig tdm_defaults(const DaguCs35l41TdmConfig *cfg)
{
    DaguCs35l41TdmConfig local;
    if (cfg != 0) return *cfg;
    local.rx_slot = 0u;
    local.gain_db = DAGU_CS35L41_SAFE_GAIN_DB;
    local.invert_fsync = 1;
    local.bclk_hz = DAGU_CS35L41_BCLK_6144K;
    return local;
}

UINT32 dagu_cs35l41_build_tdm_init(const DaguCs35l41TdmConfig *cfg, DaguCs35l41Step *steps,
                                   UINTN cap)
{
    Program p = {steps, cap, 0u};
    const DaguCs35l41TdmConfig c = tdm_defaults(cfg);
    const UINT32 slot = (c.rx_slot > 3u) ? 3u : (UINT32)c.rx_slot;

    /* Identity first: the caller logs what actually answered before it is reconfigured. */
    emit_read(&p, DAGU_CS35L41_REG_DEVID);
    emit_read(&p, DAGU_CS35L41_REG_REVID);

    /* Mute the analog output while the ASP and the PLL are being reprogrammed. */
    emit_update(&p, DAGU_CS35L41_REG_AMP_OUT_MUTE, DAGU_CS35L41_AMP_OUT_MUTE_EN,
                DAGU_CS35L41_AMP_OUT_MUTE_EN);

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

    /* DSP_A slave, 32-bit slots, 16-bit RX/TX words, FSYNC polarity from the board. */
    emit_update(&p, DAGU_CS35L41_REG_SP_FORMAT, DAGU_CS35L41_SP_FORMAT_TDM_MASK,
                dagu_cs35l41_sp_format(c.invert_fsync));
    emit_update(&p, DAGU_CS35L41_REG_SP_RX_WL, 0x0000003Fu, DAGU_CS35L41_SP_RX_WL_16);
    /* k81 hw_params keeps RX and TX on the same word length. */
    emit_update(&p, DAGU_CS35L41_REG_SP_TX_WL, 0x0000003Fu, DAGU_CS35L41_SP_RX_WL_16);
    emit_update(&p, DAGU_CS35L41_REG_SP_RATE_CTRL, 0x0000003Fu,
                dagu_cs35l41_sp_rate_code(c.bclk_hz));
    emit_update(&p, DAGU_CS35L41_REG_GLOBAL_CLK_CTRL, 0x0000001Fu, DAGU_CS35L41_GLOBAL_CLK_48K);

    /* PLL: open-loop tune, select the 6.144 MHz BCLK, then lock. FORCE_EN stays clear
     * (PLL_CLK_CTRL == 0x510), matching the stock k81 component_set_sysclk(). */
    emit_update(&p, DAGU_CS35L41_REG_PLL_CLK_CTRL, DAGU_CS35L41_PLL_OPENLOOP,
                DAGU_CS35L41_PLL_OPENLOOP);
    emit_update(&p, DAGU_CS35L41_REG_PLL_CLK_CTRL, DAGU_CS35L41_PLL_REFCLK_FREQ_MASK,
                dagu_cs35l41_sp_rate_code(c.bclk_hz) << DAGU_CS35L41_PLL_REFCLK_FREQ_SHIFT);
    emit_update(&p, DAGU_CS35L41_REG_PLL_CLK_CTRL, DAGU_CS35L41_PLL_CLK_EN, 0u);
    emit_update(&p, DAGU_CS35L41_REG_PLL_CLK_CTRL, DAGU_CS35L41_PLL_CLK_SEL_MASK,
                DAGU_CS35L41_PLL_CLK_SEL_SCLK);
    emit_update(&p, DAGU_CS35L41_REG_PLL_CLK_CTRL, DAGU_CS35L41_PLL_OPENLOOP, 0u);
    emit_update(&p, DAGU_CS35L41_REG_PLL_CLK_CTRL, DAGU_CS35L41_PLL_CLK_EN,
                DAGU_CS35L41_PLL_CLK_EN);

    /* ASP RX1 straight into DAC PCM1 (no Halo DSP / .wmfw): this amplifier's slot, then volume. */
    emit_update(&p, DAGU_CS35L41_REG_SP_FRAME_RX_SLOT, DAGU_CS35L41_SP_FRAME_RX_SLOT_MASK, slot);
    emit_update(&p, DAGU_CS35L41_REG_DAC_PCM1_SRC, DAGU_CS35L41_DAC_PCM1_SRC_MASK,
                DAGU_CS35L41_DAC_PCM1_SRC_ASPRX1);
    emit_update(&p, DAGU_CS35L41_REG_AMP_DIG_VOL_CTRL, DAGU_CS35L41_AMP_DIG_VOL_MASK,
                dagu_cs35l41_vol_reg_from_db(c.gain_db));

    /* Unmute last, with the amplifier still disabled: GLOBAL_EN is the power-up's job. */
    emit_update(&p, DAGU_CS35L41_REG_AMP_OUT_MUTE, DAGU_CS35L41_AMP_OUT_MUTE_EN, 0u);
    return p.count;
}

UINT32 dagu_cs35l41_build_power_up(const DaguCs35l41TdmConfig *cfg, DaguCs35l41Step *steps,
                                   UINTN cap)
{
    Program p = {steps, cap, 0u};
    (VOID)cfg; /* the power sequence is rate independent; the config is only for the contract */

    /* ASP RX1 receives before the amp is enabled, then the datasheet patch and GLOBAL_EN. */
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

UINT32 dagu_cs35l41_build_power_down(const DaguCs35l41TdmConfig *cfg, DaguCs35l41Step *steps,
                                     UINTN cap)
{
    Program p = {steps, cap, 0u};
    (VOID)cfg;

    /* Mute, fade the digital volume, then drop GLOBAL_EN: no click reaches the speaker. */
    emit_update(&p, DAGU_CS35L41_REG_AMP_OUT_MUTE, DAGU_CS35L41_AMP_OUT_MUTE_EN,
                DAGU_CS35L41_AMP_OUT_MUTE_EN);
    emit_update(&p, DAGU_CS35L41_REG_AMP_DIG_VOL_CTRL, DAGU_CS35L41_AMP_DIG_VOL_MASK,
                dagu_cs35l41_vol_reg_mute());
    emit_delay(&p, 30u);
    emit_update(&p, DAGU_CS35L41_REG_PWR_CTRL1, DAGU_CS35L41_PWR_CTRL1_GLOBAL_EN, 0u);
    emit_delay(&p, 5u);
    emit_read(&p, DAGU_CS35L41_REG_IRQ1_STATUS1);
    emit_write(&p, DAGU_CS35L41_REG_IRQ1_STATUS1, DAGU_CS35L41_IRQ1_PDN_DONE);
    emit_update(&p, DAGU_CS35L41_REG_PWR_CTRL2, DAGU_CS35L41_PWR_CTRL2_AMP_EN, 0u);
    emit_pdn_patch(&p);
    emit_update(&p, DAGU_CS35L41_REG_SP_ENABLES, DAGU_CS35L41_SP_ENABLES_ASP_RX1_EN, 0u);
    return p.count;
}

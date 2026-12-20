/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host test of the dagu Phase E microphone path. This links the pure half of
 * package/Audio/dsp/DaguAudioMic.cpp directly (no IOKit, no DAGU_AUDIO_KERNEL): the six Bolero
 * register encodings, the three LPI pad encodings, the DEC/MUX offset math and the sample
 * statistics the `audio.mic` capture loop feeds every 10 ms period are pinned here, so the MMIO
 * sequence cannot drift from what the reference board's J716fAdspProbe.cpp:1882-2030 does.
 *
 * Covered:
 *   1. CDC_DMIC_CTL (DIV_2P4M = 2 -> 0x05) and its DIV/ENABLE bit decomposition.
 *   2. The TX DEC ADC mux: DMIC CFG0 selects DMIC0..3 as 1..4 in bits 7:4 (out of range -> DMIC0),
 *      CFG1 selects MSM_DMIC (bits 1:0 = 0), both preserving every other bit.
 *   3. The DEC path registers: 48 kHz | clock enable | mute in PATH_CTL (0x04 | 0x20 | 0x10),
 *      ADC_DMIC_SEL | 75 Hz HPF in PATH_CFG0 (0xA0 with 0xE6 owned), and the exact mute ->
 *      clock-on-muted -> unmute sequence selectDmicLocked() writes.
 *   4. The LPI TLMM pads: clock 0x2C4 (func 1, 8 mA, output enable) + VAL 0x002 (OUT_HIGH),
 *      data 0x0C4 (func 1, 8 mA, input).
 *   5. The DEC/MUX offsets: DEC n = 0x0400 + 0x80n, mux n = 0x0100 + 8n; the driver's DEC0 is
 *      0x0400 / 0x0100 (+4 = CFG1), DEC2 is 0x0500 / 0x0110, matching DaguAudioMic.h.
 *   5b. The SWR_MIC mux for an analog mic: ADC_MUXn_CFG1 = 1 (SWR_MIC) and ADC_MUXn_CFG0 indexing
 *      the vendor's one-based `smic_mux_text[]` -- 0 = ZERO, 1..4 = ADC0..ADC3 -- plus
 *      TX_PATH_CFG0 with ADC_DMIC_SEL = 0. The v18d off-by-one bug lived here.
 *   6. The DMIC index clamp (0..3, anything else 0).
 *   7. The capture geometry: 32 KiB / eight 960-byte slots / four in flight / 48 kHz x 10 ms.
 *   7b. The native dual-mic order: ch0 Top = SWR ADC3 (AMIC5) -> DEC0, ch1 Main = SWR ADC0
 *       (AMIC1) -> DEC1, and TX_VOL_CTL 0x00 = 0 dB (the +12 dB bug).
 *   8. DaguAudioMicSampleStats: the empty state, digital silence, both full-scale endpoints
 *      (-32768 is the one that overflows a naive INT16 negation), a mixed waveform, multi-chunk
 *      accumulation against one pass, and the null/zero-count guards.
 *
 * Build (macOS):
 *   clang++ -std=gnu++2b -Wall -Wextra -Werror -fsanitize=address,undefined \
 *       -I package/Common -I package/Audio/dsp \
 *       package/Audio/tests/audio_mic_test.cpp package/Audio/dsp/DaguAudioMic.cpp
 */
#include "DaguAudioMic.h"

#include <cstddef>
#include <cstdio>

static int g_checks;
static int g_failures;

#define CHECK(cond)                                                     \
    do {                                                                \
        ++g_checks;                                                     \
        if (!(cond)) {                                                  \
            ++g_failures;                                               \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        }                                                               \
    } while (0)

#define SECTION(name) std::printf("== %s\n", name)

/* The struct the capture loop fills in place: one field order, no padding surprises. */
static_assert(offsetof(DaguAudioMicSampleStats, samples) == 0, "stats.samples");
static_assert(offsetof(DaguAudioMicSampleStats, nonzero) == 4, "stats.nonzero");
static_assert(offsetof(DaguAudioMicSampleStats, peak) == 8, "stats.peak");
static_assert(offsetof(DaguAudioMicSampleStats, min_val) == 12, "stats.min_val");
static_assert(offsetof(DaguAudioMicSampleStats, max_val) == 16, "stats.max_val");
static_assert(offsetof(DaguAudioMicSampleStats, sum_abs) == 24, "stats.sum_abs");
static_assert(offsetof(DaguAudioMicSampleStats, mean_abs) == 32, "stats.mean_abs");
static_assert(sizeof(DaguAudioMicSampleStats) == 40, "stats size");

/* idx of DMIC0..DMIC3 inside CDC_TX_INP_MUX_ADC_MUX2_CFG0; 0 means "no input". */
static void test_dmic_ctl(void)
{
    SECTION("CDC_DMIC_CTL value (DIV_2P4M + ENABLE)");

    CHECK(dagu_bolero_dmic_ctl_value(2u, true) == 0x05u);
    CHECK(dagu_bolero_dmic_ctl_value(2u, false) == 0x04u);
    CHECK(dagu_bolero_dmic_ctl_value(0u, true) == 0x01u);
    CHECK(dagu_bolero_dmic_ctl_value(0u, false) == 0x00u);
    CHECK(dagu_bolero_dmic_ctl_value(7u, true) == 0x0Fu);

    /* Only bits 3:1 are the divider: junk above bit 3 cannot bleed into ENABLE or the field. */
    CHECK(dagu_bolero_dmic_ctl_value(0x1Au, true) == 0x05u);
    CHECK(dagu_bolero_dmic_ctl_value(0xFFFFFFFFu, true) == 0x0Fu);
    CHECK(dagu_bolero_dmic_ctl_value(0x80000002u, false) == 0x04u);

    for (UINT32 div = 0u; div < 8u; ++div) {
        const UINT32 on = dagu_bolero_dmic_ctl_value(div, true);
        const UINT32 off = dagu_bolero_dmic_ctl_value(div, false);
        CHECK((on & 0x1u) == 1u);
        CHECK((off & 0x1u) == 0u);
        CHECK(((on >> 1) & 0x7u) == div);
        CHECK((off | 0x1u) == on);
        CHECK(on <= 0x0Fu); /* nothing above the 4-bit field */
    }
}

static void test_tx_mux_cfg0(void)
{
    SECTION("CDC_TX_INP_MUX_ADC_MUX2_CFG0 (DMIC n -> input n + 1)");

    CHECK(dagu_bolero_tx_mux_cfg0_update(0u, 0u) == 0x10u);
    CHECK(dagu_bolero_tx_mux_cfg0_update(0u, 1u) == 0x20u);
    CHECK(dagu_bolero_tx_mux_cfg0_update(0u, 2u) == 0x30u);
    CHECK(dagu_bolero_tx_mux_cfg0_update(0u, 3u) == 0x40u);

    /* Everything outside bits 7:4 survives the update. */
    CHECK(dagu_bolero_tx_mux_cfg0_update(0xFFFFFF0Fu, 0u) == 0xFFFFFF1Fu);
    CHECK(dagu_bolero_tx_mux_cfg0_update(0xFFFFFFFFu, 3u) == 0xFFFFFF4Fu);
    CHECK(dagu_bolero_tx_mux_cfg0_update(0x0Fu, 2u) == 0x3Fu);
    CHECK(dagu_bolero_tx_mux_cfg0_update(0x1234ABCDu, 1u) == 0x1234AB2Du);

    /* Out-of-range indexes select DMIC0 (the clamp contract), never input 5..15. */
    CHECK(dagu_bolero_tx_mux_cfg0_update(0u, 4u) == 0x10u);
    CHECK(dagu_bolero_tx_mux_cfg0_update(0u, 0xFFFFFFFFu) == 0x10u);
    CHECK(dagu_bolero_tx_mux_cfg0_update(0x1FFu, 4u) == 0x11Fu);

    /* Four distinct nibbles, so DEC2 really is switchable per DMIC. */
    CHECK(dagu_bolero_tx_mux_cfg0_update(0u, 0u) != dagu_bolero_tx_mux_cfg0_update(0u, 1u));
    CHECK(dagu_bolero_tx_mux_cfg0_update(0u, 2u) != dagu_bolero_tx_mux_cfg0_update(0u, 3u));
}

/* The v18d regression: the SWR_MIC side of the DEC input mux. The field indexes the vendor's
 * `smic_mux_text[]` (tx-macro.c:1383-1387), which is ONE-BASED:
 *     0 = ZERO (no input), 1..4 = ADC0..ADC3 (the WCD938x's ADC1..ADC4), 5..12 = SWR_DMIC0..7.
 * Writing the bare 0-based index -- what v18c did -- selected ZERO for mic 0 and shifted every
 * other mic one channel up, so the decimator was never fed and the capture read all zeroes. */
static void test_tx_mux_swr_mic(void)
{
    SECTION("DEC mux for an analog mic (smic_mux_text: 0 = ZERO, 1..4 = ADC0..ADC3)");

    /* ADC_MUXn_CFG1: bits 1:0 = 1 selects SWR_MIC over MSM_DMIC. */
    CHECK(dagu_bolero_tx_mux_cfg1_swr_mic(0u) == 0x1u);
    CHECK(dagu_bolero_tx_mux_cfg1_swr_mic(0x3u) == 0x1u);
    CHECK(dagu_bolero_tx_mux_cfg1_swr_mic(0xFFFFFFFFu) == 0xFFFFFFFDu);
    CHECK((dagu_bolero_tx_mux_cfg1_swr_mic(0xFFFFFFFFu) & 0x3u) == 0x1u);
    /* It differs from the DMIC helper's value (0 = MSM_DMIC), which is the whole point. */
    CHECK(dagu_bolero_tx_mux_cfg1_swr_mic(0xFFu) != dagu_bolero_tx_mux_cfg1_update(0xFFu));
    CHECK((dagu_bolero_tx_mux_cfg1_swr_mic(0xFFu) & ~0x3u) ==
          (dagu_bolero_tx_mux_cfg1_update(0xFFu) & ~0x3u));

    /* ADC_MUXn_CFG0 low nibble: adc_idx 0..3 -> 1..4, and the field is never 0 (ZERO). */
    CHECK(dagu_bolero_tx_mux_cfg0_swr_mic(0u, 0u) == 0x1u);
    CHECK(dagu_bolero_tx_mux_cfg0_swr_mic(0u, 1u) == 0x2u);
    CHECK(dagu_bolero_tx_mux_cfg0_swr_mic(0u, 2u) == 0x3u);
    CHECK(dagu_bolero_tx_mux_cfg0_swr_mic(0u, 3u) == 0x4u);

    /* The clamp: an out-of-range index falls back to ADC0 (1), never to ZERO. */
    CHECK(dagu_bolero_tx_mux_cfg0_swr_mic(0u, 4u) == 0x1u);
    CHECK(dagu_bolero_tx_mux_cfg0_swr_mic(0u, 99u) == 0x1u);
    CHECK(dagu_bolero_tx_mux_cfg0_swr_mic(0u, 0xFFFFFFFFu) == 0x1u);

    /* For every valid index the value is non-zero -- the v18c bug made mic 0 write ZERO. */
    for (UINT32 idx = 0u; idx < 4u; ++idx) {
        CHECK((dagu_bolero_tx_mux_cfg0_swr_mic(0u, idx) & 0x0Fu) == (idx + 1u));
        CHECK((dagu_bolero_tx_mux_cfg0_swr_mic(0u, idx) & 0x0Fu) != 0u);
    }

    /* Bits 7:4 (the DMIC selector) are preserved exactly; bits 6..4 of a stale DMIC field must
     * not survive as part of the SWR index. */
    CHECK(dagu_bolero_tx_mux_cfg0_swr_mic(0xF0u, 0u) == 0xF1u);
    CHECK(dagu_bolero_tx_mux_cfg0_swr_mic(0xF0u, 3u) == 0xF4u);
    CHECK(dagu_bolero_tx_mux_cfg0_swr_mic(0x1234ABF0u, 2u) == 0x1234ABF3u);
    CHECK((dagu_bolero_tx_mux_cfg0_swr_mic(0xFFFFFFFFu, 1u) & 0xF0u) == 0xF0u);
    CHECK(dagu_bolero_tx_mux_cfg0_swr_mic(0xFFu, 0u) == 0xF1u);

    /* The four ADC indexes are all distinct, and none collides with the DMIC helper's field. */
    CHECK(dagu_bolero_tx_mux_cfg0_swr_mic(0u, 0u) != dagu_bolero_tx_mux_cfg0_swr_mic(0u, 1u));
    CHECK(dagu_bolero_tx_mux_cfg0_swr_mic(0u, 1u) != dagu_bolero_tx_mux_cfg0_swr_mic(0u, 2u));
    CHECK(dagu_bolero_tx_mux_cfg0_swr_mic(0u, 2u) != dagu_bolero_tx_mux_cfg0_swr_mic(0u, 3u));
    CHECK(dagu_bolero_tx_mux_cfg0_swr_mic(0u, 3u) == 0x4u &&
          dagu_bolero_tx_mux_cfg0_update(0u, 3u) == 0x40u);

    /* Two writes are idempotent: re-selecting the same ADC changes nothing. */
    const UINT32 once = dagu_bolero_tx_mux_cfg0_swr_mic(0xF0u, 2u);
    CHECK(dagu_bolero_tx_mux_cfg0_swr_mic(once, 2u) == once);

    /* TX_PATH_CFG0 for an analog mic: bit 7 ADC_DMIC_SEL = 0, HPF = 1 (75 Hz), ADC_MODE = 0. */
    CHECK(dagu_bolero_tx_path_cfg0_amic(0u) == 0x20u);
    /* The owned mask is 0xE6 (bits 7..5 and 2..1); bit 0 and bits 4/3 survive untouched, so an
     * all-ones input keeps 0x19 and an input of 0x1F keeps 0x19 | 0x20 = 0x39. */
    CHECK(dagu_bolero_tx_path_cfg0_amic(0xFFFFFFFFu) == 0xFFFFFF39u);
    CHECK(dagu_bolero_tx_path_cfg0_amic(0x1Fu) == 0x39u);
    CHECK((dagu_bolero_tx_path_cfg0_amic(0u) & 0x80u) == 0u);          /* AMIC, not a DMIC pad */
    CHECK(((dagu_bolero_tx_path_cfg0_amic(0u) >> 5) & 0x3u) == 1u);    /* HPF 75 Hz */
    CHECK(((dagu_bolero_tx_path_cfg0_amic(0u) >> 1) & 0x3u) == 0u);    /* ADC_MODE 0 */
    CHECK((dagu_bolero_tx_path_cfg0_amic(0xFFFFFFFFu) & 0xE6u) == 0x20u);
    /* Bit 7 is exactly what separates the AMIC path from the DMIC one. */
    CHECK((dagu_bolero_tx_path_cfg0_amic(0u) & 0x80u) !=
          (dagu_bolero_tx_path_cfg0_update(0u) & 0x80u));
}

static void test_tx_mux_cfg1(void)
{
    SECTION("CDC_TX_INP_MUX_ADC_MUX2_CFG1 (MSM_DMIC = 0)");

    CHECK(dagu_bolero_tx_mux_cfg1_update(0xFFFFFFFFu) == 0xFFFFFFFCu);
    CHECK(dagu_bolero_tx_mux_cfg1_update(0x3u) == 0x0u);
    CHECK(dagu_bolero_tx_mux_cfg1_update(0x5u) == 0x4u);
    CHECK(dagu_bolero_tx_mux_cfg1_update(0xA5u) == 0xA4u);
    CHECK((dagu_bolero_tx_mux_cfg1_update(0xFFFFFFFFu) & 0x3u) == 0u);
}

static void test_tx_path_ctl(void)
{
    SECTION("CDC_TX2_TX_PATH_CTL (48 kHz | clock enable | mute)");

    CHECK(dagu_bolero_tx_path_ctl_value(0u, false, false) == 0x04u);
    CHECK(dagu_bolero_tx_path_ctl_value(0u, true, false) == 0x24u);
    CHECK(dagu_bolero_tx_path_ctl_value(0u, false, true) == 0x14u);
    CHECK(dagu_bolero_tx_path_ctl_value(0u, true, true) == 0x34u);

    /* bits 5:0 are fully owned: a stale field is replaced, not merged. */
    CHECK(dagu_bolero_tx_path_ctl_value(0x3Fu, false, false) == 0x04u);
    CHECK((dagu_bolero_tx_path_ctl_value(0x3Fu, true, true) & 0x3Fu) == 0x34u);
    CHECK((dagu_bolero_tx_path_ctl_value(0u, false, false) & 0x0Fu) == 0x04u); /* 48 kHz */

    /* Everything above bit 5 is preserved. */
    CHECK(dagu_bolero_tx_path_ctl_value(0xFFFFFFC0u, true, true) == 0xFFFFFFF4u);
    CHECK(dagu_bolero_tx_path_ctl_value(0x80000000u, false, false) == 0x80000004u);

    /* The three writes selectDmicLocked() makes: mute -> clock on muted -> unmute. */
    const UINT32 muted = dagu_bolero_tx_path_ctl_value(0u, false, true);
    const UINT32 clockOn = dagu_bolero_tx_path_ctl_value(muted, true, true);
    const UINT32 unmuted = clockOn & ~0x10u;
    CHECK(muted == 0x14u);
    CHECK(clockOn == 0x34u);
    CHECK(unmuted == 0x24u);
    CHECK((unmuted & 0x20u) == 0x20u); /* DEC2 clock still on */
    CHECK((unmuted & 0x10u) == 0u);    /* ... and unmuted */
    CHECK((unmuted & 0x0Fu) == 0x04u); /* ... at 48 kHz */
}

static void test_tx_path_cfg0(void)
{
    SECTION("CDC_TX2_TX_PATH_CFG0 (ADC_DMIC_SEL | 75 Hz HPF)");

    CHECK(dagu_bolero_tx_path_cfg0_update(0u) == 0xA0u);
    CHECK(dagu_bolero_tx_path_cfg0_update(0xFFu) == 0xB9u);
    CHECK(dagu_bolero_tx_path_cfg0_update(0x1Fu) == 0xB9u);

    /* bit 7 = ADC_DMIC_SEL, bits 6:5 = HPF (1 = 75 Hz). */
    CHECK((dagu_bolero_tx_path_cfg0_update(0u) & 0x80u) == 0x80u);
    CHECK(((dagu_bolero_tx_path_cfg0_update(0u) >> 5) & 0x3u) == 1u);
    /* The owned mask (0xE6) ends at exactly 0xA0: ADC_MODE bits are cleared. */
    CHECK((dagu_bolero_tx_path_cfg0_update(0xFFFFFFFFu) & 0xE6u) == 0xA0u);
    /* Bits outside 0xE6 survive: bit 0, bit 3, bit 4. */
    CHECK(dagu_bolero_tx_path_cfg0_update(0x1u) == 0xA1u);
    CHECK(dagu_bolero_tx_path_cfg0_update(0x18u) == 0xB8u);
}

static void test_lpi_pads(void)
{
    SECTION("LPASS LPI TLMM DMIC pads");

    CHECK(dagu_bolero_lpi_clk_cfg() == 0x2C4u);
    CHECK(dagu_bolero_lpi_clk_val() == 0x002u);
    CHECK(dagu_bolero_lpi_data_cfg() == 0x0C4u);

    const UINT32 clkCfg = dagu_bolero_lpi_clk_cfg();
    const UINT32 dataCfg = dagu_bolero_lpi_data_cfg();

    /* func 1 in bits 5:2, 8 mA drive code 3 in bits 7:6. */
    CHECK(((clkCfg >> 2) & 0xFu) == 0x1u);
    CHECK(((clkCfg >> 6) & 0x3u) == 0x3u);
    CHECK(((dataCfg >> 2) & 0xFu) == 0x1u);
    CHECK(((dataCfg >> 6) & 0x3u) == 0x3u);

    /* The clock pad is an output, the data pad an input: exactly the OE bit differs. */
    CHECK(((clkCfg >> 9) & 0x1u) == 0x1u);
    CHECK(((dataCfg >> 9) & 0x1u) == 0x0u);
    CHECK((clkCfg & ~dataCfg) == 0x200u);

    /* VAL 2 is OUT_HIGH (not a toggle value 0/1). */
    CHECK((dagu_bolero_lpi_clk_val() & 0x3u) == 0x2u);
}

static void test_offsets(void)
{
    SECTION("DEC / ADC mux offsets");

    CHECK(dagu_bolero_tx_dec_offset(0u) == 0x0400u);
    CHECK(dagu_bolero_tx_dec_offset(1u) == 0x0480u);
    CHECK(dagu_bolero_tx_dec_offset(2u) == 0x0500u);
    CHECK(dagu_bolero_tx_dec_offset(3u) == 0x0580u);
    CHECK(dagu_bolero_tx_mux_offset(0u) == 0x0100u);
    CHECK(dagu_bolero_tx_mux_offset(1u) == 0x0108u);
    CHECK(dagu_bolero_tx_mux_offset(2u) == 0x0110u);
    CHECK(dagu_bolero_tx_mux_offset(3u) == 0x0118u);

    CHECK(dagu_bolero_tx_dec_offset(2u) - dagu_bolero_tx_dec_offset(1u) == 0x80u);
    CHECK(dagu_bolero_tx_mux_offset(2u) - dagu_bolero_tx_mux_offset(1u) == 0x8u);

    /* The driver's decimator is DEC0 (DAGU_BOLERO_DECIMATOR == 0u in DaguAudioBoard.h, which this
     * host test does not include), the block every single-channel vendor path uses; DEC2 is the
     * four-DMIC block the stock DT names. */
    CHECK(dagu_bolero_tx_dec_offset(0u) == 0x0400u);
    CHECK(dagu_bolero_tx_mux_offset(0u) == 0x0100u);
    CHECK(dagu_bolero_tx_mux_offset(0u) + 4u == 0x0104u);   /* DEC0's CFG1 */

    /* The other DEC registers are relative to the same 0x0500 base the driver's kDec* offsets
     * add to (DEC2 is shown for the arithmetic only). */
    const UINT32 dec = dagu_bolero_tx_dec_offset(2u);
    const UINT32 mux = dagu_bolero_tx_mux_offset(2u);
    CHECK(dec == 0x0500u);
    CHECK(mux == 0x0110u);
    CHECK(mux + 0x4u == 0x0114u);      /* CFG1 */
    CHECK(dec + 0x4u == 0x0504u);      /* PATH_CFG0 */
    CHECK(dec + 0xCu == 0x050Cu);      /* VOL_CTL */
    CHECK(dec + 0x18u == 0x0518u);     /* PATH_SEC2 */
}

static void test_clamp(void)
{
    SECTION("DMIC index clamp");

    CHECK(dagu_audio_mic_clamp_dmic(0u) == 0u);
    CHECK(dagu_audio_mic_clamp_dmic(1u) == 1u);
    CHECK(dagu_audio_mic_clamp_dmic(2u) == 2u);
    CHECK(dagu_audio_mic_clamp_dmic(3u) == 3u);
    CHECK(dagu_audio_mic_clamp_dmic(4u) == 0u);
    CHECK(dagu_audio_mic_clamp_dmic(5u) == 0u);
    CHECK(dagu_audio_mic_clamp_dmic(0xFFFFFFFFu) == 0u);
}

static void test_dual_and_gain(void)
{
    SECTION("dual-mic channel order + TX_VOL_CTL 0 dB (ABI v2 native 2ch)");

    /* HAL channel order: ch0 Top = WCD ADC4/SWR ADC3 -> Bolero DEC0, ch1 Main = WCD ADC1/
     * SWR ADC0 -> Bolero DEC1. The WCD route table in DaguSwrWcd maps ADC1 = 0, ADC4 = 3. */
    CHECK(DAGU_AUDIO_MIC_DUAL_ADC_TOP == 3u);
    CHECK(DAGU_AUDIO_MIC_DUAL_ADC_MAIN == 0u);
    CHECK(DAGU_AUDIO_MIC_DUAL_ADC_MASK == 0x9u);
    CHECK(DAGU_AUDIO_MIC_DUAL_GAIN_CODE == 12u);
    CHECK(DAGU_AUDIO_MIC_DUAL_DECIMATORS == 2u);

    CHECK(dagu_audio_mic_dual_adc_for_dec(0u) == 3u); /* DEC0 -> SWR ADC3 = AMIC5/Top */
    CHECK(dagu_audio_mic_dual_adc_for_dec(1u) == 0u); /* DEC1 -> SWR ADC0 = AMIC1/Main */
    CHECK(dagu_audio_mic_dual_adc_for_dec(2u) == 0xFFu);
    CHECK(dagu_audio_mic_dual_adc_for_dec(0xFFFFFFFFu) == 0xFFu);

    /* The one-based smic_mux_text field the driver writes for that pair: 1..4 = ADC0..ADC3.
     * DEC0 writes 4 (SWR ADC3/AMIC5), DEC1 writes 1 (SWR ADC0/AMIC1). */
    CHECK(dagu_bolero_tx_mux_cfg0_swr_mic(0u, DAGU_AUDIO_MIC_DUAL_ADC_TOP) == 0x4u);
    CHECK(dagu_bolero_tx_mux_cfg0_swr_mic(0u, DAGU_AUDIO_MIC_DUAL_ADC_MAIN) == 0x1u);

    /* DEC1 lives at 0x0480 with its mux at 0x0108, so the two routes never alias DEC0. */
    CHECK(dagu_bolero_tx_dec_offset(0u) == 0x0400u);
    CHECK(dagu_bolero_tx_dec_offset(1u) == 0x0480u);
    CHECK(dagu_bolero_tx_mux_offset(0u) == 0x0100u);
    CHECK(dagu_bolero_tx_mux_offset(1u) == 0x0108u);

    /* TX_VOL_CTL is signed 1 dB/code: 0x00 = 0 dB (the stock endfire value, TX_DEC Volume 84),
     * 0x0C = +12 dB (the noise-floor bug), 0xAC = -84 dB (the vendor mute helper). */
    CHECK(dagu_bolero_tx_vol_ctl_value(0) == 0x00u);
    CHECK(dagu_bolero_tx_vol_ctl_value(12) == 0x0Cu);
    CHECK(dagu_bolero_tx_vol_ctl_value(-84) == 0xACu);
    CHECK(dagu_bolero_tx_vol_ctl_value(127) == 0x7Fu);
    CHECK(dagu_bolero_tx_vol_ctl_value(-128) == 0x80u);
    CHECK(dagu_bolero_tx_vol_ctl_value(1000) == 0x7Fu);
    CHECK(dagu_bolero_tx_vol_ctl_value(-1000) == 0x80u);
    CHECK(dagu_bolero_tx_vol_ctl_value(0) != 0x0Cu);
}

static void test_geometry(void)
{
    SECTION("capture geometry");

    CHECK(DAGU_AUDIO_MIC_DMA_BYTES == 0x8000u);
    CHECK(DAGU_AUDIO_MIC_SLOT_BYTES == 960u);
    CHECK(DAGU_AUDIO_MIC_PERIOD_MS == 10u);
    CHECK(DAGU_AUDIO_MIC_SLOTS == 8u);
    CHECK(DAGU_AUDIO_MIC_IN_FLIGHT == 4u);
    CHECK(DAGU_AUDIO_MIC_SESSION == 2u);
    CHECK(DAGU_AUDIO_MIC_STREAM == 1u);

    /* 48 kHz / 100 = 480 frames, x 1 ch x 2 B = 960 B; four reads in flight is below the
     * eight rotating slots, and the slots fit the 32 KiB buffer with room to spare. */
    CHECK((48000u / 100u) * 1u * 2u == DAGU_AUDIO_MIC_SLOT_BYTES);
    CHECK(DAGU_AUDIO_MIC_IN_FLIGHT <= DAGU_AUDIO_MIC_SLOTS);
    CHECK(DAGU_AUDIO_MIC_SLOTS * DAGU_AUDIO_MIC_SLOT_BYTES <= DAGU_AUDIO_MIC_DMA_BYTES);

    CHECK(DAGU_AUDIO_MIC_MIN_MS < DAGU_AUDIO_MIC_DEFAULT_MS);
    CHECK(DAGU_AUDIO_MIC_DEFAULT_MS == 2000u);
    CHECK(DAGU_AUDIO_MIC_MAX_MS == 5000u);
    /* The 2 s default is 200 ten-millisecond periods. */
    CHECK(DAGU_AUDIO_MIC_DEFAULT_MS / DAGU_AUDIO_MIC_PERIOD_MS == 200u);
}

static void test_stats_init(void)
{
    SECTION("sample stats: empty accumulator");

    DaguAudioMicSampleStats st;
    /* Poison first: init must overwrite every field, not rely on a zeroed stack slot. */
    st.samples = 7u;
    st.nonzero = 7u;
    st.peak = 7;
    st.min_val = 7;
    st.max_val = 7;
    st.sum_abs = 7u;
    st.mean_abs = 7;
    dagu_audio_mic_stats_init(&st);

    CHECK(st.samples == 0u);
    CHECK(st.nonzero == 0u);
    CHECK(st.peak == 0);
    CHECK(st.min_val == 32767);
    CHECK(st.max_val == -32768);
    CHECK(st.sum_abs == 0u);
    CHECK(st.mean_abs == 0);
}

static void test_stats_silence(void)
{
    SECTION("sample stats: digital silence");

    static const INT16 silence[8] = {0, 0, 0, 0, 0, 0, 0, 0};
    DaguAudioMicSampleStats st;
    dagu_audio_mic_stats_init(&st);
    dagu_audio_mic_stats_accumulate(&st, silence, 8u);

    CHECK(st.samples == 8u);
    CHECK(st.nonzero == 0u);
    CHECK(st.peak == 0);
    CHECK(st.min_val == 0);
    CHECK(st.max_val == 0);
    CHECK(st.sum_abs == 0u);
    CHECK(st.mean_abs == 0);
}

static void test_stats_full_scale(void)
{
    SECTION("sample stats: full-scale endpoints");

    /* The one sample a naive INT16 negation would trap on. */
    static const INT16 negative_full[1] = {-32768};
    DaguAudioMicSampleStats st;
    dagu_audio_mic_stats_init(&st);
    dagu_audio_mic_stats_accumulate(&st, negative_full, 1u);
    CHECK(st.samples == 1u);
    CHECK(st.nonzero == 1u);
    CHECK(st.peak == 32768);
    CHECK(st.min_val == -32768);
    CHECK(st.max_val == -32768);
    CHECK(st.sum_abs == 32768u);
    CHECK(st.mean_abs == 32768);

    static const INT16 positive_full[1] = {32767};
    dagu_audio_mic_stats_init(&st);
    dagu_audio_mic_stats_accumulate(&st, positive_full, 1u);
    CHECK(st.peak == 32767);
    CHECK(st.min_val == 32767);
    CHECK(st.max_val == 32767);
    CHECK(st.sum_abs == 32767u);
    CHECK(st.mean_abs == 32767);

    static const INT16 both[2] = {-32768, 32767};
    dagu_audio_mic_stats_init(&st);
    dagu_audio_mic_stats_accumulate(&st, both, 2u);
    CHECK(st.samples == 2u);
    CHECK(st.nonzero == 2u);
    CHECK(st.peak == 32768);
    CHECK(st.min_val == -32768);
    CHECK(st.max_val == 32767);
    CHECK(st.sum_abs == 65535u);
    CHECK(st.mean_abs == 32767); /* (32768 + 32767) / 2 truncated */
}

static void test_stats_mixed(void)
{
    SECTION("sample stats: mixed waveform");

    static const INT16 mixed[7] = {0, -1, 1, 100, -100, 32767, -32768};
    DaguAudioMicSampleStats st;
    dagu_audio_mic_stats_init(&st);
    dagu_audio_mic_stats_accumulate(&st, mixed, 7u);

    CHECK(st.samples == 7u);
    CHECK(st.nonzero == 6u);
    CHECK(st.peak == 32768);
    CHECK(st.min_val == -32768);
    CHECK(st.max_val == 32767);
    CHECK(st.sum_abs == 65737u); /* 1 + 1 + 100 + 100 + 32767 + 32768 */
    CHECK(st.mean_abs == 9391);  /* 65737 / 7 */
}

static void test_stats_multichunk(void)
{
    SECTION("sample stats: multi-chunk equals one pass");

    static const INT16 waveform[12] = {0, 16, -16, 2048, -2048, 12345, -12345, 32767, -32768, 7,
                                       -7, 0};
    DaguAudioMicSampleStats whole;
    dagu_audio_mic_stats_init(&whole);
    dagu_audio_mic_stats_accumulate(&whole, waveform, 12u);

    DaguAudioMicSampleStats chunked;
    dagu_audio_mic_stats_init(&chunked);
    dagu_audio_mic_stats_accumulate(&chunked, waveform, 1u);
    dagu_audio_mic_stats_accumulate(&chunked, waveform + 1, 4u);
    dagu_audio_mic_stats_accumulate(&chunked, waveform + 5, 0u); /* no-op chunk */
    dagu_audio_mic_stats_accumulate(&chunked, waveform + 5, 7u);

    CHECK(chunked.samples == whole.samples);
    CHECK(chunked.nonzero == whole.nonzero);
    CHECK(chunked.peak == whole.peak);
    CHECK(chunked.min_val == whole.min_val);
    CHECK(chunked.max_val == whole.max_val);
    CHECK(chunked.sum_abs == whole.sum_abs);
    CHECK(chunked.mean_abs == whole.mean_abs);
    CHECK(whole.samples == 12u);

    /* A long capture: 200 x 480 full-scale negative samples (the default capture's period
     * count), i.e. ~1.9 s at 48 kHz. The running mean must stay exact across chunks. */
    DaguAudioMicSampleStats run;
    dagu_audio_mic_stats_init(&run);
    INT16 period[480];
    for (UINT32 i = 0u; i < 480u; ++i) period[i] = (INT16)-32768;
    for (UINT32 p = 0u; p < 200u; ++p) dagu_audio_mic_stats_accumulate(&run, period, 480u);
    CHECK(run.samples == 96000u);
    CHECK(run.nonzero == 96000u);
    CHECK(run.peak == 32768);
    CHECK(run.min_val == -32768);
    CHECK(run.max_val == -32768);
    CHECK(run.sum_abs == 96000u * 32768u);
    CHECK(run.mean_abs == 32768);
}

static void test_stats_guards(void)
{
    SECTION("sample stats: null / zero-count guards");

    static const INT16 samples[3] = {1, 2, 3};
    DaguAudioMicSampleStats st;
    dagu_audio_mic_stats_init(&st);
    dagu_audio_mic_stats_accumulate(&st, samples, 3u);
    const UINT32 savedSamples = st.samples;
    const UINT64 savedSum = st.sum_abs;

    dagu_audio_mic_stats_accumulate(&st, nullptr, 3u);
    dagu_audio_mic_stats_accumulate(&st, samples, 0u);
    CHECK(st.samples == savedSamples);
    CHECK(st.sum_abs == savedSum);

    dagu_audio_mic_stats_accumulate(nullptr, samples, 3u); /* must not crash */
    dagu_audio_mic_stats_init(nullptr);                    /* must not crash */
    CHECK(st.samples == savedSamples);
}

int main(void)
{
    test_dmic_ctl();
    test_tx_mux_cfg0();
    test_tx_mux_cfg1();
    test_tx_mux_swr_mic();
    test_tx_path_ctl();
    test_tx_path_cfg0();
    test_lpi_pads();
    test_offsets();
    test_clamp();
    test_dual_and_gain();
    test_geometry();
    test_stats_init();
    test_stats_silence();
    test_stats_full_scale();
    test_stats_mixed();
    test_stats_multichunk();
    test_stats_guards();

    if (g_failures != 0) {
        std::printf("audio_mic_test: %d/%d checks FAILED\n", g_failures, g_checks);
        return 1;
    }
    std::printf("audio_mic_test: all %d checks PASS\n", g_checks);
    return 0;
}

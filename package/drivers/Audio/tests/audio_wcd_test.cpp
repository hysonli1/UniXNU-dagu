/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host unit tests for the dagu WCD938x / SoundWire core. This links the pure half of
 * package/Audio/dsp/DaguSwrWcd.cpp directly (no IOKit, no DAGU_AUDIO_KERNEL) and pins every
 * encoding against the vendor audio-kernel:
 *
 *   1. dagu_swrm_pack_cmd      SWR_REG_VAL_PACK (swr-mstr-ctrl.c:41), including the all-ones
 *                              boundary and field isolation.
 *   2. dagu_swrm_frame_ctrl    SWRM_MCP_FRAME_CTRL_BANK layout: init 50x2 -> 0x2F0008 and the
 *                              live TX shape 50x16 -> 0x0005000F.
 *   3. dagu_swrm_ssp_period    swrm_get_ssp_period() (48 for 9.6 MHz 50x2, 6 for 50x16).
 *   4. dagu_swrm_dp_port_ctrl_addr  SWRM_DP_PORT_CTRL_BANK(n, m).
 *   5. dagu_swcd_update_bits   snd_soc_component_update_bits() semantics.
 *   6. dagu_wcd938x_micbias_vout_code  (mv - 1000) / 50, 2750 mV -> 0x23.
 *   7. dagu_wcd938x_adc_gain_code      1.5 dB/code gain code 0..20 clamp into ANA_TX_CHn[4:0]
 *                                      (board default code 12 = +18.0 dB; code 20 = +30.0 dB
 *                                      is the dagu stock Android value).
 *   8. dagu_wcd938x_chip_id_valid      DIGITAL_CHIP_ID2 == 0x0d.
 *   9. dagu_wcd938x_adc_ch_id          ADC1..ADC4 -> 0..3, sentinel 0xFF.
 *  10. dagu_wcd938x_swr_tx_clk_rate    banked 9.6/4.8/2.4/1.2/0.6 MHz nibbles.
 *  11. dagu_wcd938x_tx_ch_ctrl_reg/mask  ANA_TX_CH2/CH4 channel enable bits.
 *  12. dagu_wcd938x_amic_mux_update     TX_NEW_AMIC_MUX_CFG (INP3/INP4/INP5, HDR off).
 *  13. dagu_wcd938x_adc_route           the dagu ADC table (port/mask/master/micbias/frame),
 *                                      including ADC2 -> MICBIAS4 (AMIC2/3/4 on bias 4).
 *  13b. dagu_wcd938x_adc_plan / dagu_wcd938x_build_dp_writes: the dual-mic pair (WCD ADC1 +
 *       ADC4) merges into slave ports 0/1 and master DP2/DP3 with masks 0x1/0x2 and generates
 *       the exact 16-write SWR DP register sequence on a bank; neither channel is clobbered.
 *  14. dagu_swrm_frame_ctrl_live/active  the live-port word must be 0x0005000F, not 0x0005010F.
 *  15. The register constants themselves, so a typo in DaguSwrWcd.h cannot pass unnoticed.
 *
 * Build (macOS):
 *   clang++ -std=gnu++2b -Wall -Wextra -Werror -fsanitize=address,undefined \
 *       -I package/Common -I package/Audio/dsp \
 *       package/Audio/tests/audio_wcd_test.cpp package/Audio/dsp/DaguSwrWcd.cpp
 */
#include "DaguSwrWcd.h"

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

/* One route entry is ten bytes, no padding: the kernel driver copies it by value. */
static_assert(sizeof(DaguWcdAdcRoute) == 10, "DaguWcdAdcRoute size");

static void test_pack_cmd(void)
{
    SECTION("SWR_REG_VAL_PACK (reg | id<<16 | dev<<20 | data<<24)");

    CHECK(dagu_swrm_pack_cmd(0x00u, 0x00u, 0x00u, 0x0000u) == 0x00000000u);
    /* wcd938x-tx-slave dev 0x0d, command id 5, DIGITAL_CHIP_ID0 0x3401, data 0x12. */
    CHECK(dagu_swrm_pack_cmd(0x12u, 0x0Du, 0x05u, 0x3401u) == 0x12D53401u);
    /* Broadcast frame control: dev 0xF, id 0xF, SCP_FRAME_CTRL_BANK(1) 0x70, data 0x0F. */
    CHECK(dagu_swrm_pack_cmd(0x0Fu, 0x0Fu, 0x0Fu, 0x0070u) == 0x0FFF0070u);
    /* Every field saturated: 0xFF data | 0xF id | 0xFF dev | 0xFFFF reg == 0xFFFFFFFF. */
    CHECK(dagu_swrm_pack_cmd(0xFFu, 0xFFu, 0x0Fu, 0xFFFFu) == 0xFFFFFFFFu);

    /* Fields do not bleed into one another. */
    const UINT32 packed = dagu_swrm_pack_cmd(0xABu, 0x0Du, 0x0Eu, 0x1234u);
    CHECK((packed & 0xFFFFu) == 0x1234u);
    CHECK(((packed >> 16) & 0x0Fu) == 0x0Eu);
    CHECK(((packed >> 20) & 0x0Fu) == 0x0Du);
    CHECK(((packed >> 24) & 0xFFu) == 0xABu);
    CHECK(packed == ((0x1234u) | (0x0Eu << 16) | (0x0Du << 20) | (0xABu << 24)));

    /* The kernel's cmd-id cycling wraps through 0..14; every value must round-trip. */
    for (UINT32 id = 0u; id <= 15u; ++id) {
        for (UINT32 dev = 1u; dev <= 0x0Fu; dev += 7u) {
            const UINT32 value = dagu_swrm_pack_cmd((UINT8)id, (UINT8)dev, (UINT8)id, 0x0102u);
            CHECK((value & 0xFFFFu) == 0x0102u);
            CHECK(((value >> 16) & 0x0Fu) == (id & 0x0Fu));
            CHECK(((value >> 20) & 0x0Fu) == (dev & 0x0Fu));
            CHECK(((value >> 24) & 0xFFu) == id);
        }
    }
}

static void test_frame_ctrl(void)
{
    SECTION("SWRM_MCP_FRAME_CTRL_BANK (row<<3 | col | (ssp-1)<<16)");

    /* swrm_master_init(): 50 rows (code 1), 2 columns (code 0), ssp_period 48. */
    CHECK(dagu_swrm_frame_ctrl(1u, 0u, 48u) == 0x002F0008u);
    /* swrm_slvdev_datapath_control(): 50 rows, 16 columns (code 7), ssp_period 6. */
    CHECK(dagu_swrm_frame_ctrl(1u, 7u, 6u) == 0x0005000Fu);
    /* The broadcast switch value is the same row/col expression with no SSP field. */
    CHECK((dagu_swrm_frame_ctrl(1u, 7u, 6u) & 0xFFFFu) == 0x000Fu);
    CHECK((dagu_swrm_frame_ctrl(1u, 0u, 48u) & 0xFFFFu) == 0x0008u);
    /* ssp_period 1 means the field is zero. */
    CHECK(dagu_swrm_frame_ctrl(1u, 0u, 1u) == 0x00000008u);
    /* A zero period is guarded instead of wrapping to 0xFF. */
    CHECK(dagu_swrm_frame_ctrl(1u, 0u, 0u) == 0x00000008u);
    /* 64-row native shape: row code 3, column code 7, ssp 6. */
    CHECK(dagu_swrm_frame_ctrl(3u, 7u, 6u) == 0x0005001Fu);
    /* 8-bit SSP field saturation. */
    CHECK(dagu_swrm_frame_ctrl(3u, 7u, 255u) == 0x00FE001Fu);
    CHECK(dagu_swrm_frame_ctrl(0u, 0u, 2u) == 0x00010000u);
    /* Row is five bits, column three; the top bits of the arguments cannot leak upward. */
    CHECK(dagu_swrm_frame_ctrl(0xFFu, 0xFFu, 2u) == 0x000100FFu);
}

static void test_ssp_period(void)
{
    SECTION("swrm_get_ssp_period ((bus*2)/((row*col)*frame_sync))");

    CHECK(dagu_swrm_ssp_period(9600000u, 50u, 2u, 4000u) == 48u);
    CHECK(dagu_swrm_ssp_period(9600000u, 50u, 16u, 4000u) == 6u);
    CHECK(dagu_swrm_ssp_period(11289600u, 64u, 16u, 3675u) == 6u);
    CHECK(dagu_swrm_ssp_period(600000u, 50u, 2u, 4000u) == 3u);
    /* Any zero input falls back to 1, exactly like the vendor helper. */
    CHECK(dagu_swrm_ssp_period(0u, 50u, 2u, 4000u) == 1u);
    CHECK(dagu_swrm_ssp_period(9600000u, 0u, 2u, 4000u) == 1u);
    CHECK(dagu_swrm_ssp_period(9600000u, 50u, 0u, 4000u) == 1u);
    CHECK(dagu_swrm_ssp_period(9600000u, 50u, 2u, 0u) == 1u);

    /* The init and live shapes feed straight into the frame word the driver writes. */
    CHECK(dagu_swrm_frame_ctrl(1u, 0u, (UINT8)dagu_swrm_ssp_period(9600000u, 50u, 2u, 4000u)) ==
          0x002F0008u);
    CHECK(dagu_swrm_frame_ctrl(1u, 7u, (UINT8)dagu_swrm_ssp_period(9600000u, 50u, 16u, 4000u)) ==
          0x0005000Fu);
}

static void test_dp_port_ctrl_addr(void)
{
    SECTION("SWRM_DP_PORT_CTRL_BANK(n, m) = 0x1124 + 0x100*(n-1) + 0x40*m");

    CHECK(dagu_swrm_dp_port_ctrl_addr(1u, 0u) == 0x1124u);
    CHECK(dagu_swrm_dp_port_ctrl_addr(2u, 0u) == 0x1224u);
    CHECK(dagu_swrm_dp_port_ctrl_addr(3u, 0u) == 0x1324u);
    CHECK(dagu_swrm_dp_port_ctrl_addr(4u, 0u) == 0x1424u);
    CHECK(dagu_swrm_dp_port_ctrl_addr(5u, 0u) == 0x1524u);
    CHECK(dagu_swrm_dp_port_ctrl_addr(1u, 1u) == 0x1164u);
    CHECK(dagu_swrm_dp_port_ctrl_addr(5u, 1u) == 0x1564u);
    CHECK(dagu_swrm_dp_port_ctrl_addr(2u, 1u) == 0x1264u);

    /* ADC1/ADC2 land on DP2 and ADC3/ADC4 on DP3. */
    CHECK(dagu_swrm_dp_port_ctrl_addr(2u, 0u) == 0x1224u);
    CHECK(dagu_swrm_dp_port_ctrl_addr(3u, 1u) == 0x1364u);

    for (UINT32 port = 1u; port <= 8u; ++port) {
        CHECK(dagu_swrm_dp_port_ctrl_addr(port + 1u, 0u) - dagu_swrm_dp_port_ctrl_addr(port, 0u) ==
              0x100u);
        CHECK(dagu_swrm_dp_port_ctrl_addr(port, 1u) - dagu_swrm_dp_port_ctrl_addr(port, 0u) ==
              0x40u);
    }
}

static void test_update_bits(void)
{
    SECTION("dagu_swcd_update_bits (only masked bits move)");

    CHECK(dagu_swcd_update_bits(0xFFFFFFFFu, 0x0Fu, 0x03u) == 0xFFFFFFF3u);
    CHECK(dagu_swcd_update_bits(0x00000000u, 0xF0u, 0xA0u) == 0x000000A0u);
    CHECK(dagu_swcd_update_bits(0x5Au, 0x0Fu, 0xF0u) == 0x50u);   /* value outside mask ignored */
    CHECK(dagu_swcd_update_bits(0x5Au, 0xFFu, 0xF0u) == 0xF0u);
    CHECK(dagu_swcd_update_bits(0x12345678u, 0x000F0000u, 0x00000000u) == 0x12305678u);
    CHECK(dagu_swcd_update_bits(0x00000000u, 0xC0u, 0x40u) == 0x00000040u);
    CHECK(dagu_swcd_update_bits(0x000000C0u, 0xC0u, 0x00u) == 0x00000000u);
    CHECK(dagu_swcd_update_bits(0xFFFF0000u, 0x0000FFFFu, 0x0000ABCDu) == 0xFFFFABCDu);

    /* SLEEP_CTL EFUSE nibble: mask 0x0E, value (efuse & 7) << 1. */
    CHECK(dagu_swcd_update_bits(0xA5u, 0x0Eu, (UINT32)((3u & 7u) << 1)) == 0xA7u);
}

static void test_micbias_vout_code(void)
{
    SECTION("wcd938x_get_micb_vout_ctl_val ((mv - 1000) / 50)");

    CHECK(dagu_wcd938x_micbias_vout_code(1000u) == 0u);
    CHECK(dagu_wcd938x_micbias_vout_code(1800u) == 16u); /* 0x10 */
    CHECK(dagu_wcd938x_micbias_vout_code(2750u) == 35u); /* 0x23: dagu's cdc-micbias*-mv = 0xABE */
    CHECK(dagu_wcd938x_micbias_vout_code(2850u) == 37u); /* 0x25: the vendor maximum */

    /* Out of range clamps instead of returning the vendor's -EINVAL through a UINT8. */
    CHECK(dagu_wcd938x_micbias_vout_code(0u) == 0u);
    CHECK(dagu_wcd938x_micbias_vout_code(999u) == 0u);
    CHECK(dagu_wcd938x_micbias_vout_code(2851u) == 37u);
    CHECK(dagu_wcd938x_micbias_vout_code(0xFFFFFFFFu) == 37u);

    /* Integer truncation is the vendor's own formula: 25 mV rounds down a half step. */
    CHECK(dagu_wcd938x_micbias_vout_code(1024u) == 0u);
    CHECK(dagu_wcd938x_micbias_vout_code(1049u) == 0u);
    CHECK(dagu_wcd938x_micbias_vout_code(1050u) == 1u);
    CHECK(dagu_wcd938x_micbias_vout_code(1100u) == 2u);

    for (UINT32 mv = 1000u; mv <= 2850u; mv += 50u) {
        CHECK(dagu_wcd938x_micbias_vout_code(mv) == (UINT8)((mv - 1000u) / 50u));
    }
    /* The 6-bit field can never be overflowed. */
    for (UINT32 mv = 900u; mv <= 3000u; mv += 7u) {
        CHECK(dagu_wcd938x_micbias_vout_code(mv) <= 37u);
    }
}

static void test_adc_gain_code(void)
{
    SECTION("ADC volume is a 1.5 dB/code gain code (0..20 = 0..+30.0 dB)");

    CHECK(dagu_wcd938x_adc_gain_code(0u) == 0u);
    CHECK(dagu_wcd938x_adc_gain_code(1u) == 1u);
    CHECK(dagu_wcd938x_adc_gain_code(8u) == 8u);  /* idle/endfire code: 8 x 1.5 = +12.0 dB */
    CHECK(dagu_wcd938x_adc_gain_code(12u) == 12u); /* board default: 12 x 1.5 = +18.0 dB */
    CHECK(dagu_wcd938x_adc_gain_code(16u) == 16u);
    CHECK(dagu_wcd938x_adc_gain_code(20u) == 20u); /* dagu stock handset-mic/voice-rec-mic/top-mic */
    CHECK(dagu_wcd938x_adc_gain_code(21u) == 20u);
    CHECK(dagu_wcd938x_adc_gain_code(0xFFFFFFFFu) == 20u);

    /* Hardware step is 1.5 dB/code: code 8 = +12.0 dB, code 20 = +30.0 dB (mainline 0..3000 TLV). */
    CHECK(DAGU_WCD938X_ADC_GAIN_CODE_MAX == 20u);
    CHECK(DAGU_WCD938X_ADC_GAIN_MDB_PER_CODE == 1500);
    CHECK(dagu_wcd938x_adc_gain_mdb(0u) == 0);
    CHECK(dagu_wcd938x_adc_gain_mdb(8u) == 12000);
    CHECK(dagu_wcd938x_adc_gain_mdb(12u) == 18000);
    CHECK(dagu_wcd938x_adc_gain_mdb(16u) == 24000);
    CHECK(dagu_wcd938x_adc_gain_mdb(20u) == 30000);
    CHECK(dagu_wcd938x_adc_gain_mdb(21u) == 30000);
    CHECK(dagu_wcd938x_adc_gain_mdb(0xFFFFFFFFu) == 30000);

    for (UINT32 code = 0u; code <= 30u; ++code) {
        const UINT8 clamped = dagu_wcd938x_adc_gain_code(code);
        CHECK(clamped <= 20u);
        CHECK(clamped == ((code <= 20u) ? (UINT8)code : (UINT8)20u));
        CHECK(dagu_wcd938x_adc_gain_mdb(code) == (INT32)clamped * 1500);
    }
}

static void test_chip_id(void)
{
    SECTION("WCD938x family check (DIGITAL_CHIP_ID2 == 0x0d)");

    static const UINT8 kDagu[4] = {0x00u, 0x00u, 0x0Du, 0x01u};
    static const UINT8 k9385[4] = {0x00u, 0x00u, 0x0Du, 0x01u};
    static const UINT8 kBadId2[4] = {0x00u, 0x00u, 0x0Cu, 0x01u};
    static const UINT8 kZero[4] = {0x00u, 0x00u, 0x00u, 0x00u};
    static const UINT8 kLoud[4] = {0xFFu, 0xAAu, 0x0Du, 0x5Au};

    CHECK(dagu_wcd938x_chip_id_valid(kDagu) == (BOOL)true);
    CHECK(dagu_wcd938x_chip_id_valid(k9385) == (BOOL)true);
    CHECK(dagu_wcd938x_chip_id_valid(kLoud) == (BOOL)true); /* only id[2] is the family byte */
    CHECK(dagu_wcd938x_chip_id_valid(kBadId2) == (BOOL)false);
    CHECK(dagu_wcd938x_chip_id_valid(kZero) == (BOOL)false);

    for (UINT32 id2 = 0u; id2 <= 0xFFu; ++id2) {
        const UINT8 id[4] = {0x12u, 0x34u, (UINT8)id2, 0x56u};
        CHECK(dagu_wcd938x_chip_id_valid(id) == (BOOL)(id2 == 0x0Du));
    }
}

static void test_adc_ch_id(void)
{
    SECTION("TX SWR channel id for ADC1..ADC4");

    CHECK(dagu_wcd938x_adc_ch_id(0u) == 0u);
    CHECK(dagu_wcd938x_adc_ch_id(1u) == 1u);
    CHECK(dagu_wcd938x_adc_ch_id(2u) == 2u);
    CHECK(dagu_wcd938x_adc_ch_id(3u) == 3u);
    CHECK(dagu_wcd938x_adc_ch_id(4u) == 0xFFu);
    CHECK(dagu_wcd938x_adc_ch_id(0xFFFFFFFFu) == 0xFFu);

    for (UINT32 idx = 0u; idx < 4u; ++idx) {
        CHECK(dagu_wcd938x_adc_ch_id(idx) == idx);
    }
}

static void test_swr_tx_clk_rate(void)
{
    SECTION("WCD938X_DIGITAL_SWR_TX_CLK_RATE banked nibble");

    CHECK(dagu_wcd938x_swr_tx_clk_rate(0u, 9600000u) == 0x00u);
    CHECK(dagu_wcd938x_swr_tx_clk_rate(0u, 4800000u) == 0x01u);
    CHECK(dagu_wcd938x_swr_tx_clk_rate(0u, 2400000u) == 0x03u);
    CHECK(dagu_wcd938x_swr_tx_clk_rate(0u, 1200000u) == 0x05u);
    CHECK(dagu_wcd938x_swr_tx_clk_rate(0u, 600000u) == 0x06u);
    CHECK(dagu_wcd938x_swr_tx_clk_rate(0u, 0u) == 0x00u);
    CHECK(dagu_wcd938x_swr_tx_clk_rate(0u, 12345u) == 0x00u);

    CHECK(dagu_wcd938x_swr_tx_clk_rate(1u, 9600000u) == 0x00u);
    CHECK(dagu_wcd938x_swr_tx_clk_rate(1u, 4800000u) == 0x10u);
    CHECK(dagu_wcd938x_swr_tx_clk_rate(1u, 2400000u) == 0x30u);
    CHECK(dagu_wcd938x_swr_tx_clk_rate(1u, 1200000u) == 0x50u);
    CHECK(dagu_wcd938x_swr_tx_clk_rate(1u, 600000u) == 0x60u);

    /* Bank 1 is exactly bank 0 shifted one nibble; no bit ever crosses 7:0 / 7:4. */
    for (UINT32 rate = 0u; rate <= 12000000u; rate += 600000u) {
        const UINT8 low = dagu_wcd938x_swr_tx_clk_rate(0u, rate);
        const UINT8 high = dagu_wcd938x_swr_tx_clk_rate(1u, rate);
        CHECK((low & 0xF0u) == 0u);
        CHECK((high & 0x0Fu) == 0u);
        CHECK(high == (UINT8)(low << 4));
    }
    /* NORMAL mode drives both banks at 9.6 MHz, the byte the driver writes. */
    CHECK((dagu_wcd938x_swr_tx_clk_rate(0u, 9600000u) |
           dagu_wcd938x_swr_tx_clk_rate(1u, 9600000u)) == 0x00u);
}

static void test_tx_ch_ctrl(void)
{
    SECTION("wcd938x_tx_channel_config register and bit");

    CHECK(dagu_wcd938x_tx_ch_ctrl_reg(0u) == 0x300Fu); /* ANA_TX_CH2 */
    CHECK(dagu_wcd938x_tx_ch_ctrl_reg(1u) == 0x300Fu);
    CHECK(dagu_wcd938x_tx_ch_ctrl_reg(2u) == 0x3011u); /* ANA_TX_CH4 */
    CHECK(dagu_wcd938x_tx_ch_ctrl_reg(3u) == 0x3011u);
    CHECK(dagu_wcd938x_tx_ch_ctrl_reg(4u) == 0u);

    CHECK(dagu_wcd938x_tx_ch_ctrl_mask(0u) == 0x40u);
    CHECK(dagu_wcd938x_tx_ch_ctrl_mask(1u) == 0x20u);
    CHECK(dagu_wcd938x_tx_ch_ctrl_mask(2u) == 0x40u);
    CHECK(dagu_wcd938x_tx_ch_ctrl_mask(3u) == 0x20u);
    CHECK(dagu_wcd938x_tx_ch_ctrl_mask(4u) == 0u);

    /* The four enable bits are distinct inside the two registers. */
    CHECK((dagu_wcd938x_tx_ch_ctrl_mask(0u) | dagu_wcd938x_tx_ch_ctrl_mask(1u)) == 0x60u);
    CHECK((dagu_wcd938x_tx_ch_ctrl_mask(2u) | dagu_wcd938x_tx_ch_ctrl_mask(3u)) == 0x60u);
}

static void test_amic_mux(void)
{
    SECTION("TX_NEW_AMIC_MUX_CFG (INP3 for ADC2, INP4/INP5 for ADC3/ADC4, HDR off)");

    /* Bits 7..3 are owned; the low three bits are preserved. */
    CHECK(dagu_wcd938x_amic_mux_update(0xFFu, 0u) == 0x07u);
    CHECK(dagu_wcd938x_amic_mux_update(0xFFu, 1u) == 0x87u);
    CHECK(dagu_wcd938x_amic_mux_update(0xFFu, 2u) == 0x07u);
    CHECK(dagu_wcd938x_amic_mux_update(0xFFu, 3u) == 0x07u);
    CHECK(dagu_wcd938x_amic_mux_update(0xABCDu, 0u) == 0xAB05u);
    CHECK(dagu_wcd938x_amic_mux_update(0xABCDu, 1u) == 0xAB85u);
    CHECK(dagu_wcd938x_amic_mux_update(0u, 0u) == 0u);
    CHECK(dagu_wcd938x_amic_mux_update(0u, 1u) == 0x80u);

    /* Invalid indexes leave the register alone. */
    CHECK(dagu_wcd938x_amic_mux_update(0x5Au, 4u) == 0x5Au);
    CHECK(dagu_wcd938x_amic_mux_update(0x5Au, 0xFFFFFFFFu) == 0x5Au);

    /* Selecting ADC2 and then ADC3/ADC4 really moves the mux off INP2/INP6/INP7. */
    CHECK((dagu_wcd938x_amic_mux_update(0u, 1u) & 0x80u) == 0x80u);
    CHECK((dagu_wcd938x_amic_mux_update(0u, 2u) & 0x40u) == 0u);
    CHECK((dagu_wcd938x_amic_mux_update(0u, 3u) & 0x20u) == 0u);
    CHECK((dagu_wcd938x_amic_mux_update(0u, 1u) & 0x30u) == 0u); /* HDR12/HDR34 off */
}

static void test_amic_mux_mask(void)
{
    SECTION("TX_NEW_AMIC_MUX_CFG for a concurrent ADC set (ADC2 INP3 bit, stale bits cleared)");

    CHECK(dagu_wcd938x_amic_mux_update_mask(0xFFu, 0x1u) == 0x07u);
    CHECK(dagu_wcd938x_amic_mux_update_mask(0xFFu, 0x2u) == 0x87u); /* ADC2 -> INP3 */
    CHECK(dagu_wcd938x_amic_mux_update_mask(0xFFu, 0x9u) == 0x07u); /* ADC1 + ADC4: INP1/INP5 */
    CHECK(dagu_wcd938x_amic_mux_update_mask(0x80u, 0x9u) == 0x00u); /* clears a stale ADC2 bit */
    CHECK(dagu_wcd938x_amic_mux_update_mask(0u, 0x1u | 0x2u | 0x4u | 0x8u) == 0x80u);
    CHECK(dagu_wcd938x_amic_mux_update_mask(0xABCDu, 0x9u) == 0xAB05u);
    CHECK(dagu_wcd938x_amic_mux_update_mask(0x5Au, 0u) == 0x02u); /* mask 0 still clears 0xF8 */

    /* The single-index helper is exactly the one-bit case. */
    for (UINT32 adc = 0u; adc < 4u; ++adc) {
        CHECK(dagu_wcd938x_amic_mux_update_mask(0xFFFFu, 1u << adc) ==
              dagu_wcd938x_amic_mux_update(0xFFFFu, adc));
    }
}

static void test_adc_plan_and_dp_sequence(void)
{
    SECTION("dual-mic ADC plan + SWR DP register sequence (WCD ADC1 + ADC4)");

    DaguWcdAdcPlan plan = {};
    CHECK(dagu_wcd938x_adc_plan(0x9u, &plan) == (BOOL)true);
    CHECK(plan.adc_mask == 0x9u);
    /* Slave ports: ADC1 on port 0 mask 0x1, ADC4 on port 1 mask 0x2 (never merged). */
    CHECK(plan.slave_count == 2u);
    CHECK(plan.slave[0].slave_port == 0u && plan.slave[0].ch_mask == 0x01u);
    CHECK(plan.slave[0].sinterval == 1u && plan.slave[0].offset1 == 1u);
    CHECK(plan.slave[0].offset2 == 0u && plan.slave[0].lane_ctrl == 0u);
    CHECK(plan.slave[1].slave_port == 1u && plan.slave[1].ch_mask == 0x02u);
    CHECK(plan.slave[1].sinterval == 1u && plan.slave[1].offset1 == 0u);
    CHECK(plan.slave[1].offset2 == 0u && plan.slave[1].lane_ctrl == 1u);
    /* Master ports: DP2 (ADC1/2, mask 0x1) and DP3 (ADC3/4, mask 0x2). */
    CHECK(plan.master_count == 2u);
    CHECK(plan.master[0].master_port == 2u && plan.master[0].ch_mask == 0x01u);
    CHECK(plan.master[0].sinterval == 1u && plan.master[0].offset1 == 1u &&
          plan.master[0].offset2 == 0u && plan.master[0].lane_ctrl == 0u);
    CHECK(plan.master[1].master_port == 3u && plan.master[1].ch_mask == 0x02u);
    CHECK(plan.master[1].sinterval == 1u && plan.master[1].offset1 == 0u &&
          plan.master[1].offset2 == 0u && plan.master[1].lane_ctrl == 1u);
    /* MICBIAS1 (AMIC1) + MICBIAS3 (AMIC5) = bits 0 and 2. */
    CHECK(plan.micbias_mask == 0x05u);

    /* Two ADCs sharing a port OR their channel masks instead of overwriting. */
    CHECK(dagu_wcd938x_adc_plan(0x3u, &plan) == (BOOL)true); /* ADC1 + ADC2 */
    CHECK(plan.slave_count == 1u && plan.slave[0].slave_port == 0u &&
          plan.slave[0].ch_mask == 0x03u);
    CHECK(plan.master_count == 1u && plan.master[0].master_port == 2u &&
          plan.master[0].ch_mask == 0x03u);
    CHECK(plan.micbias_mask == 0x09u); /* MICBIAS1 + MICBIAS4 */
    CHECK(dagu_wcd938x_adc_plan(0xCu, &plan) == (BOOL)true); /* ADC3 + ADC4 */
    CHECK(plan.slave_count == 1u && plan.slave[0].slave_port == 1u &&
          plan.slave[0].ch_mask == 0x03u);
    CHECK(plan.master_count == 1u && plan.master[0].master_port == 3u &&
          plan.master[0].ch_mask == 0x03u);
    CHECK(plan.micbias_mask == 0x0Cu); /* MICBIAS3 + MICBIAS4 */

    /* Invalid masks leave *out untouched. */
    DaguWcdAdcPlan sentinel = {};
    sentinel.adc_mask = 0xAAu;
    CHECK(dagu_wcd938x_adc_plan(0u, &sentinel) == (BOOL)false);
    CHECK(dagu_wcd938x_adc_plan(0x10u, &sentinel) == (BOOL)false);
    CHECK(dagu_wcd938x_adc_plan(0xFFFFFFFFu, &sentinel) == (BOOL)false);
    CHECK(dagu_wcd938x_adc_plan(0x9u, nullptr) == (BOOL)false);
    CHECK(sentinel.adc_mask == 0xAAu);

    /* Master DP_PORT_CTRL word layout: EN_CHAN<<24 | OFFSET2<<16 | OFFSET1<<8 | SINTERVAL. */
    CHECK(dagu_wcd938x_master_dp_ctrl(0x1u, 1u, 1u, 0u) == 0x01000101u);
    CHECK(dagu_wcd938x_master_dp_ctrl(0x2u, 1u, 0u, 0u) == 0x02000001u);
    CHECK(dagu_wcd938x_master_dp_ctrl(0x3u, 1u, 1u, 0u) == 0x03000101u);

    /* The complete 16-write sequence for the dual-mic pair on bank 0. */
    DaguWcdDpWrite writes[32];
    UINT32 count = dagu_wcd938x_build_dp_writes(0x9u, 0u, writes, 32u);
    CHECK(count == 16u);
    /* Slave port 0: CHANNEL_ENABLE / SAMPLE_CONTROL_1 / OFFSET1 / OFFSET2 / LANE. */
    CHECK(!writes[0].is_master && writes[0].addr == 0x0120u && writes[0].value == 0x01u);
    CHECK(!writes[1].is_master && writes[1].addr == 0x0122u && writes[1].value == 1u);
    CHECK(!writes[2].is_master && writes[2].addr == 0x0124u && writes[2].value == 1u);
    CHECK(!writes[3].is_master && writes[3].addr == 0x0125u && writes[3].value == 0u);
    CHECK(!writes[4].is_master && writes[4].addr == 0x0128u && writes[4].value == 0u);
    /* Slave port 1: the AMIC5/ADC4 channel, mask 0x02, lane 1. */
    CHECK(!writes[5].is_master && writes[5].addr == 0x0220u && writes[5].value == 0x02u);
    CHECK(!writes[6].is_master && writes[6].addr == 0x0222u && writes[6].value == 1u);
    CHECK(!writes[7].is_master && writes[7].addr == 0x0224u && writes[7].value == 0u);
    CHECK(!writes[8].is_master && writes[8].addr == 0x0225u && writes[8].value == 0u);
    CHECK(!writes[9].is_master && writes[9].addr == 0x0228u && writes[9].value == 1u);
    /* Master DP2 (AMIC1/ADC1): 0x1224, 0x1228, 0x1234. */
    CHECK(writes[10].is_master && writes[10].addr == 0x1224u && writes[10].value == 0x01000101u);
    CHECK(writes[11].is_master && writes[11].addr == 0x1228u && writes[11].value == 0u);
    CHECK(writes[12].is_master && writes[12].addr == 0x1234u && writes[12].value == 0xF0u);
    /* Master DP3 (AMIC5/ADC4): 0x1324, 0x1328, 0x1334. */
    CHECK(writes[13].is_master && writes[13].addr == 0x1324u && writes[13].value == 0x02000001u);
    CHECK(writes[14].is_master && writes[14].addr == 0x1328u && writes[14].value == 1u);
    CHECK(writes[15].is_master && writes[15].addr == 0x1334u && writes[15].value == 0xF0u);

    /* Every write targets a distinct register: no channel can clobber the other. */
    for (UINT32 i = 0u; i < count; ++i) {
        for (UINT32 j = i + 1u; j < count; ++j) {
            CHECK(!(writes[i].is_master == writes[j].is_master &&
                    writes[i].addr == writes[j].addr));
        }
    }

    /* Bank 1 is the mirror: slave +0x10, master +0x40, same values. */
    count = dagu_wcd938x_build_dp_writes(0x9u, 1u, writes, 32u);
    CHECK(count == 16u);
    CHECK(writes[0].addr == 0x0130u && writes[0].value == 0x01u);
    CHECK(writes[5].addr == 0x0230u && writes[5].value == 0x02u);
    CHECK(writes[10].addr == 0x1264u && writes[10].value == 0x01000101u);
    CHECK(writes[13].addr == 0x1364u && writes[13].value == 0x02000001u);

    /* Single-ADC debug still generates one 8-write path for either corner. */
    count = dagu_wcd938x_build_dp_writes(0x1u, 0u, writes, 32u);
    CHECK(count == 8u);
    CHECK(writes[0].addr == 0x0120u && writes[0].value == 0x01u);
    CHECK(writes[5].addr == 0x1224u && writes[5].value == 0x01000101u);
    count = dagu_wcd938x_build_dp_writes(0x8u, 0u, writes, 32u);
    CHECK(count == 8u);
    CHECK(writes[0].addr == 0x0220u && writes[0].value == 0x02u);
    CHECK(writes[5].addr == 0x1324u && writes[5].value == 0x02000001u);

    /* Capacity / argument guards leave out untouched and report 0. */
    DaguWcdDpWrite guard[32];
    guard[0].addr = 0xDEADu;
    CHECK(dagu_wcd938x_build_dp_writes(0x9u, 0u, guard, 15u) == 0u);
    CHECK(guard[0].addr == 0xDEADu);
    CHECK(dagu_wcd938x_build_dp_writes(0x9u, 0u, nullptr, 32u) == 0u);
    CHECK(dagu_wcd938x_build_dp_writes(0x9u, 0u, guard, 0u) == 0u);
    CHECK(dagu_wcd938x_build_dp_writes(0x10u, 0u, guard, 32u) == 0u);
    CHECK(dagu_wcd938x_build_dp_writes(0u, 0u, guard, 32u) == 0u);
}

static void test_adc_route(void)
{
    SECTION("dagu ADC route table (fdt.dts:34841/34974 + kona tx_frame_params_default)");

    DaguWcdAdcRoute route = {};
    CHECK(dagu_wcd938x_adc_route(0u, &route) == (BOOL)true);
    CHECK(route.slave_port == 0u);
    CHECK(route.ch_mask == 0x01u);
    CHECK(route.master_port == 2u);
    CHECK(route.micbias == 1u);
    CHECK(route.sinterval == 1u);
    CHECK(route.offset1 == 1u);
    CHECK(route.offset2 == 0u);
    CHECK(route.lane_ctrl == 0u);
    CHECK(route.mux_bit == 0xFFu); /* ADC1 is hard-wired to AMIC1 */

    CHECK(dagu_wcd938x_adc_route(1u, &route) == (BOOL)true);
    CHECK(route.slave_port == 0u);
    CHECK(route.ch_mask == 0x02u);
    CHECK(route.master_port == 2u);
    CHECK(route.micbias == 4u); /* stock DT: AMIC3/AMIC4 -> MICBIAS4 (was wrongly 2) */
    CHECK(route.sinterval == 1u);
    CHECK(route.offset1 == 1u);
    CHECK(route.lane_ctrl == 0u);
    CHECK(route.mux_bit == 7u);
    CHECK(route.mux_val == 1u);

    CHECK(dagu_wcd938x_adc_route(2u, &route) == (BOOL)true);
    CHECK(route.slave_port == 1u);
    CHECK(route.ch_mask == 0x01u);
    CHECK(route.master_port == 3u);
    CHECK(route.micbias == 4u);
    CHECK(route.sinterval == 1u);
    CHECK(route.offset1 == 0u);
    CHECK(route.lane_ctrl == 1u);
    CHECK(route.mux_bit == 6u);
    CHECK(route.mux_val == 0u);

    CHECK(dagu_wcd938x_adc_route(3u, &route) == (BOOL)true);
    CHECK(route.slave_port == 1u);
    CHECK(route.ch_mask == 0x02u);
    CHECK(route.master_port == 3u);
    CHECK(route.micbias == 3u);
    CHECK(route.sinterval == 1u);
    CHECK(route.offset1 == 0u);
    CHECK(route.lane_ctrl == 1u);
    CHECK(route.mux_bit == 5u);
    CHECK(route.mux_val == 0u);

    /* Bad inputs are rejected without touching the output. */
    DaguWcdAdcRoute sentinel = {};
    sentinel.slave_port = 0xAAu;
    CHECK(dagu_wcd938x_adc_route(4u, &sentinel) == (BOOL)false);
    CHECK(sentinel.slave_port == 0xAAu);
    CHECK(dagu_wcd938x_adc_route(0xFFFFFFFFu, &sentinel) == (BOOL)false);
    CHECK(dagu_wcd938x_adc_route(0u, nullptr) == (BOOL)false);

    /* All four routes are distinct in the fields that drive hardware. */
    DaguWcdAdcRoute a = {};
    DaguWcdAdcRoute b = {};
    (VOID)dagu_wcd938x_adc_route(0u, &a);
    (VOID)dagu_wcd938x_adc_route(1u, &b);
    CHECK(a.ch_mask != b.ch_mask);
    CHECK(a.micbias != b.micbias);
    (VOID)dagu_wcd938x_adc_route(2u, &a);
    (VOID)dagu_wcd938x_adc_route(3u, &b);
    CHECK(a.ch_mask != b.ch_mask);
    CHECK(a.micbias != b.micbias);
    CHECK(a.slave_port == b.slave_port);
    CHECK(a.master_port == b.master_port);
}

/* The v18c regression: the live-port frame word. swrm_get_clk_div(9.6 MHz, 9.6 MHz) is 1, which
 * the vendor maps to 0 through `case 1: default:` (swr-mstr-ctrl.c:131-137), so the divider field
 * in bits 10:8 stays clear. A 1 there yields 0x0005010F and parks the TX data path. */
static void test_frame_ctrl_live(void)
{
    SECTION("live SWRM_MCP_FRAME_CTRL_BANK word (clk-div 0 for 9.6 MHz == 9.6 MHz)");

    /* The exact word the driver writes on a live 50 x 16 port: 0x0005000F. */
    CHECK(dagu_swrm_frame_ctrl_active() == 0x0005000Fu);
    CHECK(dagu_swrm_frame_ctrl_live(1u, 7u, 6u, DAGU_SWRM_FRAME_CLK_DIV_1TO1) == 0x0005000Fu);

    /* The whole division is pinned, not just the divider: row 1, col 7, ssp_period 6. */
    const UINT32 live = dagu_swrm_frame_ctrl_active();
    CHECK(((live >> DAGU_SWRM_FRAME_ROW_SHIFT) & 0x1Fu) == 0x01u);
    CHECK(((live >> DAGU_SWRM_FRAME_COL_SHIFT) & 0x07u) == 0x07u);
    CHECK(((live >> DAGU_SWRM_FRAME_SSP_PERIOD_SHIFT) & 0xFFu) == 5u); /* ssp_period 6 - 1 */
    CHECK(((live >> DAGU_SWRM_FRAME_CLK_DIV_SHIFT) & 0x07u) == 0x00u);

    /* 0x0005010F is precisely the v18b value: divider field 1. It must not come out of the
     * default path, and the helper must be able to reproduce it for the A/B comparison. */
    CHECK(dagu_swrm_frame_ctrl_live(1u, 7u, 6u, 1u) == 0x0005010Fu);
    CHECK(dagu_swrm_frame_ctrl_active() != dagu_swrm_frame_ctrl_live(1u, 7u, 6u, 1u));
    CHECK((dagu_swrm_frame_ctrl_active() & 0x700u) == 0u);

    /* swrm_get_clk_div() table: 32->5, 16->4, 8->3, 4->2, 2->1, 1->0, everything else -> 0. */
    CHECK(dagu_swrm_frame_ctrl_live(1u, 7u, 6u, 0u) == 0x0005000Fu);
    CHECK(dagu_swrm_frame_ctrl_live(1u, 7u, 6u, 5u) == 0x0005050Fu);
    CHECK(dagu_swrm_frame_ctrl_live(1u, 7u, 6u, 0xFFu) == 0x0005070Fu); /* 3-bit field saturates */

    /* The init shape keeps its divider too, so it stays 0x002F0008. */
    CHECK(dagu_swrm_frame_ctrl_live(1u, 0u, 48u, DAGU_SWRM_FRAME_CLK_DIV_1TO1) == 0x002F0008u);

    /* The constant the driver initialises kMasterFrameClkDiv from is 0. */
    CHECK(DAGU_SWRM_FRAME_CLK_DIV_1TO1 == 0x00u);

    /* dagu_swrm_frame_ctrl_active() agrees with the explicit derivation for every bank the
     * driver programs (live shape only; the divider never varies with the bank). */
    const UINT32 period =
        dagu_swrm_ssp_period(DAGU_SWR_MCLK_HZ, DAGU_SWR_ROW_50, DAGU_SWR_COL_16,
                             DAGU_SWR_FRAME_SYNC_HZ);
    CHECK(period == 6u);
    for (UINT32 row = 1u; row <= 1u; ++row) {
        CHECK(dagu_swrm_frame_ctrl_live((UINT8)row, DAGU_SWRS_MAX_COL_CODE, (UINT8)period,
                                        DAGU_SWRM_FRAME_CLK_DIV_1TO1) == 0x0005000Fu);
    }
}

static void test_constants(void)
{
    SECTION("register constants transcribed from swrm_registers.h / wcd938x-registers.h");

    /* SWRM core */
    CHECK(DAGU_SWRM_COMP_HW_VERSION == 0x0000u);
    CHECK(DAGU_SWRM_COMP_CFG_ADDR == 0x0004u);
    CHECK(DAGU_SWRM_COMP_SW_RESET == 0x0008u);
    CHECK(DAGU_SWRM_INTERRUPT_STATUS == 0x0200u);
    CHECK(DAGU_SWRM_INTERRUPT_MASK == 0x0204u);
    CHECK(DAGU_SWRM_INTERRUPT_CLEAR == 0x0208u);
    CHECK(DAGU_SWRM_CMD_FIFO_WR_CMD == 0x0300u);
    CHECK(DAGU_SWRM_CMD_FIFO_RD_CMD == 0x0304u);
    CHECK(DAGU_SWRM_CMD_FIFO_RD_FIFO == 0x0318u);
    CHECK(DAGU_SWRM_ENUMERATOR_CFG == 0x0500u);
    CHECK(DAGU_SWRM_ENUMERATOR_SLAVE_DEV_ID_1(1u) == 0x0538u);
    CHECK(DAGU_SWRM_ENUMERATOR_SLAVE_DEV_ID_2(1u) == 0x053Cu);
    CHECK(DAGU_SWRM_ENUMERATOR_SLAVE_DEV_ID_1(11u) == 0x0588u);
    CHECK(DAGU_SWRM_MCP_FRAME_CTRL_BANK(0u) == 0x101Cu);
    CHECK(DAGU_SWRM_MCP_FRAME_CTRL_BANK(1u) == 0x105Cu);
    CHECK(DAGU_SWRM_MCP_BUS_CTRL == 0x1044u);
    CHECK(DAGU_SWRM_MCP_CFG == 0x1048u);
    CHECK(DAGU_SWRM_MCP_STATUS == 0x104Cu);
    CHECK(DAGU_SWRM_MCP_SLV_STATUS == 0x1090u);

    /* The macros and the pure helpers agree for every ADC route port/bank pair. */
    CHECK(DAGU_SWRM_DP_PORT_CTRL_BANK(2u, 0u) == dagu_swrm_dp_port_ctrl_addr(2u, 0u));
    CHECK(DAGU_SWRM_DP_PORT_CTRL_BANK(3u, 1u) == dagu_swrm_dp_port_ctrl_addr(3u, 1u));
    CHECK(DAGU_SWRM_DP_PORT_CTRL_BANK(5u, 1u) == 0x1564u);
    CHECK(DAGU_SWRM_DP_PORT_CTRL_2_BANK(2u, 0u) == 0x1228u);
    CHECK(DAGU_SWRM_DP_PORT_HCTRL_BANK(3u, 1u) == 0x1374u);

    /* SWRS slave data port block */
    CHECK(DAGU_SWRS_DP_CHANNEL_ENABLE_BANK(0u, 0u) == 0x0120u);
    CHECK(DAGU_SWRS_DP_CHANNEL_ENABLE_BANK(0u, 1u) == 0x0130u);
    CHECK(DAGU_SWRS_DP_CHANNEL_ENABLE_BANK(1u, 0u) == 0x0220u);
    CHECK(DAGU_SWRS_DP_CHANNEL_ENABLE_BANK(1u, 1u) == 0x0230u);
    CHECK(DAGU_SWRS_DP_SAMPLE_CONTROL_1_BANK(0u, 0u) == 0x0122u);
    CHECK(DAGU_SWRS_DP_OFFSET_CONTROL_1_BANK(0u, 0u) == 0x0124u);
    CHECK(DAGU_SWRS_DP_OFFSET_CONTROL_2_BANK(0u, 0u) == 0x0125u);
    CHECK(DAGU_SWRS_DP_HCONTROL_BANK(0u, 0u) == 0x0126u);
    CHECK(DAGU_SWRS_DP_BLOCK_CONTROL_3_BANK(0u, 0u) == 0x0127u);
    CHECK(DAGU_SWRS_DP_LANE_CONTROL_BANK(0u, 0u) == 0x0128u);
    CHECK(DAGU_SWRS_SCP_FRAME_CTRL_BANK(0u) == 0x0060u);
    CHECK(DAGU_SWRS_SCP_FRAME_CTRL_BANK(1u) == 0x0070u);
    CHECK(DAGU_SWRS_SCP_HOST_CLK_DIV2_CTL_BANK(1u) == 0x00F0u);
    CHECK(DAGU_SWRS_SCP_CONTROL == 0x0044u);

    /* Diagnostic addresses `audio.wcd` prints to prove the frame state on hardware: the two
     * MCP_FRAME_CTRL_BANK words and DP2/DP3 on both banks. */
    CHECK(DAGU_SWRM_MCP_FRAME_CTRL_BANK(0u) == 0x101Cu);
    CHECK(DAGU_SWRM_MCP_FRAME_CTRL_BANK(1u) == 0x105Cu);
    CHECK(DAGU_SWRM_DP_PORT_CTRL_BANK(2u, 0u) == 0x1224u);
    CHECK(DAGU_SWRM_DP_PORT_CTRL_BANK(2u, 1u) == 0x1264u);
    CHECK(DAGU_SWRM_DP_PORT_CTRL_BANK(3u, 0u) == 0x1324u);
    CHECK(DAGU_SWRM_DP_PORT_CTRL_BANK(3u, 1u) == 0x1364u);

    /* The dual-bank mirror writes the same five slave DP registers in both banks, one 0x10
     * apart, and the three master DP registers likewise (swr-mstr-ctrl.c:1548-1551). */
    for (UINT32 port = 0u; port < 2u; ++port) {
        CHECK(DAGU_SWRS_DP_CHANNEL_ENABLE_BANK(port, 1u) -
                  DAGU_SWRS_DP_CHANNEL_ENABLE_BANK(port, 0u) == 0x10u);
        CHECK(DAGU_SWRS_DP_SAMPLE_CONTROL_1_BANK(port, 1u) -
                  DAGU_SWRS_DP_SAMPLE_CONTROL_1_BANK(port, 0u) == 0x10u);
        CHECK(DAGU_SWRS_DP_OFFSET_CONTROL_1_BANK(port, 1u) -
                  DAGU_SWRS_DP_OFFSET_CONTROL_1_BANK(port, 0u) == 0x10u);
        CHECK(DAGU_SWRS_DP_OFFSET_CONTROL_2_BANK(port, 1u) -
                  DAGU_SWRS_DP_OFFSET_CONTROL_2_BANK(port, 0u) == 0x10u);
        CHECK(DAGU_SWRS_DP_LANE_CONTROL_BANK(port, 1u) -
                  DAGU_SWRS_DP_LANE_CONTROL_BANK(port, 0u) == 0x10u);
    }
    for (UINT32 port = 2u; port <= 3u; ++port) {
        CHECK(DAGU_SWRM_DP_PORT_CTRL_BANK(port, 1u) -
                  DAGU_SWRM_DP_PORT_CTRL_BANK(port, 0u) == 0x40u);
        CHECK(DAGU_SWRM_DP_PORT_CTRL_2_BANK(port, 1u) -
                  DAGU_SWRM_DP_PORT_CTRL_2_BANK(port, 0u) == 0x40u);
        CHECK(DAGU_SWRM_DP_PORT_HCTRL_BANK(port, 1u) -
                  DAGU_SWRM_DP_PORT_HCTRL_BANK(port, 0u) == 0x40u);
    }

    /* WCD938x analog block */
    CHECK(DAGU_WCD938X_ANA_BIAS == 0x3001u);
    CHECK(DAGU_WCD938X_ANA_TX_CH1 == 0x300Eu);
    CHECK(DAGU_WCD938X_ANA_TX_CH2 == 0x300Fu);
    CHECK(DAGU_WCD938X_ANA_TX_CH3 == 0x3010u);
    CHECK(DAGU_WCD938X_ANA_TX_CH4 == 0x3011u);
    CHECK(DAGU_WCD938X_ANA_MICB1 == 0x3022u);
    CHECK(DAGU_WCD938X_ANA_MICB2 == 0x3023u);
    CHECK(DAGU_WCD938X_ANA_MICB3 == 0x3025u);
    CHECK(DAGU_WCD938X_ANA_MICB4 == 0x3026u);
    CHECK(DAGU_WCD938X_BIAS_VBG_FINE_ADJ == 0x3029u);
    CHECK(DAGU_WCD938X_SLEEP_CTL == 0x3103u);
    CHECK(DAGU_WCD938X_TX_NEW_AMIC_MUX_CFG == 0x3127u);
    CHECK(DAGU_WCD938X_LDORXTX_CONFIG == 0x312Au);
    CHECK(DAGU_WCD938X_TXFE_ICTRL_STG2MAIN_ULP == 0x31DFu);
    CHECK(DAGU_WCD938X_TXFE_ICTRL_STG2CASC_ULP == 0x31E1u);

    /* WCD938x digital block: full 16-bit addresses, not 0x3000-relative. */
    CHECK(DAGU_WCD938X_DIGITAL_CHIP_ID0 == 0x3401u);
    CHECK(DAGU_WCD938X_DIGITAL_CHIP_ID1 == 0x3402u);
    CHECK(DAGU_WCD938X_DIGITAL_CHIP_ID2 == 0x3403u);
    CHECK(DAGU_WCD938X_DIGITAL_CHIP_ID3 == 0x3404u);
    CHECK(DAGU_WCD938X_DIGITAL_SWR_TX_CLK_RATE == 0x3405u);
    CHECK(DAGU_WCD938X_DIGITAL_CDC_ANA_CLK_CTL == 0x3408u);
    CHECK(DAGU_WCD938X_DIGITAL_CDC_DIG_CLK_CTL == 0x3409u);
    CHECK(DAGU_WCD938X_DIGITAL_CDC_TX_ANA_MODE_0_1 == 0x3410u);
    CHECK(DAGU_WCD938X_DIGITAL_CDC_TX_ANA_MODE_2_3 == 0x3411u);
    CHECK(DAGU_WCD938X_DIGITAL_CDC_ANA_TX_CLK_CTL == 0x3417u);
    CHECK(DAGU_WCD938X_DIGITAL_CDC_REQ_CTL == 0x3457u);
    CHECK(DAGU_WCD938X_DIGITAL_CDC_DMIC_CTL == 0x345Bu);
    CHECK(DAGU_WCD938X_DIGITAL_EFUSE_REG_30 == 0x34CEu);
    CHECK(DAGU_WCD938X_DIGITAL_TX_REQ_FB_CTL_0 == 0x34D0u);
    CHECK(DAGU_WCD938X_DIGITAL_TX_REQ_FB_CTL_4 == 0x34D4u);

    /* Values from swrm_master_init / the SWR slave identity. */
    CHECK(DAGU_SWRM_INTR_STATUS_MASK == 0x1FDFDu);
    CHECK(DAGU_SWRM_CMD_RETRY == 3u);
    CHECK(DAGU_SWRM_NO_PINGS == 0x1Fu);
    CHECK(DAGU_SWRM_DEV_ID_MASK == 0xFFFFFFFFFFFFull);
    CHECK(DAGU_WCD938X_TX_SLAVE_ID == 0x0D1170223ull);
    CHECK(DAGU_WCD938X_MICBIAS_MV == 2750u);
    CHECK(DAGU_WCD938X_ADC_MODE_NORMAL == 0x03u);
    CHECK(DAGU_SWR_MCLK_HZ == 9600000u);
    CHECK(DAGU_SWR_FRAME_SYNC_HZ == 4000u);
    CHECK(DAGU_SWR_ROW_50 == 50u);
    CHECK(DAGU_SWR_COL_16 == 16u);
    CHECK(DAGU_SWRM_FRAME_CLK_DIV_1TO1 == 0x00u);
}

int main(void)
{
    std::printf("dagu WCD938x / SoundWire host tests\n");

    test_pack_cmd();
    test_frame_ctrl();
    test_ssp_period();
    test_dp_port_ctrl_addr();
    test_update_bits();
    test_micbias_vout_code();
    test_adc_gain_code();
    test_chip_id();
    test_adc_ch_id();
    test_swr_tx_clk_rate();
    test_tx_ch_ctrl();
    test_amic_mux();
    test_amic_mux_mask();
    test_adc_route();
    test_adc_plan_and_dp_sequence();
    test_frame_ctrl_live();
    test_constants();

    if (g_failures != 0) {
        std::printf("FAILED: %d of %d checks failed\n", g_failures, g_checks);
        return 1;
    }
    std::printf("PASS: %d checks\n", g_checks);
    return 0;
}

/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* dagu (Xiaomi Pad 5 Pro 12.4, SM8250-AC): Qualcomm SoundWire v1.5 Master (`swr2 @ 0x03230000`)
 * plus the WCD938x analog microphone front end (AMIC1/2/3/5 -> ADC1..4 -> MICBIAS1..4 -> TX SWR).
 *
 * Why this unit exists
 * --------------------
 * `dagu` has no Bolero digital microphones: the four built-in mics are analog MEMS capsules wired
 * through the WCD938x codec. The codec's register map lives on the *TX* SoundWire slave
 * (`wcd938x->regmap` is created on `tx_swr_dev`), so only `swr2 @ 0x03230000` is needed; the RX
 * master `rx_swr_ctrl @ 0x03210000` is not part of this path.
 *
 * Everything below was transcribed from the vendor audio-kernel that ships with this board:
 *   soc/swrm_registers.h                        (all SWRM/SWRS register offsets)
 *   soc/swr-mstr-ctrl.c:41,450,639,736,754,802,858,1039,1255,1402,1531,1567,2311,2430
 *   asoc/codecs/wcd938x/wcd938x-registers.h     (all WCD938X offsets, base 0x3000)
 *   asoc/codecs/wcd938x/wcd938x.c:217,329,1411,1611,1651,1862-2180,3449
 *   asoc/kona-port-config.h                     (tx_frame_params_default)
 *   .cache/device-dump-20261201/fdt.dts:34830-34850 (swr2 port mapping) and 34970-35000
 *                                                (wcd938x tx_swr_ch_map, micbias 2750 mV)
 *
 * The chip is a SoundWire v1.5.1 master (`qcom,swr-master-version = <0x1050001>`), so the vendor's
 * v1.5.1 special cases apply: the link-status poll is a no-op and CMD_FIFO_CFG bit 31 is set after
 * init.
 *
 * Host testability (D-019)
 * ------------------------
 * Everything in the first half of this header is pure arithmetic on those register values;
 * package/Audio/tests/audio_wcd_test.cpp compiles package/Audio/dsp/DaguSwrWcd.cpp without
 * KERNEL/DAGU_AUDIO_KERNEL and pins every encoding. The MMIO half is compiled out on the host.
 *
 * D-019: "types.h" spellings only, DebugUtil v2 only, no static constructor. */
#ifndef DAGU_SWR_WCD_H
#define DAGU_SWR_WCD_H

#include "types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================================
 * SoundWire master `swr2` (soc/swrm_registers.h)
 * ========================================================================================== */
#define DAGU_SWRM_COMP_HW_VERSION                  0x0000u
#define DAGU_SWRM_COMP_CFG_ADDR                    0x0004u
#define DAGU_SWRM_COMP_SW_RESET                    0x0008u
#define DAGU_SWRM_COMP_STATUS                      0x0014u
#define DAGU_SWRM_COMP_PARAMS                      0x0100u
#define DAGU_SWRM_INTERRUPT_STATUS                 0x0200u
#define DAGU_SWRM_INTERRUPT_MASK                   0x0204u
#define DAGU_SWRM_INTERRUPT_CLEAR                  0x0208u
#define DAGU_SWRM_CPU_INTERRUPT_EN                 0x0210u
#define DAGU_SWRM_CMD_FIFO_WR_CMD                  0x0300u
#define DAGU_SWRM_CMD_FIFO_RD_CMD                  0x0304u
#define DAGU_SWRM_CMD_FIFO_CMD                     0x0308u
#define DAGU_SWRM_CMD_FIFO_STATUS                  0x030Cu
#define DAGU_SWRM_CMD_FIFO_CFG                     0x0314u
#define DAGU_SWRM_CMD_FIFO_RD_FIFO                 0x0318u
#define DAGU_SWRM_ENUMERATOR_CFG                   0x0500u
#define DAGU_SWRM_ENUMERATOR_SLAVE_DEV_ID_1(m)     (0x0530u + 0x8u * (m))
#define DAGU_SWRM_ENUMERATOR_SLAVE_DEV_ID_2(m)     (0x0534u + 0x8u * (m))
#define DAGU_SWRM_MCP_FRAME_CTRL_BANK(m)           (0x101Cu + 0x40u * (m))
#define DAGU_SWRM_MCP_BUS_CTRL                     0x1044u
#define DAGU_SWRM_MCP_CFG                          0x1048u
#define DAGU_SWRM_MCP_STATUS                       0x104Cu
#define DAGU_SWRM_MCP_SLV_STATUS                   0x1090u
#define DAGU_SWRM_DP_PORT_CTRL_BANK(n, m)          (0x1124u + 0x100u * ((n) - 1u) + 0x40u * (m))
#define DAGU_SWRM_DP_PORT_CTRL_2_BANK(n, m)        (0x1128u + 0x100u * ((n) - 1u) + 0x40u * (m))
#define DAGU_SWRM_DP_BLOCK_CTRL_1(n)               (0x112Cu + 0x100u * ((n) - 1u))
#define DAGU_SWRM_DP_BLOCK_CTRL2_BANK(n, m)        (0x1130u + 0x100u * ((n) - 1u) + 0x40u * (m))
#define DAGU_SWRM_DP_PORT_HCTRL_BANK(n, m)         (0x1134u + 0x100u * ((n) - 1u) + 0x40u * (m))
#define DAGU_SWRM_DP_BLOCK_CTRL3_BANK(n, m)        (0x1138u + 0x100u * ((n) - 1u) + 0x40u * (m))

/* Slave (SCP) data-port block, addressed over the master's command FIFO. `n` is the slave data
 * port index 0..3 (the vendor's SWRS_DP_* macros are 0x100*n based, so ADC1/ADC2 live on port 0
 * and ADC3/ADC4 on port 1), `m` is the SoundWire bank. */
#define DAGU_SWRS_DP_REG_OFFSET(port, bank)        (0x100u * (port) + 0x10u * (bank))
#define DAGU_SWRS_DP_CHANNEL_ENABLE_BANK(n, m) \
    ((UINT16)(0x0120u + DAGU_SWRS_DP_REG_OFFSET((n), (m))))
#define DAGU_SWRS_DP_SAMPLE_CONTROL_1_BANK(n, m) \
    ((UINT16)(0x0122u + DAGU_SWRS_DP_REG_OFFSET((n), (m))))
#define DAGU_SWRS_DP_OFFSET_CONTROL_1_BANK(n, m) \
    ((UINT16)(0x0124u + DAGU_SWRS_DP_REG_OFFSET((n), (m))))
#define DAGU_SWRS_DP_OFFSET_CONTROL_2_BANK(n, m) \
    ((UINT16)(0x0125u + DAGU_SWRS_DP_REG_OFFSET((n), (m))))
#define DAGU_SWRS_DP_HCONTROL_BANK(n, m) \
    ((UINT16)(0x0126u + DAGU_SWRS_DP_REG_OFFSET((n), (m))))
#define DAGU_SWRS_DP_BLOCK_CONTROL_3_BANK(n, m) \
    ((UINT16)(0x0127u + DAGU_SWRS_DP_REG_OFFSET((n), (m))))
#define DAGU_SWRS_DP_LANE_CONTROL_BANK(n, m) \
    ((UINT16)(0x0128u + DAGU_SWRS_DP_REG_OFFSET((n), (m))))
#define DAGU_SWRS_SCP_FRAME_CTRL_BANK(m)           ((UINT16)(0x0060u + 0x10u * (m)))
#define DAGU_SWRS_SCP_HOST_CLK_DIV2_CTL_BANK(m)    ((UINT16)(0x00E0u + 0x10u * (m)))
#define DAGU_SWRS_SCP_CONTROL                      0x0044u

/* Field layout of SWRM_MCP_FRAME_CTRL_BANK_ADDR (swrm_registers.h:110-121). */
#define DAGU_SWRM_FRAME_ROW_SHIFT                  3u
#define DAGU_SWRM_FRAME_COL_SHIFT                  0u
#define DAGU_SWRM_FRAME_CLK_DIV_SHIFT              8u
#define DAGU_SWRM_FRAME_PHASE_SHIFT                11u
#define DAGU_SWRM_FRAME_SSP_PERIOD_SHIFT           16u

/* swrm_get_clk_div(mclk, bus) (swr-mstr-ctrl.c:108-142): clk_div = mclk / bus, then 32->5,
 * 16->4, 8->3, 4->2, 2->1 and `case 1: default:` -> 0. dagu runs mclk == bus == 9.6 MHz, so
 * clk_div == 1 lands in the `case 1:` arm and the divider field in bits 10:8 stays 0; a live
 * 50 x 16 port at ssp_period 6 therefore reads 0x0005000F (a 1 here produces 0x0005010F). */
#define DAGU_SWRM_FRAME_CLK_DIV_1TO1               0x00u

/* SWRM_DP_PORT_CTRL_BANK field layout. */
#define DAGU_SWRM_DP_EN_CHAN_SHIFT                 24u
#define DAGU_SWRM_DP_OFFSET2_SHIFT                 16u
#define DAGU_SWRM_DP_OFFSET1_SHIFT                 8u

/* Row/column register codes and physical frame shape (swr-mstr-ctrl.h:27-31, .c:52-56). */
#define DAGU_SWR_ROW_50_CODE                       0x01u /* frame rows = 50 */
#define DAGU_SWR_ROW_64_CODE                       0x03u /* frame rows = 64 */
#define DAGU_SWRS_MAX_COL_CODE                     0x07u /* frame columns = 16 */
#define DAGU_SWRS_MIN_COL_CODE                     0x00u /* frame columns = 2 */
#define DAGU_SWR_ROW_50                            50u
#define DAGU_SWR_ROW_64                            64u
#define DAGU_SWR_COL_02                            2u
#define DAGU_SWR_COL_16                            16u
#define DAGU_SWR_FRAME_SYNC_HZ                     4000u     /* SWRM_FRAME_SYNC_SEL */
#define DAGU_SWR_MCLK_HZ                           9600000u  /* MCLK_FREQ */
#define DAGU_SWR_BUS_HZ                            9600000u  /* swrm->bus_clk after probe */

/* swrm_master_init() values (swr-mstr-ctrl.c:2430-2528). */
#define DAGU_SWRM_INTR_STATUS_MASK                 0x1FDFDu
#define DAGU_SWRM_CMD_RETRY                        3u
#define DAGU_SWRM_NO_PINGS                         0x1Fu
#define DAGU_SWRM_CMD_FIFO_CFG_IGNORE_CMD         0x80000000u /* v1.5.1+ */
#define DAGU_SWRM_BROADCAST_DEV                    0x0Fu
#define DAGU_SWRM_BROADCAST_CMD_ID                 0x0Fu
#define DAGU_SWRM_DEV_ID_MASK                      0xFFFFFFFFFFFFull

/* Vendor slave identity: `wcd938x-tx-slave { reg = <0x0d 0x1170223>; }` -> of_property_read_u64
 * yields (0x0d << 32) | 0x1170223. */
#define DAGU_WCD938X_TX_SLAVE_ID                   0x0D1170223ull

/* ============================================================================================
 * WCD938x codec (asoc/codecs/wcd938x/wcd938x-registers.h, WCD938X_BASE_ADDRESS = 0x3000)
 *
 * SoundWire register addresses on this slave are the full 16-bit values below (the vendor regmap
 * passes them unchanged to swr_write), which is why the chip ID lives at 0x3401 and not 0x0401.
 * ========================================================================================== */
#define DAGU_WCD938X_ANA_BIAS                      0x3001u
#define DAGU_WCD938X_ANA_TX_CH1                    0x300Eu
#define DAGU_WCD938X_ANA_TX_CH2                    0x300Fu
#define DAGU_WCD938X_ANA_TX_CH3                    0x3010u
#define DAGU_WCD938X_ANA_TX_CH4                    0x3011u
#define DAGU_WCD938X_ANA_MICB1                     0x3022u
#define DAGU_WCD938X_ANA_MICB2                     0x3023u
#define DAGU_WCD938X_ANA_MICB3                     0x3025u
#define DAGU_WCD938X_ANA_MICB4                     0x3026u
#define DAGU_WCD938X_BIAS_VBG_FINE_ADJ             0x3029u
#define DAGU_WCD938X_MICB1_TEST_CTL_1              0x306Bu
#define DAGU_WCD938X_MICB1_TEST_CTL_2              0x306Cu
#define DAGU_WCD938X_MICB2_TEST_CTL_1              0x306Eu
#define DAGU_WCD938X_MICB2_TEST_CTL_2              0x306Fu
#define DAGU_WCD938X_MICB3_TEST_CTL_1              0x3071u
#define DAGU_WCD938X_MICB3_TEST_CTL_2              0x3072u
#define DAGU_WCD938X_MICB4_TEST_CTL_1              0x3074u
#define DAGU_WCD938X_MICB4_TEST_CTL_2              0x3075u
#define DAGU_WCD938X_TX_3_4_TEST_BLK_EN2           0x308Fu
#define DAGU_WCD938X_HPH_REFBUFF_UHQA_CTL          0x30DDu
#define DAGU_WCD938X_HPH_SURGE_HPHLR_SURGE_EN      0x30E2u
#define DAGU_WCD938X_SLEEP_CTL                     0x3103u
#define DAGU_WCD938X_TX_NEW_AMIC_MUX_CFG           0x3127u
#define DAGU_WCD938X_LDORXTX_CONFIG                0x312Au
#define DAGU_WCD938X_HPH_NEW_INT_RDAC_GAIN_CTL     0x3132u
#define DAGU_WCD938X_HPH_NEW_INT_RDAC_HD2_CTL_L    0x3140u
#define DAGU_WCD938X_HPH_NEW_INT_RDAC_HD2_CTL_R    0x3141u
#define DAGU_WCD938X_TXFE_ICTRL_STG2MAIN_ULP       0x31DFu
#define DAGU_WCD938X_TXFE_ICTRL_STG2CASC_ULP       0x31E1u
#define DAGU_WCD938X_DIGITAL_CHIP_ID0              0x3401u
#define DAGU_WCD938X_DIGITAL_CHIP_ID1              0x3402u
#define DAGU_WCD938X_DIGITAL_CHIP_ID2              0x3403u
#define DAGU_WCD938X_DIGITAL_CHIP_ID3              0x3404u
#define DAGU_WCD938X_DIGITAL_SWR_TX_CLK_RATE       0x3405u
#define DAGU_WCD938X_DIGITAL_CDC_ANA_CLK_CTL       0x3408u
#define DAGU_WCD938X_DIGITAL_CDC_DIG_CLK_CTL       0x3409u
#define DAGU_WCD938X_DIGITAL_CDC_TX_ANA_MODE_0_1   0x3410u
#define DAGU_WCD938X_DIGITAL_CDC_TX_ANA_MODE_2_3   0x3411u
#define DAGU_WCD938X_DIGITAL_CDC_ANA_TX_CLK_CTL    0x3417u
#define DAGU_WCD938X_DIGITAL_CDC_REQ_CTL           0x3457u
#define DAGU_WCD938X_DIGITAL_CDC_DMIC_CTL          0x345Bu
#define DAGU_WCD938X_DIGITAL_EFUSE_REG_30          0x34CEu
#define DAGU_WCD938X_DIGITAL_TX_REQ_FB_CTL_0       0x34D0u
#define DAGU_WCD938X_DIGITAL_TX_REQ_FB_CTL_1       0x34D1u
#define DAGU_WCD938X_DIGITAL_TX_REQ_FB_CTL_2       0x34D2u
#define DAGU_WCD938X_DIGITAL_TX_REQ_FB_CTL_3       0x34D3u
#define DAGU_WCD938X_DIGITAL_TX_REQ_FB_CTL_4       0x34D4u

/* MICBIAS voltage knob: wcd938x.c:1411 `(mv - 1000) / 50`, valid 1000..2850 mV. dagu programs
 * 2750 mV on all four (`qcom,cdc-micbiasN-mv = <0xABE>`). */
#define DAGU_WCD938X_MICBIAS_MV                    2750u
/* WCD938x "ADCn Volume" hardware gain is 1.5 dB/code (0..20 = 0..+30.0 dB; code 20 = +30.0 dB),
 * per Linux mainline wcd938x.c SNDRV_CTL_TLVD_DECLARE_DB_MINMAX(analog_gain, 0, 3000). The
 * Android vendor 0.25 dB TLV was incorrect metadata. dagu stock Android mixer_paths
 * handset-mic / voice-rec-mic / camcorder-mic / top-mic write code 20 (the idle/endfire code 8
 * was +12.0 dB, an 18 dB deficit). This board defaults to code 12 (+18.0 dB), the measured
 * sweet spot under the iPadOS J120 DSP chain's ~+20 dB digital makeup; `audio.mic gain [0..20]`
 * tunes it live. */
#define DAGU_WCD938X_ADC_GAIN_CODE_MAX             20u
#define DAGU_WCD938X_ADC_GAIN_MDB_PER_CODE         1500  /* one code in milli-dB: 1.5 dB */

/* wcd938x.c:1580-1600: ADC mode register values. */
#define DAGU_WCD938X_ADC_MODE_HIFI                 0x01u
#define DAGU_WCD938X_ADC_MODE_LO_HIF               0x02u
#define DAGU_WCD938X_ADC_MODE_NORMAL               0x03u
#define DAGU_WCD938X_ADC_MODE_LP                   0x05u

/* ============================================================================================
 * Pure register arithmetic (host-testable; pinned by audio_wcd_test.cpp)
 * ========================================================================================== */

/* SWR_REG_VAL_PACK(data, dev, id, reg) — swr-mstr-ctrl.c:41. */
UINT32 dagu_swrm_pack_cmd(UINT8 data, UINT8 dev_addr, UINT8 cmd_id, UINT16 reg_addr);

/* SWRM_MCP_FRAME_CTRL_BANK value: row << 3 | col | ((ssp_period - 1) << 16), exactly as
 * swrm_master_init() and swrm_switch_frame_shape() compute it (clk-div/phase left to the caller). */
UINT32 dagu_swrm_frame_ctrl(UINT8 row_ctrl, UINT8 col_ctrl, UINT8 ssp_period);

/* The complete SWRM_MCP_FRAME_CTRL_BANK word a live TX port gets: dagu_swrm_frame_ctrl() plus
 * the clock-divider field in bits 10:8. swrm_get_clk_div(mclk, bus) returns 0 for dagu's
 * mclk == bus == 9.6 MHz pair, so 50 x 16 at ssp_period 6 is 0x0005000F; passing 1 instead
 * yields 0x0005010F, the value the vendor never writes. */
UINT32 dagu_swrm_frame_ctrl_live(UINT8 row_ctrl, UINT8 col_ctrl, UINT8 ssp_period,
                                 UINT32 clk_div);

/* The frame word a running TX port must read back as: 50 x 16 at 4000 Hz frame sync with dagu's
 * 9.6 MHz mclk/bus pair, i.e. row code 1, column code 7, ssp_period 6 and clock divider 0.
 * Pinned to 0x0005000F by audio_wcd_test.cpp and printed by `audio.wcd`; the 0x0005010F word
 * (divider 1) is the v18b bug. */
UINT32 dagu_swrm_frame_ctrl_active(VOID);
/* SWRM_DP_PORT_CTRL_BANK(n, m) — port_idx is the 1-based hardware DP port number. */
UINT32 dagu_swrm_dp_port_ctrl_addr(UINT32 port_idx, UINT32 bank);

/* swrm_get_ssp_period(): (bus_clk * 2) / ((row * col) * frame_sync), 1 on any zero input. */
UINT32 dagu_swrm_ssp_period(UINT32 bus_clk_hz, UINT32 row, UINT32 col, UINT32 frame_sync);

/* snd_soc_component_update_bits() without the regmap: (prev & ~mask) | (val & mask). */
UINT32 dagu_swcd_update_bits(UINT32 prev, UINT32 mask, UINT32 val);

/* wcd938x_get_micb_vout_ctl_val(): (mv - 1000) / 50, clamped to the legal 1000..2850 mV window
 * (2750 mV -> 35 = 0x23). */
UINT8 dagu_wcd938x_micbias_vout_code(UINT32 mv);

/* ADC volume field (WCD938X_ANA_TX_CHn bits 4:0) is a gain CODE, 1.5 dB per step: code 0..20 =
 * 0..+30.0 dB (code 12 = +18.0 dB board default, code 20 = +30.0 dB). Only the code is
 * acceptable here; the caller names the real unit. */
UINT8 dagu_wcd938x_adc_gain_code(UINT32 gain_code);

/* The same clamp expressed in milli-dB for logs/telemetry: code 12 -> 18000 ("18.0 dB"), code
 * 20 -> 30000 ("30.0 dB"). */
INT32 dagu_wcd938x_adc_gain_mdb(UINT32 gain_code);

/* WCD938x family check: DIGITAL_CHIP_ID2 == 0x0d (00 00 0d 01 is WCD9380/WCD9385 silicon). */
BOOL dagu_wcd938x_chip_id_valid(const UINT8 id[4]);

/* Logical TX SoundWire channel id for ADC1..ADC4 = 0..3 (the `TX SWR_ADCn` pair in the machine
 * driver's routing and the `qcom,tx_swr_ch_map` port_num column). 0xFF for an invalid index. */
UINT32 dagu_wcd938x_adc_ch_id(UINT32 adc_idx);

/* WCD938X_DIGITAL_SWR_TX_CLK_RATE nibble (wcd938x.c `wcd938x_set_swr_clk_rate`): 9.6 MHz = 0x00,
 * 4.8 MHz = 0x01, 2.4 MHz = 0x03, 1.2 MHz = 0x05, 0.6 MHz = 0x06; bank 1 lives in bits 7:4. */
UINT8 dagu_wcd938x_swr_tx_clk_rate(UINT8 bank, UINT32 rate_hz);

/* ANA_TX_CHn selector and the wcd938x_tx_channel_config() bit for ADC(n+1): ADC1/ADC2 use
 * ANA_TX_CH2 bits 6/5, ADC3/ADC4 use ANA_TX_CH4 bits 6/5. */
UINT16 dagu_wcd938x_tx_ch_ctrl_reg(UINT32 adc_idx);
UINT32 dagu_wcd938x_tx_ch_ctrl_mask(UINT32 adc_idx);

/* TX_NEW_AMIC_MUX_CFG update: bits 7/6/5 select ADC2/ADC3/ADC4 between INP2/INP3, INP4/INP6 and
 * INP5/INP7, bits 4/3 are the HDR12/HDR34 strays. dagu's map (fdt.dts:34974 and the task's ADC
 * table) uses INP3 for ADC2 (bit 7 = 1), INP4 for ADC3 and INP5 for ADC4 (both index 0). */
UINT32 dagu_wcd938x_amic_mux_update(UINT32 prev, UINT32 adc_idx);

/* The same register for a set of concurrently enabled ADCs: ADC2's bit 7 is set when ADC2 is in
 * the mask, ADC3/ADC4 stay at their INP4/INP5 index 0, and stale bits of ADCs no longer selected
 * are cleared. The vendor dual-mic route sets ADC1 (hardwired) + ADC4 (INP5) together. */
UINT32 dagu_wcd938x_amic_mux_update_mask(UINT32 prev, UINT32 adc_mask);

/* One ADC of `dagu`'s TX map: slave data port, channel mask, master DP port and MICBIAS.
 * Derived from fdt.dts:34841 (`qcom,swr-port-mapping`) and :34974 (`qcom,tx_swr_ch_map`), with
 * the master frame parameters from asoc/kona-port-config.h `tx_frame_params_default`. */
typedef struct {
    UINT8 slave_port;   /* slave SWRS_DP_* port index: 0 = ADC1/ADC2, 1 = ADC3/ADC4 */
    UINT8 ch_mask;      /* SWRS_DP_CHANNEL_ENABLE / master EN_CHAN: 0x01 or 0x02 */
    UINT8 master_port;  /* 1-based SWRM DP port: 2 = TX1 (ADC1/ADC2), 3 = TX2 (ADC3/ADC4) */
    UINT8 micbias;      /* MIC BIAS 1..4 (dagu's qcom,audio-routing) */
    UINT8 sinterval;    /* SWRS_DP_SAMPLE_CONTROL_1 / DP_PORT_CTRL[7:0] */
    UINT8 offset1;      /* SWRS_DP_OFFSET_CONTROL_1 / DP_PORT_CTRL[15:8] */
    UINT8 offset2;      /* SWRS_DP_OFFSET_CONTROL_2 / DP_PORT_CTRL[23:16] */
    UINT8 lane_ctrl;    /* SWRS_DP_LANE_CONTROL / DP_PORT_CTRL_2 */
    UINT8 mux_bit;      /* TX_NEW_AMIC_MUX_CFG selector bit, 0xFF = hard-wired (ADC1) */
    UINT8 mux_val;      /* value for that bit */
} DaguWcdAdcRoute;

/* Fills *out for adc_idx 0..3; FALSE (and *out untouched) for a null pointer or bad index. */
BOOL dagu_wcd938x_adc_route(UINT32 adc_idx, DaguWcdAdcRoute *out);

/* A set of simultaneously enabled ADCs, merged the way swrm_copy_data_port_config() programs the
 * hardware: one entry per unique slave data port and one per unique master DP port, with the
 * channel masks ORed when two ADCs share a port. `adc_mask` bit n = ADC(n+1) (0x9 is dagu's
 * dual-mic pair ADC1 + ADC4). */
typedef struct {
    UINT8 slave_port;
    UINT8 ch_mask;
    UINT8 sinterval;
    UINT8 offset1;
    UINT8 offset2;
    UINT8 lane_ctrl;
} DaguWcdSlavePortPlan;

typedef struct {
    UINT8 master_port;
    UINT8 ch_mask;
    UINT8 sinterval;
    UINT8 offset1;
    UINT8 offset2;
    UINT8 lane_ctrl;
} DaguWcdMasterPortPlan;

typedef struct {
    UINT32 adc_mask;
    UINT32 slave_count;
    DaguWcdSlavePortPlan slave[4];
    UINT32 master_count;
    DaguWcdMasterPortPlan master[4];
    UINT8 micbias_mask; /* bit 0..3 = MICBIAS1..MICBIAS4 */
} DaguWcdAdcPlan;

/* Merges the routes of every set bit in adc_mask. FALSE (and *out untouched) for a null pointer,
 * an empty mask or bits outside 0..3. Pure: audio_wcd_test.cpp pins the dual-mic plan. */
BOOL dagu_wcd938x_adc_plan(UINT32 adc_mask, DaguWcdAdcPlan *out);

/* Master DP_PORT_CTRL word for one merged master port:
 * EN_CHAN<<24 | OFFSET2<<16 | OFFSET1<<8 | SINTERVAL (SWRM_DP_PORT_CTRL_BANK layout). */
UINT32 dagu_wcd938x_master_dp_ctrl(UINT32 ch_mask, UINT32 sinterval, UINT32 offset1,
                                   UINT32 offset2);

/* One generated data-port register write for one bank. is_master == FALSE is a slave codec
 * register addressed over the SoundWire command FIFO (CHANNEL_ENABLE / SAMPLE_CONTROL_1 /
 * OFFSET_CONTROL_1 / OFFSET_CONTROL_2 / LANE_CONTROL, 16-bit address, 8-bit value);
 * is_master == TRUE is an swr2 MMIO offset (DP_PORT_CTRL / DP_PORT_CTRL_2 / DP_PORT_HCTRL,
 * 32-bit word). */
typedef struct {
    BOOL is_master;
    UINT32 addr;
    UINT32 value;
} DaguWcdDpWrite;

/* Complete ordered DP sequence for adc_mask on `bank`: every unique slave port's five SWRS_DP_*
 * writes, then every unique master port's three DP writes. The two ADCs of the dual-mic pair use
 * disjoint slave ports (0/1) and master DPs (2/3), so neither overwrites the other. Returns the
 * write count, or 0 when `out` is null / `max` is too small / adc_mask is invalid (out untouched). */
UINT32 dagu_wcd938x_build_dp_writes(UINT32 adc_mask, UINT32 bank, DaguWcdDpWrite *out,
                                    UINT32 max);

#if defined(KERNEL) || defined(DAGU_AUDIO_KERNEL)

/* ============================================================================================
 * Kernel driver
 * ========================================================================================== */

/* Return codes. Positive values are never returned. */
enum {
    DaguWcdOk = 0,
    DaguWcdArgument = -1,   /* null state pointer, or an ADC index outside 0..3 */
    DaguWcdNotProbed = -2,  /* probe_and_init() has not completed */
    DaguWcdMap = -3,        /* an MMIO window could not be mapped */
    DaguWcdNoSlave = -4,    /* no SoundWire slave enumerated on swr2 */
    DaguWcdChipId = -5,     /* the chip-ID read failed or reported a foreign family */
    DaguWcdFifo = -6,       /* a command-FIFO read/write did not complete */
    DaguWcdBus = -7,        /* a SoundWire bank switch did not take effect */
    DaguWcdCodec = -8,      /* a codec register write failed */
    DaguWcdNotReady = -9,   /* probe has not completed, or the swr2 window is not mapped */
};

/* `last_stage` values (negated when that stage failed). */
enum {
    DaguWcdStageIdle = 0,
    DaguWcdStagePins = 1,      /* LPI TLMM GPIO 0/1/2 and the slew register */
    DaguWcdStageMaps = 2,      /* swr2, TLMM GPIO 32 and slew windows */
    DaguWcdStageTxMacro = 3,   /* TX macro SWR clock enable (0x03220008) */
    DaguWcdStageReset = 4,     /* WCD938x reset pulse on GPIO 32 */
    DaguWcdStageMasterInit = 5,/* swrm_master_init() */
    DaguWcdStageEnumerate = 6, /* slave auto-enumeration */
    DaguWcdStageChipId = 7,    /* DIGITAL_CHIP_ID0..3 */
    DaguWcdStageInitReg = 8,   /* wcd938x_init_reg() 21-step sequence */
    DaguWcdStageMicbias = 9,   /* MICBIAS1..4 + ADC clock enables */
    DaguWcdStageAdc = 10,      /* ADC mux/mode/gain and TX channel enable */
    DaguWcdStagePorts = 11,    /* slave/master data-port programming */
    DaguWcdStageBankSwitch = 12,
};

typedef struct {
    BOOL probed;
    BOOL initialized;
    BOOL mic_enabled;
    INT32 last_rc;
    INT32 last_stage;
    UINT32 hw_version;
    UINT32 gpio32_func;
    BOOL slave_found;
    UINT8 dev_num;
    UINT32 slave_id_lo;
    UINT32 slave_id_hi;
    UINT8 chip_id[4];
    UINT32 active_adc;      /* lowest active ADC index (0..3), for the legacy audio.wcd line */
    UINT32 active_adc_mask; /* bit n = ADC(n+1) enabled; 0x9 = ADC1 + ADC4 dual-mic pair */
    UINT32 active_gain_code;/* WCD938X ANA_TX_CHn[4:0] gain code written to every active ADC */
    UINT32 mcp_status;
    UINT32 slv_status;
    UINT32 irq_status;
    UINT32 active_bank;
    /* Bench diagnostics: the raw block readbacks captured at the end of a probe, success or
     * failure. comp_* are swr2 COMP_STATUS / COMP_CFG / COMP_PARAMS, tx_swr_ctl is the TX macro
     * CLK_RST_CTRL_SWR_CONTROL register, lpi_ctl[] the LPI TLMM GPIO 0/1/2 reads and rst32_*
     * the TLMM South GPIO 32 CTL/IO reads. Zero when the matching window was never mapped. */
    UINT32 comp_status;
    UINT32 comp_cfg;
    UINT32 comp_params;
    UINT32 tx_swr_ctl;
    UINT32 lpi_ctl[3];
    UINT32 rst32_ctl;
    UINT32 rst32_io;
} DaguWcdProbeState;

/* Brings up the TX SoundWire master and the WCD938x, with the caller's already-mapped windows:
 *   tx_macro_va  TX macro @ 0x03220000 (MCLK/FS already running via the Q6AFE LPASS HW vote)
 *   lpi_tlmm_va  LPI TLMM @ 0x033C0000 (one 0x1000-byte block per GPIO)
 * Steps: LPI pads -> map swr2 -> TX macro SWR clock -> WCD938x reset -> swrm_master_init ->
 * slave enumeration -> chip ID -> wcd938x_init_reg(). `out` is zeroed first and filled on both
 * success and failure, so a failed probe still says which stage stopped. */
INT32 dagu_wcd938x_probe_and_init(volatile UINT8 *tx_macro_va, volatile UINT8 *lpi_tlmm_va,
                                  DaguWcdProbeState *out);

/* Routes one analog mic: adc_idx 0 = ADC1/AMIC1/MICBIAS1, 1 = ADC2/INP3/AMIC3/MICBIAS4 (the
 * stock DT routes AMIC3/AMIC4 -> MICBIAS4), 2 = ADC3/INP4/AMIC4/MICBIAS4, 3 =
 * ADC4/INP5/AMIC5/MICBIAS3. Sets
 * MICBIAS1..4 to 2750 mV, enables the selected bias, programs the ADC mux/mode/gain (gain_code
 * 0..20, 1.5 dB/code, code 20 = +30.0 dB), then the slave and master data ports on the inactive
 * bank and broadcasts the bank switch. Enabling replaces a previous mic cleanly. */
INT32 dagu_wcd938x_enable_mic(UINT32 adc_idx, UINT32 gain_code);

/* Concurrent multi-ADC enable: adc_mask bit n = ADC(n+1). Used by the HAL dual-mic capture
 * (0x9 = ADC1/AMIC1 + ADC4/AMIC5). Programs both biases, both ADC paths, and the merged
 * slave/master DP ports in one bank switch so neither channel is disabled by the other.
 * Replaces any previously enabled set cleanly. */
INT32 dagu_wcd938x_enable_mics(UINT32 adc_mask, UINT32 gain_code);

/* Live gain update on the currently enabled ADC set: rewrites only ANA_TX_CHn[4:0] on every ADC
 * in active_adc_mask, so no DP port or channel reprogramming happens. With no mic enabled it
 * just records the code for the next enable. `audio.mic gain [0..20]` drives this. */
INT32 dagu_wcd938x_set_mic_gain(UINT32 gain_code);

/* Stops the TX data port (channel enable 0 + bank switch), then powers the ADC and its MICBIAS
 * down. No-op when no mic is enabled. */
INT32 dagu_wcd938x_disable_mic(VOID);

/* Reads one 8-bit codec register over the command FIFO (0x304 -> 0x318, rcmd_id checked in
 * bits 11:8 like swrm_cmd_fifo_rd_cmd()). */
INT32 dagu_wcd938x_reg_read(UINT16 reg, UINT8 *out_val);

/* Reads one 32-bit *master* (swr2 MMIO) register such as DAGU_SWRM_MCP_FRAME_CTRL_BANK(m), the
 * half of the frame state the codec's slave register file cannot answer. Diagnostics only:
 * `audio.wcd` prints the two bank words after a switch. */
INT32 dagu_swrm_reg_read(UINT32 offset, UINT32 *out_val);
/* Copies the cached probe state (null is ignored). */
VOID dagu_wcd938x_get_state(DaguWcdProbeState *out);

#endif /* KERNEL || DAGU_AUDIO_KERNEL */

#ifdef __cplusplus
}
#endif

#endif /* DAGU_SWR_WCD_H */

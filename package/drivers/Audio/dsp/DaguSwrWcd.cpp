/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* dagu: SoundWire v1.5 master (`swr2 @ 0x03230000`) + WCD938x analog microphone path.
 * See DaguSwrWcd.h for the register provenance and the ownership rules. D-019: "types.h"
 * spellings only, DebugUtil v2 only, no static constructor. */
#include "DaguSwrWcd.h"
#include "mmio/DaguMmio.h"   /* package/core/Common/mmio: the one register accessor */

/* ============================================================================================
 * Pure register arithmetic (compiled on the host and in the kernel; pinned by audio_wcd_test.cpp)
 * ========================================================================================== */

/* SWR_REG_VAL_PACK(data, dev, id, reg) = reg | (id << 16) | (dev << 20) | (data << 24). */
UINT32 dagu_swrm_pack_cmd(UINT8 data, UINT8 dev_addr, UINT8 cmd_id, UINT16 reg_addr)
{
    return ((UINT32)reg_addr) | (((UINT32)cmd_id) << 16) | (((UINT32)dev_addr) << 20) |
           (((UINT32)data) << 24);
}

/* SWRM_MCP_FRAME_CTRL_BANK: row control in bits 7:3 (0xF8), column control in bits 2:0 (0x7),
 * SSP period minus one in bits 23:16 (0xFF0000). Same expression as swrm_master_init(). */
UINT32 dagu_swrm_frame_ctrl(UINT8 row_ctrl, UINT8 col_ctrl, UINT8 ssp_period)
{
    const UINT32 period = (ssp_period == 0u) ? 0u : (UINT32)ssp_period - 1u;
    return ((((UINT32)row_ctrl) & 0x1Fu) << DAGU_SWRM_FRAME_ROW_SHIFT) |
           ((((UINT32)col_ctrl) & 0x07u) << DAGU_SWRM_FRAME_COL_SHIFT) |
           ((period & 0xFFu) << DAGU_SWRM_FRAME_SSP_PERIOD_SHIFT);
}

/* The full live-port word: dagu_swrm_frame_ctrl() plus the SWRM_MCP_FRAME_CTRL_BANK clock
 * divider (bits 10:8). swrm_slvdev_datapath_control() ORs in swrm_get_clk_div(mclk, bus) =
 * 0 for mclk == bus == 9.6 MHz (swr-mstr-ctrl.c:131-137, `case 1:` -> 0), so dagu's live
 * 50 x 16 shape with ssp_period 6 is 0x0005000F and NOT 0x0005010F. */
UINT32 dagu_swrm_frame_ctrl_live(UINT8 row_ctrl, UINT8 col_ctrl, UINT8 ssp_period,
                                 UINT32 clk_div)
{
    return dagu_swrm_frame_ctrl(row_ctrl, col_ctrl, ssp_period) |
           ((clk_div & 0x07u) << DAGU_SWRM_FRAME_CLK_DIV_SHIFT);
}

/* dagu's own live-port frame word, as a constant function so `audio.wcd` and the host tests share
 * the one definition instead of re-deriving row/col/ssp/clk-div by hand. 9.6 MHz bus, 50 x 16
 * shape, 4 kHz frame sync -> ssp_period = (9600000 * 2) / (50 * 16 * 4000) = 6. */
UINT32 dagu_swrm_frame_ctrl_active(VOID)
{
    const UINT32 period = dagu_swrm_ssp_period(DAGU_SWR_MCLK_HZ, DAGU_SWR_ROW_50, DAGU_SWR_COL_16,
                                               DAGU_SWR_FRAME_SYNC_HZ);
    return dagu_swrm_frame_ctrl_live(DAGU_SWR_ROW_50_CODE, DAGU_SWRS_MAX_COL_CODE, (UINT8)period,
                                     DAGU_SWRM_FRAME_CLK_DIV_1TO1);
}
/* SWRM_DP_PORT_CTRL_BANK(n, m) = 0x1124 + 0x100*(n-1) + 0x40*m; `port_idx` is the 1-based
 * hardware port number (the vendor indexes mport_cfg from 0 and writes i + 1). */
UINT32 dagu_swrm_dp_port_ctrl_addr(UINT32 port_idx, UINT32 bank)
{
    return 0x1124u + 0x100u * (port_idx - 1u) + 0x40u * bank;
}

/* swrm_get_ssp_period(): (bus_clk * 2) / ((row * col) * frame_sync), 1 when any input is zero. */
UINT32 dagu_swrm_ssp_period(UINT32 bus_clk_hz, UINT32 row, UINT32 col, UINT32 frame_sync)
{
    if (bus_clk_hz == 0u || row == 0u || col == 0u || frame_sync == 0u) {
        return 1u;
    }
    return (bus_clk_hz * 2u) / (row * col * frame_sync);
}

/* snd_soc_component_update_bits(): only the masked bits move. */
UINT32 dagu_swcd_update_bits(UINT32 prev, UINT32 mask, UINT32 val)
{
    return (prev & ~mask) | (val & mask);
}

/* wcd938x_get_micb_vout_ctl_val(): (mv - 1000) / 50. The vendor rejects anything outside
 * 1000..2850 mV; this API clamps so a bad DT value can never wrap the 6-bit field. */
UINT8 dagu_wcd938x_micbias_vout_code(UINT32 mv)
{
    if (mv < 1000u) mv = 1000u;
    if (mv > 2850u) mv = 2850u;
    return (UINT8)((mv - 1000u) / 50u);
}

/* ADC volume is WCD938X_ANA_TX_CHn bits 4:0, a gain CODE: 0..20 with 1.5 dB per code, i.e.
 * 0..+30.0 dB (code 20 = +30.0 dB). Linux mainline wcd938x.c declares the TLV as
 * SNDRV_CTL_TLVD_DECLARE_DB_MINMAX(analog_gain, 0, 3000); the Android vendor 0.25 dB TLV was
 * wrong. dagu stock Android handset-mic/voice-rec-mic/camcorder-mic/top-mic paths write code 20;
 * the old driver's endfire code 8 only gave +12.0 dB (an 18 dB deficit). This board's default is
 * code 12 (+18.0 dB), correct for the iPadOS J120 DSP chain's +20 dB digital makeup. Clamp the
 * code only; the caller owns the dB label. */
UINT8 dagu_wcd938x_adc_gain_code(UINT32 gain_code)
{
    if (gain_code > DAGU_WCD938X_ADC_GAIN_CODE_MAX) gain_code = DAGU_WCD938X_ADC_GAIN_CODE_MAX;
    return (UINT8)(gain_code & 0x1Fu);
}

INT32 dagu_wcd938x_adc_gain_mdb(UINT32 gain_code)
{
    return (INT32)dagu_wcd938x_adc_gain_code(gain_code) * DAGU_WCD938X_ADC_GAIN_MDB_PER_CODE;
}

/* DIGITAL_CHIP_ID2 = 0x0d identifies the WCD938x family; dagu's part reports 00 00 0d 01, which is
 * shared by WCD9380/WCD9385. Bytes 0/1/3 are not part of the family test. */
BOOL dagu_wcd938x_chip_id_valid(const UINT8 id[4])
{
    if (!id) {
        return false;
    }
    return (BOOL)(id[2] == 0x0Du);
}

/* TX SWR channel id for ADC1..ADC4 is 0..3 (the `TX SWR_ADCn` pairs in the machine routing and
 * the first column of qcom,tx_swr_ch_map). Anything else is the 0xFF sentinel. */
UINT32 dagu_wcd938x_adc_ch_id(UINT32 adc_idx)
{
    return (adc_idx <= 3u) ? adc_idx : 0xFFu;
}

/* wcd938x_set_swr_clk_rate(): nibble per bank, 9.6 MHz (and the default) is 0x00. */
UINT8 dagu_wcd938x_swr_tx_clk_rate(UINT8 bank, UINT32 rate_hz)
{
    UINT8 code = 0x00u;

    switch (rate_hz) {
    case 600000u:
        code = 0x06u;
        break;
    case 1200000u:
        code = 0x05u;
        break;
    case 2400000u:
        code = 0x03u;
        break;
    case 4800000u:
        code = 0x01u;
        break;
    default:
        code = 0x00u;
        break;
    }
    return bank ? (UINT8)(code << 4) : code;
}

/* wcd938x_tx_channel_config() picks ANA_TX_CH2 for ADC1/ADC2 and ANA_TX_CH4 for ADC3/ADC4, with
 * bit 6 for the even channel and bit 5 for the odd one. */
UINT16 dagu_wcd938x_tx_ch_ctrl_reg(UINT32 adc_idx)
{
    if (adc_idx > 3u) {
        return 0u;
    }
    return (adc_idx < 2u) ? DAGU_WCD938X_ANA_TX_CH2 : DAGU_WCD938X_ANA_TX_CH4;
}

UINT32 dagu_wcd938x_tx_ch_ctrl_mask(UINT32 adc_idx)
{
    if (adc_idx > 3u) {
        return 0u;
    }
    return ((adc_idx & 1u) != 0u) ? 0x20u : 0x40u;
}

/* TX_NEW_AMIC_MUX_CFG: bit 7 = ADC2 INP3, bit 6 = ADC3 INP6, bit 5 = ADC4 INP7, bit 4 = HDR12,
 * bit 3 = HDR34. dagu's map uses INP3 for ADC2 (bit 7 set) and INP4/INP5 for ADC3/ADC4 (index 0,
 * i.e. bit clear); the HDR muxes stay off. */
UINT32 dagu_wcd938x_amic_mux_update_mask(UINT32 prev, UINT32 adc_mask)
{
    UINT32 value = prev & ~0xF8u;
    /* ADC2 is the only dagu ADC whose input mux needs a non-default code (INP3). ADC3 and ADC4
     * stay on INP4 and INP5 (bits 6/5 clear) and are hardwired on the other two ADCs. */
    if ((adc_mask & (1u << 1)) != 0u) {
        value |= 0x80u;
    }
    return value;
}

UINT32 dagu_wcd938x_amic_mux_update(UINT32 prev, UINT32 adc_idx)
{
    if (adc_idx > 3u) {
        return prev;
    }
    return dagu_wcd938x_amic_mux_update_mask(prev, 1u << adc_idx);
}

/* The one ADC table this driver uses. Slave ports/masks and master ports come from
 * fdt.dts:34841 and :34974; si/off1/lane come from tx_frame_params_default[] (kona-port-config.h)
 * indexed by the master port: TX1 = {si 1, off1 1, lane 0} for DP2, TX2 = {si 1, off1 0, lane 1}
 * for DP3. MICBIAS follows dagu's qcom,audio-routing. */
BOOL dagu_wcd938x_adc_route(UINT32 adc_idx, DaguWcdAdcRoute *out)
{
    DaguWcdAdcRoute route = {};

    if (!out || adc_idx > 3u) {
        return false;
    }
    switch (adc_idx) {
    case 0u: /* ADC1 <- AMIC1, hard-wired, MIC BIAS1 */
        route.slave_port = 0u;
        route.ch_mask = 0x01u;
        route.master_port = 2u;
        route.micbias = 1u;
        route.sinterval = 1u;
        route.offset1 = 1u;
        route.mux_bit = 0xFFu;
        route.mux_val = 0u;
        break;
    case 1u: /* ADC2, INP3, MIC BIAS4 (stock DT: AMIC3/AMIC4 -> MICBIAS4) */
        route.slave_port = 0u;
        route.ch_mask = 0x02u;
        route.master_port = 2u;
        route.micbias = 4u;
        route.sinterval = 1u;
        route.offset1 = 1u;
        route.mux_bit = 7u;
        route.mux_val = 1u;
        break;
    case 2u: /* ADC3, INP4, MIC BIAS4 */
        route.slave_port = 1u;
        route.ch_mask = 0x01u;
        route.master_port = 3u;
        route.micbias = 4u;
        route.sinterval = 1u;
        route.offset1 = 0u;
        route.lane_ctrl = 1u;
        route.mux_bit = 6u;
        route.mux_val = 0u;
        break;
    default: /* ADC4, INP5, MIC BIAS3 */
        route.slave_port = 1u;
        route.ch_mask = 0x02u;
        route.master_port = 3u;
        route.micbias = 3u;
        route.sinterval = 1u;
        route.offset1 = 0u;
        route.lane_ctrl = 1u;
        route.mux_bit = 5u;
        route.mux_val = 0u;
        break;
    }
    route.offset2 = 0u;
    *out = route;
    return true;
}

/* Merge a set of ADC routes into the unique slave/master data-port entries the hardware
 * programs. Two ADCs on one port (ADC1/ADC2 on slave port 0 + master DP2, ADC3/ADC4 on slave
 * port 1 + master DP3) only differ by channel mask; the frame parameters of the shared port are
 * identical (fdt.dts:34841 and kona-port-config.h tx_frame_params_default). */
BOOL dagu_wcd938x_adc_plan(UINT32 adc_mask, DaguWcdAdcPlan *out)
{
    if (!out || adc_mask == 0u || (adc_mask & ~0x0Fu) != 0u) {
        return false;
    }

    DaguWcdAdcPlan plan = {};

    plan.adc_mask = adc_mask;
    for (UINT32 adc = 0u; adc < 4u; ++adc) {
        if ((adc_mask & (1u << adc)) == 0u) continue;
        DaguWcdAdcRoute route = {};
        if (!dagu_wcd938x_adc_route(adc, &route)) {
            return false;
        }

        BOOL merged = false;
        for (UINT32 i = 0u; i < plan.slave_count; ++i) {
            if (plan.slave[i].slave_port != route.slave_port) continue;
            plan.slave[i].ch_mask |= route.ch_mask;
            merged = true;
            break;
        }
        if (!merged) {
            DaguWcdSlavePortPlan *slave = &plan.slave[plan.slave_count++];
            slave->slave_port = route.slave_port;
            slave->ch_mask = route.ch_mask;
            slave->sinterval = route.sinterval;
            slave->offset1 = route.offset1;
            slave->offset2 = route.offset2;
            slave->lane_ctrl = route.lane_ctrl;
        }

        merged = false;
        for (UINT32 i = 0u; i < plan.master_count; ++i) {
            if (plan.master[i].master_port != route.master_port) continue;
            plan.master[i].ch_mask |= route.ch_mask;
            merged = true;
            break;
        }
        if (!merged) {
            DaguWcdMasterPortPlan *master = &plan.master[plan.master_count++];
            master->master_port = route.master_port;
            master->ch_mask = route.ch_mask;
            master->sinterval = route.sinterval;
            master->offset1 = route.offset1;
            master->offset2 = route.offset2;
            master->lane_ctrl = route.lane_ctrl;
        }

        if (route.micbias >= 1u && route.micbias <= 4u) {
            plan.micbias_mask |= (UINT8)(1u << (route.micbias - 1u));
        }
    }

    *out = plan;
    return true;
}

UINT32 dagu_wcd938x_master_dp_ctrl(UINT32 ch_mask, UINT32 sinterval, UINT32 offset1,
                                   UINT32 offset2)
{
    return ((ch_mask & 0xFFu) << DAGU_SWRM_DP_EN_CHAN_SHIFT) |
           ((offset2 & 0xFFu) << DAGU_SWRM_DP_OFFSET2_SHIFT) |
           ((offset1 & 0xFFu) << DAGU_SWRM_DP_OFFSET1_SHIFT) | (sinterval & 0xFFu);
}

UINT32 dagu_wcd938x_build_dp_writes(UINT32 adc_mask, UINT32 bank, DaguWcdDpWrite *out,
                                    UINT32 max)
{
    if (!out || max == 0u) return 0u;

    DaguWcdAdcPlan plan = {};
    if (!dagu_wcd938x_adc_plan(adc_mask, &plan)) return 0u;

    const UINT32 need = plan.slave_count * 5u + plan.master_count * 3u;
    if (plan.slave_count == 0u || plan.master_count == 0u || need > max) return 0u;

    UINT32 count = 0u;
    for (UINT32 i = 0u; i < plan.slave_count; ++i) {
        const DaguWcdSlavePortPlan *slave = &plan.slave[i];
        out[count].is_master = false;
        out[count].addr = DAGU_SWRS_DP_CHANNEL_ENABLE_BANK(slave->slave_port, bank);
        out[count].value = slave->ch_mask;
        ++count;
        out[count].is_master = false;
        out[count].addr = DAGU_SWRS_DP_SAMPLE_CONTROL_1_BANK(slave->slave_port, bank);
        out[count].value = slave->sinterval;
        ++count;
        out[count].is_master = false;
        out[count].addr = DAGU_SWRS_DP_OFFSET_CONTROL_1_BANK(slave->slave_port, bank);
        out[count].value = slave->offset1;
        ++count;
        out[count].is_master = false;
        out[count].addr = DAGU_SWRS_DP_OFFSET_CONTROL_2_BANK(slave->slave_port, bank);
        out[count].value = slave->offset2;
        ++count;
        out[count].is_master = false;
        out[count].addr = DAGU_SWRS_DP_LANE_CONTROL_BANK(slave->slave_port, bank);
        out[count].value = slave->lane_ctrl;
        ++count;
    }
    for (UINT32 i = 0u; i < plan.master_count; ++i) {
        const DaguWcdMasterPortPlan *master = &plan.master[i];
        out[count].is_master = true;
        out[count].addr = DAGU_SWRM_DP_PORT_CTRL_BANK(master->master_port, bank);
        out[count].value = dagu_wcd938x_master_dp_ctrl(master->ch_mask, master->sinterval,
                                                       master->offset1, master->offset2);
        ++count;
        out[count].is_master = true;
        out[count].addr = DAGU_SWRM_DP_PORT_CTRL_2_BANK(master->master_port, bank);
        out[count].value = master->lane_ctrl;
        ++count;
        out[count].is_master = true;
        out[count].addr = DAGU_SWRM_DP_PORT_HCTRL_BANK(master->master_port, bank);
        out[count].value = 0xF0u;
        ++count;
    }
    return count;
}

/* ============================================================================================
 * Kernel driver
 * ========================================================================================== */
#if defined(KERNEL) || defined(DAGU_AUDIO_KERNEL)

#include "debug/DebugUtil.h"

#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/clock.h>
#include <mach/mach_time.h>

namespace {

/* Board windows. The caller already owns tx_macro (0x03220000) and lpi_tlmm (0x033C0000). */
constexpr UINT32 kSwr2Phys = 0x03230000u;
constexpr UINT32 kSwr2Bytes = 0x2000u;
constexpr UINT32 kSwr2MclkHz = DAGU_SWR_MCLK_HZ;
constexpr UINT32 kTlmmSouthGpio32Phys = 0x0F500000u + 32u * 0x1000u; /* 0x0F520000 */
constexpr UINT32 kTlmmGpioBytes = 0x1000u;
constexpr UINT32 kLpiSlewPhys = 0x0355A000u;
constexpr UINT32 kLpiSlewBytes = 0x1000u;
constexpr UINT32 kTxMacroSwrControl = 0x0008u;
constexpr UINT32 kTxMacroSwrTopCtl = 0x0088u;
/* TLMM South per-GPIO words (package/_Qcom/pinctrl/QcomTlmm.h). CTL: pull 1:0, func 5:2,
 * drive 8:6 (code mA/2-1), OE 9. IO: bit 0 in, bit 1 out. */
constexpr UINT32 kTlmmCtl = 0x0000u;
constexpr UINT32 kTlmmIo = 0x0004u;
constexpr UINT32 kTlmmCtrlOut16mA = 0x03C0u; /* func 0, 16 mA, output enable, no pull */
constexpr UINT32 kTlmmFuncShift = 2u;
constexpr UINT32 kTlmmIoOutHigh = 0x0002u;

/* wcd938x_reset_active uses function "func2" on GPIO 32 (fdt.dts, wcd938x_reset_active); plain
 * GPIO 0 is tried first because it needs no pinmux cooperation. */
constexpr UINT32 kWcdResetFuncGpio = 0u;
constexpr UINT32 kWcdResetFuncDt = 2u;

/* LPI TLMM CTL words for the TX SoundWire pads. The vendor's `tx_swr_*_active` nodes
 * (fdt.dts:36605-36683) ask for function 1 (0x04), 2 mA (drive code 0), `slew-rate = <1>` and:
 *   CLK (GPIO 0)        bias-disable  -> 0x0004
 *   DATA1/DATA2 (1, 2)  bias-bus-hold -> 0x0006
 * OE (0x200, pinctrl-lpi.c:52) must stay CLEAR: these are LPI PHY pins whose direction is owned
 * by the block itself, and asserting OE on the bidirectional data lines blocks slave attach.
 * Address of GPIO n is n * 0x1000 because of qcom,lpi-offset-tbl. */
constexpr UINT32 kLpiClkCtl = 0x0004u;
constexpr UINT32 kLpiDataCtl = 0x0006u;
constexpr UINT32 kLpiGpio0 = 0x0000u;
constexpr UINT32 kLpiGpio1 = 0x1000u;
constexpr UINT32 kLpiGpio2 = 0x2000u;
constexpr UINT32 kLpiSlewWord = 0x0000u;
constexpr UINT32 kLpiSlewGpio0Bit = 0x00000001u; /* qcom,lpi-slew-offset-tbl: gpio0 -> 0 */
constexpr UINT32 kLpiSlewGpio1Bit = 0x00000004u; /* gpio1 -> 2, two bits wide */
constexpr UINT32 kLpiSlewGpio2Bit = 0x00000010u; /* gpio2 -> 4, two bits wide */

/* Frame shapes: init is 50 x 2 (ssp 48), a live TX port needs 50 x 16 (ssp 6). */
constexpr UINT32 kFrameRows = DAGU_SWR_ROW_50;
constexpr UINT32 kFrameColsMin = DAGU_SWR_COL_02;
constexpr UINT32 kFrameColsMax = DAGU_SWR_COL_16;
/* swrm_get_clk_div(mclk_freq, bus_clk_freq) with mclk == bus == 9.6 MHz is clk_div == 1,
 * which the vendor maps through `case 1: default:` to 0 (swr-mstr-ctrl.c:108-142). The
 * divider field is written, not ORed, so a 1 here would put bit 8 into the live frame word. */
constexpr UINT32 kMasterFrameClkDiv = DAGU_SWRM_FRAME_CLK_DIV_1TO1;

struct Window {
    IOMemoryMap *map;
    volatile UINT8 *va;
};

Window gSwr2 = {};
Window gRst32 = {};
Window gSlew = {};

DaguWcdProbeState gState = {};
BOOL gSwrReady = false;
UINT8 gRcmdId = 0u;
UINT8 gWcmdId = 0u;
UINT32 gWrFifoDepth = 0u;

IOLock *gLock = nullptr;
volatile UINT32 gLockState = 0u; /* 0 = not yet, 1 = allocating, 2 = ready, 3 = failed */
volatile UINT32 gLockWarned = 0u;

BOOL mapWindow(Window *window, UINT64 base, UINT64 bytes)
{
    if (!window) return false;
    if (window->map) {
        window->map->release();
        window->map = nullptr;
    }
    window->va = nullptr;
    /* IOKit signature: IOPhysicalAddress / IOByteCount are IOKit's own types. */
    IOMemoryDescriptor *memory = IOMemoryDescriptor::withPhysicalAddress(
        (IOPhysicalAddress)base, (IOByteCount)bytes, kIODirectionNone);
    if (!memory) return false;
    window->map = memory->map(kIOMapAnywhere | kIOMapInhibitCache);
    memory->release();
    window->va = window->map
                     ? reinterpret_cast<volatile UINT8 *>(window->map->getVirtualAddress())
                     : nullptr;
    return window->va != nullptr;
}

/* The shared raw-VA accessor is the one store; the barrier after it is kept because this block
 * must not reorder the next access (the same contract DaguAudioMic.cpp documents). */
UINT32 rd32(volatile UINT8 *base, UINT32 offset)
{
    return daguMmioVaRd32(base, offset);
}

VOID wr32(volatile UINT8 *base, UINT32 offset, UINT32 value)
{
    daguMmioVaWr32(base, offset, value);
    daguMmioBarrierFull();
}

/* swr_master_bulk_write() spaces master writes by ~50 us so the block never sees back-to-back
 * updates without settling. */
VOID wrMaster(UINT32 offset, UINT32 value)
{
    wr32(gSwr2.va, offset, value);
    IODelay(50u);
}

VOID lockDriver(VOID)
{
    for (;;) {
        const UINT32 state = __atomic_load_n(&gLockState, __ATOMIC_ACQUIRE);
        if (state == 2u) {
            IOLockLock(gLock);
            return;
        }
        if (state == 3u) {
            if (__atomic_exchange_n(&gLockWarned, 1u, __ATOMIC_ACQ_REL) == 0u) {
                LOG_ERROR(TAG_AUDIO, AUDIO_DMIC, "wcd: IOLockAlloc failed, driver unguarded\n");
            }
            return;
        }
        if (state == 0u) {
            UINT32 expected = 0u;
            if (__atomic_compare_exchange_n(&gLockState, &expected, 1u, false,
                                            __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                IOLock *fresh = IOLockAlloc();
                gLock = fresh;
                __atomic_store_n(&gLockState, fresh ? 2u : 3u, __ATOMIC_RELEASE);
            }
            continue;
        }
        IOSleep(1u);
    }
}

VOID unlockDriver(VOID)
{
    if (gLock) IOLockUnlock(gLock);
}

/* ---- command FIFO (swrm_cmd_fifo_wr_cmd / swrm_cmd_fifo_rd_cmd) ---------------------------- */

/* The vendor increments the 4-bit command id before every command; broadcast keeps 0xF. */
UINT8 nextCmdId(UINT8 *id)
{
    if (*id != DAGU_SWRM_BROADCAST_CMD_ID) {
        if (*id < 14u) {
            *id = (UINT8)(*id + 1u);
        } else {
            *id = 0u;
        }
    }
    return *id;
}

BOOL waitWrFifoAvail(VOID)
{
    for (UINT32 i = 0u; i < 30u; ++i) {
        const UINT32 count = (rd32(gSwr2.va, DAGU_SWRM_CMD_FIFO_STATUS) & 0x00001F00u) >> 8;
        if (gWrFifoDepth == 0u || count < gWrFifoDepth) {
            return true;
        }
        IODelay(500u);
    }
    return false;
}

BOOL issueCmd(UINT8 data, UINT8 dev, UINT8 cmdId, UINT16 reg)
{
    if (!gSwr2.va || !waitWrFifoAvail()) {
        return false;
    }
    wr32(gSwr2.va, DAGU_SWRM_CMD_FIFO_WR_CMD, dagu_swrm_pack_cmd(data, dev, cmdId, reg));
    IODelay(250u);
    return true;
}

BOOL codecWrite(UINT16 reg, UINT8 value)
{
    const UINT8 id = nextCmdId(&gWcmdId);
    return issueCmd(value, gState.dev_num, id, reg);
}
BOOL broadcastWrite(UINT16 reg, UINT8 value)
{
    return issueCmd(value, DAGU_SWRM_BROADCAST_DEV, DAGU_SWRM_BROADCAST_CMD_ID, reg);
}

/* Register 0xF with a NORMAL command id: swrm_copy_data_port_config() addresses the host clock
 * divider and other SCP group writes this way (dev 0xF, not the 0xF broadcast command id). */
BOOL groupWrite(UINT16 reg, UINT8 value)
{
    const UINT8 id = nextCmdId(&gWcmdId);
    return issueCmd(value, DAGU_SWRM_BROADCAST_DEV, id, reg);
}

BOOL codecRead(UINT16 reg, UINT8 *out)
{
    if (!gSwr2.va || !out) {
        return false;
    }
    const UINT8 id = nextCmdId(&gRcmdId);
    /* The read command's data byte carries the transfer length (swrm_get_packed_reg_val). */
    const UINT32 packed = dagu_swrm_pack_cmd(1u, gState.dev_num, id, reg);

    if (!waitWrFifoAvail()) {
        return false;
    }
    IODelay(100u);
    wr32(gSwr2.va, DAGU_SWRM_CMD_FIFO_RD_CMD, packed);
    IODelay(250u);

    BOOL available = false;
    for (UINT32 i = 0u; i < 30u; ++i) {
        if (((rd32(gSwr2.va, DAGU_SWRM_CMD_FIFO_STATUS) & 0x001F0000u) >> 16) != 0u) {
            available = true;
            break;
        }
        IODelay(500u);
    }
    if (!available) {
        wr32(gSwr2.va, DAGU_SWRM_CMD_FIFO_CMD, 0x1u);
        wr32(gSwr2.va, DAGU_SWRM_CMD_FIFO_RD_CMD, packed);
        IODelay(250u);
    }
    for (UINT32 attempt = 0u; attempt < 3u; ++attempt) {
        const UINT32 value = rd32(gSwr2.va, DAGU_SWRM_CMD_FIFO_RD_FIFO);
        if (((value >> 8) & 0x0Fu) == (UINT32)id) {
            *out = (UINT8)(value & 0xFFu);
            return true;
        }
        IODelay(500u);
        if (attempt == 2u) {
            wr32(gSwr2.va, DAGU_SWRM_CMD_FIFO_CMD, 0x1u);
            wr32(gSwr2.va, DAGU_SWRM_CMD_FIFO_RD_CMD, packed);
            IODelay(250u);
        }
    }
    return false;
}

BOOL codecUpdate(UINT16 reg, UINT8 mask, UINT8 value)
{
    UINT8 previous = 0u;
    if (!codecRead(reg, &previous)) {
        return false;
    }
    return codecWrite(reg, (UINT8)dagu_swcd_update_bits(previous, mask, value));
}

/* ---- LPI TLMM / master / enumeration ------------------------------------------------------- */

VOID programLpiSlew(VOID)
{
    if (!mapWindow(&gSlew, kLpiSlewPhys, kLpiSlewBytes)) {
        LOG_DEBUG(TAG_AUDIO, AUDIO_DMIC, "wcd: slew window unavailable, keeping reset values\n");
        return;
    }
    const UINT32 bits = kLpiSlewGpio0Bit | kLpiSlewGpio1Bit | kLpiSlewGpio2Bit;
    wr32(gSlew.va, kLpiSlewWord, rd32(gSlew.va, kLpiSlewWord) | bits);
    LOG_DEBUG(TAG_AUDIO, AUDIO_DMIC, "wcd: lpi slew=0x%x\n",
              (unsigned)rd32(gSlew.va, kLpiSlewWord));
}

/* TLMM South GPIO 32: CTL = 0x3C0 for plain GPIO, 0x3C8 for the DT's func2; the output value is
 * IO bit 1, so "0x3C0 low" is (CTL 0x3C0, IO 0x0) and "0x3C2 high" is (CTL 0x3C0, IO 0x2). */
BOOL resetPulse(UINT32 func)
{
    if (!gRst32.va) {
        return false;
    }
    const UINT32 ctl = kTlmmCtrlOut16mA | ((func & 0x0Fu) << kTlmmFuncShift);
    wr32(gRst32.va, kTlmmCtl, ctl);
    wr32(gRst32.va, kTlmmIo, 0x0u); /* reset asserted (active low) */
    IODelay(2000u);
    wr32(gRst32.va, kTlmmIo, kTlmmIoOutHigh); /* release */
    IOSleep(10u);                            /* the vendor's SSR_UP waits 10 ms */
    LOG_DEBUG(TAG_AUDIO, AUDIO_DMIC, "wcd: reset pulse func=%u ctl=0x%x io=0x2\n",
              (unsigned)func, (unsigned)ctl);
    return true;
}

/* swrm_master_init() from swr-mstr-ctrl.c:2430-2528, with the v1.5.1 tail. */
INT32 masterInit(VOID)
{
    wr32(gSwr2.va, DAGU_SWRM_COMP_SW_RESET, 0x1u);
    IODelay(50u);
    wr32(gSwr2.va, DAGU_SWRM_COMP_SW_RESET, 0x1u);
    IODelay(1000u);

    gRcmdId = 0u;
    gWcmdId = 0u;
    gWrFifoDepth = 0u;

    const UINT32 params = rd32(gSwr2.va, DAGU_SWRM_COMP_PARAMS);
    gWrFifoDepth = (params >> 10) & 0x1Fu;

    /* SW reset wipes the frame; the first bank is 50 rows x 2 columns at 4 kHz. */
    const UINT32 sspPeriod = dagu_swrm_ssp_period(kSwr2MclkHz, kFrameRows, kFrameColsMin,
                                                  DAGU_SWR_FRAME_SYNC_HZ);
    wrMaster(DAGU_SWRM_MCP_FRAME_CTRL_BANK(0u),
             dagu_swrm_frame_ctrl(DAGU_SWR_ROW_50_CODE, DAGU_SWRS_MIN_COL_CODE,
                                  (UINT8)sspPeriod));

    wrMaster(DAGU_SWRM_ENUMERATOR_CFG, 0x1u); /* auto enumeration */

    UINT32 value = rd32(gSwr2.va, DAGU_SWRM_MCP_CFG);
    value = (value & ~0x003E0000u) | (DAGU_SWRM_NO_PINGS << 17);
    wrMaster(DAGU_SWRM_MCP_CFG, value);

    wrMaster(DAGU_SWRM_CMD_FIFO_CFG, DAGU_SWRM_CMD_RETRY);
    wrMaster(DAGU_SWRM_MCP_BUS_CTRL, 0x2u); /* clock start */
    wrMaster(DAGU_SWRM_COMP_CFG_ADDR, 0x02u); /* IRQ pulse */
    wrMaster(DAGU_SWRM_INTERRUPT_CLEAR, 0xFFFFFFFFu);
    wrMaster(DAGU_SWRM_INTERRUPT_MASK, DAGU_SWRM_INTR_STATUS_MASK);
    wrMaster(DAGU_SWRM_CPU_INTERRUPT_EN, DAGU_SWRM_INTR_STATUS_MASK);
    wrMaster(DAGU_SWRM_COMP_CFG_ADDR, 0x03u);
    IODelay(100u);

    /* swr2 is `qcom,swr-master-version = <0x1050001>`, so the vendor sets CMD_FIFO_CFG bit 31
     * ("continue on command ignore"). */
    wrMaster(DAGU_SWRM_CMD_FIFO_CFG,
             rd32(gSwr2.va, DAGU_SWRM_CMD_FIFO_CFG) | DAGU_SWRM_CMD_FIFO_CFG_IGNORE_CMD);
    IODelay(100u);

    gSwrReady = true;
    LOG_DEBUG(TAG_AUDIO, AUDIO_DMIC, "wcd: swr2 init ssp=%u fifo=%u params=0x%x\n",
              (unsigned)sspPeriod, (unsigned)gWrFifoDepth, (unsigned)params);
    return DaguWcdOk;
}

VOID recordSlave(UINT32 dev, UINT64 id, UINT32 slvStatus, UINT32 irqStatus)
{
    gState.slave_found = true;
    gState.dev_num = (UINT8)dev;
    gState.slave_id_lo = (UINT32)(id & 0xFFFFFFFFull);
    gState.slave_id_hi = (UINT32)(id >> 32);
    gState.slv_status = slvStatus;
    gState.irq_status = irqStatus;
}

/* Polls SWRM_MCP_SLV_STATUS for an attached slave (status 1 = attached, 2 = alert) and reads its
 * 48-bit enumerator id. Prefers wcd938x-tx-slave (0x0D 0x1170223), accepts any non-zero id. On
 * timeout the wait's whole IRQ history plus the raw MCP/enumerator state are snapshotted into
 * gState so `audio.wcd` can say why the slave never answered. */
BOOL waitForSlave(UINT32 timeoutMs)
{
    UINT32 elapsed = 0u;
    UINT32 seenIrq = 0u;

    while (elapsed <= timeoutMs) {
        const UINT32 irqStatus = rd32(gSwr2.va, DAGU_SWRM_INTERRUPT_STATUS);
        seenIrq |= irqStatus;
        if (irqStatus != 0u) {
            wr32(gSwr2.va, DAGU_SWRM_INTERRUPT_CLEAR, irqStatus);
        }
        const UINT32 slvStatus = rd32(gSwr2.va, DAGU_SWRM_MCP_SLV_STATUS);
        UINT32 fallbackDev = 0u;
        UINT64 fallbackId = 0ull;

        for (UINT32 dev = 1u; dev <= 11u; ++dev) {
            const UINT32 status = (slvStatus >> (dev * 2u)) & 0x3u;
            if (status != 1u && status != 2u) {
                continue;
            }
            const UINT64 id =
                (((UINT64)rd32(gSwr2.va, DAGU_SWRM_ENUMERATOR_SLAVE_DEV_ID_2(dev)) << 32) |
                 (UINT64)rd32(gSwr2.va, DAGU_SWRM_ENUMERATOR_SLAVE_DEV_ID_1(dev))) &
                DAGU_SWRM_DEV_ID_MASK;
            if (id == 0ull) {
                continue;
            }
            if (id == DAGU_WCD938X_TX_SLAVE_ID) {
                recordSlave(dev, id, slvStatus, irqStatus);
                return true;
            }
            if (fallbackDev == 0u) {
                fallbackDev = dev;
                fallbackId = id;
            }
        }
        if (fallbackDev != 0u) {
            recordSlave(fallbackDev, fallbackId, slvStatus, irqStatus);
            return true;
        }
        IOSleep(5u);
        elapsed += 5u;
    }

    /* No slave: keep the evidence. Device-1's enumerator ID is read even when slv_status is 0 so
     * a latched-but-not-attached slave still shows its identity. */
    gState.irq_status = seenIrq;
    gState.mcp_status = rd32(gSwr2.va, DAGU_SWRM_MCP_STATUS);
    gState.slv_status = rd32(gSwr2.va, DAGU_SWRM_MCP_SLV_STATUS);
    gState.slave_id_lo = rd32(gSwr2.va, DAGU_SWRM_ENUMERATOR_SLAVE_DEV_ID_1(1u));
    gState.slave_id_hi = rd32(gSwr2.va, DAGU_SWRM_ENUMERATOR_SLAVE_DEV_ID_2(1u));
    LOG_DEBUG(TAG_AUDIO, AUDIO_DMIC,
              "wcd: no slave irq=0x%x mcp=0x%x slv=0x%x id=0x%x%08x\n",
              (unsigned)gState.irq_status, (unsigned)gState.mcp_status,
              (unsigned)gState.slv_status, (unsigned)gState.slave_id_hi,
              (unsigned)gState.slave_id_lo);
    return false;
}

/* ---- WCD938x ------------------------------------------------------------------------------ */

/* The 21 update_bits calls (plus the EFUSE read) of wcd938x_init_reg(), wcd938x.c:217-290. */
INT32 runInitReg(VOID)
{
    if (!codecUpdate(DAGU_WCD938X_SLEEP_CTL, 0x0Eu, 0x0Eu)) return DaguWcdCodec;
    if (!codecUpdate(DAGU_WCD938X_SLEEP_CTL, 0x80u, 0x80u)) return DaguWcdCodec;
    IODelay(1000u);
    if (!codecUpdate(DAGU_WCD938X_SLEEP_CTL, 0x40u, 0x40u)) return DaguWcdCodec;
    IODelay(1000u);
    if (!codecUpdate(DAGU_WCD938X_LDORXTX_CONFIG, 0x10u, 0x00u)) return DaguWcdCodec;
    if (!codecUpdate(DAGU_WCD938X_BIAS_VBG_FINE_ADJ, 0xF0u, 0x80u)) return DaguWcdCodec;
    if (!codecUpdate(DAGU_WCD938X_ANA_BIAS, 0x80u, 0x80u)) return DaguWcdCodec;
    if (!codecUpdate(DAGU_WCD938X_ANA_BIAS, 0x40u, 0x40u)) return DaguWcdCodec;
    IOSleep(10u);
    if (!codecUpdate(DAGU_WCD938X_ANA_BIAS, 0x40u, 0x00u)) return DaguWcdCodec;
    if (!codecUpdate(DAGU_WCD938X_HPH_NEW_INT_RDAC_GAIN_CTL, 0xF0u, 0x00u)) return DaguWcdCodec;
    if (!codecUpdate(DAGU_WCD938X_HPH_NEW_INT_RDAC_HD2_CTL_L, 0x1Fu, 0x15u)) return DaguWcdCodec;
    if (!codecUpdate(DAGU_WCD938X_HPH_NEW_INT_RDAC_HD2_CTL_R, 0x1Fu, 0x15u)) return DaguWcdCodec;
    if (!codecUpdate(DAGU_WCD938X_HPH_REFBUFF_UHQA_CTL, 0xC0u, 0x80u)) return DaguWcdCodec;
    if (!codecUpdate(DAGU_WCD938X_DIGITAL_CDC_DMIC_CTL, 0x02u, 0x02u)) return DaguWcdCodec;
    if (!codecUpdate(DAGU_WCD938X_TXFE_ICTRL_STG2CASC_ULP, 0xFFu, 0x14u)) return DaguWcdCodec;
    if (!codecUpdate(DAGU_WCD938X_TXFE_ICTRL_STG2MAIN_ULP, 0x1Fu, 0x08u)) return DaguWcdCodec;
    if (!codecUpdate(DAGU_WCD938X_DIGITAL_TX_REQ_FB_CTL_0, 0xFFu, 0x55u)) return DaguWcdCodec;
    if (!codecUpdate(DAGU_WCD938X_DIGITAL_TX_REQ_FB_CTL_1, 0xFFu, 0x44u)) return DaguWcdCodec;
    if (!codecUpdate(DAGU_WCD938X_DIGITAL_TX_REQ_FB_CTL_2, 0xFFu, 0x11u)) return DaguWcdCodec;
    if (!codecUpdate(DAGU_WCD938X_DIGITAL_TX_REQ_FB_CTL_3, 0xFFu, 0x00u)) return DaguWcdCodec;
    if (!codecUpdate(DAGU_WCD938X_DIGITAL_TX_REQ_FB_CTL_4, 0xFFu, 0x00u)) return DaguWcdCodec;
    if (!codecUpdate(DAGU_WCD938X_MICB1_TEST_CTL_1, 0xE0u, 0xE0u)) return DaguWcdCodec;
    if (!codecUpdate(DAGU_WCD938X_MICB2_TEST_CTL_1, 0xE0u, 0xE0u)) return DaguWcdCodec;
    if (!codecUpdate(DAGU_WCD938X_MICB3_TEST_CTL_1, 0xE0u, 0xE0u)) return DaguWcdCodec;
    if (!codecUpdate(DAGU_WCD938X_MICB4_TEST_CTL_1, 0xE0u, 0xE0u)) return DaguWcdCodec;
    if (!codecUpdate(DAGU_WCD938X_TX_3_4_TEST_BLK_EN2, 0x01u, 0x00u)) return DaguWcdCodec;

    UINT8 efuse = 0u;
    if (!codecRead(DAGU_WCD938X_DIGITAL_EFUSE_REG_30, &efuse)) return DaguWcdFifo;
    if (!codecUpdate(DAGU_WCD938X_SLEEP_CTL, 0x0Eu,
                     (UINT8)((efuse & 0x07u) << 1))) return DaguWcdCodec;

    if (!codecUpdate(DAGU_WCD938X_HPH_SURGE_HPHLR_SURGE_EN, 0xC0u, 0xC0u)) return DaguWcdCodec;
    return DaguWcdOk;
}

/* MICBIAS enable block, wcd938x.c:1912-1950 (MICB_ENABLE). Pull-up is only used by the MBHC
 * accessory path and is not needed for the analog MEMS mics. `micbias_mask` bit 0..3 selects
 * MICBIAS1..MICBIAS4; the dual-mic pair enables MICBIAS1 (AMIC1) and MICBIAS3 (AMIC5) together,
 * and each of the four rails is always trimmed to 2750 mV. */
INT32 enableMicbiasLocked(UINT32 micbias_mask)
{
    static const UINT16 kMicbRegs[4] = {
        DAGU_WCD938X_ANA_MICB1, DAGU_WCD938X_ANA_MICB2, DAGU_WCD938X_ANA_MICB3,
        DAGU_WCD938X_ANA_MICB4,
    };
    static const UINT16 kMicbTest2[4] = {
        DAGU_WCD938X_MICB1_TEST_CTL_2, DAGU_WCD938X_MICB2_TEST_CTL_2,
        DAGU_WCD938X_MICB3_TEST_CTL_2, DAGU_WCD938X_MICB4_TEST_CTL_2,
    };
    const UINT8 vout = dagu_wcd938x_micbias_vout_code(DAGU_WCD938X_MICBIAS_MV);

    if (micbias_mask == 0u || (micbias_mask & ~0x0Fu) != 0u) {
        return DaguWcdArgument;
    }
    for (UINT32 i = 0u; i < 4u; ++i) {
        if (!codecUpdate(kMicbRegs[i], 0x3Fu, vout)) return DaguWcdCodec;
    }
    if (!codecUpdate(DAGU_WCD938X_DIGITAL_CDC_DIG_CLK_CTL, 0xF0u, 0xF0u)) return DaguWcdCodec;
    if (!codecUpdate(DAGU_WCD938X_DIGITAL_CDC_ANA_CLK_CTL, 0x10u, 0x10u)) return DaguWcdCodec;
    if (!codecUpdate(DAGU_WCD938X_DIGITAL_CDC_ANA_TX_CLK_CTL, 0x01u, 0x01u)) return DaguWcdCodec;
    for (UINT32 i = 0u; i < 4u; ++i) {
        if (!codecUpdate(kMicbTest2[i], 0x01u, 0x01u)) return DaguWcdCodec;
    }
    for (UINT32 i = 0u; i < 4u; ++i) {
        if ((micbias_mask & (1u << i)) == 0u) continue;
        if (!codecUpdate(kMicbRegs[i], 0xC0u, 0x40u)) return DaguWcdCodec;
    }
    IODelay(1000u);
    return DaguWcdOk;
}

INT32 disableMicbiasLocked(UINT32 micbias_mask)
{
    static const UINT16 kMicbRegs[4] = {
        DAGU_WCD938X_ANA_MICB1, DAGU_WCD938X_ANA_MICB2, DAGU_WCD938X_ANA_MICB3,
        DAGU_WCD938X_ANA_MICB4,
    };
    if (micbias_mask == 0u || (micbias_mask & ~0x0Fu) != 0u) {
        return DaguWcdArgument;
    }
    for (UINT32 i = 0u; i < 4u; ++i) {
        if ((micbias_mask & (1u << i)) == 0u) continue;
        if (!codecUpdate(kMicbRegs[i], 0xC0u, 0x00u)) return DaguWcdCodec;
    }
    return DaguWcdOk;
}

/* Applies one generated data-port sequence. Slave entries are codec register writes over the
 * command FIFO, master entries are swr2 MMIO words. */
INT32 applyDpWritesLocked(const DaguWcdDpWrite *writes, UINT32 count)
{
    if (!writes) return DaguWcdArgument;
    for (UINT32 i = 0u; i < count; ++i) {
        if (writes[i].is_master) {
            wrMaster(writes[i].addr, writes[i].value);
        } else if (!codecWrite((UINT16)writes[i].addr, (UINT8)writes[i].value)) {
            return DaguWcdCodec;
        }
    }
    return DaguWcdOk;
}

/* Programs every slave/master data port of a (possibly dual-mic) ADC plan on `bank`, then the
 * broadcast frame switch. Mirrors swrm_copy_data_port_config() + enable_bank_switch().
 *
 * Once the switch has landed (MCP_STATUS reports `bank`) the same sequence is replayed onto
 * `bank ^ 1` (swr-mstr-ctrl.c:1548-1551) so the next bank switch finds a complete port in both
 * banks. The mirror is plain slave/master writes -- there is no second broadcast. */
INT32 programPortsLocked(const DaguWcdAdcPlan &plan, UINT32 bank)
{
    DaguWcdDpWrite writes[32];

    if (!groupWrite(DAGU_SWRS_SCP_HOST_CLK_DIV2_CTL_BANK(bank), 0x01u)) return DaguWcdFifo;
    UINT32 count = dagu_wcd938x_build_dp_writes(plan.adc_mask, bank, writes, 32u);
    if (count == 0u) return DaguWcdArgument;
    INT32 rc = applyDpWritesLocked(writes, count);
    if (rc != DaguWcdOk) {
        return rc;
    }

    /* 16 columns while a port is live. The clock divider comes from kMasterFrameClkDiv (0 for
     * mclk == bus == 9.6 MHz), so this word reads 0x0005000F. */
    const UINT32 sspPeriod = dagu_swrm_ssp_period(kSwr2MclkHz, kFrameRows, kFrameColsMax,
                                                  DAGU_SWR_FRAME_SYNC_HZ);
    wrMaster(DAGU_SWRM_MCP_FRAME_CTRL_BANK(bank),
             dagu_swrm_frame_ctrl_live(DAGU_SWR_ROW_50_CODE, DAGU_SWRS_MAX_COL_CODE,
                                       (UINT8)sspPeriod, kMasterFrameClkDiv));

    /* Broadcast frame-shape switch: SCP_FRAME_CTRL_BANK(bank) = (row << 3) | col. */
    if (!broadcastWrite(DAGU_SWRS_SCP_FRAME_CTRL_BANK(bank),
                        (UINT8)((DAGU_SWR_ROW_50_CODE << 3) | DAGU_SWRS_MAX_COL_CODE))) {
        return DaguWcdFifo;
    }
    IOSleep(10u); /* the vendor waits 10 ms for the MSM broadcast */

    BOOL found = false;
    for (UINT32 i = 0u; i < 20u; ++i) {
        if ((rd32(gSwr2.va, DAGU_SWRM_MCP_STATUS) & 0x1u) == bank) {
            gState.active_bank = bank;
            gState.mcp_status = rd32(gSwr2.va, DAGU_SWRM_MCP_STATUS);
            gState.slv_status = rd32(gSwr2.va, DAGU_SWRM_MCP_SLV_STATUS);
            gState.irq_status = rd32(gSwr2.va, DAGU_SWRM_INTERRUPT_STATUS);
            found = true;
            break;
        }
        IOSleep(1u);
    }
    if (!found) {
        LOG_WARN(TAG_AUDIO, AUDIO_DMIC, "wcd: bank switch to %u did not take (status=0x%x)\n",
                 (unsigned)bank, (unsigned)rd32(gSwr2.va, DAGU_SWRM_MCP_STATUS));
        return DaguWcdBus;
    }

    /* Mirror the same sequence onto the idle bank. */
    const UINT32 mirror = bank ^ 1u;
    count = dagu_wcd938x_build_dp_writes(plan.adc_mask, mirror, writes, 32u);
    if (count == 0u) return DaguWcdArgument;
    return applyDpWritesLocked(writes, count);
}

INT32 disableLocked(VOID)
{
    if (!gState.mic_enabled) {
        return DaguWcdOk;
    }
    const UINT32 bank = (rd32(gSwr2.va, DAGU_SWRM_MCP_STATUS) & 0x1u) ? 0u : 1u;
    const UINT32 activeMask = gState.active_adc_mask;
    DaguWcdAdcPlan plan = {};

    if (dagu_wcd938x_adc_plan(activeMask, &plan)) {
        /* Both banks: the enable mirrored every port onto bank ^ 1, so clearing only the active
         * one would leave a live channel enable behind in the bank the next enable inherits. */
        for (UINT32 i = 0u; i < plan.slave_count; ++i) {
            for (UINT32 b = 0u; b < 2u; ++b) {
                (VOID)codecWrite(
                    DAGU_SWRS_DP_CHANNEL_ENABLE_BANK(plan.slave[i].slave_port, b), 0x00u);
            }
        }
        for (UINT32 i = 0u; i < plan.master_count; ++i) {
            for (UINT32 b = 0u; b < 2u; ++b) {
                wrMaster(DAGU_SWRM_DP_PORT_CTRL_BANK(plan.master[i].master_port, b), 0x0u);
            }
        }
        const UINT32 sspPeriod = dagu_swrm_ssp_period(kSwr2MclkHz, kFrameRows, kFrameColsMin,
                                                      DAGU_SWR_FRAME_SYNC_HZ);
        wrMaster(DAGU_SWRM_MCP_FRAME_CTRL_BANK(bank),
                 dagu_swrm_frame_ctrl_live(DAGU_SWR_ROW_50_CODE, DAGU_SWRS_MIN_COL_CODE,
                                           (UINT8)sspPeriod, kMasterFrameClkDiv));
        (VOID)broadcastWrite(DAGU_SWRS_SCP_FRAME_CTRL_BANK(bank),
                             (UINT8)((DAGU_SWR_ROW_50_CODE << 3) | DAGU_SWRS_MIN_COL_CODE));
        IOSleep(10u);
    }

    /* Power every active ADC down in the order wcd938x_codec_enable_adc() does on POST_PMD. */
    for (UINT32 adc = 0u; adc < 4u; ++adc) {
        if ((activeMask & (1u << adc)) == 0u) continue;
        const UINT16 modeReg = (adc < 2u) ? DAGU_WCD938X_DIGITAL_CDC_TX_ANA_MODE_0_1
                                          : DAGU_WCD938X_DIGITAL_CDC_TX_ANA_MODE_2_3;
        const UINT8 modeMask = ((adc & 1u) != 0u) ? 0xF0u : 0x0Fu;
        (VOID)codecUpdate(modeReg, modeMask, 0x00u);
        (VOID)codecUpdate(DAGU_WCD938X_DIGITAL_CDC_DIG_CLK_CTL, (UINT8)(0x10u << adc), 0x00u);
        (VOID)codecUpdate(dagu_wcd938x_tx_ch_ctrl_reg(adc),
                          (UINT8)dagu_wcd938x_tx_ch_ctrl_mask(adc), 0x00u);
    }
    (VOID)codecUpdate(DAGU_WCD938X_DIGITAL_CDC_ANA_CLK_CTL, 0x08u, 0x00u);
    if (plan.micbias_mask != 0u) {
        (VOID)disableMicbiasLocked(plan.micbias_mask);
    }

    gState.mic_enabled = false;
    gState.active_adc = 0u;
    gState.active_adc_mask = 0u;
    gState.active_gain_code = 0u;
    LOG_INFO(TAG_AUDIO, AUDIO_DMIC, "wcd: mic off (adc_mask=0x%x)\n", (unsigned)activeMask);
    return DaguWcdOk;
}

INT32 enableMaskLocked(UINT32 adc_mask, UINT32 gain_code)
{
    DaguWcdAdcPlan plan = {};

    if (!gState.probed || !gSwrReady) {
        return DaguWcdNotProbed;
    }
    if (!dagu_wcd938x_adc_plan(adc_mask, &plan)) {
        return DaguWcdArgument;
    }
    const UINT8 gain = dagu_wcd938x_adc_gain_code(gain_code);
    if (gState.mic_enabled) {
        const INT32 rc = disableLocked();
        if (rc != DaguWcdOk) {
            return rc;
        }
    }

    /* MICBIAS1..4 to 2750 mV and every selected bias on (dual mic: MICBIAS1 + MICBIAS3). */
    gState.last_stage = DaguWcdStageMicbias;
    INT32 rc = enableMicbiasLocked(plan.micbias_mask);
    if (rc != DaguWcdOk) {
        gState.last_stage = -gState.last_stage;
        return rc;
    }

    /* ADC path: clocks, input mux, TX channel enables, NORMAL mode, 9.6 MHz SWR clock, gain. */
    gState.last_stage = DaguWcdStageAdc;
    if (!codecUpdate(DAGU_WCD938X_DIGITAL_CDC_ANA_CLK_CTL, 0x08u, 0x08u)) return DaguWcdCodec;
    if (!codecUpdate(DAGU_WCD938X_DIGITAL_CDC_ANA_CLK_CTL, 0x10u, 0x10u)) return DaguWcdCodec;

    /* One read-modify-write of TX_NEW_AMIC_MUX_CFG so selecting two ADCs does not clear the
     * other's mux choice: ADC4 keeps INP5, ADC1 is hard-wired, stale ADC2 INP3 bits clear. */
    UINT8 muxPrevious = 0u;
    if (!codecRead(DAGU_WCD938X_TX_NEW_AMIC_MUX_CFG, &muxPrevious)) return DaguWcdFifo;
    if (!codecWrite(DAGU_WCD938X_TX_NEW_AMIC_MUX_CFG,
                    (UINT8)dagu_wcd938x_amic_mux_update_mask(muxPrevious, adc_mask))) {
        return DaguWcdCodec;
    }
    /* NORMAL mode runs the TX SWR clock at 9.6 MHz (code 0x00) on both banks; one write covers
     * every selected ADC. */
    if (!codecWrite(DAGU_WCD938X_DIGITAL_SWR_TX_CLK_RATE,
                    (UINT8)(dagu_wcd938x_swr_tx_clk_rate(0u, kSwr2MclkHz) |
                            dagu_wcd938x_swr_tx_clk_rate(1u, kSwr2MclkHz)))) {
        return DaguWcdCodec;
    }

    for (UINT32 adc = 0u; adc < 4u; ++adc) {
        if ((adc_mask & (1u << adc)) == 0u) continue;

        /* TX hold, part 1 of 2: enable the ADC's TX channel before configuring its mode. */
        if (!codecUpdate(dagu_wcd938x_tx_ch_ctrl_reg(adc),
                         (UINT8)dagu_wcd938x_tx_ch_ctrl_mask(adc),
                         (UINT8)dagu_wcd938x_tx_ch_ctrl_mask(adc))) {
            return DaguWcdCodec;
        }
        /* CDC_REQ_CTL arm (wcd938x.c:1798-1804): raise the request, then drop it, before the DP
         * programming; without it the TX CDC never starts its request engine. */
        if (!codecUpdate(DAGU_WCD938X_DIGITAL_CDC_REQ_CTL, 0x02u, 0x02u)) return DaguWcdCodec;
        if (!codecUpdate(DAGU_WCD938X_DIGITAL_CDC_REQ_CTL, 0x01u, 0x00u)) return DaguWcdCodec;

        const UINT16 modeReg = (adc < 2u) ? DAGU_WCD938X_DIGITAL_CDC_TX_ANA_MODE_0_1
                                          : DAGU_WCD938X_DIGITAL_CDC_TX_ANA_MODE_2_3;
        const UINT8 modeMask = ((adc & 1u) != 0u) ? 0xF0u : 0x0Fu;
        const UINT8 modeValue =
            ((adc & 1u) != 0u) ? (UINT8)(DAGU_WCD938X_ADC_MODE_NORMAL << 4)
                               : DAGU_WCD938X_ADC_MODE_NORMAL;
        if (!codecUpdate(modeReg, modeMask, modeValue)) return DaguWcdCodec;

        if (!codecUpdate(DAGU_WCD938X_DIGITAL_CDC_DIG_CLK_CTL,
                         (UINT8)(0x10u << adc), (UINT8)(0x10u << adc))) {
            return DaguWcdCodec;
        }
        /* WCD938x analog gain is 1.5 dB per code: code 20 = +30.0 dB, the dagu stock Android value. */
        if (!codecUpdate(DAGU_WCD938X_ANA_TX_CH1 + (UINT16)adc, 0x1Fu, gain)) {
            return DaguWcdCodec;
        }
        /* TX hold, part 2 of 2 (vendor order, wcd938x.c:1681..1721): the clear happens after the
         * TX_ANA_MODE / DIG_CLK / analog-gain writes and before any DP programming. Clearing it
         * earlier (right after the set) left the power-up transient audible; leaving it set parks
         * the ADC's TX output and makes `audio.mic` read pure zero (the v18b symptom). */
        if (!codecUpdate(dagu_wcd938x_tx_ch_ctrl_reg(adc),
                         (UINT8)dagu_wcd938x_tx_ch_ctrl_mask(adc), 0x00u)) {
            return DaguWcdCodec;
        }
    }

    /* Data ports on the inactive bank, then one broadcast frame switch. */
    gState.last_stage = DaguWcdStagePorts;
    const UINT32 bank = (rd32(gSwr2.va, DAGU_SWRM_MCP_STATUS) & 0x1u) ? 0u : 1u;
    rc = programPortsLocked(plan, bank);
    if (rc != DaguWcdOk) {
        gState.last_stage = -gState.last_stage;
        return rc;
    }

    UINT32 firstAdc = 0u;
    while (firstAdc < 4u && (adc_mask & (1u << firstAdc)) == 0u) ++firstAdc;
    gState.active_adc = (firstAdc < 4u) ? firstAdc : 0u;
    gState.active_adc_mask = adc_mask;
    gState.active_gain_code = gain;
    gState.mic_enabled = true;
    gState.last_stage = DaguWcdStageBankSwitch;
    gState.initialized = true;
    gState.last_rc = 0;
    const INT32 gainMdb = dagu_wcd938x_adc_gain_mdb(gain);
    LOG_INFO(TAG_AUDIO, AUDIO_DMIC,
             "wcd: mic on adc_mask=0x%x bias_mask=0x%x gain_code=%u (%d.%02d dB) bank=%u "
             "slave_ports=%u master_ports=%u\n",
             (unsigned)adc_mask, (unsigned)plan.micbias_mask, (unsigned)gain,
             (int)(gainMdb / 1000), (int)((gainMdb % 1000) / 10), (unsigned)gState.active_bank,
             (unsigned)plan.slave_count, (unsigned)plan.master_count);
    return DaguWcdOk;
}

} /* namespace */

/* ============================================================================================
 * Exported entry points
 * ========================================================================================== */

INT32 dagu_wcd938x_probe_and_init(volatile UINT8 *tx_macro_va, volatile UINT8 *lpi_tlmm_va,
                                  DaguWcdProbeState *out)
{
    if (!out) {
        return DaguWcdArgument;
    }
    *out = {};
    gState = {};
    gSwrReady = false;
    gRcmdId = 0u;
    gWcmdId = 0u;
    gWrFifoDepth = 0u;

    lockDriver();
    INT32 rc = DaguWcdOk;
    /* Declared before the first goto: C++ forbids jumping over an initialised local. */
    BOOL found = false;
    /* Step 1: LPI TLMM pads for TX SWR CLK / DATA1 / DATA2. */
    gState.last_stage = DaguWcdStagePins;
    if (!lpi_tlmm_va) {
        rc = DaguWcdArgument;
        goto done;
    }
    wr32(lpi_tlmm_va, kLpiGpio0, kLpiClkCtl);
    wr32(lpi_tlmm_va, kLpiGpio1, kLpiDataCtl);
    wr32(lpi_tlmm_va, kLpiGpio2, kLpiDataCtl);
    programLpiSlew();

    /* Step 2: swr2 and the TLMM South GPIO 32 block (mapped once, kept). */
    gState.last_stage = DaguWcdStageMaps;
    if (!mapWindow(&gSwr2, kSwr2Phys, kSwr2Bytes) ||
        !mapWindow(&gRst32, kTlmmSouthGpio32Phys, kTlmmGpioBytes)) {
        rc = DaguWcdMap;
        goto done;
    }
    gState.hw_version = rd32(gSwr2.va, DAGU_SWRM_COMP_HW_VERSION);

    /* Step 3: TX macro SWR clock source. tx_macro_swrm_clock() asks the block for a clock-reset
     * pulse (bit 1) and then enables the SWR clock (bit 0); tx_macro_probe() also sets
     * TOP_CSR_SWR_CTRL bits 3:0 to 0x0A on Bolero 2.0 (tx-macro.c:2603, :3075-3081). */
    gState.last_stage = DaguWcdStageTxMacro;
    if (!tx_macro_va) {
        rc = DaguWcdArgument;
        goto done;
    }
    wr32(tx_macro_va, kTxMacroSwrTopCtl,
         (rd32(tx_macro_va, kTxMacroSwrTopCtl) & ~0x0Fu) | 0x0Au);
    wr32(tx_macro_va, kTxMacroSwrControl, rd32(tx_macro_va, kTxMacroSwrControl) | 0x02u);
    IODelay(20u);
    wr32(tx_macro_va, kTxMacroSwrControl, rd32(tx_macro_va, kTxMacroSwrControl) | 0x01u);
    IODelay(20u);
    wr32(tx_macro_va, kTxMacroSwrControl, rd32(tx_macro_va, kTxMacroSwrControl) & ~0x02u);
    IODelay(100u);
    /* Steps 4-6: reset, master init and enumeration. Plain GPIO first; the DT's func2 is the
     * fallback, and state.gpio32_func records which one the slave answered on. */
    /* The loop fills `found` (declared above so the early gotos can skip it). */
    for (UINT32 attempt = 0u; attempt < 2u; ++attempt) {
        const UINT32 func = (attempt == 0u) ? kWcdResetFuncGpio : kWcdResetFuncDt;

        gState.last_stage = DaguWcdStageReset;
        if (!resetPulse(func)) {
            rc = DaguWcdMap;
            goto done;
        }
        gState.last_stage = DaguWcdStageMasterInit;
        rc = masterInit();
        if (rc != DaguWcdOk) {
            continue;
        }
        gState.last_stage = DaguWcdStageEnumerate;
        found = waitForSlave(500u);
        if (found) {
            gState.gpio32_func = func;
            break;
        }
        LOG_DEBUG(TAG_AUDIO, AUDIO_DMIC, "wcd: no slave after reset func=%u, retrying\n",
                  (unsigned)func);
    }
    if (!found) {
        rc = DaguWcdNoSlave;
        goto done;
    }

    /* Step 7: DIGITAL_CHIP_ID0..3 over the read FIFO. */
    gState.last_stage = DaguWcdStageChipId;
    for (UINT32 i = 0u; i < 4u; ++i) {
        if (!codecRead((UINT16)(DAGU_WCD938X_DIGITAL_CHIP_ID0 + i), &gState.chip_id[i])) {
            rc = DaguWcdFifo;
            goto done;
        }
    }
    if (!dagu_wcd938x_chip_id_valid(gState.chip_id)) {
        /* Log and keep going: a foreign id is a bench signal, not a reason to refuse init. */
        LOG_WARN(TAG_AUDIO, AUDIO_DMIC,
                 "wcd: unexpected chip id %02x %02x %02x %02x (id2 0x%02x, wanted 0x0d)\n",
                 (unsigned)gState.chip_id[0], (unsigned)gState.chip_id[1],
                 (unsigned)gState.chip_id[2], (unsigned)gState.chip_id[3],
                 (unsigned)gState.chip_id[2]);
    }

    /* Step 8: wcd938x_init_reg(). */
    gState.last_stage = DaguWcdStageInitReg;
    rc = runInitReg();
    if (rc != DaguWcdOk) {
        goto done;
    }

    gState.probed = true;
    gState.initialized = true;
    gState.last_rc = 0;
    gState.last_stage = DaguWcdStageIdle;
    LOG_INFO(TAG_AUDIO, AUDIO_DMIC,
             "wcd: swr2 hw=0x%x gpio32_func=%u dev=%u id=0x%x%08x chip=%02x%02x%02x%02x\n",
             (unsigned)gState.hw_version, (unsigned)gState.gpio32_func, (unsigned)gState.dev_num,
             (unsigned)gState.slave_id_hi, (unsigned)gState.slave_id_lo,
             (unsigned)gState.chip_id[0], (unsigned)gState.chip_id[1],
             (unsigned)gState.chip_id[2], (unsigned)gState.chip_id[3]);

done:
    /* Bench snapshot: the block readbacks that explain a failed stage, captured whenever the
     * window is already mapped (zero otherwise). */
    if (gSwr2.va) {
        gState.comp_status = rd32(gSwr2.va, DAGU_SWRM_COMP_STATUS);
        gState.comp_cfg = rd32(gSwr2.va, DAGU_SWRM_COMP_CFG_ADDR);
        gState.comp_params = rd32(gSwr2.va, DAGU_SWRM_COMP_PARAMS);
    }
    if (tx_macro_va) {
        gState.tx_swr_ctl = rd32(tx_macro_va, kTxMacroSwrControl);
    }
    if (lpi_tlmm_va) {
        gState.lpi_ctl[0] = rd32(lpi_tlmm_va, kLpiGpio0);
        gState.lpi_ctl[1] = rd32(lpi_tlmm_va, kLpiGpio1);
        gState.lpi_ctl[2] = rd32(lpi_tlmm_va, kLpiGpio2);
    }
    if (gRst32.va) {
        gState.rst32_ctl = rd32(gRst32.va, kTlmmCtl);
        gState.rst32_io = rd32(gRst32.va, kTlmmIo);
    }
    if (rc != DaguWcdOk) {
        gState.last_rc = rc;
        if (gState.last_stage > 0) {
            gState.last_stage = -gState.last_stage;
        }
        LOG_WARN(TAG_AUDIO, AUDIO_DMIC, "wcd: probe failed rc=%d stage=%d\n", (int)rc,
                 (int)gState.last_stage);
    }
    *out = gState;
    unlockDriver();
    return rc;
}

INT32 dagu_wcd938x_enable_mic(UINT32 adc_idx, UINT32 gain_code)
{
    if (adc_idx > 3u) {
        return DaguWcdArgument;
    }
    return dagu_wcd938x_enable_mics(1u << adc_idx, gain_code);
}

INT32 dagu_wcd938x_enable_mics(UINT32 adc_mask, UINT32 gain_code)
{
    if (adc_mask == 0u || (adc_mask & ~0x0Fu) != 0u) {
        return DaguWcdArgument;
    }
    lockDriver();
    const INT32 rc = enableMaskLocked(adc_mask, gain_code);
    if (rc != DaguWcdOk) {
        gState.last_rc = rc;
        LOG_WARN(TAG_AUDIO, AUDIO_DMIC, "wcd: enable adc_mask=0x%x gain_code=%u failed rc=%d\n",
                 (unsigned)adc_mask, (unsigned)gain_code, (int)rc);
    }
    unlockDriver();
    return rc;
}

INT32 dagu_wcd938x_set_mic_gain(UINT32 gain_code)
{
    lockDriver();
    const UINT8 gain = dagu_wcd938x_adc_gain_code(gain_code);
    if (!gState.probed || !gSwr2.va) {
        unlockDriver();
        return DaguWcdNotReady;
    }
    if (!gState.mic_enabled || gState.active_adc_mask == 0u) {
        gState.active_gain_code = gain;
        unlockDriver();
        return DaguWcdOk;
    }
    for (UINT32 adc = 0u; adc < 4u; ++adc) {
        if ((gState.active_adc_mask & (1u << adc)) == 0u) continue;
        if (!codecUpdate(DAGU_WCD938X_ANA_TX_CH1 + (UINT16)adc, 0x1Fu, gain)) {
            unlockDriver();
            return DaguWcdCodec;
        }
    }
    gState.active_gain_code = gain;
    const INT32 gainMdb = dagu_wcd938x_adc_gain_mdb(gain);
    LOG_INFO(TAG_AUDIO, AUDIO_DMIC, "wcd: mic gain adc_mask=0x%x gain_code=%u (%d.%02d dB)\n",
             (unsigned)gState.active_adc_mask, (unsigned)gain, (int)(gainMdb / 1000),
             (int)((gainMdb % 1000) / 10));
    unlockDriver();
    return DaguWcdOk;
}

INT32 dagu_wcd938x_disable_mic(VOID)
{
    lockDriver();
    const INT32 rc = disableLocked();
    gState.last_rc = rc;
    unlockDriver();
    return rc;
}

INT32 dagu_wcd938x_reg_read(UINT16 reg, UINT8 *out_val)
{
    if (!out_val) {
        return DaguWcdArgument;
    }
    lockDriver();
    INT32 rc = DaguWcdOk;
    if (!gState.probed || !gSwrReady) {
        rc = DaguWcdNotProbed;
    } else if (!codecRead(reg, out_val)) {
        rc = DaguWcdFifo;
    }
    unlockDriver();
    return rc;
}

/* A master-side (swr2 MMIO) 32-bit read. The codec's slave register file cannot answer for
 * SWRM_* state such as MCP_FRAME_CTRL_BANK or DP_PORT_CTRL_BANK, so `audio.wcd` needs this
 * path to prove on hardware what the frame word actually reads back as. */
INT32 dagu_swrm_reg_read(UINT32 offset, UINT32 *out_val)
{
    if (!out_val) {
        return DaguWcdArgument;
    }
    lockDriver();
    INT32 rc = DaguWcdOk;
    if (!gSwrReady || !gSwr2.va) {
        rc = DaguWcdNotProbed;
    } else {
        *out_val = rd32(gSwr2.va, offset);
    }
    unlockDriver();
    return rc;
}

VOID dagu_wcd938x_get_state(DaguWcdProbeState *out)
{
    if (!out) {
        return;
    }
    *out = gState;
}

#endif /* KERNEL || DAGU_AUDIO_KERNEL */

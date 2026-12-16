/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* dagu battery fuel gauge: the two TI BQ27Z561 gauges on the 1S2P pack, one per half.
 *
 *   master (bit0)  QUPv3 wrap1 SE13  i2c@a94000  SCL/SDA TLMM 36/37 SOUTH, func 1 (qup13)
 *   slave  (bit1)  QUPv3 wrap0 SE0   i2c@980000  SCL/SDA TLMM 28/29 NORTH, func 1 (qup0)
 *
 * Both are at SMBus slave address 0x55 and both are read the same way: a 16-bit
 * little-endian register read is one GENI write of the register byte with the stop
 * condition held, then a two-byte read. Conversions and the 1S2P recombine live in
 * DaguFuelGaugeCore.h; this file is the hardware half.
 *
 * Nothing was reprogrammed that the boot loader already had right. It loads the GENI I2C
 * firmware, clocks both engines and sets their SCL timing (the Android kernel owns these
 * two buses, so they are up before us); this file only votes the QUP branches back on,
 * muxes the four pins where they still read as GPIO, and prepares FIFO mode. The SM8250
 * 400 kHz timing is written by QcomGeniI2cBus only when GENI_SER_M_CLK_CFG (0x48) or
 * SE_I2C_SCL_COUNTERS (0x278) reads back as unset -- the fallback DualKtz8866.cpp proved on this
 * board, now in the one shared place instead of three.
 *
 * Who owns each register access, after Wave 1: package/_Qcom/clk votes 0x52008 (set-only, so this
 * file cannot gate off a neighbouring serial engine), package/_Qcom/pinctrl muxes the four pins
 * (writing ctl[9:0] only, so the egpio/reserved state above bit 9 survives), and
 * package/_Qcom/geni moves the bytes. The hand-written waitTransfer/quiesce copies and the
 * __has_include fallback onto package/Backlight's GENI header are gone: one transaction is one
 * bounded call.
 *
 * Transfers are polled on M_IRQ status -- no work loop, no GIC attachment, no DMA -- and
 * every step is bounded (kWordTimeoutUs), so a call may come from any kernel context.
 * Verified facts this file depends on:
 *   - TLMM function slots, refs/dagu/Xiaomi_Kernel_OpenSource/drivers/pinctrl/qcom/
 *     pinctrl-kona.c: [28] and [29] are PINGROUP(28/29, NORTH, qup0, ...) and [36]/[37]
 *     are PINGROUP(36/37, SOUTH, qup13, ...); the PINGROUP macro puts msm_mux_gpio at 0,
 *     so qup0 and qup13 are both function 1.
 *   - GCC enable bits, drivers/clk/qcom/gcc-kona.c (all through enable_reg 0x52008):
 *     gcc_qupv3_wrap1_s5_clk BIT(27), gcc_qupv3_wrap0_s0_clk BIT(10),
 *     wrap1 core_2x/core BIT(18)/BIT(19), wrap0 core_2x/core BIT(9)/BIT(8), plus the
 *     wrapper AHB votes documented in package/_Qcom/clk/KonaClkTable.h.
 *   - Register map, drivers/power/supply/qcom/bq27z561_fg_dagu.c:110-131.
 */
#include "DaguFuelGauge.h"
#include "DaguFuelGaugeCore.h"
#include "debug/DebugUtil.h"

/* The three shared authorities this file delegates to (package/_Qcom on the include path; a build
 * that stages these sources passes -I <device>/package/_Qcom -I <device>/package/Common/mmio). */
#include "soc/Qcom/clk/QcomClk.h"
#include "soc/Qcom/geni/QcomGeniI2cBus.h"
#include "soc/Qcom/pinctrl/QcomTlmm.h"

#include <IOKit/IOLib.h>

namespace {

constexpr UINT32 kGccVote = QCOM_GCC_APCS_CLOCK_BRANCH_ENA_VOTE;
/* Every branch both engines need, and nothing else: wrap1's four fabric branches plus SE13
 * (qup13, s5) and wrap0's four fabric branches plus SE0 (qup0, s0), all out of
 * package/_Qcom/clk/KonaClkTable.h (gcc-kona.c enable_reg 0x52008). Bit for bit the pre-Wave-1
 * DAGU_VOTE_WRAP1_FG | DAGU_VOTE_WRAP0_FG; the static_assert keeps a rename in the table from
 * dropping one of the eight. */
constexpr UINT32 kFuelGaugeVote = QCOM_GCC_VOTE_WRAP1_FABRIC | QCOM_GCC_VOTE_WRAP1_S5 |
                                  QCOM_GCC_VOTE_WRAP0_FABRIC | QCOM_GCC_VOTE_WRAP0_S0;
static_assert(kFuelGaugeVote == 0x083C07C0u, "fuel-gauge vote bits drifted");

/* QUPv3 wrap1 SE13 (master) and wrap0 SE0 (slave); 16 KiB window each. */
constexpr UINT64 kEngineBase[2] = {0x00a94000ull, 0x00980000ull};
constexpr UINT32 kEngineSize = 0x4000;

constexpr UINT8 kAddress = 0x55;

constexpr UINT32 kWordTimeoutUs = 10000; /* a 2-byte polled read is ~100 us when healthy */

/* One I2C pin: tile plus GPIO number. Both pins of a gauge share the tile. */
struct Pin {
    UINT32 tile;
    UINT32 gpio;
};
/* master SCL/SDA = 36/37, slave SCL/SDA = 28/29; both pairs are qup function 1. */
constexpr Pin kPins[2][2] = {
    {{QCOM_TLMM_SOUTH, 36u}, {QCOM_TLMM_SOUTH, 37u}},
    {{QCOM_TLMM_NORTH, 28u}, {QCOM_TLMM_NORTH, 29u}},
};
constexpr UINT32 kQupFunc = 1u;

struct Gauge {
    QcomGeniI2cBus bus;
    DaguMmioWindow se;
    BOOL prepared;
    BOOL online;  /* answered the last poll */
    UINT32 fails; /* consecutive failed polls, DEBUG only */
    UINT32 config; /* proto << 24 | M_CLK_CFG, for the init line */
    UINT32 ifDis;  /* SE_GENI_IF_DISABLE (0x64) as found */
    UINT32 sclRaw; /* SE_I2C_SCL_COUNTERS (0x278) before the fallback */
};

enum { kMaster = 0, kSlave = 1 };

Gauge gGauge[2];
BOOL gReady;
BOOL gInitDone;

/* The engine as the shared GENI core wants it: one injected read and one injected write over the
 * window this file owns. DaguMmio owns the barrier and the bounds check, so there is no volatile
 * pointer arithmetic left here. */
UINT32 ioRead(VOID *ctx, UINT32 reg)
{
    return daguMmioRd32(static_cast<const DaguMmioWindow *>(ctx), reg);
}

VOID ioWrite(VOID *ctx, UINT32 reg, UINT32 value)
{
    daguMmioWr32(static_cast<const DaguMmioWindow *>(ctx), reg, value);
}

/* QcomGeniI2cBus's poll delay: the bus owns the loop and the cancel->abort recovery, this file
 * owns the clock the loop waits on. */
VOID delayUs(UINT32 us) { IODelay(us); }

/* One 16-bit little-endian SMBus word: the bus writes the register byte holding the stop
 * condition, then reads two bytes. The whole step is bounded by kWordTimeoutUs, and a transfer
 * that stops answering is cancelled, then aborted, before the failure comes back -- so nothing
 * here quiesces the engine by hand any more.
 *
 * Returns the bus's own code, not a bool: QCOM_I2C_ERR_TIMEOUT, _BUS (NACK), _NODATA and _STATE
 * are different failures a field report needs to tell apart. */
INT32 readWord(Gauge &gauge, UINT8 reg, UINT16 *value)
{
    if (!gauge.prepared) return QCOM_I2C_ERR_NOTREADY;
    return qcom_i2c_read_reg16_le(&gauge.bus, kAddress, reg, value);
}

/* Every word the combine needs, read back to back so both halves of the pack describe the
 * same instant. One failed word marks the gauge offline: a half-read gauge would otherwise
 * publish plausible numbers from two different moments. */
bool readGauge(Gauge &gauge, DaguRawGauge *raw)
{
    const struct Field {
        UINT8 reg;
        UINT16 *slot;
    } fields[] = {
        {DAGU_FG_REG_TEMP, &raw->tempRaw},      {DAGU_FG_REG_VOLT, &raw->voltMv},
        {DAGU_FG_REG_FLAGS, &raw->flags},       {DAGU_FG_REG_CN, &raw->currInstRaw},
        {DAGU_FG_REG_AI, &raw->currAvgRaw},     {DAGU_FG_REG_RM, &raw->rmMah},
        {DAGU_FG_REG_FCC, &raw->fccMah},        {DAGU_FG_REG_DC, &raw->dcMah},
        {DAGU_FG_REG_CC, &raw->cc},             {DAGU_FG_REG_SOC, &raw->rsoc},
        {DAGU_FG_REG_TTE, &raw->tteMin},        {DAGU_FG_REG_TTF, &raw->ttfMin},
    };
    BOOL ok = true;
    for (UINTN i = 0; i < ARRAY_SIZE(fields); ++i) {
        const INT32 rc = readWord(gauge, fields[i].reg, fields[i].slot);
        if (rc != QCOM_I2C_OK) {
            ok = false;
            LOG_DEBUG(TAG_CORE, CORE_POWER, "reg 0x%x failed rc=%d (err=%u status=0x%x)\n",
                      (unsigned)fields[i].reg, (INT32)rc, (unsigned)gauge.bus.eng.error,
                      (unsigned)gauge.bus.eng.errorStatus);
        }
    }
    raw->ok = ok;
    return ok;
}

/* GPIO mux for one I2C line: function 1 (qup), bias-disable, 2 mA, input (the engine
 * drives the pad). A pin the boot loader already muxed off GPIO is left exactly as it is;
 * one muxed to some third function is reported and left alone, since the engine will then
 * not answer and the other gauge still describes the pack.
 *
 * QcomTlmm owns the pad: it maps the 4 KiB page itself and writes ctl[9:0] only, so the
 * egpio/reserved state above bit 9 survives the mux (the old whole-word write cleared it). */
bool muxPin(const Pin &pin)
{
    UINT32 ctl = 0u;
    if (qcomTlmmReadCtl(pin.tile, pin.gpio, &ctl) == FALSE) return false;
    const UINT32 func = (ctl & QCOM_TLMM_CFG_FUNC_MASK) >> QCOM_TLMM_CFG_FUNC_SHIFT;
    bool usable = true;
    if (func == 0u) {
        if (qcomTlmmConfig(pin.tile, pin.gpio, kQupFunc, QCOM_TLMM_PULL_NONE, QCOM_TLMM_DRV_2MA,
                           FALSE) == FALSE) {
            LOG_WARN(TAG_CORE, CORE_POWER, "gpio %u mux write failed; gauge may stay silent\n",
                     (unsigned)pin.gpio);
            return false;
        }
        LOG_DEBUG(TAG_CORE, CORE_POWER, "gpio %u muxed to func %u (ctl 0x%x)\n",
                  (unsigned)pin.gpio, (unsigned)kQupFunc, (unsigned)ctl);
    } else if (func == kQupFunc) {
        LOG_DEBUG(TAG_CORE, CORE_POWER, "gpio %u already func %u, ctl left 0x%x\n",
                  (unsigned)pin.gpio, (unsigned)func, (unsigned)ctl);
    } else {
        usable = false;
        LOG_WARN(TAG_CORE, CORE_POWER, "gpio %u is func %u, not %u; gauge may stay silent\n",
                 (unsigned)pin.gpio, (unsigned)func, (unsigned)kQupFunc);
    }
    return usable;
}

/* Votes the QUP branches back on (they may have been gated off by whatever owned them
 * before), leaving any other bit in the register alone: qcomGccVoteSet() is set-only, so this
 * file cannot stop a neighbour's serial engine. The readback is checked because a vote register
 * that is clock-gated reads back 0. */
bool voteClocks()
{
    UINT32 readback = 0u;
    if (qcomGccVoteSet(kGccVote, kFuelGaugeVote, &readback) == FALSE) {
        LOG_ERROR(TAG_CORE, CORE_POWER, "wrap0/1 vote short: wanted 0x%x read 0x%x\n",
                  (unsigned)kFuelGaugeVote, (unsigned)readback);
        return false;
    }
    return true;
}

/* Maps one engine, records what the boot loader left behind (reads only), then hands the engine
 * to QcomGeniI2cBus: the QUP bring-up defaults and -- only when the clock or the SCL timing reads
 * back as unset -- the SM8250 400 kHz fallback are the bus's job now. gauge.config receives
 * proto << 24 | M_CLK_CFG for the init line either way. */
bool prepareEngine(Gauge &gauge, UINT64 base)
{
    if (daguMmioMapOnce(&gauge.se, base, kEngineSize, DAGU_MMIO_CACHE_INHIBIT) == FALSE) {
        return false;
    }
    gauge.ifDis = daguMmioRd32(&gauge.se, SE_GENI_IF_DISABLE);
    gauge.sclRaw = daguMmioRd32(&gauge.se, SE_I2C_SCL_COUNTERS);

    const QcomGeniIo io = {&gauge.se, ioRead, ioWrite};
    QcomGeniI2cBusConfig config = QCOM_I2C_BUS_CONFIG_INIT;
    config.address = kAddress;
    config.timeoutUs = kWordTimeoutUs;
    config.udelay = delayUs;
    const INT32 rc = qcom_i2c_bus_init(&gauge.bus, &io, &config);
    gauge.config = gauge.bus.protoClock;
    gauge.prepared = rc == QCOM_I2C_OK;
    return gauge.prepared;
}

/* Reads both gauges and combines them; the only logging here is DEBUG/VERBOSE plus the
 * WARN when a gauge that was answering stops. */
bool readSample(DaguFuelSample *out)
{
    DaguRawGauge raw[2] = {};
    for (UINT32 index = 0; index < 2; ++index) {
        Gauge &gauge = gGauge[index];
        if (!gauge.prepared) continue;
        const BOOL wasOnline = gauge.online;
        const BOOL online = readGauge(gauge, &raw[index]);
        gauge.online = online;
        gauge.fails = online ? 0u : gauge.fails + 1u;
        if (!online && wasOnline) {
            LOG_WARN(TAG_CORE, CORE_POWER, "gauge %u stopped answering (fails=%u)\n",
                     (unsigned)index, (unsigned)gauge.fails);
        } else if (online && !wasOnline) {
            LOG_DEBUG(TAG_CORE, CORE_POWER, "gauge %u answering\n", (unsigned)index);
        }
    }
    dagu_fg_combine(&raw[kMaster], &raw[kSlave], out);
    LOG_VERBOSE(TAG_CORE, CORE_POWER,
                "m[ok=%d V=%u i=%d rm=%u fcc=%u soc=%u t=%d] "
                "s[ok=%d V=%u i=%d rm=%u fcc=%u soc=%u t=%d]\n",
                raw[kMaster].ok ? 1 : 0, (unsigned)raw[kMaster].voltMv,
                (int)dagu_fg_current_ma(raw[kMaster].currInstRaw), (unsigned)raw[kMaster].rmMah,
                (unsigned)raw[kMaster].fccMah, (unsigned)raw[kMaster].rsoc,
                (int)dagu_fg_temp_decic(raw[kMaster].tempRaw), raw[kSlave].ok ? 1 : 0,
                (unsigned)raw[kSlave].voltMv,
                (int)dagu_fg_current_ma(raw[kSlave].currInstRaw), (unsigned)raw[kSlave].rmMah,
                (unsigned)raw[kSlave].fccMah, (unsigned)raw[kSlave].rsoc,
                (int)dagu_fg_temp_decic(raw[kSlave].tempRaw));
    return out->valid;
}

}  // namespace

BOOL dagu_fuel_gauge_init(void)
{
    if (gInitDone) return gReady;
    gInitDone = true;

    /* TAG_CORE::CORE_POWER is shared with the rest of package/Power (the PMIC reader, the hub, the
     * charger and the platform reset): add this module's bit at INFO/WARN/ERROR on top of whatever is
     * already enabled instead of replacing the module mask, then let the dagu-log-core-* boot args
     * have the last word. */
    const UINT64 fuelBit = DEBUGUTIL_SUB_BIT(CORE_POWER);
    DebugUtil::SetMask(TAG_CORE, LVL_I, DebugUtil::GetMask(TAG_CORE, LVL_I) | fuelBit);
    DebugUtil::SetMask(TAG_CORE, LVL_W, DebugUtil::GetMask(TAG_CORE, LVL_W) | fuelBit);
    DebugUtil::SetMask(TAG_CORE, LVL_E, DebugUtil::GetMask(TAG_CORE, LVL_E) | fuelBit);
    DebugUtil::ApplyBootArgs(TAG_CORE, MASK_ALL);

    if (!voteClocks()) {
        LOG_ERROR(TAG_CORE, CORE_POWER, "gcc window map failed; gauges may not clock\n");
    }

    for (UINTN index = 0; index < 2; ++index) {
        /* Both lines of a pair are muxed even when the first one fails: a half-muxed bus is
         * worse than a reported one. */
        const bool scl = muxPin(kPins[index][0]);
        const bool sda = muxPin(kPins[index][1]);
        if (!scl || !sda) {
            LOG_WARN(TAG_CORE, CORE_POWER, "gauge %u pins not muxed to qup; it may stay silent\n",
                     (unsigned)index);
        }
        if (!prepareEngine(gGauge[index], kEngineBase[index])) {
            LOG_WARN(TAG_CORE, CORE_POWER,
                     "gauge %u engine not usable (if_dis=0x%x scl=0x%x); using the other one\n",
                     (unsigned)index, (unsigned)gGauge[index].ifDis,
                     (unsigned)gGauge[index].sclRaw);
        }
    }
    gReady = gGauge[kMaster].prepared || gGauge[kSlave].prepared;

    DaguFuelSample sample;
    (void)readSample(&sample);
    LOG_INFO(TAG_CORE, CORE_POWER, "BQ27Z561 master=%d slave=%d V=%umV soc=%u%% fcc=%umAh\n",
             gGauge[kMaster].online ? 1 : 0, gGauge[kSlave].online ? 1 : 0,
             (unsigned)sample.voltageMv, (unsigned)sample.rsocPct, (unsigned)sample.fccMah);
    if (!gReady) LOG_WARN(TAG_CORE, CORE_POWER, "no fuel gauge answered\n");
    LOG_DEBUG(TAG_CORE, CORE_POWER,
              "master[cfg=0x%x ifDis=0x%x scl=0x%x err=%u/0x%x to=%u] "
              "slave[cfg=0x%x ifDis=0x%x scl=0x%x err=%u/0x%x to=%u]\n",
              (unsigned)gGauge[kMaster].config, (unsigned)gGauge[kMaster].ifDis,
              (unsigned)gGauge[kMaster].sclRaw, (unsigned)gGauge[kMaster].bus.eng.error,
              (unsigned)gGauge[kMaster].bus.eng.errorStatus,
              (unsigned)gGauge[kMaster].bus.eng.timeouts, (unsigned)gGauge[kSlave].config,
              (unsigned)gGauge[kSlave].ifDis, (unsigned)gGauge[kSlave].sclRaw,
              (unsigned)gGauge[kSlave].bus.eng.error,
              (unsigned)gGauge[kSlave].bus.eng.errorStatus,
              (unsigned)gGauge[kSlave].bus.eng.timeouts);
    return gReady;
}

BOOL dagu_fuel_gauge_poll(DaguFuelSample *out)
{
    if (!out) return false;
    if (!gInitDone) (void)dagu_fuel_gauge_init();
    if (!gReady) {
        dagu_fg_combine(nullptr, nullptr, out);
        return false;
    }
    return readSample(out);
}

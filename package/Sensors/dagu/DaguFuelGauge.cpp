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
 * 400 kHz timing is written only when GENI_SCL_COUNTERS (0x278) reads zero, the same
 * fallback package/Backlight/DualKtz8866.cpp proved on this board.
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
 *     wrapper AHB votes already documented in package/common/qcom/Sm8250Qcom.h.
 *   - Register map, drivers/power/supply/qcom/bq27z561_fg_dagu.c:110-131.
 */
#include "DaguFuelGauge.h"
#include "DaguFuelGaugeCore.h"
#include "DebugUtil/DebugUtil.h"

/* package/Sensors/dagu lives beside package/Backlight and package/common: compiled in
 * place, the relative paths resolve; a build that stages the sources elsewhere supplies
 * -I package/Backlight -I package/common/qcom instead. */
#if __has_include("../../Backlight/GeniI2c.h")
#include "../../Backlight/GeniI2c.h"
#else
#include "GeniI2c.h"
#endif
#if __has_include("../../common/qcom/Sm8250Qcom.h")
#include "../../common/qcom/Sm8250Qcom.h"
#else
#include "Sm8250Qcom.h"
#endif

#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>

namespace {

constexpr UINT64 kGccBase = DAGU_GCC_BASE;
constexpr UINT32 kGccSize = DAGU_GCC_SIZE;
constexpr UINT32 kGccVote = DAGU_GCC_QUP_VOTE;
/* Every branch both engines need, and nothing else: DAGU_VOTE_WRAP1_FG is wrap1 SE13 (qup13,
 * s5) and DAGU_VOTE_WRAP0_FG is wrap0 SE0 (qup0, s0), both out of package/common/qcom/
 * Sm8250Qcom.h (gcc-kona.c enable_reg 0x52008). */
constexpr UINT32 kVoteBits = DAGU_VOTE_WRAP1_FG | DAGU_VOTE_WRAP0_FG;

/* QUPv3 wrap1 SE13 (master) and wrap0 SE0 (slave); 16 KiB window each. */
constexpr UINT64 kEngineBase[2] = {0x00a94000ull, 0x00980000ull};
constexpr UINT64 kEngineSize = 0x4000;

constexpr UINT8 kAddress = 0x55;

/* SM8250 i2c-qcom-geni.c 400 kHz: {div = 2, high = 7, low = 10, cycle = 24}. */
constexpr UINT32 kSclCounters400k = (7u << 20) | (10u << 10) | 24u;
constexpr UINT32 kClkCfg400k = (2u << 4) | 1u;

constexpr UINT32 kWordTimeoutUs = 10000; /* a 2-byte polled read is ~100 us when healthy */
constexpr UINT32 kPollUs = 50;
constexpr UINT32 kQuiescePollUs = 1;

/* One I2C pin: tile plus GPIO number. Both pins of a gauge share the tile. */
struct Pin {
    UINT32 tile;
    UINT32 gpio;
};
/* master SCL/SDA = 36/37, slave SCL/SDA = 28/29; both pairs are qup function 1. */
constexpr Pin kPins[2][2] = {
    {{DAGU_TLMM_SOUTH, 36u}, {DAGU_TLMM_SOUTH, 37u}},
    {{DAGU_TLMM_NORTH, 28u}, {DAGU_TLMM_NORTH, 29u}},
};
constexpr UINT32 kQupFunc = 1u;

struct Window {
    IOMemoryMap *map;
    volatile UINT32 *va;
};

struct Gauge {
    GeniI2c bus;
    Window se;
    BOOL prepared;
    BOOL online;  /* answered the last poll */
    UINT32 fails; /* consecutive failed polls, DEBUG only */
    UINT32 config; /* proto << 24 | M_CLK_CFG, for the init line */
    UINT32 ifDis;  /* GENI_IF_DISABLE (0x64) as found */
    UINT32 sclRaw; /* GENI_SCL_COUNTERS (0x278) before the fallback */
};

enum { kMaster = 0, kSlave = 1 };

Window gGcc;
Gauge gGauge[2];
BOOL gReady;
BOOL gInitDone;

UINT32 rd(volatile UINT32 *base, UINT32 reg) { return base[reg / 4]; }

void wr(volatile UINT32 *base, UINT32 reg, UINT32 value)
{
    base[reg / 4] = value;
    /* Device registers: the engine must not see the next access before this one landed. */
    __asm__ volatile("dsb sy" ::: "memory");
}

UINT32 ioRead(void *ctx, UINT32 reg) { return rd(static_cast<volatile UINT32 *>(ctx), reg); }
void ioWrite(void *ctx, UINT32 reg, UINT32 value)
{
    wr(static_cast<volatile UINT32 *>(ctx), reg, value);
}

/* One physical window, uncached: reads and writes go straight to the device. */
bool mapWindow(Window &window, UINT64 base, UINT64 size)
{
    IOMemoryDescriptor *memory = IOMemoryDescriptor::withPhysicalAddress(
        (IOPhysicalAddress)base, (IOByteCount)size, kIODirectionNone);
    if (!memory) return false;
    window.map = memory->map(kIOMapAnywhere | kIOMapInhibitCache);
    memory->release();
    window.va = window.map ? reinterpret_cast<volatile UINT32 *>(window.map->getVirtualAddress())
                           : nullptr;
    return window.va != nullptr;
}

/* Brings a wedged engine back to idle: cancel, then abort, then give up (GeniI2c.c). */
bool quiesce(Gauge &gauge)
{
    for (UINTN stage = 0; stage < 3 && geni_i2c_busy(&gauge.bus); ++stage) {
        (void)geni_i2c_timeout(&gauge.bus);
        for (UINT32 us = 0; us < 2000 && geni_i2c_busy(&gauge.bus); ++us) {
            (void)geni_i2c_poll(&gauge.bus);
            IODelay(kQuiescePollUs);
        }
    }
    return !geni_i2c_busy(&gauge.bus);
}

/* One 16-bit little-endian SMBus word: GENI writes the register byte holding the stop
 * condition, then reads two bytes (first byte in g->rx bits 7:0, hence the plain AND).
 * The whole step is bounded by kWordTimeoutUs; a transfer that stops answering is
 * cancelled, then aborted, before the failure is reported. */
bool readWord(Gauge &gauge, UINT8 reg, UINT16 *value)
{
    if (!gauge.prepared) return false;
    const UINT8 command = reg;
    if (geni_i2c_start_read_bytes(&gauge.bus, &command, 1u, 2u) != 0) {
        (void)quiesce(gauge);
        return false;
    }
    for (UINT32 us = 0;; us += kPollUs) {
        const INT32 result = geni_i2c_busy(&gauge.bus) ? geni_i2c_poll(&gauge.bus) : GeniDone;
        if (result == GeniDone) break;
        if (result == GeniFailed) return false;
        if (us >= kWordTimeoutUs) {
            (void)geni_i2c_timeout(&gauge.bus);
            (void)quiesce(gauge);
            return false;
        }
        IODelay(kPollUs);
    }
    *value = (UINT16)(gauge.bus.rx & 0xFFFFu);
    return true;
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
        if (!readWord(gauge, fields[i].reg, fields[i].slot)) {
            ok = false;
            LOG_DEBUG(TAG_SENSOR, SENSOR_FUEL, "reg 0x%x failed (err=%u status=0x%x)\n",
                      (unsigned)fields[i].reg, (unsigned)gauge.bus.error,
                      (unsigned)gauge.bus.error_status);
        }
    }
    raw->ok = ok;
    return ok;
}

/* GPIO mux for one I2C line: function 1 (qup), bias-disable, 2 mA, input (the engine
 * drives the pad). A pin the boot loader already muxed off GPIO is left exactly as it is;
 * one muxed to some third function is reported and left alone, since the engine will then
 * not answer and the other gauge still describes the pack. */
bool muxPin(const Pin &pin)
{
    Window window = {nullptr, nullptr};
    if (!mapWindow(window, dagu_tlmm_pin_base(pin.tile, pin.gpio), DAGU_TLMM_GPIO_STRIDE)) {
        return false;
    }
    const UINT32 ctl = rd(window.va, DAGU_TLMM_CTL);
    const UINT32 func = (ctl & DAGU_TLMM_CFG_FUNC_MASK) >> 2;
    bool usable = true;
    if (func == 0u) {
        wr(window.va, DAGU_TLMM_CTL, dagu_tlmm_pin_cfg(kQupFunc, 0u, 0u, 0));
        LOG_DEBUG(TAG_SENSOR, SENSOR_FUEL, "gpio %u muxed to func %u (ctl 0x%x)\n",
                  (unsigned)pin.gpio, (unsigned)kQupFunc, (unsigned)ctl);
    } else if (func == kQupFunc) {
        LOG_DEBUG(TAG_SENSOR, SENSOR_FUEL, "gpio %u already func %u, ctl left 0x%x\n",
                  (unsigned)pin.gpio, (unsigned)func, (unsigned)ctl);
    } else {
        usable = false;
        LOG_WARN(TAG_SENSOR, SENSOR_FUEL, "gpio %u is func %u, not %u; gauge may stay silent\n",
                 (unsigned)pin.gpio, (unsigned)func, (unsigned)kQupFunc);
    }
    window.map->release();
    return usable;
}

/* Votes the QUP branches back on (they may have been gated off by whatever owned them
 * before), leaving any other bit in the register alone. */
bool voteClocks()
{
    if (!mapWindow(gGcc, kGccBase, kGccSize)) return false;
    wr(gGcc.va, kGccVote, rd(gGcc.va, kGccVote) | kVoteBits);
    return true;
}

/* Maps one engine, records what the boot loader left behind, fills the SM8250 400 kHz
 * timing when SCL_COUNTERS reads zero (same sequence as DualKtz8866.cpp), then prepares
 * FIFO mode. *config receives proto << 24 | M_CLK_CFG for the init line either way. */
bool prepareEngine(Gauge &gauge, UINT64 base)
{
    if (!mapWindow(gauge.se, base, kEngineSize)) return false;
    volatile UINT32 *va = gauge.se.va;
    gauge.ifDis = rd(va, GENI_IF_DISABLE);
    gauge.sclRaw = rd(va, GENI_SCL_COUNTERS);

    const UINT32 proto = (rd(va, GENI_FW_REVISION) >> 8) & 0xffu;
    const UINT32 clock = rd(va, GENI_CLK_CFG);
    if (proto == GENI_PROTO_I2C && (gauge.ifDis & 1u) == 0u &&
        ((clock & 1u) == 0u || gauge.sclRaw == 0u)) {
        wr(va, 0x28u, rd(va, 0x28u) | 0x7fu);  /* GENI_CGC_CTRL */
        wr(va, 0xe30u, rd(va, 0xe30u) | 0xfu); /* SE_DMA_GENERAL_CFG */
        wr(va, 0x24u, 0x7fu);                  /* GENI_OUTPUT_CTRL */
        wr(va, 0x20u, 1u);                     /* GENI_FORCE_DEFAULT_REG */
        wr(va, 0xe18u, 0u);                    /* SE_GSI_EVENT_EN */
        if ((clock & 1u) == 0u) wr(va, GENI_CLK_CFG, kClkCfg400k);
        if (gauge.sclRaw == 0u) wr(va, GENI_SCL_COUNTERS, kSclCounters400k);
    }

    const GeniIo io = {ioRead, ioWrite, (void *)va};
    gauge.prepared = geni_i2c_prepare(&gauge.bus, &io, kAddress, &gauge.config) == 0;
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
            LOG_WARN(TAG_SENSOR, SENSOR_FUEL, "gauge %u stopped answering (fails=%u)\n",
                     (unsigned)index, (unsigned)gauge.fails);
        } else if (online && !wasOnline) {
            LOG_DEBUG(TAG_SENSOR, SENSOR_FUEL, "gauge %u answering\n", (unsigned)index);
        }
    }
    dagu_fg_combine(&raw[kMaster], &raw[kSlave], out);
    LOG_VERBOSE(TAG_SENSOR, SENSOR_FUEL,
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

    /* TAG_SENSOR also belongs to the hub (and the hall/PMIC collectors): add this
     * collector's bit at INFO/WARN/ERROR on top of whatever is already enabled instead of
     * replacing the module mask, then let the dagu-log-sensor-* boot args have the last
     * word. */
    const UINT64 fuelBit = DEBUGUTIL_SUB_BIT(SENSOR_FUEL);
    DebugUtil::SetMask(TAG_SENSOR, LVL_I, DebugUtil::GetMask(TAG_SENSOR, LVL_I) | fuelBit);
    DebugUtil::SetMask(TAG_SENSOR, LVL_W, DebugUtil::GetMask(TAG_SENSOR, LVL_W) | fuelBit);
    DebugUtil::SetMask(TAG_SENSOR, LVL_E, DebugUtil::GetMask(TAG_SENSOR, LVL_E) | fuelBit);
    DebugUtil::ApplyBootArgs(TAG_SENSOR, MASK_ALL);

    if (!voteClocks()) {
        LOG_ERROR(TAG_SENSOR, SENSOR_FUEL, "gcc window map failed; gauges may not clock\n");
    }

    for (UINTN index = 0; index < 2; ++index) {
        /* Both lines of a pair are muxed even when the first one fails: a half-muxed bus is
         * worse than a reported one. */
        const bool scl = muxPin(kPins[index][0]);
        const bool sda = muxPin(kPins[index][1]);
        if (!scl || !sda) {
            LOG_WARN(TAG_SENSOR, SENSOR_FUEL, "gauge %u pins not muxed to qup; it may stay silent\n",
                     (unsigned)index);
        }
        if (!prepareEngine(gGauge[index], kEngineBase[index])) {
            LOG_WARN(TAG_SENSOR, SENSOR_FUEL,
                     "gauge %u engine not usable (if_dis=0x%x scl=0x%x); using the other one\n",
                     (unsigned)index, (unsigned)gGauge[index].ifDis,
                     (unsigned)gGauge[index].sclRaw);
        }
    }
    gReady = gGauge[kMaster].prepared || gGauge[kSlave].prepared;

    DaguFuelSample sample;
    (void)readSample(&sample);
    LOG_INFO(TAG_SENSOR, SENSOR_FUEL, "BQ27Z561 master=%d slave=%d V=%umV soc=%u%% fcc=%umAh\n",
             gGauge[kMaster].online ? 1 : 0, gGauge[kSlave].online ? 1 : 0,
             (unsigned)sample.voltageMv, (unsigned)sample.rsocPct, (unsigned)sample.fccMah);
    if (!gReady) LOG_WARN(TAG_SENSOR, SENSOR_FUEL, "no fuel gauge answered\n");
    LOG_DEBUG(TAG_SENSOR, SENSOR_FUEL,
              "master[cfg=0x%x ifDis=0x%x scl=0x%x err=%u/0x%x to=%u] "
              "slave[cfg=0x%x ifDis=0x%x scl=0x%x err=%u/0x%x to=%u]\n",
              (unsigned)gGauge[kMaster].config, (unsigned)gGauge[kMaster].ifDis,
              (unsigned)gGauge[kMaster].sclRaw, (unsigned)gGauge[kMaster].bus.error,
              (unsigned)gGauge[kMaster].bus.error_status, (unsigned)gGauge[kMaster].bus.timeouts,
              (unsigned)gGauge[kSlave].config, (unsigned)gGauge[kSlave].ifDis,
              (unsigned)gGauge[kSlave].sclRaw, (unsigned)gGauge[kSlave].bus.error,
              (unsigned)gGauge[kSlave].bus.error_status, (unsigned)gGauge[kSlave].bus.timeouts);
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

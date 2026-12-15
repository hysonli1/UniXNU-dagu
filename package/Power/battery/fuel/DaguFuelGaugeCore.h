/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* dagu battery fuel-gauge core: the BQ27Z561 register map and the 1S2P combine, with no
 * IOKit, no MMIO and no logging, so a host test can drive it.
 *
 * The board carries *two* TI BQ27Z561 gauges, each wired to one half of the 1S2P pack:
 * the master on QUPv3 wrap1 SE13 (DTS qupv3_se13_i2c, i2c@a94000) and the slave on wrap0
 * SE0 (DTS qupv3_se0_i2c, i2c@980000), both at SMBus slave address 0x55. Each gauge sees
 * its own cell voltage, its own half of the pack current, and half of the pack capacity,
 * so the pack-level numbers have to be recombined here:
 *   - voltage is the *1S* cell voltage: one cell, so MAX(master, slave);
 *   - capacity and current are per-half: REM/FCC/design sum, currents add;
 *   - RSOC is weighted by each gauge's FCC (a pack whose halves age differently would
 *     otherwise report the average of two unrelated percentages);
 *   - temperature, cycle count and the time estimates are MAX (the hotter/higher half
 *     is the one that limits or describes the pack; 0xFFFF means "gauge does not know").
 *
 * Every register below is a 16-bit little-endian SMBus word, straight out of the vendor
 * driver (refs/dagu/Xiaomi_Kernel_OpenSource/drivers/power/supply/qcom/bq27z561_fg_dagu.c,
 * bq27z561_regs[] at lines 110-131). The two currents are reported by the chip with the
 * opposite sign convention to the one IOPMPowerSource wants (IOPMPowerSource: negative is
 * discharging, which is the convention DaguFuelSample documents; the chip reports the
 * opposite). Each gauge's current is therefore negated once, and the pack current is the
 * sum of the two negated halves.
 *
 * DaguFuelGauge.cpp owns the serial engines and fills DaguRawGauge; this file only turns
 * those words into the frozen DaguFuelSample the hub publishes.
 *
 * Include paths: "types.h" from package/common, "DaguBatteryTypes.h" from
 * package/Power/battery/source. */
#ifndef DAGU_FUEL_GAUGE_CORE_H
#define DAGU_FUEL_GAUGE_CORE_H

#include "types.h"
#include "DaguBatteryTypes.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- SMBus register map (bq27z561_regs[] in bq27z561_fg_dagu.c) ---- */
#define DAGU_FG_REG_TEMP 0x06u   /* 0.1 K, u16 */
#define DAGU_FG_REG_VOLT 0x08u   /* mV, u16 */
#define DAGU_FG_REG_FLAGS 0x0Au  /* battery status / flags, u16 */
#define DAGU_FG_REG_CN 0x0Cu     /* instant current, s16, positive = discharging */
#define DAGU_FG_REG_RM 0x10u     /* remaining capacity, mAh, u16 */
#define DAGU_FG_REG_FCC 0x12u    /* full charge capacity, mAh, u16 */
#define DAGU_FG_REG_AI 0x14u     /* average current, s16, positive = discharging */
#define DAGU_FG_REG_TTE 0x16u    /* time to empty, minutes, u16 */
#define DAGU_FG_REG_TTF 0x18u    /* time to full, minutes, u16 */
#define DAGU_FG_REG_CC 0x2Au     /* cycle count, u16 */
#define DAGU_FG_REG_SOC 0x2Cu    /* relative state of charge, percent, u16 */
#define DAGU_FG_REG_DC 0x3Cu     /* design capacity, mAh, u16 */

/* "The gauge does not know": TTE/TTF read 0xFFFF until the pack has a usable estimate. */
#define DAGU_FG_UNKNOWN ((UINT16)0xFFFFu)
/* Design capacity when neither gauge programmed one (the board's two 4500 mAh halves). */
#define DAGU_FG_DESIGN_FALLBACK_MAH ((UINT16)9000u)
#define DAGU_FG_MAX_RSOC ((UINT8)100u)

/* Kelvin-to-centidegree offset: Temperature() is 0.1 K, so 2981 (298.1 K) - 2731 = 250 =
 * 25.0 degC. The vendor driver subtracts 2730; 2731 keeps 0.1 K and 0.1 degC on the same
 * scale, which is what DaguFuelSample.tempDeciC documents. */
#define DAGU_FG_KELVIN_DECIK ((UINT16)2731u)

/* One gauge as it answered this poll. ok is FALSE when any register read failed, in which
 * case the other gauge still describes the pack (or, if both failed, the sample is
 * invalid); the word fields keep whatever the failed exchange left behind, which is why
 * every consumer must look at ok first. */
typedef struct {
    BOOL ok;
    UINT16 tempRaw;     /* 0x06 */
    UINT16 voltMv;      /* 0x08 */
    UINT16 flags;       /* 0x0A */
    UINT16 currInstRaw; /* 0x0C */
    UINT16 currAvgRaw;  /* 0x14 */
    UINT16 rmMah;       /* 0x10 */
    UINT16 fccMah;      /* 0x12 */
    UINT16 dcMah;       /* 0x3C */
    UINT16 cc;          /* 0x2A */
    UINT16 rsoc;        /* 0x2C */
    UINT16 tteMin;      /* 0x16 */
    UINT16 ttfMin;      /* 0x18 */
} DaguRawGauge;

/* ---- small helpers (header-only so the host test checks the real ones) ---- */

static inline UINT16 dagu_fg_clamp16(UINT32 value)
{
    return value > 0xFFFFu ? (UINT16)0xFFFFu : (UINT16)value;
}

static inline UINT8 dagu_fg_clamp_pct(UINT32 value)
{
    return value > (UINT32)DAGU_FG_MAX_RSOC ? DAGU_FG_MAX_RSOC : (UINT8)value;
}

/* The chip reports positive = discharging; IOPMPowerSource wants negative = discharging. */
static inline INT32 dagu_fg_current_ma(UINT16 raw)
{
    return -(INT32)(INT16)raw;
}

/* 0.1 K -> 0.1 degC. */
static inline INT16 dagu_fg_temp_decic(UINT16 raw)
{
    return (INT16)((INT32)raw - (INT32)DAGU_FG_KELVIN_DECIK);
}

/* The larger of two 16-bit readings where 0xFFFF means "unknown": an unknown side never
 * wins against a known one, and two unknowns stay unknown. */
static inline UINT16 dagu_fg_max_valid(UINT16 a, UINT16 b)
{
    if (a == DAGU_FG_UNKNOWN) return b;
    if (b == DAGU_FG_UNKNOWN) return a;
    return a > b ? a : b;
}

/* Capacity sums saturate instead of wrapping (a stuck gauge must not report 0 mAh). */
static inline UINT16 dagu_fg_sum16(UINT16 a, UINT16 b)
{
    return dagu_fg_clamp16((UINT32)a + (UINT32)b);
}

/* Design capacity falls back to the board's pack size when the gauge has none programmed. */
static inline UINT16 dagu_fg_design_or_default(UINT32 designMah)
{
    return designMah ? dagu_fg_clamp16(designMah) : DAGU_FG_DESIGN_FALLBACK_MAH;
}

/* RSOC of a 1S2P pack: FCC-weighted when either gauge reports capacity, else the plain
 * average. Both halves are clamped first so one lying gauge cannot drag the pack past
 * 0..100. */
static inline UINT8 dagu_fg_rsoc_1s2p(UINT16 rsocA, UINT16 fccA, UINT16 rsocB, UINT16 fccB)
{
    const UINT32 fccSum = (UINT32)fccA + (UINT32)fccB;
    const UINT32 socA = dagu_fg_clamp_pct(rsocA), socB = dagu_fg_clamp_pct(rsocB);
    if (!fccSum) return dagu_fg_clamp_pct((socA + socB) / 2u);
    return dagu_fg_clamp_pct((socA * (UINT32)fccA + socB * (UINT32)fccB) / fccSum);
}

/* ---- combine ---- */

/* Clears every field, including the reserved one, so a caller can never publish stale
 * bytes from its stack. Byte-wise so a field added to the frozen struct is cleared too. */
static inline VOID dagu_fuel_sample_zero(DaguFuelSample *out)
{
    UINTN index;
    for (index = 0; index < sizeof *out; ++index) ((UINT8 *)out)[index] = 0;
}

/* One online gauge describes the whole pack by itself: its cell voltage is the pack
 * voltage and its half-capacity current is the pack current. bit is 1 for the master and
 * 2 for the slave, matching DaguFuelSample.gaugesOnline. */
static inline VOID dagu_fg_single_gauge(const DaguRawGauge *gauge, UINT8 bit, DaguFuelSample *out)
{
    out->valid = (BOOL)1;
    out->gaugesOnline = bit;
    out->rsocPct = dagu_fg_clamp_pct(gauge->rsoc);
    out->voltageMv = gauge->voltMv;
    out->currentMa = dagu_fg_current_ma(gauge->currInstRaw);
    out->avgCurrentMa = dagu_fg_current_ma(gauge->currAvgRaw);
    out->tempDeciC = dagu_fg_temp_decic(gauge->tempRaw);
    out->remMah = gauge->rmMah;
    out->fccMah = gauge->fccMah;
    out->designMah = dagu_fg_design_or_default(gauge->dcMah);
    out->cycleCount = gauge->cc;
    out->tteMin = gauge->tteMin;
    out->ttfMin = gauge->ttfMin;
    out->flagsMaster = (bit & 1u) ? gauge->flags : (UINT16)0u;
    out->flagsSlave = (bit & 2u) ? gauge->flags : (UINT16)0u;
}

/* DaguRawGauge x2 -> the frozen DaguFuelSample. Either pointer may be NULL and either
 * gauge may have failed: the master (bit0, SE13) and slave (bit1, SE0) are independent
 * engines, so one dead gauge degrades the pack numbers instead of losing them. Both dead
 * leaves *out zeroed with valid = FALSE. */
static inline VOID dagu_fg_combine(const DaguRawGauge *master, const DaguRawGauge *slave,
                                   DaguFuelSample *out)
{
    if (!out) return;
    dagu_fuel_sample_zero(out);

    const BOOL masterOk = (master && master->ok) ? (BOOL)1 : (BOOL)0;
    const BOOL slaveOk = (slave && slave->ok) ? (BOOL)1 : (BOOL)0;
    if (!masterOk && !slaveOk) return; /* valid stays FALSE */

    if (masterOk && slaveOk) {
        out->valid = (BOOL)1;
        out->gaugesOnline = 3u; /* bit0 = master (SE13), bit1 = slave (SE0) */
        /* One cell on both halves of the parallel pack: the higher reading is the cell. */
        out->voltageMv = master->voltMv > slave->voltMv ? master->voltMv : slave->voltMv;
        out->remMah = dagu_fg_sum16(master->rmMah, slave->rmMah);
        out->fccMah = dagu_fg_sum16(master->fccMah, slave->fccMah);
        out->designMah = dagu_fg_design_or_default((UINT32)master->dcMah + (UINT32)slave->dcMah);
        /* Each half carries half the pack current; the per-gauge negation and the sum
         * commute, so the pack current is the sum of the two negated halves. */
        out->currentMa = dagu_fg_current_ma(master->currInstRaw) +
                         dagu_fg_current_ma(slave->currInstRaw);
        out->avgCurrentMa = dagu_fg_current_ma(master->currAvgRaw) +
                            dagu_fg_current_ma(slave->currAvgRaw);
        out->rsocPct = dagu_fg_rsoc_1s2p(master->rsoc, master->fccMah, slave->rsoc, slave->fccMah);
        const INT16 masterTemp = dagu_fg_temp_decic(master->tempRaw);
        const INT16 slaveTemp = dagu_fg_temp_decic(slave->tempRaw);
        out->tempDeciC = masterTemp > slaveTemp ? masterTemp : slaveTemp;
        out->cycleCount = master->cc > slave->cc ? master->cc : slave->cc;
        out->tteMin = dagu_fg_max_valid(master->tteMin, slave->tteMin);
        out->ttfMin = dagu_fg_max_valid(master->ttfMin, slave->ttfMin);
        out->flagsMaster = master->flags;
        out->flagsSlave = slave->flags;
        return;
    }

    if (masterOk) dagu_fg_single_gauge(master, 1u, out);
    else dagu_fg_single_gauge(slave, 2u, out);
}

#ifdef __cplusplus
}
#endif

#endif /* DAGU_FUEL_GAUGE_CORE_H */

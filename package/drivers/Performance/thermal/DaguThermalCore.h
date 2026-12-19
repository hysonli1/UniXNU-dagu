// SPDX-License-Identifier: BSD-2-Clause-Patent
// Unified whole-machine thermal-control core for dagu (Xiaomi Pad 6 Pro, SM8250-AC).
//
// The vendor's user-space thermal engine (refs/dagu/android-perf-dump/sysfs/
// thermal-normal-decrypt.txt) does three things on a 2 s cadence:
//
//   1. VIRTUAL-SENSOR computes a weighted "skin" temperature from five board NTC sensors -- the
//      PMIC ADC5 channels named by this board's FDT `thermal-sensors` / `io-channels`:
//
//        weight 109  cpu_therm      sensor.adc.skin            (PM8150  0x4D)
//        weight 245  wifi_therm     sensor.adc.wifi            (PM8150L 0x4D)
//        weight 34   quiet_therm    sensor.adc.quiet           (PM8150  0x4E)
//        weight 56   charger_therm0 sensor.adc.chg_temp        (PM8150B 0x09)
//        weight 550  battery        power.battery.temp_deci_c  (0.1 C -> mC)
//
//      weight_sum 1000, compensation 21 mC:
//        vskin_mc = (109*skin + 245*wifi + 34*quiet + 56*chg + 550*batt) / 1000 + 21
//
//      The two die zones (sensor.tsens.cpu / sensor.tsens.gpu) are deliberately NOT weighted
//      inputs: they only feed the chip hard ceiling in (3) below. Wave 2-r2 on the device proved
//      the point -- with the die zones carrying weights 109 + 245 a cold 28 C pack produced a
//      39.36 C vskin and the GPU was pinned at 525 MHz before the skin was ever warm.
//
//   2. SS-CPU4 (Gold, CPU4..6) and SS-CPU7 (Prime, CPU7) select a frequency ladder with
//      separate trig/clr thresholds (the hysteresis is what keeps a temperature sitting on a
//      rung from toggling every 2 s), and MONITOR-GPU selects one of three GPU rungs.
//      The stock Gold/Prime ladders are the eight vendor rows below; the stock ceiling is
//      2419 MHz (Gold) and 2842 MHz (Prime). Prime's 3187 MHz row (cc=3) is refused by EPSS
//      and is deliberately not a rung here either.
//
//      The vendor GPU monitor uses 35/40/45 C. That trips on the first poll after a cold boot
//      (the tablet idles around 35 C), and Wave 3 on-device testing showed a 38 C vskin on a
//      cold charging pack still cut the GPU from 670 to 525 MHz while the battery sat at 31.3 C.
//      The default policy therefore shifts only the GPU triggers to 42/46/50 C (clears 39/43/47)
//      while keeping the same three frequency caps (525/442/305 MHz). Setting `strictStock`
//      (or DAGU_THERMAL_STRICT_STOCK=1) restores the exact vendor 35/40/45 triggers. The CPU
//      Gold/Prime ladders and the TSENS chip hard ceilings below are unchanged.
//
//   3. Below the vendor config we add the chip-hard-ceiling "double insurance" on the raw
//      TSENS readings, applied as an independent min() over the vskin ladder:
//        tsens CPU: >=78/73 C -> Gold<=1958, Prime<=2170
//                   >=85/80 C -> Gold<=1478, Prime<=1632
//                   >=93/88 C -> Gold<=941,  Prime<=1075  (near the vendor 95 C HAL severe)
//        tsens GPU: >=82/77 C -> GPU<=525; >=88/83 C -> GPU<=442; >=93/88 C -> GPU<=305.
//
// Safety rules kept here (all pure, zero IOKit, zero XNU, zero libc, zero global state):
//
//   - A sensor that is not ready (HWMonitor read failed or stale) simply drops out of the
//     weighted sum. With all five present the vendor formula divides by the declared
//     weight_sum 1000 (the five weights themselves total 994); when one or more are missing
//     and the remaining weights still total >= 500, the vskin is normalised by that remaining
//     weight sum. Otherwise (in particular when battery, weight 550, is absent) the vskin is
//     NOT trusted and the policy degrades to the known conservative ceiling
//     1766 / 1978 / 670 MHz (the same numbers as the conservative boot mode) with
//     caps->tsensFallback = TRUE. Conservative caps are still min()'d with any valid TSENS
//     hard ceiling.
//   - The TSENS hard-ceiling state latches: a failed TSENS read keeps the last ceiling rather
//     than releasing it. The vskin ladder is reset to its base rung while vskin is untrusted,
//     so recovery can never inherit a stale low-throttle rung.
//   - caps->goldCapMhz / primeCapMhz / gpuCapMhz are the authoritative ceilings; the Level
//     fields are the effective ladder index (0 = default ceiling, N = the highest rung whose
//     ceiling is still >= the published MHz) for telemetry.
//
// Language: C++11 and later, no exceptions, no RTTI, no floating point.
#ifndef DAGU_THERMAL_CORE_H
#define DAGU_THERMAL_CORE_H

#include "types.h"

// ---------------------------------------------------------------------------------------------
// Weighted skin formula (thermal-normal-decrypt.txt [VIRTUAL-SENSOR]).

#define DAGU_THERMAL_WEIGHT_CPU       109u
#define DAGU_THERMAL_WEIGHT_WLAN      245u
#define DAGU_THERMAL_WEIGHT_QUIET     34u
#define DAGU_THERMAL_WEIGHT_CHG       56u
#define DAGU_THERMAL_WEIGHT_BATT      550u
#define DAGU_THERMAL_WEIGHT_SUM       1000u
#define DAGU_THERMAL_WEIGHT_MIN       500u
#define DAGU_THERMAL_COMPENSATION_MC  21

// Which of the five weighted inputs are valid in DaguThermalInput::haveMask.
#define DAGU_THERMAL_HAVE_CPU         (1u << 0)
#define DAGU_THERMAL_HAVE_WLAN        (1u << 1)
#define DAGU_THERMAL_HAVE_QUIET       (1u << 2)
#define DAGU_THERMAL_HAVE_CHG         (1u << 3)
#define DAGU_THERMAL_HAVE_BATT        (1u << 4)
#define DAGU_THERMAL_HAVE_ALL         (DAGU_THERMAL_HAVE_CPU | DAGU_THERMAL_HAVE_WLAN | \
                                       DAGU_THERMAL_HAVE_QUIET | DAGU_THERMAL_HAVE_CHG | \
                                       DAGU_THERMAL_HAVE_BATT)

// ---------------------------------------------------------------------------------------------
// Ladder geometry.

#define DAGU_THERMAL_STEP_MAX         8u  // Gold and Prime each have eight vendor rungs
#define DAGU_THERMAL_GPU_STEP_MAX     3u
#define DAGU_THERMAL_TSENS_STEP_MAX   3u

// Default ceilings (the vendor's top non-thermal row; Prime 2842, never 3187).
#define DAGU_THERMAL_GOLD_DEFAULT_MHZ  2419u
#define DAGU_THERMAL_PRIME_DEFAULT_MHZ 2842u
#define DAGU_THERMAL_GPU_DEFAULT_MHZ   670u

// Safe fallback when the weighted skin cannot be trusted (conservative boot ceiling).
#define DAGU_THERMAL_FALLBACK_GOLD_MHZ  1766u
#define DAGU_THERMAL_FALLBACK_PRIME_MHZ 1978u
#define DAGU_THERMAL_FALLBACK_GPU_MHZ   670u

// ---------------------------------------------------------------------------------------------
// Input: five weighted temperatures + the two raw TSENS readings (all mC).

typedef struct DaguThermalInput {
    INT32 cpuMc;        // sensor.adc.skin   board NTC (cpu_therm, weight 109) -- NOT the die zone
    INT32 wlanMc;       // sensor.adc.wifi   board NTC (wifi_therm, weight 245) -- NOT the die zone
    INT32 quietMc;      // sensor.adc.quiet  board NTC (quiet_therm, weight 34)
    INT32 chgMc;        // sensor.adc.chg_temp board NTC (charger_therm0, weight 56)
    INT32 battMc;       // power.battery.temp_deci_c * 100 (battery, weight 550)
    UINT32 haveMask;    // DAGU_THERMAL_HAVE_* bits for the five weighted inputs above; an
                        // unready board NTC clears its own bit and is renormalised away -- it is
                        // never back-filled with a die zone
    INT32 tsensCpuMc;   // sensor.tsens.cpu raw die zone: hard ceiling only (78/85/93 C)
    INT32 tsensGpuMc;   // sensor.tsens.gpu raw die zone: hard ceiling only (82/88/93 C)
    BOOL haveTsensCpu;  // tsensCpuMc is a valid reading this round
    BOOL haveTsensGpu;  // tsensGpuMc is a valid reading this round
} DaguThermalInput;

// Output policy. `valid` is TRUE whenever the state machine produced a cap set (including the
// conservative fallback). `tsensFallback` reports that the weighted skin was not trusted this
// round. `tsensClamped` reports that a TSENS hard ceiling is stricter than the vskin/fallback
// ceiling for at least one cluster.
typedef struct DaguThermalCaps {
    BOOL valid;
    INT32 vskinMc;
    UINT32 goldCapMhz;
    UINT32 primeCapMhz;
    UINT32 gpuCapMhz;
    UINT8 goldLevel;
    UINT8 primeLevel;
    UINT8 gpuLevel;
    BOOL tsensFallback;
    BOOL tsensClamped;
} DaguThermalCaps;

// Hysteresis state. POD, zero-initialisable: `goldLevel`/`primeLevel`/`gpuLevel` are the
// vskin rung (0..8 / 0..3), the tsens levels are the chip-ceiling rung (0..3), and strictStock
// selects the vendor 35/40/45 GPU triggers instead of the default 42/46/50.
typedef struct DaguThermalState {
    UINT8 goldLevel;
    UINT8 primeLevel;
    UINT8 gpuLevel;
    UINT8 tsensCpuLevel;
    UINT8 tsensGpuLevel;
    BOOL strictStock;
} DaguThermalState;

// ---------------------------------------------------------------------------------------------
// Vendor tables. trig[i] is the temperature that ENTERS rung i+1; clr[i] is the temperature
// that LEAVES rung i+1. The ceiling for rung N is kCaps[N] (index 0 = default ceiling).

static const INT32 kDaguThermalGoldTrig[DAGU_THERMAL_STEP_MAX] = {
    38000, 39000, 41000, 43000, 44000, 45000, 47000, 48000
};
static const INT32 kDaguThermalGoldClr[DAGU_THERMAL_STEP_MAX] = {
    36000, 38000, 39000, 41000, 43000, 44000, 46000, 47000
};
static const UINT32 kDaguThermalGoldCaps[DAGU_THERMAL_STEP_MAX + 1u] = {
    2419u, 2246u, 1958u, 1766u, 1478u, 1171u, 941u, 826u, 710u
};

static const INT32 kDaguThermalPrimeTrig[DAGU_THERMAL_STEP_MAX] = {
    38000, 39000, 40000, 41000, 43000, 44000, 45000, 48000
};
static const INT32 kDaguThermalPrimeClr[DAGU_THERMAL_STEP_MAX] = {
    36000, 38000, 39000, 40000, 41000, 43000, 44000, 47000
};
static const UINT32 kDaguThermalPrimeCaps[DAGU_THERMAL_STEP_MAX + 1u] = {
    2842u, 2458u, 2170u, 1862u, 1632u, 1402u, 1075u, 960u, 845u
};

// Default GPU policy: same 525/442/305 MHz caps, triggers 42/46/50 C and clears 39/43/47 C
// (vendor 35/40/45 with 33/37/43 clears); a cold 38 C vskin must not drop the GPU.
static const INT32 kDaguThermalGpuTrig[DAGU_THERMAL_GPU_STEP_MAX] = { 42000, 46000, 50000 };
static const INT32 kDaguThermalGpuClr[DAGU_THERMAL_GPU_STEP_MAX] = { 39000, 43000, 47000 };
// strictStock: the exact vendor MONITOR-GPU 35/40/45 C triggers (and 33/37/43 clears).
static const INT32 kDaguThermalGpuStockTrig[DAGU_THERMAL_GPU_STEP_MAX] = { 35000, 40000, 45000 };
static const INT32 kDaguThermalGpuStockClr[DAGU_THERMAL_GPU_STEP_MAX] = { 33000, 37000, 43000 };
static const UINT32 kDaguThermalGpuCaps[DAGU_THERMAL_GPU_STEP_MAX + 1u] = {
    670u, 525u, 442u, 305u
};

// TSENS hard ceilings. Index 0 is the default ceiling (no extra restriction).
static const INT32 kDaguThermalTsensCpuTrig[DAGU_THERMAL_TSENS_STEP_MAX] = {
    78000, 85000, 93000
};
static const INT32 kDaguThermalTsensCpuClr[DAGU_THERMAL_TSENS_STEP_MAX] = {
    73000, 80000, 88000
};
static const UINT32 kDaguThermalTsensGoldCaps[DAGU_THERMAL_TSENS_STEP_MAX + 1u] = {
    2419u, 1958u, 1478u, 941u
};
static const UINT32 kDaguThermalTsensPrimeCaps[DAGU_THERMAL_TSENS_STEP_MAX + 1u] = {
    2842u, 2170u, 1632u, 1075u
};

static const INT32 kDaguThermalTsensGpuTrig[DAGU_THERMAL_TSENS_STEP_MAX] = {
    82000, 88000, 93000
};
static const INT32 kDaguThermalTsensGpuClr[DAGU_THERMAL_TSENS_STEP_MAX] = {
    77000, 83000, 88000
};
static const UINT32 kDaguThermalTsensGpuCaps[DAGU_THERMAL_TSENS_STEP_MAX + 1u] = {
    670u, 525u, 442u, 305u
};

// ---------------------------------------------------------------------------------------------
// Helpers.

// Zero a caps output (valid = FALSE).
static inline VOID dagu_thermal_caps_clear(DaguThermalCaps *out)
{
    if (out == nullptr) {
        return;
    }
    out->valid = false;
    out->vskinMc = 0;
    out->goldCapMhz = 0u;
    out->primeCapMhz = 0u;
    out->gpuCapMhz = 0u;
    out->goldLevel = 0u;
    out->primeLevel = 0u;
    out->gpuLevel = 0u;
    out->tsensFallback = false;
    out->tsensClamped = false;
}

// Reset every rung to the default ceiling. strictStock selects the vendor GPU triggers.
static inline VOID dagu_thermal_state_init(DaguThermalState *state, BOOL strictStock)
{
    if (state == nullptr) {
        return;
    }
    state->goldLevel = 0u;
    state->primeLevel = 0u;
    state->gpuLevel = 0u;
    state->tsensCpuLevel = 0u;
    state->tsensGpuLevel = 0u;
    state->strictStock = strictStock;
}

// Weighted skin temperature. Returns TRUE when the valid weight sum is >= 500 (the vskin is
// trusted); FALSE when it is not (the caller must fall back to the conservative ceiling).
// *outVskinMc receives the normalised value even below the threshold (best-effort telemetry),
// or 0 when no sensor is valid at all. Integer division truncates toward zero, matching the
// vendor's integer arithmetic.
//
// Divisor rule (this matters: the five vendor weights total 994, while the config's weight_sum
// is 1000): with all five inputs present the exact vendor formula is used, i.e. divide by
// DAGU_THERMAL_WEIGHT_SUM (1000). When one or more inputs are missing, the remaining weights
// are normalised by their own sum ("按已就绪传感器的权重归一化"), e.g. missing wlan -> /749.
static inline BOOL dagu_thermal_vskin(const DaguThermalInput *in, INT32 *outVskinMc)
{
    if (outVskinMc == nullptr) {
        return false;
    }
    *outVskinMc = 0;
    if (in == nullptr) {
        return false;
    }

    INT64 weighted = 0;
    UINT32 weight = 0u;
    if ((in->haveMask & DAGU_THERMAL_HAVE_CPU) != 0u) {
        weighted += (INT64)DAGU_THERMAL_WEIGHT_CPU * (INT64)in->cpuMc;
        weight += DAGU_THERMAL_WEIGHT_CPU;
    }
    if ((in->haveMask & DAGU_THERMAL_HAVE_WLAN) != 0u) {
        weighted += (INT64)DAGU_THERMAL_WEIGHT_WLAN * (INT64)in->wlanMc;
        weight += DAGU_THERMAL_WEIGHT_WLAN;
    }
    if ((in->haveMask & DAGU_THERMAL_HAVE_QUIET) != 0u) {
        weighted += (INT64)DAGU_THERMAL_WEIGHT_QUIET * (INT64)in->quietMc;
        weight += DAGU_THERMAL_WEIGHT_QUIET;
    }
    if ((in->haveMask & DAGU_THERMAL_HAVE_CHG) != 0u) {
        weighted += (INT64)DAGU_THERMAL_WEIGHT_CHG * (INT64)in->chgMc;
        weight += DAGU_THERMAL_WEIGHT_CHG;
    }
    if ((in->haveMask & DAGU_THERMAL_HAVE_BATT) != 0u) {
        weighted += (INT64)DAGU_THERMAL_WEIGHT_BATT * (INT64)in->battMc;
        weight += DAGU_THERMAL_WEIGHT_BATT;
    }

    if (weight == 0u) {
        return false;
    }
    const BOOL allPresent = (in->haveMask & DAGU_THERMAL_HAVE_ALL) == DAGU_THERMAL_HAVE_ALL;
    const UINT32 divisor = allPresent ? DAGU_THERMAL_WEIGHT_SUM : weight;
    const INT64 normalized = weighted / (INT64)divisor;
    *outVskinMc = (INT32)(normalized + (INT64)DAGU_THERMAL_COMPENSATION_MC);
    return weight >= DAGU_THERMAL_WEIGHT_MIN;
}

// One hysteretic ladder. Rising enters rung i+1 at trig[i]; falling leaves rung i+1 only below
// clr[i]. Triggers and clears are ordered so the two loops can never fight each other.
static inline UINT32 dagu_thermal_ladder_step(UINT32 level, UINT32 maxLevel, INT32 tempMc,
                                              const INT32 *trig, const INT32 *clr)
{
    if (level > maxLevel) {
        level = maxLevel;
    }
    while ((level < maxLevel) && (tempMc >= trig[level])) {
        level++;
    }
    while ((level > 0u) && (tempMc < clr[level - 1u])) {
        level--;
    }
    return level;
}

// Largest rung whose ceiling is still >= capMhz (0 when capMhz exceeds the default ceiling).
static inline UINT32 dagu_thermal_effective_level(const UINT32 *caps, UINT32 maxLevel,
                                                  UINT32 capMhz)
{
    for (UINT32 level = maxLevel;; level--) {
        if (caps[level] >= capMhz) {
            return level;
        }
        if (level == 0u) {
            return 0u;
        }
    }
}

// The one decision function. Returns TRUE and fills *out when state and in are non-null;
// returns FALSE (with *out cleared) on bad arguments.
static inline BOOL dagu_thermal_step(DaguThermalState *state, const DaguThermalInput *in,
                                     DaguThermalCaps *out)
{
    if (out == nullptr) {
        return false;
    }
    dagu_thermal_caps_clear(out);
    if ((state == nullptr) || (in == nullptr)) {
        return false;
    }

    INT32 vskinMc = 0;
    const BOOL vskinValid = dagu_thermal_vskin(in, &vskinMc);

    // TSENS hard ceilings latch: an unavailable reading keeps the last rung (fail-safe).
    if (in->haveTsensCpu) {
        state->tsensCpuLevel = (UINT8)dagu_thermal_ladder_step(
            state->tsensCpuLevel, DAGU_THERMAL_TSENS_STEP_MAX, in->tsensCpuMc,
            kDaguThermalTsensCpuTrig, kDaguThermalTsensCpuClr);
    }
    if (in->haveTsensGpu) {
        state->tsensGpuLevel = (UINT8)dagu_thermal_ladder_step(
            state->tsensGpuLevel, DAGU_THERMAL_TSENS_STEP_MAX, in->tsensGpuMc,
            kDaguThermalTsensGpuTrig, kDaguThermalTsensGpuClr);
    }

    UINT32 goldBase = 0u;
    UINT32 primeBase = 0u;
    UINT32 gpuBase = 0u;
    if (vskinValid) {
        state->goldLevel = (UINT8)dagu_thermal_ladder_step(
            state->goldLevel, DAGU_THERMAL_STEP_MAX, vskinMc,
            kDaguThermalGoldTrig, kDaguThermalGoldClr);
        state->primeLevel = (UINT8)dagu_thermal_ladder_step(
            state->primeLevel, DAGU_THERMAL_STEP_MAX, vskinMc,
            kDaguThermalPrimeTrig, kDaguThermalPrimeClr);
        const INT32 *gpuTrig = (state->strictStock != false) ? kDaguThermalGpuStockTrig
                                                             : kDaguThermalGpuTrig;
        const INT32 *gpuClr = (state->strictStock != false) ? kDaguThermalGpuStockClr
                                                            : kDaguThermalGpuClr;
        state->gpuLevel = (UINT8)dagu_thermal_ladder_step(
            state->gpuLevel, DAGU_THERMAL_GPU_STEP_MAX, vskinMc, gpuTrig, gpuClr);
        goldBase = kDaguThermalGoldCaps[state->goldLevel];
        primeBase = kDaguThermalPrimeCaps[state->primeLevel];
        gpuBase = kDaguThermalGpuCaps[state->gpuLevel];
    } else {
        // Untrusted vskin: conservative ceiling, and clear the vskin rungs so recovery starts
        // from the base rung instead of inheriting an old low-throttle rung.
        state->goldLevel = 0u;
        state->primeLevel = 0u;
        state->gpuLevel = 0u;
        goldBase = DAGU_THERMAL_FALLBACK_GOLD_MHZ;
        primeBase = DAGU_THERMAL_FALLBACK_PRIME_MHZ;
        gpuBase = DAGU_THERMAL_FALLBACK_GPU_MHZ;
    }

    UINT32 goldCap = goldBase;
    UINT32 primeCap = primeBase;
    UINT32 gpuCap = gpuBase;
    const UINT32 tsensGold = kDaguThermalTsensGoldCaps[state->tsensCpuLevel];
    const UINT32 tsensPrime = kDaguThermalTsensPrimeCaps[state->tsensCpuLevel];
    const UINT32 tsensGpu = kDaguThermalTsensGpuCaps[state->tsensGpuLevel];
    if (tsensGold < goldCap) {
        goldCap = tsensGold;
    }
    if (tsensPrime < primeCap) {
        primeCap = tsensPrime;
    }
    if (tsensGpu < gpuCap) {
        gpuCap = tsensGpu;
    }

    out->valid = true;
    out->vskinMc = vskinMc;
    out->goldCapMhz = goldCap;
    out->primeCapMhz = primeCap;
    out->gpuCapMhz = gpuCap;
    out->goldLevel = (UINT8)dagu_thermal_effective_level(kDaguThermalGoldCaps,
                                                         DAGU_THERMAL_STEP_MAX, goldCap);
    out->primeLevel = (UINT8)dagu_thermal_effective_level(kDaguThermalPrimeCaps,
                                                          DAGU_THERMAL_STEP_MAX, primeCap);
    out->gpuLevel = (UINT8)dagu_thermal_effective_level(kDaguThermalGpuCaps,
                                                        DAGU_THERMAL_GPU_STEP_MAX, gpuCap);
    out->tsensFallback = !vskinValid;
    out->tsensClamped = (goldCap < goldBase) || (primeCap < primeBase) || (gpuCap < gpuBase);
    return true;
}

#endif /* DAGU_THERMAL_CORE_H */

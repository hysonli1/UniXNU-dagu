/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host tests for package/drivers/Performance/thermal (DaguThermalCore.h + DaguThermal.h).
 *
 * Two halves, both with -Wall -Wextra -Werror under -fsanitize=address,undefined:
 *
 *   1. DaguThermalCore.h -- the pure policy: the vendor-weighted skin formula (109/245/34/56/550,
 *      weight_sum 1000, compensation 21), the partial-sensor normalisation and weight>=500 gate,
 *      the conservative 1766/1978/670 fallback when the skin is untrusted, every Gold (8), Prime
 *      (8) and GPU (3) rung in both directions with the trig/clr deadband, the strictStock GPU
 *      trigger set (vendor 35/40/45), and the TSENS chip hard-ceiling ladders (CPU 78/85/93 C,
 *      GPU 82/88/93 C) applied as an independent min() with 5 C hysteresis and fail-safe latching.
 *
 *   2. DaguThermal.h -- the HWMonitor shell, linked against the REAL HwMonRegistry
 *      (package/core/Common/hwmonitor/core/HwMonRegistry.cpp), not a stub: exactly four "perf"
 *      slots with the promised paths/units/types/levels, DETAIL opened on the "sensor" group so
 *      the seven input sensors can publish, the 0.1 C -> mC battery conversion, the weighted skin
 *      and cap values published on every poll, the DETAIL mask gate on the caps nodes, the
 *      lock-free caps cache, the fallback path when the sensors are invalidated, and recovery.
 *
 * Build/run: package/drivers/Performance/thermal/tests/run-host-tests.sh.
 */
#include "DaguThermalCore.h"
#include "DaguThermal.h"
#include "hwmonitor/HWMonitor.h"
#include "hwmonitor/core/HwMonRegistry.h"

#include <cstdio>
#include <cstring>

static UINT32 gChecks;
static UINT32 gFailures;

static VOID Check(BOOL ok, const CHAR8 *what)
{
    gChecks++;
    if (!ok) {
        std::printf("FAIL %s\n", what);
        gFailures++;
    }
}

static VOID CheckEqU32(UINT32 actual, UINT32 expected, const CHAR8 *what)
{
    gChecks++;
    if (actual != expected) {
        std::printf("FAIL %s (got %u, want %u)\n", what, (unsigned)actual, (unsigned)expected);
        gFailures++;
    }
}

static VOID CheckEqI32(INT32 actual, INT32 expected, const CHAR8 *what)
{
    gChecks++;
    if (actual != expected) {
        std::printf("FAIL %s (got %d, want %d)\n", what, (int)actual, (int)expected);
        gFailures++;
    }
}

static VOID CheckEqU64(UINT64 actual, UINT64 expected, const CHAR8 *what)
{
    gChecks++;
    if (actual != expected) {
        std::printf("FAIL %s (got %llu, want %llu)\n", what, (unsigned long long)actual,
                    (unsigned long long)expected);
        gFailures++;
    }
}

/* ---------------------------------------------------------------------------------------------
 * Pinned vendor tables (refs/dagu/android-perf-dump/sysfs/thermal-normal-decrypt.txt and the
 * TSENS ceilings from DaguThermal.h/Core.h). Kept as literals so a header regression fails here. */

static const INT32 kGoldTrig[8] = { 38000, 39000, 41000, 43000, 44000, 45000, 47000, 48000 };
static const INT32 kGoldClr[8] = { 36000, 38000, 39000, 41000, 43000, 44000, 46000, 47000 };
static const UINT32 kGoldCaps[9] = { 2419, 2246, 1958, 1766, 1478, 1171, 941, 826, 710 };

static const INT32 kPrimeTrig[8] = { 38000, 39000, 40000, 41000, 43000, 44000, 45000, 48000 };
static const INT32 kPrimeClr[8] = { 36000, 38000, 39000, 40000, 41000, 43000, 44000, 47000 };
static const UINT32 kPrimeCaps[9] = { 2842, 2458, 2170, 1862, 1632, 1402, 1075, 960, 845 };

static const INT32 kGpuTrig[3] = { 42000, 46000, 50000 };
static const INT32 kGpuClr[3] = { 39000, 43000, 47000 };
static const INT32 kGpuStockTrig[3] = { 35000, 40000, 45000 };
static const INT32 kGpuStockClr[3] = { 33000, 37000, 43000 };
static const UINT32 kGpuCaps[4] = { 670, 525, 442, 305 };

static const INT32 kTsensCpuTrig[3] = { 78000, 85000, 93000 };
static const INT32 kTsensCpuClr[3] = { 73000, 80000, 88000 };
static const UINT32 kTsensGoldCaps[4] = { 2419, 1958, 1478, 941 };
static const UINT32 kTsensPrimeCaps[4] = { 2842, 2170, 1632, 1075 };

static const INT32 kTsensGpuTrig[3] = { 82000, 88000, 93000 };
static const INT32 kTsensGpuClr[3] = { 77000, 83000, 88000 };
static const UINT32 kTsensGpuCaps[4] = { 670, 525, 442, 305 };

/* --------------------------------------------------------------------------------------------- helpers */

static DaguThermalInput BattOnly(INT32 vskinMc)
{
    DaguThermalInput in{};
    in.haveMask = DAGU_THERMAL_HAVE_BATT;
    in.battMc = vskinMc - DAGU_THERMAL_COMPENSATION_MC;
    return in;
}

static BOOL StepBatt(DaguThermalState *state, INT32 vskinMc, DaguThermalCaps *caps)
{
    const DaguThermalInput in = BattOnly(vskinMc);
    return dagu_thermal_step(state, &in, caps);
}

static BOOL StepTsens(DaguThermalState *state, INT32 vskinMc, BOOL haveCpu, INT32 cpuMc,
                      BOOL haveGpu, INT32 gpuMc, DaguThermalCaps *caps)
{
    DaguThermalInput in = BattOnly(vskinMc);
    in.haveTsensCpu = haveCpu;
    in.tsensCpuMc = cpuMc;
    in.haveTsensGpu = haveGpu;
    in.tsensGpuMc = gpuMc;
    return dagu_thermal_step(state, &in, caps);
}

static VOID CheckClusterCaps(const DaguThermalCaps *caps, UINT32 cluster, UINT32 cap,
                             UINT32 level, const CHAR8 *what)
{
    UINT32 actualCap = 0;
    UINT32 actualLevel = 0;
    if (cluster == 0u) {
        actualCap = caps->goldCapMhz;
        actualLevel = caps->goldLevel;
    } else if (cluster == 1u) {
        actualCap = caps->primeCapMhz;
        actualLevel = caps->primeLevel;
    } else {
        actualCap = caps->gpuCapMhz;
        actualLevel = caps->gpuLevel;
    }
    gChecks++;
    if (actualCap != cap || actualLevel != level) {
        std::printf("FAIL %s (cap=%u level=%u want %u/%u)\n", what, (unsigned)actualCap,
                    (unsigned)actualLevel, (unsigned)cap, (unsigned)level);
        gFailures++;
    }
}

/* Walk one vskin ladder up and back down, checking the deadband at every boundary. */
static VOID RunBattLadder(UINT32 cluster, BOOL strictStock, const INT32 *trig, const INT32 *clr,
                          const UINT32 *capsTable, UINT32 maxLevel, const CHAR8 *name)
{
    DaguThermalState state;
    dagu_thermal_state_init(&state, strictStock);
    DaguThermalCaps caps;
    for (UINT32 i = 0u; i < maxLevel; i++) {
        Check(StepBatt(&state, trig[i] - 1, &caps), name);
        CheckClusterCaps(&caps, cluster, capsTable[i], i, name);
        Check(StepBatt(&state, trig[i], &caps), name);
        CheckClusterCaps(&caps, cluster, capsTable[i + 1u], i + 1u, name);
        Check(StepBatt(&state, clr[i], &caps), name);  /* equal to clr: deadband holds */
        CheckClusterCaps(&caps, cluster, capsTable[i + 1u], i + 1u, name);
        Check(StepBatt(&state, clr[i] - 1, &caps), name);
        CheckClusterCaps(&caps, cluster, capsTable[i], i, name);
    }
}

/* Same walk for the GPU via TSENS (vskin held cool at 30 C). */
static VOID RunTsensLadder(BOOL useGpu, const INT32 *trig, const INT32 *clr,
                           const UINT32 *capsTable, const UINT32 *effectiveLevels,
                           const UINT32 *goldTable, const UINT32 *primeTable, const CHAR8 *name)
{
    DaguThermalState state;
    dagu_thermal_state_init(&state, false);
    DaguThermalCaps caps;
    for (UINT32 i = 0u; i < 3u; i++) {
        for (UINT32 phase = 0u; phase < 4u; phase++) {
            INT32 temp = 0;
            UINT32 expectLevel = i;
            if (phase == 0u) {
                temp = trig[i] - 1;
                expectLevel = i;
            } else if (phase == 1u) {
                temp = trig[i];
                expectLevel = i + 1u;
            } else if (phase == 2u) {
                temp = clr[i];
                expectLevel = i + 1u;
            } else {
                temp = clr[i] - 1;
                expectLevel = i;
            }
            BOOL ok;
            if (useGpu) {
                ok = StepTsens(&state, 30000, false, 0, true, temp, &caps);
            } else {
                ok = StepTsens(&state, 30000, true, temp, false, 0, &caps);
            }
            Check(ok, name);
            if (useGpu) {
                CheckClusterCaps(&caps, 2u, capsTable[expectLevel], effectiveLevels[expectLevel],
                                 name);
            } else {
                CheckClusterCaps(&caps, 0u, goldTable[expectLevel], effectiveLevels[expectLevel],
                                 name);
                CheckClusterCaps(&caps, 1u, primeTable[expectLevel], effectiveLevels[expectLevel],
                                 name);
            }
            CheckEqU32(caps.tsensClamped ? 1u : 0u, (expectLevel > 0u) ? 1u : 0u, name);
            CheckEqU32(caps.tsensFallback ? 1u : 0u, 0u, name);
        }
    }
}

/* ---------------------------------------------------------------------------------------------
 * 1. Pinned inputs / constants. */

static VOID TestPinnedTables(VOID)
{
    CheckEqU32(DAGU_THERMAL_WEIGHT_CPU, 109, "cpu weight");
    CheckEqU32(DAGU_THERMAL_WEIGHT_WLAN, 245, "wlan weight");
    CheckEqU32(DAGU_THERMAL_WEIGHT_QUIET, 34, "quiet weight");
    CheckEqU32(DAGU_THERMAL_WEIGHT_CHG, 56, "charger weight");
    CheckEqU32(DAGU_THERMAL_WEIGHT_BATT, 550, "battery weight");
    CheckEqU32(DAGU_THERMAL_WEIGHT_SUM, 1000, "weight_sum");
    CheckEqU32(DAGU_THERMAL_WEIGHT_MIN, 500, "minimum valid weight");
    CheckEqI32(DAGU_THERMAL_COMPENSATION_MC, 21, "compensation");
    CheckEqU32(DAGU_THERMAL_GOLD_DEFAULT_MHZ, 2419, "gold default");
    CheckEqU32(DAGU_THERMAL_PRIME_DEFAULT_MHZ, 2842, "prime default");
    CheckEqU32(DAGU_THERMAL_GPU_DEFAULT_MHZ, 670, "gpu default");
    CheckEqU32(DAGU_THERMAL_FALLBACK_GOLD_MHZ, 1766, "gold fallback");
    CheckEqU32(DAGU_THERMAL_FALLBACK_PRIME_MHZ, 1978, "prime fallback");
    CheckEqU32(DAGU_THERMAL_FALLBACK_GPU_MHZ, 670, "gpu fallback");

    for (UINT32 i = 0u; i < 8u; i++) {
        CheckEqI32(kDaguThermalGoldTrig[i], kGoldTrig[i], "gold trig table");
        CheckEqI32(kDaguThermalGoldClr[i], kGoldClr[i], "gold clr table");
        CheckEqI32(kDaguThermalPrimeTrig[i], kPrimeTrig[i], "prime trig table");
        CheckEqI32(kDaguThermalPrimeClr[i], kPrimeClr[i], "prime clr table");
    }
    for (UINT32 i = 0u; i < 9u; i++) {
        CheckEqU32(kDaguThermalGoldCaps[i], kGoldCaps[i], "gold cap table");
        CheckEqU32(kDaguThermalPrimeCaps[i], kPrimeCaps[i], "prime cap table");
    }
    for (UINT32 i = 0u; i < 3u; i++) {
        CheckEqI32(kDaguThermalGpuTrig[i], kGpuTrig[i], "gpu trig table");
        CheckEqI32(kDaguThermalGpuClr[i], kGpuClr[i], "gpu clr table");
        CheckEqI32(kDaguThermalGpuStockTrig[i], kGpuStockTrig[i], "gpu stock trig table");
        CheckEqI32(kDaguThermalGpuStockClr[i], kGpuStockClr[i], "gpu stock clr table");
        CheckEqI32(kDaguThermalTsensCpuTrig[i], kTsensCpuTrig[i], "tsens cpu trig table");
        CheckEqI32(kDaguThermalTsensCpuClr[i], kTsensCpuClr[i], "tsens cpu clr table");
        CheckEqI32(kDaguThermalTsensGpuTrig[i], kTsensGpuTrig[i], "tsens gpu trig table");
        CheckEqI32(kDaguThermalTsensGpuClr[i], kTsensGpuClr[i], "tsens gpu clr table");
    }
    for (UINT32 i = 0u; i < 4u; i++) {
        CheckEqU32(kDaguThermalGpuCaps[i], kGpuCaps[i], "gpu cap table");
        CheckEqU32(kDaguThermalTsensGoldCaps[i], kTsensGoldCaps[i], "tsens gold cap table");
        CheckEqU32(kDaguThermalTsensPrimeCaps[i], kTsensPrimeCaps[i], "tsens prime cap table");
        CheckEqU32(kDaguThermalTsensGpuCaps[i], kTsensGpuCaps[i], "tsens gpu cap table");
    }
}

/* ---------------------------------------------------------------------------------------------
 * 2. Weighted skin formula. */

static VOID TestVskinFormula(VOID)
{
    DaguThermalInput all{};
    all.cpuMc = 36000;
    all.wlanMc = 37250;
    all.quietMc = 34500;
    all.chgMc = 36100;
    all.battMc = 38900;
    all.haveMask = DAGU_THERMAL_HAVE_CPU | DAGU_THERMAL_HAVE_WLAN | DAGU_THERMAL_HAVE_QUIET |
                   DAGU_THERMAL_HAVE_CHG | DAGU_THERMAL_HAVE_BATT;
    INT32 vskin = -1;
    Check(dagu_thermal_vskin(&all, &vskin), "all five sensors are a valid vskin");
    /* (109*36000 + 245*37250 + 34*34500 + 56*36100 + 550*38900) / 1000 + 21 == 37660 */
    CheckEqI32(vskin, 37660, "five-sensor weighted formula is exact");

    /* Wave 2-r3 cold-boot truth: the five weighted inputs are the board's NTC channels and the
     * die zones are not weighted at all. skin 52.0, wifi 34.0, quiet 25.3, chg 35.5, batt 28.0 C
     * with the die at 66/62 C gives
     *   (109*52000 + 245*34000 + 34*25300 + 56*35500 + 550*28000) / 1000 + 21 == 32267
     * Feeding the die zones into weights 109+245 instead (Wave 2-r2) gave 40653. */
    DaguThermalInput coldBoard{};
    coldBoard.cpuMc = 52000;
    coldBoard.wlanMc = 34000;
    coldBoard.quietMc = 25300;
    coldBoard.chgMc = 35500;
    coldBoard.battMc = 28000;
    coldBoard.haveMask = DAGU_THERMAL_HAVE_ALL;
    coldBoard.tsensCpuMc = 66000;
    coldBoard.tsensGpuMc = 62000;
    coldBoard.haveTsensCpu = true;
    coldBoard.haveTsensGpu = true;
    vskin = -1;
    Check(dagu_thermal_vskin(&coldBoard, &vskin), "cold board with a warm die is a valid vskin");
    CheckEqI32(vskin, 32267, "board-NTC skin is 32.267 C, not the 40.653 C die-weighted value");

    DaguThermalInput batt{};
    batt.haveMask = DAGU_THERMAL_HAVE_BATT;
    batt.battMc = 38000;
    vskin = -1;
    Check(dagu_thermal_vskin(&batt, &vskin), "battery alone (weight 550) is valid");
    CheckEqI32(vskin, 38021, "battery-only vskin is batt + 21");

    DaguThermalInput battQuiet{};
    battQuiet.haveMask = DAGU_THERMAL_HAVE_BATT | DAGU_THERMAL_HAVE_QUIET;
    battQuiet.quietMc = 35000;
    battQuiet.battMc = 38000;
    vskin = -1;
    Check(dagu_thermal_vskin(&battQuiet, &vskin), "batt+quiet weight 584 is valid");
    /* (34*35000 + 550*38000) / 584 + 21 == 37846 */
    CheckEqI32(vskin, 37846, "partial sensors normalise by their own weight sum (584)");
    CheckEqU32(584u, DAGU_THERMAL_WEIGHT_QUIET + DAGU_THERMAL_WEIGHT_BATT,
               "batt+quiet weight sum");

    DaguThermalInput noWlan{};
    noWlan.haveMask = DAGU_THERMAL_HAVE_CPU | DAGU_THERMAL_HAVE_QUIET | DAGU_THERMAL_HAVE_CHG |
                      DAGU_THERMAL_HAVE_BATT;
    noWlan.cpuMc = 35000;
    noWlan.quietMc = 34000;
    noWlan.chgMc = 37000;
    noWlan.battMc = 38000;
    vskin = -1;
    Check(dagu_thermal_vskin(&noWlan, &vskin), "missing wlan weight 749 is still valid");
    /* (109*35000 + 34*34000 + 56*37000 + 550*38000) / 749 + 21 == 37328 */
    CheckEqI32(vskin, 37328, "missing wlan normalises by 749");

    DaguThermalInput noBatt{};
    noBatt.haveMask = DAGU_THERMAL_HAVE_CPU | DAGU_THERMAL_HAVE_WLAN | DAGU_THERMAL_HAVE_QUIET |
                      DAGU_THERMAL_HAVE_CHG;
    noBatt.cpuMc = 35000;
    noBatt.wlanMc = 36000;
    noBatt.quietMc = 34000;
    noBatt.chgMc = 37000;
    vskin = -1;
    Check(!dagu_thermal_vskin(&noBatt, &vskin), "missing battery (weight 444) is untrusted");
    CheckEqI32(vskin, 35748, "untrusted vskin still reports best-effort 35748");
    CheckEqU32(444u, DAGU_THERMAL_WEIGHT_CPU + DAGU_THERMAL_WEIGHT_WLAN +
                       DAGU_THERMAL_WEIGHT_QUIET + DAGU_THERMAL_WEIGHT_CHG,
               "non-battery weight is 444 (109+245+34+56)");

    DaguThermalInput empty{};
    vskin = -1;
    Check(!dagu_thermal_vskin(&empty, &vskin), "no sensors is untrusted");
    CheckEqI32(vskin, 0, "no sensors reports vskin 0");

    DaguThermalInput cold{};
    cold.haveMask = DAGU_THERMAL_HAVE_BATT;
    cold.battMc = -5000;
    vskin = 0;
    Check(dagu_thermal_vskin(&cold, &vskin), "sub-zero battery is still a valid weight");
    CheckEqI32(vskin, -4979, "sub-zero battery-scale vskin");

    Check(!dagu_thermal_vskin(nullptr, &vskin), "null input is untrusted");
    CheckEqI32(vskin, 0, "null input clears vskin");
    Check(!dagu_thermal_vskin(&all, nullptr), "null out vskin is refused");
}

/* ---------------------------------------------------------------------------------------------
 * 3. Null-argument and default behaviour of the step function. */

static VOID TestStepBasics(VOID)
{
    DaguThermalState state;
    dagu_thermal_state_init(&state, false);
    DaguThermalCaps caps;
    const DaguThermalInput in = BattOnly(30000);

    Check(!dagu_thermal_step(nullptr, &in, &caps), "null state refused");
    Check(!caps.valid, "null state clears caps");

    Check(!dagu_thermal_step(&state, nullptr, &caps), "null input refused");
    Check(!caps.valid, "null input clears caps");

    Check(!dagu_thermal_step(&state, &in, nullptr), "null out refused");

    dagu_thermal_state_init(nullptr, false);  /* must not crash */

    Check(StepBatt(&state, 30000, &caps), "cool vskin step succeeds");
    Check(caps.valid, "cool caps valid");
    CheckEqI32(caps.vskinMc, 30000, "cool vskin echoed");
    CheckEqU32(caps.goldCapMhz, 2419, "cool gold default");
    CheckEqU32(caps.primeCapMhz, 2842, "cool prime default");
    CheckEqU32(caps.gpuCapMhz, 670, "cool gpu default");
    CheckEqU32(caps.goldLevel, 0, "cool gold level 0");
    CheckEqU32(caps.primeLevel, 0, "cool prime level 0");
    CheckEqU32(caps.gpuLevel, 0, "cool gpu level 0");
    Check(!caps.tsensFallback, "cool not fallback");
    Check(!caps.tsensClamped, "cool not clamped");
}

/* ---------------------------------------------------------------------------------------------
 * 4. Gold and Prime ladders. */

static VOID TestCpuLadders(VOID)
{
    RunBattLadder(0u, false, kGoldTrig, kGoldClr, kGoldCaps, 8u, "gold ladder");
    RunBattLadder(1u, false, kPrimeTrig, kPrimeClr, kPrimeCaps, 8u, "prime ladder");

    /* A direct jump to 50 C selects the top rung on all three clusters at once (the default
     * GPU L1/L2/L3 triggers are 42/46/50 C). */
    DaguThermalState state;
    dagu_thermal_state_init(&state, false);
    DaguThermalCaps caps;
    Check(StepBatt(&state, 50000, &caps), "jump to 50 C");
    CheckEqU32(caps.goldCapMhz, 710, "50 C gold top rung");
    CheckEqU32(caps.goldLevel, 8, "50 C gold level 8");
    CheckEqU32(caps.primeCapMhz, 845, "50 C prime top rung");
    CheckEqU32(caps.primeLevel, 8, "50 C prime level 8");
    CheckEqU32(caps.gpuCapMhz, 305, "50 C gpu top rung");
    CheckEqU32(caps.gpuLevel, 3, "50 C gpu level 3");
    Check(!caps.tsensFallback, "50 C not fallback");
    Check(!caps.tsensClamped, "50 C not clamped");

    /* Prime's 3187 MHz (cc=3) row must never appear as a cap at any temperature. */
    dagu_thermal_state_init(&state, false);
    for (INT32 t = 30000; t <= 60000; t += 500) {
        Check(StepBatt(&state, t, &caps), "prime cap sweep");
        Check(caps.primeCapMhz <= 2842u, "prime cap never above 2842");
    }
}

/* ---------------------------------------------------------------------------------------------
 * 5. GPU ladder (default 42/46/50 and strictStock 35/40/45). */

static VOID TestGpuLadder(VOID)
{
    RunBattLadder(2u, false, kGpuTrig, kGpuClr, kGpuCaps, 3u, "gpu default ladder");
    RunBattLadder(2u, true, kGpuStockTrig, kGpuStockClr, kGpuCaps, 3u, "gpu stock ladder");

    DaguThermalState state;
    DaguThermalCaps caps;
    /* 36 C: default policy stays at 670 (the cold-boot fix), strictStock already drops to 525. */
    dagu_thermal_state_init(&state, false);
    Check(StepBatt(&state, 36000, &caps), "36 C default");
    CheckEqU32(caps.gpuCapMhz, 670, "36 C default gpu stays 670");
    dagu_thermal_state_init(&state, true);
    Check(StepBatt(&state, 36000, &caps), "36 C strict");
    CheckEqU32(caps.gpuCapMhz, 525, "36 C strict gpu drops to 525");

    /* Wave 3 regression: a cold 38 C vskin must NOT trigger the default GPU L1; 42 C enters
     * 525 MHz, 39 C (equal to the clear) holds it, and only below 39 C releases back to 670. */
    dagu_thermal_state_init(&state, false);
    Check(StepBatt(&state, 38000, &caps), "38 C default");
    CheckEqU32(caps.gpuCapMhz, 670, "38 C default gpu stays 670");
    CheckEqU32(caps.gpuLevel, 0, "38 C default gpu level 0");
    Check(StepBatt(&state, 41999, &caps), "41.999 C default");
    CheckEqU32(caps.gpuCapMhz, 670, "41.999 C default gpu stays 670");
    Check(StepBatt(&state, 42000, &caps), "42 C default");
    CheckEqU32(caps.gpuCapMhz, 525, "42 C default gpu 525");
    CheckEqU32(caps.gpuLevel, 1, "42 C default gpu level 1");
    Check(StepBatt(&state, 39000, &caps), "39 C default deadband");
    CheckEqU32(caps.gpuCapMhz, 525, "39 C default holds 525");
    CheckEqU32(caps.gpuLevel, 1, "39 C default gpu level 1");
    Check(StepBatt(&state, 38999, &caps), "38.999 C default step");
    CheckEqU32(caps.gpuCapMhz, 670, "below 39 C default releases to 670");
    CheckEqU32(caps.gpuLevel, 0, "below 39 C default gpu level 0");

    /* 41 C: default stays at 670 (below the 42 C trigger), strict has entered level 2 (442). */
    dagu_thermal_state_init(&state, false);
    Check(StepBatt(&state, 41000, &caps), "41 C default");
    CheckEqU32(caps.gpuCapMhz, 670, "41 C default gpu 670");
    dagu_thermal_state_init(&state, true);
    Check(StepBatt(&state, 41000, &caps), "41 C strict");
    CheckEqU32(caps.gpuCapMhz, 442, "41 C strict gpu 442");

    /* 34 C after a 36 C sample: strict deadband holds 525 (clr 33 C); below 33 C releases. */
    dagu_thermal_state_init(&state, true);
    Check(StepBatt(&state, 36000, &caps), "36 C strict entry");
    CheckEqU32(caps.gpuCapMhz, 525, "36 C strict gpu 525");
    Check(StepBatt(&state, 34000, &caps), "34 C strict deadband");
    CheckEqU32(caps.gpuCapMhz, 525, "34 C strict holds 525");
    CheckEqU32(caps.gpuLevel, 1, "34 C strict gpu level 1");
    Check(StepBatt(&state, 32999, &caps), "below 33 C strict step");
    CheckEqU32(caps.gpuCapMhz, 670, "below 33 C strict releases to 670");
}

/* ---------------------------------------------------------------------------------------------
 * 6. Conservative fallback when the skin is untrusted. */

static VOID TestFallback(VOID)
{
    DaguThermalState state;
    DaguThermalCaps caps;
    dagu_thermal_state_init(&state, false);

    /* Start hot (all clusters at their top rung). */
    Check(StepBatt(&state, 50000, &caps), "hot before fallback");
    CheckEqU32(caps.goldCapMhz, 710, "hot gold 710");
    CheckEqU32(caps.primeCapMhz, 845, "hot prime 845");
    CheckEqU32(caps.gpuCapMhz, 305, "hot gpu 305");

    /* All inputs missing: conservative 1766/1978/670, not the hot rungs. */
    DaguThermalInput empty{};
    Check(dagu_thermal_step(&state, &empty, &caps), "empty input produces fallback caps");
    Check(caps.valid, "fallback caps are valid");
    CheckEqI32(caps.vskinMc, 0, "fallback vskin 0");
    CheckEqU32(caps.goldCapMhz, 1766, "fallback gold 1766");
    CheckEqU32(caps.primeCapMhz, 1978, "fallback prime 1978");
    CheckEqU32(caps.gpuCapMhz, 670, "fallback gpu 670");
    CheckEqU32(caps.goldLevel, 3, "fallback gold effective level 3");
    CheckEqU32(caps.primeLevel, 2, "fallback prime effective level 2");
    CheckEqU32(caps.gpuLevel, 0, "fallback gpu effective level 0");
    Check(caps.tsensFallback, "fallback flag set");
    Check(!caps.tsensClamped, "fallback alone does not set tsensClamped");

    /* Weight < 500 (battery missing): also fallback. */
    DaguThermalInput noBatt{};
    noBatt.haveMask = DAGU_THERMAL_HAVE_CPU | DAGU_THERMAL_HAVE_WLAN | DAGU_THERMAL_HAVE_QUIET |
                      DAGU_THERMAL_HAVE_CHG;
    noBatt.cpuMc = 35000;
    noBatt.wlanMc = 36000;
    noBatt.quietMc = 34000;
    noBatt.chgMc = 37000;
    Check(dagu_thermal_step(&state, &noBatt, &caps), "weight 444 fallback");
    CheckEqI32(caps.vskinMc, 35748, "weight 444 best-effort vskin");
    CheckEqU32(caps.goldCapMhz, 1766, "weight 444 gold fallback");
    CheckEqU32(caps.primeCapMhz, 1978, "weight 444 prime fallback");
    CheckEqU32(caps.gpuCapMhz, 670, "weight 444 gpu fallback");
    Check(caps.tsensFallback, "weight 444 fallback flag");

    /* Recovery: fresh vskin 38 C starts from the base rung (1), not a stale hot rung. Gold and
     * Prime enter rung 1 at 38 C; the default GPU ladder stays at rung 0 (38 < 42 C). */
    Check(StepBatt(&state, 38000, &caps), "recover at 38 C");
    Check(!caps.tsensFallback, "recovered fallback flag clear");
    CheckEqU32(caps.goldCapMhz, 2246, "recovered gold 38 C rung");
    CheckEqU32(caps.goldLevel, 1, "recovered gold level 1");
    CheckEqU32(caps.primeCapMhz, 2458, "recovered prime 38 C rung");
    CheckEqU32(caps.primeLevel, 1, "recovered prime level 1");
    CheckEqU32(caps.gpuCapMhz, 670, "recovered gpu 38 C stays 670");
    CheckEqU32(caps.gpuLevel, 0, "recovered gpu level 0");

    /* And a hot vskin immediately climbs back to the top rung after fallback. */
    Check(dagu_thermal_step(&state, &empty, &caps), "fallback again");
    Check(StepBatt(&state, 50000, &caps), "hot after fallback");
    CheckEqU32(caps.goldCapMhz, 710, "post-fallback hot gold");
    CheckEqU32(caps.primeCapMhz, 845, "post-fallback hot prime");
    CheckEqU32(caps.gpuCapMhz, 305, "post-fallback hot gpu");
}

/* ---------------------------------------------------------------------------------------------
 * 7. TSENS chip hard ceilings. */

static VOID TestTsensCpu(VOID)
{
    RunTsensLadder(false, kTsensCpuTrig, kTsensCpuClr, kTsensGoldCaps,
                   (const UINT32[4]){ 0, 2, 4, 6 }, kTsensGoldCaps, kTsensPrimeCaps,
                   "tsens cpu ladder");

    /* TSENS GPU ladder uses the same generic walker with the GPU cluster. */
    RunTsensLadder(true, kTsensGpuTrig, kTsensGpuClr, kTsensGpuCaps,
                   (const UINT32[4]){ 0, 1, 2, 3 }, nullptr, nullptr, "tsens gpu ladder");
}

static VOID TestTsensLatchAndMin(VOID)
{
    DaguThermalState state;
    DaguThermalCaps caps;
    dagu_thermal_state_init(&state, false);

    /* vskin hot (710/845/305) but TSENS ceilings are higher: min() keeps the vskin rungs. */
    Check(StepTsens(&state, 50000, true, 78000, true, 82000, &caps), "vskin hot + TSENS level 1");
    CheckEqU32(caps.goldCapMhz, 710, "min keeps vskin gold 710");
    CheckEqU32(caps.primeCapMhz, 845, "min keeps vskin prime 845");
    CheckEqU32(caps.gpuCapMhz, 305, "min keeps vskin gpu 305");
    Check(!caps.tsensClamped, "TSENS ceiling above vskin rung is not clamping");
    Check(!caps.tsensFallback, "not fallback");

    /* vskin 38 C (2246/2458/670) + TSENS CPU 78 C / GPU 82 C: CPU clusters clamped by TSENS,
     * and the GPU is clamped to 525 by the TSENS hard ceiling (the default vskin GPU rung
     * stays 0 at 38 C). */
    dagu_thermal_state_init(&state, false);
    Check(StepTsens(&state, 38000, true, 78000, true, 82000, &caps), "vskin 38 + TSENS 78/82");
    CheckEqU32(caps.goldCapMhz, 1958, "TSENS 78 clamps gold to 1958");
    CheckEqU32(caps.primeCapMhz, 2170, "TSENS 78 clamps prime to 2170");
    CheckEqU32(caps.gpuCapMhz, 525, "TSENS 82 clamps gpu to 525");
    CheckEqU32(caps.goldLevel, 2, "tsens-clamped gold effective level 2");
    CheckEqU32(caps.primeLevel, 2, "tsens-clamped prime effective level 2");
    Check(caps.tsensClamped, "tsensClamped set");

    /* Fallback base 1766/1978/670: TSENS level 1 does not clamp CPU (1958>1766, 2170>1978)
     * but does clamp GPU (525<670). */
    dagu_thermal_state_init(&state, false);
    DaguThermalInput empty{};
    empty.haveTsensCpu = true;
    empty.tsensCpuMc = 78000;
    empty.haveTsensGpu = true;
    empty.tsensGpuMc = 82000;
    Check(dagu_thermal_step(&state, &empty, &caps), "fallback + TSENS level 1");
    CheckEqU32(caps.goldCapMhz, 1766, "fallback level1 gold stays 1766");
    CheckEqU32(caps.primeCapMhz, 1978, "fallback level1 prime stays 1978");
    CheckEqU32(caps.gpuCapMhz, 525, "fallback level1 gpu clamped to 525");
    Check(caps.tsensFallback, "fallback flag on");
    Check(caps.tsensClamped, "fallback level1 gpu clamp sets tsensClamped");

    /* TSENS CPU level 2 clamps the fallback CPU caps: 1478/1632. */
    dagu_thermal_state_init(&state, false);
    empty.tsensCpuMc = 85000;
    empty.haveTsensGpu = false;
    Check(dagu_thermal_step(&state, &empty, &caps), "fallback + TSENS level 2");
    CheckEqU32(caps.goldCapMhz, 1478, "fallback level2 gold 1478");
    CheckEqU32(caps.primeCapMhz, 1632, "fallback level2 prime 1632");
    CheckEqU32(caps.gpuCapMhz, 670, "fallback level2 gpu 670");
    Check(caps.tsensFallback, "fallback level2 flag");
    Check(caps.tsensClamped, "fallback level2 clamp flag");

    /* TSENS CPU level 3 clamps the fallback CPU caps: 941/1075. */
    dagu_thermal_state_init(&state, false);
    empty.tsensCpuMc = 93000;
    Check(dagu_thermal_step(&state, &empty, &caps), "fallback + TSENS level 3");
    CheckEqU32(caps.goldCapMhz, 941, "fallback level3 gold 941");
    CheckEqU32(caps.primeCapMhz, 1075, "fallback level3 prime 1075");
    Check(caps.tsensClamped, "fallback level3 clamp flag");

    /* Latching: an unavailable TSENS reading keeps the last ceiling (fail-safe). */
    dagu_thermal_state_init(&state, false);
    Check(StepTsens(&state, 30000, true, 93000, false, 0, &caps), "TSENS CPU level 3");
    CheckEqU32(caps.goldCapMhz, 941, "level3 gold 941");
    CheckEqU32(caps.primeCapMhz, 1075, "level3 prime 1075");
    Check(caps.tsensClamped, "level3 clamped");

    Check(StepTsens(&state, 30000, false, 0, false, 0, &caps), "TSENS CPU unavailable");
    CheckEqU32(caps.goldCapMhz, 941, "unavailable TSENS holds gold ceiling 941");
    CheckEqU32(caps.primeCapMhz, 1075, "unavailable TSENS holds prime ceiling 1075");
    Check(caps.tsensClamped, "held ceiling still clamped");

    /* 90 C is inside the 93/88 deadband: latch holds level 3 until below 88 C. */
    Check(StepTsens(&state, 30000, true, 90000, false, 0, &caps), "TSENS 90 C stays level 3");
    CheckEqU32(caps.goldCapMhz, 941, "90 C deadband holds 941");
    Check(StepTsens(&state, 30000, true, 87999, false, 0, &caps), "TSENS 87.999 C leaves level 3");
    CheckEqU32(caps.goldCapMhz, 1478, "below 88 C gold 1478");
    CheckEqU32(caps.primeCapMhz, 1632, "below 88 C prime 1632");
    Check(StepTsens(&state, 30000, true, 79999, false, 0, &caps), "TSENS 79.999 C leaves level 2");
    CheckEqU32(caps.goldCapMhz, 1958, "below 80 C gold 1958");
    Check(StepTsens(&state, 30000, true, 72999, false, 0, &caps), "TSENS 72.999 C leaves level 1");
    CheckEqU32(caps.goldCapMhz, 2419, "below 73 C gold 2419");
    CheckEqU32(caps.primeCapMhz, 2842, "below 73 C prime 2842");
    Check(!caps.tsensClamped, "TSENS released");

    /* TSENS state still updates while the vskin is in fallback, and stays latched on recovery. */
    dagu_thermal_state_init(&state, false);
    Check(StepTsens(&state, 30000, false, 0, false, 0, &caps), "cool start");
    empty = DaguThermalInput{};
    empty.haveTsensCpu = true;
    empty.tsensCpuMc = 93000;
    Check(dagu_thermal_step(&state, &empty, &caps), "fallback while TSENS hot");
    CheckEqU32(caps.goldCapMhz, 941, "fallback + TSENS hot gold 941");
    Check(caps.tsensFallback, "fallback flag on with TSENS hot");
    Check(StepTsens(&state, 30000, false, 0, false, 0, &caps), "vskin recovers, TSENS unavailable");
    Check(!caps.tsensFallback, "recovered from fallback");
    CheckEqU32(caps.goldCapMhz, 941, "latched TSENS survives recovery");
    Check(caps.tsensClamped, "latched TSENS still clamped after recovery");
}

/* ---------------------------------------------------------------------------------------------
 * 8. HWMonitor shell against the real HwMonRegistry. */

static HwMonHandle RegisterInput(const CHAR8 *path, const CHAR8 *group, const CHAR8 *unit,
                                 UINT32 level)
{
    HwMonValueDesc desc{};
    desc.path = path;
    desc.group = group;
    desc.unit = unit;
    desc.kind = HW_MON_I64;
    desc.level = level;
    desc.perms = HW_MON_PERM_R;
    return hw_mon_register_value(&desc);
}

/* The five weighted board-NTC channels: these, and only these, feed the vskin sum. */
static VOID PublishBoardNtc(HwMonHandle skin, HwMonHandle wifi, HwMonHandle quiet, HwMonHandle chg,
                            HwMonHandle batt, INT32 skinMc, INT32 wifiMc, INT32 quietMc,
                            INT32 chgMc, INT32 battDeciC)
{
    Check(hw_mon_publish_i64(skin, (INT64)skinMc), "publish sensor.adc.skin");
    Check(hw_mon_publish_i64(wifi, (INT64)wifiMc), "publish sensor.adc.wifi");
    Check(hw_mon_publish_i64(quiet, (INT64)quietMc), "publish sensor.adc.quiet");
    Check(hw_mon_publish_i64(chg, (INT64)chgMc), "publish sensor.adc.chg_temp");
    Check(hw_mon_publish_i64(batt, (INT64)battDeciC), "publish power.battery.temp_deci_c");
}

/* The two raw die zones: hard ceiling only, never a weighted input. */
static VOID PublishDieZones(HwMonHandle tsensCpu, HwMonHandle tsensGpu, INT32 cpuMc, INT32 gpuMc)
{
    Check(hw_mon_publish_i64(tsensCpu, (INT64)cpuMc), "publish sensor.tsens.cpu");
    Check(hw_mon_publish_i64(tsensGpu, (INT64)gpuMc), "publish sensor.tsens.gpu");
}

static VOID TestHwMonitorShell(VOID)
{
    hw_mon_registry_reset();

    DaguThermalCaps caps;
    Check(!dagu_thermal_get_caps(&caps), "get_caps before init fails");
    Check(!caps.valid, "get_caps before init clears valid");
    Check(!dagu_thermal_get_caps(nullptr), "get_caps nullptr refused");
    CheckEqU32((UINT32)hw_mon_node_count(), 0u, "registry starts empty");

    dagu_thermal_init();
    CheckEqU32((UINT32)hw_mon_node_count(), 4u, "thermal registers exactly 4 slots");

    /* A null out means "sample, publish and cache, just do not copy the caps out": the 50 ms
     * governor triggers the 2 s refresh that way. The "perf" group is DETAIL by design, so init
     * must open it too or every cap publish would be silently dropped. */
    Check((hw_mon_get_mask("perf") & HW_MON_LVL_DETAIL) != 0u,
          "init opens DETAIL on the perf group");
    Check((hw_mon_get_mask("perf") & HW_MON_LVL_BASIC) != 0u,
          "init preserves BASIC on the perf group");
    Check(dagu_thermal_poll_once(nullptr), "poll_once nullptr is accepted");
    Check(dagu_thermal_get_caps(&caps), "poll_once nullptr still updates the caps cache");
    Check(caps.valid, "poll_once nullptr still produces a valid policy");
    UINT64 forced = 0u;
    Check(hw_mon_read_u64_force("perf.cap.gold_mhz", &forced),
          "perf.cap.gold_mhz force-readable under the default mask");
    CheckEqU64(forced, 1766u, "force-read gold cap carries the fallback value");

    CHAR8 list[2048];
    UINTN n = hw_mon_list("perf.", list, sizeof(list) - 1u);
    list[n] = '\0';
    Check(std::strstr(list, "perf.vskin_mc\tperf\tmC\ti64\tr\t1\t1\n") != nullptr,
          "perf.vskin_mc is perf/mC/i64/BASIC/enabled");
    Check(std::strstr(list, "perf.cap.gold_mhz\tperf\tMHz\tu64\tr\t2\t1\n") != nullptr,
          "perf.cap.gold_mhz is perf/MHz/u64/DETAIL/enabled");
    Check(std::strstr(list, "perf.cap.prime_mhz\tperf\tMHz\tu64\tr\t2\t1\n") != nullptr,
          "perf.cap.prime_mhz is perf/MHz/u64/DETAIL/enabled");
    Check(std::strstr(list, "perf.cap.gpu_mhz\tperf\tMHz\tu64\tr\t2\t1\n") != nullptr,
          "perf.cap.gpu_mhz is perf/MHz/u64/DETAIL/enabled");

    Check((hw_mon_get_mask("sensor") & HW_MON_LVL_DETAIL) != 0u,
          "init opens DETAIL on the sensor group");
    Check((hw_mon_get_mask("sensor") & HW_MON_LVL_BASIC) != 0u,
          "init preserves BASIC on the sensor group");

    dagu_thermal_init();  /* idempotent */
    CheckEqU32((UINT32)hw_mon_node_count(), 4u, "second init registers nothing new");

    const HwMonHandle skin = RegisterInput(DAGU_THERMAL_NODE_ADC_CPU, "sensor", "mC",
                                           HW_MON_LVL_DETAIL);
    const HwMonHandle wifi = RegisterInput(DAGU_THERMAL_NODE_ADC_WIFI, "sensor", "mC",
                                           HW_MON_LVL_DETAIL);
    const HwMonHandle quiet = RegisterInput(DAGU_THERMAL_NODE_ADC_QUIET, "sensor", "mC",
                                            HW_MON_LVL_DETAIL);
    const HwMonHandle chg = RegisterInput(DAGU_THERMAL_NODE_ADC_CHG, "sensor", "mC",
                                          HW_MON_LVL_DETAIL);
    const HwMonHandle batt = RegisterInput(DAGU_THERMAL_NODE_BATT_TEMP, "power", "0.1C",
                                           HW_MON_LVL_BASIC);
    const HwMonHandle tsensCpu = RegisterInput(DAGU_THERMAL_NODE_SENSOR_CPU, "sensor", "mC",
                                               HW_MON_LVL_DETAIL);
    const HwMonHandle tsensGpu = RegisterInput(DAGU_THERMAL_NODE_SENSOR_GPU, "sensor", "mC",
                                               HW_MON_LVL_DETAIL);
    Check(skin != HW_MON_INVALID_HANDLE, "register sensor.adc.skin");
    Check(wifi != HW_MON_INVALID_HANDLE, "register sensor.adc.wifi");
    Check(quiet != HW_MON_INVALID_HANDLE, "register sensor.adc.quiet");
    Check(chg != HW_MON_INVALID_HANDLE, "register sensor.adc.chg_temp");
    Check(batt != HW_MON_INVALID_HANDLE, "register power.battery.temp_deci_c");
    Check(tsensCpu != HW_MON_INVALID_HANDLE, "register sensor.tsens.cpu");
    Check(tsensGpu != HW_MON_INVALID_HANDLE, "register sensor.tsens.gpu");
    CheckEqU32((UINT32)hw_mon_node_count(), 11u, "4 perf + 7 inputs in the registry");

    /* First sample: board NTCs 37000/38000/34000/36000 mC + 390 deci-C (39.0 C -> 39000 mC);
     * the die zones 37/40 C go in separately and must not move the weighted sum. */
    PublishBoardNtc(skin, wifi, quiet, chg, batt, 37000, 38000, 34000, 36000, 390);
    PublishDieZones(tsensCpu, tsensGpu, 37000, 40000);
    Check(dagu_thermal_poll_once(&caps), "poll_once first sample");
    Check(caps.valid, "first poll valid");
    CheckEqI32(caps.vskinMc, 37986, "driver vskin uses weight_sum 1000 and x100 battery");
    CheckEqU32(caps.goldCapMhz, 2419, "first sample gold 2419");
    CheckEqU32(caps.primeCapMhz, 2842, "first sample prime 2842");
    CheckEqU32(caps.gpuCapMhz, 670, "first sample gpu 670");
    CheckEqU32(caps.goldLevel, 0, "first sample gold level 0");
    Check(!caps.tsensFallback, "first sample not fallback");
    Check(!caps.tsensClamped, "first sample not clamped");

    INT64 vskinRead = 0;
    Check(hw_mon_read_i64(DAGU_THERMAL_NODE_VSKIN, &vskinRead), "perf.vskin_mc readable");
    CheckEqU64((UINT64)vskinRead, 37986u, "perf.vskin_mc equals vskin");

    UINT64 u64 = 0;
    Check(hw_mon_read_u64(DAGU_THERMAL_NODE_GOLD_CAP, &u64),
          "perf.cap.gold_mhz is readable under the default mask");

    DaguThermalCaps cached;
    Check(dagu_thermal_get_caps(&cached), "get_caps after poll succeeds");
    CheckEqU32(cached.goldCapMhz, 2419, "cached gold 2419");
    CheckEqU32(cached.primeCapMhz, 2842, "cached prime 2842");
    CheckEqU32(cached.gpuCapMhz, 670, "cached gpu 670");
    CheckEqI32(cached.vskinMc, 37986, "cached vskin 37986");
    Check(cached.valid, "cached valid");

    Check(hw_mon_set_mask("perf", HW_MON_LVL_BASIC | HW_MON_LVL_DETAIL), "raise perf mask");
    n = hw_mon_list("perf.", list, sizeof(list) - 1u);
    list[n] = '\0';
    Check(std::strstr(list, "perf.cap.gold_mhz\tperf\tMHz\tu64\tr\t2\t1\n") != nullptr,
          "perf.cap.gold_mhz enabled after mask raise");

    /* All five at 40.00 C: vskin = 994*40000/1000 + 21 = 39781 (not 40021). Gold/Prime enter
     * rung 2; the default GPU ladder stays at rung 0 because 39.781 C < its 42 C L1 trigger. */
    PublishBoardNtc(skin, wifi, quiet, chg, batt, 40000, 40000, 40000, 40000, 400);
    PublishDieZones(tsensCpu, tsensGpu, 40000, 40000);
    Check(dagu_thermal_poll_once(&caps), "poll_once at 40 C");
    CheckEqI32(caps.vskinMc, 39781, "40 C weighted vskin 39781");
    CheckEqU32(caps.goldCapMhz, 1958, "40 C gold 1958");
    CheckEqU32(caps.goldLevel, 2, "40 C gold level 2");
    CheckEqU32(caps.primeCapMhz, 2170, "40 C prime 2170");
    CheckEqU32(caps.primeLevel, 2, "40 C prime level 2");
    CheckEqU32(caps.gpuCapMhz, 670, "40 C gpu 670");
    CheckEqU32(caps.gpuLevel, 0, "40 C gpu level 0");
    Check(hw_mon_read_u64(DAGU_THERMAL_NODE_GOLD_CAP, &u64), "perf.cap.gold_mhz readable");
    CheckEqU64(u64, 1958, "perf.cap.gold_mhz 1958");
    Check(hw_mon_read_u64(DAGU_THERMAL_NODE_PRIME_CAP, &u64), "perf.cap.prime_mhz readable");
    CheckEqU64(u64, 2170, "perf.cap.prime_mhz 2170");
    Check(hw_mon_read_u64(DAGU_THERMAL_NODE_GPU_CAP, &u64), "perf.cap.gpu_mhz readable");
    CheckEqU64(u64, 670, "perf.cap.gpu_mhz 670");
    Check(hw_mon_read_i64(DAGU_THERMAL_NODE_VSKIN, &vskinRead), "vskin readable at 40 C");
    CheckEqU64((UINT64)vskinRead, 39781u, "perf.vskin_mc 39781");

    /* All five at 47.00 C: vskin = 46739 -> gold rung 6 (941), prime rung 7 (960), gpu rung 2
     * (442, since 46.739 C is past the 46 C L2 trigger but below the 50 C L3 trigger). */
    PublishBoardNtc(skin, wifi, quiet, chg, batt, 47000, 47000, 47000, 47000, 470);
    PublishDieZones(tsensCpu, tsensGpu, 47000, 47000);
    Check(dagu_thermal_poll_once(&caps), "poll_once at 47 C");
    CheckEqI32(caps.vskinMc, 46739, "47 C weighted vskin 46739");
    CheckEqU32(caps.goldCapMhz, 941, "47 C gold 941");
    CheckEqU32(caps.goldLevel, 6, "47 C gold level 6");
    CheckEqU32(caps.primeCapMhz, 960, "47 C prime 960");
    CheckEqU32(caps.primeLevel, 7, "47 C prime level 7");
    CheckEqU32(caps.gpuCapMhz, 442, "47 C gpu 442");
    CheckEqU32(caps.gpuLevel, 2, "47 C gpu level 2");
    Check(hw_mon_read_u64(DAGU_THERMAL_NODE_GOLD_CAP, &u64), "gold cap readable at 47 C");
    CheckEqU64(u64, 941, "perf.cap.gold_mhz 941");
    Check(hw_mon_read_u64(DAGU_THERMAL_NODE_PRIME_CAP, &u64), "prime cap readable at 47 C");
    CheckEqU64(u64, 960, "perf.cap.prime_mhz 960");
    Check(hw_mon_read_u64(DAGU_THERMAL_NODE_GPU_CAP, &u64), "gpu cap readable at 47 C");
    CheckEqU64(u64, 442, "perf.cap.gpu_mhz 442");

    /* Cool vskin (30 C) but sensor.tsens.gpu at 88 C: TSENS clamps GPU to 442 only. */
    PublishBoardNtc(skin, wifi, quiet, chg, batt, 30000, 30000, 30000, 30000, 300);
    PublishDieZones(tsensCpu, tsensGpu, 30000, 88000);
    Check(dagu_thermal_poll_once(&caps), "poll_once with hot TSENS GPU");
    CheckEqI32(caps.vskinMc, 29841, "30 C weighted vskin 29841");
    CheckEqU32(caps.goldCapMhz, 2419, "hot GPU TSENS leaves gold 2419");
    CheckEqU32(caps.primeCapMhz, 2842, "hot GPU TSENS leaves prime 2842");
    CheckEqU32(caps.gpuCapMhz, 442, "hot GPU TSENS clamps gpu 442");
    CheckEqU32(caps.gpuLevel, 2, "hot GPU TSENS gpu level 2");
    Check(caps.tsensClamped, "hot GPU TSENS sets tsensClamped");
    Check(!caps.tsensFallback, "hot GPU TSENS is not fallback");
    Check(hw_mon_read_u64(DAGU_THERMAL_NODE_GPU_CAP, &u64), "gpu cap readable at 442");
    CheckEqU64(u64, 442, "perf.cap.gpu_mhz 442");

    /* Invalidate the five weighted inputs: fallback 1766/1978/670, TSENS GPU still clamps to 442.
     * The die zones stay published on purpose: a die reading must never stand in for a lost board
     * NTC, which is exactly the Wave 2-r2 substitution. */
    Check(hw_mon_invalidate_handle(skin), "invalidate adc.skin");
    Check(hw_mon_invalidate_handle(wifi), "invalidate adc.wifi");
    Check(hw_mon_invalidate_handle(quiet), "invalidate adc.quiet");
    Check(hw_mon_invalidate_handle(chg), "invalidate adc.chg_temp");
    Check(hw_mon_invalidate_handle(batt), "invalidate power.battery.temp_deci_c");
    Check(dagu_thermal_poll_once(&caps), "poll_once with five inputs invalid");
    Check(caps.valid, "fallback poll valid");
    CheckEqI32(caps.vskinMc, 0, "fallback vskin 0");
    CheckEqU32(caps.goldCapMhz, 1766, "fallback gold 1766");
    CheckEqU32(caps.primeCapMhz, 1978, "fallback prime 1978");
    CheckEqU32(caps.gpuCapMhz, 442, "fallback gpu 442 (TSENS GPU min)");
    Check(caps.tsensFallback, "fallback flag set");
    Check(caps.tsensClamped, "fallback + TSENS GPU clamped");
    Check(hw_mon_read_i64(DAGU_THERMAL_NODE_VSKIN, &vskinRead), "fallback vskin readable");
    CheckEqU64((UINT64)vskinRead, 0u, "perf.vskin_mc 0 in fallback");
    Check(hw_mon_read_u64(DAGU_THERMAL_NODE_GOLD_CAP, &u64), "fallback gold cap readable");
    CheckEqU64(u64, 1766, "perf.cap.gold_mhz 1766 fallback");
    Check(hw_mon_read_u64(DAGU_THERMAL_NODE_PRIME_CAP, &u64), "fallback prime cap readable");
    CheckEqU64(u64, 1978, "perf.cap.prime_mhz 1978 fallback");

    /* Recovery with all five cool again (and TSENS GPU cool): full 2419/2842/670. */
    PublishBoardNtc(skin, wifi, quiet, chg, batt, 30000, 30000, 30000, 30000, 300);
    PublishDieZones(tsensCpu, tsensGpu, 30000, 30000);
    Check(dagu_thermal_poll_once(&caps), "poll_once recovery");
    Check(!caps.tsensFallback, "recovered flag clear");
    Check(!caps.tsensClamped, "recovered clamp clear");
    CheckEqU32(caps.goldCapMhz, 2419, "recovered gold 2419");
    CheckEqU32(caps.primeCapMhz, 2842, "recovered prime 2842");
    CheckEqU32(caps.gpuCapMhz, 670, "recovered gpu 670");
    Check(dagu_thermal_get_caps(&cached), "get_caps after recovery");
    CheckEqU32(cached.goldCapMhz, 2419, "cached recovery gold 2419");
    CheckEqI32(cached.vskinMc, 29841, "cached recovery vskin 29841");

    /* Two polls with identical inputs keep the cache fresh and the policy stable. */
    Check(dagu_thermal_poll_once(&caps), "stable poll");
    Check(dagu_thermal_get_caps(&cached), "stable cached");
    CheckEqI32(cached.vskinMc, 29841, "stable vskin");

    /* --- Wave 2-r3: a cold board with a warm die stays cold. ------------------------------ *
     * Board NTCs: skin 52.0, wifi 34.0, quiet 25.3, chg 35.5, batt 28.0 C.
     *   vskin = (109*52000 + 245*34000 + 34*25300 + 56*35500 + 550*28000)/1000 + 21 = 32267
     * Die zones 66/62 C. With the die in weights 109+245 (Wave 2-r2) this sample read 40653 and
     * the GPU was already at 525 MHz; with the wiring fixed it is 32.267 C and every cluster
     * stays at its full clock. */
    PublishBoardNtc(skin, wifi, quiet, chg, batt, 52000, 34000, 25300, 35500, 280);
    PublishDieZones(tsensCpu, tsensGpu, 66000, 62000);
    Check(dagu_thermal_poll_once(&caps), "poll_once cold board, warm die");
    CheckEqI32(caps.vskinMc, 32267, "cold sample vskin 32.267 C from the board NTCs");
    CheckEqU32(caps.goldCapMhz, 2419, "cold sample keeps gold 2419");
    CheckEqU32(caps.primeCapMhz, 2842, "cold sample keeps prime 2842");
    CheckEqU32(caps.gpuCapMhz, 670, "cold sample keeps gpu 670");
    CheckEqU32(caps.goldLevel, 0, "cold sample gold level 0");
    CheckEqU32(caps.primeLevel, 0, "cold sample prime level 0");
    CheckEqU32(caps.gpuLevel, 0, "cold sample gpu level 0");
    Check(!caps.tsensFallback, "cold sample is not fallback");
    Check(!caps.tsensClamped, "cold sample is not TSENS-clamped");
    Check(hw_mon_read_i64(DAGU_THERMAL_NODE_VSKIN, &vskinRead), "cold vskin readable");
    CheckEqU64((UINT64)vskinRead, 32267u, "perf.vskin_mc 32267 on the cold sample");

    /* A lost adc.skin must NOT be back-filled by the die zone: weight 109 drops out and the
     * remaining 885 normalise by themselves ->
     *   (245*34000 + 34*25300 + 56*35500 + 550*28000) / 885 + 21 == 30052.
     * Substituting tsens.cpu 66000 for the missing channel would have produced 33793. */
    Check(hw_mon_invalidate_handle(skin), "invalidate adc.skin for the substitution guard");
    Check(dagu_thermal_poll_once(&caps), "poll_once with adc.skin missing");
    CheckEqI32(caps.vskinMc, 30052, "lost adc.skin renormalises to 30052, never the die zone");
    Check(!caps.tsensFallback, "wifi+quiet+chg+batt weight 885 is still trusted");
    CheckEqU32(caps.goldCapMhz, 2419, "lost adc.skin keeps gold 2419");
    PublishBoardNtc(skin, wifi, quiet, chg, batt, 52000, 34000, 25300, 35500, 280);

    /* The die zones still own the hard ceiling while the board is cold: 78 C cpu -> 1958/2170,
     * 82 C gpu -> 525. */
    PublishDieZones(tsensCpu, tsensGpu, 78000, 82000);
    Check(dagu_thermal_poll_once(&caps), "poll_once cold board, die at the ceiling");
    CheckEqI32(caps.vskinMc, 32267, "TSENS ceiling leaves the cold vskin alone");
    CheckEqU32(caps.goldCapMhz, 1958, "tsens.cpu 78 C caps gold 1958");
    CheckEqU32(caps.primeCapMhz, 2170, "tsens.cpu 78 C caps prime 2170");
    CheckEqU32(caps.gpuCapMhz, 525, "tsens.gpu 82 C caps gpu 525");
    Check(caps.tsensClamped, "TSENS hard ceiling reported");
    Check(!caps.tsensFallback, "TSENS ceiling is not a fallback");
    CheckEqU64((UINT64)hw_mon_node_count(), 11u, "no extra nodes after all polls");
}

int main(void)
{
    TestPinnedTables();
    TestVskinFormula();
    TestStepBasics();
    TestCpuLadders();
    TestGpuLadder();
    TestFallback();
    TestTsensCpu();
    TestTsensLatchAndMin();
    TestHwMonitorShell();

    if (gFailures != 0u) {
        std::printf("FAILED %u of %u checks\n", (unsigned)gFailures, (unsigned)gChecks);
        return 1;
    }
    std::printf("%u checks\n", (unsigned)gChecks);
    return 0;
}

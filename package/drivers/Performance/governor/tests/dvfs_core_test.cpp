/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host test for the dagu CPU DVFS policy core (package/drivers/Performance/governor/DaguCpuDvfsCore.h).
 *
 * Covers the seven behaviours the 50 ms kernel loop depends on:
 *   - idle decay: six low-load windows before a frequency drops, then down to the cluster minimum;
 *   - immediate ramp-up on a burst (55% utilization target), including the >= 70% hispeed floor;
 *   - the 1.5 s touch floor and the decay after the touch window expires;
 *   - the thermal hard clamp (immediate, bypassing the six-window wait and the dead band);
 *   - safe fallback to conservativeMaxMhz when the thermal caps are missing;
 *   - the 50 MHz write dead band in both directions;
 *   - the invariant that no target ever exceeds 2842 MHz (prime maxMhz).
 *
 * A deterministic fuzz loop then checks the policy invariants (bounds, effective cap, demand
 * formula, streaks, dead band, write/counter bookkeeping) against an independent oracle.
 *
 * Build/run: package/drivers/Performance/governor/tests/run-host-tests.sh.
 */
#include "DaguCpuDvfsCore.h"

#include <cstdio>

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

static VOID CheckEq(UINT32 actual, UINT32 expected, const CHAR8 *what)
{
    gChecks++;
    if (actual != expected) {
        std::printf("FAIL %s (got %u, want %u)\n", what, (unsigned)actual, (unsigned)expected);
        gFailures++;
    }
}

static VOID CheckEq64(UINT64 actual, UINT64 expected, const CHAR8 *what)
{
    gChecks++;
    if (actual != expected) {
        std::printf("FAIL %s (got %llu, want %llu)\n", what, (unsigned long long)actual,
                    (unsigned long long)expected);
        gFailures++;
    }
}

static DaguCpuDvfsState StateAt(UINT32 little, UINT32 gold, UINT32 prime)
{
    DaguCpuDvfsState st{};
    UINT32 cur[DAGU_CPU_DVFS_DOMAIN_COUNT] = {little, gold, prime};
    (VOID)dagu_cpu_dvfs_state_init(&st, cur);
    return st;
}

static DaguCpuDvfsInput InputAll(UINT32 busy, BOOL thermalValid, UINT32 capL, UINT32 capG,
                                 UINT32 capP, BOOL touch)
{
    DaguCpuDvfsInput in{};
    for (UINT32 d = 0u; d < DAGU_CPU_DVFS_DOMAIN_COUNT; d++) {
        in.maxBusyPct[d] = busy;
    }
    in.thermalCapMhz[0] = capL;
    in.thermalCapMhz[1] = capG;
    in.thermalCapMhz[2] = capP;
    in.thermalValid = thermalValid;
    in.touchActive = touch;
    return in;
}

static UINT32 AbsDiff(UINT32 a, UINT32 b)
{
    return (a > b) ? (a - b) : (b - a);
}

/* ---------------------------------------------------------------------------------------------
 * 1. The three-cluster constants are exactly the agreed dagu values. */
static VOID TestConstants(VOID)
{
    static const UINT32 kMin[DAGU_CPU_DVFS_DOMAIN_COUNT] = {691u, 710u, 845u};
    static const UINT32 kMax[DAGU_CPU_DVFS_DOMAIN_COUNT] = {1805u, 2419u, 2842u};
    static const UINT32 kConservative[DAGU_CPU_DVFS_DOMAIN_COUNT] = {1517u, 1766u, 1978u};
    static const UINT32 kHispeed[DAGU_CPU_DVFS_DOMAIN_COUNT] = {1517u, 1958u, 2170u};
    static const UINT32 kTouch[DAGU_CPU_DVFS_DOMAIN_COUNT] = {1517u, 1958u, 1862u};

    for (UINT32 d = 0u; d < DAGU_CPU_DVFS_DOMAIN_COUNT; d++) {
        CheckEq(daguCpuDvfsMinMhz(d), kMin[d], "minMhz table");
        CheckEq(daguCpuDvfsMaxMhz(d), kMax[d], "maxMhz table");
        CheckEq(daguCpuDvfsConservativeMaxMhz(d), kConservative[d], "conservativeMaxMhz table");
        CheckEq(daguCpuDvfsHispeedMhz(d), kHispeed[d], "hispeedMhz table");
        CheckEq(daguCpuDvfsTouchFloorMhz(d), kTouch[d], "touchFloorMhz table");
        Check(kMin[d] <= kConservative[d] && kConservative[d] <= kMax[d], "min <= cons <= max");
        Check(kHispeed[d] >= kMin[d] && kTouch[d] >= kMin[d], "floors are not below min");
        Check(kHispeed[d] <= kMax[d], "hispeed is not above max");
    }
    CheckEq(daguCpuDvfsMinMhz(3u), 0u, "invalid domain min is 0");
    CheckEq(daguCpuDvfsMaxMhz(3u), 0u, "invalid domain max is 0");
    CheckEq(daguCpuDvfsEffectiveCapMhz(3u, true, nullptr), 0u, "invalid domain cap is 0");
    CheckEq(DAGU_CPU_DVFS_DOMAIN_COUNT, 3u, "three domains");
    CheckEq(DAGU_CPU_DVFS_TICK_MS, 50u, "50 ms tick");
    CheckEq(DAGU_CPU_DVFS_THERMAL_TICKS, 40u, "40 ticks per thermal poll");
    CheckEq(DAGU_CPU_DVFS_LOW_WINDOWS, 6u, "six low windows");
    CheckEq(DAGU_CPU_DVFS_HISPEED_BUSY_PCT, 70u, "70% hispeed threshold");
    CheckEq(DAGU_CPU_DVFS_TOUCH_WINDOW_MS, 1500u, "1500 ms touch window");
    CheckEq(DAGU_CPU_DVFS_DEADBAND_MHZ, 50u, "50 MHz dead band");
}

/* Effective ceiling rules: thermal when valid, conservative otherwise, always within [min, max]. */
static VOID TestEffectiveCap(VOID)
{
    const UINT32 low[DAGU_CPU_DVFS_DOMAIN_COUNT] = {1u, 1u, 1u};
    const UINT32 huge[DAGU_CPU_DVFS_DOMAIN_COUNT] = {9999u, 9999u, 9999u};
    const UINT32 mid[DAGU_CPU_DVFS_DOMAIN_COUNT] = {1400u, 1600u, 1800u};

    for (UINT32 d = 0u; d < DAGU_CPU_DVFS_DOMAIN_COUNT; d++) {
        CheckEq(daguCpuDvfsEffectiveCapMhz(d, false, huge),
                daguCpuDvfsConservativeMaxMhz(d), "invalid thermal uses conservative");
        CheckEq(daguCpuDvfsEffectiveCapMhz(d, false, nullptr),
                daguCpuDvfsConservativeMaxMhz(d), "null caps use conservative");
        CheckEq(daguCpuDvfsEffectiveCapMhz(d, true, low), daguCpuDvfsMinMhz(d),
                "cap below min clamps to min");
        CheckEq(daguCpuDvfsEffectiveCapMhz(d, true, huge), daguCpuDvfsMaxMhz(d),
                "cap above max clamps to max");
        CheckEq(daguCpuDvfsEffectiveCapMhz(d, true, mid), mid[d], "cap in range is kept");
    }
}

/* ---------------------------------------------------------------------------------------------
 * 2. Init/clamp and null-argument handling. */
static VOID TestStateInitAndNulls(VOID)
{
    DaguCpuDvfsState st{};
    Check(dagu_cpu_dvfs_state_init(&st, nullptr), "state_init null currents");
    for (UINT32 d = 0u; d < DAGU_CPU_DVFS_DOMAIN_COUNT; d++) {
        CheckEq(st.curMhz[d], daguCpuDvfsMinMhz(d), "null currents fall back to min");
        CheckEq(st.lowStreak[d], 0u, "init streak is zero");
    }
    CheckEq64(st.ticks, 0u, "init ticks zero");
    CheckEq64(st.writes, 0u, "init writes zero");
    CheckEq64(st.touchBoostHits, 0u, "init touch hits zero");

    const UINT32 bad[DAGU_CPU_DVFS_DOMAIN_COUNT] = {0u, 99999u, 900u};
    Check(dagu_cpu_dvfs_state_init(&st, bad), "state_init bad currents");
    CheckEq(st.curMhz[0], 691u, "0 MHz clamps to min");
    CheckEq(st.curMhz[1], 2419u, "over-max clamps to max");
    CheckEq(st.curMhz[2], 900u, "in-range kept");

    Check(!dagu_cpu_dvfs_state_init(nullptr, bad), "state_init null state");
    Check(!dagu_cpu_dvfs_sync_actual(nullptr, 0u, 1000u), "sync null state");
    Check(!dagu_cpu_dvfs_sync_actual(&st, 3u, 1000u), "sync invalid domain");

    Check(dagu_cpu_dvfs_sync_actual(&st, 1u, 99999u), "sync valid");
    CheckEq(st.curMhz[1], 2419u, "sync clamps high");
    CheckEq(st.lowStreak[1], 0u, "sync clears streak");
    Check(dagu_cpu_dvfs_sync_actual(&st, 2u, 1u), "sync low");
    CheckEq(st.curMhz[2], 845u, "sync clamps low");

    DaguCpuDvfsInput in = InputAll(0u, true, 1805u, 2419u, 2842u, false);
    DaguCpuDvfsDecision dec{};
    Check(!dagu_cpu_dvfs_step(nullptr, &in, &dec), "step null state");
    Check(!dagu_cpu_dvfs_step(&st, nullptr, &dec), "step null input");
    Check(!dagu_cpu_dvfs_step(&st, &in, nullptr), "step null decision");
    CheckEq64(st.ticks, 0u, "failed steps do not tick");
}

/* ---------------------------------------------------------------------------------------------
 * 3. Idle: hold for five windows, drop on the sixth, all the way to minMhz. */
static VOID TestIdleDecay(VOID)
{
    DaguCpuDvfsState st = StateAt(1805u, 2419u, 2842u);
    const DaguCpuDvfsInput in = InputAll(0u, true, 1805u, 2419u, 2842u, false);

    for (UINT32 window = 1u; window < DAGU_CPU_DVFS_LOW_WINDOWS; window++) {
        DaguCpuDvfsDecision dec{};
        Check(dagu_cpu_dvfs_step(&st, &in, &dec), "idle step ok");
        for (UINT32 d = 0u; d < DAGU_CPU_DVFS_DOMAIN_COUNT; d++) {
            CheckEq(dec.domain[d].targetMhz, daguCpuDvfsMaxMhz(d), "idle hold target");
            Check(!dec.domain[d].shouldWrite, "idle hold no write");
            Check(!dec.domain[d].thermalForced, "idle hold not forced");
            CheckEq(st.lowStreak[d], window, "idle lowStreak accumulates");
            CheckEq(st.curMhz[d], daguCpuDvfsMaxMhz(d), "idle cur unchanged");
        }
    }

    DaguCpuDvfsDecision dec{};
    Check(dagu_cpu_dvfs_step(&st, &in, &dec), "idle sixth step ok");
    for (UINT32 d = 0u; d < DAGU_CPU_DVFS_DOMAIN_COUNT; d++) {
        CheckEq(dec.domain[d].targetMhz, daguCpuDvfsMinMhz(d), "6th window drops to min");
        Check(dec.domain[d].shouldWrite, "6th window writes");
        CheckEq(st.curMhz[d], daguCpuDvfsMinMhz(d), "cur reaches min");
        CheckEq(st.lowStreak[d], 0u, "streak reset after drop");
    }
    CheckEq64(st.writes, 3u, "three domains written");
    CheckEq64(st.ticks, 6u, "six ticks");
}

/* ---------------------------------------------------------------------------------------------
 * 4. A burst ramps immediately (55% utilization target); busy >= 70% enforces the hispeed floor on
 * the very same tick. */
static VOID TestImmediateBoostAndHispeed(VOID)
{
    // 65%: ceil(cur * 65 / 55), below hispeed for all three clusters (gold 710 -> 840 in one tick).
    {
        DaguCpuDvfsState st = StateAt(691u, 710u, 845u);
        const DaguCpuDvfsInput in = InputAll(65u, true, 1805u, 2419u, 2842u, false);
        DaguCpuDvfsDecision dec{};
        Check(dagu_cpu_dvfs_step(&st, &in, &dec), "65% step ok");
        const UINT32 expect[DAGU_CPU_DVFS_DOMAIN_COUNT] = {817u, 840u, 999u};
        for (UINT32 d = 0u; d < DAGU_CPU_DVFS_DOMAIN_COUNT; d++) {
            CheckEq(dec.domain[d].demandMhz, expect[d], "65% demand = ceil(cur*65/55)");
            CheckEq(dec.domain[d].targetMhz, expect[d], "65% target equals demand");
            Check(!dec.domain[d].highLoad, "65% is not high load");
            Check(dec.domain[d].shouldWrite, "65% ramps immediately");
            Check(dec.domain[d].targetMhz < daguCpuDvfsHispeedMhz(d), "65% stays below hispeed");
            CheckEq(st.curMhz[d], expect[d], "65% applied in one tick");
        }
        CheckEq(dec.domain[1].targetMhz, 840u, "gold 710@65 single-tick up to 840");
        CheckEq64(st.writes, 3u, "65% writes all three domains");
    }

    // 69%: still below the hispeed threshold; plain 55% target demand.
    {
        DaguCpuDvfsState st = StateAt(691u, 710u, 845u);
        const DaguCpuDvfsInput in = InputAll(69u, true, 1805u, 2419u, 2842u, false);
        DaguCpuDvfsDecision dec{};
        Check(dagu_cpu_dvfs_step(&st, &in, &dec), "69% step ok");
        const UINT32 expect[DAGU_CPU_DVFS_DOMAIN_COUNT] = {867u, 891u, 1061u};
        for (UINT32 d = 0u; d < DAGU_CPU_DVFS_DOMAIN_COUNT; d++) {
            CheckEq(dec.domain[d].demandMhz, expect[d], "69% demand below hispeed");
            Check(!dec.domain[d].highLoad, "69% is not high load");
            CheckEq(st.curMhz[d], expect[d], "69% applied immediately");
        }
    }

    // 70%: threshold reached, hispeed floor overrides demand on the same tick.
    {
        DaguCpuDvfsState st = StateAt(691u, 710u, 845u);
        const DaguCpuDvfsInput in = InputAll(70u, true, 1805u, 2419u, 2842u, false);
        DaguCpuDvfsDecision dec{};
        Check(dagu_cpu_dvfs_step(&st, &in, &dec), "70% step ok");
        for (UINT32 d = 0u; d < DAGU_CPU_DVFS_DOMAIN_COUNT; d++) {
            Check(dec.domain[d].highLoad, "70% is high load");
            CheckEq(dec.domain[d].targetMhz, daguCpuDvfsHispeedMhz(d), "70% hits hispeed");
            CheckEq(st.curMhz[d], daguCpuDvfsHispeedMhz(d), "70% applied immediately");
        }
        CheckEq64(st.highLoadHits, 3u, "high load counted per domain");
    }

    // 75%: gold 710 leaps straight to the 1958 MHz hispeed row in one tick.
    {
        DaguCpuDvfsState st = StateAt(691u, 710u, 845u);
        const DaguCpuDvfsInput in = InputAll(75u, true, 1805u, 2419u, 2842u, false);
        DaguCpuDvfsDecision dec{};
        Check(dagu_cpu_dvfs_step(&st, &in, &dec), "75% step ok");
        CheckEq(dec.domain[1].targetMhz, daguCpuDvfsHispeedMhz(1), "gold 710@75 leaps to hispeed");
        CheckEq(st.curMhz[1], 1958u, "gold 710@75 lands on 1958 in one tick");
        CheckEq64(st.writes, 3u, "75% writes all three domains");
    }

    // 100% from min: still capped by hispeed, never beyond max.
    {
        DaguCpuDvfsState st = StateAt(691u, 710u, 845u);
        const DaguCpuDvfsInput in = InputAll(100u, true, 1805u, 2419u, 2842u, false);
        DaguCpuDvfsDecision dec{};
        Check(dagu_cpu_dvfs_step(&st, &in, &dec), "100% step ok");
        for (UINT32 d = 0u; d < DAGU_CPU_DVFS_DOMAIN_COUNT; d++) {
            CheckEq(dec.domain[d].targetMhz, daguCpuDvfsHispeedMhz(d), "100% target hispeed");
            Check(dec.domain[d].targetMhz <= daguCpuDvfsMaxMhz(d), "100% never over max");
        }
    }
}

/* ---------------------------------------------------------------------------------------------
 * 5. Touch floor for 1.5 s (as a boolean window), then six low windows to decay. */
static VOID TestTouchFloor(VOID)
{
    DaguCpuDvfsState st = StateAt(691u, 710u, 845u);
    const DaguCpuDvfsInput touch = InputAll(0u, true, 1805u, 2419u, 2842u, true);
    const DaguCpuDvfsInput idle = InputAll(0u, true, 1805u, 2419u, 2842u, false);

    DaguCpuDvfsDecision dec{};
    Check(dagu_cpu_dvfs_step(&st, &touch, &dec), "touch step ok");
    for (UINT32 d = 0u; d < DAGU_CPU_DVFS_DOMAIN_COUNT; d++) {
        CheckEq(dec.domain[d].targetMhz, daguCpuDvfsTouchFloorMhz(d), "touch floor target");
        Check(dec.domain[d].touchBoosted, "touchBoosted set");
        Check(dec.domain[d].shouldWrite, "touch leaps immediately");
        CheckEq(st.curMhz[d], daguCpuDvfsTouchFloorMhz(d), "touch floor applied");
    }
    CheckEq64(st.touchBoostHits, 1u, "first touch edge counted");

    // A second tick inside the same window does not count a new hit and does not rewrite.
    Check(dagu_cpu_dvfs_step(&st, &touch, &dec), "touch hold step ok");
    CheckEq64(st.touchBoostHits, 1u, "still the same touch window");
    for (UINT32 d = 0u; d < DAGU_CPU_DVFS_DOMAIN_COUNT; d++) {
        CheckEq(dec.domain[d].targetMhz, daguCpuDvfsTouchFloorMhz(d), "touch floor held");
        Check(!dec.domain[d].shouldWrite, "touch floor already in place");
    }

    // Window expires: five windows held, sixth drops to min.
    for (UINT32 window = 1u; window < DAGU_CPU_DVFS_LOW_WINDOWS; window++) {
        Check(dagu_cpu_dvfs_step(&st, &idle, &dec), "touch expiry step ok");
        for (UINT32 d = 0u; d < DAGU_CPU_DVFS_DOMAIN_COUNT; d++) {
            CheckEq(dec.domain[d].targetMhz, daguCpuDvfsTouchFloorMhz(d),
                    "post-touch hold until the sixth window");
            Check(!dec.domain[d].shouldWrite, "post-touch no write yet");
            CheckEq(st.lowStreak[d], window, "post-touch streak");
        }
    }
    Check(dagu_cpu_dvfs_step(&st, &idle, &dec), "post-touch drop step ok");
    for (UINT32 d = 0u; d < DAGU_CPU_DVFS_DOMAIN_COUNT; d++) {
        CheckEq(dec.domain[d].targetMhz, daguCpuDvfsMinMhz(d), "post-touch drops to min");
        Check(dec.domain[d].shouldWrite, "post-touch drop writes");
    }

    // Touch floor is clamped by a lower thermal cap.
    {
        DaguCpuDvfsState st2 = StateAt(691u, 710u, 845u);
        const DaguCpuDvfsInput hotTouch = InputAll(0u, true, 1000u, 1000u, 1000u, true);
        DaguCpuDvfsDecision d2{};
        Check(dagu_cpu_dvfs_step(&st2, &hotTouch, &d2), "touch+cap step ok");
        for (UINT32 d = 0u; d < DAGU_CPU_DVFS_DOMAIN_COUNT; d++) {
            CheckEq(d2.domain[d].targetMhz, 1000u, "touch floor clamped to thermal cap");
            Check(d2.domain[d].effectiveCapMhz == 1000u, "effective cap is 1000");
        }
    }
}

/* ---------------------------------------------------------------------------------------------
 * 6. Thermal hard clamp: immediate, bypasses the six-window wait and the dead band. */
static VOID TestThermalHardClamp(VOID)
{
    DaguCpuDvfsState st = StateAt(1805u, 2419u, 2842u);
    const DaguCpuDvfsInput hot = InputAll(0u, true, 1517u, 1766u, 1978u, false);

    DaguCpuDvfsDecision dec{};
    Check(dagu_cpu_dvfs_step(&st, &hot, &dec), "thermal step ok");
    for (UINT32 d = 0u; d < DAGU_CPU_DVFS_DOMAIN_COUNT; d++) {
        CheckEq(dec.domain[d].effectiveCapMhz, daguCpuDvfsConservativeMaxMhz(d), "cap read");
        Check(dec.domain[d].thermalForced, "forced flag set");
        Check(dec.domain[d].shouldWrite, "forced write");
        CheckEq(dec.domain[d].targetMhz, daguCpuDvfsConservativeMaxMhz(d), "drop straight to cap");
        CheckEq(st.curMhz[d], daguCpuDvfsConservativeMaxMhz(d), "cur is cap after one tick");
        CheckEq(st.lowStreak[d], 0u, "forced move clears streak");
    }

    // Now at the cap: ordinary six-window decay down to min.
    for (UINT32 window = 1u; window < DAGU_CPU_DVFS_LOW_WINDOWS; window++) {
        Check(dagu_cpu_dvfs_step(&st, &hot, &dec), "post-clamp hold step ok");
        for (UINT32 d = 0u; d < DAGU_CPU_DVFS_DOMAIN_COUNT; d++) {
            CheckEq(dec.domain[d].targetMhz, daguCpuDvfsConservativeMaxMhz(d),
                    "post-clamp hold");
            Check(!dec.domain[d].shouldWrite, "post-clamp no write");
            Check(!dec.domain[d].thermalForced, "cap == cur is not forced");
        }
    }
    Check(dagu_cpu_dvfs_step(&st, &hot, &dec), "post-clamp drop step ok");
    for (UINT32 d = 0u; d < DAGU_CPU_DVFS_DOMAIN_COUNT; d++) {
        CheckEq(dec.domain[d].targetMhz, daguCpuDvfsMinMhz(d), "post-clamp eventually min");
    }

    // Dead band is bypassed: a 26 MHz thermal drop still writes.
    {
        DaguCpuDvfsState st2 = StateAt(1517u, 1766u, 1978u);
        const DaguCpuDvfsInput small = InputAll(0u, true, 1490u, 1740u, 1950u, false);
        DaguCpuDvfsDecision d2{};
        Check(dagu_cpu_dvfs_step(&st2, &small, &d2), "small thermal step ok");
        for (UINT32 d = 0u; d < DAGU_CPU_DVFS_DOMAIN_COUNT; d++) {
            Check(d2.domain[d].thermalForced, "small thermal drop forced");
            Check(d2.domain[d].shouldWrite, "small thermal drop writes inside dead band");
            Check(AbsDiff(d2.domain[d].targetMhz, st2.curMhz[d]) == 0u, "target is new cur");
        }
        CheckEq(d2.domain[0].targetMhz, 1490u, "little target cap");
        CheckEq(d2.domain[1].targetMhz, 1740u, "gold target cap");
        CheckEq(d2.domain[2].targetMhz, 1950u, "prime target cap");
    }

    // A cap above maxMhz is capped by maxMhz; a cap below minMhz clamps to minMhz.
    {
        DaguCpuDvfsState st3 = StateAt(1805u, 2419u, 2842u);
        const DaguCpuDvfsInput huge = InputAll(100u, true, 9999u, 9999u, 9999u, false);
        DaguCpuDvfsDecision d3{};
        Check(dagu_cpu_dvfs_step(&st3, &huge, &d3), "huge cap step ok");
        for (UINT32 d = 0u; d < DAGU_CPU_DVFS_DOMAIN_COUNT; d++) {
            CheckEq(d3.domain[d].effectiveCapMhz, daguCpuDvfsMaxMhz(d), "huge cap capped at max");
            Check(d3.domain[d].targetMhz <= daguCpuDvfsMaxMhz(d), "target never over max");
        }

        DaguCpuDvfsState st4 = StateAt(1805u, 2419u, 2842u);
        const DaguCpuDvfsInput tiny = InputAll(100u, true, 1u, 1u, 1u, false);
        DaguCpuDvfsDecision d4{};
        Check(dagu_cpu_dvfs_step(&st4, &tiny, &d4), "tiny cap step ok");
        for (UINT32 d = 0u; d < DAGU_CPU_DVFS_DOMAIN_COUNT; d++) {
            CheckEq(d4.domain[d].effectiveCapMhz, daguCpuDvfsMinMhz(d), "tiny cap clamped to min");
            Check(d4.domain[d].thermalForced, "tiny cap forces");
            CheckEq(d4.domain[d].targetMhz, daguCpuDvfsMinMhz(d), "tiny cap target min");
        }
    }
}

/* ---------------------------------------------------------------------------------------------
 * 7. Missing thermal caps: conservative ceilings are the hard clamp, never maxMhz. */
static VOID TestThermalFallback(VOID)
{
    DaguCpuDvfsState st = StateAt(1805u, 2419u, 2842u);
    const DaguCpuDvfsInput noThermal = InputAll(100u, false, 9999u, 9999u, 9999u, false);
    DaguCpuDvfsDecision dec{};
    Check(dagu_cpu_dvfs_step(&st, &noThermal, &dec), "fallback step ok");
    for (UINT32 d = 0u; d < DAGU_CPU_DVFS_DOMAIN_COUNT; d++) {
        const UINT32 cons = daguCpuDvfsConservativeMaxMhz(d);
        CheckEq(dec.domain[d].effectiveCapMhz, cons, "fallback effective cap");
        Check(dec.domain[d].thermalForced, "fallback forces down from max");
        Check(dec.domain[d].shouldWrite, "fallback writes");
        CheckEq(dec.domain[d].targetMhz, cons, "fallback target conservative");
        Check(dec.domain[d].targetMhz <= cons && dec.domain[d].targetMhz <= daguCpuDvfsMaxMhz(d),
              "fallback never over conservative/max");
    }

    // From min with full load: hispeed is clamped to the conservative ceiling where it is higher
    // (gold 1958 -> 1766, prime 2170 -> 1978), while little's 1517 fits exactly.
    DaguCpuDvfsState st2 = StateAt(691u, 710u, 845u);
    const DaguCpuDvfsInput noThermalIdleCaps = InputAll(100u, false, 0u, 0u, 0u, false);
    DaguCpuDvfsDecision d2{};
    Check(dagu_cpu_dvfs_step(&st2, &noThermalIdleCaps, &d2), "fallback boost step ok");
    const UINT32 fallbackBoost[DAGU_CPU_DVFS_DOMAIN_COUNT] = {1517u, 1766u, 1978u};
    for (UINT32 d = 0u; d < DAGU_CPU_DVFS_DOMAIN_COUNT; d++) {
        CheckEq(d2.domain[d].effectiveCapMhz, daguCpuDvfsConservativeMaxMhz(d),
                "fallback ignores thermalCapMhz values");
        CheckEq(d2.domain[d].targetMhz, fallbackBoost[d], "hispeed clamped to fallback cap");
        Check(d2.domain[d].targetMhz <= daguCpuDvfsConservativeMaxMhz(d), "hispeed <= conservative");
    }
}

/* ---------------------------------------------------------------------------------------------
 * 8. 50 MHz dead band in both directions (and low-window reset on an exact demand match). */
static VOID TestDeadband(VOID)
{
    DaguCpuDvfsState st = StateAt(1200u, 1200u, 1200u);
    DaguCpuDvfsDecision dec{};

    // 56%: ceil(1200 * 56 / 55) = 1222, +22 MHz -> suppressed.
    const DaguCpuDvfsInput up22 = InputAll(56u, true, 1805u, 2419u, 2842u, false);
    Check(dagu_cpu_dvfs_step(&st, &up22, &dec), "deadband up22 step ok");
    for (UINT32 d = 0u; d < DAGU_CPU_DVFS_DOMAIN_COUNT; d++) {
        CheckEq(dec.domain[d].demandMhz, 1222u, "up22 demand 1222");
        CheckEq(dec.domain[d].targetMhz, 1222u, "up22 target");
        Check(!dec.domain[d].shouldWrite, "up22 suppressed by dead band");
        CheckEq(st.curMhz[d], 1200u, "up22 cur unchanged");
    }

    // 57%: 1244, +44 MHz -> still suppressed.
    const DaguCpuDvfsInput up44 = InputAll(57u, true, 1805u, 2419u, 2842u, false);
    Check(dagu_cpu_dvfs_step(&st, &up44, &dec), "deadband up44 step ok");
    for (UINT32 d = 0u; d < DAGU_CPU_DVFS_DOMAIN_COUNT; d++) {
        CheckEq(dec.domain[d].targetMhz, 1244u, "up44 target");
        Check(!dec.domain[d].shouldWrite, "up44 suppressed by dead band");
    }
    CheckEq64(st.writes, 0u, "two suppressed ups wrote nothing");

    // 58%: 1266, +66 MHz -> write, and the streak is cleared by the up.
    const DaguCpuDvfsInput up66 = InputAll(58u, true, 1805u, 2419u, 2842u, false);
    Check(dagu_cpu_dvfs_step(&st, &up66, &dec), "deadband up66 step ok");
    for (UINT32 d = 0u; d < DAGU_CPU_DVFS_DOMAIN_COUNT; d++) {
        CheckEq(dec.domain[d].targetMhz, 1266u, "up66 target");
        Check(dec.domain[d].shouldWrite, "up66 crosses dead band");
        CheckEq(st.curMhz[d], 1266u, "up66 applied");
        CheckEq(st.lowStreak[d], 0u, "up clears streak");
    }
    CheckEq64(st.writes, 3u, "three up writes");

    // Down: 54% -> ceil(1200 * 54 / 55) = 1179 (-21). The sixth low window selects 1179 but the
    // 50 MHz dead band suppresses the write.
    {
        DaguCpuDvfsState dstate = StateAt(1200u, 1200u, 1200u);
        const DaguCpuDvfsInput down21 = InputAll(54u, true, 1805u, 2419u, 2842u, false);
        for (UINT32 window = 1u; window < DAGU_CPU_DVFS_LOW_WINDOWS; window++) {
            Check(dagu_cpu_dvfs_step(&dstate, &down21, &dec), "deadband down hold step");
            for (UINT32 d = 0u; d < DAGU_CPU_DVFS_DOMAIN_COUNT; d++) {
                CheckEq(dec.domain[d].targetMhz, 1200u, "down21 still holding");
                Check(!dec.domain[d].shouldWrite, "down21 hold no write");
            }
        }
        Check(dagu_cpu_dvfs_step(&dstate, &down21, &dec), "deadband down sixth step");
        for (UINT32 d = 0u; d < DAGU_CPU_DVFS_DOMAIN_COUNT; d++) {
            CheckEq(dec.domain[d].targetMhz, 1179u, "down21 target after 6 windows");
            Check(!dec.domain[d].shouldWrite, "down21 suppressed by dead band");
            CheckEq(dstate.curMhz[d], 1200u, "down21 cur unchanged");
            CheckEq(dstate.lowStreak[d], 0u, "deadband drop resets streak");
        }
        CheckEq64(dstate.writes, 0u, "deadband drop wrote nothing");

        // Repeating the same demand never leaks a write.
        for (UINT32 window = 1u; window <= DAGU_CPU_DVFS_LOW_WINDOWS; window++) {
            Check(dagu_cpu_dvfs_step(&dstate, &down21, &dec), "deadband repeat step");
        }
        CheckEq64(dstate.writes, 0u, "repeated deadband drop still wrote nothing");
        CheckEq(dstate.curMhz[0], 1200u, "repeated deadband keeps cur");

        // 52%: ceil(1200 * 52 / 55) = 1135 (-65) -> after six windows it writes.
        const DaguCpuDvfsInput down65 = InputAll(52u, true, 1805u, 2419u, 2842u, false);
        for (UINT32 window = 1u; window < DAGU_CPU_DVFS_LOW_WINDOWS; window++) {
            Check(dagu_cpu_dvfs_step(&dstate, &down65, &dec), "down65 hold step");
            for (UINT32 d = 0u; d < DAGU_CPU_DVFS_DOMAIN_COUNT; d++) {
                CheckEq(dec.domain[d].targetMhz, 1200u, "down65 holds 5 windows");
            }
        }
        Check(dagu_cpu_dvfs_step(&dstate, &down65, &dec), "down65 sixth step");
        for (UINT32 d = 0u; d < DAGU_CPU_DVFS_DOMAIN_COUNT; d++) {
            CheckEq(dec.domain[d].targetMhz, 1135u, "down65 target");
            Check(dec.domain[d].shouldWrite, "down65 writes after 6 windows");
            CheckEq(dstate.curMhz[d], 1135u, "down65 applied");
        }
    }
}

/* Exact demand match resets the streak; an up move also clears it. */
static VOID TestStreakReset(VOID)
{
    DaguCpuDvfsState st = StateAt(1200u, 1200u, 1200u);
    const DaguCpuDvfsInput low = InputAll(50u, true, 1805u, 2419u, 2842u, false);
    const DaguCpuDvfsInput exact = InputAll(55u, true, 1805u, 2419u, 2842u, false);
    const DaguCpuDvfsInput full = InputAll(100u, true, 1805u, 2419u, 2842u, false);
    DaguCpuDvfsDecision dec{};

    Check(dagu_cpu_dvfs_step(&st, &low, &dec), "streak low 1");
    Check(dagu_cpu_dvfs_step(&st, &low, &dec), "streak low 2");
    for (UINT32 d = 0u; d < DAGU_CPU_DVFS_DOMAIN_COUNT; d++) {
        CheckEq(st.lowStreak[d], 2u, "streak at 2");
        CheckEq(dec.domain[d].demandMhz, 1091u, "50% demand 1091");
    }

    Check(dagu_cpu_dvfs_step(&st, &exact, &dec), "exact step");
    for (UINT32 d = 0u; d < DAGU_CPU_DVFS_DOMAIN_COUNT; d++) {
        CheckEq(dec.domain[d].demandMhz, 1200u, "55% demand equals cur");
        CheckEq(st.lowStreak[d], 0u, "exact match resets streak");
        Check(!dec.domain[d].shouldWrite, "exact match does not write");
    }
    for (UINT32 window = 1u; window < DAGU_CPU_DVFS_LOW_WINDOWS; window++) {
        Check(dagu_cpu_dvfs_step(&st, &low, &dec), "streak restarted");
        for (UINT32 d = 0u; d < DAGU_CPU_DVFS_DOMAIN_COUNT; d++) {
            CheckEq(dec.domain[d].targetMhz, 1200u, "restarted streak holds");
            CheckEq(st.lowStreak[d], window, "restarted streak count");
        }
    }
    Check(dagu_cpu_dvfs_step(&st, &low, &dec), "restarted sixth step");
    for (UINT32 d = 0u; d < DAGU_CPU_DVFS_DOMAIN_COUNT; d++) {
        CheckEq(dec.domain[d].targetMhz, 1091u, "restarted 6th drops");
        CheckEq(st.curMhz[d], 1091u, "restarted 6th applied");
    }

    // Up move clears a partial streak.
    DaguCpuDvfsState st2 = StateAt(1200u, 1200u, 1200u);
    Check(dagu_cpu_dvfs_step(&st2, &low, &dec), "upclear low 1");
    Check(dagu_cpu_dvfs_step(&st2, &low, &dec), "upclear low 2");
    Check(dagu_cpu_dvfs_step(&st2, &full, &dec), "upclear full");
    // 1200 MHz at 100% busy: demand = ceil(1200 * 100 / 55) = 2182 (little clamped to its 1805 cap).
    const UINT32 fullTarget[DAGU_CPU_DVFS_DOMAIN_COUNT] = {1805u, 2182u, 2182u};
    for (UINT32 d = 0u; d < DAGU_CPU_DVFS_DOMAIN_COUNT; d++) {
        Check(dec.domain[d].shouldWrite, "high load writes immediately");
        CheckEq(st2.lowStreak[d], 0u, "immediate up clears streak");
        CheckEq(st2.curMhz[d], fullTarget[d], "immediate up to demand/cap");
    }
}

/* ---------------------------------------------------------------------------------------------
 * 9. Invariant fuzz: deterministic random inputs, independent oracle for every decision. */
static UINT32 NextRandom(UINT32 *state)
{
    *state = *state * 1664525u + 1013904223u;
    return *state;
}

static VOID TestInvariants(VOID)
{
    DaguCpuDvfsState st = StateAt(1805u, 2419u, 2842u);
    UINT32 rng = 0x5EED1234u;
    UINT64 expectTicks = 0u;
    UINT64 expectWrites = 0u;
    UINT64 expectTouchHits = 0u;
    UINT64 expectHighHits = 0u;
    BOOL expectTouch = false;

    for (UINT32 iter = 0u; iter < 2500u; iter++) {
        DaguCpuDvfsInput in{};
        for (UINT32 d = 0u; d < DAGU_CPU_DVFS_DOMAIN_COUNT; d++) {
            in.maxBusyPct[d] = NextRandom(&rng) % 131u;  // includes > 100 to check clamping
            in.thermalCapMhz[d] = NextRandom(&rng) % 5001u;
        }
        in.thermalValid = (NextRandom(&rng) % 5u) != 0u;
        in.touchActive = (NextRandom(&rng) % 4u) == 0u;

        UINT32 prevCur[DAGU_CPU_DVFS_DOMAIN_COUNT];
        UINT32 prevLow[DAGU_CPU_DVFS_DOMAIN_COUNT];
        for (UINT32 d = 0u; d < DAGU_CPU_DVFS_DOMAIN_COUNT; d++) {
            prevCur[d] = st.curMhz[d];
            prevLow[d] = st.lowStreak[d];
        }
        const UINT64 prevHighHits = st.highLoadHits;

        DaguCpuDvfsDecision dec{};
        Check(dagu_cpu_dvfs_step(&st, &in, &dec), "fuzz step ok");
        expectTicks++;

        expectTouchHits = (expectTouch || !in.touchActive) ? expectTouchHits
                                                           : (expectTouchHits + 1u);
        expectTouch = in.touchActive;
        CheckEq64(st.ticks, expectTicks, "fuzz ticks");
        CheckEq64(st.touchBoostHits, expectTouchHits, "fuzz touch hit edges");
        Check(st.touchActive == in.touchActive, "fuzz touchActive tracked");
        Check(dec.touchActive == in.touchActive, "fuzz decision touchActive");

        UINT32 writesThisTick = 0u;
        UINT32 highHitsThisTick = 0u;
        for (UINT32 d = 0u; d < DAGU_CPU_DVFS_DOMAIN_COUNT; d++) {
            const UINT32 minMhz = daguCpuDvfsMinMhz(d);
            const UINT32 maxMhz = daguCpuDvfsMaxMhz(d);
            const UINT32 cons = daguCpuDvfsConservativeMaxMhz(d);
            const UINT32 busy = (in.maxBusyPct[d] > 100u) ? 100u : in.maxBusyPct[d];
            const UINT32 cap = daguCpuDvfsEffectiveCapMhz(d, in.thermalValid, in.thermalCapMhz);
            const UINT32 cur = prevCur[d];

            CheckEq(dec.domain[d].busyPct, busy, "fuzz busy clamped");
            CheckEq(dec.domain[d].effectiveCapMhz, cap, "fuzz effective cap");
            Check(cap >= minMhz && cap <= maxMhz, "fuzz cap bounds");
            if (!in.thermalValid) {
                Check(cap == cons && cap <= cons, "fuzz fallback cap is conservative");
            }
            Check(dec.domain[d].touchBoosted == in.touchActive, "fuzz touchBoosted");

            // Independent demand oracle.
            UINT32 oracle = (UINT32)(((UINT64)cur * (UINT64)busy + 54ULL) / 55ULL);
            const BOOL high = (busy >= DAGU_CPU_DVFS_HISPEED_BUSY_PCT);
            if (high) {
                if (oracle < daguCpuDvfsHispeedMhz(d)) {
                    oracle = daguCpuDvfsHispeedMhz(d);
                }
            }
            if (in.touchActive) {
                if (oracle < daguCpuDvfsTouchFloorMhz(d)) {
                    oracle = daguCpuDvfsTouchFloorMhz(d);
                }
            }
            if (oracle < minMhz) {
                oracle = minMhz;
            }
            if (oracle > cap) {
                oracle = cap;
            }
            CheckEq(dec.domain[d].demandMhz, oracle, "fuzz demand oracle");
            Check(dec.domain[d].demandMhz >= minMhz && dec.domain[d].demandMhz <= cap,
                  "fuzz demand bounds");
            Check(dec.domain[d].highLoad == high, "fuzz highLoad flag");
            if (high) {
                highHitsThisTick++;
            }

            // Independent target/streak/write oracle.
            UINT32 expectTarget = cur;
            UINT32 expectStreak = 0u;
            BOOL expectForced = false;
            if (oracle > cur) {
                expectTarget = oracle;
            } else if (oracle < cur) {
                if (cap < cur) {
                    expectTarget = cap;
                    expectForced = true;
                } else {
                    const UINT32 next = prevLow[d] + 1u;
                    if (next >= DAGU_CPU_DVFS_LOW_WINDOWS) {
                        expectTarget = oracle;
                        expectStreak = 0u;
                    } else {
                        expectTarget = cur;
                        expectStreak = next;
                    }
                }
            }
            const BOOL expectWrite =
                expectForced || (AbsDiff(expectTarget, cur) >= DAGU_CPU_DVFS_DEADBAND_MHZ);

            CheckEq(dec.domain[d].targetMhz, expectTarget, "fuzz target oracle");
            Check(dec.domain[d].thermalForced == expectForced, "fuzz thermalForced oracle");
            Check(dec.domain[d].shouldWrite == expectWrite, "fuzz shouldWrite oracle");
            CheckEq(st.lowStreak[d], expectStreak, "fuzz lowStreak oracle");
            Check(st.curMhz[d] >= minMhz && st.curMhz[d] <= maxMhz, "fuzz state cur bounds");
            Check(st.curMhz[d] <= cap || expectForced, "fuzz state never over cap");
            Check(dec.domain[d].targetMhz >= minMhz && dec.domain[d].targetMhz <= cap,
                  "fuzz target bounds");
            Check(dec.domain[d].targetMhz <= maxMhz && dec.domain[d].targetMhz <= 2842u,
                  "fuzz never exceeds 2842 MHz");

            if (expectWrite) {
                CheckEq(st.curMhz[d], expectTarget, "fuzz write applies target");
                Check(dec.domain[d].targetMhz == expectTarget, "fuzz written target matches");
                writesThisTick++;
            } else {
                CheckEq(st.curMhz[d], cur, "fuzz suppressed write keeps cur");
                Check(AbsDiff(dec.domain[d].targetMhz, cur) < DAGU_CPU_DVFS_DEADBAND_MHZ,
                      "fuzz dead band < 50");
            }
            if (expectForced) {
                Check(dec.domain[d].shouldWrite, "fuzz forced always writes");
                Check(dec.domain[d].targetMhz == cap, "fuzz forced target is cap");
            }
        }
        expectWrites += writesThisTick;
        expectHighHits += highHitsThisTick;
        CheckEq64(st.writes, expectWrites, "fuzz writes counter");
        CheckEq64(st.highLoadHits, expectHighHits, "fuzz highLoadHits counter");
        Check(st.highLoadHits == prevHighHits + highHitsThisTick, "fuzz high hits delta");
    }
}

int main(VOID)
{
    TestConstants();
    TestEffectiveCap();
    TestStateInitAndNulls();
    TestIdleDecay();
    TestImmediateBoostAndHispeed();
    TestTouchFloor();
    TestThermalHardClamp();
    TestThermalFallback();
    TestDeadband();
    TestStreakReset();
    TestInvariants();

    std::printf("dvfs_core_test: %u checks, %u failures\n", (unsigned)gChecks,
                (unsigned)gFailures);
    if (gFailures != 0u) {
        return 1;
    }
    return 0;
}

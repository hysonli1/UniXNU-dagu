// SPDX-License-Identifier: BSD-2-Clause-Patent
// SM8250-AC CPU DVFS governor policy core for dagu (Xiaomi Pad 5 Pro 12.4).
//
// Pure header: no IOKit, no XNU, no libc, no floating point, no global state. Given the current
// per-cluster frequency, the busiest core's utilization in each cluster, the thermal ceiling and
// the touch-boost flag, one call to dagu_cpu_dvfs_step() produces the next frequency target for
// all three clusters. That is the whole policy the 50 ms kernel thread in DaguCpuDvfs.cpp runs;
// keeping it here means a host test can check every branch (boost, touch floor, thermal clamp,
// six-window decay, 50 MHz dead band) without a device.
//
// The numbers are the dagu Android baseline fused with the nx769j/sheng schedutil experience:
//
//   cluster (domain)      0 little    1 gold      2 prime
//   minMhz                  691         710          845
//   maxMhz (LUT cc=4)      1805        2419         2842
//   conservativeMaxMhz     1517        1766         1978   (thermal cap unavailable)
//   hispeedMhz             1517        1958         2170   (busy >= 70%)
//   touchFloorMhz          1517        1958         1862   (1.5 s touch sling window)
//
// The demand target is 55% utilization: demand = ceil(cur * busy / 55%), so anything busier
// than 55% ramps up on the very next 50 ms tick instead of waiting for the old 80% point.
//
// The safety red lines:
//
//   1. Never exceed maxMhz (2842 MHz on prime): every target is clamped to effectiveCap, and
//      effectiveCap itself is capped by maxMhz. The 3187 MHz boost row is never reachable here.
//   2. When the thermal ceiling cannot be read, fall back to conservativeMaxMhz -- not to maxMhz.
//      A missing thermal driver must make the machine slower, never hotter.
//   3. A thermal ceiling below the current frequency is a hard clamp and is applied immediately,
//      bypassing both the six-window decay and the 50 MHz dead band.
//
// Everything here is C++11-compatible inline code: POD structs, integer arithmetic only, so the
// same header compiles into the kernel TU with -fno-exceptions -fno-rtti -mgeneral-regs-only and
// into the host test with sanitizers.
#ifndef DAGU_CPU_DVFS_CORE_H
#define DAGU_CPU_DVFS_CORE_H

#include "types.h"

#define DAGU_CPU_DVFS_DOMAIN_COUNT 3u

// 50 ms per policy tick; 40 ticks = the 2 s thermal poll cadence in DaguCpuDvfs.cpp.
#define DAGU_CPU_DVFS_TICK_MS       50u
#define DAGU_CPU_DVFS_THERMAL_TICKS 40u

// Consecutive low-load windows before a frequency drop is accepted (300 ms at 50 ms/tick), and the
// write dead band.
#define DAGU_CPU_DVFS_LOW_WINDOWS      6u
#define DAGU_CPU_DVFS_DEADBAND_MHZ     50u

// A single core >= 70% busy leaps straight to hispeedMhz; the touch floor holds for 1.5 s so a
// flick's inertial scroll after the finger lifts stays boosted.
#define DAGU_CPU_DVFS_HISPEED_BUSY_PCT 70u
#define DAGU_CPU_DVFS_TOUCH_WINDOW_MS  1500u

// ---------------------------------------------------------------------------------------------
// Per-cluster constants (MHz). Invalid domains answer 0 so a typo cannot silently select
// another cluster's ceiling.

static inline UINT32 daguCpuDvfsMinMhz(UINT32 domain)
{
    switch (domain) {
    case 0u: return 691u;   // Silver
    case 1u: return 710u;   // Gold
    case 2u: return 845u;   // Prime
    default: return 0u;
    }
}

static inline UINT32 daguCpuDvfsMaxMhz(UINT32 domain)
{
    switch (domain) {
    case 0u: return 1805u;
    case 1u: return 2419u;
    case 2u: return 2842u;
    default: return 0u;
    }
}

static inline UINT32 daguCpuDvfsConservativeMaxMhz(UINT32 domain)
{
    switch (domain) {
    case 0u: return 1517u;
    case 1u: return 1766u;
    case 2u: return 1978u;
    default: return 0u;
    }
}

static inline UINT32 daguCpuDvfsHispeedMhz(UINT32 domain)
{
    switch (domain) {
    case 0u: return 1517u;
    case 1u: return 1958u;
    case 2u: return 2170u;
    default: return 0u;
    }
}

static inline UINT32 daguCpuDvfsTouchFloorMhz(UINT32 domain)
{
    switch (domain) {
    case 0u: return 1517u;
    case 1u: return 1958u;
    case 2u: return 1862u;
    default: return 0u;
    }
}

// Effective ceiling for one domain: min(maxMhz, thermal ceiling when valid, otherwise
// conservativeMaxMhz), then raised to minMhz so the interval [minMhz, effectiveCap] is never
// empty even if a corrupt/degenerate thermal cap is published.
static inline UINT32 daguCpuDvfsEffectiveCapMhz(UINT32 domain, BOOL thermalValid,
                                                const UINT32 thermalCapMhz[DAGU_CPU_DVFS_DOMAIN_COUNT])
{
    if (domain >= DAGU_CPU_DVFS_DOMAIN_COUNT) {
        return 0u;
    }
    const UINT32 minMhz = daguCpuDvfsMinMhz(domain);
    const UINT32 maxMhz = daguCpuDvfsMaxMhz(domain);
    UINT32 cap;
    if (thermalValid && thermalCapMhz != nullptr) {
        cap = thermalCapMhz[domain];
    } else {
        cap = daguCpuDvfsConservativeMaxMhz(domain);
    }
    if (cap > maxMhz) {
        cap = maxMhz;
    }
    if (cap < minMhz) {
        cap = minMhz;
    }
    return cap;
}

// ---------------------------------------------------------------------------------------------
// State, input and output. All POD; zero-initialised in .bss by the driver (no static ctor).

typedef struct DaguCpuDvfsState {
    UINT32 curMhz[DAGU_CPU_DVFS_DOMAIN_COUNT];    // last frequency applied/agreed, per cluster
    UINT32 lowStreak[DAGU_CPU_DVFS_DOMAIN_COUNT]; // consecutive low-load windows (0..6)
    BOOL   touchActive;                           // previous tick's 1.5 s touch window
    UINT64 ticks;                                 // dagu_cpu_dvfs_step() calls
    UINT64 writes;                                // shouldWrite decisions issued
    UINT64 touchBoostHits;                        // rising edges of touchActive
    UINT64 highLoadHits;                          // per-domain ticks with busy >= 70%
} DaguCpuDvfsState;

typedef struct DaguCpuDvfsInput {
    UINT32 maxBusyPct[DAGU_CPU_DVFS_DOMAIN_COUNT]; // busiest core per cluster, 0..100
    UINT32 thermalCapMhz[DAGU_CPU_DVFS_DOMAIN_COUNT]; // ignored unless thermalValid
    BOOL   thermalValid;                           // true: both thermal caps were read
    BOOL   touchActive;                            // a touch landed within the last 1.5 s
} DaguCpuDvfsInput;

typedef struct DaguCpuDvfsDomainDecision {
    UINT32 busyPct;          // clamped input busy%
    UINT32 demandMhz;        // post-margin/post-boost demand, clamped to [min, effectiveCap]
    UINT32 effectiveCapMhz;  // ceiling actually used for this cluster
    UINT32 targetMhz;        // frequency selected this tick (== curMhz when holding)
    BOOL   shouldWrite;      // target differs enough to program the domain
    BOOL   thermalForced;    // target is the effectiveCap hard clamp (no dead band, no decay)
    BOOL   highLoad;         // busy >= 70% (hispeed floor applied)
    BOOL   touchBoosted;     // 1.5 s touch floor active
} DaguCpuDvfsDomainDecision;

typedef struct DaguCpuDvfsDecision {
    DaguCpuDvfsDomainDecision domain[DAGU_CPU_DVFS_DOMAIN_COUNT];
    BOOL touchActive;
} DaguCpuDvfsDecision;

// ---------------------------------------------------------------------------------------------
// Lifecycle helpers.

static inline VOID daguCpuDvfsStateClear(DaguCpuDvfsState *st)
{
    if (st == nullptr) {
        return;
    }
    UINT8 *bytes = (UINT8 *)st;
    for (UINTN i = 0u; i < sizeof(*st); i++) {
        bytes[i] = 0u;
    }
}

static inline VOID daguCpuDvfsDecisionClear(DaguCpuDvfsDecision *dec)
{
    if (dec == nullptr) {
        return;
    }
    UINT8 *bytes = (UINT8 *)dec;
    for (UINTN i = 0u; i < sizeof(*dec); i++) {
        bytes[i] = 0u;
    }
}

// Reset to a known state with the hardware's current MHz (null -> each cluster's minimum).
// Counters start at zero; values outside [minMhz, maxMhz] are clamped into the safe range.
static inline BOOL dagu_cpu_dvfs_state_init(DaguCpuDvfsState *st,
                                            const UINT32 currentMhz[DAGU_CPU_DVFS_DOMAIN_COUNT])
{
    if (st == nullptr) {
        return false;
    }
    daguCpuDvfsStateClear(st);
    for (UINT32 d = 0u; d < DAGU_CPU_DVFS_DOMAIN_COUNT; d++) {
        UINT32 cur = (currentMhz != nullptr) ? currentMhz[d] : 0u;
        const UINT32 minMhz = daguCpuDvfsMinMhz(d);
        const UINT32 maxMhz = daguCpuDvfsMaxMhz(d);
        if (cur < minMhz) {
            cur = minMhz;
        }
        if (cur > maxMhz) {
            cur = maxMhz;
        }
        st->curMhz[d] = cur;
    }
    return true;
}

// Record what the hardware actually reports after a write (or after a failed write). Keeps the
// state machine aligned with REG_DOMAIN_STATE without inventing a fresh low-load streak.
static inline BOOL dagu_cpu_dvfs_sync_actual(DaguCpuDvfsState *st, UINT32 domain, UINT32 actualMhz)
{
    if (st == nullptr || domain >= DAGU_CPU_DVFS_DOMAIN_COUNT) {
        return false;
    }
    const UINT32 minMhz = daguCpuDvfsMinMhz(domain);
    const UINT32 maxMhz = daguCpuDvfsMaxMhz(domain);
    UINT32 cur = actualMhz;
    if (cur < minMhz) {
        cur = minMhz;
    }
    if (cur > maxMhz) {
        cur = maxMhz;
    }
    st->curMhz[domain] = cur;
    st->lowStreak[domain] = 0u;
    return true;
}

// ---------------------------------------------------------------------------------------------
// One 50 ms policy tick.
//
//   demand = ceil(cur * busy / 55)   (target 55% utilization)
//   demand = max(demand, hispeed)   when busy >= 70%
//   demand = max(demand, touchFloor) when touchActive
//   demand = clamp(demand, minMhz, effectiveCap)
//
// Up moves are immediate. Down moves wait for six consecutive low windows (300 ms), except that a
// thermal ceiling below curMhz is a hard clamp applied at once. Writes whose target is within
// 50 MHz of the current frequency are suppressed unless the move is the thermal hard clamp.
//
// Returns false only for a null argument; out is always cleared first.
static inline BOOL dagu_cpu_dvfs_step(DaguCpuDvfsState *st, const DaguCpuDvfsInput *in,
                                      DaguCpuDvfsDecision *out)
{
    if (st == nullptr || in == nullptr || out == nullptr) {
        return false;
    }
    daguCpuDvfsDecisionClear(out);
    st->ticks++;

    if (in->touchActive && !st->touchActive) {
        st->touchBoostHits++;
    }
    st->touchActive = in->touchActive;
    out->touchActive = in->touchActive;

    for (UINT32 d = 0u; d < DAGU_CPU_DVFS_DOMAIN_COUNT; d++) {
        const UINT32 minMhz = daguCpuDvfsMinMhz(d);
        const UINT32 maxMhz = daguCpuDvfsMaxMhz(d);

        UINT32 busy = in->maxBusyPct[d];
        if (busy > 100u) {
            busy = 100u;
        }

        UINT32 cur = st->curMhz[d];
        if (cur < minMhz) {
            cur = minMhz;
        }
        if (cur > maxMhz) {
            cur = maxMhz;
        }
        st->curMhz[d] = cur;

        const UINT32 cap = daguCpuDvfsEffectiveCapMhz(d, in->thermalValid, in->thermalCapMhz);

        // Target 55% utilization: ceil(cur * busy / 55), pure integer. busy == 0 yields 0.
        UINT32 demand = (UINT32)(((UINT64)cur * (UINT64)busy + 54ULL) / 55ULL);
        const BOOL highLoad = (busy >= DAGU_CPU_DVFS_HISPEED_BUSY_PCT);
        if (highLoad) {
            const UINT32 hi = daguCpuDvfsHispeedMhz(d);
            if (demand < hi) {
                demand = hi;
            }
            st->highLoadHits++;
        }
        if (in->touchActive) {
            const UINT32 floorMhz = daguCpuDvfsTouchFloorMhz(d);
            if (demand < floorMhz) {
                demand = floorMhz;
            }
        }
        if (demand < minMhz) {
            demand = minMhz;
        }
        if (demand > cap) {
            demand = cap;
        }

        UINT32 target = cur;
        BOOL thermalForced = false;
        if (demand > cur) {
            // Immediate ramp-up: reduce latency on a new burst.
            target = demand;
            st->lowStreak[d] = 0u;
        } else if (demand < cur) {
            if (cap < cur) {
                // Thermal (or conservative fallback) ceiling is below where we run: hard clamp now.
                target = cap;
                thermalForced = true;
                st->lowStreak[d] = 0u;
            } else {
                st->lowStreak[d]++;
                if (st->lowStreak[d] >= DAGU_CPU_DVFS_LOW_WINDOWS) {
                    target = demand;
                    st->lowStreak[d] = 0u;
                }
            }
        } else {
            // Exact match: not a low-load window; break any partial decay streak.
            st->lowStreak[d] = 0u;
        }

        const UINT32 delta = (target > cur) ? (target - cur) : (cur - target);
        const BOOL shouldWrite = thermalForced || (delta >= DAGU_CPU_DVFS_DEADBAND_MHZ);
        if (shouldWrite) {
            st->curMhz[d] = target;
            st->writes++;
        }

        out->domain[d].busyPct = busy;
        out->domain[d].demandMhz = demand;
        out->domain[d].effectiveCapMhz = cap;
        out->domain[d].targetMhz = target;
        out->domain[d].shouldWrite = shouldWrite;
        out->domain[d].thermalForced = thermalForced;
        out->domain[d].highLoad = highLoad;
        out->domain[d].touchBoosted = in->touchActive;
    }
    return true;
}

#endif /* DAGU_CPU_DVFS_CORE_H */

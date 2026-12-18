// SPDX-License-Identifier: BSD-2-Clause-Patent
// SM8250-AC CPU DVFS governor driver for dagu (Xiaomi Pad 5 Pro 12.4).
//
// One 50 ms kernel thread drives the pure policy in DaguCpuDvfsCore.h:
//
//   every tick     sample per-cluster max CPU busy%  (dagu_epss_sample_cpu_load)
//                  read touch.last_active_ms         (HWMonitor, lock-free SeqLock read)
//                  read thermal caps                 (HWMonitor: perf.cap.gold_mhz / prime_mhz)
//                  run dagu_cpu_dvfs_step() and program the domains that should change
//   every 40 ticks (2 s) call dagu_thermal_poll_once() weakly so the thermal provider refreshes
//                  those caps; a build without the thermal archive simply skips the call and the
//                  policy falls back to the conservative ceilings.
//
// All cross-module calls are weak imports guarded by a null check: this archive can be linked
// before w2-perf-wire lands the EPSS/Thermal touch points without creating an unresolved-symbol
// or null-call hazard. The worker is created only when enabled, exits when disabled (hot stop),
// and is recreated on the next enable (hot start); one atomic token guarantees a single worker.
//
// State is POD and lives in .bss; there are no static constructors and no heap allocations here.

#include "DaguCpuDvfs.h"

#include "DaguCpuDvfsCore.h"
#include "debug/DebugUtil.h"
#include "hwmonitor/HWMonitor.h"
#include "../epss/DaguEpssCore.h" /* DaguCpuLoadSample, DAGU_EPSS_DOMAIN_COUNT (pure, no IOKit) */
#include "../thermal/DaguThermal.h" /* DaguThermalCaps: exact dagu_thermal_poll_once() signature */

#include <IOKit/IOLib.h>
#include <kern/thread.h>
#include <mach/mach_time.h>

static_assert(DAGU_CPU_DVFS_DOMAIN_COUNT == DAGU_EPSS_DOMAIN_COUNT,
              "governor and EPSS must agree on the three CPU clusters");
static_assert(DAGU_CPU_DVFS_DYNAMIC_MODE == DAGU_EPSS_MODE_DYNAMIC,
              "governor and EPSS must agree that mode 4 is the dynamic governor");

// ---------------------------------------------------------------------------------------------
// Cross-module thin interfaces. Declared here (not in DaguCpuDvfs.h) so the header stays free of
// the second batch's symbols. Every one is weak and called only after a non-null check.
extern "C" {
INT32 snprintf(CHAR8 *, UINTN, const CHAR8 *, ...);

BOOL   dagu_epss_is_ready(VOID) __attribute__((weak));
UINT32 dagu_epss_get_boot_mode(VOID) __attribute__((weak));
UINT32 dagu_epss_get_current_mhz(UINT32 domain) __attribute__((weak));
UINT32 dagu_epss_read_actual_mhz(UINT32 domain) __attribute__((weak));
BOOL   dagu_epss_set_domain_mhz(UINT32 domain, UINT32 targetMhz, UINT32 *outAppliedMhz)
    __attribute__((weak));
BOOL   dagu_epss_sample_cpu_load(DaguCpuLoadSample *out) __attribute__((weak));
BOOL   dagu_thermal_poll_once(DaguThermalCaps *out) __attribute__((weak));
}

namespace {

constexpr UINT32 kDomainCount = DAGU_CPU_DVFS_DOMAIN_COUNT;
constexpr UINT32 kThermalPollTicks = DAGU_CPU_DVFS_THERMAL_TICKS; /* 40 * 50 ms = 2 s */

// Runtime state. A POD in .bss: zero-initialised, no constructor, no destructor. The only fields
// touched from more than one thread are the atomic flags (enabled / workerRunning /
// workerStarting) and the monotonic counters, which are read atomically in format_status.
struct DvfsRuntime {
    DaguCpuDvfsState core;                      // policy state machine (worker-owned)
    UINT32 lastRequestMhz[kDomainCount];        // last target requested from EPSS, for status
    UINT32 lastEffectiveCapMhz[kDomainCount];   // last effective ceiling used, for status
    UINT32 lastBusyPct[kDomainCount];           // last busy sample, for status
    BOOL   lastThermalValid;                    // did the last tick see both thermal caps?
    BOOL   writeErrorLogged[kDomainCount];      // rate-limit one error line per domain
    UINT32 initClaim;                           // 0/1 idempotent init
    UINT32 enabled;                             // atomically updated by set_enabled/is_enabled
    UINT32 workerRunning;                       // atomic single-worker token
    UINT32 workerStarting;                      // atomic start serialiser
    UINT64 writeErrors;                         // failed dagu_epss_set_domain_mhz calls
    UINT64 loadSkips;                           // ticks with no valid load sample yet
    UINT64 threadStarts;                        // successful kernel_thread_start calls
    UINT64 thermalPolls;                        // weak dagu_thermal_poll_once calls
};

DvfsRuntime gDvfs;

// ---------------------------------------------------------------------------------------------
// Small helpers.

static inline BOOL DvfsEpssReady(VOID)
{
    return (dagu_epss_is_ready != nullptr) && dagu_epss_is_ready();
}

static inline UINT32 DvfsEpssBootMode(VOID)
{
    return (dagu_epss_get_boot_mode != nullptr) ? dagu_epss_get_boot_mode() : 0u;
}

// Monotonic uptime in milliseconds, identical to Touch's touchNowMs(): mach_absolute_time() is
// the absolute-time clock clock_get_uptime() returns (osfmk/kern/clock.c: *result =
// mach_absolute_time()), and absolutetime_to_nanoseconds() converts it to ns before the /1e6.
// touch.last_active_ms is published with the exact same expression in the same unit (ms), so the
// subtraction in DvfsTouchActive() compares two readings of one clock.
static UINT64 DvfsNowMs(VOID)
{
    UINT64 ns = 0u;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000ULL;
}

// The real REG_DOMAIN_STATE clock as EPSS decodes it; 0 when the hook is not linked.
static UINT32 DvfsReadActualMhz(UINT32 domain)
{
    if (dagu_epss_read_actual_mhz != nullptr) {
        return dagu_epss_read_actual_mhz(domain);
    }
    return 0u;
}

// Current frequency to seed the state machine with: the actual hardware readback first, then the
// last requested frequency, then the cluster minimum.
static UINT32 DvfsReadCurrentMhz(UINT32 domain)
{
    UINT32 mhz = DvfsReadActualMhz(domain);
    if (mhz == 0u && dagu_epss_get_current_mhz != nullptr) {
        mhz = dagu_epss_get_current_mhz(domain);
    }
    if (mhz == 0u) {
        mhz = daguCpuDvfsMinMhz(domain);
    }
    return mhz;
}

// Read the two thermal ceilings published by the thermal provider. Both must be present and
// non-zero for the caps to count as valid; otherwise the core falls back to conservativeMaxMhz.
// Little has no thermal cap node, so its ceiling is the LUT max (1805 MHz).
static BOOL DvfsReadThermalCaps(UINT32 caps[kDomainCount])
{
    BOOL valid = false;
    UINT64 gold = 0u;
    UINT64 prime = 0u;
    const BOOL okGold = hw_mon_read_u64_force("perf.cap.gold_mhz", &gold);
    const BOOL okPrime = hw_mon_read_u64_force("perf.cap.prime_mhz", &prime);

    if (okGold && okPrime && gold != 0u && prime != 0u && gold <= 0xFFFFFFFFULL &&
        prime <= 0xFFFFFFFFULL) {
        valid = true;
    }

    if (valid) {
        caps[0] = daguCpuDvfsMaxMhz(0u);
        caps[1] = (UINT32)gold;
        caps[2] = (UINT32)prime;
    } else {
        // Ignored by the core when thermalValid is false; keep them meaningful for status output.
        for (UINT32 d = 0u; d < kDomainCount; d++) {
            caps[d] = daguCpuDvfsConservativeMaxMhz(d);
        }
    }
    return valid;
}

// A touch timestamp within [now - 1500 ms, now] activates the 1.5 s touch floor. A future
// timestamp (clock skew) is treated as inactive rather than underflowing the unsigned subtraction.
static BOOL DvfsTouchActive(UINT64 nowMs)
{
    UINT64 touchMs = 0u;
    if (!hw_mon_read_u64_force("touch.last_active_ms", &touchMs)) {
        return false;
    }
    if (nowMs < touchMs) {
        return false;
    }
    return (nowMs - touchMs) <= (UINT64)DAGU_CPU_DVFS_TOUCH_WINDOW_MS;
}

// ---------------------------------------------------------------------------------------------
// Policy loop.

static VOID DvfsTick(UINT32 tickIndex)
{
    if (!DvfsEpssReady()) {
        return;
    }

    // 2 s thermal refresh: let the thermal provider update perf.cap.* in HWMonitor before we read
    // it. Weak, so a build without the thermal archive is a no-op.
    if ((tickIndex % kThermalPollTicks) == 0u) {
        if (dagu_thermal_poll_once != nullptr) {
            (VOID)dagu_thermal_poll_once(nullptr);
            gDvfs.thermalPolls++;
        }
    }

    DaguCpuLoadSample sample{};
    if (dagu_epss_sample_cpu_load == nullptr || !dagu_epss_sample_cpu_load(&sample) ||
        !sample.valid) {
        // First call only records the baseline; a concurrent sampler leaves valid == false.
        // Do not invent a zero-load window from a missing sample.
        gDvfs.loadSkips++;
        return;
    }

    const UINT64 nowMs = DvfsNowMs();
    UINT32 caps[kDomainCount] = {0u, 0u, 0u};
    const BOOL thermalValid = DvfsReadThermalCaps(caps);
    const BOOL touchActive = DvfsTouchActive(nowMs);

    DaguCpuDvfsInput in{};
    for (UINT32 d = 0u; d < kDomainCount; d++) {
        in.maxBusyPct[d] = sample.max_busy_pct[d];
        in.thermalCapMhz[d] = caps[d];
    }
    in.thermalValid = thermalValid;
    in.touchActive = touchActive;

    DaguCpuDvfsDecision dec{};
    if (!dagu_cpu_dvfs_step(&gDvfs.core, &in, &dec)) {
        return;
    }

    gDvfs.lastThermalValid = thermalValid;
    for (UINT32 d = 0u; d < kDomainCount; d++) {
        const DaguCpuDvfsDomainDecision *dom = &dec.domain[d];
        gDvfs.lastRequestMhz[d] = dom->targetMhz;
        gDvfs.lastEffectiveCapMhz[d] = dom->effectiveCapMhz;
        gDvfs.lastBusyPct[d] = dom->busyPct;

        if (!dom->shouldWrite) {
            continue;
        }

        UINT32 applied = 0u;
        const BOOL ok = (dagu_epss_set_domain_mhz != nullptr) &&
                        dagu_epss_set_domain_mhz(d, dom->targetMhz, &applied);
        if (!ok) {
            gDvfs.writeErrors++;
            if (!gDvfs.writeErrorLogged[d]) {
                gDvfs.writeErrorLogged[d] = true;
                LOG_ERROR(TAG_CPU, CPU_FREQ,
                          "DVFS cluster %u: write %u MHz failed; resync from REG_DOMAIN_STATE\n",
                          (UINT32)d, (UINT32)dom->targetMhz);
            }
            // Keep the state machine aligned with what the hardware still runs.
            const UINT32 actual = DvfsReadActualMhz(d);
            if (actual != 0u) {
                (VOID)dagu_cpu_dvfs_sync_actual(&gDvfs.core, d, actual);
            }
            continue;
        }

        gDvfs.writeErrorLogged[d] = false;
        if (applied != 0u && applied != dom->targetMhz) {
            // The LUT selected its nearest row below the request; track the real frequency.
            (VOID)dagu_cpu_dvfs_sync_actual(&gDvfs.core, d, applied);
        }
    }
}

// ---------------------------------------------------------------------------------------------
// Worker thread lifecycle: at most one worker; exits when disabled and is recreated on enable.

static VOID DvfsWorker(VOID *arg, wait_result_t waitResult)
{
    (VOID)arg;
    (VOID)waitResult;

    UINT32 tick = 0u;
    for (;;) {
        if (__atomic_load_n(&gDvfs.enabled, __ATOMIC_ACQUIRE) == 0u) {
            __atomic_store_n(&gDvfs.workerRunning, 0u, __ATOMIC_RELEASE);
            // Re-check after releasing the token: an enable that raced with this exit either
            // sees workerRunning == 1 (and relies on the re-check below) or claims the token via
            // DvfsEnsureWorker and starts a fresh worker (this one must then exit).
            if (__atomic_load_n(&gDvfs.enabled, __ATOMIC_ACQUIRE) == 0u) {
                return;
            }
            UINT32 expected = 0u;
            if (!__atomic_compare_exchange_n(&gDvfs.workerRunning, &expected, 1u, false,
                                             __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                return;
            }
            tick = 0u;
            continue;
        }

        DvfsTick(tick);
        tick++;
        IOSleep(DAGU_CPU_DVFS_TICK_MS);
    }
}

static VOID DvfsEnsureWorker(VOID)
{
    if (__atomic_load_n(&gDvfs.workerRunning, __ATOMIC_ACQUIRE) != 0u) {
        return;
    }
    if (__atomic_exchange_n(&gDvfs.workerStarting, 1u, __ATOMIC_ACQ_REL) != 0u) {
        return;
    }

    if (__atomic_load_n(&gDvfs.workerRunning, __ATOMIC_ACQUIRE) == 0u) {
        UINT32 expected = 0u;
        if (__atomic_compare_exchange_n(&gDvfs.workerRunning, &expected, 1u, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            thread_t worker = THREAD_NULL;
            const kern_return_t created =
                kernel_thread_start(DvfsWorker, nullptr, &worker);
            if (created == KERN_SUCCESS) {
                thread_deallocate(worker);
                gDvfs.threadStarts++;
                LOG_INFO(TAG_CPU, CPU_FREQ, "DVFS: 50 ms governor thread started\n");
            } else {
                __atomic_store_n(&gDvfs.workerRunning, 0u, __ATOMIC_RELEASE);
                LOG_ERROR(TAG_CPU, CPU_FREQ, "DVFS: kernel_thread_start failed rc=%d\n",
                          (INT32)created);
            }
        }
    }

    __atomic_store_n(&gDvfs.workerStarting, 0u, __ATOMIC_RELEASE);
}

}  // namespace

// ---------------------------------------------------------------------------------------------
// Public exports.

extern "C" VOID dagu_cpu_dvfs_init(VOID)
{
    if (__atomic_exchange_n(&gDvfs.initClaim, 1u, __ATOMIC_ACQ_REL) != 0u) {
        return;
    }

    // Open TAG_CPU::CPU_FREQ I/W/E without disturbing a sibling TAG_CPU sub-module, then let
    // dagu-log-cpu-{v,d,i,w,e} override per level. Same contract as DaguEpss.cpp.
    {
        constexpr UINT64 kOwn = DEBUGUTIL_SUB_BIT(CPU_FREQ);
        constexpr UINT32 kLevels = MASK_I | MASK_W | MASK_E;
        for (UINT32 lvl = LVL_V; lvl < LVL_COUNT; lvl++) {
            if ((kLevels & (1u << lvl)) == 0u) {
                continue;
            }
            const LevelIdx level = static_cast<LevelIdx>(lvl);
            DebugUtil::SetMask(TAG_CPU, level, DebugUtil::GetMask(TAG_CPU, level) | kOwn);
        }
        DebugUtil::ApplyBootArgs(TAG_CPU, MASK_ALL);
    }

    UINT32 initial[kDomainCount];
    for (UINT32 d = 0u; d < kDomainCount; d++) {
        initial[d] = DvfsReadCurrentMhz(d);
    }
    (VOID)dagu_cpu_dvfs_state_init(&gDvfs.core, initial);
    for (UINT32 d = 0u; d < kDomainCount; d++) {
        gDvfs.lastRequestMhz[d] = gDvfs.core.curMhz[d];
        gDvfs.lastEffectiveCapMhz[d] = daguCpuDvfsConservativeMaxMhz(d);
        gDvfs.lastBusyPct[d] = 0u;
    }
    gDvfs.lastThermalValid = false;

    const UINT32 mode = DvfsEpssBootMode();
    const BOOL ready = DvfsEpssReady();
    if (mode == DAGU_CPU_DVFS_DYNAMIC_MODE) {
        __atomic_store_n(&gDvfs.enabled, 1u, __ATOMIC_RELEASE);
        DvfsEnsureWorker();
    }

    LOG_INFO(TAG_CPU, CPU_FREQ,
             "CPU DVFS governor init: mode=%u epssReady=%u enabled=%u cur=%u/%u/%u MHz\n",
             (UINT32)mode, (UINT32)ready,
             (UINT32)__atomic_load_n(&gDvfs.enabled, __ATOMIC_ACQUIRE),
             (UINT32)gDvfs.core.curMhz[0], (UINT32)gDvfs.core.curMhz[1],
             (UINT32)gDvfs.core.curMhz[2]);
}

extern "C" VOID dagu_cpu_dvfs_set_enabled(BOOL enabled)
{
    if (__atomic_load_n(&gDvfs.initClaim, __ATOMIC_ACQUIRE) == 0u) {
        dagu_cpu_dvfs_init();
    }

    if (enabled) {
        if (!DvfsEpssReady()) {
            LOG_WARN(TAG_CPU, CPU_FREQ, "DVFS: enable requested but EPSS is not ready\n");
            return;
        }
        const BOOL wasEnabled = __atomic_load_n(&gDvfs.enabled, __ATOMIC_ACQUIRE) != 0u;
        if (!wasEnabled) {
            // Re-seed from the hardware: `cpu.freq` may have moved the clusters while the
            // governor was off, and a stale curMhz would make the first step wrong.
            for (UINT32 d = 0u; d < kDomainCount; d++) {
                (VOID)dagu_cpu_dvfs_sync_actual(&gDvfs.core, d, DvfsReadCurrentMhz(d));
                gDvfs.lastRequestMhz[d] = gDvfs.core.curMhz[d];
            }
            gDvfs.core.touchActive = false;
        }
        __atomic_store_n(&gDvfs.enabled, 1u, __ATOMIC_RELEASE);
        DvfsEnsureWorker();
        if (!wasEnabled) {
            LOG_INFO(TAG_CPU, CPU_FREQ,
                     "DVFS: enabled (50 ms governor, cur=%u/%u/%u MHz)\n",
                     (UINT32)gDvfs.core.curMhz[0], (UINT32)gDvfs.core.curMhz[1],
                     (UINT32)gDvfs.core.curMhz[2]);
        }
        return;
    }

    if (__atomic_exchange_n(&gDvfs.enabled, 0u, __ATOMIC_ACQ_REL) != 0u) {
        LOG_INFO(TAG_CPU, CPU_FREQ, "DVFS: disabled (worker stopping)\n");
    }
}

extern "C" BOOL dagu_cpu_dvfs_is_enabled(VOID)
{
    return __atomic_load_n(&gDvfs.enabled, __ATOMIC_ACQUIRE) != 0u;
}

// Status text for `cpu.freq` / `perf.status`. Lock-free snapshot: the worker is the only writer of
// the policy fields and counters are read atomically, so a racing update may make one line show
// two adjacent ticks (acceptable for diagnostics) but can never fault or block.
extern "C" VOID dagu_cpu_dvfs_format_status(CHAR8 *buf, UINTN cap)
{
    if (buf == nullptr || cap == 0u) {
        return;
    }
    buf[0] = '\0';

    UINTN at = 0u;
    CHAR8 line[320];

    const UINT32 enabled = __atomic_load_n(&gDvfs.enabled, __ATOMIC_ACQUIRE);
    const UINT64 ticks = __atomic_load_n(&gDvfs.core.ticks, __ATOMIC_RELAXED);
    const UINT64 writes = __atomic_load_n(&gDvfs.core.writes, __ATOMIC_RELAXED);
    const UINT64 touchHits = __atomic_load_n(&gDvfs.core.touchBoostHits, __ATOMIC_RELAXED);
    const UINT64 errors = __atomic_load_n(&gDvfs.writeErrors, __ATOMIC_RELAXED);
    const UINT64 skips = __atomic_load_n(&gDvfs.loadSkips, __ATOMIC_RELAXED);

    INT32 n = snprintf(line, sizeof(line),
                       "DVFS enabled=%u ticks=%llu writes=%llu touchBoostHits=%llu "
                       "errors=%llu loadSkips=%llu thermal=%s\r\n",
                       (UINT32)enabled, (unsigned long long)ticks, (unsigned long long)writes,
                       (unsigned long long)touchHits, (unsigned long long)errors,
                       (unsigned long long)skips,
                       gDvfs.lastThermalValid ? "valid" : "fallback");
    if (n > 0) {
        for (UINTN i = 0u; line[i] != '\0' && at + 1u < cap; i++) {
            buf[at++] = line[i];
        }
    }

    n = snprintf(line, sizeof(line), "DVFS caps=%u/%u/%u MHz (effective; fallback=conservative)\r\n",
                 (UINT32)gDvfs.lastEffectiveCapMhz[0], (UINT32)gDvfs.lastEffectiveCapMhz[1],
                 (UINT32)gDvfs.lastEffectiveCapMhz[2]);
    if (n > 0) {
        for (UINTN i = 0u; line[i] != '\0' && at + 1u < cap; i++) {
            buf[at++] = line[i];
        }
    }

    UINT32 hw[kDomainCount] = {0u, 0u, 0u};
    if (DvfsEpssReady()) {
        for (UINT32 d = 0u; d < kDomainCount; d++) {
            hw[d] = DvfsReadActualMhz(d);
        }
    }
    n = snprintf(line, sizeof(line),
                 "DVFS L req=%u hw=%u cap=%u busy=%u | G req=%u hw=%u cap=%u busy=%u | "
                 "P req=%u hw=%u cap=%u busy=%u\r\n",
                 (UINT32)gDvfs.lastRequestMhz[0], (UINT32)hw[0],
                 (UINT32)gDvfs.lastEffectiveCapMhz[0], (UINT32)gDvfs.lastBusyPct[0],
                 (UINT32)gDvfs.lastRequestMhz[1], (UINT32)hw[1],
                 (UINT32)gDvfs.lastEffectiveCapMhz[1], (UINT32)gDvfs.lastBusyPct[1],
                 (UINT32)gDvfs.lastRequestMhz[2], (UINT32)hw[2],
                 (UINT32)gDvfs.lastEffectiveCapMhz[2], (UINT32)gDvfs.lastBusyPct[2]);
    if (n > 0) {
        for (UINTN i = 0u; line[i] != '\0' && at + 1u < cap; i++) {
            buf[at++] = line[i];
        }
    }
    buf[at] = '\0';
}

// SPDX-License-Identifier: BSD-2-Clause-Patent
// Unified whole-machine thermal-control shell for dagu (Xiaomi Pad 6 Pro, SM8250-AC).
//
// The decision half -- the weighted skin formula, the Gold/Prime/GPU hysteresis ladders and
// the TSENS hard-ceiling double insurance -- is DaguThermalCore.h and is covered by
// tests/thermal_core_test.cpp without a kernel. This file is the thin kernel-side owner of
// the HWMonitor wiring:
//
//   * init: registers four "perf" value slots (only four!) and opens DETAIL on both the
//     "sensor" group (the seven sensor/power inputs) and the "perf" group (the caps the governor
//     reads), OR-ing so an existing mask is never clobbered.
//   * poll_once: reads those seven slots through the lock-free HWMonitor path APIs, runs
//     dagu_thermal_step on a single-writer POD state machine, publishes the four "perf"
//     slots and caches the caps behind a seqlock for dagu_thermal_get_caps().
//   * get_caps: seqlock snapshot of the last caps; no lock, no string lookup.
//
// No timer or thread is created here: the governor calls poll_once every 2 s. No IOKit, no
// XNU header, no heap, no floating point. All globals are POD in .bss (zero static
// constructors, no __mod_init_func slot) and every log line goes through DebugUtil v2 under
// the existing TAG_CPU::CPU_FREQ tag.

#include "DaguThermal.h"

#include "debug/DebugUtil.h"

namespace {

// HWMonitor group/unit/path constants. The input paths and the 0.1 C -> mC battery factor are
// the contract verified against package/drivers/{Sensors,Power} (see DaguThermal.h).
constexpr const CHAR8 kGroupPerf[] = "perf";
constexpr const CHAR8 kGroupSensor[] = "sensor";
constexpr const CHAR8 kUnitMilliC[] = "mC";
constexpr const CHAR8 kUnitMhz[] = "MHz";

constexpr const CHAR8 kNodeVskin[] = DAGU_THERMAL_NODE_VSKIN;
constexpr const CHAR8 kNodeGold[] = DAGU_THERMAL_NODE_GOLD_CAP;
constexpr const CHAR8 kNodePrime[] = DAGU_THERMAL_NODE_PRIME_CAP;
constexpr const CHAR8 kNodeGpu[] = DAGU_THERMAL_NODE_GPU_CAP;

// The five weighted board-NTC channels (the FDT `thermal-sensors` truth) ...
constexpr const CHAR8 kAdcSkin[] = DAGU_THERMAL_NODE_ADC_CPU;   // cpu_therm, weight 109
constexpr const CHAR8 kAdcWifi[] = DAGU_THERMAL_NODE_ADC_WIFI;  // wifi_therm, weight 245
constexpr const CHAR8 kAdcQuiet[] = DAGU_THERMAL_NODE_ADC_QUIET;
constexpr const CHAR8 kAdcChg[] = DAGU_THERMAL_NODE_ADC_CHG;
constexpr const CHAR8 kBattTemp[] = DAGU_THERMAL_NODE_BATT_TEMP;

// ... and the two die zones, which drive the chip hard ceiling ONLY, never the weighted skin.
constexpr const CHAR8 kSensorCpu[] = DAGU_THERMAL_NODE_SENSOR_CPU;
constexpr const CHAR8 kSensorGpu[] = DAGU_THERMAL_NODE_SENSOR_GPU;

// power.battery.temp_deci_c is 0.1 C; the vskin formula works in mC.
constexpr INT64 kBattDeciToMc = 100;

// The four "perf" handles. All HW_MON_INVALID_HANDLE (0) until dagu_thermal_init().
// POD, .bss, no constructor -- part of the force-loaded archive's zero-constructor promise.
struct ThermalMon {
    HwMonHandle vskin;
    HwMonHandle gold;
    HwMonHandle prime;
    HwMonHandle gpu;
};

ThermalMon gMon;
DaguThermalState gState;  // single-writer hysteresis state; POD in .bss
DaguThermalCaps gCaps;    // seqlock-protected cache; POD in .bss
DaguThermalCaps gLastCaps;
volatile UINT32 gCapsSeq;  // even = stable, odd = being written
UINT32 gInitClaim;         // 0 = not claimed, 1 = registered (idempotence)
UINT32 gPollBusy;          // 0/1 atomic claim: one poller at a time
BOOL gHaveLast;
BOOL gLastFallback;

// Open this module's I/W/E bits for TAG_CPU::CPU_FREQ without disturbing the sibling
// epss/CPU_FREQ bits, then let dagu-log-cpu-{v,d,i,w,e} override per level (DebugUtil v2).
VOID enableLogMask(VOID)
{
    const UINT64 own = DEBUGUTIL_SUB_BIT(CPU_FREQ);
    const UINT32 levels = MASK_I | MASK_W | MASK_E;
    for (UINT32 lvl = LVL_V; lvl < LVL_COUNT; lvl++) {
        if ((levels & (1u << lvl)) == 0u) {
            continue;
        }
        const LevelIdx level = static_cast<LevelIdx>(lvl);
        DebugUtil::SetMask(TAG_CPU, level, DebugUtil::GetMask(TAG_CPU, level) | own);
    }
    DebugUtil::ApplyBootArgs(TAG_CPU, MASK_ALL);
}

HwMonHandle registerOne(const CHAR8 *path, HwMonKind kind, const CHAR8 *unit, UINT32 level)
{
    HwMonValueDesc desc{};
    desc.path = path;
    desc.group = kGroupPerf;
    desc.unit = unit;
    desc.kind = kind;
    desc.level = level;
    desc.perms = HW_MON_PERM_R;
    desc.multi_writer = 0u;
    desc.write_fn = nullptr;
    desc.ctx = nullptr;
    return hw_mon_register_value(&desc);
}

INT32 clampToInt32(INT64 value)
{
    if (value > (INT64)0x7FFFFFFF) {
        return (INT32)0x7FFFFFFF;
    }
    if (value < -(INT64)0x7FFFFFFF - 1) {
        return (INT32)(-(INT64)0x7FFFFFFF - 1);
    }
    return (INT32)value;
}

// Reads the seven HWMonitor inputs (no locks, path lookup only; value slots are SeqLock) and
// fills the pure-core input. A missing/stale slot simply leaves its bit clear.
VOID readInputs(DaguThermalInput *in)
{
    *in = DaguThermalInput{};
    INT64 value = 0;

    // The five weighted inputs are the board's NTC channels. A slot that is not ready only
    // clears its HAVE_ bit: the core renormalises by the ready weights and NEVER substitutes a
    // die zone, so an unready adc.skin / adc.wifi can make the skin cooler or fall back to the
    // conservative ceiling -- never hotter than the board really is.
    if (hw_mon_read_i64(kAdcSkin, &value)) {
        in->cpuMc = clampToInt32(value);
        in->haveMask |= DAGU_THERMAL_HAVE_CPU;
    }
    if (hw_mon_read_i64(kAdcWifi, &value)) {
        in->wlanMc = clampToInt32(value);
        in->haveMask |= DAGU_THERMAL_HAVE_WLAN;
    }
    if (hw_mon_read_i64(kAdcQuiet, &value)) {
        in->quietMc = clampToInt32(value);
        in->haveMask |= DAGU_THERMAL_HAVE_QUIET;
    }
    if (hw_mon_read_i64(kAdcChg, &value)) {
        in->chgMc = clampToInt32(value);
        in->haveMask |= DAGU_THERMAL_HAVE_CHG;
    }
    if (hw_mon_read_i64(kBattTemp, &value)) {
        in->battMc = clampToInt32(value * kBattDeciToMc);
        in->haveMask |= DAGU_THERMAL_HAVE_BATT;
    }

    // The die zones only feed the hard ceiling (CPU 78/85/93 C, GPU 82/88/93 C); they are not
    // weighted inputs. Mixing them into the skin was the Wave 2-r2 bug: a cold 28 C pack read as
    // 39.36 C vskin because the 65.9 C cpu / 56.2 C wlan die temps carried weights 109 + 245.
    if (hw_mon_read_i64(kSensorCpu, &value)) {
        in->tsensCpuMc = clampToInt32(value);
        in->haveTsensCpu = true;
    }
    if (hw_mon_read_i64(kSensorGpu, &value)) {
        in->tsensGpuMc = clampToInt32(value);
        in->haveTsensGpu = true;
    }
}

VOID publishNode(HwMonHandle handle, const DaguThermalCaps *caps)
{
    if (handle == HW_MON_INVALID_HANDLE) {
        return;
    }
    if (handle == gMon.vskin) {
        (VOID)hw_mon_publish_i64(handle, (INT64)caps->vskinMc);
    } else if (handle == gMon.gold) {
        (VOID)hw_mon_publish_u64(handle, (UINT64)caps->goldCapMhz);
    } else if (handle == gMon.prime) {
        (VOID)hw_mon_publish_u64(handle, (UINT64)caps->primeCapMhz);
    } else if (handle == gMon.gpu) {
        (VOID)hw_mon_publish_u64(handle, (UINT64)caps->gpuCapMhz);
    }
}

VOID publishNodes(const DaguThermalCaps *caps)
{
    publishNode(gMon.vskin, caps);
    publishNode(gMon.gold, caps);
    publishNode(gMon.prime, caps);
    publishNode(gMon.gpu, caps);
}

// Seqlock write: odd seq marks a torn write, the entire struct is copied between release
// fences, then the even sequence publishes it to readers.
VOID publishCached(const DaguThermalCaps *caps)
{
    const UINT32 seq = __atomic_load_n(&gCapsSeq, __ATOMIC_RELAXED);
    __atomic_store_n(&gCapsSeq, seq + 1u, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    gCaps = *caps;
    __atomic_thread_fence(__ATOMIC_RELEASE);
    __atomic_store_n(&gCapsSeq, seq + 2u, __ATOMIC_RELEASE);
}

BOOL policyChanged(const DaguThermalCaps *a, const DaguThermalCaps *b)
{
    return (a->goldCapMhz != b->goldCapMhz) || (a->primeCapMhz != b->primeCapMhz) ||
           (a->gpuCapMhz != b->gpuCapMhz) || (a->goldLevel != b->goldLevel) ||
           (a->primeLevel != b->primeLevel) || (a->gpuLevel != b->gpuLevel) ||
           (a->tsensFallback != b->tsensFallback) || (a->tsensClamped != b->tsensClamped);
}

VOID logPolicy(const DaguThermalCaps *caps)
{
    LOG_DEBUG(TAG_CPU, CPU_FREQ,
              "thermal: vskin=%d gold=%u L%u prime=%u L%u gpu=%u L%u fallback=%u clamp=%u\n",
              (int)caps->vskinMc, (unsigned)caps->goldCapMhz, (unsigned)caps->goldLevel,
              (unsigned)caps->primeCapMhz, (unsigned)caps->primeLevel,
              (unsigned)caps->gpuCapMhz, (unsigned)caps->gpuLevel,
              (unsigned)(caps->tsensFallback ? 1u : 0u),
              (unsigned)(caps->tsensClamped ? 1u : 0u));
}

} // namespace

extern "C" VOID dagu_thermal_init(VOID)
{
    if (__atomic_exchange_n(&gInitClaim, 1u, __ATOMIC_ACQ_REL) != 0u) {
        return;  // already claimed: registration happens exactly once
    }

    enableLogMask();
    dagu_thermal_state_init(&gState, (DAGU_THERMAL_STRICT_STOCK != 0) ? true : false);

    // Six of the seven inputs live in DETAIL slots of the "sensor" group. That group defaults
    // to BASIC, and a masked-off slot's publish is a silent no-op, so thermal -- their
    // consumer -- must open DETAIL (OR, never clobbering an existing mask).
    const UINT32 sensorMask = hw_mon_get_mask(kGroupSensor);
    (VOID)hw_mon_set_mask(kGroupSensor, sensorMask | HW_MON_LVL_DETAIL);
    // The "perf" cap slots are DETAIL too, and the 50 ms governor reads them through
    // HWMonitor; without DETAIL on "perf" every cap publish is silently dropped.
    const UINT32 perfMask = hw_mon_get_mask(kGroupPerf);
    (VOID)hw_mon_set_mask(kGroupPerf, perfMask | HW_MON_LVL_DETAIL);

    gMon.vskin = registerOne(kNodeVskin, HW_MON_I64, kUnitMilliC, HW_MON_LVL_BASIC);
    gMon.gold = registerOne(kNodeGold, HW_MON_U64, kUnitMhz, HW_MON_LVL_DETAIL);
    gMon.prime = registerOne(kNodePrime, HW_MON_U64, kUnitMhz, HW_MON_LVL_DETAIL);
    gMon.gpu = registerOne(kNodeGpu, HW_MON_U64, kUnitMhz, HW_MON_LVL_DETAIL);

    UINT32 ready = 0u;
    if (gMon.vskin != HW_MON_INVALID_HANDLE) {
        ready++;
    }
    if (gMon.gold != HW_MON_INVALID_HANDLE) {
        ready++;
    }
    if (gMon.prime != HW_MON_INVALID_HANDLE) {
        ready++;
    }
    if (gMon.gpu != HW_MON_INVALID_HANDLE) {
        ready++;
    }
    if (ready != 4u) {
        LOG_WARN(TAG_CPU, CPU_FREQ,
                 "thermal: %u/4 perf slots registered (registry full?); caps still available via API\n",
                 (unsigned)ready);
    } else {
        LOG_INFO(TAG_CPU, CPU_FREQ,
                 "thermal: 4 perf slots ready (vskin BASIC mC I64, caps DETAIL MHz U64); "
                 "sensor+perf DETAIL opened\n");
    }
}

extern "C" BOOL dagu_thermal_poll_once(DaguThermalCaps *out)
{
    if (out != nullptr) {
        dagu_thermal_caps_clear(out);
    }

    if (__atomic_load_n(&gInitClaim, __ATOMIC_ACQUIRE) == 0u) {
        dagu_thermal_init();
    }
    if (__atomic_exchange_n(&gPollBusy, 1u, __ATOMIC_ACQ_REL) != 0u) {
        return false;  // another poll owns the state machine
    }

    DaguThermalInput in;
    readInputs(&in);
    DaguThermalCaps caps;
    const BOOL ok = dagu_thermal_step(&gState, &in, &caps);
    if (ok) {
        publishNodes(&caps);
        publishCached(&caps);

        if (gHaveLast) {
            if (policyChanged(&gLastCaps, &caps)) {
                logPolicy(&caps);
            }
        } else {
            logPolicy(&caps);
        }
        if (caps.tsensFallback && !gLastFallback) {
            LOG_WARN(TAG_CPU, CPU_FREQ,
                     "thermal: sensor input insufficient (weight<%u); conservative caps gold=%u prime=%u gpu=%u\n",
                     (unsigned)DAGU_THERMAL_WEIGHT_MIN, (unsigned)caps.goldCapMhz,
                     (unsigned)caps.primeCapMhz, (unsigned)caps.gpuCapMhz);
        } else if (!caps.tsensFallback && gLastFallback) {
            LOG_INFO(TAG_CPU, CPU_FREQ,
                     "thermal: sensor input recovered; vskin=%d gold=%u prime=%u gpu=%u\n",
                     (int)caps.vskinMc, (unsigned)caps.goldCapMhz, (unsigned)caps.primeCapMhz,
                     (unsigned)caps.gpuCapMhz);
        }
        gLastFallback = caps.tsensFallback;
        gLastCaps = caps;
        gHaveLast = true;
        if (out != nullptr) {
            *out = caps;
        }
    }

    __atomic_store_n(&gPollBusy, 0u, __ATOMIC_RELEASE);
    return ok;
}

extern "C" BOOL dagu_thermal_get_caps(DaguThermalCaps *out)
{
    if (out == nullptr) {
        return false;
    }
    dagu_thermal_caps_clear(out);
    for (UINT32 tries = 0u; tries < 1000u; tries++) {
        const UINT32 seq = __atomic_load_n(&gCapsSeq, __ATOMIC_ACQUIRE);
        if ((seq & 1u) != 0u) {
            continue;  // writer mid-update: retry without touching gCaps
        }
        const DaguThermalCaps snapshot = gCaps;
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (__atomic_load_n(&gCapsSeq, __ATOMIC_RELAXED) == seq) {
            *out = snapshot;
            return snapshot.valid;
        }
    }
    return false;
}

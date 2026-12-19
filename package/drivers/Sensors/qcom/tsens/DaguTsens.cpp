// SPDX-License-Identifier: BSD-2-Clause-Patent
// SoC thermals of dagu (Xiaomi Pad 6, SM8250-AC): the read-only TSENS0/TSENS1 collector.
//
// What it does, once per poll: gate on TRDY, read every declared channel three times, collapse
// the three words with DaguTsensCore.h's rules, fold the channels into the CPU/GPU/DDR/WLAN
// zones, republish the DETAIL HWMonitor slots (four zone maxima, CPU0..7 per-core and video) and
// hand the SoC maximum to the hub's temp `hw` slot.
//
// What it must never do (design 1.2, S0-C frozen): write `SROT + 0x04`, write any TM register,
// or issue the SCM reinit `0x02001E05`. ABL enabled both blocks; this module is a witness that
// reports what the silicon says, because a "repair" from XNU is how a TSENS bring-up hangs the
// AP. The only register operations in this file are loads, and the only load outside the
// sampling loop is the one-time `SROT + 0x04` enable check at bring-up.
//
// A round with no plausible channel publishes nothing at all: writing a zero (or a stale
// penalty) into the hub would tell a thermal policy the SoC is at 0 C exactly when the sensor
// bus has stopped answering.
//
// D-019 gates this file is written against:
//   - "types.h" only for the width types; DebugUtil v2 only for logging (never a bare console
//     write), so the SENSOR_TEMP sub-tag is what `dagu-log-sensor-*` filters on;
//   - no IOKit include: mapping is core/Common/mmio's job, and the collector itself has no
//     class, no thread and no timer;
//   - no non-trivial static constructors: gInstance/gSummary and the handles are POD in __BSS,
//     so this object adds nothing to __mod_init_func;
//   - warning-clean under -Wall -Wextra -Werror -fno-exceptions -fno-rtti.
//
// Concurrency: one poll thread is the writer of gSummary (the probe's sensor thread); a console
// reader goes through dagu_tsens_get_summary()'s seqlock, so a status dump never blocks a poll
// and never sees a half-updated summary.

#include "DaguTsens.h"
#include "DaguTsensCore.h"
#include "types.h"
#include "debug/DebugUtil.h"
#include "mmio/DaguMmio.h"
#include "hwmonitor/HWMonitor.h"
#include "../../hub/DaguSensorHub.h"
#include "../../hub/DaguSensorTypes.h"

namespace {

/* ---- bring-up state ------------------------------------------------------ */

constexpr UINT32 kStateCold = 0u;     /* nothing mapped yet (or a map failed and will retry) */
constexpr UINT32 kStateBusy = 1u;     /* one thread owns the bring-up */
constexpr UINT32 kStateReady = 2u;    /* mapped, at least one instance enabled */
constexpr UINT32 kStateUnusable = 3u; /* mapped, but SROT says both instances are off */

constexpr UINT32 kInstanceCount = 2u;

/* How many consecutive blind rounds (no TRDY, or no plausible channel) before the bench is
 * told. At the 1 Hz poll cadence that is a minute -- long enough that a transient FIFO stall
 * is not reported, short enough that a silently dead sensor is. */
constexpr UINT32 kBlindWarnRounds = 60u;
constexpr UINT32 kBlindRewarnRounds = 600u;

/* HWMonitor node paths. All are DETAIL, so a default `hwmon.read` stays exactly as quiet
 * as before this collector existed; `hwmon.mask sensor 3` opens them. */
const CHAR8 kGroupSensor[] = "sensor";
const CHAR8 kUnitMilliC[] = "mC";
const CHAR8 kNodeCpu[] = "sensor.tsens.cpu";
const CHAR8 kNodeGpu[] = "sensor.tsens.gpu";
const CHAR8 kNodeDdr[] = "sensor.tsens.ddr";
const CHAR8 kNodeWlan[] = "sensor.tsens.wlan";
const CHAR8 kNodeVideo[] = "sensor.tsens.video";

/* CPU0..7 per logical core. The mapping from the TSENS0 channels is in
 * DaguTsensCore.h (dagu_tsens_cpu_core_of_sid), grounded in the FDT step-zone cooling maps. */
constexpr UINT32 kCpuCoreCount = DAGU_TSENS_CPU_CORE_COUNT;
const CHAR8 *const kNodeCpuCore[kCpuCoreCount] = {
    "sensor.tsens.cpu0", "sensor.tsens.cpu1", "sensor.tsens.cpu2", "sensor.tsens.cpu3",
    "sensor.tsens.cpu4", "sensor.tsens.cpu5", "sensor.tsens.cpu6", "sensor.tsens.cpu7",
};

/* One instance's two windows. `srot` is mapped so the enable-bit read has a home and so the
 * "read it once, never write it" rule is visible in the structure; it is not touched again. */
struct TsensInstance {
    UINT64 srotBase;
    UINT64 tmBase;
    UINT32 channels;
    DaguMmioWindow srot;
    DaguMmioWindow tm;
    BOOL mapped;
    BOOL enabled;
    UINT32 blindRounds;
    UINT32 invalidChannels;
};

const struct TsensGeometry {
    UINT64 srotBase;
    UINT64 tmBase;
    UINT32 channels;
} kGeometry[kInstanceCount] = {
    { DAGU_TSENS0_SROT_BASE, DAGU_TSENS0_TM_BASE, DAGU_TSENS0_CHANNELS },
    { DAGU_TSENS1_SROT_BASE, DAGU_TSENS1_TM_BASE, DAGU_TSENS1_CHANNELS },
};

TsensInstance gInstance[kInstanceCount];

volatile UINT32 gState = kStateCold;

/* The last summary plus its seqlock (odd = being written). Only the poll thread stores here. */
DaguTsensSummary gSummary;
volatile UINT32 gSummarySeq = 0u;

HwMonHandle gCpuNode = HW_MON_INVALID_HANDLE;
HwMonHandle gGpuNode = HW_MON_INVALID_HANDLE;
HwMonHandle gDdrNode = HW_MON_INVALID_HANDLE;
HwMonHandle gWlanNode = HW_MON_INVALID_HANDLE;
HwMonHandle gCpuCoreNode[kCpuCoreCount];
HwMonHandle gVideoNode = HW_MON_INVALID_HANDLE;

/* Bench counters, not policy: they only decide when a WARN is worth a line. */
UINT32 gHubRejects = 0u;
BOOL gFirstValidLogged = FALSE;

/* ---- logging and registration helpers ------------------------------------ */

/* Opens the SENSOR_TEMP sub-tag at INFO/WARN/ERROR (the hub does the same for SENSOR_HUB).
 * DebugUtil::ApplyBootArgs() then lets `dagu-log-sensor-*` override it, and OR-ing the bit
 * keeps the other SENSOR_* sub-tags the hub enabled untouched. */
VOID enableLogMask(VOID)
{
    const UINT64 tempBit = DEBUGUTIL_SUB_BIT(SENSOR_TEMP);
    DebugUtil::SetMask(TAG_SENSOR, LVL_I, DebugUtil::GetMask(TAG_SENSOR, LVL_I) | tempBit);
    DebugUtil::SetMask(TAG_SENSOR, LVL_W, DebugUtil::GetMask(TAG_SENSOR, LVL_W) | tempBit);
    DebugUtil::SetMask(TAG_SENSOR, LVL_E, DebugUtil::GetMask(TAG_SENSOR, LVL_E) | tempBit);
    DebugUtil::ApplyBootArgs(TAG_SENSOR, MASK_ALL);
}

BOOL mapWindow(DaguMmioWindow *win, UINT64 phys, const CHAR8 *name)
{
    if (daguMmioMapOnce(win, phys, DAGU_TSENS_WINDOW_BYTES, DAGU_MMIO_CACHE_INHIBIT) == FALSE) {
        LOG_ERROR(TAG_SENSOR, SENSOR_TEMP, "%s window 0x%llx not mapped\n", name,
                  (unsigned long long)phys);
        return false;
    }
    return true;
}

/* Registers one DETAIL I64 slot. A failure (registry full, path too long) is reported once by
 * the caller and never takes the collector down: monitoring is not a dependency of sampling. */
HwMonHandle registerNode(const CHAR8 *path)
{
    HwMonValueDesc desc{};
    desc.path = path;
    desc.group = kGroupSensor;
    desc.unit = kUnitMilliC;
    desc.kind = HW_MON_I64;
    desc.level = HW_MON_LVL_DETAIL;
    desc.perms = HW_MON_PERM_R;
    return hw_mon_register_value(&desc);
}

/* Publishes one zone when this round produced it. An invalid handle is a no-op and a masked-off
 * slot is a no-op inside the registry, so no guard beyond "do we have a value" is needed. */
VOID publishNode(HwMonHandle handle, BOOL has, INT32 milliC)
{
    if ((has == FALSE) || (handle == HW_MON_INVALID_HANDLE)) {
        return;
    }
    (VOID)hw_mon_publish_i64(handle, (INT64)milliC);
}

/* ---- summary seqlock ----------------------------------------------------- */

/* Written only by the poll thread. The store to 1 is the "torn, do not read" marker; the
 * release store of 0 publishes the finished struct. */
VOID summaryWriteBegin(VOID)
{
    __atomic_store_n(&gSummarySeq, 1u, __ATOMIC_RELAXED);
}

VOID summaryWriteEnd(VOID)
{
    __atomic_store_n(&gSummarySeq, 0u, __ATOMIC_RELEASE);
}

/* ---- bring-up ------------------------------------------------------------ */

/* Maps all four windows and reads the two enable bits. Returns FALSE only when a window could
 * not be mapped (a retryable condition: the page may not be describable yet); an instance whose
 * SROT enable bit is clear is a hardware state, not an error, and is reported per instance. */
BOOL bringUp(VOID)
{
    enableLogMask();

    for (UINT32 index = 0u; index < kInstanceCount; ++index) {
        TsensInstance *inst = &gInstance[index];
        inst->srotBase = kGeometry[index].srotBase;
        inst->tmBase = kGeometry[index].tmBase;
        inst->channels = kGeometry[index].channels;
        inst->mapped = FALSE;
        inst->enabled = FALSE;

        if (mapWindow(&inst->srot, inst->srotBase, "SROT") == FALSE) {
            return false;
        }
        if (mapWindow(&inst->tm, inst->tmBase, "TM") == FALSE) {
            return false;
        }
        inst->mapped = TRUE;

        /* The one and only non-sampling load: is the block enabled at all? A clear bit means
         * another stage never brought it up, and the red line says this module does not. */
        const UINT32 srot = daguMmioRd32(&inst->srot, DAGU_TSENS_SROT_EN);
        inst->enabled = dagu_tsens_srot_enabled(srot);
        if (inst->enabled == FALSE) {
            LOG_WARN(TAG_SENSOR, SENSOR_TEMP,
                     "tsens%u not enabled (SROT+0x04=0x%08x bit0 clear); read-only, left alone\n",
                     (unsigned)index, (unsigned)srot);
        }
    }

    gCpuNode = registerNode(kNodeCpu);
    gGpuNode = registerNode(kNodeGpu);
    gDdrNode = registerNode(kNodeDdr);
    gWlanNode = registerNode(kNodeWlan);
    gVideoNode = registerNode(kNodeVideo);
    for (UINT32 core = 0u; core < kCpuCoreCount; ++core) {
        gCpuCoreNode[core] = registerNode(kNodeCpuCore[core]);
    }
    BOOL slotsOk = (gCpuNode != HW_MON_INVALID_HANDLE) && (gGpuNode != HW_MON_INVALID_HANDLE) &&
                   (gDdrNode != HW_MON_INVALID_HANDLE) && (gWlanNode != HW_MON_INVALID_HANDLE) &&
                   (gVideoNode != HW_MON_INVALID_HANDLE);
    for (UINT32 core = 0u; core < kCpuCoreCount; ++core) {
        if (gCpuCoreNode[core] == HW_MON_INVALID_HANDLE) {
            slotsOk = FALSE;
        }
    }
    if (slotsOk == FALSE) {
        LOG_WARN(TAG_SENSOR, SENSOR_TEMP, "HWMonitor slots unavailable (registry full?)\n");
    }

    LOG_INFO(TAG_SENSOR, SENSOR_TEMP, "tsens0 %u ch %s, tsens1 %u ch %s\n",
             (unsigned)gInstance[0].channels, gInstance[0].enabled ? "on" : "off",
             (unsigned)gInstance[1].channels, gInstance[1].enabled ? "on" : "off");
    return true;
}

/* ---- one instance, one round -------------------------------------------- */

/* Reads one instance. *readyOut is TRDY; the return value is "at least one plausible channel
 * this round", which is what the blind-round WARN counts. A channel that fails its three reads
 * is left invalid and skipped by the summary -- never stored as 0. */
BOOL readInstance(TsensInstance *inst, BOOL *readyOut, INT32 *milliC, BOOL *valid)
{
    *readyOut = FALSE;

    const UINT32 trdy = daguMmioRd32(&inst->tm, DAGU_TSENS_TM_TRDY);
    if (dagu_tsens_trdy_ready(trdy) == FALSE) {
        return false;
    }
    *readyOut = TRUE;

    BOOL any = FALSE;
    for (UINT32 sid = 0u; sid < inst->channels; ++sid) {
        UINT32 raw[DAGU_TSENS_SAMPLE_READS] = { 0u, 0u, 0u };
        const UINT32 offset = DAGU_TSENS_TM_SAMPLE_BASE + (DAGU_TSENS_TM_SAMPLE_STRIDE * sid);
        for (UINT32 read = 0u; read < DAGU_TSENS_SAMPLE_READS; ++read) {
            raw[read] = daguMmioRd32(&inst->tm, offset);
        }

        INT32 value = 0;
        if (dagu_tsens_combine3(raw, &value) == FALSE) {
            ++inst->invalidChannels;
            continue;
        }
        milliC[sid] = value;
        valid[sid] = TRUE;
        any = TRUE;
    }
    return any;
}

/* ---- public API ---------------------------------------------------------- */

} // namespace

BOOL dagu_tsens_init(VOID)
{
    const UINT32 state = __atomic_load_n(&gState, __ATOMIC_ACQUIRE);
    if (state == kStateReady) {
        return true;
    }
    if (state == kStateUnusable) {
        return false;
    }

    UINT32 expected = kStateCold;
    if (__atomic_compare_exchange_n(&gState, &expected, kStateBusy, false, __ATOMIC_ACQ_REL,
                                    __ATOMIC_ACQUIRE) == FALSE) {
        /* Another thread owns the bring-up. Report "not ready" without touching the windows;
         * the next poll observes READY (or retries a failed map itself). */
        return false;
    }

    if (bringUp() == FALSE) {
        /* A window that could not be mapped yet is retryable by design (daguMmioMapOnce leaves
         * an UNMAPPED window UNMAPPED), so do not poison the rest of the boot with this. */
        __atomic_store_n(&gState, kStateCold, __ATOMIC_RELEASE);
        return false;
    }

    BOOL anyEnabled = FALSE;
    for (UINT32 index = 0u; index < kInstanceCount; ++index) {
        if (gInstance[index].enabled) {
            anyEnabled = TRUE;
        }
    }
    if (anyEnabled == FALSE) {
        LOG_WARN(TAG_SENSOR, SENSOR_TEMP,
                 "no TSENS instance is enabled; collector parked read-only\n");
        __atomic_store_n(&gState, kStateUnusable, __ATOMIC_RELEASE);
        return false;
    }

    __atomic_store_n(&gState, kStateReady, __ATOMIC_RELEASE);
    return true;
}

VOID dagu_tsens_poll(VOID)
{
    if (dagu_tsens_init() == FALSE) {
        return;
    }

    DaguTsensRound round{};
    for (UINT32 index = 0u; index < kInstanceCount; ++index) {
        TsensInstance *inst = &gInstance[index];
        if ((inst->mapped == FALSE) || (inst->enabled == FALSE)) {
            continue;
        }

        BOOL ready = FALSE;
        BOOL any = FALSE;
        if (index == 0u) {
            any = readInstance(inst, &ready, round.milliC0, round.valid0);
            round.ready0 = ready;
        } else {
            any = readInstance(inst, &ready, round.milliC1, round.valid1);
            round.ready1 = ready;
        }

        if (any) {
            inst->blindRounds = 0u;
        } else {
            ++inst->blindRounds;
            if ((inst->blindRounds == kBlindWarnRounds) ||
                ((inst->blindRounds >= kBlindRewarnRounds) &&
                 ((inst->blindRounds % kBlindRewarnRounds) == 0u))) {
                LOG_WARN(TAG_SENSOR, SENSOR_TEMP,
                         "tsens%u reported no plausible channel in %u rounds (TRDY=%u)\n",
                         (unsigned)index, (unsigned)inst->blindRounds,
                         (unsigned)(ready ? 1u : 0u));
            }
        }
    }

    summaryWriteBegin();
    dagu_tsens_summarize(&round, &gSummary);
    summaryWriteEnd();

    LOG_VERBOSE(TAG_SENSOR, SENSOR_TEMP,
                "t0=%u/%u t1=%u/%u cpu=%d gpu=%d ddr=%d wlan=%d soc=%d\n",
                (unsigned)gSummary.tsens0ValidCount, (unsigned)DAGU_TSENS0_CHANNELS,
                (unsigned)gSummary.tsens1ValidCount, (unsigned)DAGU_TSENS1_CHANNELS,
                (int)gSummary.cpuMaxMilliC, (int)gSummary.gpuMaxMilliC,
                (int)gSummary.ddrMilliC, (int)gSummary.wlanMilliC,
                (int)gSummary.socMaxMilliC);

    if (gSummary.valid == FALSE) {
        return;
    }

    publishNode(gCpuNode, gSummary.hasCpu, gSummary.cpuMaxMilliC);
    publishNode(gGpuNode, gSummary.hasGpu, gSummary.gpuMaxMilliC);
    publishNode(gDdrNode, gSummary.hasDdr, gSummary.ddrMilliC);
    publishNode(gWlanNode, gSummary.hasWlan, gSummary.wlanMilliC);
    publishNode(gVideoNode, gSummary.hasVideo, gSummary.videoMilliC);
    for (UINT32 core = 0u; core < kCpuCoreCount; ++core) {
        publishNode(gCpuCoreNode[core], gSummary.hasCpuCore[core], gSummary.cpuCoreMilliC[core]);
    }

    if (dagu_tsens_hub_in_range(gSummary.socMaxMilliC) == FALSE) {
        ++gHubRejects;
        if ((gHubRejects == 1u) ||
            ((gHubRejects >= kBlindRewarnRounds) && ((gHubRejects % kBlindRewarnRounds) == 0u))) {
            LOG_WARN(TAG_SENSOR, SENSOR_TEMP,
                     "soc %d mC outside the hub window, not published (%u times)\n",
                     (int)gSummary.socMaxMilliC, (unsigned)gHubRejects);
        }
        return;
    }
    gHubRejects = 0u;

    DaguTempSample sample{};
    sample.valid = true;
    sample.milliC = gSummary.socMaxMilliC;
    dagu_sensor_hub_update_temp_hw(&sample);

    if (gFirstValidLogged == FALSE) {
        gFirstValidLogged = TRUE;
        LOG_DEBUG(TAG_SENSOR, SENSOR_TEMP,
                  "first round: cpu=%d gpu=%d ddr=%d wlan=%d soc=%d mC\n",
                  (int)gSummary.cpuMaxMilliC, (int)gSummary.gpuMaxMilliC,
                  (int)gSummary.ddrMilliC, (int)gSummary.wlanMilliC,
                  (int)gSummary.socMaxMilliC);
    }
}

BOOL dagu_tsens_get_summary(DaguTsensSummary *out)
{
    if (out == nullptr) {
        return false;
    }

    for (UINT32 tries = 0u; tries < 8u; ++tries) {
        const UINT32 seq = __atomic_load_n(&gSummarySeq, __ATOMIC_ACQUIRE);
        if (seq != 0u) {
            daguMmioSpinHint();
            continue;
        }
        const DaguTsensSummary copy = gSummary;
        if (__atomic_load_n(&gSummarySeq, __ATOMIC_ACQUIRE) != seq) {
            daguMmioSpinHint();
            continue;
        }
        *out = copy;
        return copy.valid;
    }

    /* No stable copy: hand back a zeroed summary (round 0) rather than a torn one. */
    dagu_tsens_summary_reset(out);
    return false;
}

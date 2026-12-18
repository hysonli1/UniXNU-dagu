/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Sensors hub: the merged sensor state, the `sensor.*` console family and the HWMonitor
 * value slots.
 *
 * D-019 gates this file is written against:
 *   - "types.h" only: UINT8/UINT16/UINT32/INT32/UINTN/BOOL/CHAR8/VOID;
 *   - DebugUtil v2 only: LOG_*(TAG_SENSOR, SENSOR_HUB, ...), never a direct console write;
 *   - no non-trivial static constructors: the file-scope objects below are POD (or integer
 *     handles) and live in __BSS, so this object contributes nothing to __mod_init_func;
 *   - warning-clean under -Wall -Wextra -Werror -fno-exceptions -fno-rtti.
 *
 * The hub owns no hardware, no IOKit class and no thread, which is exactly why this file is
 * host-testable: -DDAGU_SENSORS_HOSTED swaps the kernel's snprintf declaration for <cstdio>,
 * and the same code then drives the state machine, the `sensor.status` text and the
 * HWMonitor nodes under a unit test. Nothing here may ever grow an IOKit include or an MMIO
 * access, and nothing here samples a battery: the fuel gauge / charger / IOPMPowerSource
 * stack lives in package/Power/battery and this file has no handle on it.
 *
 * Concurrency: publication is a seqlock over the gSeq counter. A writer claims it with an
 * even->odd compare-exchange -- which doubles as the writer turnstile, so exactly one
 * collector stores at a time and the parity readers rely on actually holds -- then stores
 * its sample and bumps the counter back to even. A reader copies gSnap and retries when
 * gSeq moved, so a console `sensor.status` never blocks the 10 ms hall poll.
 *
 * S1-A channels: ALS / compass / temperature / proximity / barometer each keep a `hw` slot
 * (physical collector), a `sim` slot (DaguSimEnv.h defaults + `sensor.*` console) and a
 * mode, and the hub resolves the effective value with dagu_sensor_select_source(). The sim
 * slots are seeded at init, so AUTO reports a plausible bench value on a build whose
 * physical collector does not exist yet, and the first hw sample takes over transparently.
 *
 * HWMonitor layout (registered once, published through the handles):
 *   sensor.hall.lid       U64 BASIC   0 open / 1 closed, first sample + every transition
 *   sensor.hall.tablet    U64 BASIC   0 off  / 1 tablet, first sample + every transition
 *   sensor.motion.orient  STR DETAIL  "p" | "ll" | "lr" | "ud" | "raw"
 *   sensor.motion.reports U64 DETAIL  the HID driver's report counter
 *   sensor.als.lux        U64 DETAIL  effective lux of the ALS channel
 *   sensor.mag.vec        STR DETAIL  "x,y,z" in nT of the compass channel
 *   sensor.temp.soc       I64 DETAIL  effective milli-degree C of the temp channel
 *   sensor.prox.near      U64 DETAIL  1 while the proximity channel reports `near`
 *   sensor.baro.pa        U64 DETAIL  effective pascal of the barometer channel
 *   sensor.accel.vec      STR DETAIL  "x,y,z" in milli-g of the live hw motion sample
 *   sensor.gyro.vec       STR DETAIL  "x,y,z" in milli-rad/s of the same sample (hasGyro only)
 *   sensor.als.rear_lux   U64 DETAIL  the SLPI rear (Rohm BU27030) ALS stream, whole lux
 * The group default is declared BASIC-only, so a default `hwmon.read` never carries the
 * 25 Hz motion counters or the per-sample channel values; an operator opens them with
 * `hwmon.mask sensor 3`.
 */
#include "DaguSensorHub.h"
#include "DaguSensorTypes.h"
#include "../simulated/DaguSimEnv.h"
/* Only the DaguAlsHidStatus POD and its one accessor -- the sink header is IOKit-free by design, so
 * the hub can include it for the status line without linking (or knowing about) the staged device. */
#include "../sink/DaguSensorHidSink.h"
/* S3-FastRPC Wave 1B: the status POD and the two accessor prototypes. The header is types.h-only
 * on purpose, so the hub can print the engine's summary without linking (or knowing about) the
 * engine itself -- see the weak definitions below. */
#include "../qcom/slpi/fastrpc/DaguSlpiFastRpc.h"
#include "types.h"
#include "debug/DebugUtil.h"
#include "hwmonitor/HWMonitor.h"

#if defined(DAGU_SENSORS_HOSTED)
#include <cstdio>
#else
/* No header the driver may include declares this entry point, so declare the one
 * function the status lines need (same convention as package/Common/hwmonitor/hud/DaguHud.cpp). */
extern "C" int snprintf(char *, UINTN, const char *, ...);
#endif

/* S3-1: the two asynchronous entry points live in qcom/slpi/DaguSlpiProbe.cpp. They are
 * declared weak *definitions* here -- not weak imports -- so a build that does not link
 * qcom/slpi (every hosted suite, and any board that drops the probe) still links with no
 * -Wl,-U bookkeeping, while a real DaguSlpiProbe.o always overrides them at link time. The
 * "probe not loaded" answer is still the null dagu_slpi_get_state weak import above, checked
 * before either is called. */
extern "C" __attribute__((weak)) INT32 dagu_slpi_probe_run_async(BOOL dryRun)
{
    (VOID)dryRun;
    return DaguSlpiNoKernel;
}

extern "C" __attribute__((weak)) BOOL dagu_slpi_probe_busy(VOID)
{
    return 0;
}

/* S3-1 Wave 2: the SEE round's starter, weak *definition* for the same reason as the pair
 * above -- a build without qcom/slpi keeps linking, and the null dagu_slpi_get_state weak import
 * is still what the command checks before calling it. */
extern "C" __attribute__((weak)) INT32 dagu_slpi_probe_see_async(VOID)
{
    return DaguSlpiNoKernel;
}

/* S3-FastRPC Wave 1B: the engine's starter and its status accessor, weak *definitions* for the
 * same reason as the SLPI pair above -- every hosted suite links DaguSensorHub.cpp without
 * qcom/slpi/fastrpc, and `sensor.slpi fastrpc` must answer "this build has no FastRPC engine"
 * instead of failing to link. A real DaguSlpiFastRpc.o overrides both at link time. */
extern "C" __attribute__((weak)) INT32 dagu_slpi_fastrpc_start(VOID)
{
    return DaguSlpiNoKernel;
}

extern "C" __attribute__((weak)) INT32 dagu_slpi_fastrpc_get_status(DaguSlpiFastRpcStatus *out)
{
    (VOID)out;
    return DaguSlpiNoKernel;
}

/* S3-2 Wave 1B: the SLPI live sensor stream's three entry points, weak *definitions* for the same
 * reason as the FastRPC pair above -- every hosted suite links DaguSensorHub.cpp without the live
 * engine, and `sensor.slpi live` must answer "not loaded" (-19) instead of failing to link. A real
 * qcom/slpi implementation of these extern "C" symbols overrides all three at link time, which is
 * also what makes `dagu_slpi_live_running()` a truthful status probe rather than a flag the hub
 * keeps for it. They are definitions, not weak imports, so no -Wl,-U bookkeeping is needed on
 * ld64 and a board that drops the engine still boots. */
extern "C" __attribute__((weak)) INT32 dagu_slpi_live_start(VOID)
{
    return DaguSlpiNoKernel;
}

extern "C" __attribute__((weak)) INT32 dagu_slpi_live_stop(VOID)
{
    return DaguSlpiNoKernel;
}

extern "C" __attribute__((weak)) BOOL dagu_slpi_live_running(VOID)
{
    return false;
}

/* The ambient-light host's status contract (sink/DaguSensorHidSink.h). Weak *definition*, exactly
 * like the SLPI pair above and for the same reason: every hosted suite and any build that does not
 * link sink/DaguSensorHidSink.cpp has to keep linking, and "no ALS host on this boot" is the honest
 * answer rather than a null pointer to test. A real sink object overrides it at link time, so this
 * body never runs in a boot that publishes the device. */
extern "C" __attribute__((weak)) BOOL dagu_sensor_als_get_status(DaguAlsHidStatus *out)
{
    (VOID)out;
    return 0;
}

namespace {

typedef VOID (*EmitFn)(VOID *ctx, const CHAR8 *str);

/* ---- HWMonitor node identity ---------------------------------------------- */

/* One group for this module: `sensor.*`. Its mask is declared in hub init, which is what
 * keeps the ten DETAIL nodes off until somebody asks for them. */
constexpr CHAR8 kGroup[] = "sensor";

constexpr CHAR8 kNodeHallLid[] = "sensor.hall.lid";
constexpr CHAR8 kNodeHallTablet[] = "sensor.hall.tablet";
constexpr CHAR8 kNodeMotionOrient[] = "sensor.motion.orient";
constexpr CHAR8 kNodeMotionReports[] = "sensor.motion.reports";
/* S1-A: the effective value of each arbitrated channel. All DETAIL, so a default
 * `hwmon.read` stays exactly as quiet as before this revision ("sensor" group defaults to
 * BASIC); `hwmon.mask sensor 3` opens them together with the motion pair. */
constexpr CHAR8 kNodeAlsLux[] = "sensor.als.lux";
constexpr CHAR8 kNodeMagVec[] = "sensor.mag.vec";
constexpr CHAR8 kNodeTempSoc[] = "sensor.temp.soc";
constexpr CHAR8 kNodeProxNear[] = "sensor.prox.near";
constexpr CHAR8 kNodeBaroPa[] = "sensor.baro.pa";
/* S3-3: the live hardware motion vector pair and the SLPI rear ALS. All three are DETAIL for the
 * same reason as the five above -- they are per-sample, and a default `hwmon.read` must not carry
 * a 25 Hz stream. The two vector slots are STR so the three axes of one sample are readable
 * together (three U64 slots could be interleaved by a concurrent publish). */
constexpr CHAR8 kNodeAccelVec[] = "sensor.accel.vec";
constexpr CHAR8 kNodeGyroVec[] = "sensor.gyro.vec";
constexpr CHAR8 kNodeAlsRearLux[] = "sensor.als.rear_lux";

/* ---- aggregation state ---------------------------------------------------- */

/* Odd while a writer is inside gSnap, even when the snapshot is published. */
static volatile UINT32 gSeq = 0;

/* The snapshot IS the state: activeMask/pollCount and the hall sample all live in one
 * DaguSensorSnapshot, so a reader copies exactly what a writer published and there is no
 * second layout to keep in sync. Zero initialiser, no ctor. */
static DaguSensorSnapshot gSnap;

/* 0 until the first dagu_sensor_hub_init(); guards the one-shot log mask setup and the
 * one-shot HWMonitor registration (re-registering would bump the slot generation and
 * invalidate every handle below). */
static UINT32 gInited = 0u;

/* HWMonitor handle per value slot; HW_MON_INVALID_HANDLE (0) until init registered them.
 * Written once on the probe thread before any collector exists, read (never written) by
 * the publishers, so a relaxed atomic load is the whole protocol. */
static HwMonHandle gHallLidHandle = HW_MON_INVALID_HANDLE;
static HwMonHandle gHallTabletHandle = HW_MON_INVALID_HANDLE;
static HwMonHandle gMotionOrientHandle = HW_MON_INVALID_HANDLE;
static HwMonHandle gMotionReportsHandle = HW_MON_INVALID_HANDLE;
static HwMonHandle gAlsLuxHandle = HW_MON_INVALID_HANDLE;
static HwMonHandle gMagVecHandle = HW_MON_INVALID_HANDLE;
static HwMonHandle gTempSocHandle = HW_MON_INVALID_HANDLE;
static HwMonHandle gProxNearHandle = HW_MON_INVALID_HANDLE;
static HwMonHandle gBaroPaHandle = HW_MON_INVALID_HANDLE;
static HwMonHandle gAccelVecHandle = HW_MON_INVALID_HANDLE;
static HwMonHandle gGyroVecHandle = HW_MON_INVALID_HANDLE;
static HwMonHandle gAlsRearLuxHandle = HW_MON_INVALID_HANDLE;

/* Which S1-A channels have actually received a sample since boot (DAGU_SENS_* bits). This is
 * a status hint, not arbitration state: `sensor.status` lists a channel when it was enabled
 * by `dagu-sensors` *or* has seen data, so a boot that touched nothing prints exactly the
 * pre-S1-A output while a bench injection shows up in the very next status call. The init
 * seeding deliberately does not count -- "sim defaults exist" is not "a channel reported". */
static UINT32 gTouchedMask = 0u;

/* ---- seqlock -------------------------------------------------------------- */

static inline VOID SeqBegin(VOID)
{
    /* Even->odd CAS: both the "a write is in progress" marker and the writer turnstile.
     * A plain bump would let two collectors flip the parity back to even while one of them
     * is still storing, and a reader would then copy a torn snapshot. */
    for (;;) {
        UINT32 seq = __atomic_load_n(&gSeq, __ATOMIC_RELAXED);
        if ((seq & 1u) != 0u) {
            continue; /* another collector owns the snapshot; the critical section is tiny */
        }
        if (__atomic_compare_exchange_n(&gSeq, &seq, seq + 1u, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
            break;
        }
    }
    /* Release barrier: the field stores below must not become visible before the odd count. */
    __atomic_thread_fence(__ATOMIC_RELEASE);
}

static inline VOID SeqEnd(VOID)
{
    /* Release barrier: the field stores above must be visible before the even count. */
    __atomic_thread_fence(__ATOMIC_RELEASE);
    (VOID)__atomic_add_fetch(&gSeq, 1u, __ATOMIC_RELEASE);
}

static inline UINT32 SeqReadBegin(VOID)
{
    for (;;) {
        const UINT32 seq = __atomic_load_n(&gSeq, __ATOMIC_ACQUIRE);
        if ((seq & 1u) == 0u) {
            return seq;
        }
    }
}

static inline BOOL SeqReadMoved(UINT32 start)
{
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    return __atomic_load_n(&gSeq, __ATOMIC_RELAXED) != start;
}

/* Field-by-field copy: a struct assignment would compile to a memcpy over memory a writer
 * may be mutating, and the whole point of the retry loop is that each field is read as an
 * independent load. */
static inline VOID CopyFields(DaguAlsSample *dst, const DaguAlsSample *src)
{
    dst->valid = src->valid;
    dst->lux = src->lux;
    dst->cctKelvin = src->cctKelvin;
    dst->rawCh[0] = src->rawCh[0];
    dst->rawCh[1] = src->rawCh[1];
    dst->rawCh[2] = src->rawCh[2];
    dst->rawCh[3] = src->rawCh[3];
    dst->seq = src->seq;
}

static inline VOID CopyFields(DaguCompassSample *dst, const DaguCompassSample *src)
{
    dst->valid = src->valid;
    dst->xMilliUT = src->xMilliUT;
    dst->yMilliUT = src->yMilliUT;
    dst->zMilliUT = src->zMilliUT;
    dst->seq = src->seq;
}

static inline VOID CopyFields(DaguTempSample *dst, const DaguTempSample *src)
{
    dst->valid = src->valid;
    dst->milliC = src->milliC;
    dst->seq = src->seq;
}

static inline VOID CopyFields(DaguProxSample *dst, const DaguProxSample *src)
{
    dst->valid = src->valid;
    dst->near = src->near;
    dst->distMm = src->distMm;
    dst->seq = src->seq;
}

static inline VOID CopyFields(DaguBaroSample *dst, const DaguBaroSample *src)
{
    dst->valid = src->valid;
    dst->pascal = src->pascal;
    dst->tempMilliC = src->tempMilliC;
    dst->seq = src->seq;
}

/* S3-2 Wave 1B: the motion hw slot. Field-by-field like every other sample, because the sink's
 * reader copies it while a collector may be storing the next one. */
static inline VOID CopyFields(DaguMotionHwSample *dst, const DaguMotionHwSample *src)
{
    dst->valid = src->valid;
    dst->hasGyro = src->hasGyro;
    dst->accelX = src->accelX;
    dst->accelY = src->accelY;
    dst->accelZ = src->accelZ;
    dst->gyroX = src->gyroX;
    dst->gyroY = src->gyroY;
    dst->gyroZ = src->gyroZ;
    dst->seq = src->seq;
}

static inline VOID CopyAlsChannel(DaguAlsChannel *dst, const DaguAlsChannel *src)
{
    CopyFields(&dst->hw, &src->hw);
    CopyFields(&dst->sim, &src->sim);
    dst->mode = src->mode;
    dst->active = src->active;
}

static inline VOID CopyCompassChannel(DaguCompassChannel *dst, const DaguCompassChannel *src)
{
    CopyFields(&dst->hw, &src->hw);
    CopyFields(&dst->sim, &src->sim);
    dst->mode = src->mode;
    dst->active = src->active;
}

static inline VOID CopyTempChannel(DaguTempChannel *dst, const DaguTempChannel *src)
{
    CopyFields(&dst->hw, &src->hw);
    CopyFields(&dst->sim, &src->sim);
    dst->mode = src->mode;
    dst->active = src->active;
}

static inline VOID CopyProxChannel(DaguProxChannel *dst, const DaguProxChannel *src)
{
    CopyFields(&dst->hw, &src->hw);
    CopyFields(&dst->sim, &src->sim);
    dst->mode = src->mode;
    dst->active = src->active;
}

static inline VOID CopyBaroChannel(DaguBaroChannel *dst, const DaguBaroChannel *src)
{
    CopyFields(&dst->hw, &src->hw);
    CopyFields(&dst->sim, &src->sim);
    dst->mode = src->mode;
    dst->active = src->active;
}

static inline VOID CopyMotionChannel(DaguMotionHwChannel *dst, const DaguMotionHwChannel *src)
{
    CopyFields(&dst->hw, &src->hw);
    dst->mode = src->mode;
    dst->active = src->active;
}

static inline VOID CopySnapshot(DaguSensorSnapshot *dst, const DaguSensorSnapshot *src)
{
    dst->activeMask = src->activeMask;
    dst->pollCount = src->pollCount;

    dst->hall.valid = src->hall.valid;
    dst->hall.lidClosed = src->hall.lidClosed;
    dst->hall.tabletMode = src->hall.tabletMode;
    dst->hall.overrideMode = src->hall.overrideMode;
    dst->hall.rawLid = src->hall.rawLid;
    dst->hall.rawTablet = src->hall.rawTablet;

    CopyAlsChannel(&dst->als, &src->als);
    CopyCompassChannel(&dst->compass, &src->compass);
    CopyTempChannel(&dst->temp, &src->temp);
    CopyProxChannel(&dst->prox, &src->prox);
    CopyBaroChannel(&dst->baro, &src->baro);
    CopyMotionChannel(&dst->motionHw, &src->motionHw);
    CopyFields(&dst->rearAls, &src->rearAls);
}

/* ---- S1-A per-channel seqlock helpers ------------------------------------
 *
 * One writer at a time (SeqBegin is the turnstile), so every store below can use plain
 * struct assignment; a reader re-reads gSeq and retries, so it never sees a half-updated
 * channel. The templates exist only because the five channels differ in their sample type;
 * the protocol itself is the single one above. */

/* Resolve one channel: copy both slots + the mode under the seqlock, then apply the pure
 * arbitration rule. Splitting the copy from the arbitration is what makes AUTO/HW/SIM/OFF
 * impossible to disagree between the getters, the snapshot and `sensor.status`. */
template <typename Channel, typename Sample>
static BOOL ResolveChannel(const Channel *channel, Sample *out, DaguSensorActiveSource *srcOut)
{
    if (out == nullptr) {
        return false;
    }

    Sample hw{};
    Sample sim{};
    UINT8 mode = (UINT8)DAGU_SRC_AUTO;
    for (;;) {
        const UINT32 start = SeqReadBegin();
        CopyFields(&hw, &channel->hw);
        CopyFields(&sim, &channel->sim);
        mode = (UINT8)channel->mode;
        if (!SeqReadMoved(start)) {
            break;
        }
    }

    const DaguSensorActiveSource active = dagu_sensor_select_source(mode, hw.valid, sim.valid);
    if (srcOut != nullptr) {
        *srcOut = active;
    }
    if (active == DAGU_ACTIVE_NONE) {
        /* Never leave a stale local behind: "no output" must look like no output. */
        *out = Sample{};
        return false;
    }
    *out = (active == DAGU_ACTIVE_HW) ? hw : sim;
    return true;
}

/* Store one accepted sample into its slot, stamp the hub-owned sequence and refresh the
 * channel's resolved source -- all inside one seqlock section, so a reader that retries
 * sees either the old triple or the new one. */
template <typename Channel, typename Sample>
static VOID StoreInSlot(Channel *channel, Sample *slot, const Sample *s, UINT32 touchBit)
{
    SeqBegin();
    const UINT32 seq = slot->seq + 1u;
    *slot = *s;
    slot->seq = seq;
    channel->active = dagu_sensor_select_source((UINT8)channel->mode, channel->hw.valid,
                                                channel->sim.valid);
    SeqEnd();

    /* Outside the seqlock on purpose: this bit is advisory status text, so it may lag a
     * sample by nothing worse than one status call, and keeping it out of the writer's
     * critical section costs no reader retry. */
    (VOID)__atomic_fetch_or(&gTouchedMask, touchBit, __ATOMIC_RELAXED);
}

/* Change one channel's mode, keeping the cached resolved source in step. */
template <typename Channel>
static VOID StoreMode(Channel *channel, DaguSensorSourceMode mode)
{
    SeqBegin();
    channel->mode = mode;
    channel->active = dagu_sensor_select_source((UINT8)channel->mode, channel->hw.valid,
                                                channel->sim.valid);
    SeqEnd();
}

/* ---- HWMonitor publication ------------------------------------------------ */

/* Registers one read-only value slot in the "sensor" group. Returns HW_MON_INVALID_HANDLE
 * when the registry is full or the descriptor is rejected; callers log once and carry on,
 * because a missing monitoring node must never take the sensor collectors down. */
static HwMonHandle RegisterValue(const CHAR8 *path, const CHAR8 *unit, HwMonKind kind,
                                 UINT32 level)
{
    HwMonValueDesc desc{};
    desc.path = path;
    desc.group = kGroup;
    desc.unit = unit;
    desc.kind = kind;
    desc.level = level;
    desc.perms = HW_MON_PERM_R;
    desc.multi_writer = 0u;
    desc.write_fn = nullptr;
    desc.ctx = nullptr;
    return hw_mon_register_value(&desc);
}

/* Wait-free handle publish. `hw_mon_publish_u64` is already a no-op for an invalid handle or
 * a masked-off slot; the explicit load keeps the publish site readable and costs one load. */
static inline VOID PublishBool(HwMonHandle handle, BOOL value)
{
    const HwMonHandle h = __atomic_load_n(&handle, __ATOMIC_RELAXED);
    if (h != HW_MON_INVALID_HANDLE) {
        (VOID)hw_mon_publish_u64(h, value ? 1u : 0u);
    }
}

/* ---- S1-A node publication ------------------------------------------------
 *
 * Every accepted hw/sim sample and every mode change republishes that channel's DETAIL node
 * with the **effective** value (post-arbitration), never the raw slot: a node that showed
 * the sim value while `src=hw` was serving the sink would send a debugging session down the
 * wrong path. The handle-enabled check is first so the whole path is one load while DETAIL
 * is closed (the default), and when no source is effective the value is simply not
 * published: a stale timestamp is honest, a fabricated 0 would not be. */
static VOID PublishAlsNode(VOID)
{
    const HwMonHandle h = __atomic_load_n(&gAlsLuxHandle, __ATOMIC_RELAXED);
    if (!hw_mon_handle_enabled(h)) {
        return;
    }
    DaguAlsSample s{};
    DaguSensorActiveSource src = DAGU_ACTIVE_NONE;
    if (dagu_sensor_hub_get_effective_als(&s, &src)) {
        (VOID)hw_mon_publish_u64(h, (UINT64)s.lux);
    }
}

static VOID PublishCompassNode(VOID)
{
    const HwMonHandle h = __atomic_load_n(&gMagVecHandle, __ATOMIC_RELAXED);
    if (!hw_mon_handle_enabled(h)) {
        return;
    }
    DaguCompassSample s{};
    DaguSensorActiveSource src = DAGU_ACTIVE_NONE;
    if (!dagu_sensor_hub_get_effective_compass(&s, &src)) {
        return;
    }
    /* One STR slot for the vector: "x,y,z" in milli-microtesla keeps the three axes
     * atomically consistent for a human reader, which three U64 slots would not. */
    CHAR8 buf[48];
    const INT32 n = (INT32)snprintf(buf, sizeof(buf), "%d,%d,%d", (INT32)s.xMilliUT,
                                    (INT32)s.yMilliUT, (INT32)s.zMilliUT);
    if (n > 0) {
        (VOID)hw_mon_publish_str(h, buf);
    }
}

static VOID PublishTempNode(VOID)
{
    const HwMonHandle h = __atomic_load_n(&gTempSocHandle, __ATOMIC_RELAXED);
    if (!hw_mon_handle_enabled(h)) {
        return;
    }
    DaguTempSample s{};
    DaguSensorActiveSource src = DAGU_ACTIVE_NONE;
    if (dagu_sensor_hub_get_effective_temp(&s, &src)) {
        (VOID)hw_mon_publish_i64(h, (INT64)s.milliC);
    }
}

static VOID PublishProxNode(VOID)
{
    const HwMonHandle h = __atomic_load_n(&gProxNearHandle, __ATOMIC_RELAXED);
    if (!hw_mon_handle_enabled(h)) {
        return;
    }
    DaguProxSample s{};
    DaguSensorActiveSource src = DAGU_ACTIVE_NONE;
    if (dagu_sensor_hub_get_effective_prox(&s, &src)) {
        (VOID)hw_mon_publish_u64(h, s.near ? 1u : 0u);
    }
}

static VOID PublishBaroNode(VOID)
{
    const HwMonHandle h = __atomic_load_n(&gBaroPaHandle, __ATOMIC_RELAXED);
    if (!hw_mon_handle_enabled(h)) {
        return;
    }
    DaguBaroSample s{};
    DaguSensorActiveSource src = DAGU_ACTIVE_NONE;
    if (dagu_sensor_hub_get_effective_baro(&s, &src)) {
        (VOID)hw_mon_publish_u64(h, (UINT64)s.pascal);
    }
}

/* S3-3: the live hardware motion vector pair, straight from the sample the collector just pushed
 * (post-arbitration: the caller only reaches here when it resolved to DAGU_ACTIVE_HW). Two masked
 * loads gate the whole thing, so a default BASIC boot costs one branch per sample and formats
 * nothing -- the same contract PublishCompassNode keeps for `sensor.mag.vec`. `gyro.vec` is only
 * published when the sample carries a rate: `hasGyro == false` means "no rate in this report", and
 * republishing the previous triple would invent one. */
static VOID PublishMotionVecNodes(const DaguMotionHwSample *s)
{
    if (s == nullptr) {
        return;
    }
    const HwMonHandle ha = __atomic_load_n(&gAccelVecHandle, __ATOMIC_RELAXED);
    const HwMonHandle hg = __atomic_load_n(&gGyroVecHandle, __ATOMIC_RELAXED);
    const BOOL accelOn = hw_mon_handle_enabled(ha);
    const BOOL gyroOn = hw_mon_handle_enabled(hg);
    if (!accelOn && !gyroOn) {
        return;
    }

    /* One STR slot per vector keeps the three axes of a sample atomically consistent (three U64
     * slots could be interleaved by the next 25 Hz sample). 40 bytes covers "-32768,-32768,-32768"
     * twice over; the snprintf result is checked so a truncation publishes nothing. */
    CHAR8 buf[40];
    if (accelOn) {
        const INT32 n = (INT32)snprintf(buf, sizeof(buf), "%d,%d,%d", (INT32)s->accelX,
                                        (INT32)s->accelY, (INT32)s->accelZ);
        if (n > 0) {
            (VOID)hw_mon_publish_str(ha, buf);
        }
    }
    if (gyroOn && (s->hasGyro != false)) {
        const INT32 n = (INT32)snprintf(buf, sizeof(buf), "%d,%d,%d", (INT32)s->gyroX,
                                        (INT32)s->gyroY, (INT32)s->gyroZ);
        if (n > 0) {
            (VOID)hw_mon_publish_str(hg, buf);
        }
    }
}

/* S3-3: the rear ALS is its own node, not the front channel's effective value -- nothing
 * arbitrates between the two parts, so `sensor.als.lux` keeps meaning "the S1-A als channel" and
 * this one means "the BU27030 the SSC streams". A sample that is not `valid` publishes nothing: a
 * stale timestamp is honest, a fabricated 0 lux would read as "the rear part sees darkness". */
static VOID PublishRearAlsNode(const DaguAlsSample *s)
{
    if ((s == nullptr) || (s->valid == false)) {
        return;
    }
    const HwMonHandle h = __atomic_load_n(&gAlsRearLuxHandle, __ATOMIC_RELAXED);
    if (!hw_mon_handle_enabled(h)) {
        return;
    }
    (VOID)hw_mon_publish_u64(h, (UINT64)s->lux);
}

/* ---- console helpers ------------------------------------------------------ */

static inline BOOL IsSpaceChar(CHAR8 c)
{
    return (c == ' ') || (c == '\t') || (c == '\r') || (c == '\n');
}

static CHAR8 ToUpperAscii(CHAR8 c)
{
    if ((c >= 'a') && (c <= 'z')) {
        return (CHAR8)(c - 'a' + 'A');
    }
    return c;
}

static BOOL StrEqNoCase(const CHAR8 *a, const CHAR8 *b)
{
    if ((a == nullptr) || (b == nullptr)) {
        return false;
    }
    while ((*a != '\0') && (*b != '\0')) {
        if (ToUpperAscii(*a) != ToUpperAscii(*b)) {
            return false;
        }
        ++a;
        ++b;
    }
    return (*a == '\0') && (*b == '\0');
}

/* One whitespace-separated token, lower/upper case preserved. Returns false at end of line. */
static BOOL NextToken(const CHAR8 **cursor, CHAR8 *dst, UINTN cap)
{
    if ((cursor == nullptr) || (dst == nullptr) || (cap == 0u)) {
        return false;
    }

    const CHAR8 *p = *cursor;
    while ((*p != '\0') && IsSpaceChar(*p)) {
        ++p;
    }
    if (*p == '\0') {
        *cursor = p;
        return false;
    }

    UINTN n = 0;
    while ((*p != '\0') && !IsSpaceChar(*p)) {
        if ((n + 1u) < cap) {
            dst[n] = *p;
            ++n;
        }
        ++p;
    }
    dst[n] = '\0';
    *cursor = p;
    return true;
}

/* Signed decimal for `sensor.orient raw X Y Z`. Deliberately strict: a partial or out-of-range
 * token ("12ab", "99999") must fail instead of clamping, because a silently clamped axis looks
 * like a working bench override and would send a wrong gravity vector to the HID stack. */
static BOOL ParseInt16(const CHAR8 *s, INT16 *out)
{
    if ((s == nullptr) || (out == nullptr) || (*s == '\0')) {
        return false;
    }

    const CHAR8 *p = s;
    BOOL negative = false;
    if ((*p == '-') || (*p == '+')) {
        negative = (*p == '-');
        ++p;
    }
    if ((*p < '0') || (*p > '9')) {
        return false;
    }

    INT32 acc = 0;
    while ((*p >= '0') && (*p <= '9')) {
        acc = (acc * 10) + (INT32)(*p - '0');
        if (acc > 32768) {
            return false; /* only -32768 is a legal 5-digit magnitude */
        }
        ++p;
    }
    if (*p != '\0') {
        return false; /* trailing garbage */
    }

    if (negative) {
        acc = -acc;
    }
    if ((acc < -32768) || (acc > 32767)) {
        return false;
    }
    *out = (INT16)acc;
    return true;
}

/* Same strictness for the S1-A console arguments, one width up. A magnitude that does not
 * fit is a typo, not a value to clamp: clamping is reserved for the *range* checks in
 * DaguSimEnv.h, where the bound is a physical property of the part rather than a parse
 * failure. */
static BOOL ParseInt32(const CHAR8 *s, INT32 *out)
{
    if ((s == nullptr) || (out == nullptr) || (*s == '\0')) {
        return false;
    }

    const CHAR8 *p = s;
    BOOL negative = false;
    if ((*p == '-') || (*p == '+')) {
        negative = (*p == '-');
        ++p;
    }
    if ((*p < '0') || (*p > '9')) {
        return false;
    }

    INT64 acc = 0;
    while ((*p >= '0') && (*p <= '9')) {
        acc = (acc * 10) + (INT64)(*p - '0');
        if (acc > (INT64)2147483647) {
            return false;
        }
        ++p;
    }
    if (*p != '\0') {
        return false;
    }

    if (negative) {
        acc = -acc;
    }
    *out = (INT32)acc;
    return true;
}

/* Unsigned decimal (lux / pascal / millimetres). A leading sign is rejected outright: these
 * quantities have no negative half, and accepting "-5" as 5 would hide a bad command line. */
static BOOL ParseUInt32(const CHAR8 *s, UINT32 *out)
{
    if ((s == nullptr) || (out == nullptr) || (*s == '\0')) {
        return false;
    }
    if ((*s < '0') || (*s > '9')) {
        return false;
    }

    UINT64 acc = 0;
    const CHAR8 *p = s;
    while ((*p >= '0') && (*p <= '9')) {
        acc = (acc * 10u) + (UINT64)(*p - '0');
        if (acc > (UINT64)0xffffffffu) {
            return false;
        }
        ++p;
    }
    if (*p != '\0') {
        return false;
    }

    *out = (UINT32)acc;
    return true;
}

/* The `sensor.src` / `sensor.status` spelling of each channel. Short names are the primary
 * ones (they are what the usage line advertises); the long aliases exist because an operator
 * reading design.md types `compass` and `pressure`. */
static BOOL ParseKindName(const CHAR8 *s, DaguSensorKind *out)
{
    if ((s == nullptr) || (out == nullptr)) {
        return false;
    }
    if (StrEqNoCase(s, "als") || StrEqNoCase(s, "light")) {
        *out = DAGU_SENSOR_KIND_ALS;
        return true;
    }
    if (StrEqNoCase(s, "mag") || StrEqNoCase(s, "compass")) {
        *out = DAGU_SENSOR_KIND_COMPASS;
        return true;
    }
    if (StrEqNoCase(s, "temp") || StrEqNoCase(s, "temperature")) {
        *out = DAGU_SENSOR_KIND_TEMP;
        return true;
    }
    if (StrEqNoCase(s, "prox") || StrEqNoCase(s, "proximity")) {
        *out = DAGU_SENSOR_KIND_PROX;
        return true;
    }
    if (StrEqNoCase(s, "baro") || StrEqNoCase(s, "pressure")) {
        *out = DAGU_SENSOR_KIND_BARO;
        return true;
    }
    /* S3-2 Wave 1B: the hardware motion channel. `accel` is the alias an operator reading the HID
     * side types; both spellings drive the same mode. */
    if (StrEqNoCase(s, "motion") || StrEqNoCase(s, "accel")) {
        *out = DAGU_SENSOR_KIND_MOTION;
        return true;
    }
    return false;
}

static BOOL ParseSourceName(const CHAR8 *s, DaguSensorSourceMode *out)
{
    if ((s == nullptr) || (out == nullptr)) {
        return false;
    }
    if (StrEqNoCase(s, "auto") || StrEqNoCase(s, "0")) {
        *out = DAGU_SRC_AUTO;
        return true;
    }
    if (StrEqNoCase(s, "hw") || StrEqNoCase(s, "1")) {
        *out = DAGU_SRC_HW;
        return true;
    }
    if (StrEqNoCase(s, "sim") || StrEqNoCase(s, "2")) {
        *out = DAGU_SRC_SIM;
        return true;
    }
    if (StrEqNoCase(s, "off") || StrEqNoCase(s, "3")) {
        *out = DAGU_SRC_OFF;
        return true;
    }
    return false;
}

static const CHAR8 *KindName(DaguSensorKind kind)
{
    switch (kind) {
    case DAGU_SENSOR_KIND_ALS:
        return "als";
    case DAGU_SENSOR_KIND_COMPASS:
        return "mag";
    case DAGU_SENSOR_KIND_TEMP:
        return "temp";
    case DAGU_SENSOR_KIND_PROX:
        return "prox";
    case DAGU_SENSOR_KIND_BARO:
        return "baro";
    case DAGU_SENSOR_KIND_MOTION:
        return "motion";
    default:
        return "?";
    }
}

static const CHAR8 *SourceModeName(DaguSensorSourceMode mode)
{
    switch (mode) {
    case DAGU_SRC_HW:
        return "hw";
    case DAGU_SRC_SIM:
        return "sim";
    case DAGU_SRC_OFF:
        return "off";
    default:
        return "auto";
    }
}

static const CHAR8 *ActiveName(DaguSensorActiveSource src)
{
    switch (src) {
    case DAGU_ACTIVE_HW:
        return "hw";
    case DAGU_ACTIVE_SIM:
        return "sim";
    default:
        return "none";
    }
}

/* `sensor.mag` takes whole microtesla and the ABI stores milli-microtesla (= nanotesla), so
 * the console converts here and nowhere else. Done in INT64 so a junk 30-digit argument
 * cannot wrap into a plausible field vector before the clamp sees it. */
static INT32 MicroTeslaToMilliUT(INT32 microTesla)
{
    const INT64 milli = (INT64)microTesla * 1000;
    if (milli > (INT64)dagu_simenv::kCompassMilliUTMax) {
        return dagu_simenv::kCompassMilliUTMax;
    }
    if (milli < -(INT64)dagu_simenv::kCompassMilliUTMax) {
        return -dagu_simenv::kCompassMilliUTMax;
    }
    return (INT32)milli;
}

/* Cheap ownership check before the exact-name compares: only lines whose first seven bytes
 * are "sensor." can be ours, so `hud.status`, `log.list` and the rest are rejected with a
 * handful of compares and can never be swallowed by this handler. */
static BOOL IsSensorPrefix(const CHAR8 *s)
{
    static const CHAR8 kPrefix[] = "SENSOR.";
    for (UINTN i = 0; kPrefix[i] != '\0'; ++i) {
        if ((s[i] == '\0') || (ToUpperAscii(s[i]) != kPrefix[i])) {
            return false;
        }
    }
    return true;
}

static const CHAR8 *LidModeName(UINT8 mode)
{
    switch (mode) {
    case 1u:
        return "open";
    case 2u:
        return "close";
    default:
        return "auto";
    }
}

/* Publish the driver's current motion state into the two DETAIL nodes coincidentally with a
 * console change, so `hwmon.read` reflects an orientation switch without waiting for the next
 * 40 ms poll. Silent when the driver is not linked in or does not answer. */
static VOID RefreshMotionNodes(VOID)
{
    DaguMotionStatus motion = {};
    if ((dagu_sensor_motion_get_status != nullptr) && dagu_sensor_motion_get_status(&motion)) {
        dagu_sensor_hub_update_motion(&motion);
    }
}

/* ---- sensor.status -------------------------------------------------------- */

/* One line per channel, and every line answers the same three questions in the same order:
 * is there an effective output (`v=`), where does it come from (`src=` is the operator's
 * mode, `act=` the source the hub resolved), and what is the value. `seq` is the hub's
 * per-slot counter, so a line can be matched against a later HID report or node read. */
static VOID EmitAlsStatus(EmitFn emit, VOID *ctx, const DaguSensorSnapshot *snap)
{
    DaguAlsSample s{};
    DaguSensorActiveSource active = DAGU_ACTIVE_NONE;
    (VOID)dagu_sensor_hub_get_effective_als(&s, &active);

    /* The HID half of the S1-B bridge, when this build publishes it: `hid=` is the
     * dev/stamped/hasSvc triple, `pub=` is what the matched event driver actually advertises
     * (PrimaryUsagePage / PrimaryUsage and the DeviceUsagePairs count) and `sent=` is how many
     * type-12 events went to CoreBrightness. That tuple is what tells a bench boot whether the
     * (0xFF00, 0x04) + (0x20, 0x41) pairs exist *before* registration.
     * With no ALS host -- `dagu-sensors=15` is the common case -- nothing is appended and the line
     * is byte for byte the pre-S1-B text. */
    CHAR8 tail[96];
    tail[0] = '\0';
    DaguAlsHidStatus hs = {};
    if ((dagu_sensor_als_get_status != nullptr) && dagu_sensor_als_get_status(&hs) &&
        (hs.dev != 0u)) {
        (VOID)snprintf(tail, sizeof(tail), " hid=%u/%u/%u pub=%x/%x(%u) sent=%u", (UINT32)hs.dev,
                       (UINT32)hs.stamped, (UINT32)hs.hasSvc, (UINT32)hs.pubPage,
                       (UINT32)hs.pubUsage, (UINT32)hs.pubPairs, (UINT32)hs.sent);
    }

    /* S3-3: the rear (BU27030) part rides on this line as a suffix, because it is the same physical
     * quantity from a different part and an operator reading `sensor.status` wants both at once. An
     * empty string while `rearAls.valid` is FALSE keeps the pre-S3-3 text byte for byte identical
     * -- a boot with no SLPI rear stream prints exactly what it printed before. */
    CHAR8 rear[32];
    rear[0] = '\0';
    if (snap->rearAls.valid != false) {
        (VOID)snprintf(rear, sizeof(rear), " rear=%u", (UINT32)snap->rearAls.lux);
    }

    CHAR8 buf[224];
    (VOID)snprintf(buf, sizeof(buf),
                   "[sensor] als v=%u src=%s act=%s lux=%u cct=%u seq=%u%s%s\r\n",
                   (UINT32)s.valid, SourceModeName(snap->als.mode), ActiveName(active),
                   (UINT32)s.lux, (UINT32)s.cctKelvin, (UINT32)s.seq, tail, rear);
    emit(ctx, buf);
}

static VOID EmitCompassStatus(EmitFn emit, VOID *ctx, const DaguSensorSnapshot *snap)
{
    DaguCompassSample s{};
    DaguSensorActiveSource active = DAGU_ACTIVE_NONE;
    (VOID)dagu_sensor_hub_get_effective_compass(&s, &active);

    CHAR8 buf[192];
    (VOID)snprintf(buf, sizeof(buf),
                   "[sensor] mag v=%u src=%s act=%s x=%d y=%d z=%d seq=%u\r\n",
                   (UINT32)s.valid, SourceModeName(snap->compass.mode), ActiveName(active),
                   (INT32)s.xMilliUT, (INT32)s.yMilliUT, (INT32)s.zMilliUT, (UINT32)s.seq);
    emit(ctx, buf);
}

static VOID EmitTempStatus(EmitFn emit, VOID *ctx, const DaguSensorSnapshot *snap)
{
    DaguTempSample s{};
    DaguSensorActiveSource active = DAGU_ACTIVE_NONE;
    (VOID)dagu_sensor_hub_get_effective_temp(&s, &active);

    CHAR8 buf[192];
    (VOID)snprintf(buf, sizeof(buf), "[sensor] temp v=%u src=%s act=%s mC=%d seq=%u\r\n",
                   (UINT32)s.valid, SourceModeName(snap->temp.mode), ActiveName(active),
                   (INT32)s.milliC, (UINT32)s.seq);
    emit(ctx, buf);
}

static VOID EmitProxStatus(EmitFn emit, VOID *ctx, const DaguSensorSnapshot *snap)
{
    DaguProxSample s{};
    DaguSensorActiveSource active = DAGU_ACTIVE_NONE;
    (VOID)dagu_sensor_hub_get_effective_prox(&s, &active);

    CHAR8 buf[192];
    (VOID)snprintf(buf, sizeof(buf),
                   "[sensor] prox v=%u src=%s act=%s near=%u dist=%umm seq=%u\r\n",
                   (UINT32)s.valid, SourceModeName(snap->prox.mode), ActiveName(active),
                   (UINT32)s.near, (UINT32)s.distMm, (UINT32)s.seq);
    emit(ctx, buf);
}

static VOID EmitBaroStatus(EmitFn emit, VOID *ctx, const DaguSensorSnapshot *snap)
{
    DaguBaroSample s{};
    DaguSensorActiveSource active = DAGU_ACTIVE_NONE;
    (VOID)dagu_sensor_hub_get_effective_baro(&s, &active);

    CHAR8 buf[192];
    (VOID)snprintf(buf, sizeof(buf),
                   "[sensor] baro v=%u src=%s act=%s pa=%u t=%dmC seq=%u\r\n",
                   (UINT32)s.valid, SourceModeName(snap->baro.mode), ActiveName(active),
                   (UINT32)s.pascal, (INT32)s.tempMilliC, (UINT32)s.seq);
    emit(ctx, buf);
}

static VOID EmitStatus(EmitFn emit, VOID *ctx, BOOL all)
{
    DaguSensorSnapshot snap = {};
    dagu_sensor_hub_snapshot(&snap);

    CHAR8 buf[192];

    (VOID)snprintf(buf, sizeof(buf), "[sensor] hub mask=0x%x polls=%u\r\n",
                   (UINT32)snap.activeMask, (UINT32)snap.pollCount);
    emit(ctx, buf);

    (VOID)snprintf(buf, sizeof(buf), "[sensor] hall v=%u lid=%u tab=%u raw=%u/%u ovr=%u\r\n",
                   (UINT32)snap.hall.valid, (UINT32)snap.hall.lidClosed,
                   (UINT32)snap.hall.tabletMode, (UINT32)snap.hall.rawLid,
                   (UINT32)snap.hall.rawTablet, (UINT32)snap.hall.overrideMode);
    emit(ctx, buf);

    /* The battery moved out of this tree (package/Power/battery). One line so an operator
     * typing `sensor.status` out of habit is pointed at the command that now answers. */
    emit(ctx, "[sensor] battery: not here (fuel gauge/charger moved to Power/battery),"
              " use battery.status\r\n");

    /* P0-4: the motion persona is a separate, optional link (simulated/motion/DaguSensorHid.cpp),
     * so this line exists only when that driver answers. No hook = no line: an all-zero motion
     * row would read as "accelerometer present but stuck" and send a debugging session the
     * wrong way. */
    DaguMotionStatus motion = {};
    if ((dagu_sensor_motion_get_status != nullptr) && dagu_sensor_motion_get_status(&motion)) {
        (VOID)snprintf(buf, sizeof(buf),
                       "[sensor] motion on=%u st=%u ori=%s ts=%u gv=(%d,%d,%d) rep=%u err=%u"
                       " tsi=%u\r\n",
                       (UINT32)motion.enabled, (UINT32)motion.stamped,
                       dagu_motion_orient_name(motion.orient), (UINT32)motion.tsMode,
                       (INT32)motion.gx, (INT32)motion.gy, (INT32)motion.gz,
                       (UINT32)motion.reports, (UINT32)motion.errors,
                       (UINT32)motion.tsInjected);
        emit(ctx, buf);
    }

    /* S3-2 Wave 1B: the arbitrated motion source, printed only when it says something. AUTO with
     * no hardware sample resolves to the synthetic orient table -- the state every committed
     * `dagu-sensors=15` boot is in -- and that case emits nothing at all, so the status text above
     * stays byte-for-byte what it always was. Anything else (a live collector's first sample, or
     * an operator's `sensor.src motion hw|sim|off`) is worth one line: it answers "why is the
     * cursor rotating by itself / why is it not" without a second command. */
    if ((snap.motionHw.hw.valid != false) || (snap.motionHw.mode != DAGU_SRC_AUTO)) {
        DaguMotionHwSample mhw = {};
        DaguSensorActiveSource msrc = DAGU_ACTIVE_NONE;
        const BOOL have = dagu_sensor_hub_get_effective_motion_hw(&mhw, &msrc);
        CHAR8 gyroText[40];
        if (have && (mhw.hasGyro != false)) {
            (VOID)snprintf(gyroText, sizeof(gyroText), "(%d,%d,%d)", (INT32)mhw.gyroX,
                           (INT32)mhw.gyroY, (INT32)mhw.gyroZ);
        } else {
            (VOID)snprintf(gyroText, sizeof(gyroText), "none");
        }
        (VOID)snprintf(buf, sizeof(buf), "[sensor] motion src=%s act=%s hw=%u gyro=%s\r\n",
                       SourceModeName(snap.motionHw.mode), ActiveName(msrc), (UINT32)have,
                       gyroText);
        emit(ctx, buf);
    }

    /* S1-A channels last, and only for the channels that have something to say: enabled by
     * `dagu-sensors` (the collector is wired up, so its "act=none" is worth seeing) or having
     * actually reported (a bench injection, or a live collector). The committed
     * `dagu-sensors=15` selects hall+motion only and touches none of these, so its
     * `sensor.status` stays byte-for-byte what it was before this revision -- an all-zero row
     * for a channel nothing brought up would read as "sensor present but dead".
     * `sensor.status all` prints all five regardless, which is how a collector is brought up
     * before its board bit exists. */
    const UINT32 touched = __atomic_load_n(&gTouchedMask, __ATOMIC_RELAXED);
    if (all || ((snap.activeMask & DAGU_SENS_ALS) != 0u) || ((touched & DAGU_SENS_ALS) != 0u)) {
        EmitAlsStatus(emit, ctx, &snap);
    }
    if (all || ((snap.activeMask & DAGU_SENS_COMPASS) != 0u) ||
        ((touched & DAGU_SENS_COMPASS) != 0u)) {
        EmitCompassStatus(emit, ctx, &snap);
    }
    if (all || ((snap.activeMask & DAGU_SENS_TEMP) != 0u) || ((touched & DAGU_SENS_TEMP) != 0u)) {
        EmitTempStatus(emit, ctx, &snap);
    }
    if (all || ((snap.activeMask & DAGU_SENS_PROX) != 0u) || ((touched & DAGU_SENS_PROX) != 0u)) {
        EmitProxStatus(emit, ctx, &snap);
    }
    if (all || ((snap.activeMask & DAGU_SENS_BARO) != 0u) || ((touched & DAGU_SENS_BARO) != 0u)) {
        EmitBaroStatus(emit, ctx, &snap);
    }
}

/* ---- S3-0: `sensor.slpi` -- the cease-loss probe's six instruments ---------- */

/* Bounded append: never runs past `cap`, always leaves a terminator, returns the new length.
 * The service-directory dump is the one console line whose length is decided at runtime (the
 * name service can announce up to DAGU_SLPI_QRTR_SERVICES entries), so it is assembled with
 * this instead of one 1 KiB snprintf. */
static UINTN AppendText(CHAR8 *buf, UINTN cap, UINTN used, const CHAR8 *str)
{
    if ((buf == nullptr) || (cap == 0u) || (used >= cap) || (str == nullptr)) {
        return used;
    }
    while ((*str != 0) && ((used + 1u) < cap)) {
        buf[used] = *str;
        used++;
        str++;
    }
    buf[used] = 0;
    return used;
}

/* The whole NEW_SERVER directory as `service:instance@node:port`, wrapped at the buffer edge,
 * so a full directory stays readable on a serial console. An empty directory says so instead
 * of printing nothing: "the router spoke but announced nothing" and "the router never spoke"
 * are different verdicts. */
static VOID EmitSlpiServices(EmitFn emit, VOID *ctx, const DaguSlpiProbeState *state)
{
    CHAR8 buf[112];
    CHAR8 entry[44];
    UINTN used;
    /* Two bytes stay reserved for the line's CRLF, two more so an append can never land on top
     * of the terminator: every line is assembled here, so the terminator is this code's job. */
    const UINTN cap = sizeof(buf) - 4u;

    if (state->serviceCount == 0u) {
        emit(ctx, "[sensor] slpi: new_server none (empty service directory)\r\n");
    } else {
        buf[0] = 0;
        used = AppendText(buf, cap, 0u, "[sensor] slpi: new_server");
        for (UINT32 i = 0u; i < state->serviceCount; i++) {
            const DaguSlpiService *svc = &state->service[i];
            const INT32 need = snprintf(entry, sizeof(entry), " %u:%u@%u:%u",
                                        (UINT32)svc->service, (UINT32)svc->instance,
                                        (UINT32)svc->node, (UINT32)svc->port);
            /* Wrap before the entry that would not fit, so no line is truncated mid-number. */
            if ((need > 0) && (((UINTN)need + used + 1u) > cap)) {
                (VOID)AppendText(buf, cap, used, "\r\n");
                emit(ctx, buf);
                buf[0] = 0;
                used = AppendText(buf, cap, 0u, "[sensor] slpi: new_server +");
            }
            used = AppendText(buf, cap, used, entry);
        }
        if (buf[0] != 0) {
            (VOID)AppendText(buf, cap, used, "\r\n");
            emit(ctx, buf);
        }
    }
    if (state->serviceOverflow) {
        emit(ctx, "[sensor] slpi: service table overflowed (directory truncated)\r\n");
    }
}

/* The six instrument groups, in the order qcom/slpi/DaguSlpiProbe.cpp fills them, with the
 * verdict first because that is the answer and the rest is the evidence for it:
 *
 *   1. PAS       the four steps of the image load (init/mem/auth + segments);
 *   2. SMP2P     READY/FATAL on "slave-kernel" (item 481) and the crash reason, if any;
 *   3. SMEM      items 478/479/480 of the host-3 partition, offset/size in bytes;
 *   4. GLINK     whether "IPCRTR" opened and stayed up, plus its packet counters;
 *   5. QRTR      the frame tallies and the whole NEW_SERVER directory (400 = SNS_REG_SVC is
 *                called out because that is the service S3-1 cannot start without);
 *   6. verdict   A/B/C, with `stage`/`rc` as the one-line summary of where a failed round
 *                stopped (a negative stage means "got this far, then stopped here").
 *
 * Nothing here touches hardware: dagu_slpi_get_state() copies the last record, so the command
 * is safe to type while a round is in flight -- a group can be one step stale, never a
 * half-formed line. */
/* The probe record and the engine's snapshot are ~1.8 KiB and ~200 B. As locals they put the
 * whole record on the kernel stack of the caller, and `sensor.slpi` runs on the USB CDC /
 * usbmux thread -- the same 16 KiB class of stack that panicked inside the PAS load. This
 * change is why EmitSlpiStatus()'s frame drops from 2,656 B to a few hundred: the console
 * command is a single-threaded, one-at-a-time path (the hub's command dispatch is serialised),
 * so file-scope records are exact substitutes for the stack copies. */
DaguSlpiProbeState gSlpiStatusSnap = {};
DaguSlpiFastRpcStatus gSlpiFastRpcSnap = {};
/* One console line buffer, shared by the two emitters: the hub's dispatch is serialised, and a
 * 256-byte .bss buffer is 256 bytes the USB thread's stack does not have to carry. */
CHAR8 gSlpiLine[256] = {};

/* S3-FastRPC Wave 1B: the engine's one summary line. It is printed before the probe record's
 * early returns so `sensor.slpi` always answers "is the reverse file service up?" -- that question
 * is independent of whether the S3-0 instrumentation ever ran, and the FastRPC engine boots the
 * SLPI itself when it has to. */
__attribute__((noinline)) static VOID EmitSlpiFastRpc(EmitFn emit, VOID *ctx)
{
    DaguSlpiFastRpcStatus *const frp = &gSlpiFastRpcSnap;
    CHAR8 *const buf = gSlpiLine;

    if (dagu_slpi_fastrpc_get_status == nullptr ||
        dagu_slpi_fastrpc_get_status(frp) != DaguSlpiOk) {
        emit(ctx, "[sensor] slpi: fastrpc not loaded\r\n");
        return;
    }
    if (frp->stage == DAGU_SLPI_FASTRPC_STAGE_IDLE && frp->running == 0u) {
        emit(ctx, "[sensor] slpi: fastrpc idle (sensor.slpi fastrpc)\r\n");
        return;
    }
    (VOID)snprintf(buf, sizeof(gSlpiLine),
                   "[sensor] slpi: fastrpc up=%u attach=%d/%d lis=%u next2=%u opens=%u reads=%u"
                   " writes=%u errs=%u last=\"%s\"\r\n",
                   (UINT32)frp->up, (INT32)frp->attachRc, (INT32)frp->attachRetval,
                   (UINT32)frp->lisHandle, (UINT32)frp->next2, (UINT32)frp->opens, (UINT32)frp->reads,
                   (UINT32)frp->writes, (UINT32)frp->errs, frp->last);
    emit(ctx, buf);
    /* The rest of the snapshot only when it says something the summary cannot: a failure, or the
     * DMA/SMMU facts that explain a DSP that refuses to attach. */
    if (frp->stage == DAGU_SLPI_FASTRPC_STAGE_FAILED) {
        (VOID)snprintf(buf, sizeof(gSlpiLine),
                       "[sensor] slpi: fastrpc failed stage=%u rc=%d running=%u\r\n",
                       (UINT32)frp->stage, (INT32)frp->rc, (UINT32)frp->running);
        emit(ctx, buf);
    } else if (frp->stage >= DAGU_SLPI_FASTRPC_STAGE_ATTACH) {
        (VOID)snprintf(buf, sizeof(gSlpiLine),
                       "[sensor] slpi: fastrpc stage=%u smmu=%u/3(reused %u) dma=%u(in_pool %u)"
                       " pd=%u open=%d register=%d init2=%d next2err=%u seeks=%u stats=%u"
                       " dirs=%u v2=%u\r\n",
                       (UINT32)frp->stage, (UINT32)frp->smmuSids, (UINT32)frp->smmuReused,
                       (UINT32)frp->dmaBytes, (UINT32)frp->dmaInPool, (UINT32)frp->pd, (INT32)frp->openRc,
                       (INT32)frp->registerRc, (INT32)frp->init2Rc, (UINT32)frp->next2Errors,
                       (UINT32)frp->seeks, (UINT32)frp->stats, (UINT32)frp->dirs, (UINT32)frp->attachV2);
        emit(ctx, buf);
    }
}

static VOID EmitSlpiStatus(EmitFn emit, VOID *ctx)
{
    DaguSlpiProbeState *const stp = &gSlpiStatusSnap;
    CHAR8 *const buf = gSlpiLine;

    /* S3-2 Wave 1B: the live stream is its own state. It is reported before any early return
     * because "the stream is up" stays true even on a build whose probe record was never filled
     * (the two halves boot the SLPI independently), and one line only -- `live=1` is absent when
     * the stream is down, which is exactly the pre-S3-2 text. */
    if ((dagu_slpi_live_running != nullptr) && (dagu_slpi_live_running() != false)) {
        emit(ctx, "[sensor] slpi: live=1\r\n");
    }

    if (dagu_slpi_get_state == nullptr) {
        emit(ctx, "[sensor] slpi probe not loaded\r\n");
        return;
    }
    if (dagu_slpi_get_state(stp) != DaguSlpiOk) {
        emit(ctx, "[sensor] slpi state unavailable\r\n");
        return;
    }
    if (stp->rc == DaguSlpiNoKernel) {
        emit(ctx, "[sensor] slpi: no hardware half in this build (rc=-19)\r\n");
        return;
    }
    EmitSlpiFastRpc(emit, ctx);
    /* A round in flight is a fact about the command, not about the record: the record it
     * publishes is still the previous round (or nothing, on a first-ever round) until it
     * finishes, so `running=1` comes before the "not probed yet" answer. */
    if ((dagu_slpi_probe_busy != nullptr) && dagu_slpi_probe_busy()) {
        emit(ctx, "[sensor] slpi: running=1 (the values below are the previous round)\r\n");
    }
    if (stp->stage == DaguSlpiStageIdle) {
        emit(ctx, "[sensor] slpi: not probed yet (sensor.slpi run)\r\n");
        return;
    }

    /* 6. The verdict, with the two numbers that say how the round ended. */
    (VOID)snprintf(buf, sizeof(gSlpiLine), "[sensor] slpi: verdict=%s stage=%d rc=%d t=%ums\r\n",
                   dagu_slpi_verdict_name(stp->verdict), (INT32)stp->stage, (INT32)stp->rc,
                   (UINT32)stp->elapsedMs);
    emit(ctx, buf);

    /* 1. PAS. */
    (VOID)snprintf(buf, sizeof(gSlpiLine),
                   "[sensor] slpi: pas init=%d mem=%d auth=%d segs=%u b=%uKB carveout=%u\r\n",
                   (INT32)stp->pasInitRc, (INT32)stp->pasMemRc, (INT32)stp->pasAuthRc,
                   (UINT32)stp->segmentsLoaded, (UINT32)(stp->segmentBytes / 1024u),
                   (UINT32)stp->carveoutOk);
    emit(ctx, buf);

    /* 2. SMP2P: READY and FATAL are the two bits that decide verdict C. */
    (VOID)snprintf(buf, sizeof(gSlpiLine),
                   "[sensor] slpi: smp2p rc=%d ready=%u fatal=%u bits=0x%x rdy=%ums\r\n",
                   (INT32)stp->smp2pRc, (UINT32)stp->smp2pReady, (UINT32)stp->smp2pFatal,
                   (UINT32)stp->smp2pBits, (UINT32)stp->readyMs);
    emit(ctx, buf);
    if (stp->crashPresent) {
        (VOID)snprintf(buf, sizeof(gSlpiLine), "[sensor] slpi: crash \"%s\"\r\n", stp->crashReason);
        emit(ctx, buf);
    }

    /* 3. SMEM: the three GLINK items of the host-3 partition. */
    (VOID)snprintf(buf, sizeof(gSlpiLine),
                   "[sensor] slpi: smem found=%u 478=%u/%u 479=%u/%u 480=%u/%u\r\n",
                   (UINT32)stp->glinkItemsFound, (UINT32)stp->smemGlinkDescOff,
                   (UINT32)stp->smemGlinkDescSize, (UINT32)stp->smemGlinkTxOff,
                   (UINT32)stp->smemGlinkTxSize, (UINT32)stp->smemGlinkRxOff,
                   (UINT32)stp->smemGlinkRxSize);
    emit(ctx, buf);

    /* 4. GLINK "IPCRTR": `up` is the gate the verdict uses. `iref=%u(%u)` is the receive-intent
     * count we answered "no" to and the size the last such request asked for: a non-zero iref
     * with zero rx is the transport telling us the intent pool is too small, not that the DSP
     * is silent. */
    (VOID)snprintf(buf, sizeof(gSlpiLine),
                   "[sensor] slpi: glink up=%u open=%u rx=%u tx=%u drop=%u iref=%u(%u)\r\n",
                   (UINT32)stp->glinkUp, (UINT32)stp->glinkOpened, (UINT32)stp->glinkRxPackets,
                   (UINT32)stp->glinkTxPackets, (UINT32)stp->glinkDropped,
                   (UINT32)stp->glinkIntentRefused, (UINT32)stp->glinkLastIntentReqSize);
    emit(ctx, buf);

    /* 5. QRTR: the tallies, then the whole service directory. */
    (VOID)snprintf(buf, sizeof(gSlpiLine),
                   "[sensor] slpi: qrtr frames=%u hello=%u new=%u del=%u bad=%u svc400=%u"
                   " resume=%u\r\n",
                   (UINT32)stp->qrtrFrames, (UINT32)stp->qrtrHello, (UINT32)stp->qrtrNewServer,
                   (UINT32)stp->qrtrDelServer, (UINT32)stp->qrtrBadFrames, (UINT32)stp->sawService400,
                   (UINT32)stp->seeResumeTx);
    emit(ctx, buf);
    EmitSlpiServices(emit, ctx, stp);

    /* 7. S3-1: a dryrun's preconditions, or what the real round did with the shared mailbox
     * and the SSC's RPMh column. */
    if (stp->dryRun) {
        (VOID)snprintf(buf, sizeof(gSlpiLine),
                       "[sensor] slpi: dryrun segments=%u/%u smem part=%u 430=%u 478=%u 479=%u\r\n",
                       (UINT32)stp->segmentsPresent,
                       (UINT32)(stp->segmentsPresent + stp->segmentsMissing),
                       (UINT32)stp->smemPartitionOk, (UINT32)stp->smemSmp2pOut,
                       (UINT32)stp->smemGlinkDesc, (UINT32)stp->smemGlinkTx);
        emit(ctx, buf);
    } else {
        (VOID)snprintf(buf, sizeof(gSlpiLine),
                       "[sensor] slpi: qmp shared=%u rpmh voted=%u rc=%d rel=%u/%d lcx=%u lmx=%u\r\n",
                       (UINT32)stp->qmpShared, (UINT32)stp->rpmhVoted, (INT32)stp->rpmhRc,
                       (UINT32)stp->rpmhReleased, (INT32)stp->rpmhReleaseRc, (UINT32)stp->rpmhLcxVote,
                       (UINT32)stp->rpmhLmxVote);
        emit(ctx, buf);
    }

    /* 8. S3-1 Wave 2: the SEE client. The endpoint is the one the name service announced (never
     * a constant), the counters are what the round actually saw, and then one line per channel
     * that either answered a SUID lookup or produced a sample -- a channel with neither is "not
     * on this board", which needs no line. */
    if (stp->seeRan) {
        /* `sns=` is the SEE-level result TLV (0x11) of the last RESP that carried one: a QMI
         * result of 0 with a non-zero sns_result is a refusal, and the first device round could
         * not tell those apart. `cid=` is the real client_id TLV (0x10), not the has-flag. */
        /* `done=` counts SUID_DISCOVERY_DONE (event msg 769): the framework's own "the SUID
         * table is complete" marker, and what libssc waits for before it stops polling. */
        (VOID)snprintf(buf, sizeof(gSlpiLine),
                       "[sensor] slpi: see ep=%u:%u req=%u resp=%u err=%u ind=%u ev=%u errEv=%u"
                       " sns=%u cid=%llu done=%u\r\n",
                       (UINT32)stp->seeNode, (UINT32)stp->seePort, (UINT32)stp->seeReqSent,
                       (UINT32)stp->seeRespRx, (UINT32)stp->seeRespErr, (UINT32)stp->seeIndRx,
                       (UINT32)stp->seeEventRx, (UINT32)stp->seeErrorEvents,
                       (UINT32)stp->seeLastSnsResult, (unsigned long long)stp->seeClientId,
                       (UINT32)stp->seeDiscoveryDone);
        emit(ctx, buf);
        if (stp->seeRc != 0) {
            (VOID)snprintf(buf, sizeof(gSlpiLine), "[sensor] slpi: see rc=%d\r\n", (INT32)stp->seeRc);
            emit(ctx, buf);
        }
        for (UINT32 kind = 0u; kind < DAGU_SLPI_SEE_KINDS; kind++) {
            const DaguSlpiSeeChannel *ch = &stp->see[kind];
            if ((ch->suidCount == 0u) && (ch->sampleCount == 0u)) {
                continue;
            }
            (VOID)snprintf(buf, sizeof(gSlpiLine),
                           "[sensor] slpi: see %s suids=%u id=%08x..%08x n=%u st=%u v=(%d,%d,%d)\r\n",
                           dagu_slpi_see_kind_name(kind), (UINT32)ch->suidCount,
                           (UINT32)(ch->suidLow & 0xFFFFFFFFu),
                           (UINT32)(ch->suidHigh & 0xFFFFFFFFu), (UINT32)ch->sampleCount,
                           (UINT32)ch->lastStatus, (INT32)ch->lastMilli[0],
                           (INT32)ch->lastMilli[1], (INT32)ch->lastMilli[2]);
            emit(ctx, buf);
        }
    }
}

} /* namespace */

/* ---- public API ----------------------------------------------------------- */

VOID dagu_sensor_hub_init(UINT32 activeMask)
{
    if (__atomic_exchange_n(&gInited, 1u, __ATOMIC_ACQ_REL) == 0u) {
        const UINT64 hubBit = DEBUGUTIL_SUB_BIT(SENSOR_HUB);
        DebugUtil::SetMask(TAG_SENSOR, LVL_I, DebugUtil::GetMask(TAG_SENSOR, LVL_I) | hubBit);
        DebugUtil::SetMask(TAG_SENSOR, LVL_W, DebugUtil::GetMask(TAG_SENSOR, LVL_W) | hubBit);
        DebugUtil::SetMask(TAG_SENSOR, LVL_E, DebugUtil::GetMask(TAG_SENSOR, LVL_E) | hubBit);
        DebugUtil::ApplyBootArgs(TAG_SENSOR, MASK_ALL);

        /* Declare the group default *before* the first register: BASIC on, DETAIL off. Doing
         * it here (rather than letting the registry auto-create the group at the first
         * register) makes the "motion counters are silent until asked for" rule explicit and
         * independent of registration order. */
        (VOID)hw_mon_set_mask(kGroup, HW_MON_LVL_BASIC);

        gHallLidHandle = RegisterValue(kNodeHallLid, nullptr, HW_MON_U64, HW_MON_LVL_BASIC);
        gHallTabletHandle = RegisterValue(kNodeHallTablet, nullptr, HW_MON_U64, HW_MON_LVL_BASIC);
        gMotionOrientHandle = RegisterValue(kNodeMotionOrient, nullptr, HW_MON_STR,
                                            HW_MON_LVL_DETAIL);
        gMotionReportsHandle = RegisterValue(kNodeMotionReports, "count", HW_MON_U64,
                                             HW_MON_LVL_DETAIL);

        /* S1-A: the five arbitrated channels, all DETAIL. Registering them in the same
         * one-shot block keeps the "one registration, then publish through handles" rule:
         * a second call would bump every slot generation and invalidate the handles. */
        gAlsLuxHandle = RegisterValue(kNodeAlsLux, "lux", HW_MON_U64, HW_MON_LVL_DETAIL);
        gMagVecHandle = RegisterValue(kNodeMagVec, "nT", HW_MON_STR, HW_MON_LVL_DETAIL);
        gTempSocHandle = RegisterValue(kNodeTempSoc, "mC", HW_MON_I64, HW_MON_LVL_DETAIL);
        gProxNearHandle = RegisterValue(kNodeProxNear, nullptr, HW_MON_U64,
                                        HW_MON_LVL_DETAIL);
        gBaroPaHandle = RegisterValue(kNodeBaroPa, "Pa", HW_MON_U64, HW_MON_LVL_DETAIL);
        /* S3-3: the hardware motion vectors and the SLPI rear ALS, same one-shot block, same
         * DETAIL default. */
        gAccelVecHandle = RegisterValue(kNodeAccelVec, "mg", HW_MON_STR, HW_MON_LVL_DETAIL);
        gGyroVecHandle = RegisterValue(kNodeGyroVec, "mrad/s", HW_MON_STR, HW_MON_LVL_DETAIL);
        gAlsRearLuxHandle = RegisterValue(kNodeAlsRearLux, "lux", HW_MON_U64,
                                          HW_MON_LVL_DETAIL);

        if ((gHallLidHandle == HW_MON_INVALID_HANDLE) ||
            (gHallTabletHandle == HW_MON_INVALID_HANDLE) ||
            (gMotionOrientHandle == HW_MON_INVALID_HANDLE) ||
            (gMotionReportsHandle == HW_MON_INVALID_HANDLE) ||
            (gAlsLuxHandle == HW_MON_INVALID_HANDLE) ||
            (gMagVecHandle == HW_MON_INVALID_HANDLE) ||
            (gTempSocHandle == HW_MON_INVALID_HANDLE) ||
            (gProxNearHandle == HW_MON_INVALID_HANDLE) ||
            (gBaroPaHandle == HW_MON_INVALID_HANDLE) ||
            (gAccelVecHandle == HW_MON_INVALID_HANDLE) ||
            (gGyroVecHandle == HW_MON_INVALID_HANDLE) ||
            (gAlsRearLuxHandle == HW_MON_INVALID_HANDLE)) {
            LOG_WARN(TAG_SENSOR, SENSOR_HUB, "HWMonitor slots unavailable (registry full?)\n");
        }

        /* Seed the five sim slots before anything can read them: DAGU_SRC_AUTO then has a
         * plausible, obviously synthetic value to fall back to on a build with no physical
         * collector (S1-A), and the first real hw sample takes over transparently. Only the
         * sim slots and the modes are touched; the hw slots stay `valid == false` so
         * "no physical data yet" is still tellable from "physical data 0". */
        SeqBegin();
        gSnap.als.sim = dagu_simenv::MakeAlsSample();
        gSnap.compass.sim = dagu_simenv::MakeCompassSample();
        gSnap.temp.sim = dagu_simenv::MakeTempSample();
        gSnap.prox.sim = dagu_simenv::MakeProxSample();
        gSnap.baro.sim = dagu_simenv::MakeBaroSample();

        gSnap.als.mode = DAGU_SRC_AUTO;
        gSnap.compass.mode = DAGU_SRC_AUTO;
        gSnap.temp.mode = DAGU_SRC_AUTO;
        gSnap.prox.mode = DAGU_SRC_AUTO;
        gSnap.baro.mode = DAGU_SRC_AUTO;

        gSnap.als.active = dagu_sensor_select_source((UINT8)DAGU_SRC_AUTO,
                                                     gSnap.als.hw.valid, gSnap.als.sim.valid);
        gSnap.compass.active = dagu_sensor_select_source((UINT8)DAGU_SRC_AUTO,
                                                         gSnap.compass.hw.valid,
                                                         gSnap.compass.sim.valid);
        gSnap.temp.active = dagu_sensor_select_source((UINT8)DAGU_SRC_AUTO,
                                                      gSnap.temp.hw.valid,
                                                      gSnap.temp.sim.valid);
        gSnap.prox.active = dagu_sensor_select_source((UINT8)DAGU_SRC_AUTO,
                                                      gSnap.prox.hw.valid,
                                                      gSnap.prox.sim.valid);
        gSnap.baro.active = dagu_sensor_select_source((UINT8)DAGU_SRC_AUTO,
                                                      gSnap.baro.hw.valid,
                                                      gSnap.baro.sim.valid);
        /* S3-2 Wave 1B: the motion channel starts AUTO with no hardware sample and the synthetic
         * side always available, so the resolved source is SIM from the first instruction. The hw
         * slot stays `valid == false` until a collector publishes, which is what lets the sink
         * tell "no live stream" from "a live stream of zeroes". */
        gSnap.motionHw.mode = DAGU_SRC_AUTO;
        gSnap.motionHw.active = DAGU_ACTIVE_SIM;
        SeqEnd();
    }

    /* OR, never assign: each collector may call this as it installs, and a later call must
     * not drop the mask bits an earlier one already published. */
    SeqBegin();
    gSnap.activeMask |= activeMask;
    SeqEnd();

    LOG_INFO(TAG_SENSOR, SENSOR_HUB,
             "hub up mask=0x%x default=0x%x hwmon=%u/%u/%u/%u als=%u mag=%u temp=%u"
             " prox=%u baro=%u acc=%u gyro=%u rear=%u\n",
             (UINT32)activeMask, (UINT32)DAGU_SENS_DEFAULT, (UINT32)gHallLidHandle,
             (UINT32)gHallTabletHandle, (UINT32)gMotionOrientHandle,
             (UINT32)gMotionReportsHandle, (UINT32)gAlsLuxHandle, (UINT32)gMagVecHandle,
             (UINT32)gTempSocHandle, (UINT32)gProxNearHandle, (UINT32)gBaroPaHandle,
             (UINT32)gAccelVecHandle, (UINT32)gGyroVecHandle, (UINT32)gAlsRearLuxHandle);
}

VOID dagu_sensor_hub_update_hall(const DaguHallSample *s)
{
    if (s == nullptr) {
        LOG_WARN(TAG_SENSOR, SENSOR_HUB, "hall update: null sample dropped\n");
        return;
    }

    BOOL lidChanged;
    BOOL tabletChanged;
    SeqBegin();
    lidChanged = (!gSnap.hall.valid) || (gSnap.hall.lidClosed != s->lidClosed);
    tabletChanged = (!gSnap.hall.valid) || (gSnap.hall.tabletMode != s->tabletMode);
    gSnap.hall = *s;
    gSnap.pollCount = gSnap.pollCount + 1u;
    SeqEnd();

    /* Publish after the snapshot is consistent, and only when the value can have changed:
     * the first sample (boot state) and every settled transition -- never the 100 Hz idle
     * poll, because a publish is a SeqLock commit and the consumers only care about edges. */
    if (lidChanged) {
        PublishBool(gHallLidHandle, s->lidClosed);
    }
    if (tabletChanged) {
        PublishBool(gHallTabletHandle, s->tabletMode);
    }

    /* Settled transitions only (the collector's 3-sample debounce already ran), so these are
     * human-scale events and belong at INFO: the first line after boot is the boot state. */
    if (lidChanged) {
        LOG_INFO(TAG_SENSOR, SENSOR_HUB, "lid %s raw=%u\n",
                 s->lidClosed ? "closed" : "open", (UINT32)s->rawLid);
    }
    if (tabletChanged) {
        LOG_INFO(TAG_SENSOR, SENSOR_HUB, "tablet %s raw=%u\n",
                 s->tabletMode ? "on" : "off", (UINT32)s->rawTablet);
    }

    LOG_VERBOSE(TAG_SENSOR, SENSOR_HUB, "hall lid=%u tablet=%u raw=%u/%u ovr=%u polls=%u\n",
                (UINT32)s->lidClosed, (UINT32)s->tabletMode, (UINT32)s->rawLid,
                (UINT32)s->rawTablet, (UINT32)s->overrideMode,
                (UINT32)__atomic_load_n(&gSnap.pollCount, __ATOMIC_RELAXED));
}

VOID dagu_sensor_hub_update_motion(const DaguMotionStatus *s)
{
    if (s == nullptr) {
        return;
    }

    /* Explicit level gate instead of leaning on publish's own mask check: both nodes are
     * DETAIL, and "off by default" means the call cooperates by doing nothing at all (no
     * handle load cost beyond these two) while the level is closed. */
    const HwMonHandle orient = __atomic_load_n(&gMotionOrientHandle, __ATOMIC_RELAXED);
    if (hw_mon_handle_enabled(orient)) {
        (VOID)hw_mon_publish_str(orient, dagu_motion_orient_name(s->orient));
    }

    const HwMonHandle reports = __atomic_load_n(&gMotionReportsHandle, __ATOMIC_RELAXED);
    if (hw_mon_handle_enabled(reports)) {
        (VOID)hw_mon_publish_u64(reports, (UINT64)s->reports);
    }
}

/* ---- S1-A: arbitrated channel writers and getters ------------------------ */

/* `_hw` is the physical collector's door: it stores into the hw slot and republishes, but it
 * never changes the mode. A collector that appears mid-boot therefore takes over an AUTO
 * channel on its first valid sample (hw wins over sim), while an operator-forced SIM stays
 * forced -- the two intents do not fight, which is the whole point of AUTO being a mode
 * rather than a heuristic. */
VOID dagu_sensor_hub_update_als_hw(const DaguAlsSample *s)
{
    if (s == nullptr) {
        return;
    }
    StoreInSlot(&gSnap.als, &gSnap.als.hw, s, DAGU_SENS_ALS);
    PublishAlsNode();
}

/* `_sim` is the simulation door: DaguSimEnv.h seeding at init and the `sensor.*` console.
 * Same store path, so the two sources are indistinguishable to every reader. */
VOID dagu_sensor_hub_update_als_sim(const DaguAlsSample *s)
{
    if (s == nullptr) {
        return;
    }
    StoreInSlot(&gSnap.als, &gSnap.als.sim, s, DAGU_SENS_ALS);
    PublishAlsNode();
}

VOID dagu_sensor_hub_update_compass_hw(const DaguCompassSample *s)
{
    if (s == nullptr) {
        return;
    }
    StoreInSlot(&gSnap.compass, &gSnap.compass.hw, s, DAGU_SENS_COMPASS);
    PublishCompassNode();
}

VOID dagu_sensor_hub_update_compass_sim(const DaguCompassSample *s)
{
    if (s == nullptr) {
        return;
    }
    StoreInSlot(&gSnap.compass, &gSnap.compass.sim, s, DAGU_SENS_COMPASS);
    PublishCompassNode();
}

VOID dagu_sensor_hub_update_temp_hw(const DaguTempSample *s)
{
    if (s == nullptr) {
        return;
    }
    StoreInSlot(&gSnap.temp, &gSnap.temp.hw, s, DAGU_SENS_TEMP);
    PublishTempNode();
}

VOID dagu_sensor_hub_update_temp_sim(const DaguTempSample *s)
{
    if (s == nullptr) {
        return;
    }
    StoreInSlot(&gSnap.temp, &gSnap.temp.sim, s, DAGU_SENS_TEMP);
    PublishTempNode();
}

VOID dagu_sensor_hub_update_prox_hw(const DaguProxSample *s)
{
    if (s == nullptr) {
        return;
    }
    StoreInSlot(&gSnap.prox, &gSnap.prox.hw, s, DAGU_SENS_PROX);
    PublishProxNode();
}

VOID dagu_sensor_hub_update_prox_sim(const DaguProxSample *s)
{
    if (s == nullptr) {
        return;
    }
    StoreInSlot(&gSnap.prox, &gSnap.prox.sim, s, DAGU_SENS_PROX);
    PublishProxNode();
}

VOID dagu_sensor_hub_update_baro_hw(const DaguBaroSample *s)
{
    if (s == nullptr) {
        return;
    }
    StoreInSlot(&gSnap.baro, &gSnap.baro.hw, s, DAGU_SENS_BARO);
    PublishBaroNode();
}

VOID dagu_sensor_hub_update_baro_sim(const DaguBaroSample *s)
{
    if (s == nullptr) {
        return;
    }
    StoreInSlot(&gSnap.baro, &gSnap.baro.sim, s, DAGU_SENS_BARO);
    PublishBaroNode();
}

/* S3-2 Wave 1B: the physical motion collector's door. It follows StoreInSlot's contract -- one
 * seqlock section, hub-stamped `seq`, resolved source refreshed -- but with the synthetic side
 * always valid, because that side is the HID driver's orient table rather than a sample slot.
 *
 * S3-3: while the resolved source is DAGU_ACTIVE_HW it now also republishes the raw vector pair
 * `sensor.accel.vec` / `sensor.gyro.vec`. The resolved source is captured inside the seqlock
 * section instead of re-read afterwards, so the publish decision and the sample it publishes come
 * from one consistent store. The two persona nodes (`sensor.motion.orient` / `.reports`) stay the
 * HID driver's own state and are not touched here. */
VOID dagu_sensor_hub_update_motion_hw(const DaguMotionHwSample *s)
{
    if (s == nullptr) {
        return;
    }

    SeqBegin();
    const UINT32 seq = gSnap.motionHw.hw.seq + 1u;
    gSnap.motionHw.hw = *s;
    gSnap.motionHw.hw.seq = seq;
    const DaguSensorActiveSource active = dagu_sensor_select_source((UINT8)gSnap.motionHw.mode,
                                                                   gSnap.motionHw.hw.valid, true);
    gSnap.motionHw.active = active;
    SeqEnd();

    /* Outside the seqlock: the publish is wait-free and must not lengthen the writer's critical
     * section (a reader retry is what a longer section costs). */
    if (active == DAGU_ACTIVE_HW) {
        PublishMotionVecNodes(s);
    }
}

BOOL dagu_sensor_hub_get_effective_motion_hw(DaguMotionHwSample *out,
                                             DaguSensorActiveSource *srcOut)
{
    if (out == nullptr) {
        /* No destination means no answer: report NONE so a null-`out` caller still sees "there is
         * nothing to act on", and touch no memory it did not provide. */
        if (srcOut != nullptr) {
            *srcOut = DAGU_ACTIVE_NONE;
        }
        return false;
    }

    /* Copy hw + mode under the seqlock, then resolve outside it: the arbitration is a pure
     * function of those two values (the synthetic side is always valid), so the getter, the
     * snapshot and `sensor.status` can never disagree. */
    DaguMotionHwSample hw{};
    UINT8 mode = (UINT8)DAGU_SRC_AUTO;
    for (;;) {
        const UINT32 start = SeqReadBegin();
        CopyFields(&hw, &gSnap.motionHw.hw);
        mode = (UINT8)gSnap.motionHw.mode;
        if (!SeqReadMoved(start)) {
            break;
        }
    }

    DaguSensorActiveSource active = DAGU_ACTIVE_NONE;
    switch (mode) {
    case (UINT8)DAGU_SRC_OFF:
        active = DAGU_ACTIVE_NONE;
        break;
    case (UINT8)DAGU_SRC_SIM:
        /* The synthetic source is the sink's own orient table: nothing to copy, but the caller
         * must still learn which side won so it can pick that table. */
        active = DAGU_ACTIVE_SIM;
        break;
    case (UINT8)DAGU_SRC_HW:
        active = (hw.valid != false) ? DAGU_ACTIVE_HW : DAGU_ACTIVE_NONE;
        break;
    default: /* DAGU_SRC_AUTO and any unknown byte */
        active = (hw.valid != false) ? DAGU_ACTIVE_HW : DAGU_ACTIVE_SIM;
        break;
    }

    if (srcOut != nullptr) {
        *srcOut = active;
    }
    if ((active == DAGU_ACTIVE_HW) && (hw.valid != false)) {
        *out = hw;
        return true;
    }

    *out = DaguMotionHwSample{};
    return false;
}

/* S3-3: the SLPI rear (world-facing) ALS door. Plain writer, no arbitration -- see the header for
 * why this channel has neither a `sim` slot nor a mode: nothing on this board can synthesise the
 * rear part, so "no stream yet" must stay `valid == false` rather than become a bench value. */
VOID dagu_sensor_hub_update_rear_als_hw(const DaguAlsSample *s)
{
    if (s == nullptr) {
        return;
    }

    SeqBegin();
    const UINT32 seq = gSnap.rearAls.seq + 1u;
    gSnap.rearAls = *s;
    gSnap.rearAls.seq = seq;
    SeqEnd();

    /* Outside the seqlock (same reason as the motion pair): the publish is wait-free. */
    PublishRearAlsNode(s);
}

VOID dagu_sensor_hub_set_source(DaguSensorKind kind, DaguSensorSourceMode mode)
{
    /* Normalise once, then store: an out-of-range byte from a scripted console becomes AUTO
     * rather than a channel that silently never reports. */
    DaguSensorSourceMode resolved = DAGU_SRC_AUTO;
    switch (mode) {
    case DAGU_SRC_AUTO:
    case DAGU_SRC_HW:
    case DAGU_SRC_SIM:
    case DAGU_SRC_OFF:
        resolved = mode;
        break;
    default:
        resolved = DAGU_SRC_AUTO;
        break;
    }

    /* The mode change is a state change like any other: republish the channel so a DETAIL
     * consumer sees `off` take effect at once instead of at the next sample. */
    switch (kind) {
    case DAGU_SENSOR_KIND_ALS:
        StoreMode(&gSnap.als, resolved);
        PublishAlsNode();
        break;
    case DAGU_SENSOR_KIND_COMPASS:
        StoreMode(&gSnap.compass, resolved);
        PublishCompassNode();
        break;
    case DAGU_SENSOR_KIND_TEMP:
        StoreMode(&gSnap.temp, resolved);
        PublishTempNode();
        break;
    case DAGU_SENSOR_KIND_PROX:
        StoreMode(&gSnap.prox, resolved);
        PublishProxNode();
        break;
    case DAGU_SENSOR_KIND_BARO:
        StoreMode(&gSnap.baro, resolved);
        PublishBaroNode();
        break;
    case DAGU_SENSOR_KIND_MOTION:
        {
            /* No sim slot to republish: only the mode and the resolved source move, and the sink's
             * very next tick reads them through the getter. The synthetic side counts as valid,
             * which is why AUTO/SIM both resolve to SIM while no collector has published. */
            SeqBegin();
            gSnap.motionHw.mode = resolved;
            gSnap.motionHw.active = dagu_sensor_select_source((UINT8)resolved,
                                                              gSnap.motionHw.hw.valid, true);
            SeqEnd();

            /* S3-3: `sensor.src motion hw` has to show the live vector at once, not at the next
             * 40 ms sample. The getter is the copy that also re-checks the resolution, so the
             * publish happens only when the channel really is serving the hardware slot. */
            DaguMotionHwSample hwSample{};
            DaguSensorActiveSource mactive = DAGU_ACTIVE_NONE;
            if (dagu_sensor_hub_get_effective_motion_hw(&hwSample, &mactive) &&
                (mactive == DAGU_ACTIVE_HW)) {
                PublishMotionVecNodes(&hwSample);
            }
        }
        break;
    default:
        LOG_WARN(TAG_SENSOR, SENSOR_HUB, "set_source: unknown kind %u ignored\n",
                 (UINT32)kind);
        return;
    }

    LOG_INFO(TAG_SENSOR, SENSOR_HUB, "src %s=%s\n", KindName(kind), SourceModeName(resolved));
}

BOOL dagu_sensor_hub_get_effective_als(DaguAlsSample *out, DaguSensorActiveSource *srcOut)
{
    return ResolveChannel(&gSnap.als, out, srcOut);
}

BOOL dagu_sensor_hub_get_effective_compass(DaguCompassSample *out,
                                           DaguSensorActiveSource *srcOut)
{
    return ResolveChannel(&gSnap.compass, out, srcOut);
}

BOOL dagu_sensor_hub_get_effective_temp(DaguTempSample *out, DaguSensorActiveSource *srcOut)
{
    return ResolveChannel(&gSnap.temp, out, srcOut);
}

BOOL dagu_sensor_hub_get_effective_prox(DaguProxSample *out, DaguSensorActiveSource *srcOut)
{
    return ResolveChannel(&gSnap.prox, out, srcOut);
}

BOOL dagu_sensor_hub_get_effective_baro(DaguBaroSample *out, DaguSensorActiveSource *srcOut)
{
    return ResolveChannel(&gSnap.baro, out, srcOut);
}

VOID dagu_sensor_hub_snapshot(DaguSensorSnapshot *out)
{
    if (out == nullptr) {
        return;
    }

    for (;;) {
        const UINT32 start = SeqReadBegin();
        CopySnapshot(out, &gSnap);
        if (!SeqReadMoved(start)) {
            return;
        }
    }
}

extern "C" BOOL dagu_sensors_handle_command(const CHAR8 *cmd,
                                            VOID (*emit)(VOID *ctx, const CHAR8 *str),
                                            VOID *ctx)
{
    if ((cmd == nullptr) || (emit == nullptr)) {
        return false;
    }

    const CHAR8 *cursor = cmd;
    CHAR8 token[32];
    if (!NextToken(&cursor, token, sizeof(token))) {
        return false;
    }
    if (!IsSensorPrefix(token)) {
        return false;
    }

    if (StrEqNoCase(token, "sensor.status")) {
        /* `sensor.status all` is the bench form: every S1-A channel even when the boot mask
         * did not enable it. Plain `sensor.status` follows the mask, so the committed
         * `dagu-sensors=15` output is unchanged. */
        CHAR8 arg[16];
        const BOOL all = NextToken(&cursor, arg, sizeof(arg)) && StrEqNoCase(arg, "all");
        EmitStatus(emit, ctx, all);
        return true;
    }

    if (StrEqNoCase(token, "sensor.slpi")) {
        /* S3-1: the SLPI/SSC cease-loss probe.
         *   `sensor.slpi`         prints the recorded state (and running=1 while a round is in
         *                         flight); it never starts one.
         *   `sensor.slpi dryrun`  starts the zero-risk precondition half on a kernel thread:
         *                         map + image/slpi.mdt + every slpi.bNN + the SMEM partition
         *                         items + the RPMh lcx/lmx query/vote/release. It never issues
         *                         PAS_INIT_IMAGE / PAS_MEM_SETUP / PAS_AUTH_AND_RESET, so it
         *                         cannot reset the sensor DSP.
         *   `sensor.slpi run`     starts one full round on a kernel thread.
         *   `sensor.slpi see`     S3-1 Wave 2: starts one SEE round -- the SUID lookup of the
         *                         six physical sensors followed by a 2.5 s trial capture -- on a
         *                         kernel thread. It boots/reuses the SLPI exactly like `run` and
         *                         deletes every client it opened before it returns.
         *   `sensor.slpi fastrpc` S3-FastRPC Wave 1B: starts the asynchronous FastRPC engine --
         *                         the three compute-SID bypasses, the DMA pool, the second GLINK
         *                         channel, INIT_ATTACH_SNS + the default-listener registration,
         *                         and then the resident next2 reverse loop that serves the sensor
         *                         PD's files out of DaguSlpiHexFs. Returns at once; the engine
         *                         runs on its own thread for the rest of the boot.
         *   `sensor.slpi live` (or `start`) starts the S3-2 live sensor stream through the
         *                         `dagu_slpi_live_*` weak hooks; `sensor.slpi stop` stops it.
         *                         Both return at once and answer with the hook's rc (-19 = this
         *                         build has no live engine), and the bare status line carries
         *                         `live=1` while the stream is up.
         * Every form returns to the console immediately -- a round is up to ~15 s and this
         * callback runs on the USB CDC/usbmux path, which must never block that long. */
        CHAR8 arg[16];
        const BOOL hasArg = NextToken(&cursor, arg, sizeof(arg));
        BOOL dryRun = 0;
        BOOL see = 0;
        if (hasArg) {
            if (StrEqNoCase(arg, "dryrun")) {
                dryRun = 1;
            } else if (StrEqNoCase(arg, "see")) {
                see = 1;
            } else if (StrEqNoCase(arg, "fastrpc")) {
                {
                    const INT32 frc = dagu_slpi_fastrpc_start();
                    if (frc == DaguSlpiOk) {
                        emit(ctx, "[sensor] slpi: async FastRPC started (watch klog or run "
                                  "'sensor.slpi')\r\n");
                    } else if (frc == DaguSlpiBusy) {
                        emit(ctx, "[sensor] slpi: fastrpc busy, the engine is already running\r\n");
                    } else {
                        CHAR8 fbuf[96];
                        (VOID)snprintf(fbuf, sizeof(fbuf),
                                       "[sensor] slpi: fastrpc start rc=%d\r\n", (INT32)frc);
                        emit(ctx, fbuf);
                    }
                }
                return true;
            } else if (StrEqNoCase(arg, "live") || StrEqNoCase(arg, "start")) {
                /* S3-2 Wave 1B: the live SLPI sensor stream (the resident SEE/QRTR subscription
                 * that keeps feeding the motion channel). `start` is the spelling an operator
                 * reaches for; both land on the same weak hook, and the rc says whether the
                 * engine exists in this build (-19 = no live engine linked). */
                const INT32 lrc = (dagu_slpi_live_start != nullptr) ? dagu_slpi_live_start()
                                                                    : DaguSlpiNoKernel;
                if (lrc == DaguSlpiOk) {
                    emit(ctx, "[sensor] slpi: live stream started (sensor.slpi to watch)\r\n");
                } else if (lrc == DaguSlpiBusy) {
                    emit(ctx, "[sensor] slpi: live stream already running\r\n");
                } else {
                    CHAR8 lbuf[96];
                    (VOID)snprintf(lbuf, sizeof(lbuf),
                                   "[sensor] slpi: live start rc=%d\r\n", (INT32)lrc);
                    emit(ctx, lbuf);
                }
                return true;
            } else if (StrEqNoCase(arg, "stop")) {
                const INT32 lrc = (dagu_slpi_live_stop != nullptr) ? dagu_slpi_live_stop()
                                                                   : DaguSlpiNoKernel;
                if (lrc == DaguSlpiOk) {
                    emit(ctx, "[sensor] slpi: live stream stopped\r\n");
                } else {
                    CHAR8 lbuf[96];
                    (VOID)snprintf(lbuf, sizeof(lbuf),
                                   "[sensor] slpi: live stop rc=%d\r\n", (INT32)lrc);
                    emit(ctx, lbuf);
                }
                return true;
            } else if (!StrEqNoCase(arg, "run")) {
                emit(ctx, "[sensor] usage: sensor.slpi [run|dryrun|see|fastrpc|live|stop]\r\n");
                return true;
            }
        }
        if (dagu_slpi_get_state == nullptr) {
            emit(ctx, "[sensor] slpi probe not loaded\r\n");
            return true;
        }
        if (hasArg) {
            CHAR8 buf[96];
            const INT32 rc = see ? dagu_slpi_probe_see_async() : dagu_slpi_probe_run_async(dryRun);
            if (rc == DaguSlpiOk) {
                emit(ctx, see
                             ? "[sensor] slpi: async SEE probe started (watch klog or run "
                               "'sensor.slpi')\r\n"
                             : "[sensor] slpi: async probe started (watch klog or run "
                               "'sensor.slpi')\r\n");
            } else if (rc == DaguSlpiBusy) {
                emit(ctx, "[sensor] slpi: busy, a round is already running\r\n");
            } else {
                (VOID)snprintf(buf, sizeof(buf), "[sensor] slpi: async start rc=%d\r\n", (INT32)rc);
                emit(ctx, buf);
            }
            return true;
        }
        EmitSlpiStatus(emit, ctx);
        return true;
    }

    if (StrEqNoCase(token, "sensor.help")) {
        emit(ctx,
             "[sensor] commands: sensor.status [all] | sensor.lid <open|close|auto> |"
             " sensor.orient <p|ll|lr|ud> | sensor.orient raw <x> <y> <z> |"
             " sensor.motion <on|off> | sensor.motion ts <0|1|2> |"
             " sensor.slpi [run|dryrun|see|fastrpc|live|stop] |"
             " sensor.help"
             " (battery: battery.status)\r\n");
        emit(ctx,
             "[sensor] inject: sensor.src <als|mag|temp|prox|baro|motion> <auto|hw|sim|off> |"
             " sensor.als <lux> [cct] | sensor.mag <x_uT> <y_uT> <z_uT> |"
             " sensor.temp <mC> | sensor.prox <0|1> [dist_mm] | sensor.baro <pa>\r\n");
        return true;
    }

    if (StrEqNoCase(token, "sensor.lid")) {
        CHAR8 arg[16];
        if (!NextToken(&cursor, arg, sizeof(arg))) {
            emit(ctx, "[sensor] usage: sensor.lid <open|close|auto>\r\n");
            return true;
        }

        UINT8 mode = 0u; /* auto */
        if (StrEqNoCase(arg, "open") || StrEqNoCase(arg, "1")) {
            mode = 1u;
        } else if (StrEqNoCase(arg, "close") || StrEqNoCase(arg, "2")) {
            mode = 2u;
        } else if (!StrEqNoCase(arg, "auto") && !StrEqNoCase(arg, "0")) {
            emit(ctx, "[sensor] invalid lid state (expected open|close|auto)\r\n");
            return true;
        }

        if (dagu_hall_set_override == nullptr) {
            emit(ctx, "[sensor] hall driver not loaded, override not applied\r\n");
            return true;
        }
        dagu_hall_set_override(mode);

        CHAR8 buf[64];
        (VOID)snprintf(buf, sizeof(buf), "[sensor] lid override=%u (%s)\r\n",
                       (UINT32)mode, LidModeName(mode));
        emit(ctx, buf);
        return true;
    }

    if (StrEqNoCase(token, "sensor.orient")) {
        CHAR8 arg[16];
        if (!NextToken(&cursor, arg, sizeof(arg))) {
            emit(ctx, "[sensor] usage: sensor.orient <p|ll|lr|ud|raw X Y Z>\r\n");
            return true;
        }

        CHAR8 buf[80];

        /* `raw` bypasses the four buckets: the bench supplies a literal gravity vector, e.g.
         * to replay a dump captured elsewhere or to park the pointer at a known spot. */
        if (StrEqNoCase(arg, "raw")) {
            CHAR8 xs[12];
            CHAR8 ys[12];
            CHAR8 zs[12];
            INT16 x = 0;
            INT16 y = 0;
            INT16 z = 0;
            if (!NextToken(&cursor, xs, sizeof(xs)) || !NextToken(&cursor, ys, sizeof(ys)) ||
                !NextToken(&cursor, zs, sizeof(zs)) ||
                !ParseInt16(xs, &x) || !ParseInt16(ys, &y) || !ParseInt16(zs, &z)) {
                emit(ctx, "[sensor] usage: sensor.orient raw <x> <y> <z> (signed INT16)\r\n");
                return true;
            }
            if (dagu_sensor_motion_set_raw == nullptr) {
                emit(ctx, "[sensor] motion driver not loaded, raw vector not applied\r\n");
                return true;
            }
            dagu_sensor_motion_set_raw(x, y, z);
            RefreshMotionNodes();
            (VOID)snprintf(buf, sizeof(buf), "[sensor] orient=%s gv=(%d,%d,%d)\r\n",
                           dagu_motion_orient_name(DAGU_ORIENT_CUSTOM),
                           (INT32)x, (INT32)y, (INT32)z);
            emit(ctx, buf);
            return true;
        }

        UINT8 orient = DAGU_ORIENT_PORTRAIT;
        if (StrEqNoCase(arg, "p") || StrEqNoCase(arg, "portrait") || StrEqNoCase(arg, "0")) {
            orient = DAGU_ORIENT_PORTRAIT;
        } else if (StrEqNoCase(arg, "ll") || StrEqNoCase(arg, "left") || StrEqNoCase(arg, "1")) {
            orient = DAGU_ORIENT_LANDSCAPE_LEFT;
        } else if (StrEqNoCase(arg, "lr") || StrEqNoCase(arg, "right") || StrEqNoCase(arg, "2")) {
            orient = DAGU_ORIENT_LANDSCAPE_RIGHT;
        } else if (StrEqNoCase(arg, "ud") || StrEqNoCase(arg, "upside") || StrEqNoCase(arg, "3")) {
            orient = DAGU_ORIENT_UPSIDE_DOWN;
        } else {
            emit(ctx, "[sensor] invalid orient (expected p|ll|lr|ud|raw X Y Z)\r\n");
            return true;
        }

        if (dagu_sensor_motion_set_orient == nullptr) {
            emit(ctx, "[sensor] motion driver not loaded, orient not applied\r\n");
            return true;
        }
        dagu_sensor_motion_set_orient(orient);
        RefreshMotionNodes();

        /* Echo the vector the driver will publish, straight from the pure helper: it proves
         * the console and the HID path agree on the mapping without waiting for a report. */
        const DaguMotionVec3 gv = dagu_motion_gravity_for_orient(orient);
        (VOID)snprintf(buf, sizeof(buf), "[sensor] orient=%s gv=(%d,%d,%d)\r\n",
                       dagu_motion_orient_name(orient),
                       (INT32)gv.x, (INT32)gv.y, (INT32)gv.z);
        emit(ctx, buf);
        return true;
    }

    if (StrEqNoCase(token, "sensor.motion")) {
        CHAR8 arg[16];
        if (!NextToken(&cursor, arg, sizeof(arg))) {
            emit(ctx, "[sensor] usage: sensor.motion <on|off> | sensor.motion ts <0|1|2>\r\n");
            return true;
        }

        CHAR8 buf[96];

        if (StrEqNoCase(arg, "ts")) {
            CHAR8 modeArg[8];
            INT16 parsed = 0;
            if (!NextToken(&cursor, modeArg, sizeof(modeArg)) ||
                !ParseInt16(modeArg, &parsed) || (parsed < 0) || (parsed > 2)) {
                emit(ctx, "[sensor] usage: sensor.motion ts <0|1|2>\r\n");
                return true;
            }
            const UINT8 tsMode = (UINT8)parsed;
            if (dagu_sensor_motion_set_ts_mode == nullptr) {
                emit(ctx, "[sensor] motion driver not loaded, ts mode not applied\r\n");
                return true;
            }
            dagu_sensor_motion_set_ts_mode(tsMode);

            /* Print the usage the mode maps to (0 = no timestamp field at all), so the
             * descriptor side can be checked against the report side from one console line. */
            (VOID)snprintf(buf, sizeof(buf), "[sensor] motion ts=%u usage=0x%x/%u\r\n",
                           (UINT32)tsMode, (UINT32)DAGU_MOTION_TS_USAGE_PAGE,
                           (UINT32)dagu_motion_ts_usage_for_mode(tsMode));
            emit(ctx, buf);
            return true;
        }

        BOOL enable;
        if (StrEqNoCase(arg, "on") || StrEqNoCase(arg, "1")) {
            enable = true;
        } else if (StrEqNoCase(arg, "off") || StrEqNoCase(arg, "0")) {
            enable = false;
        } else {
            emit(ctx, "[sensor] invalid motion state (expected on|off|ts 0|1|2)\r\n");
            return true;
        }

        if (dagu_sensor_motion_set_enabled == nullptr) {
            emit(ctx, "[sensor] motion driver not loaded, state not applied\r\n");
            return true;
        }
        dagu_sensor_motion_set_enabled(enable);
        (VOID)snprintf(buf, sizeof(buf), "[sensor] motion enabled=%u\r\n", (UINT32)enable);
        emit(ctx, buf);
        return true;
    }

    /* ---- S1-A console injection -------------------------------------------
     *
     * These are the bench's hands on the simulated source. Each one writes the sim slot and
     * then forces that channel to DAGU_SRC_SIM (design 3.2), so an injection beats a live
     * physical sample immediately instead of disappearing into a slot AUTO would ignore; the
     * operator returns to the hardware with `sensor.src <kind> auto`. Every value printed is
     * the *clamped* one that was stored, so a range complaint can be seen in the answer
     * rather than inferred from a later status line. */
    if (StrEqNoCase(token, "sensor.src")) {
        CHAR8 kindArg[16];
        CHAR8 modeArg[16];
        DaguSensorKind kind = DAGU_SENSOR_KIND_ALS;
        DaguSensorSourceMode mode = DAGU_SRC_AUTO;
        if (!NextToken(&cursor, kindArg, sizeof(kindArg)) ||
            !NextToken(&cursor, modeArg, sizeof(modeArg)) ||
            !ParseKindName(kindArg, &kind) || !ParseSourceName(modeArg, &mode)) {
            emit(ctx, "[sensor] usage: sensor.src <als|mag|temp|prox|baro|motion>"
                      " <auto|hw|sim|off>\r\n");
            return true;
        }

        dagu_sensor_hub_set_source(kind, mode);
        CHAR8 buf[80];
        (VOID)snprintf(buf, sizeof(buf), "[sensor] src %s=%s\r\n", KindName(kind),
                       SourceModeName(mode));
        emit(ctx, buf);
        return true;
    }

    if (StrEqNoCase(token, "sensor.als")) {
        CHAR8 luxArg[16];
        CHAR8 cctArg[16];
        UINT32 lux = 0u;
        /* Omitted colour temperature keeps whatever is currently in effect instead of
         * snapping back to the seed: the S1-B sweep is `sensor.als 10 2700` followed by
         * `sensor.als 5000`, and the second call must not retarget the white point. */
        UINT32 cct = dagu_simenv::kAlsCctKelvin;
        {
            DaguAlsSample current{};
            DaguSensorActiveSource currentSrc = DAGU_ACTIVE_NONE;
            if (dagu_sensor_hub_get_effective_als(&current, &currentSrc)) {
                cct = current.cctKelvin;
            }
        }
        if (!NextToken(&cursor, luxArg, sizeof(luxArg)) || !ParseUInt32(luxArg, &lux)) {
            emit(ctx, "[sensor] usage: sensor.als <lux> [cct_kelvin]\r\n");
            return true;
        }
        if (NextToken(&cursor, cctArg, sizeof(cctArg)) && !ParseUInt32(cctArg, &cct)) {
            emit(ctx, "[sensor] usage: sensor.als <lux> [cct_kelvin]\r\n");
            return true;
        }

        DaguAlsSample s = dagu_simenv::MakeAlsSample();
        s.lux = dagu_simenv::ClampAlsLux(lux);
        s.cctKelvin = dagu_simenv::ClampAlsCct(cct);
        dagu_sensor_hub_update_als_sim(&s);
        dagu_sensor_hub_set_source(DAGU_SENSOR_KIND_ALS, DAGU_SRC_SIM);

        CHAR8 buf[96];
        (VOID)snprintf(buf, sizeof(buf), "[sensor] als lux=%u cct=%u src=sim\r\n",
                       (UINT32)s.lux, (UINT32)s.cctKelvin);
        emit(ctx, buf);
        return true;
    }

    if (StrEqNoCase(token, "sensor.mag")) {
        CHAR8 xs[16];
        CHAR8 ys[16];
        CHAR8 zs[16];
        INT32 x = 0;
        INT32 y = 0;
        INT32 z = 0;
        if (!NextToken(&cursor, xs, sizeof(xs)) || !NextToken(&cursor, ys, sizeof(ys)) ||
            !NextToken(&cursor, zs, sizeof(zs)) || !ParseInt32(xs, &x) ||
            !ParseInt32(ys, &y) || !ParseInt32(zs, &z)) {
            emit(ctx, "[sensor] usage: sensor.mag <x_uT> <y_uT> <z_uT> (signed INT32)\r\n");
            return true;
        }

        DaguCompassSample s = dagu_simenv::MakeCompassSample();
        s.xMilliUT = MicroTeslaToMilliUT(x);
        s.yMilliUT = MicroTeslaToMilliUT(y);
        s.zMilliUT = MicroTeslaToMilliUT(z);
        dagu_sensor_hub_update_compass_sim(&s);
        dagu_sensor_hub_set_source(DAGU_SENSOR_KIND_COMPASS, DAGU_SRC_SIM);

        CHAR8 buf[128];
        (VOID)snprintf(buf, sizeof(buf), "[sensor] mag x=%d y=%d z=%d nT src=sim\r\n",
                       (INT32)s.xMilliUT, (INT32)s.yMilliUT, (INT32)s.zMilliUT);
        emit(ctx, buf);
        return true;
    }

    if (StrEqNoCase(token, "sensor.temp")) {
        CHAR8 mCArg[16];
        INT32 milliC = 0;
        if (!NextToken(&cursor, mCArg, sizeof(mCArg)) || !ParseInt32(mCArg, &milliC)) {
            emit(ctx, "[sensor] usage: sensor.temp <milli_degC> (e.g. 32000 = 32.000 C)\r\n");
            return true;
        }

        DaguTempSample s = dagu_simenv::MakeTempSample();
        s.milliC = dagu_simenv::ClampTempMilliC(milliC);
        dagu_sensor_hub_update_temp_sim(&s);
        dagu_sensor_hub_set_source(DAGU_SENSOR_KIND_TEMP, DAGU_SRC_SIM);

        CHAR8 buf[96];
        (VOID)snprintf(buf, sizeof(buf), "[sensor] temp mC=%d src=sim\r\n", (INT32)s.milliC);
        emit(ctx, buf);
        return true;
    }

    if (StrEqNoCase(token, "sensor.prox")) {
        CHAR8 nearArg[8];
        CHAR8 distArg[16];
        INT32 nearState = 0;
        UINT32 dist = dagu_simenv::kProxDistMm;
        if (!NextToken(&cursor, nearArg, sizeof(nearArg)) ||
            !ParseInt32(nearArg, &nearState) || ((nearState != 0) && (nearState != 1))) {
            emit(ctx, "[sensor] usage: sensor.prox <0|1> [dist_mm]\r\n");
            return true;
        }
        if (NextToken(&cursor, distArg, sizeof(distArg)) && !ParseUInt32(distArg, &dist)) {
            emit(ctx, "[sensor] usage: sensor.prox <0|1> [dist_mm]\r\n");
            return true;
        }

        DaguProxSample s = dagu_simenv::MakeProxSample();
        s.near = (nearState != 0);
        s.distMm = dagu_simenv::ClampProxDistMm(dist);
        dagu_sensor_hub_update_prox_sim(&s);
        dagu_sensor_hub_set_source(DAGU_SENSOR_KIND_PROX, DAGU_SRC_SIM);

        CHAR8 buf[96];
        (VOID)snprintf(buf, sizeof(buf), "[sensor] prox near=%u dist=%umm src=sim\r\n",
                       (UINT32)s.near, (UINT32)s.distMm);
        emit(ctx, buf);
        return true;
    }

    if (StrEqNoCase(token, "sensor.baro")) {
        CHAR8 paArg[16];
        UINT32 pascal = 0u;
        if (!NextToken(&cursor, paArg, sizeof(paArg)) || !ParseUInt32(paArg, &pascal)) {
            emit(ctx, "[sensor] usage: sensor.baro <pascal> (e.g. 101325 = 1013.25 hPa)\r\n");
            return true;
        }

        DaguBaroSample s = dagu_simenv::MakeBaroSample();
        s.pascal = dagu_simenv::ClampBaroPascal(pascal);
        dagu_sensor_hub_update_baro_sim(&s);
        dagu_sensor_hub_set_source(DAGU_SENSOR_KIND_BARO, DAGU_SRC_SIM);

        CHAR8 buf[112];
        (VOID)snprintf(buf, sizeof(buf), "[sensor] baro pa=%u t=%dmC src=sim\r\n",
                       (UINT32)s.pascal, (INT32)s.tempMilliC);
        emit(ctx, buf);
        return true;
    }

    /* A `sensor.*` line this revision does not implement: stay silent and let the caller's
     * dispatcher phrase the "unknown command" message, exactly like any other module. */
    return false;
}

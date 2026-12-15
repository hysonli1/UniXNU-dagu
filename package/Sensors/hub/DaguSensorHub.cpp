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
 * HWMonitor layout (registered once, published through the handles):
 *   sensor.hall.lid       U64 BASIC   0 open / 1 closed, first sample + every transition
 *   sensor.hall.tablet    U64 BASIC   0 off  / 1 tablet, first sample + every transition
 *   sensor.motion.orient  STR DETAIL  "p" | "ll" | "lr" | "ud" | "raw"
 *   sensor.motion.reports U64 DETAIL  the HID driver's report counter
 * The group default is declared BASIC-only, so a default `hwmon.read` never carries the
 * 25 Hz motion counters; an operator opens them with `hwmon.mask sensor 3`.
 */
#include "DaguSensorHub.h"
#include "DaguSensorTypes.h"
#include "types.h"
#include "DebugUtil/DebugUtil.h"
#include "hwmonitor/HWMonitor.h"

#if defined(DAGU_SENSORS_HOSTED)
#include <cstdio>
#else
/* No header the driver may include declares this entry point, so declare the one
 * function the status lines need (same convention as package/common/hwmonitor/hud/DaguHud.cpp). */
extern "C" int snprintf(char *, UINTN, const char *, ...);
#endif

namespace {

typedef VOID (*EmitFn)(VOID *ctx, const CHAR8 *str);

/* ---- HWMonitor node identity ---------------------------------------------- */

/* One group for this module: `sensor.*`. Its mask is declared in hub init, which is what
 * keeps the two DETAIL nodes off until somebody asks for them. */
constexpr CHAR8 kGroup[] = "sensor";

constexpr CHAR8 kNodeHallLid[] = "sensor.hall.lid";
constexpr CHAR8 kNodeHallTablet[] = "sensor.hall.tablet";
constexpr CHAR8 kNodeMotionOrient[] = "sensor.motion.orient";
constexpr CHAR8 kNodeMotionReports[] = "sensor.motion.reports";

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

static VOID EmitStatus(EmitFn emit, VOID *ctx)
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

        if ((gHallLidHandle == HW_MON_INVALID_HANDLE) ||
            (gHallTabletHandle == HW_MON_INVALID_HANDLE) ||
            (gMotionOrientHandle == HW_MON_INVALID_HANDLE) ||
            (gMotionReportsHandle == HW_MON_INVALID_HANDLE)) {
            LOG_WARN(TAG_SENSOR, SENSOR_HUB, "HWMonitor slots unavailable (registry full?)\n");
        }
    }

    /* OR, never assign: each collector may call this as it installs, and a later call must
     * not drop the mask bits an earlier one already published. */
    SeqBegin();
    gSnap.activeMask |= activeMask;
    SeqEnd();

    LOG_INFO(TAG_SENSOR, SENSOR_HUB, "hub up mask=0x%x default=0x%x hwmon=%u/%u/%u/%u\n",
             (UINT32)activeMask, (UINT32)DAGU_SENS_DEFAULT, (UINT32)gHallLidHandle,
             (UINT32)gHallTabletHandle, (UINT32)gMotionOrientHandle,
             (UINT32)gMotionReportsHandle);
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
        EmitStatus(emit, ctx);
        return true;
    }

    if (StrEqNoCase(token, "sensor.help")) {
        emit(ctx,
             "[sensor] commands: sensor.status | sensor.lid <open|close|auto> |"
             " sensor.orient <p|ll|lr|ud> | sensor.orient raw <x> <y> <z> |"
             " sensor.motion <on|off> | sensor.motion ts <0|1|2> | sensor.help"
             " (battery: battery.status)\r\n");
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

    /* A `sensor.*` line this revision does not implement: stay silent and let the caller's
     * dispatcher phrase the "unknown command" message, exactly like any other module. */
    return false;
}

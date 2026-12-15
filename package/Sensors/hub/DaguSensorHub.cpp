/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* M1 Sensors Hub P0-1: the merged sensor state and the `sensor.*` console family.
 *
 * D-019 gates this file is written against:
 *   - "types.h" only: UINT8/UINT16/UINT32/INT32/UINTN/BOOL/CHAR8/VOID;
 *   - DebugUtil v2 only: LOG_*(TAG_SENSOR, SENSOR_HUB, ...), never a direct console write;
 *   - no non-trivial static constructors: the file-scope objects below are POD and live in
 *     __BSS, so this object contributes nothing to __mod_init_func;
 *   - warning-clean under -Wall -Wextra -Werror -fno-exceptions -fno-rtti.
 *
 * The hub owns no hardware, no IOKit class and no thread, which is exactly why this file is
 * host-testable: -DDAGU_SENSORS_HOSTED swaps the kernel's snprintf declaration for <cstdio>,
 * and the same code then drives the state machine and the `sensor.status` text under a unit
 * test. Nothing here may ever grow an IOKit include or an MMIO access.
 *
 * Concurrency: publication is a seqlock over the gSeq counter. A writer claims it with an
 * even->odd compare-exchange -- which doubles as the writer turnstile, so exactly one
 * collector stores at a time and the parity readers rely on actually holds -- then stores
 * its sample and bumps the counter back to even. A reader copies gSnap and retries when
 * gSeq moved, so a console `sensor.status` never blocks the 10 ms hall poll.
 */
#include "DaguSensorHub.h"
#include "DaguSensorTypes.h"
#include "types.h"
#include "DebugUtil/DebugUtil.h"

#if defined(DAGU_SENSORS_HOSTED)
#include <cstdio>
#else
/* No header the driver may include declares this entry point, so declare the one
 * function the status lines need (same convention as package/common/monitor/hud/DaguHud.cpp). */
extern "C" int snprintf(char *, UINTN, const char *, ...);
#endif

namespace {

typedef VOID (*EmitFn)(VOID *ctx, const CHAR8 *str);

/* ---- aggregation state ---------------------------------------------------- */

/* Odd while a writer is inside gSnap, even when the snapshot is published. */
static volatile UINT32 gSeq = 0;

/* The snapshot IS the state: activeMask/pollCount/fuelErrors/pmicErrors and the three
 * samples all live in one DaguSensorSnapshot, so a reader copies exactly what a writer
 * published and there is no second layout to keep in sync. Zero initialiser, no ctor. */
static DaguSensorSnapshot gSnap;

/* 0 until the first dagu_sensor_hub_init(); guards the one-shot log mask setup. */
static UINT32 gInited = 0u;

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
    dst->fuelErrors = src->fuelErrors;
    dst->pmicErrors = src->pmicErrors;

    dst->hall.valid = src->hall.valid;
    dst->hall.lidClosed = src->hall.lidClosed;
    dst->hall.tabletMode = src->hall.tabletMode;
    dst->hall.overrideMode = src->hall.overrideMode;
    dst->hall.rawLid = src->hall.rawLid;
    dst->hall.rawTablet = src->hall.rawTablet;

    dst->fuel.valid = src->fuel.valid;
    dst->fuel.gaugesOnline = src->fuel.gaugesOnline;
    dst->fuel.rsocPct = src->fuel.rsocPct;
    dst->fuel.reserved0 = src->fuel.reserved0;
    dst->fuel.voltageMv = src->fuel.voltageMv;
    dst->fuel.currentMa = src->fuel.currentMa;
    dst->fuel.avgCurrentMa = src->fuel.avgCurrentMa;
    dst->fuel.tempDeciC = src->fuel.tempDeciC;
    dst->fuel.remMah = src->fuel.remMah;
    dst->fuel.fccMah = src->fuel.fccMah;
    dst->fuel.designMah = src->fuel.designMah;
    dst->fuel.cycleCount = src->fuel.cycleCount;
    dst->fuel.tteMin = src->fuel.tteMin;
    dst->fuel.ttfMin = src->fuel.ttfMin;
    dst->fuel.flagsMaster = src->fuel.flagsMaster;
    dst->fuel.flagsSlave = src->fuel.flagsSlave;

    dst->pmic.valid = src->pmic.valid;
    dst->pmic.usbinPresent = src->pmic.usbinPresent;
    dst->pmic.isCharging = src->pmic.isCharging;
    dst->pmic.isFull = src->pmic.isFull;
    dst->pmic.hasFault = src->pmic.hasFault;
    dst->pmic.chgrStatus = src->pmic.chgrStatus;
    dst->pmic.apsdStatus = src->pmic.apsdStatus;
    dst->pmic.apsdResult = src->pmic.apsdResult;
    dst->pmic.qcStatus = src->pmic.qcStatus;
    dst->pmic.powerPath = src->pmic.powerPath;
    dst->pmic.chgrFault = src->pmic.chgrFault;
    dst->pmic.jeitaTemp = src->pmic.jeitaTemp;
    dst->pmic.ccMode = src->pmic.ccMode;
    dst->pmic.usbinCmdIl = src->pmic.usbinCmdIl;
    dst->pmic.usbinIclOvr = src->pmic.usbinIclOvr;
    dst->pmic.usbinLoadCfg = src->pmic.usbinLoadCfg;
    dst->pmic.usbinIclOpt = src->pmic.usbinIclOpt;
    dst->pmic.usbinAiclOpt = src->pmic.usbinAiclOpt;
    dst->pmic.chgrJeitaCfg = src->pmic.chgrJeitaCfg;
    dst->pmic.ownerChgr = src->pmic.ownerChgr;
    dst->pmic.ownerDcdc = src->pmic.ownerDcdc;
    dst->pmic.ownerUsbin = src->pmic.ownerUsbin;
    dst->pmic.ownerTypec = src->pmic.ownerTypec;
    dst->pmic.iclCfgMa = src->pmic.iclCfgMa;
    dst->pmic.iclMaxMa = src->pmic.iclMaxMa;
    dst->pmic.iclNowMa = src->pmic.iclNowMa;
    dst->pmic.aiclMa = src->pmic.aiclMa;
    dst->pmic.fccCfgMa = src->pmic.fccCfgMa;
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

/* The four CC Rp classes the TYPEC peripheral decodes (DaguPmicPowerCore.h): none, standard 500 mA,
 * 1.5 A, 3.0 A. Kept in the hub like LidModeName -- the PMIC layer decides the class, the hub is
 * the only place that turns it into text. */
static const CHAR8 *CcModeName(UINT8 mode)
{
    switch (mode) {
    case 1u:
        return "std";
    case 2u:
        return "1.5A";
    case 3u:
        return "3.0A";
    default:
        return "none";
    }
}

/* ---- sensor.status -------------------------------------------------------- */

static VOID EmitStatus(EmitFn emit, VOID *ctx)
{
    DaguSensorSnapshot snap = {};
    dagu_sensor_hub_snapshot(&snap);

    /* -1 = the reporting layer is not linked in yet (P0-3 keeps that hook weak). */
    INT32 psMatch = -1;
    if (dagu_power_source_match_status != nullptr) {
        psMatch = dagu_power_source_match_status();
    }

    const INT32 tempDeciC = (INT32)snap.fuel.tempDeciC;
    const UINT32 tempAbs = (tempDeciC < 0) ? (UINT32)(-tempDeciC) : (UINT32)tempDeciC;
    const CHAR8 *tempSign = (tempDeciC < 0) ? "-" : "";

    CHAR8 buf[192];

    (VOID)snprintf(buf, sizeof(buf), "[sensor] hub mask=0x%x polls=%u ferr=%u perr=%u ps=%d\r\n",
                   (UINT32)snap.activeMask, (UINT32)snap.pollCount,
                   (UINT32)snap.fuelErrors, (UINT32)snap.pmicErrors, (INT32)psMatch);
    emit(ctx, buf);

    (VOID)snprintf(buf, sizeof(buf), "[sensor] hall v=%u lid=%u tab=%u raw=%u/%u ovr=%u\r\n",
                   (UINT32)snap.hall.valid, (UINT32)snap.hall.lidClosed,
                   (UINT32)snap.hall.tabletMode, (UINT32)snap.hall.rawLid,
                   (UINT32)snap.hall.rawTablet, (UINT32)snap.hall.overrideMode);
    emit(ctx, buf);

    (VOID)snprintf(buf, sizeof(buf),
                   "[sensor] fuel v=%u on=0x%x soc=%u%% %umV %dmA avg=%dmA %s%d.%uC"
                   " %umAh/%umAh cc=%u\r\n",
                   (UINT32)snap.fuel.valid, (UINT32)snap.fuel.gaugesOnline,
                   (UINT32)snap.fuel.rsocPct, (UINT32)snap.fuel.voltageMv,
                   (INT32)snap.fuel.currentMa, (INT32)snap.fuel.avgCurrentMa, tempSign,
                   (INT32)(tempAbs / 10u), (UINT32)(tempAbs % 10u),
                   (UINT32)snap.fuel.remMah, (UINT32)snap.fuel.fccMah,
                   (UINT32)snap.fuel.cycleCount);
    emit(ctx, buf);

    (VOID)snprintf(buf, sizeof(buf),
                   "[sensor] pmic v=%u usbin=%u chg=%u full=%u flt=%u st=%u apsd=%u/%u"
                   " qc=%u path=%u jei=%u\r\n",
                   (UINT32)snap.pmic.valid, (UINT32)snap.pmic.usbinPresent,
                   (UINT32)snap.pmic.isCharging, (UINT32)snap.pmic.isFull,
                   (UINT32)snap.pmic.hasFault, (UINT32)snap.pmic.chgrStatus,
                   (UINT32)snap.pmic.apsdStatus, (UINT32)snap.pmic.apsdResult,
                   (UINT32)snap.pmic.qcStatus, (UINT32)snap.pmic.powerPath,
                   (UINT32)snap.pmic.jeitaTemp);
    emit(ctx, buf);

    /* Charging Step 1: the read-only control mirror, so one status dump answers what the charger is
     * actually programmed with. own is the cnfg ownership EE of each of the four smb5 peripherals
     * (0 = this AP's EE0 already holds write ownership, 0xff = the table did not answer); cc is the
     * CC Rp class the TYPEC peripheral decoded; icl is the programmed / DCDC-max / settled /
     * AICL-settled limits in mA; the hex bytes are CMD_IL, CMD_ICL_OVERRIDE, ICL_OPTIONS,
     * AICL_OPTIONS_CFG and JEITA_EN_CFG. Printing this cannot disturb charging: every byte came from
     * an SPMI observer read, never a write. */
    (VOID)snprintf(buf, sizeof(buf),
                   "[sensor] chg  own=%u/%u/%u/%u cc=%s icl=%u/%u/%u/%u mA fcc=%u mA"
                   " cmd=0x%02x ovr=0x%02x opt=0x%02x aicl=0x%02x jeita=0x%02x\r\n",
                   (UINT32)snap.pmic.ownerChgr, (UINT32)snap.pmic.ownerDcdc,
                   (UINT32)snap.pmic.ownerUsbin, (UINT32)snap.pmic.ownerTypec,
                   CcModeName(snap.pmic.ccMode), (UINT32)snap.pmic.iclCfgMa,
                   (UINT32)snap.pmic.iclMaxMa, (UINT32)snap.pmic.iclNowMa,
                   (UINT32)snap.pmic.aiclMa, (UINT32)snap.pmic.fccCfgMa,
                   (UINT32)snap.pmic.usbinCmdIl, (UINT32)snap.pmic.usbinIclOvr,
                   (UINT32)snap.pmic.usbinIclOpt, (UINT32)snap.pmic.usbinAiclOpt,
                   (UINT32)snap.pmic.chgrJeitaCfg);
    emit(ctx, buf);

    /* P0-4: the motion persona is a separate, optional link (DaguSensorHid.cpp), so this line
     * exists only when that driver answers. No hook = no line: an all-zero motion row would
     * read as "accelerometer present but stuck" and send a debugging session the wrong way. */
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
    }

    /* OR, never assign: each collector may call this as it installs, and a later call must
     * not drop the mask bits an earlier one already published. */
    SeqBegin();
    gSnap.activeMask |= activeMask;
    SeqEnd();

    LOG_INFO(TAG_SENSOR, SENSOR_HUB, "hub up mask=0x%x default=0x%x\n",
             (UINT32)activeMask, (UINT32)DAGU_SENS_P0_DEFAULT);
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

VOID dagu_sensor_hub_update_fuel(const DaguFuelSample *s, BOOL ok)
{
    if ((!ok) || (s == nullptr)) {
        SeqBegin();
        gSnap.fuelErrors = gSnap.fuelErrors + 1u;
        SeqEnd();
        LOG_WARN(TAG_SENSOR, SENSOR_HUB, "fuel sample rejected (errors=%u)\n",
                 (UINT32)__atomic_load_n(&gSnap.fuelErrors, __ATOMIC_RELAXED));
        return;
    }

    SeqBegin();
    gSnap.fuel = *s;
    SeqEnd();

    /* Hot path (one read per fuel poll): VERBOSE keeps it off the console unless asked. */
    LOG_VERBOSE(TAG_SENSOR, SENSOR_HUB, "fuel soc=%u%% mv=%u ma=%d rem=%u fcc=%u\n",
                (UINT32)s->rsocPct, (UINT32)s->voltageMv, (INT32)s->currentMa,
                (UINT32)s->remMah, (UINT32)s->fccMah);
}

VOID dagu_sensor_hub_update_pmic(const DaguPmicSample *s, BOOL ok)
{
    if ((!ok) || (s == nullptr)) {
        SeqBegin();
        gSnap.pmicErrors = gSnap.pmicErrors + 1u;
        SeqEnd();
        LOG_WARN(TAG_SENSOR, SENSOR_HUB, "pmic sample rejected (errors=%u)\n",
                 (UINT32)__atomic_load_n(&gSnap.pmicErrors, __ATOMIC_RELAXED));
        return;
    }

    SeqBegin();
    gSnap.pmic = *s;
    SeqEnd();

    LOG_VERBOSE(TAG_SENSOR, SENSOR_HUB, "pmic usbin=%u chg=%u full=%u fault=%u path=%u\n",
                (UINT32)s->usbinPresent, (UINT32)s->isCharging, (UINT32)s->isFull,
                (UINT32)s->hasFault, (UINT32)s->powerPath);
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

/* M5 charging (package/Power/charging): the battery temperature, read-only.
 *
 * The charger driver owns the PM8150B and must obey a software JEITA because this board runs with the
 * PMIC's own JEITA disabled; the temperature it must react to is the pack's, which only the fuel gauge
 * knows. Linking the charger against the Sensors archive would make two archives depend on each other,
 * so the dependency is one-way and this is the whole surface: one read of the snapshot the hub already
 * publishes, no allocation, no lock, no hardware access, and no change to any existing behaviour.
 *
 * Contract, matching DaguCharging.cpp's weak_import:
 *   0  = *outDeciC holds 0.1 degC (signed; -5 C is -50)
 *  -1  = no reading: hub not initialised, gauge never answered, or a null out pointer.
 * A caller must treat -1 as "unknown", never as a temperature -- the charger then falls back to its
 * conservative row instead of guessing. */
extern "C" INT32 dagu_sensor_get_battery_temp_dc(INT32 *outDeciC)
{
    if (outDeciC == nullptr) {
        return -1;
    }
    if (__atomic_load_n(&gInited, __ATOMIC_ACQUIRE) == 0u) {
        return -1;
    }

    DaguSensorSnapshot snap;
    dagu_sensor_hub_snapshot(&snap);
    if (!snap.fuel.valid) {
        return -1;
    }

    *outDeciC = (INT32)snap.fuel.tempDeciC;
    return 0;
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
             " sensor.motion <on|off> | sensor.motion ts <0|1|2> | sensor.help\r\n");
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

/* SPDX-License-Identifier: BSD-2-Clause-Patent */
// PM8150 (SID 0) SPMI hardware RTC for dagu -- the kernel half of package/Power/rtc.
//
// The header next to this file says what the module is for and which two independent sources put
// the RTC at PPID 0x060 / RTC_CTRL 0x46 / counter 0x48. DaguRtcCore.h holds every register offset,
// the torn-read rule, the epoch clamp and the "counter, offset or build epoch" decision, so all of
// it is host-tested; this file only does what a host cannot: reach the arbiter through
// package/_Qcom/spmi/DaguSpmiV5.h's one shared bus, resolve one PPID to an APID, and talk to
// ArmDTPlatform and kern/clock.
//
// The read shapes are the shared header's, chosen per transfer width because the two hazards differ:
//   CTRL (1 byte)          daguSpmiV5ReadStable -- the boot log and the console read the same channel,
//                          so a value is only taken when two reads in a row agree byte for byte;
//   counter (4 bytes)      daguSpmiV5ReadBytes -- ONE transfer, because four one-byte reads tear on a
//                          carry by construction, plus the core's own two-read step rule.
//
// Everything here is POD. The archive this object rides in (libDaguPowerReset.a) is force-loaded into
// the kernel, so there is no class with a non-trivial initialiser and therefore no
// __GLOBAL__sub_I_* / __mod_init_func entry; tests/run-host-tests.sh fails the build if one appears.
//
// Read-only, always: the module never issues a WRITEL to the PMIC. RTC_CTRL/RTC_WRITE belong to the
// EE Android's time services run in, and the offset this driver needs is kept in memory and relearned
// from settime. The SDAM cell the DTB declares at 0xb100 is the fuel gauge's (see DaguRtcCore.h).

#include <kern/clock.h>
#include <pexpert/pexpert.h>

#include "types.h"

#include "DebugUtil/DebugUtil.h"
// package/_Qcom/spmi: the one shared SPMI v5 arbiter bus (window geometry, mapping, transaction lock,
// command encoding, poll loop, multi-byte and stable reads).
#include "_Qcom/spmi/DaguSpmiV5.h"

#include "DaguRtcCore.h"
#include "DaguRtc.h"

extern "C" {
INT32 snprintf(CHAR8 *, UINTN, const CHAR8 *, ...) __printflike(3, 4);

/* ArmDTPlatform's board-clock hook (UniXNU/drivers/ArmDTPlatform/ArmDTPlatform.cpp:58-68). Its real
 * signature is `void armdt_platform_clock_register (int (*read)(uint64_t *), void (*set)(uint64_t))`;
 * int/uint64_t/void are spelled INT32/UINT64/VOID from package/Common/types.h, which D-019 allows
 * for an extern "C" XNU signature. Weak so a kernel without that platform expert still links. */
VOID armdt_platform_clock_register(INT32 (*read)(UINT64 *seconds), VOID (*set)(UINT64 seconds))
    __attribute__((weak_import));
/* The kernel's build date, published by the same file; reported by rtc.status, never trusted alone. */
extern volatile UINT64 armdt_platform_clock_floor __attribute__((weak_import));
}

/* The build script (scripts/dagu/dagu-power-platform.py) passes the kernel build's own UTC epoch in
 * seconds. It is the last-resort anchor: a board whose coin cell died still shows the day this kernel
 * was built instead of 1969, and the first real settime (timed/NTP) then moves it forward. A build
 * without the define compiles to 0, which the resolver treats as "no anchor" instead of inventing one. */
#ifndef DAGU_RTC_BUILD_EPOCH
#define DAGU_RTC_BUILD_EPOCH 0
#endif

namespace {

constexpr UINT64 kBuildEpoch = (UINT64)DAGU_RTC_BUILD_EPOCH;

// Init state. 0 is the loader's zero, so "idle" needs no initialiser and no constructor.
enum : INT32 {
    kStageIdle      = 0, // nobody called init yet
    kStageClaiming  = 1, // one caller is inside init right now
    kStageReady     = 2, // arbiter up, PPID resolved, clock registered
    kStageOff       = 3, // `dagu-rtc` absent or 0: the module stayed inert
    kStageNoHook    = 4, // ArmDTPlatform is not in this kernel
    kStageNoArbiter = 5, // the arbiter windows or the v5 check failed
    kStageNoPpid    = 6, // PPID 0x060 is not in this arbiter's map
};

volatile INT32 gStage;
BOOL gEnabled;      // `dagu-rtc=1` was parsed
BOOL gRegistered;   // armdt_platform_clock_register() took our pair
BOOL gApplying;     // rtcSet() must not re-read the bus while we hold settime_lock
BOOL gHaveCounter;  // gLastCounter is a value the hardware answered (not stale)
BOOL gHaveOffset;   // gOffset was learned from a settime
// -1 = not resolved (this value, not the loader's zero: APID 0 is a real channel and reading it
// would be a read of some other peripheral).
INT32 gRtcApid = -1;
UINT32 gRtcOwner;   // owning EE from the cnfg table, DAGU_SPMI_V5_OWNER_UNKNOWN if unknown
UINT32 gArbiterVersion;
UINT32 gApids;
UINT32 gLastCounter;
UINT8 gLastCtrl;
INT64 gOffset;
UINT64 gResolvedWall;
DaguRtcSource gSource;
UINT32 gReads;          // stable counter reads that succeeded
UINT32 gSets;           // settime calls from the system (not our own calendar write)
UINT32 gOffsetUpdates;  // times gOffset was replaced
UINT32 gSetRejects;     // settime calls refused by the epoch clamp
UINT32 gBusErrors;      // observer reads refused/timed out
UINT32 gUnstable;       // read pairs that straddled a carry through every try
UINT32 gCalendarWrites; // times this module pushed a wall time into XNU
UINT32 gCalendarSkips;  // times a resolved wall time was not newer than the calendar

// One observer read of `bytes` (1..8) little-endian bytes at `reg`.
//
// Two transfer widths, because the two hazards are different:
//
//   1 byte   daguSpmiV5ReadStable(): RTC_CTRL is the register the boot log and the console also read,
//            so a value is only taken when two reads in a row agree byte for byte. That is the rule
//            refs/other/SM8550_UniXNU-sheng-UniXNU/package/BoardClock.h:79-92 uses (bc_read_stable),
//            and it is what a shared observer channel needs: without it a second user can put its own
//            transfer between our command and our data and hand us the other reader's answer.
//   2..8     daguSpmiV5ReadBytes(): ONE transfer. The counter is four unlatched bytes, so reading them
//            with four one-byte transactions tears on a carry by construction; the core's own
//            two-read step rule (daguRtcReadCounterStable) then rejects the pair that straddled it.
//
// Both entry points take the shared bus's transaction lock, so nothing here re-derives an arbiter
// offset, encodes a command or polls a status word. The little-endian assembly is the caller's view:
// the bus hands back bytes, the core wants a word.
BOOL spmiReadWord(VOID *context, UINT32 reg, UINT32 bytes, UINT32 *value)
{
    DaguSpmiV5Bus *bus = daguSpmiV5SharedBus();
    UINT8 raw[DAGU_SPMI_V5_MAX_TRANS_BYTES];
    UINT32 index;
    UINT32 word = 0U;

    (VOID)context;
    if (value == NULL) {
        return FALSE;
    }
    *value = 0U;
    if ((bus == NULL) || (gRtcApid < 0) || (bytes == 0U) ||
        (bytes > (UINT32)DAGU_SPMI_V5_MAX_TRANS_BYTES)) {
        return FALSE;
    }

    if (bytes == 1U) {
        if (!daguSpmiV5ReadStable(bus, (UINT32)gRtcApid, reg, raw, 1U, (UINT32)DAGU_RTC_READ_TRIES)) {
            return FALSE;
        }
    } else if (!daguSpmiV5ReadBytes(bus, (UINT32)gRtcApid, reg, raw, bytes)) {
        return FALSE;
    }

    for (index = 0U; index < bytes; index++) {
        word |= (UINT32)raw[index] << (8U * index);
    }
    *value = word;
    return TRUE;
}

VOID openLogMasks(VOID)
{
    constexpr UINT64 kOwn = DEBUGUTIL_SUB_BIT(POWER_RTC);
    constexpr UINT32 kLevels = MASK_I | MASK_W | MASK_E;
    for (UINT32 lvl = LVL_V; lvl < LVL_COUNT; lvl++) {
        if ((kLevels & (1u << lvl)) == 0u) {
            continue;
        }
        const LevelIdx level = static_cast<LevelIdx>(lvl);
        DebugUtil::SetMask(TAG_POWER, level, DebugUtil::GetMask(TAG_POWER, level) | kOwn);
    }
    DebugUtil::ApplyBootArgs(TAG_POWER, MASK_ALL);
}

// "+123" / "-5": a signed offset reads much better in one line than a bare number, and the sign is
// the first thing to check when the counter and the system clock disagree.
VOID formatOffset(INT64 value, CHAR8 *out, UINTN cap)
{
    if ((out == NULL) || (cap == 0U)) {
        return;
    }
    const CHAR8 sign = (value < 0) ? '-' : '+';
    // Cast before negating: INT64_MIN never occurs here (both operands are bounded), but the cast
    // keeps the negation defined even if that ever changes.
    const UINT64 magnitude = (value < 0) ? (UINT64)(-(UINT64)value) : (UINT64)value;
    snprintf(out, cap, "%c%llu", sign, (unsigned long long)magnitude);
}

// One stable counter read into the cached state. Returns the raw status so a caller can say "the
// counter was unstable" rather than "no reading"; the cache is only updated on success.
DaguRtcStatus refreshCounter(UINT32 *counterOut)
{
    UINT8 ctrl = 0U;
    UINT32 counter = 0U;

    if (counterOut != NULL) {
        *counterOut = 0U;
    }
    if (gRtcApid < 0) {
        return DAGU_RTC_ERR_BUS;
    }

    const DaguRtcStatus rc = daguRtcReadCounterStable(spmiReadWord, NULL, &ctrl, &counter);
    if (rc == DAGU_RTC_OK) {
        gLastCtrl = ctrl;
        gLastCounter = counter;
        gHaveCounter = TRUE;
        gReads++;
        if (counterOut != NULL) {
            *counterOut = counter;
        }
        return DAGU_RTC_OK;
    }
    if (rc == DAGU_RTC_ERR_UNSTABLE) {
        gUnstable++;
    } else if (rc == DAGU_RTC_ERR_BUS) {
        gBusErrors++;
    }
    if (counterOut != NULL) {
        *counterOut = gLastCounter;
    }
    return rc;
}

// Recompute the cached (wall, source) from whatever is known. Always called after a counter read and
// after an offset update so the snapshot and the clock callback cannot report different answers.
VOID resolveWall(VOID)
{
    UINT64 wall = 0ULL;
    DaguRtcSource source = DAGU_RTC_SOURCE_NONE;

    if (daguRtcResolveWall(gLastCounter, gHaveCounter, gHaveOffset, gOffset, kBuildEpoch, &wall,
                           &source) == DAGU_RTC_OK) {
        gResolvedWall = wall;
        gSource = source;
    }
}

// Push a resolved wall time into XNU's calendar.
//
// gApplying marks the call for rtcSet(), because clock_set_calendar_microtime() ends in
// PESetUTCTimeOfDay() -> setGMTTimeOfDay() -> rtcSet() while it still holds settime_lock: the set
// path must not start a second SPMI read from inside that lock, and our own write must not be
// mistaken for a system settime (nothing was learned from it).
//
// `force` is the console's `rtc.set`, which is an explicit instruction and may move the clock
// backwards. The boot path never does: IOKitInitializeTime() may already have been followed by a
// working time daemon, and yanking the calendar back to the RTC's answer would replay the very
// "every periodic timer is overdue" boot this module exists to prevent.
BOOL applyCalendar(UINT64 wall, BOOL force)
{
    clock_sec_t currentSecs = 0;
    clock_usec_t currentUsecs = 0;

    clock_get_calendar_microtime(&currentSecs, &currentUsecs);
    if (!force && (wall <= (UINT64)currentSecs)) {
        gCalendarSkips++;
        LOG_DEBUG(TAG_POWER, POWER_RTC,
                  "calendar already %llu, not moving it back to %llu\n",
                  (unsigned long long)currentSecs, (unsigned long long)wall);
        return FALSE;
    }

    gApplying = TRUE;
    clock_set_calendar_microtime((clock_sec_t)wall, 0);
    gApplying = FALSE;
    gCalendarWrites++;
    return TRUE;
}

// Record (wall - counter) as the offset a settime taught us. Nothing is written to the PMIC: the
// counter keeps its own value and the difference lives in memory until the next boot.
VOID learnOffset(UINT64 wall, UINT32 counter)
{
    INT64 offset = 0;
    if (daguRtcOffsetForWall(wall, counter, &offset) != DAGU_RTC_OK) {
        gSetRejects++;
        LOG_WARN(TAG_POWER, POWER_RTC, "settime wall=%llu refused by the epoch clamp\n",
                 (unsigned long long)wall);
        return;
    }
    gOffset = offset;
    gHaveOffset = TRUE;
    gOffsetUpdates++;
    gResolvedWall = wall;
    gSource = DAGU_RTC_SOURCE_OFFSET;
    LOG_DEBUG(TAG_POWER, POWER_RTC, "settime wall=%llu cnt=%u off=%lld (update %u)\n",
              (unsigned long long)wall, counter, (long long)offset, gOffsetUpdates);
}

// ---- the two callbacks ArmDTPlatform keeps ------------------------------------------------
//
// rtcRead is what getGMTTimeOfDay() asks for the wall clock: 0 = *seconds is valid. It reads the
// counter live rather than answering from the cache, because the only caller that matters (XNU's
// calendar) asks once and would otherwise get a value from an arbitrary earlier moment.
INT32 rtcRead(UINT64 *seconds)
{
    UINT32 counter = 0U;
    UINT64 wall = 0ULL;
    DaguRtcSource source = DAGU_RTC_SOURCE_NONE;

    if ((seconds == NULL) || !gEnabled) {
        return -1;
    }
    if (refreshCounter(&counter) != DAGU_RTC_OK) {
        LOG_VERBOSE(TAG_POWER, POWER_RTC, "clock read: PM8150 counter unavailable\n");
        return -1;
    }
    if (daguRtcResolveWall(counter, TRUE, gHaveOffset, gOffset, kBuildEpoch, &wall, &source) !=
        DAGU_RTC_OK) {
        LOG_DEBUG(TAG_POWER, POWER_RTC, "clock read: cnt=%u has no usable wall time\n", counter);
        return -1;
    }
    gResolvedWall = wall;
    gSource = source;
    *seconds = wall;
    return 0;
}

// rtcSet is PESetUTCTimeOfDay(): every settimeofday (and the system time daemon) lands here. It
// learns the difference between the system's idea of the time and the hardware counter and never
// writes the PMIC.
VOID rtcSet(UINT64 seconds)
{
    UINT32 counter = 0U;

    if (!gEnabled) {
        return;
    }
    if (!daguRtcRangeOk(seconds)) {
        gSetRejects++;
        LOG_DEBUG(TAG_POWER, POWER_RTC, "settime %llu outside the epoch window; ignored\n",
                  (unsigned long long)seconds);
        return;
    }
    if (gApplying) {
        // Our own clock_set_calendar_microtime() coming back through PESetUTCTimeOfDay. Nothing is
        // learned from it: an offset derived from a wall time we just computed from the same counter
        // is identically zero and carries no information, and a second bus read inside settime_lock
        // is exactly what this branch exists to avoid.
        return;
    }
    gSets++;
    if (refreshCounter(&counter) != DAGU_RTC_OK) {
        LOG_WARN(TAG_POWER, POWER_RTC, "settime: PM8150 counter read failed; offset not updated\n");
        return;
    }
    learnOffset(seconds, counter);
}

} // namespace

// ---------------------------------------------------------------------------------------------
// Exports.

extern "C" VOID dagu_rtc_init(VOID)
{
    INT32 expected = kStageIdle;
    // Compare-exchange, not exchange: a second caller (the console racing the board glue) must not
    // restart the probe, and a successful init must not look like the claimed marker.
    if (!__atomic_compare_exchange_n(&gStage, &expected, (INT32)kStageClaiming, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        return;
    }

    openLogMasks();

    // `dagu-rtc=0` (and absent, which is the interface default) leaves the module inert: one DEBUG
    // line, no mapping, no calendar write. board.toml sets `dagu-rtc=1`.
    UINT32 enable = 0U;
    if (!PE_parse_boot_argn(DAGU_RTC_BOOTARG, &enable, sizeof(enable))) {
        enable = 0U;
    }
    if (enable == 0U) {
        gEnabled = FALSE;
        __atomic_store_n(&gStage, (INT32)kStageOff, __ATOMIC_RELEASE);
        LOG_DEBUG(TAG_POWER, POWER_RTC, "%s=0: PM8150 clock driver idle\n", DAGU_RTC_BOOTARG);
        return;
    }
    gEnabled = TRUE;

    if ((&armdt_platform_clock_register == nullptr) ||
        (&armdt_platform_clock_floor == nullptr)) {
        __atomic_store_n(&gStage, (INT32)kStageNoHook, __ATOMIC_RELEASE);
        LOG_ERROR(TAG_POWER, POWER_RTC,
                  "ArmDTPlatform clock hook is absent; the calendar cannot be driven\n");
        return;
    }

    // Register before probing: if IOKitInitializeTime() has not run yet (the XNU_SHENG_PMGR=1 boot
    // path), getGMTTimeOfDay() will call straight into this driver. On this board it has already
    // run -- CONFIG_XNU_SHENG_PMGR=n and the board init comes from the display late probe inside
    // bsd_autoconf() -- which is why the calendar write below is the one userland sees.
    armdt_platform_clock_register(rtcRead, rtcSet);
    gRegistered = TRUE;

    // The four windows, the v5 check, the APID count and the transaction lock are the shared bus's
    // (package/_Qcom/spmi/DaguSpmiV5.cpp): mapped once for the boot, so nothing here maps or releases
    // anything. This module still never writes a PMIC register -- it simply never calls the write
    // path, and the shared bus's own write gate would refuse it anyway.
    DaguSpmiV5Bus *bus = daguSpmiV5SharedBus();
    if (bus == NULL) {
        __atomic_store_n(&gStage, (INT32)kStageNoArbiter, __ATOMIC_RELEASE);
        LOG_ERROR(TAG_POWER, POWER_RTC,
                  "PMIC arbiter unavailable (absent, not v5, or bad APID count); clock falls back "
                  "to the build anchor\n");
        resolveWall();
        if (gSource != DAGU_RTC_SOURCE_NONE) {
            (VOID)applyCalendar(gResolvedWall, FALSE);
        }
        return;
    }

    gArbiterVersion = daguSpmiV5SharedVersion();
    gApids = daguSpmiV5SharedApidCount();

    // Not required: without the ownership table the PPID still resolves and every read still works,
    // only the reported owner becomes "unknown".
    {
        UINT32 apid = 0U;
        UINT32 owner = DAGU_SPMI_V5_OWNER_UNKNOWN;
        if (!daguSpmiV5SharedFindApid((UINT32)DAGU_RTC_PPID, &apid, &owner)) {
            __atomic_store_n(&gStage, (INT32)kStageNoPpid, __ATOMIC_RELEASE);
            LOG_ERROR(TAG_POWER, POWER_RTC,
                      "PPID 0x%03x (PM8150 RTC) is not in the arbiter map; build anchor only\n",
                      (UINT32)DAGU_RTC_PPID);
        } else {
            gRtcApid = (INT32)apid;
            gRtcOwner = owner;
            __atomic_store_n(&gStage, (INT32)kStageReady, __ATOMIC_RELEASE);
        }
    }

    // One probe now: it supplies the counter for the calendar write below, and it is the line the
    // boot log shows. A failure here is not fatal -- resolveWall() then falls to the build anchor,
    // and the registered read callback keeps retrying on every later calendar query.
    const DaguRtcStatus probe = (gStage == (INT32)kStageReady) ? refreshCounter(NULL)
                                                              : DAGU_RTC_ERR_BUS;
    resolveWall();
    if (gSource != DAGU_RTC_SOURCE_NONE) {
        (VOID)applyCalendar(gResolvedWall, FALSE);
    }

    CHAR8 offset[24];
    formatOffset(gOffset, offset, sizeof(offset));
    LOG_INFO(TAG_POWER, POWER_RTC,
             "PM8150 RTC cnt=%u wall=%llu src=%s calendar=%s off=%s (rc=%d ctrl=0x%02x)\n",
             gLastCounter, (unsigned long long)gResolvedWall, daguRtcSourceName(gSource),
             (gCalendarWrites != 0U) ? "applied" : "kept", offset, (INT32)probe, (UINT32)gLastCtrl);
    LOG_DEBUG(TAG_POWER, POWER_RTC,
              "arb=0x%08x apids=%u apid=%d own=%u reads=%u sets=%u upd=%u rej=%u bus=%u unstable=%u\n",
              gArbiterVersion, gApids, gRtcApid, gRtcOwner, gReads, gSets, gOffsetUpdates,
              gSetRejects, gBusErrors, gUnstable);
}

extern "C" INT32 dagu_rtc_set_wall(UINT64 unix_secs)
{
    // `rtc.set` typed before the board glue reached its own init call: same lazy bring-up as
    // rtc.status, so the console answers the same way whatever the order.
    if (__atomic_load_n(&gStage, __ATOMIC_ACQUIRE) == (INT32)kStageIdle) {
        dagu_rtc_init();
    }
    if (!gEnabled) {
        return -22;
    }
    if (!daguRtcRangeOk(unix_secs)) {
        return -22;
    }
    // Read the counter first: the offset has to be learned against the counter value at the moment the
    // calendar is written, not against whatever the boot probe happened to see.
    if (gRtcApid >= 0) {
        (VOID)refreshCounter(NULL);
    }
    (VOID)applyCalendar(unix_secs, TRUE);
    // applyCalendar() suppresses the offset learning of the rtcSet() it triggers, so learn it here
    // from the counter it was actually computed against.
    if (gHaveCounter) {
        learnOffset(unix_secs, gLastCounter);
    }
    resolveWall();
    return 0;
}

extern "C" VOID dagu_rtc_snapshot(CHAR8 *out, UINTN cap)
{
    if ((out == NULL) || (cap < 2U)) {
        return;
    }
    out[0] = '\0';

    // `rtc.status` typed before the board glue: bring the driver up here rather than answer "not
    // initialised", exactly as the `chg.*` and `cpu.*` families do.
    if (__atomic_load_n(&gStage, __ATOMIC_ACQUIRE) == (INT32)kStageIdle) {
        dagu_rtc_init();
    }

    const BOOL live = (gStage == (INT32)kStageReady) ? (refreshCounter(NULL) == DAGU_RTC_OK) : FALSE;
    if (live) {
        resolveWall();
    }

    clock_sec_t calendarSecs = 0;
    clock_usec_t calendarUsecs = 0;
    clock_get_calendar_microtime(&calendarSecs, &calendarUsecs);

    UINT64 floorSecs = 0ULL;
    if (&armdt_platform_clock_floor != nullptr) {
        floorSecs = (UINT64)armdt_platform_clock_floor;
    }

    CHAR8 offset[24];
    formatOffset(gOffset, offset, sizeof(offset));

    snprintf(out, cap,
             "[rtc] en=%u st=%d reg=%u arb=0x%08x apids=%u apid=%d own=%u ctrl=0x%02x cnt=%u "
             "off=%s wall=%llu src=%s cal=%llu floor=%llu rd=%u set=%u upd=%u rej=%u "
             "bus=%u uns=%u calw=%u cals=%u sdam=none\r\n",
             gEnabled ? 1U : 0U, (INT32)__atomic_load_n(&gStage, __ATOMIC_ACQUIRE),
             gRegistered ? 1U : 0U, gArbiterVersion, gApids, gRtcApid, gRtcOwner,
             (UINT32)gLastCtrl, gLastCounter, offset, (unsigned long long)gResolvedWall,
             daguRtcSourceName(gSource), (unsigned long long)calendarSecs,
             (unsigned long long)floorSecs, gReads, gSets, gOffsetUpdates, gSetRejects,
             gBusErrors, gUnstable, gCalendarWrites, gCalendarSkips);
}

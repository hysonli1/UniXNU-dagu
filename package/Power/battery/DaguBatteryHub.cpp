// SPDX-License-Identifier: BSD-2-Clause-Patent
// dagu battery: the collection thread, the HWMonitor publication and the `battery.*` console family.
//
// This file is the only place in package/Power/battery that knows about time and threads. Everything it
// publishes is decided by DaguBatteryHubCore.h (pure, host-tested against the real HwMonRegistry), and
// everything it samples is owned by fuel/ pmic/ and source/, which this hub is the single caller of:
//
//   dagu_battery_probe()      registers the eight value slots, initialises both collectors, attaches the
//                             IOPMPowerSource (attached but NOT registered: DaguPowerSource publishes on
//                             the first real fuel sample, so the menu bar never draws a fake 0 %), then
//                             starts one kernel thread. Idempotent; `dagu-battery=0` keeps it inert.
//   thread                    2 s period: one fuel poll, one PMIC poll, one publication, one power-source
//                             publish, then IOSleep. The first round runs immediately.
//   dagu_battery_handle_command()  battery.status / battery.help.
//
// Two rules the code below is written against:
//   - a failed poll never publishes a value. The core holds the last legal value (or invalidates the
//     temperature, so charging drops to its conservative row) instead of pushing 0 % / "unplugged".
//   - nothing here writes a gauge, charger or PMIC register. The fuel gauge reads two I2C engines, the
//     PMIC reader reads the arbiter's observer channels, and DaguPowerSource only fills the PM
//     dictionary. That is what makes a kernel thread safe to point at a live power path.
//
// Staging: this object owns no OSMetaClass and keeps no static constructor (the file-scope state is POD,
// zero-initialised by the loader), which scripts/dagu/dagu-battery.py proves on the object. The one
// class-bearing TU in the archive is source/DaguPowerSource.cpp, and its __DATA,__mod_init_func slot
// must stay exactly one 8-byte entry: IOPMPowerSource lives in __kernel__, so its subclass registers
// during single-threaded early boot and never through preModLoad/postModLoad (that is the v11 deadlock).
#include "DaguBatteryHub.h"

#include "DaguBatteryHubCore.h"
#include "DaguBatteryTypes.h"
#include "DebugUtil/DebugUtil.h"
#include "fuel/DaguFuelGauge.h"
#include "pmic/DaguPmicPower.h"
#include "source/DaguPowerSource.h"

#include <IOKit/IOLib.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>

extern "C" {
INT32 snprintf(CHAR8 *, UINTN, const CHAR8 *, ...) __printflike(3, 4);
}

namespace {

/* 0 = not tried, 1 = running, 2 = failed (final: neither collector answered), 3 = claimed (a thread is
 * inside dagu_battery_probe). Zero-initialised BSS -- no constructor. */
volatile UINT32 gProbeState = 0;
volatile UINT32 gProbeStarted = 0; /* 1 once the collection thread exists */

BOOL gEnableFromBoot = true;
BOOL gPowerSourceStarted = false;

DaguBatterySlots gSlots;
DaguBatterySnapshot gSnapshot;
DaguBatteryPublishResult gLastPublish;
UINT32 gPollCount;
UINT32 gFuelErrors;
UINT32 gPmicErrors;

/* Only TAG_CORE::CORE_POWER's bit, read back first: the platform reset, the charger and the RTC open
 * their own bits of the same module and must keep whatever mask they set. `dagu-log-core-{v,d,i,w,e}`
 * overrides per level. */
VOID openLogMasks(VOID)
{
    constexpr UINT64 kOwn = DEBUGUTIL_SUB_BIT(CORE_POWER);
    constexpr UINT32 kLevels = MASK_I | MASK_W | MASK_E;
    for (UINT32 lvl = LVL_V; lvl < LVL_COUNT; lvl++) {
        if ((kLevels & (1u << lvl)) == 0u) {
            continue;
        }
        const LevelIdx level = static_cast<LevelIdx>(lvl);
        DebugUtil::SetMask(TAG_CORE, level, DebugUtil::GetMask(TAG_CORE, level) | kOwn);
    }
    DebugUtil::ApplyBootArgs(TAG_CORE, MASK_ALL);
}

/* One round. The collectors answer with their own ok flag; on a failure the sample is dropped here (not
 * zeroed into the snapshot) so `battery.status` keeps showing the last good pack state, and the core is
 * told "not ok" so it can hold or invalidate its slots. */
VOID collectOnce(VOID)
{
    DaguFuelSample fuel = {};
    const BOOL fuelOk = dagu_fuel_gauge_poll(&fuel);
    if (fuelOk) {
        gSnapshot.fuel = fuel;
    } else {
        gFuelErrors++;
    }

    DaguPmicSample pmic = {};
    const BOOL pmicOk = dagu_pmic_power_poll(&pmic);
    if (pmicOk) {
        gSnapshot.pmic = pmic;
    } else {
        gPmicErrors++;
    }

    /* Values first: the temperature charging reads must be as new as the sample that produced it. */
    (void)daguBatteryPublish(&gSlots, fuelOk ? &fuel : nullptr, fuelOk, pmicOk ? &pmic : nullptr,
                             pmicOk, &gLastPublish);

    /* Then the UI-facing object. A null sample is legal after the first publish (the charger alone still
     * drives adapter/charging state); before it, DaguPowerSource publishes nothing at all. */
    if (gPowerSourceStarted) {
        dagu_power_source_publish(fuelOk ? &fuel : nullptr, pmicOk ? &pmic : nullptr);
    }

    gPollCount++;
    gSnapshot.pollCount = gPollCount;
    gSnapshot.fuelErrors = gFuelErrors;
    gSnapshot.pmicErrors = gPmicErrors;

    LOG_VERBOSE(TAG_CORE, CORE_POWER,
                "battery round %u: fuel=%u pmic=%u pub=%u held=%u inv=%u\n", gPollCount,
                fuelOk ? 1u : 0u, pmicOk ? 1u : 0u, gLastPublish.published, gLastPublish.held,
                gLastPublish.invalidated);
}

/* The collection thread. One per boot, never returns: the battery is not hot-pluggable and the pack
 * keeps being read for as long as the machine is up. */
VOID daguBatteryThread(VOID *arg, wait_result_t waitResult)
{
    (VOID)arg;
    (VOID)waitResult;
    for (;;) {
        collectOnce();
        IOSleep(DAGU_BATTERY_PERIOD_MS);
    }
}

/* ---------------------------------------------------------------------------------------------
 * Console output. */

struct BattOut {
    VOID (*emit)(VOID *, const CHAR8 *);
    VOID *ctx;

    VOID line(const CHAR8 *text) const
    {
        if (emit != nullptr && text != nullptr) {
            emit(ctx, text);
        }
    }
};

VOID formatTemp(CHAR8 *buf, UINTN cap, BOOL valid, INT32 deciC)
{
    if (buf == nullptr || cap == 0u) {
        return;
    }
    if (!valid) {
        snprintf(buf, cap, "n/a");
        return;
    }
    const CHAR8 sign = deciC < 0 ? '-' : '+';
    const UINT32 magnitude = (UINT32)(deciC < 0 ? -deciC : deciC);
    snprintf(buf, cap, "%c%u.%uC", sign, (unsigned)(magnitude / 10u), (unsigned)(magnitude % 10u));
}

VOID printStatus(const BattOut &out)
{
    CHAR8 line[220];
    CHAR8 temp[20];
    const DaguFuelSample &fuel = gSnapshot.fuel;
    const DaguPmicSample &pmic = gSnapshot.pmic;
    const UINT32 state = __atomic_load_n(&gProbeState, __ATOMIC_ACQUIRE);
    const UINT32 started = __atomic_load_n(&gProbeStarted, __ATOMIC_ACQUIRE);

    snprintf(line, sizeof(line),
             "[batt] probe=%u thread=%u boot=%u polls=%u fuelErr=%u pmicErr=%u ps=%d\r\n", state,
             started, gEnableFromBoot ? 1u : 0u, gPollCount, gFuelErrors, gPmicErrors,
             (INT32)dagu_power_source_match_status());
    out.line(line);

    formatTemp(temp, sizeof(temp), fuel.valid ? true : false, fuel.tempDeciC);
    snprintf(line, sizeof(line),
             "[batt] fuel v=%u gauges=%u soc=%u%% %umV %dmA T=%s rm=%umAh fcc=%umAh design=%umAh "
             "cc=%u tte=%u ttf=%u\r\n",
             fuel.valid ? 1u : 0u, (UINT32)fuel.gaugesOnline, (UINT32)fuel.rsocPct,
             (UINT32)fuel.voltageMv, (INT32)fuel.currentMa, temp, (UINT32)fuel.remMah,
             (UINT32)fuel.fccMah, (UINT32)fuel.designMah, (UINT32)fuel.cycleCount,
             (UINT32)fuel.tteMin, (UINT32)fuel.ttfMin);
    out.line(line);

    snprintf(line, sizeof(line),
             "[batt] pmic v=%u usb=%u chg=%u full=%u fault=%u stage=%u apsd=0x%02x/0x%02x qc=0x%02x "
             "cc=%u icl=%u/%u/%u/%umA fcc=%umA own=%u/%u/%u/%u\r\n",
             pmic.valid ? 1u : 0u, pmic.usbinPresent ? 1u : 0u, pmic.isCharging ? 1u : 0u,
             pmic.isFull ? 1u : 0u, pmic.hasFault ? 1u : 0u, (UINT32)pmic.chgrStatus,
             (UINT32)pmic.apsdStatus, (UINT32)pmic.apsdResult, (UINT32)pmic.qcStatus,
             (UINT32)pmic.ccMode, (UINT32)pmic.iclCfgMa, (UINT32)pmic.iclMaxMa,
             (UINT32)pmic.iclNowMa, (UINT32)pmic.aiclMa, (UINT32)pmic.fccCfgMa,
             (UINT32)pmic.ownerChgr, (UINT32)pmic.ownerDcdc, (UINT32)pmic.ownerUsbin,
             (UINT32)pmic.ownerTypec);
    out.line(line);

    snprintf(line, sizeof(line),
             "[batt] hwmon group=%s soc=%u vm=%u im=%u temp=%s fcc=%u rm=%u usb=%u chg=%u "
             "published=%u held=%u invalidated=%u\r\n",
             DAGU_BATTERY_HWMON_GROUP, (UINT32)gSlots.soc, (UINT32)gSlots.voltageMv,
             (UINT32)gSlots.currentMa, temp, (UINT32)gSlots.fccMah, (UINT32)gSlots.rmMah,
             (UINT32)gSlots.pmicUsbin, (UINT32)gSlots.pmicCharging, gLastPublish.published,
             gLastPublish.held, gLastPublish.invalidated);
    out.line(line);
}

VOID printHelp(const BattOut &out)
{
    out.line("[batt] commands: battery.status | battery.help\r\n");
    out.line("[batt] battery.status   probe state, both samples, the HWMonitor slots and the "
             "power-source match result\r\n");
    out.line("[batt] values live under the `power` group: hwmon.read power. under the console, "
             "hwmon.mask power all to enable the DETAIL slots\r\n");
    out.line("[batt] the stack is read-only: no gauge, charger or PMIC register is ever written\r\n");
}

const CHAR8 *skipSpaces(const CHAR8 *p)
{
    while (*p == ' ' || *p == '\t') {
        p++;
    }
    return p;
}

}  // namespace

extern "C" BOOL dagu_battery_probe(VOID)
{
    const UINT32 state = __atomic_load_n(&gProbeState, __ATOMIC_ACQUIRE);
    if (state == 1u) {
        return true;
    }
    if (state == 2u) {
        return false;
    }
    /* Claim before touching anything observable: a second caller (the console racing the board glue, or
     * a re-run of the boot argument) must not register a second set of slots or a second thread. */
    if (__atomic_exchange_n(&gProbeState, 3u, __ATOMIC_ACQ_REL) != 0u) {
        return __atomic_load_n(&gProbeState, __ATOMIC_ACQUIRE) == 1u;
    }

    openLogMasks();

    /* `dagu-battery=0` = inert. Absent or unparsed keeps the default 1: the pack is not optional. */
    UINT32 enable = 1u;
    if (!PE_parse_boot_argn(DAGU_BATTERY_BOOTARG, &enable, sizeof(enable))) {
        enable = 1u;
    }
    gEnableFromBoot = enable != 0u;
    if (!gEnableFromBoot) {
        __atomic_store_n(&gProbeState, 2u, __ATOMIC_RELEASE);
        LOG_INFO(TAG_CORE, CORE_POWER, "battery inert (%s=0)\n", DAGU_BATTERY_BOOTARG);
        return false;
    }

    /* Slots first, so the first collection round can publish into them. A registration failure is not
     * fatal: the round simply publishes into the handles that did come back (the core skips the rest). */
    if (!daguBatterySlotsRegister(&gSlots)) {
        LOG_WARN(TAG_CORE, CORE_POWER, "battery: some HWMonitor value slots were refused\n");
    }

    /* Both collectors are idempotent. A false answer here means "this half of the pack is not readable
     * right now", not "the stack is dead": one live gauge still describes the pack. */
    const BOOL fuelOk = dagu_fuel_gauge_init();
    const BOOL pmicOk = dagu_pmic_power_init();
    if (!fuelOk && !pmicOk) {
        __atomic_store_n(&gProbeState, 2u, __ATOMIC_RELEASE);
        LOG_ERROR(TAG_CORE, CORE_POWER,
                  "battery: no fuel gauge and no PMIC charger answered; collection stays off\n");
        return false;
    }

    /* Attached here, published by the first round that has a real sample. */
    gPowerSourceStarted = dagu_power_source_start();

    thread_t worker = THREAD_NULL;
    const kern_return_t created = kernel_thread_start(daguBatteryThread, nullptr, &worker);
    if (created != KERN_SUCCESS) {
        __atomic_store_n(&gProbeState, 0u, __ATOMIC_RELEASE);
        LOG_ERROR(TAG_CORE, CORE_POWER, "battery: kernel_thread_start failed rc=%d\n",
                  (INT32)created);
        return false;
    }
    thread_deallocate(worker);
    __atomic_store_n(&gProbeStarted, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&gProbeState, 1u, __ATOMIC_RELEASE);

    LOG_INFO(TAG_CORE, CORE_POWER,
             "battery ready: fuel=%u pmic=%u ps=%u slots=%u period=%ums group=%s\n",
             fuelOk ? 1u : 0u, pmicOk ? 1u : 0u, gPowerSourceStarted ? 1u : 0u,
             hw_mon_node_count() > 0u ? 1u : 0u, DAGU_BATTERY_PERIOD_MS, DAGU_BATTERY_HWMON_GROUP);
    return true;
}

extern "C" BOOL dagu_battery_handle_command(const CHAR8 *cmd, VOID (*emit)(VOID *, const CHAR8 *),
                                            VOID *ctx)
{
    if (cmd == nullptr || emit == nullptr) {
        return false;
    }

    const CHAR8 *p = skipSpaces(cmd);
    /* Only the battery.* family is ours; every other command falls through to the console. */
    if (!(p[0] == 'b' && p[1] == 'a' && p[2] == 't' && p[3] == 't' && p[4] == 'e' && p[5] == 'r' &&
          p[6] == 'y' && p[7] == '.')) {
        return false;
    }

    /* The archive can be reachable through the console before the board glue reached its own call. */
    if (__atomic_load_n(&gProbeState, __ATOMIC_ACQUIRE) == 0u) {
        (void)dagu_battery_probe();
    }

    const BattOut out = {emit, ctx};
    const CHAR8 *tokenEnd = p;
    while (*tokenEnd != '\0' && *tokenEnd != ' ' && *tokenEnd != '\t' && *tokenEnd != '\r' &&
           *tokenEnd != '\n') {
        tokenEnd++;
    }
    const UINTN tokenLen = (UINTN)(tokenEnd - p);

    if (tokenLen == 14u && p[8] == 's' && p[9] == 't' && p[10] == 'a' && p[11] == 't' &&
        p[12] == 'u' && p[13] == 's') {
        printStatus(out);  // battery.status
        return true;
    }
    if (tokenLen == 12u && p[8] == 'h' && p[9] == 'e' && p[10] == 'l' && p[11] == 'p') {
        printHelp(out);  // battery.help
        return true;
    }

    out.line("[batt] unknown battery command; try battery.help\r\n");
    return true;
}

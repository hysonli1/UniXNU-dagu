// SPDX-License-Identifier: BSD-2-Clause-Patent
// M1 Sensors Hub P0-2: the one entry point that brings package/Sensors up, `dagu-sensors=<mask>`.
//
// The hub, the lid/clamshell policy and the three collectors own no boot-arg gate of their own: this file
// parses the mask once, opens the TAG_SENSOR log sub-bits, and then hands the actual polling to a single
// background thread. Same shape as package/Backlight/DaguBacklightProbe.cpp and
// package/Buttons/DaguButtonsRuntime.cpp, for the same reason: the board glue
// (Display/DaguDisplayGlue.cpp, next to dagu_buttons_probe) calls this from the display-late probe, and a
// probe that returns quickly is what keeps that path short.
//
// One exception to "the thread does the work": the motion HID (DaguSensorHid.cpp) is staged by the probe
// itself, before the thread exists, because its OSKextLoadKextWithIdentifier + preModLoad/postModLoad pair
// has to stay serialized with every other staging pair of the boot -- running it from the poll thread is
// what let it overlap the display/GPU kext loads (sKextLock vs sStalledClassesLock, AB-BA). The poll
// thread therefore contains no kext load and no metaclass staging at all.
//
// D-019 gates this file is written against:
//   - "types.h" only: UINT8/UINT16/UINT32/INT32/UINTN/BOOL/CHAR8/VOID;
//   - DebugUtil v2 only: LOG_*(TAG_SENSOR, SENSOR_*, ...), never a direct console write;
//   - no non-trivial static constructors: the only file-scope object with storage is a zero-initialised
//     UINT32 and everything else is a constexpr constant, so this object contributes nothing to
//     __DATA,__mod_init_func and defines no __GLOBAL__sub_I_* (scripts/dagu/dagu-sensors.py proves both);
//   - warning-clean under -Wall -Wextra -Werror -fno-exceptions -fno-rtti.
//
// Threading: exactly one poll thread per boot. `gProbeStarted` is the idempotence guard (compare-exchange,
// so a second probe call -- another entry point, a re-run of the boot arg -- cannot start a second poller),
// and the thread is the only caller of the collectors: the fuel gauge and the PMIC reader both say "one
// caller at a time", and the hall poll is the hub's 10 ms heartbeat.
//
// Cost: one TLMM read pair every 10 ms (hall), one I2C pass and one SPMI observer pass every 2 s (fuel,
// PMIC, power-source publish). Nothing here writes a charger, a gauge or a PMIC register: DaguPmicPower and
// the PMIC side of the fuel gauge are read-only by construction, which is what makes it safe to look at a
// live power path from a kernel thread during bring-up.
#include "types.h"
#include "DaguSensorTypes.h"
#include "DaguSensorHub.h"
#include "DaguLidClamshell.h"
#include "DaguPowerSource.h"
#include "DaguSensorHid.h"
#include "../dagu/DaguHall.h"
#include "../dagu/DaguFuelGauge.h"
#include "../qcom/DaguPmicPower.h"
#include "DebugUtil/DebugUtil.h"
#include <IOKit/IOLib.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>

/* M5 charging (package/Power/charging, scripts/dagu/dagu-charging.py): the periodic charger pass. Weak
 * on purpose -- the charger archive weak-imports this hub's temperature hook, so the two edges stay
 * one-way each, and a build that does not carry the charger runs this poll loop unchanged. */
extern "C" VOID dagu_charging_tick(VOID) __attribute__((weak_import));

/* 1 once a probe call has claimed the boot arg. Zero-initialised BSS: no constructor, and the CAS below is
 * the whole protocol -- the probe is called from one thread, but the guard is what makes a second call a
 * no-op rather than a second poll thread. */
static volatile UINT32 gProbeStarted = 0;

/* What dagu_sensor_hid_start() returned, decided by the probe before the poll thread is started and read
 * (never written) by it. Zero-initialised BSS like gProbeStarted: no constructor, so this object adds
 * nothing to __DATA,__mod_init_func and defines no __GLOBAL__sub_I_*. FALSE means either the motion bit
 * was not asked for or the staging failed; both are equally non-fatal to the rest of the hub. */
static volatile BOOL gMotionOk = FALSE;

/* ---- poll thread ---------------------------------------------------------- */

/* 10 ms hall heartbeat, 200 ticks between the slow passes: the fuel gauge is an I2C transaction over two
 * GENI engines and the charger is eight SPMI observer reads, so 2 s is a deliberate compromise between
 * "capacity moves in the status bar" and "a poll thread that never stops touching the bus". */
static constexpr UINT32 kSlowTicks = 200u;
static constexpr UINT32 kTickMs = 10u;
/* The motion HID reports at 25 Hz: four 10 ms ticks, matching the reference gts7xlwifi cadence. */
static constexpr UINT32 kMotionTicks = 4u;

static VOID daguSensorThread(VOID *arg, wait_result_t waitResult)
{
    (VOID)waitResult;
    /* The mask travels as the thread's cookie: one UINT32, already validated by the probe. */
    const UINT32 mask = (UINT32)(UINTPTR)arg;

    /* Each collector installs itself only when its bit is set, and a false result is not fatal: one dead
     * gauge or one unmapped pad still leaves the rest of the hub running. The lid policy is the hall
     * module's consumer, so it comes up exactly when the pads did. */
    const BOOL hallOk = ((mask & DAGU_SENS_HALL) != 0u) && dagu_hall_init();
    if (hallOk) {
        dagu_lid_clamshell_init();
    }
    const BOOL fuelOk = ((mask & DAGU_SENS_FUEL) != 0u) && dagu_fuel_gauge_init();
    const BOOL pmicOk = ((mask & DAGU_SENS_PMIC) != 0u) && dagu_pmic_power_init();
    /* One power source for both halves of the battery picture; it publishes nothing until the first real
     * fuel sample arrives, so starting it here is not the same as telling the UI anything. */
    const BOOL powerStarted = (fuelOk || pmicOk) && dagu_power_source_start();
    /* The synthetic motion persona is the only IOKit class here besides DaguPowerSource, and it is the
     * one piece this thread must not stage: DaguSensorHid.cpp loads IOHIDFamily + IOHIDEventDriver and
     * calls OSMetaClass::preModLoad()/postModLoad(), i.e. exactly the lock order that must never overlap
     * an OSKextLoadKextWithIdentifier(). The probe staged it synchronously before this thread existed
     * (same serialized sequence as the KeyStore/Display/Touch probes) and the answer travelled in through
     * gMotionOk -- read-only here, and as non-fatal as a dead gauge when it is FALSE. */
    const BOOL motionOk = __atomic_load_n(&gMotionOk, __ATOMIC_ACQUIRE);

    LOG_INFO(TAG_SENSOR, SENSOR_HUB, "probe started mask=0x%x hall=%u fuel=%u pmic=%u ps=%u motion=%u\n",
             (UINT32)mask, (UINT32)hallOk, (UINT32)fuelOk, (UINT32)pmicOk, (UINT32)powerStarted,
             (UINT32)motionOk);

    /* Nothing came up: do not hold a kernel thread for the whole boot, and do not let `sensor.status` claim
     * samples that will never arrive. */
    if (!hallOk && !fuelOk && !pmicOk && !motionOk) {
        return;
    }

    for (UINT32 tick = 0;; tick++) {
        /* The hall poll is the heartbeat: it runs every tick, so the hub's pollCount keeps moving even when
         * neither magnet changes, which is what makes a stalled collector visible in `sensor.status`. */
        if (hallOk) {
            DaguHallSample hall{};
            if (dagu_hall_poll(&hall)) {
                dagu_sensor_hub_update_hall(&hall);
                dagu_lid_clamshell_update(&hall);
            }
        }

        if ((tick % kSlowTicks) == 0u) {
            /* Fuel: a zeroed sample on a failed read, but it is only pushed with ok = false so the hub keeps
             * the last good values instead of publishing a 0% battery. */
            DaguFuelSample fuel{};
            BOOL fuelValid = false;
            if (fuelOk) {
                fuelValid = dagu_fuel_gauge_poll(&fuel);
                dagu_sensor_hub_update_fuel(&fuel, fuelValid);
            }

            DaguPmicSample pmic{};
            BOOL pmicValid = false;
            if (pmicOk) {
                pmicValid = dagu_pmic_power_poll(&pmic);
                dagu_sensor_hub_update_pmic(&pmic, pmicValid);
            }

            /* The fuel gauge decides capacity; the charger alone still drives adapter/charging state, which
             * is why a null fuel sample is allowed after the first publish (never before, see DaguPowerSource.h). */
            if (powerStarted) {
                dagu_power_source_publish(fuelValid ? &fuel : nullptr, pmicValid ? &pmic : nullptr);
            }
        }

        /* Motion feeds the owned HID devices on every other tick: the gravity vector only has to be
         * re-stated, never changed, so 50 Hz keeps every rotation consumer happy at half the cost of
         * running it on the hall heartbeat. */
        if (motionOk && (tick % kMotionTicks) == 0u) {
            dagu_sensor_hid_tick();
        }

        /* M5 charging (package/Power/charging): one charger tick, counted from this heartbeat. On the
         * ticks that do not poll it is a compare and an add; the pass that does run (every 100 ticks,
         * 1 s) re-reads the four whitelisted registers, re-evaluates the software JEITA bands from the
         * fuel snapshot above and writes only what changed. Weak like every other edge between these
         * two archives: a build without the charger runs the sensors exactly as before. */
        if (dagu_charging_tick != nullptr) {
            dagu_charging_tick();
        }

        IOSleep(kTickMs);
    }
}

/* ---- probe entry point ---------------------------------------------------- */

extern "C" VOID dagu_sensors_probe(VOID)
{
    /* `dagu-sensors=<mask>`: 1 hall, 2 fuel, 4 PMIC, 8 motion (DaguSensorTypes.h), 15 = P0 default.
     * Absent or zero means the sensors are not part of this boot; nothing below runs, and the archive
     * stays inert even though the board glue force-loads it. */
    UINT32 mask = 0;
    if (!PE_parse_boot_argn("dagu-sensors", &mask, sizeof(mask))) {
        return;
    }
    if (mask == 0u) {
        return;
    }
    /* Claim the call before doing anything observable: a second probe must return here, and a failed thread
     * start releases the claim so a later call may retry. */
    if (__atomic_exchange_n(&gProbeStarted, 1u, __ATOMIC_ACQ_REL) != 0u) {
        return;
    }

    /* Default log mask for this module: the five sub-bits the sensors print (hub/hall/fuel/pmic/motion) get
     * I/W/E, read back and OR-ed so no earlier module's mask is dropped. `dagu-log-sensor-{v,d,i,w,e}`
     * overrides; motion's 50 Hz stream is VERBOSE, so it stays quiet unless asked for. */
    {
        const UINT64 ownSubs = DEBUGUTIL_SUB_BIT(SENSOR_HUB) | DEBUGUTIL_SUB_BIT(SENSOR_HALL) |
                               DEBUGUTIL_SUB_BIT(SENSOR_FUEL) | DEBUGUTIL_SUB_BIT(SENSOR_PMIC) |
                               DEBUGUTIL_SUB_BIT(SENSOR_MOTION);
        constexpr UINT32 levels = MASK_I | MASK_W | MASK_E;
        for (UINT32 lvl = LVL_V; lvl < LVL_COUNT; lvl++) {
            if ((levels & (1u << lvl)) == 0u) continue;
            const LevelIdx level = static_cast<LevelIdx>(lvl);
            DebugUtil::SetMask(TAG_SENSOR, level, DebugUtil::GetMask(TAG_SENSOR, level) | ownSubs);
        }
        DebugUtil::ApplyBootArgs(TAG_SENSOR, MASK_ALL);
    }

    /* The hub records the requested mask and opens its own sub-bit; it owns no hardware and no thread, so it
     * comes up before anything can push a sample at it. */
    dagu_sensor_hub_init(mask);

    /* DaguPowerSource is the only IOKit class in package/Sensors, and it needs no staging here: its
     * own __DATA,__mod_init_func entry (kept by scripts/dagu/dagu-sensors.py) registers the metaclass
     * during XNU's single-threaded early boot, right after IOPMPowerSource -- the DaguGpuBringUpService
     * path. The one class here that does need a staging window is DaguSensorHid (its parent lives in
     * IOHIDFamily); its preModLoad/postModLoad runs below, on this thread, in sequence with every other
     * staging pair of the boot -- never on the poll thread. */

    /* Motion HID is staged here, on this thread, and *before* the poll thread exists: it is the only
     * collector that calls OSKextLoadKextWithIdentifier + OSMetaClass::preModLoad()/postModLoad(), and
     * doing that from a background thread is what let it race the display/GPU kext loads (sKextLock vs
     * sStalledClassesLock, AB-BA). This call site sits just below dagu_touch_probe(), which has already
     * loaded IOHIDFamily, and inside the same display-late-probe sequence that runs every other staging
     * pair, so those loads are strictly ordered. The answer goes to the thread through gMotionOk; the
     * thread only reads it. */
    if ((mask & DAGU_SENS_MOTION) != 0u) {
        __atomic_store_n(&gMotionOk, dagu_sensor_hid_start() ? TRUE : FALSE, __ATOMIC_RELEASE);
    }

    /* One background thread for every collector: the hall pads are polled on it, and the slower I2C/SPMI
     * passes ride the same loop, so the sensors never compete with each other for the two buses. */
    thread_t worker = THREAD_NULL;
    const kern_return_t created = kernel_thread_start(daguSensorThread, (VOID *)(UINTPTR)mask, &worker);
    if (created != KERN_SUCCESS) {
        __atomic_store_n(&gProbeStarted, 0u, __ATOMIC_RELEASE);
        LOG_ERROR(TAG_SENSOR, SENSOR_HUB, "kernel_thread_start failed rc=%d\n", (INT32)created);
        return;
    }
    thread_deallocate(worker);
    LOG_DEBUG(TAG_SENSOR, SENSOR_HUB, "poll thread started mask=0x%x\n", (UINT32)mask);
}

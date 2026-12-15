// SPDX-License-Identifier: BSD-2-Clause-Patent
// Sensors probe: the one entry point that brings package/Sensors up, `dagu-sensors=<mask>`.
//
// The hub, the lid/clamshell policy and the two collectors own no boot-arg gate of their own: this
// file parses the mask once, opens the TAG_SENSOR log sub-bits, and then hands the actual polling to
// a single background thread. Same shape as package/Backlight/DaguBacklightProbe.cpp and
// package/Buttons/DaguButtonsRuntime.cpp, for the same reason: the board glue
// (Display/DaguDisplayGlue.cpp, next to dagu_buttons_probe) calls this from the display-late probe,
// and a probe that returns quickly is what keeps that path short.
//
// Hardware scope: this file only ever touches the two TLMM hall pads (qcom/hall/DaguHall.cpp) and
// the synthetic motion HID (simulated/motion/DaguSensorHid.cpp). The battery stack -- BQ27Z561 fuel
// gauge, PM8150B/qpnp-smb5 charger mirror, IOPMPowerSource -- is package/Power/battery's, so the
// probe runs no I2C pass, no SPMI observer pass, no charger tick, and there is no weak edge into
// package/Power/charging any more.
//
// One exception to "the thread does the work": the motion HID (DaguSensorHid.cpp) is staged by the
// probe itself, before the thread exists, because its OSKextLoadKextWithIdentifier +
// preModLoad/postModLoad pair has to stay serialized with every other staging pair of the boot --
// running it from the poll thread is what let it overlap the display/GPU kext loads (sKextLock vs
// sStalledClassesLock, AB-BA). The poll thread therefore contains no kext load and no metaclass
// staging at all.
//
// D-019 gates this file is written against:
//   - "types.h" only: UINT8/UINT16/UINT32/INT32/UINTN/BOOL/CHAR8/VOID;
//   - DebugUtil v2 only: LOG_*(TAG_SENSOR, SENSOR_*, ...), never a direct console write;
//   - no non-trivial static constructors: the only file-scope object with storage is a
//     zero-initialised scalar and everything else is a constexpr constant, so this object
//     contributes nothing to __DATA,__mod_init_func and defines no __GLOBAL__sub_I_*
//     (scripts/dagu/dagu-sensors.py proves both);
//   - warning-clean under -Wall -Wextra -Werror -fno-exceptions -fno-rtti.
//
// Threading: exactly one poll thread per boot. `gProbeStarted` is the idempotence guard
// (compare-exchange, so a second probe call -- another entry point, a re-run of the boot arg --
// cannot start a second poller), and the thread is the only caller of the collectors: the hall poll
// is the hub's 10 ms heartbeat and the motion tick is 25 Hz, both driven from this one loop so the
// two never race each other's state.
//
// Cost: one TLMM read pair every 10 ms (hall) and one already-built report push every 40 ms
// (motion). Nothing here writes a pad ctl word; the only writes in this tree are the HID reports
// DaguSensorHid.cpp already owns.
#include "types.h"
#include "DaguSensorTypes.h"
#include "DaguSensorHub.h"
#include "../simulated/motion/DaguSensorHid.h"
#include "../_Qcom/hall/DaguHall.h"
#include "../_Qcom/hall/DaguLidClamshell.h"
#include "DebugUtil/DebugUtil.h"
#include <IOKit/IOLib.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>

/* 1 once a probe call has claimed the boot arg. Zero-initialised BSS: no constructor, and the CAS
 * below is the whole protocol -- the probe is called from one thread, but the guard is what makes a
 * second call a no-op rather than a second poll thread. */
static volatile UINT32 gProbeStarted = 0;

/* What dagu_sensor_hid_start() returned, decided by the probe before the poll thread is started and
 * read (never written) by it. Zero-initialised BSS like gProbeStarted: no constructor, so this object
 * adds nothing to __DATA,__mod_init_func and defines no __GLOBAL__sub_I_*. FALSE means either the
 * motion bit was not asked for or the staging failed; both are equally non-fatal to the rest of the
 * hub. */
static volatile BOOL gMotionOk = FALSE;

/* ---- poll thread ---------------------------------------------------------- */

static constexpr UINT32 kTickMs = 10u;
/* The motion HID reports at 25 Hz: four 10 ms ticks, matching the reference gts7xlwifi cadence. */
static constexpr UINT32 kMotionTicks = 4u;

static VOID daguSensorThread(VOID *arg, wait_result_t waitResult)
{
    (VOID)waitResult;
    /* The mask travels as the thread's cookie: one UINT32, already validated by the probe. */
    const UINT32 mask = (UINT32)(UINTPTR)arg;

    /* The hall collector installs itself only when its bit is set, and a false result is not fatal:
     * one unmapped pad still leaves the rest of the hub running. The lid policy is the hall
     * module's consumer, so it comes up exactly when the pads did. */
    const BOOL hallOk = ((mask & DAGU_SENS_HALL) != 0u) && dagu_hall_init();
    if (hallOk) {
        dagu_lid_clamshell_init();
    }
    /* The synthetic motion persona is the only IOKit class here, and it is the one piece this
     * thread must not stage: DaguSensorHid.cpp loads IOHIDFamily + IOHIDEventDriver and calls
     * OSMetaClass::preModLoad()/postModLoad(), i.e. exactly the lock order that must never overlap
     * an OSKextLoadKextWithIdentifier(). The probe staged it synchronously before this thread
     * existed (same serialized sequence as the KeyStore/Display/Touch probes) and the answer
     * travelled in through gMotionOk -- read-only here, and as non-fatal as an unmapped pad when it
     * is FALSE. */
    const BOOL motionOk = __atomic_load_n(&gMotionOk, __ATOMIC_ACQUIRE);

    LOG_INFO(TAG_SENSOR, SENSOR_HUB, "probe started mask=0x%x hall=%u motion=%u\n",
             (UINT32)mask, (UINT32)hallOk, (UINT32)motionOk);

    /* Nothing came up: do not hold a kernel thread for the whole boot, and do not let
     * `sensor.status` claim samples that will never arrive. */
    if (!hallOk && !motionOk) {
        return;
    }

    for (UINT32 tick = 0;; tick++) {
        /* The hall poll is the heartbeat: it runs every tick, so the hub's pollCount keeps moving
         * even when neither magnet changes, which is what makes a stalled collector visible in
         * `sensor.status`. The hub republishes sensor.hall.lid / tablet only on an edge. */
        if (hallOk) {
            DaguHallSample hall{};
            if (dagu_hall_poll(&hall)) {
                dagu_sensor_hub_update_hall(&hall);
                dagu_lid_clamshell_update(&hall);
            }
        }

        /* Motion feeds the owned HID devices every fourth tick: the gravity vector only has to be
         * re-stated, never changed, so 25 Hz keeps every rotation consumer happy at half the cost of
         * the old 50 Hz stream. The driver's counters go into HWMonitor's DETAIL nodes on the same
         * cadence; the hub itself skips the publish while DETAIL is masked off. */
        if (motionOk && ((tick % kMotionTicks) == 0u)) {
            dagu_sensor_hid_tick();

            DaguMotionStatus motion{};
            if ((dagu_sensor_motion_get_status != nullptr) &&
                dagu_sensor_motion_get_status(&motion)) {
                dagu_sensor_hub_update_motion(&motion);
            }
        }

        IOSleep(kTickMs);
    }
}

/* ---- probe entry point ---------------------------------------------------- */

extern "C" VOID dagu_sensors_probe(VOID)
{
    /* `dagu-sensors=<mask>`: 1 hall, 8 motion (DaguSensorTypes.h). Bits 2 and 4 are the retired
     * fuel/PMIC selects and are ignored -- the committed `dagu-sensors=15` therefore still brings up
     * every collector this tree has. Absent or zero means the sensors are not part of this boot;
     * nothing below runs, and the archive stays inert even though the board glue force-loads it. */
    UINT32 mask = 0;
    if (!PE_parse_boot_argn("dagu-sensors", &mask, sizeof(mask))) {
        return;
    }
    if (mask == 0u) {
        return;
    }
    /* Claim the call before doing anything observable: a second probe must return here, and a failed
     * thread start releases the claim so a later call may retry. */
    if (__atomic_exchange_n(&gProbeStarted, 1u, __ATOMIC_ACQ_REL) != 0u) {
        return;
    }

    /* Default log mask for this module: the three sub-bits the sensors print (hub/hall/motion) get
     * I/W/E, read back and OR-ed so no earlier module's mask is dropped. `dagu-log-sensor-{v,d,i,w,e}`
     * overrides; motion's 25 Hz stream is VERBOSE, so it stays quiet unless asked for. */
    {
        const UINT64 ownSubs = DEBUGUTIL_SUB_BIT(SENSOR_HUB) | DEBUGUTIL_SUB_BIT(SENSOR_HALL) |
                               DEBUGUTIL_SUB_BIT(SENSOR_MOTION);
        constexpr UINT32 levels = MASK_I | MASK_W | MASK_E;
        for (UINT32 lvl = LVL_V; lvl < LVL_COUNT; lvl++) {
            if ((levels & (1u << lvl)) == 0u) continue;
            const LevelIdx level = static_cast<LevelIdx>(lvl);
            DebugUtil::SetMask(TAG_SENSOR, level, DebugUtil::GetMask(TAG_SENSOR, level) | ownSubs);
        }
        DebugUtil::ApplyBootArgs(TAG_SENSOR, MASK_ALL);
    }

    /* The hub records the requested mask, opens its own sub-bit and registers the HWMonitor value
     * slots. It owns no hardware and no thread, so it comes up before anything can push a sample at
     * it. */
    dagu_sensor_hub_init(mask);

    /* Motion HID is staged here, on this thread, and *before* the poll thread exists: it is the only
     * collector that calls OSKextLoadKextWithIdentifier + OSMetaClass::preModLoad()/postModLoad(),
     * and doing that from a background thread is what let it race the display/GPU kext loads
     * (sKextLock vs sStalledClassesLock, AB-BA). This call site sits just below dagu_touch_probe(),
     * which has already loaded IOHIDFamily, and inside the same display-late-probe sequence that runs
     * every other staging pair, so those loads are strictly ordered. The answer goes to the thread
     * through gMotionOk; the thread only reads it. */
    if ((mask & DAGU_SENS_MOTION) != 0u) {
        __atomic_store_n(&gMotionOk, dagu_sensor_hid_start() ? TRUE : FALSE, __ATOMIC_RELEASE);
    }

    /* One background thread for both collectors: the hall pads are polled on it and the motion HID
     * report rides the same loop, so the two never race each other's state. */
    thread_t worker = THREAD_NULL;
    const kern_return_t created = kernel_thread_start(daguSensorThread, (VOID *)(UINTPTR)mask,
                                                      &worker);
    if (created != KERN_SUCCESS) {
        __atomic_store_n(&gProbeStarted, 0u, __ATOMIC_RELEASE);
        LOG_ERROR(TAG_SENSOR, SENSOR_HUB, "kernel_thread_start failed rc=%d\n", (INT32)created);
        return;
    }
    thread_deallocate(worker);
    LOG_DEBUG(TAG_SENSOR, SENSOR_HUB, "poll thread started mask=0x%x\n", (UINT32)mask);
}

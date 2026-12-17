/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Sensors sink: the one entry point plus the seven calls the rest of the hub makes into the
 * HID publishing layer of dagu (Xiaomi Pad 6, SM8250-AC, iPadOS 17.7.11-21H461).
 *
 * One IOHIDDevice subclass (`sink/DaguSensorHidSink.cpp`, the module's single STAGE_SRCS
 * object) publishes every HID sensor service this board has:
 *
 *   accel/gyro/orientation -- the v12h synthetic motion persona, unchanged: a gravity vector
 *                              derived from the bench-selected orientation instead of from a
 *                              sensor (dagu's LSM6DSO sits behind SLPI, which is not up);
 *   compass                 -- 0x20/0x8b, Report ID 3, three INT16 0x0485..0x0487, exponent -1;
 *   temperature             -- 0x20/0x33, Report ID 3, one INT16 0x0434, exponent -2, published
 *                              under the mandatory "Dagu SoC Temp" name.
 *
 * Each device is created only when its `dagu-sensors` mask bit is set
 * (DAGU_SENS_MOTION / DAGU_SENS_COMPASS / DAGU_SENS_TEMP), so `dagu-sensors=15`
 * (HALL|MOTION) still publishes exactly the three v12h devices and nothing else. ALS,
 * Proximity and Barometer have no proven descriptor yet (S1-B); their bits only produce one
 * INFO line -- the sink never guesses a report layout.
 *
 * Staging: the metaclass is registered between OSMetaClass::preModLoad() and postModLoad()
 * (IOHIDDevice lives in com.apple.iokit.IOHIDFamily, an external kext, so registration cannot
 * happen during XNU's single-threaded early boot). scripts/dagu/module.mk compiles this file
 * with --stage-globalize __GLOBAL__sub_I_DaguSensorHidSink.cpp and strips its
 * __DATA,__mod_init_func slot, which is why the initializer below is declared under that exact
 * (source-file-derived) name: it must match `__GLOBAL__sub_I_$(notdir $(s))` in module.mk.
 *
 * Threading: dagu_sensor_hid_start() runs on the probe thread, *before* the poll thread
 * exists, so the kext load + staging pair never overlaps the display/GPU loads (sKextLock vs
 * sStalledClassesLock, AB-BA). dagu_sensor_hid_tick() runs on that single poll thread only.
 */
#ifndef DAGU_SENSOR_HID_SINK_H
#define DAGU_SENSOR_HID_SINK_H

#include "types.h"
#include "DaguMotionCore.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The deferred own initializer of DaguSensorHidSink.cpp: OSDefineMetaClassAndStructors puts the
 * metaclass registration in a module initializer, the staging step removes it from
 * __DATA,__mod_init_func, globalizes this symbol, and start() calls it between preModLoad and
 * postModLoad (same mechanism as dagu_hid_static_init). */
VOID dagu_sensor_hid_static_init(VOID) __asm__("__GLOBAL__sub_I_DaguSensorHidSink.cpp");

/* Loads IOHIDFamily + IOHIDEventDriver, stages the metaclass, waits up to 5 s for the first
 * IOHIDResource, then creates and starts the devices the mask asks for as its children.
 *
 * `mask` is the raw `dagu-sensors` value; only DAGU_SENS_MOTION / DAGU_SENS_COMPASS /
 * DAGU_SENS_TEMP select a device, and ALS/Proximity/Barometer are reported as deferred (their
 * hub channels are already live: `sensor.*` console + HWMonitor). Called once from the probe
 * thread; idempotent (a second call reports the first result).
 *
 * TRUE when at least one device is up -- a partial bring-up (say the compass instance fails)
 * still leaves the accelerometer reporting, because iPadOS needs the accel half first. FALSE
 * when the mask selects no publishable channel at all. */
BOOL dagu_sensor_hid_start(UINT32 mask);

/* One 40 ms service pass, called from DaguSensorHubProbe's poll thread only. While the event
 * drivers are still attaching it stamps their usage pairs and holds the stamp window open;
 * then it pushes the motion reports at 25 Hz (when reporting is enabled), the compass report
 * on every accepted hub update plus a 200 ms heartbeat, and the temperature report on every
 * accepted hub update plus a 1000 ms heartbeat. Does nothing before start(). */
VOID dagu_sensor_hid_tick(VOID);

/* ---- the console / command surface ---------------------------------------- */

/* Select the orientation the gravity vector is derived from
 * (DAGU_ORIENT_PORTRAIT / LANDSCAPE_LEFT / LANDSCAPE_RIGHT / UPSIDE_DOWN). Out-of-range values
 * are rejected with a WARN and change nothing. Also clears any dagu_sensor_motion_set_raw()
 * override: the two ways of describing "where down is" are alternatives, and the last wins. */
VOID dagu_sensor_motion_set_orient(UINT8 orient);

/* Publish a literal accelerometer triple (and the same triple on the orientation device)
 * instead of the orientation-derived gravity vector -- the bench calibration path. */
VOID dagu_sensor_motion_set_raw(INT16 x, INT16 y, INT16 z);

/* Stop/start the motion report stream without tearing the devices down. The compass and
 * temperature channels are independent of this switch: each has its own mask bit and its own
 * `sensor.src <kind> off` arbitration. */
VOID dagu_sensor_motion_set_enabled(BOOL enabled);

/* Select the timestamp mode the driver records (0 = none, 1 = 0xff15/1, 2 = 0xff15/2). The A/B
 * is informational: the orientation descriptor carries the 0xff15/02 field unconditionally, so
 * the stamp always rides inside Report 5 and no vtable patch is involved. Kept exported so the
 * console and USB command surface stay stable and `sensor.status` can print the mode. */
VOID dagu_sensor_motion_set_ts_mode(UINT8 tsMode);

/* Fill the frozen DaguMotionStatus contract (DaguMotionCore.h) from the live state. `gx/gy/gz`
 * are the triple actually last handed to the accelerometer, after any raw override.
 * TRUE when there is something to print: the start path was attempted and `out` was filled.
 * FALSE only before the first dagu_sensor_hid_start() (no probe at all), so `sensor.status`
 * shows no motion row rather than a row of zeroes. */
BOOL dagu_sensor_motion_get_status(DaguMotionStatus *out);

/* ---- the ambient-light host's live state ---------------------------------- */

/* What the ALS bridge actually managed to build. Plain POD, zero-initialised before main(), so the
 * sink gains no static constructor (module.mk counts __mod_init_func slots, and this file has
 * exactly one to strip).
 *
 *   dev      the ALS IOHIDDevice started (mask bit set and createDevice succeeded)
 *   stamped  its IOHIDEventDriver was found and its usage pairs published
 *   hasSvc   the dispatch target (IOHIDEventService) is non-null
 *   pub*     what the event driver *actually* advertises -- PrimaryUsagePage, PrimaryUsage and the
 *            DeviceUsagePairs count, read back from the registry instead of assumed. On the bench
 *            this is the evidence that decides whether the boot really has both (0xFF00, 0x04) and
 *            (0x20, 0x41) in the array the auto-brightness consumers match against.
 *   sent     dispatchAmbientLightSensorEvent calls made (type-12 events pushed to CoreBrightness)
 *   lastLux  integer lux of the last dispatch
 *
 * All zero means "this boot has no ALS host": `dagu-sensors=15` is exactly that case, and the hub
 * then has to print its status line byte for byte as before. */
typedef struct DaguAlsHidStatus {
    UINT32 dev;     /* 1 = the ALS IOHIDDevice started */
    UINT32 stamped; /* 1 = IOHIDEventDriver found and the usage pairs published */
    UINT32 hasSvc;  /* 1 = eventService (the dispatcher target) is non-null */
    UINT32 pubPage; /* PrimaryUsagePage read back from the event driver */
    UINT32 pubUsage;/* PrimaryUsage read back from the event driver */
    UINT32 pubPairs;/* DeviceUsagePairs count read back from the event driver */
    UINT32 sent;    /* dispatchAmbientLightSensorEvent call count */
    UINT32 lastLux; /* last integer lux passed to the dispatcher */
} DaguAlsHidStatus;

/* Fill `out` from the live ALS state. FALSE when this boot never ran a sink start (no probe at all)
 * or `out` is null, matching dagu_sensor_motion_get_status(); TRUE with dev == 0 is the ordinary
 * "the mask did not ask for the ALS host" answer. */
BOOL dagu_sensor_als_get_status(DaguAlsHidStatus *out);

#ifdef __cplusplus
}
#endif

#endif /* DAGU_SENSOR_HID_SINK_H */

/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* M1 Sensors Hub P0-4: the synthetic motion persona of dagu (Xiaomi Pad 6, SM8250-AC, iPadOS
 * 17.7.11-21H461), as one entry point plus the seven calls the rest of the hub makes into it.
 *
 * dagu's accelerometer/gyroscope sit behind SLPI (P1), so nothing on the AP can read them yet.
 * What iPadOS needs for native landscape ("display rotation follows the device") is not the real
 * sensor: it is a HID device whose gravity vector says where "down" is. This driver therefore
 * publishes three owned IOHIDDevice instances -- accelerometer, gyroscope, device orientation --
 * fed from the orientation the bench selects. The gravity vector, the 7-byte report layout and
 * the timestamp usage are decided in DaguMotionCore.h; this file owns only IOKit.
 *
 * Three pieces, one header:
 *   DaguSensorHid.cpp        the IOHIDDevice subclass (x3) and the exporters below. The 0xff15
 *                            timestamp needs no vtable work: the orientation descriptor declares a
 *                            0xff00/0x23 collection with a 0xff15/0x02 field, so the event driver
 *                            attaches the timestamp child itself;
 *   DaguSensorHubProbe.cpp   calls dagu_sensor_hid_start() once when `dagu-sensors` has the
 *                            DAGU_SENS_MOTION bit, then dagu_sensor_hid_tick() every 20 ms from its
 *                            single poll thread;
 *   DaguSensorHub.cpp        routes `sensor.orient` / `sensor.motion` into the four setters and
 *                            prints `sensor.status`'s motion row from dagu_sensor_motion_get_status().
 *
 * Staging: DaguSensorHid's metaclass is registered between OSMetaClass::preModLoad() and
 * postModLoad() (its base class IOHIDDevice lives in com.apple.iokit.IOHIDFamily, an external
 * kext, so the registration cannot happen during XNU's early single-threaded boot). That is why
 * scripts/dagu/dagu-sensors.py compiles this file, strips its __DATA,__mod_init_func slot,
 * globalizes __GLOBAL__sub_I_DaguSensorHid.cpp and gates on both -- exactly the DaguHidInput /
 * DaguBacklight staging: the metaclass is registered by hand, never at early boot.
 *
 * Optional boot args (all default to the values below, so `dagu-sensors=15` alone is enough):
 *   dagu-motion-off=1              start with reporting disabled;
 *   dagu-motion-orient=<p|ll|lr|ud>  initial orientation;
 *   dagu-motion-ts=<0|1|2>         0xff15 timestamp mode (0 = none, 1 = 0xff15/1, 2 = 0xff15/2).
 * The last two exist because the 21H461 timestamp usage still needs an on-device A/B
 * (0xff15/1 per IOHIDFamily's accept list vs 0xff15/2 per the proven gts7xlwifi config).
 */
#ifndef DAGU_SENSOR_HID_H
#define DAGU_SENSOR_HID_H

#include "types.h"
#include "DaguMotionCore.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The deferred own initializer of DaguSensorHid.cpp: OSDefineMetaClassAndStructors puts the
 * metaclass registration in a module initializer, scripts/dagu/dagu-sensors.py removes it from
 * __DATA,__mod_init_func, globalizes the symbol under this name and this is how start() runs it
 * between preModLoad and postModLoad (same mechanism as dagu_hid_static_init). */
VOID dagu_sensor_hid_static_init(VOID) __asm__("__GLOBAL__sub_I_DaguSensorHid.cpp");

/* ---- the owned HID devices ------------------------------------------------ */

/* Loads IOHIDFamily + IOHIDEventDriver, stages the metaclass, waits up to 5 s for the first
 * IOHIDResource, then creates and starts the three devices as its children. Called once from
 * the poll thread; idempotent (a second call reports the first result). TRUE when at least one
 * device is up -- a partial bring-up (say the orientation instance fails) still leaves the
 * accelerometer reporting, because iPadOS needs the accel half first. */
BOOL dagu_sensor_hid_start(VOID);

/* One 20 ms service pass, called from DaguSensorHubProbe's poll thread only. While the three
 * event drivers are still attaching it stamps their usage pairs and installs the timestamp
 * wrapper; once reporting is enabled it then pushes one 7-byte Report ID 3 to each device
 * (gravity vector to accel and orientation, zeroes to gyro). Does nothing before start(). */
VOID dagu_sensor_hid_tick(VOID);

/* ---- the console / command surface ---------------------------------------- */

/* Select the orientation the gravity vector is derived from
 * (DAGU_ORIENT_PORTRAIT / LANDSCAPE_LEFT / LANDSCAPE_RIGHT / UPSIDE_DOWN). Out-of-range values
 * are rejected with a WARN and change nothing. This also clears any dagu_sensor_motion_set_raw()
 * override: the two ways of describing "where down is" are alternatives, and the last one wins. */
VOID dagu_sensor_motion_set_orient(UINT8 orient);

/* Publish a literal accelerometer triple (and the same triple on the orientation device) instead
 * of the orientation-derived gravity vector -- the bench calibration path for the axis signs. */
VOID dagu_sensor_motion_set_raw(INT16 x, INT16 y, INT16 z);

/* Stop/start the 50 Hz report stream without tearing the devices down. */
VOID dagu_sensor_motion_set_enabled(BOOL enabled);

/* Select the timestamp mode the driver records (0 = none, 1 = 0xff15/1, 2 = 0xff15/2). The A/B is
 * informational since v12c: the orientation descriptor carries the 0xff15/02 field unconditionally, so
 * the stamp always rides inside Report 5 and no vtable patch is involved. Kept exported so the console
 * and USB command surface stay stable, and so `sensor.status` can print which mode the boot asked for. */
VOID dagu_sensor_motion_set_ts_mode(UINT8 tsMode);

/* Fill the frozen DaguMotionStatus contract (DaguMotionCore.h) from the live state. `gx/gy/gz`
 * are the triple actually last handed to the accelerometer, after any raw override.
 * TRUE when there is something to print: the start path was attempted and `out` was filled.
 * FALSE only before the first dagu_sensor_hid_start() (motion bit off, or no probe at all), so
 * `sensor.status` shows no motion row rather than a row of zeroes. */
BOOL dagu_sensor_motion_get_status(DaguMotionStatus *out);

#ifdef __cplusplus
}
#endif

#endif /* DAGU_SENSOR_HID_H */

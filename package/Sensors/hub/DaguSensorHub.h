/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Sensors hub: the single aggregation point for the dagu sensor collectors.
 *
 * The hub is deliberately the dumbest layer in package/Sensors: it owns no hardware, no
 * IOKit class and no thread. Collectors push one sample per poll; the reporting layers
 * (`sensor.*` console, HWMonitor nodes) read a merged snapshot. That split is what lets the
 * whole file compile on the host: everything here is C++ over "types.h", DebugUtil v2 and
 * the HWMonitor value-slot API, so a unit test can drive hall/motion data through the same
 * code the kernel runs and check both the `sensor.status` text and the published nodes.
 *
 * Battery is not part of this contract any more: the fuel gauge, the charger mirror and
 * IOPMPowerSource moved to package/Power/battery, so there is no fuel/PMIC sample here, no
 * battery-temperature export and no reverse hook into package/Power/charging.
 *
 * Concurrency: writers publish through a seqlock -- the even->odd compare-exchange on gSeq
 * is also the writer turnstile, so exactly one collector stores at a time while gSeq stays
 * odd -- and dagu_sensor_hub_snapshot() re-reads the counter and retries, so a reader never
 * blocks a 10 ms hall poll and never returns a half-updated struct. No lock object is taken:
 * the counter itself is the whole protocol.
 *
 * HWMonitor: the hub registers four value slots once, in dagu_sensor_hub_init(), and then
 * publishes through the handles (never through a path lookup):
 *   sensor.hall.lid       group "sensor", U64, BASIC  -- published on the first sample and on
 *   sensor.hall.tablet    group "sensor", U64, BASIC     every settled transition (zero delay)
 *   sensor.motion.orient  group "sensor", STR, DETAIL -- published only while the group mask
 *   sensor.motion.reports group "sensor", U64, DETAIL    has DETAIL enabled (default: off)
 * BASE nodes are on by default, so the lid state is visible to `hwmon.read`/HUD from the
 * moment the first hall poll lands; the DETAIL pair stays completely silent until an operator
 * opens the level (`hwmon.mask sensor 3`), which is what keeps a 25 Hz counter out of every
 * default dump.
 *
 * Linkage: the update/init/snapshot entry points are C++ (only C++ callers exist); the
 * console command handler and the hooks the hub calls back into are extern "C".
 */
#ifndef DAGU_SENSOR_HUB_H
#define DAGU_SENSOR_HUB_H

#include "DaguSensorTypes.h"
#include "../simulated/motion/DaguMotionCore.h"
#include "types.h"

/* Bring the hub up once, recording which collectors the probe enabled
 * (`dagu-sensors=<DAGU_SENS_* mask>`) and registering the four HWMonitor value slots. First
 * call configures the TAG_SENSOR log masks (SENSOR_HUB at INFO/WARN/ERROR, overridable by
 * `dagu-log-sensor-{v,d,i,w,e}`) and declares the "sensor" group default (BASIC only, so the
 * motion DETAIL nodes start disabled); later calls only OR in more mask bits, so collectors
 * may call it in any order without wiping each other's samples. Idempotent for the slots: a
 * second call keeps the handles and never re-registers (which would invalidate them). */
VOID dagu_sensor_hub_init(UINT32 activeMask);

/* Push the latest hall sample. Counts as one poll round (the hub's heartbeat), so it
 * should be called on every 10 ms hall poll, not only when the state settles. The first
 * sample and every settled transition also publish sensor.hall.lid / sensor.hall.tablet. */
VOID dagu_sensor_hub_update_hall(const DaguHallSample *s);

/* Push the motion driver's live state (DaguMotionCore.h's DaguMotionStatus) so the hub can
 * refresh sensor.motion.orient / sensor.motion.reports. Called from the poll thread after
 * dagu_sensor_hid_tick(), and from the console after an orientation change. A null sample is
 * ignored. Both nodes are DETAIL and the publish is skipped entirely (not queued) while the
 * "sensor" group mask keeps DETAIL closed. */
VOID dagu_sensor_hub_update_motion(const DaguMotionStatus *s);

/* Copy the merged view out. Never blocks, may retry internally against a concurrent write;
 * a null out is ignored. */
VOID dagu_sensor_hub_snapshot(DaguSensorSnapshot *out);

/* Console command handler for the `sensor.*` family:
 *   sensor.status | sensor.lid <open|close|auto>
 *   sensor.orient <p|ll|lr|ud> | sensor.orient raw <x> <y> <z>
 *   sensor.motion <on|off> | sensor.motion ts <0|1|2>
 *   sensor.help
 * Returns true only for those commands. Any other line -- including a `sensor.` command
 * this revision does not know -- returns false, so the caller's dispatcher keeps ownership
 * of everything it normally handles. */
extern "C" BOOL dagu_sensors_handle_command(const CHAR8 *cmd,
                                            VOID (*emit)(VOID *ctx, const CHAR8 *str),
                                            VOID *ctx);

/* Hook the hub calls into, owned by qcom/hall/DaguHall.cpp. Weak on purpose: the hub is
 * linked in before DaguHall, and `sensor.lid` / `sensor.status` must still answer (with
 * "not loaded" / -1) on a build that has no hall collector. */
extern "C" VOID dagu_hall_set_override(UINT8 mode) __attribute__((weak));

/* ---- M1 P0-4: the synthetic motion persona -------------------------------- */

/* dagu has no readable accelerometer, so motion here is a scenario driver: the orientation
 * the bench selects becomes a gravity vector published through a HID device
 * (simulated/motion/DaguSensorHid.cpp). The hub only routes console commands into it, which
 * is why these are weak like the hook above -- that driver may simply not be linked in.
 *
 * The four setters mirror the four things `sensor.orient` / `sensor.motion` can change; each
 * is also reachable through the boot args the driver itself parses, so the console is a
 * debug affordance, not the only way in. */
extern "C" VOID dagu_sensor_motion_set_orient(UINT8 orient) __attribute__((weak));
extern "C" VOID dagu_sensor_motion_set_raw(INT16 x, INT16 y, INT16 z) __attribute__((weak));
extern "C" VOID dagu_sensor_motion_set_enabled(BOOL enabled) __attribute__((weak));
extern "C" VOID dagu_sensor_motion_set_ts_mode(UINT8 tsMode) __attribute__((weak));

/* Fill `out` with the driver's live state; true only when the driver answers. A null hook or
 * a false return makes `sensor.status` print no motion line at all, rather than a row of
 * zeroes that would read as "device present but dead". */
extern "C" BOOL dagu_sensor_motion_get_status(DaguMotionStatus *out) __attribute__((weak));

#endif /* DAGU_SENSOR_HUB_H */

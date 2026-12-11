/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* M1 Sensors Hub P0-1: the single aggregation point for the dagu sensor collectors.
 *
 * The hub is deliberately the dumbest layer in package/Sensors: it owns no hardware, no
 * IOKit class and no thread. Collectors push one sample per poll; the reporting layer (the
 * IOHIDDevice / IOPMPowerSource side) and the USB console read a merged snapshot. That
 * split is what lets the whole file compile on the host: everything here is C++ over
 * "types.h" plus DebugUtil v2, so a unit test can drive hall/fuel/PMIC data through the
 * same code the kernel runs and check the `sensor.status` text without a device.
 *
 * Concurrency: writers publish through a seqlock -- the even->odd compare-exchange on gSeq
 * is also the writer turnstile, so exactly one collector stores at a time while gSeq stays
 * odd -- and dagu_sensor_hub_snapshot() re-reads the counter and retries, so a reader never
 * blocks a 10 ms hall poll and never returns a half-updated struct. No lock object is taken:
 * the counter itself is the whole protocol.
 *
 * Linkage: the update/init/snapshot entry points are C++ (only C++ callers exist); the
 * console command handler and the two hooks the hub calls back into are extern "C".
 */
#ifndef DAGU_SENSOR_HUB_H
#define DAGU_SENSOR_HUB_H

#include "DaguMotionCore.h"
#include "DaguSensorTypes.h"
#include "types.h"

/* Bring the hub up once, recording which collectors the probe enabled
 * (`dagu-sensors=<DAGU_SENS_* mask>`). First call configures the TAG_SENSOR log masks
 * (SENSOR_HUB at INFO/WARN/ERROR, overridable by `dagu-log-sensor-{v,d,i,w,e}`); later
 * calls only OR in more mask bits, so collectors may call it in any order without wiping
 * each other's samples. */
VOID dagu_sensor_hub_init(UINT32 activeMask);

/* Push the latest hall sample. Counts as one poll round (the hub's heartbeat), so it
 * should be called on every 10 ms hall poll, not only when the state settles. */
VOID dagu_sensor_hub_update_hall(const DaguHallSample *s);

/* Push the latest BQ27Z561 sample. ok = false (I2C timeout, absent gauge, bad checksum)
 * bumps fuelErrors and keeps the last good sample instead of publishing a zeroed one. */
VOID dagu_sensor_hub_update_fuel(const DaguFuelSample *s, BOOL ok);

/* Push the latest qpnp-smb5 sample; same error rule as the fuel gauge. */
VOID dagu_sensor_hub_update_pmic(const DaguPmicSample *s, BOOL ok);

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

/* Hooks the hub calls into, both owned by later P0 layers. They are weak on purpose: the
 * hub is linked in before DaguHall / DaguPowerSource, and `sensor.lid` / `sensor.status`
 * must still answer (with "not loaded" / -1) on a build that has neither. */
extern "C" VOID dagu_hall_set_override(UINT8 mode) __attribute__((weak));
extern "C" INT32 dagu_power_source_match_status(VOID) __attribute__((weak));

/* ---- M1 P0-4: the synthetic motion persona -------------------------------- */

/* dagu has no readable accelerometer, so motion here is a scenario driver: the orientation
 * the bench selects becomes a gravity vector published through a HID device
 * (DaguSensorHid.cpp). The hub only routes console commands into it, which is why these are
 * weak like the hooks above -- that driver may simply not be linked in.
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

/* ---- M5 charging: the one read-only hook the charger driver takes from here ------- */

/* Battery temperature in 0.1 degC from the current valid fuel snapshot (signed: -50 = -5.0 C).
 * Returns 0 when *outDeciC is valid, -1 when there is no reading (hub not initialised, gauge
 * never answered, or a null out pointer). package/Power/charging weak-imports it, so the
 * charger archive links on a build without Sensors and then falls back to its temp-na row.
 * Reads the published snapshot only: no allocation, no lock, no hardware access. */
extern "C" INT32 dagu_sensor_get_battery_temp_dc(INT32 *outDeciC);

#endif /* DAGU_SENSOR_HUB_H */

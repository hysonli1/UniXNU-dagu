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
 * HWMonitor: the hub registers twelve value slots once, in dagu_sensor_hub_init(), and then
 * publishes through the handles (never through a path lookup):
 *   sensor.hall.lid       group "sensor", U64, BASIC  -- published on the first sample and on
 *   sensor.hall.tablet    group "sensor", U64, BASIC     every settled transition (zero delay)
 *   sensor.motion.orient  group "sensor", STR, DETAIL -- published only while the group mask
 *   sensor.motion.reports group "sensor", U64, DETAIL    has DETAIL enabled (default: off)
 *   sensor.accel.vec      group "sensor", STR, DETAIL -- the live hw motion sample, "x,y,z" in
 *   sensor.gyro.vec       group "sensor", STR, DETAIL    milli-g / milli-rad/s (S3-3)
 *   sensor.als.lux        group "sensor", U64, DETAIL -- effective value of the S1-A channels,
 *   sensor.mag.vec        group "sensor", STR, DETAIL    republished on every accepted hw/sim
 *   sensor.temp.soc       group "sensor", I64, DETAIL    sample and on `sensor.src`; a channel
 *   sensor.prox.near      group "sensor", U64, DETAIL    with no effective source publishes
 *   sensor.baro.pa        group "sensor", U64, DETAIL    nothing (the old value goes stale)
 *   sensor.als.rear_lux   group "sensor", U64, DETAIL -- the SLPI rear (BU27030) ALS stream,
 *                                                        published per live sample (S3-3)
 * BASE nodes are on by default, so the lid state is visible to `hwmon.read`/HUD from the
 * moment the first hall poll lands; the DETAIL nodes stay completely silent until an operator
 * opens the level (`hwmon.mask sensor 3`), which is what keeps both a 25 Hz counter and the
 * per-sample publishes out of every default dump.
 *
 * Linkage: the update/init/snapshot entry points are C++ (only C++ callers exist); the
 * console command handler and the hooks the hub calls back into are extern "C".
 */
#ifndef DAGU_SENSOR_HUB_H
#define DAGU_SENSOR_HUB_H

#include "DaguSensorTypes.h"
#include "../simulated/motion/DaguMotionCore.h"
#include "types.h"
/* S3-0: the SLPI/SSC cease-loss probe's record (DaguSlpiProbeState). The header is pure
 * C/C++ over "types.h" -- no IOKit, no MMIO -- so the hub's hosted suite still compiles
 * against it; only the two entry points below are weak. */
#include "../qcom/slpi/DaguSlpiProbe.h"

/* Bring the hub up once, recording which collectors the probe enabled
 * (`dagu-sensors=<DAGU_SENS_* mask>`), registering the twelve HWMonitor value slots and
 * seeding the five S1-A `sim` slots from DaguSimEnv.h (mode AUTO, so a boot with no physical
 * collector reports the bench value instead of "no data"). First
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

/* ---- S1-A: the five arbitrated environment/attitude channels -----------------
 *
 * Each channel carries two slots and one mode (DaguSensorTypes.h):
 *   hw   written by a physical collector (S2 tsens/adc5, S3 SLPI, hall-style pollers);
 *   sim  seeded from DaguSimEnv.h at init and refreshed by the `sensor.*` console;
 *   mode DAGU_SRC_AUTO (default) / HW / SIM / OFF, set by `sensor.src` or set_source().
 * The effective output is a pure function of those three (dagu_sensor_select_source), which
 * is why the getters below and the snapshot can never disagree.
 *
 * Every entry point is safe from any thread and never blocks: writers go through the same
 * seqlock as the hall sample, so exactly one of them stores at a time, and a reader retries
 * instead of waiting. The hub -- not the caller -- stamps `seq`: it increments on each
 * accepted update of that slot, so a Wave 2 sink can hold the last value it emitted and
 * skip a republish without comparing payloads. A null sample is ignored (a collector that
 * loses its bus must not publish a zeroed "sensor present but dead" sample).
 *
 * Each accepted update also republishes that channel's DETAIL HWMonitor value
 * (`sensor.als.lux`, `sensor.mag.vec`, `sensor.temp.soc`, `sensor.prox.near`,
 * `sensor.baro.pa`) with the *effective* value, which is a no-op while the "sensor" group
 * mask keeps DETAIL closed. */

VOID dagu_sensor_hub_update_als_hw(const DaguAlsSample *s);
VOID dagu_sensor_hub_update_als_sim(const DaguAlsSample *s);
VOID dagu_sensor_hub_update_compass_hw(const DaguCompassSample *s);
VOID dagu_sensor_hub_update_compass_sim(const DaguCompassSample *s);
VOID dagu_sensor_hub_update_temp_hw(const DaguTempSample *s);
VOID dagu_sensor_hub_update_temp_sim(const DaguTempSample *s);
VOID dagu_sensor_hub_update_prox_hw(const DaguProxSample *s);
VOID dagu_sensor_hub_update_prox_sim(const DaguProxSample *s);
VOID dagu_sensor_hub_update_baro_hw(const DaguBaroSample *s);
VOID dagu_sensor_hub_update_baro_sim(const DaguBaroSample *s);

/* Set one channel's arbitration mode. Consoles use this; collectors never do. An
 * out-of-range mode is stored as DAGU_SRC_AUTO (a corrupted byte must not silence a
 * channel), and an unknown kind is ignored. Republishing the channel's value slot happens
 * here too, so `sensor.src temp off` takes effect without waiting for the next sample. */
VOID dagu_sensor_hub_set_source(DaguSensorKind kind, DaguSensorSourceMode mode);

/* Resolve one channel and copy the winning sample out. Returns TRUE only when there is an
 * effective source; on FALSE `*out` is zeroed, so a caller can never mistake a stale local
 * for a fresh reading. `srcOut` (optional) receives the resolved source -- this is the
 * lock-free consumption point for the Wave 2 sink: hold the last (seq, src) pair and a
 * change in either one is the signal to build a new HID report. A null `out` returns FALSE
 * and touches nothing. */
BOOL dagu_sensor_hub_get_effective_als(DaguAlsSample *out, DaguSensorActiveSource *srcOut);
BOOL dagu_sensor_hub_get_effective_compass(DaguCompassSample *out,
                                           DaguSensorActiveSource *srcOut);
BOOL dagu_sensor_hub_get_effective_temp(DaguTempSample *out, DaguSensorActiveSource *srcOut);
BOOL dagu_sensor_hub_get_effective_prox(DaguProxSample *out, DaguSensorActiveSource *srcOut);
BOOL dagu_sensor_hub_get_effective_baro(DaguBaroSample *out, DaguSensorActiveSource *srcOut);

/* ---- S3-2 Wave 1B: the arbitrated hardware motion channel ------------------
 *
 * Motion has one physical slot and no `sim` sample: the synthetic side of the arbitration is the
 * HID driver's orient -> gravity table (DaguMotionCore.h), which always exists. That is why this
 * channel exposes only the hw door plus the resolver, and why DAGU_SRC_SIM resolves to
 * DAGU_ACTIVE_SIM with no sample to copy -- the sink answers SIM from its own table.
 *
 * `_update_motion_hw` is the collector's door (the SLPI/SEE motion stream, or a bench replay): it
 * stores the sample, stamps the hub-owned `seq` and refreshes the resolved source, exactly like
 * the five S1-A writers. A null sample is ignored. It never publishes an HWMonitor node: the
 * motion persona nodes are the HID driver's counters, not the raw sample.
 *
 * S3-3 adds the one exception: while the resolved source is DAGU_ACTIVE_HW it republishes the raw
 * vector pair `sensor.accel.vec` / `sensor.gyro.vec` (DETAIL, so a default BASIC boot still pays
 * one masked-off load per sample and nothing else).*/
VOID dagu_sensor_hub_update_motion_hw(const DaguMotionHwSample *s);

/* ---- S3-3: the SLPI rear (world-facing) ambient-light stream --------------
 *
 * The BU27030 sits behind the SSC as its own SEE sensor, not on the S1-A `als` channel: it has
 * no `sim` slot, no mode and no arbitration, because it is the one channel nothing on this board
 * can synthesise. So the door is a plain writer -- null-safe, one seqlock section, hub-stamped
 * `seq` -- and the only reader-visible effect is `DaguSensorSnapshot.rearAls` plus the DETAIL
 * `sensor.als.rear_lux` node (published only while an effective `valid` sample lands and the
 * "sensor" group keeps DETAIL open, exactly like the five S1-A nodes).
 *
 * Not ABI-visible to the arbitration getters: nothing selects between a rear and a front part,
 * and `sensor.status` prints it as a ` rear=<lux>` suffix on the existing `als` line. */
VOID dagu_sensor_hub_update_rear_als_hw(const DaguAlsSample *s);

/* Resolve the motion channel and copy the winning hardware sample out.
 *
 *   mode OFF                 -> active NONE, returns FALSE;
 *   mode SIM                 -> active SIM,  returns FALSE (no hw sample to hand back);
 *   mode HW                  -> hw.valid ? (active HW, copy, TRUE) : (active NONE, FALSE);
 *   mode AUTO (default)      -> hw.valid ? (active HW, copy, TRUE) : (active SIM, FALSE).
 *
 * `*srcOut` always receives the resolved source (NONE for a null `out`), and `*out` is zeroed
 * whenever the answer is FALSE, so a caller can never mistake a stale local for a fresh sample.
 * Lock-free reading, same seqlock as every other channel; safe from the poll/console threads. */
BOOL dagu_sensor_hub_get_effective_motion_hw(DaguMotionHwSample *out,
                                             DaguSensorActiveSource *srcOut);

/* Copy the merged view out. Never blocks, may retry internally against a concurrent write;
 * a null out is ignored. */
VOID dagu_sensor_hub_snapshot(DaguSensorSnapshot *out);

/* Console command handler for the `sensor.*` family:
 *   sensor.status [all] | sensor.lid <open|close|auto>
 *   sensor.orient <p|ll|lr|ud> | sensor.orient raw <x> <y> <z>
 *   sensor.motion <on|off> | sensor.motion ts <0|1|2>
 *   sensor.src <als|mag|temp|prox|baro|motion> <auto|hw|sim|off>
 *   sensor.als <lux> [cct] | sensor.mag <x_uT> <y_uT> <z_uT> | sensor.temp <mC>
 *   sensor.prox <0|1> [dist_mm] | sensor.baro <pa>
 *   sensor.slpi [run|dryrun|see|fastrpc|live|stop]
 *   sensor.help
 *
 * The five channel lines of `sensor.status` appear for a channel that the boot enabled
 * (`dagu-sensors` bit) or that has actually reported a sample. A channel with neither has
 * nothing to say, and an all-zero row would read as a dead sensor, so it stays silent --
 * which is what keeps the committed `dagu-sensors=15` output identical to the pre-S1-A
 * text. `sensor.status all` prints all five regardless, the bench form used when bringing a
 * collector up before it has a board bit.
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

/* ---- S3-0: the SLPI/SSC cease-loss probe ---------------------------------- */

/* The one-call gate in front of S3-1: qcom/slpi/DaguSlpiProbe.cpp loads image/slpi.mdt off the
 * UFS "modem" volume, boots the sensor DSP through PAS 12, waits for SMP2P READY on item 481,
 * opens the GLINK "IPCRTR" channel and decodes every QRTR frame that arrives -- six instrument
 * groups and one A/B/C verdict, recorded in DaguSlpiProbeState.
 *
 * Weak for the same reason as the hall/motion hooks: the console text must answer on a build
 * that never linked the probe file, and "not loaded" is a better answer than a link error. A
 * boot with the 0x400 bit (`dagu-sensors=<mask>`) runs one round from the poll thread; a boot
 * without it can run the same round from the console (`sensor.slpi run`) without a reflash,
 * which is the whole point of exposing it here.
 *
 * Both calls block: a cold round takes up to ~12 s. Never call them from an interrupt, a lock
 * the display/GPU path takes, or the 10 ms poll loop. */
extern "C" INT32 dagu_slpi_get_state(DaguSlpiProbeState *out) __attribute__((weak));
extern "C" INT32 dagu_slpi_probe_run(VOID) __attribute__((weak));

#endif /* DAGU_SENSOR_HUB_H */

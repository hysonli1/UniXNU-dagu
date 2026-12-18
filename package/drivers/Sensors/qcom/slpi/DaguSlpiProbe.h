/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* dagu (Xiaomi Pad 6, SM8250-AC) S3-0: the one-call SLPI/SSC cease-loss probe.
 *
 * This is the read-only gate in front of S3-1. It answers, in one round and with instruments
 * rather than opinions, whether the sensor DSP on this board can be reached the way the S3
 * plan assumes:
 *
 *   the S3-0 round          loads image/slpi.mdt from the UFS "modem" FAT32 volume, boots the
 *                           SLPI through QcomPas (PAS id 12, carveout 0x88c00000 + 47 MiB,
 *                           kQcomPasAdspPolicy), waits for SMP2P READY on item 481, records the
 *                           SMEM GLINK items 478/479/480 of the host-3 partition, opens the
 *                           GLINK "IPCRTR" channel, decodes every QRTR v1 frame that arrives
 *                           (type histogram, HELLO, the whole NEW_SERVER directory), and -- if
 *                           the remote said HELLO or announced a server -- sends one HELLO and
 *                           one NEW_LOOKUP(service = 400) and watches 2 s for the answer.
 *
 * It does not implement the SEE client and it does not touch sensor data: S3-1 only starts if
 * the recorded verdict is A (see DaguSlpiCore.h's dagu_slpi_verdict()).
 *
 * Blocking and one-shot. A round takes up to ~12 s on a cold boot (5 s SMP2P + 2 s QMP + 3 s
 * GLINK + 1 s first-frame + 2 s answer), so call it from the probe's own thread, never in an
 * interrupt and never with a lock the display or GPU path needs. A second concurrent call gets
 * DaguSlpiBusy; a call after a completed round re-runs the observation half on the live link
 * (a second PAS_AUTH_AND_RESET over a running SLPI is refused by the secure world, so the boot
 * is the one step that is latched).
 *
 * Two entry points, one state record:
 *
 *   dagu_slpi_probe_run_async(dryRun) starts one kernel thread that runs the round and returns
 *                                     immediately, so a console callback never blocks USB CDC /
 *                                     usbmux. dryRun = TRUE runs the zero-risk precondition
 *                                     half only (map, image/slpi.mdt, every slpi.bNN, the SMEM
 *                                     partition items, the RPMh lcx/lmx query+vote+release) and
 *                                     never calls PAS_INIT_IMAGE / PAS_MEM_SETUP /
 *                                     PAS_AUTH_AND_RESET.
 *   dagu_slpi_probe_busy()            TRUE while a round (blocking or async) is in flight. The
 *                                     console prints `running=1` with it.
 *
 * A second async start while one is running gets DaguSlpiBusy and starts nothing.
 *
 * The blocking form is gone on purpose: it existed for the boot path (mask 0x400) and the host
 * tests, both of which now either use the async starter (the boot path) or never ran it (the
 * host tests are header-only). Every caller that needs the record reads it with
 * dagu_slpi_get_state() instead of blocking on a round.
 *
 * Return value: DaguSlpiOk (0) whenever the round ran to completion, whatever the verdict
 * says -- A, B and C are all results, not errors, and are read from the state. A negative
 * value is the first step that could not run at all (DaguSlpiNoUfs, DaguSlpiNoFirmware,
 * DaguSlpiTimeout, ...); the state carries it too, plus the negated stage that produced it. */
#ifndef DAGU_SLPI_PROBE_H
#define DAGU_SLPI_PROBE_H

#include "types.h"
#include "DaguSlpiCore.h"
/* QcomGlinkChannel / QcomGlinkClient, spelled out in full: the two bridge entry points below
 * hand a channel back and take a client callback pair by value, so this header carries the
 * transport's own types rather than an opaque void *. It is a header-only C99 surface with no
 * IOKit, so the hub (which includes this file) still compiles on a host. */
#include "QcomGlink.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Starts one asynchronous round on a kernel thread and returns at once. dryRun selects the
 * precondition-only half (see the header comment): that form never issues a PAS SMC, so it is
 * the zero-risk bisect for "is everything in front of the load in place?". Returns DaguSlpiOk
 * when the thread was started (the round's own result lands in the state record), DaguSlpiBusy
 * when a round is already in flight, or the kernel_thread_start failure. A build without the
 * XNU record answers DaguSlpiNoKernel and starts nothing. */
INT32 dagu_slpi_probe_run_async(BOOL dryRun);

/* S3-1 Wave 2: starts one asynchronous SEE round (`sensor.slpi see`) on a kernel thread and
 * returns at once. It shares gRunning/gBusy with dagu_slpi_probe_run_async(), so the two can
 * never interleave; a second start while either is in flight answers DaguSlpiBusy.
 *
 * The round is the sensor-side sequel to the cease-loss probe:
 *
 *   1. if the SLPI is not booted yet (`gBooted == 0`) or the GLINK "IPCRTR" channel is not up
 *      (`gChannelUp == 0`), run the whole cold boot first (PAS 12 -> SMP2P READY -> GLINK ->
 *      the first QRTR frames) and keep the service directory that round recorded; otherwise
 *      reuse the live channel and the 400 endpoint the earlier round already found;
 *   2. address service 400 (SNS_REG_SVC) from that directory -- never a hard-coded node:port --
 *      and send six sns_suid_req lookups (accel, gyro, mag, ambient_light, proximity,
 *      pressure), one per data type, then one QRTR DEL_CLIENT to close the query session;
 *   3. subscribe every sensor that answered with a SUID (10 Hz SENSOR_CONFIG for the four
 *      streaming ones, ON_CHANGE_CONFIG for ambient_light/proximity) on its own client port,
 *      capture 2.5 s of real samples, and delete each client so nothing keeps filling the RX
 *      FIFO after the round;
 *   4. record everything in DaguSlpiProbeState's SEE group (seeRan/seeRc/seeNode/seePort, the
 *      counters and the six DaguSlpiSeeChannel entries) and print one summary line.
 *
 * Zero floating point: every sample stays a UINT32 IEEE-754 bit pattern and reaches the state
 * record as a pure-integer milli value (QcomSee.h's qcom_see_f32_to_milli). Returns DaguSlpiOk
 * when the thread was started, DaguSlpiBusy when a round is already in flight, or the
 * kernel_thread_start failure / DaguSlpiNoKernel. A round can take ~15 s cold (12 s boot + the
 * SUID sweep + 2.5 s capture + the cleanups); the state record carries what it found. */
INT32 dagu_slpi_probe_see_async(VOID);

/* TRUE while a round is in flight, whichever entry point started it. */
BOOL dagu_slpi_probe_busy(VOID);

/* S3-2 Wave 2: the resident live stream. One kernel thread boots/reuses the SLPI exactly like the
 * rounds above, then keeps ONE SEE session open for the rest of the boot: it discovers the six
 * physical SUIDs, subscribes every channel that answered (25 Hz accel/gyro, 10 Hz mag/pressure,
 * on-change ALS/proximity), and forwards each delivered sample straight into the sensor hub
 * (`dagu_sensor_hub_update_motion_hw()` / `_compass_hw()` / `_als_hw()`), so the HID sink and the
 * `sensor.*` console see a live device instead of the bench simulation. The unit conversion
 * between a SEE report and the hub's sample structs is DaguSlpiBridgeCore.h's, not this file's.
 *
 * `dagu_slpi_live_start()` returns at once: DaguSlpiOk when the thread was started, DaguSlpiBusy
 * when a stream is already running or another round holds the round latch, DaguSlpiNoKernel in a
 * build without the XNU record, or the kernel_thread_start failure. The thread's own progress (the
 * FastRPC handshake it waits out, then the streaming state) is reported on the console through
 * `sensor.slpi`, whose record this stream refreshes once per second while it runs.
 *
 * `dagu_slpi_live_stop()` raises the stop flag and returns DaguSlpiOk; the thread unwinds its
 * subscriptions, deletes every client it opened, publishes the final counters and exits. A later
 * start is allowed.
 *
 * `dagu_slpi_live_running()` is TRUE while that thread is alive, which is what makes `sensor.slpi`'s
 * `live=1` line a fact about the engine rather than about the hub's memory of a command. */
INT32 dagu_slpi_live_start(VOID);
INT32 dagu_slpi_live_stop(VOID);
BOOL dagu_slpi_live_running(VOID);

/* Copies the recorded state of the last (or current) round into *out. Returns DaguSlpiOk, or
 * DaguSlpiArgument for a null pointer. Before the first round the copy carries stage =
 * DaguSlpiStageIdle, verdict = DaguSlpiVerdictNone and rc = 0: "not probed", not "probe
 * failed". */
INT32 dagu_slpi_get_state(DaguSlpiProbeState *out);

/* ============================================================================================
 * S3-FastRPC Wave 1B: the shared-GLINK bridge.
 *
 * The SLPI side owns exactly ONE QcomGlink (the host-3 SMEM FIFO pair 478/479/480), and two
 * channels now ride it at the same time:
 *
 *   "IPCRTR"                    QRTR / the SEE client (`sensor.slpi see`, S3-1 Wave 2);
 *   "fastrpcglink-apps-dsp"     the FastRPC engine and its reverse apps_std service.
 *
 * So the FastRPC engine never touches the link directly: it asks for these four entry points,
 * every one of which runs under the file's own link gate (a reentrant atomic spin lock: the
 * GLINK receive callback may legitimately send from inside qcom_glink_poll(), and a nested take
 * from the same thread must not deadlock). No IOSleep is ever taken while the gate is held; the
 * send retry loop drops it, sleeps, and takes it again.
 *
 * dagu_slpi_ensure_booted()      runs the S3-0 cold boot when the SLPI is not up yet, otherwise
 *                                reuses the live link and channel; returns DaguSlpiOk only when
 *                                a GLINK link with the "IPCRTR" channel is usable, DaguSlpiBusy
 *                                when a probe round holds the boot latch.
 * dagu_slpi_glink_open_fastrpc() registers the second channel on that one link and returns it,
 *                                or nullptr (no channel slot / the link is not up). Idempotent:
 *                                the second call returns the same channel.
 * dagu_slpi_glink_send_fastrpc() one complete message, retrying across QcomGlinkAgain rounds.
 * dagu_slpi_glink_poll()         one locked qcom_glink_poll() pass, so the engine's wait loops
 *                                keep both channels serviced while they wait for a reply.
 * ============================================================================================ */
INT32 dagu_slpi_ensure_booted(VOID);

QcomGlinkChannel *dagu_slpi_glink_open_fastrpc(QcomGlinkClient client, UINT8 *intentBuf,
                                               UINT32 intentSize, UINT32 intentCount);

INT32 dagu_slpi_glink_send_fastrpc(const UINT8 *data, UINT32 len);

INT32 dagu_slpi_glink_poll(VOID);

/* A snapshot of the FastRPC channel plus the audit trail of every remote OPEN nobody served
 * yet, taken under the same link gate. The engine prints it after Step 4 so a serial console
 * shows, in one line, whether the second channel really came up and which channels the DSP
 * offered us (that list is where a missing registration shows up). Any output pointer may be
 * null; `unkNamesOut` is always NUL-terminated when it is non-null and unkNamesCap > 0. */
VOID dagu_slpi_glink_fastrpc_diag(QcomGlinkStats *statsOut, UINT32 *lcidOut, UINT32 *rcidOut,
                                 UINT32 *unkOpensOut, CHAR8 *unkNamesOut, UINTN unkNamesCap);

/* ============================================================================================
 * `sensor.slpi`: the console text, exported so the hub does not need this module's internals.
 *
 * The whole command used to live in hub/DaguSensorHub.cpp, which meant the hub read a record
 * (DaguSlpiProbeState) and a snapshot (DaguSlpiFastRpcStatus) it does not own and kept a second
 * copy of every format string. It is the other way round now: the hub passes its own bounded
 * append and this module prints.
 *
 * `emit(ctx, str)` must append `str` (already CRLF-terminated) to the console. The text is
 * byte-for-byte the hub's previous one, and this function only calls dagu_slpi_get_state(),
 * dagu_slpi_fastrpc_get_status(), dagu_slpi_probe_busy() and dagu_slpi_live_running(), so it is
 * safe to call from the console thread while a round or a stream is in flight -- the record is
 * a copy and the counters may be one step stale, never a half-formed line. It touches no
 * hardware and allocates nothing; a null `emit` is a no-op.
 * ============================================================================================ */
typedef VOID (*DaguSlpiEmitFn)(VOID *ctx, const CHAR8 *str);
VOID dagu_slpi_emit_status(DaguSlpiEmitFn emit, VOID *ctx);

#ifdef __cplusplus
}
#endif

#endif /* DAGU_SLPI_PROBE_H */

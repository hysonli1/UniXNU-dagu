/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* dagu (Xiaomi Pad 6, SM8250-AC) S3-0: the one-call SLPI/SSC cease-loss probe.
 *
 * This is the read-only gate in front of S3-1. It answers, in one round and with instruments
 * rather than opinions, whether the sensor DSP on this board can be reached the way the S3
 * plan assumes:
 *
 *   dagu_slpi_probe_run()   loads image/slpi.mdt from the UFS "modem" FAT32 volume, boots the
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
 * Three entry points, one state record:
 *
 *   dagu_slpi_probe_run()             the original blocking round. The boot path (mask 0x400,
 *                                     DaguSensorHubProbe.cpp) and every host test still call
 *                                     this one; it runs on the caller's thread.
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
 * Return value: DaguSlpiOk (0) whenever the round ran to completion, whatever the verdict
 * says -- A, B and C are all results, not errors, and are read from the state. A negative
 * value is the first step that could not run at all (DaguSlpiNoUfs, DaguSlpiNoFirmware,
 * DaguSlpiTimeout, ...); the state carries it too, plus the negated stage that produced it. */
#ifndef DAGU_SLPI_PROBE_H
#define DAGU_SLPI_PROBE_H

#include "types.h"
#include "DaguSlpiCore.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Runs one observation round. Fills the recorded state in every case. Idempotent in the sense
 * that the boot half is latched: a second call does not reset a live SLPI. Serialised: a
 * concurrent caller gets DaguSlpiBusy without touching a register. Returns DaguSlpiOk when the
 * round completed (read `verdict` for A/B/C), or the first failure. */
INT32 dagu_slpi_probe_run(VOID);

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

/* Copies the recorded state of the last (or current) round into *out. Returns DaguSlpiOk, or
 * DaguSlpiArgument for a null pointer. Before the first round the copy carries stage =
 * DaguSlpiStageIdle, verdict = DaguSlpiVerdictNone and rc = 0: "not probed", not "probe
 * failed". */
INT32 dagu_slpi_get_state(DaguSlpiProbeState *out);

#ifdef __cplusplus
}
#endif

#endif /* DAGU_SLPI_PROBE_H */

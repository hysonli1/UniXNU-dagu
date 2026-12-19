/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* SoC thermals of dagu (Xiaomi Pad 6, SM8250-AC): READ-ONLY TSENS0/TSENS1.
 *
 * Two instances, four 4 KiB windows:
 *   TSENS0  SROT 0x0C222000  TM 0x0C263000   16 channels (aoss0, cpu-0-0..3, cpuss-0/1,
 *                                            cpu-1-0..7, gpuss-0), FDT sensor IDs 0..15
 *   TSENS1  SROT 0x0C223000  TM 0x0C265000    9 channels (aoss-1, cwlan, video, ddr,
 *                                            q6-hvx, camera, cmpss, npu, gpuss-1), IDs 0..8
 *
 * RED LINE -- this module is a *witness*, not a controller. ABL already enabled both blocks
 * and the SCM call that would re-initialise them is exactly what a broken bring-up uses to
 * hang the AP. Therefore:
 *   - `SROT + 0x04` is READ once, at init, only to learn whether bit 0 (TSENS_EN) is set.
 *     A clear bit marks that instance unusable (WARN) -- it is never repaired from here;
 *   - nothing in this module writes SROT, writes any TM register, or issues SCM
 *     `0x02001E05` (reinit). There is no write path at all: only daguMmioRd32() calls;
 *   - a round whose TRDY (TM + 0x0E4, bit 3) is clear is skipped, not forced.
 *
 * The decode/median/zone rules live in DaguTsensCore.h so the host test exercises the same
 * code the kernel runs. This header is what the probe and the hub see: one init, one poll,
 * one summary read.
 */
#ifndef DAGU_TSENS_H
#define DAGU_TSENS_H

#include "types.h"
#include "DaguTsensCore.h"

/* The four windows, exactly as the S0-C dump froze them. Every window is mapped 4 KiB: the
 * TM block is read up to 0x0E4 and the SROT block at 0x04, so a 4-byte mapping would fault
 * (and the vendor driver maps the page). */
#define DAGU_TSENS0_SROT_BASE ((UINT64)0x0C222000u)
#define DAGU_TSENS0_TM_BASE ((UINT64)0x0C263000u)
#define DAGU_TSENS1_SROT_BASE ((UINT64)0x0C223000u)
#define DAGU_TSENS1_TM_BASE ((UINT64)0x0C265000u)
#define DAGU_TSENS_WINDOW_BYTES ((UINT32)0x1000u)

/* Suggested cadence for the caller's poll thread. TSENS updates on the order of a second;
 * polling faster only re-reads the same conversion and polling slower makes a thermal ramp
 * invisible. The collector itself has no timer and no thread. */
#define DAGU_TSENS_POLL_US ((UINT32)1000000u)

#ifdef __cplusplus
extern "C" {
#endif

/* Maps the four windows (once, idempotently) and reads SROT + 0x04 for both instances.
 * Returns TRUE when at least one instance is both mapped and enabled; FALSE when nothing is
 * usable, in which case a later call retries the mapping (a probe that ran before the
 * device tree or the clock was ready must not poison the collector for the whole boot).
 *
 * A read-only bring-up: the only side effects are the four IOMemoryMaps, the HWMonitor
 * DETAIL slots (`sensor.tsens.{cpu,cpu0..cpu7,gpu,video,ddr,wlan}`, group "sensor", unit mC
 * -- silent by default because the group's DETAIL level starts closed) and one INFO line. It
 * never touches SROT/TM beyond those reads and never calls SCM. */
BOOL dagu_tsens_init(VOID);

/* One sampling round: TRDY gate, three reads per declared channel, median/mean collapse,
 * zone summary, then
 *   - the HWMonitor slots (zone maxima, per-logical-core CPU0..7 and video) are republished
 *     for the values that produced a reading, and
 *   - the SoC maximum is pushed into the hub's temp `hw` slot via
 *     dagu_sensor_hub_update_temp_hw(), but only inside [-40000, 125000] mC.
 * Never blocks, never allocates, callable from the probe's poll thread at
 * DAGU_TSENS_POLL_US. A round with no plausible channel publishes nothing (a zero would
 * read as "0 C" to a thermal policy). */
VOID dagu_tsens_poll(VOID);

/* Copy the last summary out and return TRUE when it holds at least one plausible channel
 * (`out->valid`). `*out` is filled in either case: a `valid == FALSE` copy still carries the
 * round counter, so a caller can tell "no data yet" (round 0) from "the bus went quiet"
 * (round advanced, valid clear). The copy is seqlock-protected against the poll thread; when no
 * stable copy can be taken the call returns FALSE with a zeroed summary instead of a torn one.
 * A NULL out returns FALSE and touches nothing. */
BOOL dagu_tsens_get_summary(DaguTsensSummary *out);

#ifdef __cplusplus
}
#endif

#endif /* DAGU_TSENS_H */

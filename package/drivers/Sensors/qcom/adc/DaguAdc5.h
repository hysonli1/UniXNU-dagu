/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* S2-B PMIC thermals of dagu (Xiaomi Pad 6, SM8250-AC): PM8150/8150B/8150L `qcom,spmi-adc5`.
 *
 * Nine AP thermal channels, read through the one shared SPMI v5 bus:
 *   PM8150   0x06 die, 0x4D skin_therm, 0x4E quiet_therm
 *   PM8150B  0x06 die, 0x09 chg_temp,  0x4F conn_therm
 *   PM8150L  0x06 die, 0x4D 4d_therm,  0x52 52_therm
 * 0x4A (batt_therm) is deliberately not read: it belongs to the charger path, and this module is
 * the AP's thermal witness. Channel identity is by `reg`, never by DT label (PM8150L's 0x4D/0x52
 * labels are swapped in this board's tree).
 *
 * One conversion is a five-register write sequence, so it is not atomic in hardware: another
 * consumer of the same ADC5 peripheral would arm its own channel between our config write and
 * our data read. This driver therefore holds ONE driver-level TAS spin lock across the whole
 * cycle -- read 0x42..0x46, arm cfg[2]/cfg[4], write the five bytes back, start 0x47, poll 0x08,
 * read 0x50/0x51 -- and it is the only place in this tree that writes an ADC5 config block. The
 * shared SPMI bus serialises each individual byte transaction underneath; that is a different,
 * shorter lock and the two are never taken in the opposite order (there is no path from the bus
 * back into this driver).
 *
 * What it must never do:
 *   - write an ADC5 register when the PPID did not resolve or its ownership word is not EE 0.
 *     `daguSpmiV5SharedFindApid()` answers both, and a PMIC that fails either is marked unusable
 *     and skipped for the whole boot instead of being probed "optimistically";
 *   - wait forever for EOC. 100 reads x 200 us is under 20 ms; a conversion that never finishes
 *     is reported and the round moves on;
 *   - publish the 0x8000 error code, or a value outside [-40 C, 125 C], to a monitor.
 *
 * D-019 gates this file is written against: `types.h` widths, DebugUtil v2 logging only, no
 * floating point, no IOKit class, no thread and no timer of its own, and no non-trivial static
 * constructor (the state, the lock, the summary and the handles are POD in __BSS).
 */
#ifndef DAGU_ADC5_H
#define DAGU_ADC5_H

#include "types.h"
#include "DaguAdc5Core.h"

/* Suggested cadence for the caller's poll thread. A PMIC ADC5 conversion is milliseconds and the
 * thermal time constant of the die is seconds; polling faster only re-reads the same silicon.
 * The collector itself has no timer and no thread. */
#define DAGU_ADC5_POLL_US ((UINT32)1000000u)

#ifdef __cplusplus
extern "C" {
#endif

/* Resolves the three ADC5 PPIDs through the shared bus (once, idempotently), registers the four
 * DETAIL HWMonitor slots (`sensor.adc.{skin,quiet,pmic_die,chg_temp}`, group "sensor", unit mC)
 * and logs one INFO line per PMIC naming its PPID, APID and owning EE.
 *
 * Returns TRUE when at least one PMIC is usable. FALSE has two meanings, told apart by a later
 * call: the shared bus is not up yet (retryable -- the next poll tries again) or every PPID was
 * unmapped/foreign-owned (parked for the boot, no further probing). It never writes a register.
 */
BOOL dagu_adc5_init(VOID);

/* One sampling round: for every channel whose PMIC is usable, run the locked conversion cycle,
 * decode the code, fold the round into the summary and republish the four slots. A channel that
 * fails (bus error, EOC timeout, 0x8000, implausible value) is left invalid; a round with nothing
 * plausible publishes nothing at all. Never blocks, never allocates, callable from a poll thread
 * at DAGU_ADC5_POLL_US. */
VOID dagu_adc5_poll(VOID);

/* Copy the last summary out and return TRUE when it holds at least one plausible channel
 * (`out->valid`). `*out` is filled in either case, so a caller can tell "no data yet" (round 0)
 * from "the PMIC went quiet" (round advanced, valid clear). The copy is seqlock-protected against
 * the poll thread; when no stable copy can be taken the call returns FALSE with a zeroed summary
 * instead of a torn one. A NULL out returns FALSE and touches nothing. */
BOOL dagu_adc5_get_summary(DaguAdc5Summary *out);

#ifdef __cplusplus
}
#endif

#endif /* DAGU_ADC5_H */

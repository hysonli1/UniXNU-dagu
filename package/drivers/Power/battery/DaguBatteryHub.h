/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* dagu battery: the self-contained battery stack of package/Power/battery.
 *
 * Before the platform/ split this lived in package/Sensors as three collectors plus a power source
 * glued to the sensor hub's 10 ms poll loop. It is its own module now, and it owns everything a
 * battery needs:
 *
 *   fuel/    two TI BQ27Z561 gauges (one per half of the 1S2P pack) over two GENI I2C engines
 *   pmic/    the qpnp-smb5 (PM8150B) charger over the SPMI arbiter's read-only observer channels
 *   source/  the one IOPMPowerSource subclass that the power manager / menu bar actually reads
 *   this hub a 2 s collection thread, the HWMonitor value slots and the `battery.*` console family
 *
 * The hub is the only caller of the collectors (the fuel gauge and the PMIC reader both say "one
 * caller at a time"), it starts nothing before dagu_battery_probe() is called, and it never writes a
 * charger, gauge or PMIC register -- the whole stack is read-only by construction, which is what makes
 * it safe to look at a live power path from a kernel thread.
 *
 * The published values, and the freshness contract charging depends on, are in DaguBatteryHubCore.h.
 * Nothing here includes package/Sensors: the stack is independent of the sensor hub, of its snapshot
 * and of its boot argument.
 */
#ifndef DAGU_BATTERY_HUB_H
#define DAGU_BATTERY_HUB_H

#include "types.h"

/* `dagu-battery=0` makes the module inert (nothing collected, nothing published); absent or 1 keeps it
 * on. A battery is not optional hardware on a tablet, so the absent case is "on" rather than "off" --
 * the opposite of the sensors' mask, which describes parts the board may or may not carry. */
#define DAGU_BATTERY_BOOTARG "dagu-battery"

/* One collection round every 2 s. The fuel gauge is an I2C transaction over two GENI engines and the
 * charger is twenty SPMI observer reads, so 2 s is the compromise between "capacity moves in the status
 * bar" and "a thread that never stops touching the bus"; charging re-reads the published temperature at
 * 1 s with a 10 s freshness window, so the window is five collection rounds wide on purpose. */
#define DAGU_BATTERY_PERIOD_MS 2000u

#ifdef __cplusplus
extern "C" {
#endif

/* Bring the stack up: register the HWMonitor value slots, initialise both collectors, attach the
 * IOPMPowerSource and start the 2 s collection thread. Idempotent (the first caller wins, later calls
 * answer the stored result) and safe from the console path before the board glue reached its own call.
 * FALSE when `dagu-battery=0`, or when neither collector came up (then no thread is held for the boot). */
BOOL dagu_battery_probe(VOID);

/* Answers the `battery.*` family and returns TRUE only for it:
 *   battery.status   one-shot dump: probe state, both samples, what went to HWMonitor, match status
 *   battery.help     the command list
 * `emit` is the console's reply sink, exactly as dagu_chg_handle_command takes it. */
BOOL dagu_battery_handle_command(const CHAR8 *cmd,
                                 VOID (*emit)(VOID *ctx, const CHAR8 *str), VOID *ctx);

#ifdef __cplusplus
}
#endif

#endif /* DAGU_BATTERY_HUB_H */

// SPDX-License-Identifier: BSD-2-Clause-Patent
// M5 charging: the kernel half of the PM8150B SMB5 safe-current-raise + software JEITA driver for dagu
// (Xiaomi Pad 5 Pro 12.4, SM8250-AC "kona"). The decision engine, the write whitelist and the plan
// executor are in DaguChargingCore.h -- this header is only what the board glue and the console have
// to agree on, so including it can never drag IOKit into a caller that does not want it.
//
// Three exports, all plain C so the archive links without C++ mangling:
//
//   dagu_charging_init()          reads `dagu-chg` (absent = 1 = on, `dagu-chg=0` = probe only), maps
//                                 the arbiter's four windows, resolves the four smb5 APIDs, proves
//                                 write ownership, registers the `power.charging.*` monitor slots, runs
//                                 one full cycle and then starts this module's own 1 s supervisor
//                                 thread. Idempotent.
//
//   dagu_charging_tick()          the externally drivable cadence, kept for host tests and for a board
//                                 whose heartbeat drives the charger (every DAGU_CHG_TICKS_PER_SECOND
//                                 calls it runs a cycle). Once the autonomous thread is up it does
//                                 nothing: one cadence, one owner, never two polls per second.
//
// The pack temperature is no longer a hook into package/Sensors: it is the HWMonitor value slot
// `power.battery.temp_deci_c` that package/Power/battery publishes, read with a 10 s freshness window
// (DaguChargingCore.h). ESTALE / ENOENT are "no temperature" and land on the conservative 1.5 A row, so
// the charger links and behaves correctly with or without the battery stack in the build.
//
//   dagu_chg_handle_command()     the `chg.*` console family (chg.status / chg.limit / chg.en /
//                                 chg.apply / chg.help), in the shape dagu_battery_handle_command and
//                                 dagu_sensors_handle_command use: the console in package/UsbDagu
//                                 weak-imports it, so a build without this archive still answers
//                                 `help` unchanged.
//
// Logging: this module logs through TAG_CORE::CORE_POWER, the board-power sub-tag
// package/Power/platform/DaguPlatformReset.cpp and package/Power/battery/DaguBatteryHub.cpp already open.
// There is no battery/charging TAG_* in package/Common/DebugUtil/DebugTags.def, and adding one means
// editing a file outside this module's directory -- so the closest existing sub-tag is used rather than a
// tag that does not exist, and `dagu-log-core-{i,w,e}` still controls it.
#ifndef DAGU_CHARGING_H
#define DAGU_CHARGING_H

#include "types.h"

// The boot argument: 1 (default) = the driver may write the four whitelisted registers; 0 = probe
// only, which still logs one full cycle's decision so a boot can be measured without writing.
#define DAGU_CHG_BOOTARG "dagu-chg"

// One second between passes. Far slower than any thermal or cable event, far faster than a user would
// notice a charge-rate change; the console's `chg.apply` covers "now".
#define DAGU_CHG_THREAD_MS 1000U
// The same second expressed in ticks of a 10 ms external heartbeat (DAGU_CHG_TICKS_PER_SECOND x 10 ms),
// for the dagu_charging_tick() path used by host tests and by a board that drives the module itself.
#define DAGU_CHG_TICKS_PER_SECOND 100U

// Idempotent; safe to call from the console path before the board glue reached its own init call.
extern "C" VOID dagu_charging_init(VOID);

// One heartbeat tick. Cheap (a compare and an add) on the ticks that do not poll.
extern "C" VOID dagu_charging_tick(VOID);

// Answers the `chg.*` family and returns true only for it, so the console's dispatcher keeps every
// other command. `emit` is the console's reply sink, exactly as dagu_battery_handle_command takes it.
extern "C" BOOL dagu_chg_handle_command(const CHAR8 *cmd,
                                        VOID (*emit)(VOID *ctx, const CHAR8 *str), VOID *ctx);

#endif /* DAGU_CHARGING_H */

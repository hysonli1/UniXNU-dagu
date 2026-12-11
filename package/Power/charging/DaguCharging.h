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
//                                 write ownership, and runs one full cycle. Idempotent.
//
//   dagu_charging_tick()          the periodic pass. Driven from the board's 10 ms heartbeat
//                                 (package/Sensors/hub/DaguSensorHubProbe.cpp is the existing one);
//                                 every DAGU_CHG_TICKS_PER_SECOND calls it runs a cycle. Tick-counted
//                                 rather than clocked on purpose: this module owns no timer and
//                                 adding a mach_timebase assumption for a 1 Hz poll would be a worse
//                                 trade than one constant and a comment.
//
//   dagu_chg_handle_command()     the `chg.*` console family (chg.status / chg.limit / chg.en /
//                                 chg.apply / chg.help), in the shape dagu_epss_handle_command and
//                                 dagu_sensors_handle_command use: the console in package/UsbDagu
//                                 weak-imports it, so a build without this archive still answers
//                                 `help` unchanged.
//
// Logging: this module logs through TAG_CORE::CORE_POWER, the board-power sub-tag
// package/Power/DaguPlatformReset.cpp and package/Power/DaguEpss.cpp already open. There is no
// TAG_POWER in package/common/DebugUtil/DebugTags.def, and adding one means editing a file outside
// this module's directory -- so the closest existing sub-tag is used rather than a tag that does not
// exist, and `dagu-log-core-{i,w,e}` still controls it.
#ifndef DAGU_CHARGING_H
#define DAGU_CHARGING_H

#include "types.h"

// The boot argument: 1 (default) = the driver may write the four whitelisted registers; 0 = probe
// only, which still logs one full cycle's decision so a boot can be measured without writing.
#define DAGU_CHG_BOOTARG "dagu-chg"

// Ticks between periodic passes, counted by dagu_charging_tick(): 100 x the hub's 10 ms heartbeat.
// One second is chosen to be far slower than any thermal or cable event and far faster than a user
// would notice a charge-rate change; the console's `chg.apply` covers "now".
#define DAGU_CHG_TICKS_PER_SECOND 100U

// Idempotent; safe to call from the console path before the board glue reached its own init call.
extern "C" VOID dagu_charging_init(VOID);

// One heartbeat tick. Cheap (a compare and an add) on the ticks that do not poll.
extern "C" VOID dagu_charging_tick(VOID);

// Answers the `chg.*` family and returns true only for it, so the console's dispatcher keeps every
// other command. `emit` is the console's reply sink, exactly as dagu_epss_handle_command takes it.
extern "C" BOOL dagu_chg_handle_command(const CHAR8 *cmd,
                                        VOID (*emit)(VOID *ctx, const CHAR8 *str), VOID *ctx);

#endif /* DAGU_CHARGING_H */

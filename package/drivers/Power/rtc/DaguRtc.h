/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* PM8150 SPMI hardware wall clock for dagu (Xiaomi Pad 5 Pro 12.4, SM8250-AC "kona").
 *
 * What this fixes: without a clock driver XNU's ArmDTPlatform answers getGMTTimeOfDay() with the
 * kernel's own build date, and on a platform whose device tree describes no /arm-io/rtc no driver
 * ever publishes "IORTC" -- which is how a dagu boot ended up showing 1969-12-31 until NTP caught
 * up, with every periodic timer in userland overdue at once.
 *
 * The hardware is already in the tree twice (see DaguRtcCore.h for both citations): dagu.dtb
 * declares qcom,pm8150_rtc in the PM8150 (SID 0) node, and the vendor kernel's rtc-pm8xxx.c maps
 * `qcom,pm8941-rtc` to peripheral 0x6000 -- PPID 0x060 -- with RTC_CTRL 0x46 and a plain 32-bit
 * little-endian Unix-seconds counter at 0x48 that runs from VCOIN whether or not APSS is alive.
 *
 * Three exports, all plain C so the always-loaded archive links without mangling:
 *
 *   dagu_rtc_init()          reads `dagu-rtc` (absent or 0 = inert, which is the interface default;
 *                            board.toml sets 1), maps the arbiter's observer window, resolves PPID
 *                            0x060, probes RTC_CTRL + the counter, registers the read/set pair with
 *                            armdt_platform_clock_register(), and -- when it resolved a plausible
 *                            wall time -- hands that to clock_set_calendar_microtime() *now*, so the
 *                            calendar is right even though IOKitInitializeTime() already ran.
 *                            Idempotent; safe to call from the console before the board glue does.
 *
 *   dagu_rtc_set_wall()      an explicit settime for the `rtc.set <unix_secs>` console command.
 *
 *   dagu_rtc_snapshot()      the one line `rtc.status` prints: live counter, learned offset,
 *                            computed wall and its source, the calendar, the build floor, and the
 *                            read/set/reject counters.
 *
 * WHY clock_set_calendar_microtime() IS THE LOAD-BEARING CALL ON THIS BOARD. XNU only calls
 * sheng_pmgr_run() (and therefore dagu_power_halt_restart_init()) when XNU_SHENG_PMGR is set, and
 * configs/dagu_defconfig says CONFIG_XNU_SHENG_PMGR=n. So the board init runs from
 * native_legacy_display_late_probe() -> DaguDisplayGlue.cpp:975, i.e. inside bsd_autoconf() at
 * bsd_init.c:1309-1329 -- after bsd_init.c:789 IOKitInitializeTime() has already set the calendar
 * from getGMTTimeOfDay(), but still before mountroot/load_init_program(), so before launchd and
 * every other userland daemon. Registering the read callback alone would therefore be too late;
 * the explicit calendar write is what userland sees.
 *
 * NO STATIC CONSTRUCTOR. The archive it lands in (libDaguPowerReset.a) is force-loaded into the
 * kernel, so the state below is POD with constant (zero) initialisation and there is no
 * __GLOBAL__sub_I_* / __mod_init_func entry; tests/run-host-tests.sh fails if one appears.
 *
 * NO PMIC WRITE. This driver observes only: RTC_CTRL/RTC_WRITE belong to the EE Android's time
 * services run in, and the whole module is built on daguSpmiV5ReadByte/observer reads. The wall
 * time is carried across reboots by the counter itself plus an in-memory offset learned from
 * settime, never by storing anything into PMIC state this board does not own. */
#ifndef DAGU_RTC_H
#define DAGU_RTC_H

#include "types.h"

/* The boot argument. Absent or 0 = this module parses the argument and returns (one DEBUG line);
 * 1 = bring the clock up. The default is deliberately 0 so a boot can be A/B'd by removing one
 * kernel argument, and board.toml enables it. */
#define DAGU_RTC_BOOTARG "dagu-rtc"

/* Idempotent; safe from the console path before the board glue reached its own init call. */
extern "C" VOID dagu_rtc_init(VOID);

/* Set the wall clock the way settimeofday would, through the same XNU entry the system uses.
 * Returns 0, or -22 for a time outside [2020-01-01, 2100-01-01) or when `dagu-rtc` is off. */
extern "C" INT32 dagu_rtc_set_wall(UINT64 unix_secs);

/* One "[rtc] ..." line into out (NUL-terminated, cap bytes). Safe before init: it initialises
 * lazily so `rtc.status` typed first still answers. */
extern "C" VOID dagu_rtc_snapshot(CHAR8 *out, UINTN cap);

#endif /* DAGU_RTC_H */

/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* dagu Layer 2 explicit board boot-initialization manifest (Wave 4 W4-2 Part B).
 *
 * Single source of truth for the SM8250-AC ("kona", dagu) boot initialization sequence across
 * Layer 0's deterministic L0..L6 boot registry (package/core/Common/init/DaguInitTable.h):
 *
 *   DAGU_INIT_L0_CORE:
 *     prio 10   "hwmon"           -> hw_mon_init                    [D8-3, optional/weak]
 *     prio 20   "dagutc"          -> dagu_trust_cache_init         [optional/weak]
 *
 *   DAGU_INIT_L1_SOC:
 *     prio 10   "apps_smmu_adopt" -> QcomAppsSmmu::Adopt()          [A5 & R2, mandatory]
 *
 *   DAGU_INIT_L2_STORAGE:
 *     prio 10   "ufs_storage"      -> native_source_storage_start    [optional/weak]
 *
 *   DAGU_INIT_L3_EARLY_SERVICES:
 *     prio 10   "gpu_bringup"      -> dagu_platform_late_init        [optional/weak]
 *     prio 20   "video"            -> dagu_video_module_init         [optional/weak]
 *
 *   DAGU_INIT_L4_PERIPHERALS (exact proven cold-boot sequence):
 *     prio 10   "keystore"        -> native_keystore_probe          [optional/weak]
 *     prio 20   "backlight"       -> dagu_backlight_probe           [optional/weak]
 *     prio 30   "usb_debug"       -> dagu_usb_debug_probe           [optional/weak]
 *     prio 40   "touch"           -> dagu_touch_probe               [optional/weak]
 *     prio 50   "buttons"         -> dagu_buttons_probe             [optional/weak]
 *     prio 60   "sensors"         -> dagu_sensors_probe             [A3, optional/weak]
 *     prio 65   "battery"         -> dagu_battery_probe             [before charging, optional/weak]
 *     prio 70   "audio"           -> dagu_audio_probe               [optional/weak]
 *     prio 80   "charging"        -> dagu_charging_init             [after sensors, optional/weak]
 *     prio 90   "bluetooth"       -> dagu_bt_probe_init             [optional/weak]
 *     prio 100  "wifi"            -> dagu_wifi_phase_a_init         [optional/weak]
 *     prio 110  "power_reset"     -> dagu_power_halt_restart_init   [optional/weak]
 *
 *   DAGU_INIT_L6_LATE_GPU:
 *     prio 10   "gpu_late_start"  -> dagu_gpu_late_start            [A2, optional/weak]
 *
 * Design invariants:
 *   - Decouples package/Display/DaguDisplayGlue.cpp from all non-display boot hooks (D8-4).
 *   - Moves hw_mon_init() to explicit L0_CORE (D8-3) and QcomAppsSmmu::Adopt() to L1_SOC (A5/R2)
 *     so UEFI MDSS translating banks are frozen immutable before any driver touches 0x15000000.
 *   - Zero IOKit headers, zero heap allocation, zero static constructors (0 __mod_init_func slots),
 *     types.h widths only, safe before IOWorkLoop exists (R4).
 *   - Freestanding C11 / C++20 compatible API.
 */
#pragma once
#ifndef DAGU_BOARD_INIT_H
#define DAGU_BOARD_INIT_H

#include "types.h"
#include "init/DaguInitTable.h"

#ifdef __cplusplus
extern "C" {
#endif

#define DAGU_BOARD_INIT_HOOK_COUNT ((UINT32)19u)

/* Idempotently register all 19 dagu board hooks (L0, L1, L2, L3, L4, L6) into DaguInitTable via
 * dagu_init_register_table(). Safe to call multiple times or before IOWorkLoop exists (R4). */
VOID dagu_board_init_register_all(VOID);

/* Register all hooks and execute L0_CORE..L1_SOC (hwmon + dagutc + Apps SMMU Adopt).
 * Idempotent: safe to invoke from bsd_init / DaguVideoEntry before launchd (A1, A5, D8-3). */
VOID dagu_board_init_run_early(VOID);

/* Register all hooks and execute L0_CORE..L3_EARLY_SERVICES in strict order (the XNU bsd_init.c
 * dagu-board-bsd-init.patch entry point, right after vfsinit()):
 *   L0 hwmon -> L0 dagutc -> L1 apps_smmu_adopt -> L2 ufs_storage -> L3 gpu_bringup -> L3 video.
 * This is the single early-boot hand-off point that replaced the former per-driver bsd_init.c calls.
 * Idempotent: once run, every later run_* entry point skips L0..L3 automatically. */
VOID dagu_board_init_run_bsd(VOID);

/* Register all hooks and execute L0_CORE..L4_PERIPHERALS.
 * Because DaguInitTable is single-execution, L0..L3 are no-ops if dagu_board_init_run_bsd() (or
 * run_early()) already ran, so this reduces to "only the 12 L4 peripherals"; when called standalone
 * it still executes L0..L4 in strict order. */
VOID dagu_board_init_run_peripherals(VOID);

/* Register all hooks and execute L6_LATE_GPU (dagu_gpu_late_start).
 * Must be called strictly after all display and sensor preModLoad/postModLoad staging (A2). */
VOID dagu_board_init_run_late_gpu(VOID);

/* Full 19-hook table shape; used internally for manifest registration and exposed for host tests. */
typedef struct DaguBoardInitHooks {
    DaguInitFn monitor;            /* L0 prio 10  "hwmon"           (D8-3) */
    DaguInitFn trust_cache;        /* L0 prio 20  "dagutc"          (dynamic trust cache sysctls) */
    DaguInitFn apps_smmu_adopt;    /* L1 prio 10  "apps_smmu_adopt" (A5/R2) */
    DaguInitFn ufs_storage;        /* L2 prio 10  "ufs_storage" */
    DaguInitFn gpu_bringup;        /* L3 prio 10  "gpu_bringup" */
    DaguInitFn video;              /* L3 prio 20  "video" */
    DaguInitFn keystore;           /* L4 prio 10  "keystore" */
    DaguInitFn backlight;          /* L4 prio 20  "backlight" */
    DaguInitFn usb_debug;          /* L4 prio 30  "usb_debug" */
    DaguInitFn touch;              /* L4 prio 40  "touch" */
    DaguInitFn buttons;            /* L4 prio 50  "buttons" */
    DaguInitFn sensors;            /* L4 prio 60  "sensors"         (A3) */
    DaguInitFn battery;            /* L4 prio 65  "battery" */
    DaguInitFn audio;              /* L4 prio 70  "audio" */
    DaguInitFn charging;           /* L4 prio 80  "charging" */
    DaguInitFn bluetooth;          /* L4 prio 90  "bluetooth" */
    DaguInitFn wifi;               /* L4 prio 100 "wifi" */
    DaguInitFn power_reset;        /* L4 prio 110 "power_reset" */
    DaguInitFn gpu_late_start;     /* L6 prio 10  "gpu_late_start"  (A2) */
} DaguBoardInitHooks;

#if defined(DAGU_BOARD_INIT_HOST_TEST)
/* Host-test hook injection: copies `*hooks` (or clears all pointers when `hooks == NULL`). */
VOID dagu_board_init_set_hooks_for_test(const DaguBoardInitHooks *hooks);
#endif

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* DAGU_BOARD_INIT_H */

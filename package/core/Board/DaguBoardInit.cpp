/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* dagu Layer 2 explicit board boot-initialization manifest implementation (Wave 4 W4-2 Part B).
 *
 * Zero IOKit headers, zero heap allocation, zero static constructors (0 __mod_init_func slots,
 * 0 __GLOBAL__sub_I_*). All table locking and single-execution guarantees come from Layer 0's
 * DaguInitTable (1-byte TAS spinlock, R4-safe before IOWorkLoop exists).
 */
#include "DaguBoardInit.h"

#if !defined(DAGU_BOARD_INIT_HOST_TEST)
#include "soc/Qcom/smmu/QcomAppsSmmu.h"

/* Optional / weak-imported Layer-0 and peripheral boot hooks.
 * Linking remains valid if any optional archive is omitted from CONFIG_XNU_EXTRA_LD_ARCHIVES:
 * unresolved weak_import symbols evaluate to NULL and are skipped cleanly by DaguInitTable
 * because every optional entry carries DAGU_INIT_FLAG_OPTIONAL. */
extern "C" VOID hw_mon_init(VOID) __attribute__((weak_import));
extern "C" VOID dagu_trust_cache_init(VOID) __attribute__((weak_import));
extern "C" VOID native_keystore_probe(VOID) __attribute__((weak_import));
extern "C" VOID dagu_backlight_probe(VOID) __attribute__((weak_import));
extern "C" VOID dagu_usb_debug_probe(VOID) __attribute__((weak_import));
extern "C" VOID dagu_touch_probe(VOID) __attribute__((weak_import));
extern "C" VOID dagu_buttons_probe(VOID) __attribute__((weak_import));
extern "C" VOID dagu_sensors_probe(VOID) __attribute__((weak_import));
extern "C" VOID dagu_battery_probe(VOID) __attribute__((weak_import));
extern "C" VOID dagu_audio_probe(VOID) __attribute__((weak_import));
extern "C" VOID dagu_charging_init(VOID) __attribute__((weak_import));
extern "C" VOID dagu_bt_probe_init(VOID) __attribute__((weak_import));
extern "C" VOID dagu_wifi_phase_a_init(VOID) __attribute__((weak_import));
extern "C" VOID dagu_power_halt_restart_init(VOID) __attribute__((weak_import));
extern "C" VOID dagu_gpu_late_start(VOID) __attribute__((weak_import));
extern "C" VOID native_source_storage_start(VOID) __attribute__((weak_import));
extern "C" VOID dagu_platform_late_init(VOID) __attribute__((weak_import));
extern "C" VOID dagu_video_module_init(VOID) __attribute__((weak_import));
#endif

namespace {

#if defined(DAGU_BOARD_INIT_HOST_TEST)
/* Zero-initialized .bss storage for host-test hook injection (0 __mod_init_func slots). */
DaguBoardInitHooks gHostHooks;
#else
/* L1_SOC wrapper: freezes UEFI MDSS translating banks immutable before any peripheral touches
 * apps_smmu@0x15000000 (enforces A5 & R2). */
VOID daguAppsSmmuAdoptHook(VOID)
{
    (void)dagu_qcom::QcomAppsSmmu::Adopt();
}
#endif

/* Shared manifest registration path used identically by production kernel and host tests.
 * Constructing the DaguInitEntry table on the stack avoids any static constructor and keeps
 * weak_import symbol resolution in code (GOT loads) rather than static data relocations. */
VOID RegisterManifest(const DaguBoardInitHooks *hooks)
{
    const DaguInitEntry entries[DAGU_BOARD_INIT_HOOK_COUNT] = {
        /* DAGU_INIT_L0_CORE — D8-3: explicit HWMonitor init before any consumer/early service. */
        { "hwmon",           DAGU_INIT_L0_CORE,        10u,  hooks->monitor,         DAGU_INIT_FLAG_OPTIONAL },

        /* DAGU_INIT_L0_CORE prio 20 — dynamic TrustCache sysctl registration (kern.dagu_tc_*).
         * Only registers 4 OIDs; trust cache handlers run long after osfmk startup's
         * trust_cache_runtime_init(), so this hook never touches the runtime at boot. */
        { "dagutc",          DAGU_INIT_L0_CORE,        20u,  hooks->trust_cache,     DAGU_INIT_FLAG_OPTIONAL },

        /* DAGU_INIT_L1_SOC — A5 & R2: adopt Apps SMMU and lock firmware translating banks. */
        { "apps_smmu_adopt", DAGU_INIT_L1_SOC,         10u,  hooks->apps_smmu_adopt, DAGU_INIT_FLAG_NONE     },

        /* DAGU_INIT_L2_STORAGE — publish the native UFS storage classes before the root wait
         * needs them (formerly a direct weak call in bsd_init.c after vfsinit()). */
        { "ufs_storage",     DAGU_INIT_L2_STORAGE,      10u,  hooks->ufs_storage,     DAGU_INIT_FLAG_OPTIONAL },

        /* DAGU_INIT_L3_EARLY_SERVICES — GPU bring-up service registration, then the independent
         * Video module (formerly two direct weak calls in bsd_init.c right after storage start). */
        { "gpu_bringup",     DAGU_INIT_L3_EARLY_SERVICES, 10u, hooks->gpu_bringup,    DAGU_INIT_FLAG_OPTIONAL },
        { "video",           DAGU_INIT_L3_EARLY_SERVICES, 20u, hooks->video,          DAGU_INIT_FLAG_OPTIONAL },

        /* DAGU_INIT_L4_PERIPHERALS — exact proven cold-boot sequence.
         * A3: sensors stages DaguSensorHid serially before its poll thread; battery probes at prio 65
         * so the first charging pass can read power.battery.temp_deci_c; charging then runs at prio 80. */
        { "keystore",        DAGU_INIT_L4_PERIPHERALS, 10u,  hooks->keystore,        DAGU_INIT_FLAG_OPTIONAL },
        { "backlight",       DAGU_INIT_L4_PERIPHERALS, 20u,  hooks->backlight,       DAGU_INIT_FLAG_OPTIONAL },
        { "usb_debug",       DAGU_INIT_L4_PERIPHERALS, 30u,  hooks->usb_debug,       DAGU_INIT_FLAG_OPTIONAL },
        { "touch",           DAGU_INIT_L4_PERIPHERALS, 40u,  hooks->touch,           DAGU_INIT_FLAG_OPTIONAL },
        { "buttons",         DAGU_INIT_L4_PERIPHERALS, 50u,  hooks->buttons,         DAGU_INIT_FLAG_OPTIONAL },
        { "sensors",         DAGU_INIT_L4_PERIPHERALS, 60u,  hooks->sensors,         DAGU_INIT_FLAG_OPTIONAL },
        { "battery",         DAGU_INIT_L4_PERIPHERALS, 65u,  hooks->battery,         DAGU_INIT_FLAG_OPTIONAL },
        { "audio",           DAGU_INIT_L4_PERIPHERALS, 70u,  hooks->audio,           DAGU_INIT_FLAG_OPTIONAL },
        { "charging",        DAGU_INIT_L4_PERIPHERALS, 80u,  hooks->charging,        DAGU_INIT_FLAG_OPTIONAL },
        { "bluetooth",       DAGU_INIT_L4_PERIPHERALS, 90u,  hooks->bluetooth,       DAGU_INIT_FLAG_OPTIONAL },
        { "wifi",            DAGU_INIT_L4_PERIPHERALS, 100u, hooks->wifi,            DAGU_INIT_FLAG_OPTIONAL },
        { "power_reset",     DAGU_INIT_L4_PERIPHERALS, 110u, hooks->power_reset,     DAGU_INIT_FLAG_OPTIONAL },

        /* DAGU_INIT_L6_LATE_GPU — A2: strictly after all display/sensor preModLoad/postModLoad. */
        { "gpu_late_start",  DAGU_INIT_L6_LATE_GPU,    10u,  hooks->gpu_late_start,  DAGU_INIT_FLAG_OPTIONAL },
    };

    (void)dagu_init_register_table(entries, DAGU_BOARD_INIT_HOOK_COUNT);
}

} /* namespace */

#if defined(DAGU_BOARD_INIT_HOST_TEST)
extern "C" VOID dagu_board_init_set_hooks_for_test(const DaguBoardInitHooks *hooks)
{
    if (hooks == nullptr) {
        const DaguBoardInitHooks empty = {
            nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
            nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
            nullptr, nullptr, nullptr, nullptr
        };
        gHostHooks = empty;
        return;
    }
    gHostHooks = *hooks;
}
#endif

extern "C" VOID dagu_board_init_register_all(VOID)
{
#if defined(DAGU_BOARD_INIT_HOST_TEST)
    RegisterManifest(&gHostHooks);
#else
    DaguBoardInitHooks hooks;
    hooks.monitor         = hw_mon_init;
    hooks.trust_cache     = dagu_trust_cache_init;
    hooks.apps_smmu_adopt = daguAppsSmmuAdoptHook;
    hooks.ufs_storage     = native_source_storage_start;
    hooks.gpu_bringup     = dagu_platform_late_init;
    hooks.video           = dagu_video_module_init;
    hooks.keystore        = native_keystore_probe;
    hooks.backlight       = dagu_backlight_probe;
    hooks.usb_debug       = dagu_usb_debug_probe;
    hooks.touch           = dagu_touch_probe;
    hooks.buttons         = dagu_buttons_probe;
    hooks.sensors         = dagu_sensors_probe;
    hooks.battery         = dagu_battery_probe;
    hooks.audio           = dagu_audio_probe;
    hooks.charging        = dagu_charging_init;
    hooks.bluetooth       = dagu_bt_probe_init;
    hooks.wifi            = dagu_wifi_phase_a_init;
    hooks.power_reset     = dagu_power_halt_restart_init;
    hooks.gpu_late_start  = dagu_gpu_late_start;
    RegisterManifest(&hooks);
#endif
}

extern "C" VOID dagu_board_init_run_early(VOID)
{
    dagu_board_init_register_all();
    (void)dagu_init_run_range(DAGU_INIT_L0_CORE, DAGU_INIT_L1_SOC);
}

extern "C" VOID dagu_board_init_run_bsd(VOID)
{
    dagu_board_init_register_all();
    (void)dagu_init_run_range(DAGU_INIT_L0_CORE, DAGU_INIT_L3_EARLY_SERVICES);
}

extern "C" VOID dagu_board_init_run_peripherals(VOID)
{
    dagu_board_init_register_all();
    (void)dagu_init_run_range(DAGU_INIT_L0_CORE, DAGU_INIT_L4_PERIPHERALS);
}

extern "C" VOID dagu_board_init_run_late_gpu(VOID)
{
    dagu_board_init_register_all();
    (void)dagu_init_run_level(DAGU_INIT_L6_LATE_GPU);
}

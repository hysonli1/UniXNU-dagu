// SPDX-License-Identifier: BSD-2-Clause-Patent
// Probe glue for DaguBacklight (dual KTZ8866 panel brightness).
// Registers DaguBacklight's OSMetaClass between preModLoad/postModLoad when
// boot-arg `backlight=1` is set, then starts the service.
#include "types.h"
#include "DebugUtil/DebugUtil.h"
#include <IOKit/IOService.h>
#include <libkern/OSKextLib.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>

extern kmod_info_t g_kernel_kmod_info;
extern "C" void dagu_backlight_static_init(void) __asm__("__GLOBAL__sub_I_DaguBacklight.cpp");
extern "C" void dagu_backlight_start(void);

// [0] stage (2 hw ready, 3 published, 4 impersonating AppleARMBacklight, <0 failed)
// [1] setProperties requests, [2] last level, [4] hw writes ok, [5] hw write errors
extern "C" volatile INT32 dagu_backlight_stats[8] = {0};

extern "C" void dagu_backlight_probe(void) {
    /* Backlight is TAG_DISPLAY::DISP_BL; DaguBacklight.cpp opens the sub-bit and applies the
     * boot args once dagu_backlight_start() runs. Nothing to parse here before the gate. */
    UINT32 enabled = 0;
    if (!PE_parse_boot_argn("backlight", &enabled, sizeof enabled) || enabled != 1) return;
    if (dagu_backlight_stats[0] != 0) return;
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) {
        dagu_backlight_stats[0] = -5;
        LOG_ERROR(TAG_DISPLAY, DISP_BL, "preModLoad failed; class not registered\n");
        return;
    }
    dagu_backlight_static_init();
    const OSReturn status = OSMetaClass::postModLoad(handle);
    if (status != kOSReturnSuccess) {
        dagu_backlight_stats[0] = -6;
        LOG_ERROR(TAG_DISPLAY, DISP_BL, "postModLoad failed rc=%d\n", (INT32)status);
        return;
    }
    dagu_backlight_start();
}

// SPDX-License-Identifier: BSD-2-Clause-Patent
// Boot-arg gate for the dagu's physical keys (`dagu-buttons=1`).
//
// One switch, one thread: the keys need no IOKit class of their own, no kext load and no registration window, so
// unlike the touch and backlight probes this one has no preModLoad/postModLoad step and adds nothing to
// __DATA,__mod_init_func. It starts DaguButtonsRuntime.cpp and reports what the arbiter looked like.
//
// The gate is checked once; the runtime is idempotent on its own, so a second call (another probe entry point, a
// re-run of the boot arg) cannot start a second poll thread.
#include "types.h"
#include "DebugUtil/DebugUtil.h"
#include <pexpert/pexpert.h>

/* DaguButtonsRuntime.cpp; exported for the board glue to call from the display-late probe, next to
 * dagu_touch_probe() and dagu_backlight_probe(), with the same `dagu-buttons=1` opt-in. */
extern "C" void dagu_buttons_runtime_start(void);

extern "C" void dagu_buttons_probe(void)
{
    /* Buttons are TAG_CORE::CORE_BTN. Only this sub-bit is opened for I/W/E, read back first: the
     * AKS probe owns CORE_AKS and must keep whatever mask it set. */
    {
        constexpr UINT64 kOwn = DEBUGUTIL_SUB_BIT(CORE_BTN);
        constexpr UINT32 kLevels = MASK_I | MASK_W | MASK_E;
        for (UINT32 lvl = LVL_V; lvl < LVL_COUNT; lvl++) {
            if ((kLevels & (1u << lvl)) == 0u) continue;
            const LevelIdx level = static_cast<LevelIdx>(lvl);
            DebugUtil::SetMask(TAG_CORE, level, DebugUtil::GetMask(TAG_CORE, level) | kOwn);
        }
        DebugUtil::ApplyBootArgs(TAG_CORE, MASK_ALL);
    }
    UINT32 enabled = 0;
    if (!PE_parse_boot_argn("dagu-buttons", &enabled, sizeof enabled) || enabled != 1) return;
    LOG_DEBUG(TAG_CORE, CORE_BTN, "dagu-buttons=1: starting the power/volume producer\n");
    dagu_buttons_runtime_start();
}

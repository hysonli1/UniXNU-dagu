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
    /* Idempotent: parses dagu-log-* once, so a probe that returns early still honours the core tag's mask. */
    DebugUtil::InitFromBootArgs();
    UINT32 enabled = 0;
    if (!PE_parse_boot_argn("dagu-buttons", &enabled, sizeof enabled) || enabled != 1) return;
    LOG_S_INFO(TAG_CORE, "probe", "dagu-buttons=1: starting the power/volume producer\n");
    dagu_buttons_runtime_start();
}

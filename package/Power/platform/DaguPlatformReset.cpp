// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// Install XNU's PE_halt_restart platform shutdown/restart callback via SM8250 PSCI 1.1.
//
// Deliberately kept in its own zero-constructor translation unit (libDaguPowerReset.a), separate
// from ApplePMGRNub (libShengPlatformPower.a, gated by CONFIG_XNU_SHENG_PMGR=n), so the platform
// reset callback always links and runs without introducing an unverified ApplePMGRNub service or
// any __DATA,__mod_init_func static constructor. The SM8250-AC EPSS CPU-frequency driver moved out of
// package/Power entirely (it is package/Performance/epss with its own archive now, scripts/dagu/
// dagu-epss.py); this archive no longer compiles it, and the weak call below stays as the one link-time
// pull that keeps EPSS's boot hook attached to the always-linked board-power bring-up.

#include <IOKit/IOPlatformExpert.h>

#include "types.h"
#include "DebugUtil/DebugUtil.h"
#include "DaguPowerDispatch.h"

/* DaguUsbCdc.cpp owns the DWC3 controller and provides this. Weak so a build without USB
 * still links cleanly and shuts down normally. */
extern "C" VOID dagu_usb_quiesce_for_reset(VOID) __attribute__((weak));

/* SM8250-AC EPSS CPU frequency (package/Performance/epss, scripts/dagu/dagu-epss.py). It used to be an
 * object of this archive; it is its own archive now, and this weak call is what keeps its boot hook
 * attached to the one TU that always links, without either package depending on the other's headers.
 * Weak, so a build that does not carry the EPSS archive still links and simply skips it; dagu_epss_init()
 * is idempotent and reads `dagu-epss` itself, defaulting to the read-only probe. */
extern "C" VOID dagu_epss_init(VOID) __attribute__((weak));

/* PM8150 SPMI wall clock (package/Power/rtc/DaguRtc.cpp), in this same archive for the same reason:
 * this TU always links, so the clock is always reachable. Weak so dropping the object keeps this file
 * linkable; dagu_rtc_init() is idempotent, reads `dagu-rtc` itself (default 0 = inert, board.toml sets
 * 1) and, when it resolves a time, writes it into XNU's calendar before userland starts. It runs last
 * because it is the only probe here that touches the *global* clock: everything above must have
 * finished its own bring-up first, and a refused RTC must not be able to prevent it. */
extern "C" VOID dagu_rtc_init(VOID) __attribute__((weak));

static UINT64 daguPsciCall(UINT64 fid, UINT64 a1)
{
    register UINT64 x0 __asm__("x0") = fid;
    register UINT64 x1 __asm__("x1") = a1;
    register UINT64 x2 __asm__("x2") = 0;
    register UINT64 x3 __asm__("x3") = 0;
    __asm__ volatile("smc #0"
                     : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3)
                     :
                     : "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14",
                       "x15", "x16", "x17", "memory");
    return x0;
}

static UINT32 gPsciVersion;
static bool   gSystemOffAvailable;
static bool   gSystemResetAvailable;
static UINT32 gInitDone;

static INT32 daguPlatformPowerInvoke(UINT32 fid)
{
    /* Stop DWC3 RUN_STOP before tearing the SoC down so the bootloader finds an idle PHY. */
    if (dagu_usb_quiesce_for_reset != nullptr) {
        dagu_usb_quiesce_for_reset();
    }

    __asm__ volatile("msr daifset, #3" ::: "memory");

    const UINT64 status = daguPsciCall(fid, 0);

    LOG_ERROR(TAG_CORE, CORE_POWER, "PSCI 0x%x returned 0x%llx; transition refused\n",
              fid, (unsigned long long)status);
    return -1;
}

/* Signature matches XNU's `extern int (*PE_halt_restart)(unsigned int type);`. */
static INT32 daguPlatformHaltRestart(unsigned int type)
{
    if (daguPowerRequestsTransition(type)) {
        LOG_INFO(TAG_CORE, CORE_POWER, "haltRestart type=%u off=%u reset=%u\n",
                 type, gSystemOffAvailable ? 1u : 0u, gSystemResetAvailable ? 1u : 0u);
    }
    return daguPowerDispatch(type, gSystemOffAvailable, gSystemResetAvailable,
                             daguPlatformPowerInvoke);
}

extern "C" VOID dagu_power_halt_restart_init(VOID)
{
    if (__atomic_exchange_n(&gInitDone, 1u, __ATOMIC_ACQ_REL) != 0u) {
        return;
    }

    /* Enable TAG_CORE::CORE_POWER without disturbing sibling CORE_* sub-masks. */
    constexpr UINT64 kOwn = DEBUGUTIL_SUB_BIT(CORE_POWER);
    constexpr UINT32 kLevels = MASK_I | MASK_W | MASK_E;
    for (UINT32 lvl = LVL_V; lvl < LVL_COUNT; lvl++) {
        if ((kLevels & (1u << lvl)) == 0u) continue;
        const LevelIdx level = static_cast<LevelIdx>(lvl);
        DebugUtil::SetMask(TAG_CORE, level, DebugUtil::GetMask(TAG_CORE, level) | kOwn);
    }
    DebugUtil::ApplyBootArgs(TAG_CORE, MASK_ALL);

    gPsciVersion = static_cast<UINT32>(daguPsciCall(DAGU_PSCI_VERSION, 0));
    gSystemOffAvailable = static_cast<INT32>(daguPsciCall(DAGU_PSCI_FEATURES,
                                                          DAGU_PSCI_SYSTEM_OFF)) >= 0;
    gSystemResetAvailable = static_cast<INT32>(daguPsciCall(DAGU_PSCI_FEATURES,
                                                            DAGU_PSCI_SYSTEM_RESET)) >= 0;

    int (*expected)(unsigned int) = nullptr;
    const bool installed = __atomic_compare_exchange_n(&PE_halt_restart, &expected,
                                                       daguPlatformHaltRestart, false,
                                                       __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);

    LOG_INFO(TAG_CORE, CORE_POWER,
             "platform halt/restart %s; PSCI v%x off=%u reset=%u\n",
             installed ? "installed" : "retained (already owned)",
             gPsciVersion, gSystemOffAvailable ? 1u : 0u, gSystemResetAvailable ? 1u : 0u);

    /* The CPU-frequency tables, if the EPSS archive is in this build. Probe-only unless `dagu-epss`
     * says otherwise, and it must never be able to prevent the halt/restart install above, so a refused
     * or unmapped EPSS only logs (package/Performance/epss). */
    if (dagu_epss_init != nullptr) {
        dagu_epss_init();
    }

    /* Last: the wall clock. On this board IOKitInitializeTime() has already run (CONFIG_XNU_SHENG_PMGR
     * is n, so this init comes from the display late probe inside bsd_autoconf), which is exactly why
     * dagu_rtc_init() does not rely on its registered clock read but sets the calendar itself. */
    if (dagu_rtc_init != nullptr) {
        dagu_rtc_init();
    }
}

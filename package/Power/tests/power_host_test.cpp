/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host test for the dagu PE_halt_restart dispatch (package/Power/DaguPowerDispatch.h).
 *
 * The dispatch is the part of the platform-power path that must not need a device, a kernel or
 * an IOKit header to be checked: it is a pure function from (kPE* type, PSCI capability) to
 * (issue SYSTEM_OFF, issue SYSTEM_RESET, or decline). Every case below is one that XNU really
 * sends -- the notification codes arrive during panic, the transition codes arrive when the
 * user asked for a shutdown -- so the interesting failures are (a) a notification that powers
 * the machine off in the middle of writing a panic log and (b) a transition that is issued on a
 * board whose firmware said it cannot do it.
 *
 * DAGU_POWER_HOSTED makes DaguPowerDispatch.h supply its own copy of the kPE* enum instead of
 * including <IOKit/IOPlatformExpert.h>. The values are Apple's, and PlatformPower.cpp is built
 * against the header's copy in the kernel, so a drift between the two is the one bug this test
 * cannot see; ValueLadder() pins the numbering so a change to either copy is at least caught
 * here.
 *
 * Build/run (from the device repository root):
 *   clang++ -std=c++17 -Wall -Wextra -Werror -DDAGU_POWER_HOSTED \
 *       -I package/common -I package/Power \
 *       package/Power/tests/power_host_test.cpp -o /tmp/power_host_test && /tmp/power_host_test
 */
#include "DaguPowerDispatch.h"

#include <cstdio>

static INT32 gFailures;

static VOID Check(BOOL ok, const CHAR8 *what)
{
    if (!ok) {
        std::printf("FAIL %s\n", what);
        gFailures++;
    }
}

/* Records what the dispatch asked the firmware to do. A test that only looked at the return
 * value could not tell "declined, returned -1" from "called the firmware and the firmware said
 * no"; the call log is what proves a notification code never reaches `smc`. */
struct InvokeLog {
    UINT32 calls;
    UINT32 lastFid;
    bool   sawOff;
    bool   sawReset;
    bool   sawOther;
};

static InvokeLog gLog;

static VOID ResetLog()
{
    gLog.calls = 0;
    gLog.lastFid = 0;
    gLog.sawOff = false;
    gLog.sawReset = false;
    gLog.sawOther = false;
}

/* The stub answers like a firmware that took the transition: a real one never returns, but the
 * dispatch has to keep its return value intact if a call does come back, so the stub replies
 * with a value that is distinguishable from -1 and from 0. */
static INT32 FakeInvoke(UINT32 fid)
{
    gLog.calls++;
    gLog.lastFid = fid;
    if (fid == DAGU_PSCI_SYSTEM_OFF) {
        gLog.sawOff = true;
    } else if (fid == DAGU_PSCI_SYSTEM_RESET) {
        gLog.sawReset = true;
    } else {
        gLog.sawOther = true;
    }
    return 7;
}

/* The dispatch must not call `invoke` at all when it declines, and the caller has to be able to
 * tell that apart from a firmware refusal. */
static VOID ExpectDeclined(UINT32 type, BOOL off, BOOL reset, const CHAR8 *what)
{
    ResetLog();
    const INT32 rc = daguPowerDispatch(type, off, reset, FakeInvoke);
    Check(rc == -1, what);
    Check(gLog.calls == 0u, "declined type must not reach the firmware");
}

static VOID ExpectTransition(UINT32 type, UINT32 expectedFid, const CHAR8 *what)
{
    ResetLog();
    const INT32 rc = daguPowerDispatch(type, true, true, FakeInvoke);
    Check(rc == 7, what);
    Check(gLog.calls == 1u, "transition must reach the firmware exactly once");
    Check(gLog.lastFid == expectedFid, "transition must use the matching PSCI function id");
}

/* ---------------------------------------------------------------------------------------------
 * 1. The PSCI function ids.
 *
 * A wrong constant here is a hang, not a wrong answer: the SMC does not return for an id the
 * firmware does not know, and it returns the wrong operator's error for an id it knows but does
 * not own. The SMC32 encoding is (0x84000000 | function number) with function numbers 0x00,
 * 0x08 and 0x09 for version/off/reset and 0x0a for features. */

static VOID PsciFunctionIds()
{
    Check(DAGU_PSCI_VERSION == 0x84000000u, "PSCI_VERSION id");
    Check(DAGU_PSCI_SYSTEM_OFF == 0x84000008u, "PSCI_SYSTEM_OFF id");
    Check(DAGU_PSCI_SYSTEM_RESET == 0x84000009u, "PSCI_SYSTEM_RESET id");
    Check(DAGU_PSCI_FEATURES == 0x8400000Au, "PSCI_FEATURES id");
    Check(DAGU_PSCI_FEATURES == DAGU_PSCI_SYSTEM_RESET + 1u, "SYSTEM_RESET..FEATURES are adjacent");
}

/* ---------------------------------------------------------------------------------------------
 * 2. The type-code ladder.
 *
 * These are the values in <IOKit/IOPlatformExpert.h> (dagu build, xnu-b7545ced): an anonymous
 * enum from kPEHaltCPU = 0 to kPEPanicDiagnosticsInProgress = 11. Written out per name so a
 * reordering upstream shows up as a specific failure instead of a silently misrouted panic. */

static VOID ValueLadder()
{
    Check(kPEHaltCPU == 0u, "kPEHaltCPU is 0");
    Check(kPERestartCPU == 1u, "kPERestartCPU is 1");
    Check(kPEHangCPU == 2u, "kPEHangCPU is 2");
    Check(kPEUPSDelayHaltCPU == 3u, "kPEUPSDelayHaltCPU is 3");
    Check(kPEPanicRestartCPU == 4u, "kPEPanicRestartCPU is 4");
    Check(kPEPanicSync == 5u, "kPEPanicSync is 5");
    Check(kPEPagingOff == 6u, "kPEPagingOff is 6");
    Check(kPEPanicBegin == 7u, "kPEPanicBegin is 7");
    Check(kPEPanicEnd == 8u, "kPEPanicEnd is 8");
    Check(kPEPanicRestartCPUNoCallouts == 9u, "kPEPanicRestartCPUNoCallouts is 9");
    Check(kPEPanicDiagnosticsDone == 10u, "kPEPanicDiagnosticsDone is 10");
    Check(kPEPanicDiagnosticsInProgress == 11u, "kPEPanicDiagnosticsInProgress is 11");
}

/* ---------------------------------------------------------------------------------------------
 * 3. Power off: kPEHaltCPU and kPEUPSDelayHaltCPU.
 *
 * IOPlatformExpert rewrites kPEUPSDelayHaltCPU to kPEHaltCPU before calling the platform on
 * x86 and passes it through unchanged on arm64, so both spellings have to behave identically. */

static VOID HaltUsesSystemOff()
{
    ExpectTransition(kPEHaltCPU, DAGU_PSCI_SYSTEM_OFF, "kPEHaltCPU powers off");
    Check(gLog.sawOff && !gLog.sawReset, "kPEHaltCPU must call SYSTEM_OFF only");

    ExpectTransition(kPEUPSDelayHaltCPU, DAGU_PSCI_SYSTEM_OFF, "kPEUPSDelayHaltCPU powers off");
    Check(gLog.sawOff && !gLog.sawReset, "kPEUPSDelayHaltCPU must call SYSTEM_OFF only");

    /* Capability is per direction: a board that can reset but not power off must not reset when
     * asked to halt. This is the mistake that turns "shut down" into "reboot", which is worse
     * than refusing to shut down because it also loses whatever state the user meant to keep. */
    ExpectDeclined(kPEHaltCPU, false, true, "kPEHaltCPU declines without SYSTEM_OFF");
    ExpectDeclined(kPEUPSDelayHaltCPU, false, true,
                   "kPEUPSDelayHaltCPU declines without SYSTEM_OFF");
}

/* ---------------------------------------------------------------------------------------------
 * 4. Reset: kPERestartCPU and the two panic restart codes.
 *
 * kPEPanicRestartCPU is what the panic path sends after its callouts, and
 * kPEPanicRestartCPUNoCallouts is what it sends when the callouts were skipped; both mean the
 * same transition once they reach the platform. */

static VOID RestartUsesSystemReset()
{
    static const struct {
        UINT32 code;
        const CHAR8 *name;
    } kResetCodes[] = {
        { kPERestartCPU, "kPERestartCPU" },
        { kPEPanicRestartCPU, "kPEPanicRestartCPU" },
        { kPEPanicRestartCPUNoCallouts, "kPEPanicRestartCPUNoCallouts" },
    };

    for (UINT32 i = 0; i < ARRAY_SIZE(kResetCodes); i++) {
        ExpectTransition(kResetCodes[i].code, DAGU_PSCI_SYSTEM_RESET, kResetCodes[i].name);
        Check(gLog.sawReset && !gLog.sawOff, "reset codes must call SYSTEM_RESET only");
    }

    /* The mirror of the halt case: reset capability must not leak into a power off. */
    for (UINT32 i = 0; i < ARRAY_SIZE(kResetCodes); i++) {
        ExpectDeclined(kResetCodes[i].code, true, false, "reset declines without SYSTEM_RESET");
    }
}

/* ---------------------------------------------------------------------------------------------
 * 5. Notifications: returning 0 without touching the firmware.
 *
 * This is the block that protects the panic log. Each of these codes is sent while the panic
 * path is still collecting state, some once per CPU; a SYSTEM_RESET from any of them truncates
 * the log the machine is about to write, and a SYSTEM_OFF loses it entirely. */

static VOID NotificationsAreInert()
{
    static const struct {
        UINT32 code;
        const CHAR8 *name;
    } kNotificationCodes[] = {
        { kPEPanicSync, "kPEPanicSync" },
        { kPEPagingOff, "kPEPagingOff" },
        { kPEPanicBegin, "kPEPanicBegin" },
        { kPEPanicEnd, "kPEPanicEnd" },
        { kPEPanicDiagnosticsDone, "kPEPanicDiagnosticsDone" },
        { kPEPanicDiagnosticsInProgress, "kPEPanicDiagnosticsInProgress" },
    };

    for (UINT32 i = 0; i < ARRAY_SIZE(kNotificationCodes); i++) {
        const UINT32 code = kNotificationCodes[i].code;
        const CHAR8 *name = kNotificationCodes[i].name;

        /* Even with both capabilities advertised, a notification must stay inert: the check is
         * unconditional so a future "off is available now" cannot turn it into a transition. */
        ResetLog();
        const INT32 rc = daguPowerDispatch(code, true, true, FakeInvoke);
        Check(rc == 0, name);
        Check(gLog.calls == 0u, "notification must not reach the firmware");

        /* And with neither capability, the answer is still 0, not -1: 0 means "the platform did
         * its part", and the panic path relies on the notification codes not failing. */
        ResetLog();
        const INT32 rcNoCaps = daguPowerDispatch(code, false, false, FakeInvoke);
        Check(rcNoCaps == 0, "notification answers 0 without capabilities too");
        Check(gLog.calls == 0u, "notification must not reach the firmware without capabilities");

        Check(!daguPowerRequestsTransition(code), "notification is not a transition");
    }
}

/* ---------------------------------------------------------------------------------------------
 * 6. Values the dispatch must decline.
 *
 * kPEHangCPU is the interesting one: IOPlatformExpert spins forever on it before ever reaching
 * the platform callback, so a dispatch that restarted would look like a hang that recovered.
 * Anything past the known ladder is a future XNU code, and -1 is the honest answer for a
 * platform that does not implement it. */

static VOID UnknownValuesDecline()
{
    ExpectDeclined(kPEHangCPU, true, true, "kPEHangCPU declines even with both capabilities");

    static const UINT32 kUnknown[] = { 12u, 13u, 32u, 0x7fffffffu, 0xffffffffu };
    for (UINT32 i = 0; i < ARRAY_SIZE(kUnknown); i++) {
        ExpectDeclined(kUnknown[i], true, true, "unknown type declines");
        Check(!daguPowerRequestsTransition(kUnknown[i]), "unknown type is not a transition");
    }
}

/* ---------------------------------------------------------------------------------------------
 * 7. Coverage: every value 0..11 is classified, and the classification matches the dispatch.
 *
 * The four blocks above name the codes they care about; this one catches the opposite mistake,
 * a code that is in the ladder but that nobody remembered to route. Each value must either be
 * a transition (and then actually call the firmware) or a notification (and then never call it). */

static VOID EveryCodeIsClassified()
{
    for (UINT32 code = 0; code <= kPEPanicDiagnosticsInProgress; code++) {
        ResetLog();
        const INT32 rc = daguPowerDispatch(code, true, true, FakeInvoke);
        const bool transition = daguPowerRequestsTransition(code);

        if (transition) {
            Check(rc == 7, "every transition code reaches the firmware");
            Check(gLog.calls == 1u, "every transition code makes exactly one call");
        } else {
            Check(gLog.calls == 0u, "a non-transition code never reaches the firmware");
            /* kPEHangCPU and anything unknown decline; notifications answer 0. Nothing in the
             * ladder is allowed to answer "handled" while also doing nothing, or the reverse. */
            const bool notification = (code >= kPEPanicSync) && (code != kPEPanicRestartCPU) &&
                                       (code != kPEPanicRestartCPUNoCallouts) &&
                                       (code != kPEHangCPU);
            if (notification) {
                Check(rc == 0, "a notification code answers 0");
            } else {
                Check(rc == -1, "a non-notification, non-transition code answers -1");
            }
        }
    }
}

/* ---------------------------------------------------------------------------------------------
 * 8. A missing invoke pointer.
 *
 * PlatformPower.cpp passes a function that always exists, so this cannot happen there; the
 * dispatch still guards it because `call invoke(...)` on a null pointer inside the halt path
 * would fault on a CPU that is already shutting down, and a fault there is unloggable. */

static VOID NullInvokeDeclines()
{
    ResetLog();
    Check(daguPowerDispatch(kPEHaltCPU, true, true, nullptr) == -1,
          "halt with a null invoke declines");
    Check(daguPowerDispatch(kPERestartCPU, true, true, nullptr) == -1,
          "restart with a null invoke declines");
    /* Notifications do not consult invoke at all, so they still answer 0. */
    Check(daguPowerDispatch(kPEPanicSync, true, true, nullptr) == 0,
          "notification ignores a null invoke");
    Check(gLog.calls == 0u, "a null invoke is never called");
}

int main()
{
    PsciFunctionIds();
    ValueLadder();
    HaltUsesSystemOff();
    RestartUsesSystemReset();
    NotificationsAreInert();
    UnknownValuesDecline();
    EveryCodeIsClassified();
    NullInvokeDeclines();

    if (gFailures) {
        std::printf("%d failure(s)\n", gFailures);
        return 1;
    }
    std::printf("power M0 host tests: ok\n");
    return 0;
}

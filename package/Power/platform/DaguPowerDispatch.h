// SPDX-License-Identifier: BSD-2-Clause-Patent
// PE_halt_restart dispatch for the dagu (Xiaomi Pad 5 Pro 12.4, SM8250-AC "kona").
//
// This header is the half of the platform-power path that has no hardware in it: given the
// XNU type code and what the firmware says it can do, decide whether to issue a PSCI
// SYSTEM_OFF, a PSCI SYSTEM_RESET, or nothing at all. PlatformPower.cpp owns the other half
// (the SMCCC call, the USB quiesce and the atomic install); keeping the decision here means
// the host test can check every kPE* value without a kernel, an IOKit header or a device.
//
// The one rule that matters: the panic notification codes (kPEPanicSync .. kPEPanicDiagnosticsInProgress)
// arrive on the panic path, before XNU has finished writing its own crash state, and several of
// them are sent more than once. Nothing here may generate a firmware transition for them; they
// must fall through so the panic machinery continues to the HALF the caller really wants.
#ifndef DAGU_POWER_DISPATCH_H
#define DAGU_POWER_DISPATCH_H

#include "types.h"

// ---------------------------------------------------------------------------------------------
// PSCI / SMCCC function identifiers (SMC32 calling convention, ARM PSCI 1.0+).
//
// These are the 32-bit SMC32 encodings: owner 0b0100 (Standard Secure Service), function
// numbers 0x00..0x0a. PSCI_VERSION/SYSTEM_OFF/SYSTEM_RESET take no arguments, FEATURES takes
// the function id being asked about in x1.
#define DAGU_PSCI_VERSION        0x84000000u
#define DAGU_PSCI_SYSTEM_OFF     0x84000008u
#define DAGU_PSCI_SYSTEM_RESET   0x84000009u
#define DAGU_PSCI_FEATURES       0x8400000Au

// ---------------------------------------------------------------------------------------------
// The kPE* type codes.
//
// When this header is compiled into the kernel, <IOKit/IOPlatformExpert.h> has already defined
// them as an anonymous enum and the two sets must stay identical or the dispatch below would
// silently route a panic notification into a restart. The kernel build therefore uses Apple's
// values and the hosted build defines its own copy with the same numbering, so the host test
// exercises the same 0..11 ladder the kernel sees.
#if !defined(DAGU_POWER_HOSTED)
#include <IOKit/IOPlatformExpert.h>
#else
enum {
	kPEHaltCPU                     = 0,
	kPERestartCPU                  = 1,
	kPEHangCPU                     = 2,
	kPEUPSDelayHaltCPU             = 3,
	kPEPanicRestartCPU             = 4,
	kPEPanicSync                   = 5,
	kPEPagingOff                   = 6,
	kPEPanicBegin                  = 7,
	kPEPanicEnd                    = 8,
	kPEPanicRestartCPUNoCallouts   = 9,
	kPEPanicDiagnosticsDone        = 10,
	kPEPanicDiagnosticsInProgress  = 11,
};
#endif /* !DAGU_POWER_HOSTED */

// ---------------------------------------------------------------------------------------------
// The decision table.
//
// `offAvailable` / `resetAvailable` are the answers PSCI_FEATURES gave for SYSTEM_OFF and
// SYSTEM_RESET at install time, not a guess. PSCI_FEATURES returns 0 for a supported function and a
// negative PSCI error code otherwise; on this board the probe reads 0 for both, so both bits are
// true and a shutdown really powers the machine off. When either comes back negative the dispatch
// returns -1 instead of entering an SMC that will not return, which leaves XNU's caller holding an
// honest "nobody could do this" rather than a hang.
//
// `invoke` is the caller's SMCCC entry point and is only ever reached for the two transition
// codes. A null invoke is treated as "the firmware cannot do this" rather than crashing: the
// halt path also runs on a panicking CPU where a bad call is unrecoverable.

// True only for the type codes that represent a firmware transition, i.e. the ones this file
// actually acts on. Callers use it to decide whether a diagnostic line is safe: the notification
// codes can arrive with the panic lock held, and the transition codes cannot return.
static inline bool daguPowerRequestsTransition(UINT32 type)
{
    switch (type) {
    case kPEHaltCPU:
    case kPEUPSDelayHaltCPU:
    case kPERestartCPU:
    case kPEPanicRestartCPU:
    case kPEPanicRestartCPUNoCallouts:
        return true;
    default:
        return false;
    }
}
static inline INT32 daguPowerDispatch(UINT32 type, bool offAvailable, bool resetAvailable,
                                      INT32 (*invoke)(UINT32 psciFid))
{
    switch (type) {
    case kPEHaltCPU:
    case kPEUPSDelayHaltCPU:
        // Power off. kPEUPSDelayHaltCPU means "restart on power loss was armed, continue with the
        // shutdown anyway"; by the time it reaches the platform callback IOPlatformExpert has
        // already rewritten it to kPEHaltCPU, and the kernel hands it to us unchanged, so both
        // spellings belong to the same transition.
        if (!offAvailable || invoke == nullptr) {
            return -1;
        }
        return invoke(DAGU_PSCI_SYSTEM_OFF);

    case kPERestartCPU:
    case kPEPanicRestartCPU:
    case kPEPanicRestartCPUNoCallouts:
        // Reset. The two panic variants are only distinguishable to the callout machinery; once
        // the platform owns the reset, `smc` is the same instruction either way.
        if (!resetAvailable || invoke == nullptr) {
            return -1;
        }
        return invoke(DAGU_PSCI_SYSTEM_RESET);

    case kPEPanicSync:
    case kPEPagingOff:
    case kPEPanicBegin:
    case kPEPanicEnd:
    case kPEPanicDiagnosticsDone:
    case kPEPanicDiagnosticsInProgress:
        // Notifications. Answering 0 says "the platform handled its part" so the panic path keeps
        // moving toward the kPEPanicRestartCPUNoCallouts that actually restarts. A transition
        // here would cut the panic log and the crash dump short.
        return 0;

    default:
        // kPEHangCPU is deliberately left to IOPlatformExpert's own spin loop: a platform that
        // returned from it would look like a hang that recovered, which is worse than the hang
        // itself. Any future type code lands here too, and -1 keeps XNU's "nobody handled it".
        return -1;
    }
}

#endif /* DAGU_POWER_DISPATCH_H */

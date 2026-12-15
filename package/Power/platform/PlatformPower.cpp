// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// Minimal PMGR shim for a non-Apple platform.
//
// The target AMFI waits for a service called "ApplePMGRNub" and then reads one register
// through it. On Apple silicon that service is the real power manager; on this Qualcomm
// part no such hardware exists, so the boot always ends in "AMFI: No PMGR root".
//
// Step one only: publish a service with that class name so the match can succeed and see
// what the boot does next. The provider object AMFI dereferences at nub+0x88, and the two
// register methods it dispatches through it (vtable slots 321 and 324), are not modelled yet.
//
/* A kernel TU: <IOKit/IOService.h> first (it defines IOService, APPLE_KEXT_OVERRIDE and its own
 * BOOL), then package/common/types.h for the width types. */
#include <IOKit/IOService.h>

#include "types.h"

/* ArmCpu.cpp declares this as `void (*)(boolean_t)` and weak-imports it, but also assigns to it,
 * which requires a definition with storage. boolean_t is int on arm64, so this keeps the kernel's
 * own spelling. NativeUfs-dagu/native_source_storage_parent.cpp carries the identical definition
 * for the same reason: the symbol is one weak slot, and both TUs must agree on the pointee. */
extern "C" void (*arm64_platform_sleep_hook)(boolean_t) __attribute__((weak)) = nullptr;
extern "C" VOID dagu_power_halt_restart_init(VOID) __attribute__((weak));
/* The two virtual overrides keep the exact IOService signature (bool / void): Apple's header
 * declares them, and a differently-spelled override would fail to bind. */
class ApplePMGRNub : public IOService {
    OSDeclareDefaultStructors(ApplePMGRNub)
public:
    bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
    void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(ApplePMGRNub, IOService)

bool ApplePMGRNub::start(IOService *provider)
{
    if (!IOService::start(provider)) {
        return false;
    }
    registerService();
    return true;
}

void ApplePMGRNub::stop(IOService *provider)
{
    IOService::stop(provider);
}

// Called from the patched bsd_init before AMFI runs.
extern "C" void sheng_pmgr_run(void)
{
    ApplePMGRNub *nub = new ApplePMGRNub;
    if (nub != nullptr) {
        if (nub->init()) {
            nub->registerService();
        } else {
            nub->release();
        }
    }
    if (dagu_power_halt_restart_init != nullptr) {
        dagu_power_halt_restart_init();
    }
}

// SPDX-License-Identifier: BSD-2-Clause-Patent
// Board glue for UniXNU's AppleKeyStoreState component on dagu (SM8250-AC / iPadOS 17.7.11-21H461).
// Registers the owned AppleKeyStore IOKit service so MobileKeyBag's MKBEventsRegister() succeeds
// (unblocking liveactivitiesd -> chronod -> SpringBoard) and, when aks=1 is set, answers libaks
// state queries + software key wrapping keyed from /chosen/unique-chip-id.
/* A kernel TU: the IOKit/XNU headers first (they declare kmod_info_t, IOService and OSData with
 * their own width types), then the board headers. types.h reuses those names: BOOL is the C++
 * builtin and UINT8..UINT64 / INT8..INT64 are the same fixed-width types. */
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOService.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSSymbol.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>

#include "types.h"
// DebugUtil v2: the masks start at zero, so the probe opens only its own CORE_AKS bits
// (see native_keystore_probe) and leaves the other TAG_CORE sub-modules' bits alone.
#include "DebugUtil/DebugUtil.h"

extern kmod_info_t g_kernel_kmod_info;
extern "C" VOID native_keyevents_static_init(void) __asm__("__GLOBAL__sub_I_NativeKeyStoreEvents.cpp");
extern "C" IOService *native_keyevents_allocate(void);

extern "C" {
volatile UINT32 native_keyevents_stage = 0;
volatile UINT32 native_keyevents_refused_opens = 0;
volatile INT32 native_keyevents_status = -1;
volatile UINT64 native_keyevents_service = 0;
volatile UINT32 native_aks_opens = 0;
volatile UINT32 native_aks_calls = 0;

VOID native_keyevents_open_refused(void) {
    native_keyevents_refused_opens = native_keyevents_refused_opens + 1;
}

BOOL native_aks_state_enabled(void) {
    static INT32 cached = -1;
    if (cached < 0) {
        UINT32 value = 0;
        cached = PE_parse_boot_argn("aks", &value, sizeof(value)) && value == 1;
    }
    return cached == 1;
}

// aks-sls=<n> overrides the reported lock state (default 0 = unlocked; 3 = "no passcode").
UINT32 native_aks_lock_state(void) {
    static INT32 cached = -1;
    if (cached < 0) {
        UINT32 value = 0;
        if (!PE_parse_boot_argn("aks-sls", &value, sizeof(value)) || value > 7) {
            value = 0;
        }
        cached = (INT32)value;
    }
    return (UINT32)cached;
}

// The identity that keys software wrapping. Zero when the platform has none, which fails wrapping.
UINTN native_aks_device_id(UINT8 *out, UINTN capacity) {
    IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
    OSData *id = chosen ? OSDynamicCast(OSData, chosen->getProperty("unique-chip-id")) : nullptr;
    UINTN n = 0;
    if (id && id->getLength() >= 8 && id->getLength() <= capacity) {
        const UINT8 *bytes = static_cast<const UINT8 *>(id->getBytesNoCopy());
        BOOL nonzero = false;
        for (UINT32 i = 0; i < id->getLength(); ++i) {
            out[i] = bytes[i];
            nonzero |= (bytes[i] != 0);
        }
        if (nonzero) {
            n = id->getLength();
        }
    }
    if (chosen) {
        chosen->release();
    }
    return n;
}

static BOOL native_aks_debug_enabled(void) {
    static INT32 cached = -1;
    if (cached < 0) {
        UINT32 value = 0;
        cached = PE_parse_boot_argn("aks-debug", &value, sizeof(value)) && value == 1;
    }
    return cached == 1;
}

VOID native_aks_opened(void) {
    UINT32 count = native_aks_opens + 1;
    native_aks_opens = count;
    // Per-open detail: high frequency, so it only ever runs under LOG_VERBOSE, and the
    // pre-existing aks-debug sampling stays as the second gate.
    if (native_aks_debug_enabled() && (count <= 8 || (count % 32) == 0)) {
        LOG_VERBOSE(TAG_CORE, CORE_AKS, "open #%u (calls=%u)\n", count, native_aks_calls);
    }
}

VOID native_aks_call(UINT32 selector, INT32 result) {
    UINT32 count = native_aks_calls + 1;
    native_aks_calls = count;
    if (result != 0) {
        // A non-zero rc is a real failure but can repeat every call: keep the existing cap
        // and demote it to DEBUG, so the operator opts in with dagu-log-core-d=<mask>.
        static UINT32 errLogs = 0;
        if (++errLogs <= 16) {
            LOG_DEBUG(TAG_CORE, CORE_AKS, "call #%u sel=%u rc=0x%x\n", count, selector,
                      (UINT32)result);
        }
    } else if (native_aks_debug_enabled() && count <= 16) {
        LOG_VERBOSE(TAG_CORE, CORE_AKS, "call #%u sel=%u rc=0\n", count, selector);
    }
}
} // extern "C"

extern "C" VOID native_keystore_probe(void) {
    // DebugUtil v2 starts every mask at zero. TAG_CORE is shared with package/Buttons (CORE_BTN)
    // and the GPU-side probes, so enable only this module's AKS bit per level instead of
    // overwriting the whole TAG_CORE mask. Idempotent: OR-ing the same bit twice is a no-op.
    DebugUtil::SetMask(TAG_CORE, LVL_I, DebugUtil::GetMask(TAG_CORE, LVL_I) | DEBUGUTIL_SUB_BIT(CORE_AKS));
    DebugUtil::SetMask(TAG_CORE, LVL_W, DebugUtil::GetMask(TAG_CORE, LVL_W) | DEBUGUTIL_SUB_BIT(CORE_AKS));
    DebugUtil::SetMask(TAG_CORE, LVL_E, DebugUtil::GetMask(TAG_CORE, LVL_E) | DEBUGUTIL_SUB_BIT(CORE_AKS));
    DebugUtil::ApplyBootArgs(TAG_CORE, MASK_ALL);

    UINT32 enabled = 0;
    if (!PE_parse_boot_argn("offline-key-events", &enabled, sizeof(enabled)) || enabled != 1 ||
        native_keyevents_stage) {
        return;
    }
    native_keyevents_stage = 1;
    native_keyevents_status = kIOReturnNotPermitted;
    IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
    if (!chosen) {
        native_keyevents_status = kIOReturnNoDevice;
        LOG_ERROR(TAG_CORE, CORE_AKS, "/chosen missing\n");
        return;
    }
    OSData *data = OSDynamicCast(OSData, chosen->getProperty("ephemeral-storage"));
    UINT32 ephemeral = 0;
    if (data && data->getLength() == sizeof(ephemeral)) {
        memcpy(&ephemeral, data->getBytesNoCopy(), sizeof(ephemeral));
    }
    OSSafeReleaseNULL(chosen);

    // A persistent Data store (no ephemeral-storage) still has no SEP: aks=1 keeps the owned service.
    const BOOL aksEnabled = native_aks_state_enabled();
    if (ephemeral != 1 && !aksEnabled) {
        // Expected on a board without SEP: a normal skip, not a failure.
        LOG_INFO(TAG_CORE, CORE_AKS, "skipped (ephemeral=%u aks=%u)\n", ephemeral,
                 aksEnabled ? 1u : 0u);
        return;
    }

    const OSSymbol *name = OSSymbol::withCString("AppleKeyStore");
    BOOL absent = name && !OSMetaClass::getMetaClassWithName(name);
    OSSafeReleaseNULL(name);
    if (!absent) {
        LOG_INFO(TAG_CORE, CORE_AKS, "AppleKeyStore already registered\n");
        return;
    }

    IOService *provider = IOService::getResourceService();
    if (!provider) {
        LOG_ERROR(TAG_CORE, CORE_AKS, "resource service missing\n");
        return;
    }

    VOID *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) {
        LOG_ERROR(TAG_CORE, CORE_AKS, "preModLoad failed\n");
        return;
    }
    native_keyevents_static_init();
    native_keyevents_status = OSMetaClass::postModLoad(handle);
    if (native_keyevents_status) {
        LOG_ERROR(TAG_CORE, CORE_AKS, "postModLoad failed rc=0x%x\n", (UINT32)native_keyevents_status);
        return;
    }
    native_keyevents_stage = 2;

    IOService *service = native_keyevents_allocate();
    BOOL initialized = service && service->init();
    BOOL attached = initialized && service->attach(provider);
    BOOL started = attached && service->start(provider);
    if (!started) {
        if (attached) {
            service->detach(provider);
        }
        OSSafeReleaseNULL(service);
        native_keyevents_status = kIOReturnError;
        LOG_ERROR(TAG_CORE, CORE_AKS, "start failed (init=%u attach=%u)\n", initialized ? 1u : 0u,
                  attached ? 1u : 0u);
        return;
    }

    native_keyevents_service = (UINTPTR)service;
    native_keyevents_status = kIOReturnSuccess;
    native_keyevents_stage = 3;

    UINT8 id[32];
    UINTN idLen = native_aks_device_id(id, sizeof(id));
    // Module milestone: the one INFO line that says the service is up. Everything else in
    // this file is a failure path or per-call detail.
    LOG_INFO(TAG_CORE, CORE_AKS, "published AppleKeyStore service=%p aks=%u sls=%u devid=%zu\n",
             service, aksEnabled ? 1u : 0u, native_aks_lock_state(), idLen);
}

// SPDX-License-Identifier: BSD-2-Clause-Patent
// Board glue for UniXNU's AppleKeyStoreState component on dagu (SM8250-AC / iPadOS 17.7.11-21H461).
// Registers the owned AppleKeyStore IOKit service so MobileKeyBag's MKBEventsRegister() succeeds
// (unblocking liveactivitiesd -> chronod -> SpringBoard) and, when aks=1 is set, answers libaks
// state queries + software key wrapping keyed from /chosen/unique-chip-id.
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOService.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSSymbol.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>

extern kmod_info_t g_kernel_kmod_info;
extern "C" void native_keyevents_static_init(void) __asm__("__GLOBAL__sub_I_NativeKeyStoreEvents.cpp");
extern "C" IOService *native_keyevents_allocate(void);

extern "C" {
volatile uint32_t native_keyevents_stage = 0;
volatile uint32_t native_keyevents_refused_opens = 0;
volatile int native_keyevents_status = -1;
volatile uint64_t native_keyevents_service = 0;
volatile uint32_t native_aks_opens = 0;
volatile uint32_t native_aks_calls = 0;

void native_keyevents_open_refused(void) {
    native_keyevents_refused_opens = native_keyevents_refused_opens + 1;
}

bool native_aks_state_enabled(void) {
    static int cached = -1;
    if (cached < 0) {
        unsigned value = 0;
        cached = PE_parse_boot_argn("aks", &value, sizeof(value)) && value == 1;
    }
    return cached == 1;
}

// aks-sls=<n> overrides the reported lock state (default 0 = unlocked; 3 = "no passcode").
uint32_t native_aks_lock_state(void) {
    static int cached = -1;
    if (cached < 0) {
        unsigned value = 0;
        if (!PE_parse_boot_argn("aks-sls", &value, sizeof(value)) || value > 7) {
            value = 0;
        }
        cached = (int)value;
    }
    return (uint32_t)cached;
}

// The identity that keys software wrapping. Zero when the platform has none, which fails wrapping.
size_t native_aks_device_id(uint8_t *out, size_t capacity) {
    IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
    OSData *id = chosen ? OSDynamicCast(OSData, chosen->getProperty("unique-chip-id")) : nullptr;
    size_t n = 0;
    if (id && id->getLength() >= 8 && id->getLength() <= capacity) {
        const uint8_t *bytes = static_cast<const uint8_t *>(id->getBytesNoCopy());
        bool nonzero = false;
        for (unsigned i = 0; i < id->getLength(); ++i) {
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

static bool native_aks_debug_enabled(void) {
    static int cached = -1;
    if (cached < 0) {
        unsigned value = 0;
        cached = PE_parse_boot_argn("aks-debug", &value, sizeof(value)) && value == 1;
    }
    return cached == 1;
}

void native_aks_opened(void) {
    uint32_t count = native_aks_opens + 1;
    native_aks_opens = count;
    if (native_aks_debug_enabled() && (count <= 8 || (count % 32) == 0)) {
        kprintf("DAGU-AKS: open #%u (calls=%u)\n", count, native_aks_calls);
    }
}

void native_aks_call(uint32_t selector, int32_t result) {
    uint32_t count = native_aks_calls + 1;
    native_aks_calls = count;
    if (result != 0) {
        static uint32_t errLogs = 0;
        if (++errLogs <= 16) {
            kprintf("DAGU-AKS: call #%u sel=%u rc=0x%x\n", count, selector, (uint32_t)result);
        }
    } else if (native_aks_debug_enabled() && count <= 16) {
        kprintf("DAGU-AKS: call #%u sel=%u rc=0\n", count, selector);
    }
}
} // extern "C"

extern "C" void native_keystore_probe(void) {
    unsigned enabled = 0;
    if (!PE_parse_boot_argn("offline-key-events", &enabled, sizeof(enabled)) || enabled != 1 ||
        native_keyevents_stage) {
        return;
    }
    native_keyevents_stage = 1;
    native_keyevents_status = kIOReturnNotPermitted;

    IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
    if (!chosen) {
        native_keyevents_status = kIOReturnNoDevice;
        kprintf("DAGU-AKS: /chosen missing\n");
        return;
    }
    OSData *data = OSDynamicCast(OSData, chosen->getProperty("ephemeral-storage"));
    uint32_t ephemeral = 0;
    if (data && data->getLength() == sizeof(ephemeral)) {
        memcpy(&ephemeral, data->getBytesNoCopy(), sizeof(ephemeral));
    }
    OSSafeReleaseNULL(chosen);

    // A persistent Data store (no ephemeral-storage) still has no SEP: aks=1 keeps the owned service.
    const bool aksEnabled = native_aks_state_enabled();
    if (ephemeral != 1 && !aksEnabled) {
        kprintf("DAGU-AKS: skipped (ephemeral=%u aks=%u)\n", ephemeral, aksEnabled ? 1u : 0u);
        return;
    }

    const OSSymbol *name = OSSymbol::withCString("AppleKeyStore");
    bool absent = name && !OSMetaClass::getMetaClassWithName(name);
    OSSafeReleaseNULL(name);
    if (!absent) {
        kprintf("DAGU-AKS: AppleKeyStore already registered\n");
        return;
    }

    IOService *provider = IOService::getResourceService();
    if (!provider) {
        kprintf("DAGU-AKS: resource service missing\n");
        return;
    }

    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) {
        kprintf("DAGU-AKS: preModLoad failed\n");
        return;
    }
    native_keyevents_static_init();
    native_keyevents_status = OSMetaClass::postModLoad(handle);
    if (native_keyevents_status) {
        kprintf("DAGU-AKS: postModLoad failed rc=0x%x\n", (uint32_t)native_keyevents_status);
        return;
    }
    native_keyevents_stage = 2;

    IOService *service = native_keyevents_allocate();
    bool initialized = service && service->init();
    bool attached = initialized && service->attach(provider);
    bool started = attached && service->start(provider);
    if (!started) {
        if (attached) {
            service->detach(provider);
        }
        OSSafeReleaseNULL(service);
        native_keyevents_status = kIOReturnError;
        kprintf("DAGU-AKS: start failed (init=%u attach=%u)\n", initialized ? 1u : 0u, attached ? 1u : 0u);
        return;
    }

    native_keyevents_service = (uintptr_t)service;
    native_keyevents_status = kIOReturnSuccess;
    native_keyevents_stage = 3;

    uint8_t id[32];
    size_t idLen = native_aks_device_id(id, sizeof(id));
    kprintf("DAGU-AKS: published AppleKeyStore service=%p aks=%u sls=%u devid=%zu\n",
            service, aksEnabled ? 1u : 0u, native_aks_lock_state(), idLen);
}

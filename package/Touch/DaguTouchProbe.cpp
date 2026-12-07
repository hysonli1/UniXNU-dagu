// SPDX-License-Identifier: BSD-2-Clause-Patent
// Boot-arg gate for the dagu touch screen (Xiaomi Pad 6, SM8250-AC, iPadOS 17.7.11-21H461).
//
// `dagu-touch=1` selects the whole stack, in this order:
//   1. com.apple.iokit.IOHIDFamily and com.apple.iokit.IOHIDEventDriver are loaded (the event driver is what
//      turns the digitizer's reports into IOKit events; the family alone leaves the device unmatched);
//   2. DaguHidInput's metaclasses are registered between preModLoad and postModLoad, exactly like the display and
//      backlight classes, so no module initializer registers them before IOHIDFamily exists;
//   3. the runtime thread (DaguTouchRuntime.cpp) takes the SPI engine and polls the controller;
//   4. the first IOHIDResource is found (IOHIDDevice's provider family) and the touch-only digitizer is created
//      as its child and started;
//   5. a 2 ms guard thread publishes the digitizer usage pair on the matched event driver and interface until
//      it is there (at most 180 s, then the thread exits).
//
// The controller is brought up before the HID side waits for anything: the 5 s IOHIDResource wait must not
// delay the first frame the chip has buffered (touch before SpringBoard draws is already lost otherwise).
//
// The guard exists because backboardd caches that pair the first time it sees the service, about 110 ms after
// the event driver registers it; the device publishes the pair itself (DaguHidInput::start), but a registration
// that lands late (family load order, event-driver attach) would leave the cached pair unset for the boot, and
// backboardd would drop every touch ("ignoring digitizer event ... from unsupported service").
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSKext.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSIterator.h>
#include <libkern/c++/OSSymbol.h>
#include <mach/kmod.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include "types.h"
#include "DebugUtil/DebugUtil.h"
#include "DaguHidInput.h"

extern kmod_info_t g_kernel_kmod_info;
/* The deferred own initializer of DaguHidInput.cpp (the late staging globalizes it). */
extern "C" VOID dagu_hid_static_init(void) __asm__("__GLOBAL__sub_I_DaguHidInput.cpp");
extern "C" kern_return_t OSKextLoadKextWithIdentifier(const CHAR8 *identifier);

namespace {

/* backboardd's digitizer filter reads these two numbers off the event service it opened. */
constexpr UINT64 kDigitizerUsagePage = 0x0d;
constexpr UINT64 kTouchScreenUsage = 4;
/* The pair is checked every 2 ms until 10 s after IOHIDEventDriver registers (at most 180 s).
 * Keeping the guard alive past registration closes the SMP race where usageGuard writes (0x0d, 4)
 * while IOHIDEventService::start() is still running on another core and subsequently overwrites
 * PrimaryUsagePage/PrimaryUsage back to (0x01, 0x06) right before calling registerService(). */
constexpr UINT32 kGuardMs = 2;
constexpr UINT32 kGuardHoldAfterRegMs = 10000;
constexpr UINT32 kGuardLimitMs = 180000;

/* "[0] stage (1 loading, 2 classes registered, 3 digitizer started, 4 running, <0 failed),
 *  [1] hide the digitizer, [2] guard checks, [3] usage pairs published, [4] HID load status,
 *  [5] IOHIDEventDriver load status." */
volatile INT32 gTouchStats[8] = {0};

IORegistryEntry *findEventDriver(IORegistryEntry *parent, UINT32 depth)
{
    if (depth == 0 || parent == nullptr) return nullptr;
    OSIterator *children = parent->getChildIterator(gIOServicePlane);
    if (children == nullptr) return nullptr;
    IORegistryEntry *found = nullptr;
    while (OSObject *child = children->getNextObject()) {
        IORegistryEntry *entry = OSDynamicCast(IORegistryEntry, child);
        if (entry == nullptr) continue;
        if (entry->metaCast("IOHIDEventDriver") != nullptr) {
            found = entry;
            break;
        }
        if ((found = findEventDriver(entry, depth - 1)) != nullptr) break;
    }
    children->release();
    return found;
}

BOOL hasDigitizerPropertiesOn(IORegistryEntry *entry)
{
    if (entry == nullptr) return true;
    OSObject *pageValue = entry->copyProperty("PrimaryUsagePage");
    OSObject *usageValue = entry->copyProperty("PrimaryUsage");
    OSObject *builtInValue = entry->copyProperty("Built-In");
    OSObject *dispIntValue = entry->copyProperty("DisplayIntegrated");
    OSNumber *page = OSDynamicCast(OSNumber, pageValue);
    OSNumber *usage = OSDynamicCast(OSNumber, usageValue);
    OSBoolean *builtIn = OSDynamicCast(OSBoolean, builtInValue);
    OSBoolean *dispInt = OSDynamicCast(OSBoolean, dispIntValue);
    const BOOL ok = page != nullptr && usage != nullptr &&
                    page->unsigned32BitValue() == kDigitizerUsagePage &&
                    usage->unsigned32BitValue() == kTouchScreenUsage &&
                    builtIn != nullptr && builtIn->isTrue() &&
                    dispInt != nullptr && dispInt->isTrue();
    OSSafeReleaseNULL(dispIntValue);
    OSSafeReleaseNULL(builtInValue);
    OSSafeReleaseNULL(usageValue);
    OSSafeReleaseNULL(pageValue);
    return ok;
}

BOOL hasDigitizerProperties(IORegistryEntry *driver)
{
    if (!hasDigitizerPropertiesOn(driver)) return false;
    return hasDigitizerPropertiesOn(driver->getParentEntry(gIOServicePlane));
}

VOID logDriverProperties(IORegistryEntry *driver, UINT32 elapsed)
{
    UINT32 pageNum = 0, usageNum = 0, builtInFlag = 0, dispIntFlag = 0;
    if (driver != nullptr) {
        OSObject *pv = driver->copyProperty("PrimaryUsagePage");
        OSObject *uv = driver->copyProperty("PrimaryUsage");
        OSObject *bv = driver->copyProperty("Built-In");
        OSObject *dv = driver->copyProperty("DisplayIntegrated");
        if (OSNumber *n = OSDynamicCast(OSNumber, pv)) pageNum = n->unsigned32BitValue();
        if (OSNumber *n = OSDynamicCast(OSNumber, uv)) usageNum = n->unsigned32BitValue();
        if (OSBoolean *b = OSDynamicCast(OSBoolean, bv)) builtInFlag = b->isTrue() ? 1u : 0u;
        if (OSBoolean *b = OSDynamicCast(OSBoolean, dv)) dispIntFlag = b->isTrue() ? 1u : 0u;
        OSSafeReleaseNULL(dv);
        OSSafeReleaseNULL(bv);
        OSSafeReleaseNULL(uv);
        OSSafeReleaseNULL(pv);
    }
    LOG_INFO(TAG_TOUCH, TOUCH_PROBE,
             "usage guard done at +%u ms: page=0x%x usage=%u builtIn=%u dispInt=%u publishes=%d\n",
             elapsed, pageNum, usageNum, builtInFlag, dispIntFlag, (INT32)gTouchStats[3]);
}

VOID publishDigitizerUsage(IORegistryEntry *driver)
{
    driver->setProperty("Built-In", kOSBooleanTrue);
    driver->setProperty("DisplayIntegrated", kOSBooleanTrue);
    driver->setProperty("PrimaryUsagePage", kDigitizerUsagePage, 32);
    driver->setProperty("PrimaryUsage", kTouchScreenUsage, 32);
    if (IORegistryEntry *interface = driver->getParentEntry(gIOServicePlane)) {
        interface->setProperty("Built-In", kOSBooleanTrue);
        interface->setProperty("DisplayIntegrated", kOSBooleanTrue);
        interface->setProperty("PrimaryUsagePage", kDigitizerUsagePage, 32);
        interface->setProperty("PrimaryUsage", kTouchScreenUsage, 32);
    }
}

/* Publishes Built-In/DisplayIntegrated + digitizer usage pair on the matched event driver and its
 * IOHIDInterface (backboardd's digitizer filter requires {DeviceUsagePage, DeviceUsage, Built-In}). */
VOID usageGuard(VOID *context, wait_result_t)
{
    IOService *device = static_cast<IOService *>(context);
    UINT32 stopAt = kGuardLimitMs;
    UINT32 elapsed = 0;
    IORegistryEntry *lastDriver = nullptr;
    for (; elapsed < stopAt; elapsed += kGuardMs) {
        gTouchStats[2] = gTouchStats[2] + 1;
        if (IORegistryEntry *driver = findEventDriver(device, 4)) {
            lastDriver = driver;
            if (!hasDigitizerProperties(driver)) {
                publishDigitizerUsage(driver);
                gTouchStats[3] = gTouchStats[3] + 1;
                LOG_DEBUG(TAG_TOUCH, TOUCH_PROBE,
                          "digitizer props (Built-In + 0x0d/4) published on %s at +%u ms (publish #%d)\n",
                          driver->getMetaClass() ? driver->getMetaClass()->getClassName() : "?",
                          elapsed, (INT32)gTouchStats[3]);
            }
            IOService *service = OSDynamicCast(IOService, driver);
            if (stopAt == kGuardLimitMs && service != nullptr &&
                (service->getState() & kIOServiceRegisteredState) != 0) {
                const UINT32 holdUntil = elapsed + kGuardHoldAfterRegMs;
                if (holdUntil < stopAt) stopAt = holdUntil;
            }
        }
        IOSleep(kGuardMs);
    }
    if (lastDriver != nullptr) {
        logDriverProperties(lastDriver, elapsed);
    } else {
        LOG_WARN(TAG_TOUCH, TOUCH_PROBE, "usage guard left after %u ms (no event driver)\n", elapsed);
    }
}

BOOL loadFamilies()
{
    /* The family first: IOHIDEventDriver depends on it, and a kext that cannot resolve its imports is not
     * unloaded again. */
    const kern_return_t familyStatus = OSKextLoadKextWithIdentifier("com.apple.iokit.IOHIDFamily");
    gTouchStats[4] = (INT32)familyStatus;
    if (familyStatus != KERN_SUCCESS) {
        LOG_ERROR(TAG_TOUCH, TOUCH_PROBE, "IOHIDFamily load failed rc=%d\n", (INT32)familyStatus);
        return false;
    }
    const kern_return_t driverStatus = OSKext::loadKextWithIdentifier(
        "com.apple.iokit.IOHIDEventDriver", /* startDependencies */ true, /* loadDependencies */ false,
        kOSKextExcludeNone, kOSKextExcludeNone, /* newKexts */ nullptr);
    gTouchStats[5] = (INT32)driverStatus;
    if (driverStatus != KERN_SUCCESS) {
        LOG_ERROR(TAG_TOUCH, TOUCH_PROBE, "IOHIDEventDriver load failed rc=%d\n", (INT32)driverStatus);
        return false;
    }
    return true;
}

}  // namespace

extern "C" VOID dagu_touch_probe(void)
{
    /* Touch owns the whole TAG_TOUCH mask: every sub-module starts at I/W/E, then the boot args
     * override per level (dagu-log-touch-{v,d,i,w,e}). */
    DebugUtil::SetMasks(TAG_TOUCH, MASK_I | MASK_W | MASK_E, MASK_SUB_ALL);
    DebugUtil::ApplyBootArgs(TAG_TOUCH, MASK_ALL);
    UINT32 enabled = 0;
    if (!PE_parse_boot_argn("dagu-touch", &enabled, sizeof enabled) || enabled != 1) return;
    if (gTouchStats[0] != 0) return;
    gTouchStats[0] = 1;

    UINT32 hide = 0;
    gTouchStats[1] = PE_parse_boot_argn("dagu-touch-hide", &hide, sizeof hide) ? (INT32)hide : 0;

    if (!loadFamilies()) {
        gTouchStats[0] = -5;
        return;
    }

    VOID *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (handle == nullptr) {
        gTouchStats[0] = -6;
        LOG_ERROR(TAG_TOUCH, TOUCH_PROBE, "preModLoad failed\n");
        return;
    }
    dagu_hid_static_init();
    const OSReturn status = OSMetaClass::postModLoad(handle);
    if (status != kOSReturnSuccess) {
        gTouchStats[0] = -7;
        LOG_ERROR(TAG_TOUCH, TOUCH_PROBE, "postModLoad failed rc=%d\n", (INT32)status);
        return;
    }
    gTouchStats[0] = 2;

    /* The runtime takes the controller even when the digitizer is hidden (dagu-touch-hide=1): its bring-up
     * lines are how the SPI path is bench-tested without feeding backboardd. */
    if (!dagu_touch_runtime_start()) {
        gTouchStats[0] = -9;
        LOG_ERROR(TAG_TOUCH, TOUCH_PROBE, "runtime not started\n");
        return;
    }

    /* The provider of every IOHIDDevice on this platform: the resource service IOHIDFamily publishes. Waiting for
     * it also gives the family's user-land bridge time to come up before the device is attached. */
    IOService *resource = nullptr;
    if (gTouchStats[1] == 0) {
        OSDictionary *matching = IOService::serviceMatching("IOHIDResource");
        resource = matching ? IOService::waitForMatchingService(matching, 5000000000ULL) : nullptr;
        OSSafeReleaseNULL(matching);
        if (resource == nullptr) {
            LOG_ERROR(TAG_TOUCH, TOUCH_PROBE, "no IOHIDResource service; digitizer not created\n");
        } else if (!dagu_hid_input_start(resource)) {
            LOG_ERROR(TAG_TOUCH, TOUCH_PROBE, "digitizer not started\n");
        }
    }
    /* 4 only when the digitizer is up; the runtime's own failure stays recorded as -9. */
    if ((gTouchStats[1] != 0 || resource != nullptr) && dagu_hid_device() != nullptr) {
        gTouchStats[0] = 4;
    } else if (gTouchStats[0] > 0) {
        gTouchStats[0] = -8;
    }

    if (IOService *hidDevice = dagu_hid_device()) {
        /* Anchor the guard on DaguHidInput itself (lives for the whole boot) rather than the
         * temporary IOHIDResource reference released below. */
        thread_t guard = THREAD_NULL;
        if (kernel_thread_start(usageGuard, hidDevice, &guard) == KERN_SUCCESS) thread_deallocate(guard);
    }
    OSSafeReleaseNULL(resource);

    LOG_INFO(TAG_TOUCH, TOUCH_CORE, "touch stack up: stage=%d guard=%s families=%d/%d\n", (INT32)gTouchStats[0],
             gTouchStats[1] ? "off" : "on", (INT32)gTouchStats[4], (INT32)gTouchStats[5]);
}

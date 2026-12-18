/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* The dagu HID boot choreography, in one header: the two kext loads every owned HID device needs,
 * the metaclass staging window, the service-plane walk to the matched event driver, and the
 * usage-pair stamp that identifies an owned device to backboardd / locationd / CoreBrightness.
 *
 * Three translation units choreographed the same helpers by hand -- Touch/DaguTouchProbe.cpp (the
 * digitizer), Touch/DaguHidInput.cpp (its own event-driver lookup) and
 * Sensors/sink/DaguSensorHidSink.cpp (six sensor devices) -- and their stamps differ in ways that
 * matter (the digitizer writes DisplayIntegrated, the sensor devices must not; only the ALS host
 * writes the flat DeviceUsagePage/DeviceUsage spelling). This file is the single copy of that
 * choreography; the two probes keep only their own logging, bookkeeping and boot-arg gates.
 *
 * Why `static inline` and not a plain archive object (Sensors/build.mk is the reason):
 *
 *     FORBID_IMPORTS_PLAIN := OSMetaClass::preModLoad OSMetaClass::postModLoad
 *
 * The metaclass table belongs to one kmod, so the staging window may only be entered from that
 * module's staged `*.late.o` object, never from a plain `.o`. A helper compiled into a shared
 * archive could not satisfy that rule for every module -- whichever object carried the calls
 * would fail the plain-object import gate. As `static inline` declarations the import is emitted
 * in exactly the calling TU, so DaguSensorHidSink.late.o (STAGE_SRCS, gated but exempt) and
 * DaguTouchProbe.o (SRCS, and Touch/build.mk sets no FORBID_IMPORTS_PLAIN) behave exactly as they
 * did with their private copies. Nothing here defines storage, a class or an initializer, so a
 * caller's archive surface does not change either.
 *
 * Caller contract, in the order the probes use it:
 *   1. dagu_hid_load_families(): load IOHIDFamily, then IOHIDEventDriver (startDependencies but
 *      not loadDependencies -- the family is the dependency and is already up);
 *   2. dagu_hid_stage_classes(): the preModLoad -> static init -> postModLoad window;
 *   3. dagu_hid_find_event_driver(): the first IOHIDEventDriver under a device on the service
 *      plane, retried by the caller until it attaches;
 *   4. dagu_hid_driver_has_stamp() / dagu_hid_publish_stamp(): the identity properties an owned
 *      device has to carry before its reports mean anything to the system.
 *
 * Every function here is callable from a boot/probe thread; none allocates a thread, takes a lock
 * of its own or sleeps. */
#ifndef DAGU_HID_STAGE_H
#define DAGU_HID_STAGE_H

#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSIterator.h>
#include <libkern/c++/OSKext.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/OSReturn.h>

#include "types.h"

/* The family load is a plain C entry point, the event driver load goes through OSKext so it can
 * start its dependencies. Declared here because OSKext.h (the C++ class) does not pull in
 * OSKextLib.h; both probes declared it by hand before this header existed. */
extern "C" kern_return_t OSKextLoadKextWithIdentifier(const CHAR8 *identifier);

/* ---- 1. the two kexts ------------------------------------------------------ */

/* Loads com.apple.iokit.IOHIDFamily and then com.apple.iokit.IOHIDEventDriver, in that order: the
 * event driver depends on the family, and a kext that cannot resolve its imports is not unloaded
 * again. With startDependencies = true the driver's dependencies are started, while
 * loadDependencies = false keeps the family (already loaded above) from being loaded twice.
 *
 * Both calls are no-ops returning KERN_SUCCESS when another probe already loaded the kexts -- the
 * usual case, since `dagu-touch=1` and `dagu-sensors=15` are both in kernel_args.
 *
 * The out parameters are always written: `driverRcOut` is KERN_SUCCESS when the driver was never
 * attempted because the family load failed (callers gate on the return value, and the probes'
 * zero-initialised stats arrays expect exactly that value for the stage that never ran). Either
 * pointer may be null when the caller does not need the rc -- it still logs it itself, because
 * every probe has its own TAG/SUB. */
static inline BOOL dagu_hid_load_families(kern_return_t *familyRcOut, kern_return_t *driverRcOut)
{
    const kern_return_t familyStatus = OSKextLoadKextWithIdentifier("com.apple.iokit.IOHIDFamily");
    kern_return_t driverStatus = KERN_SUCCESS;
    if (familyStatus == KERN_SUCCESS) {
        driverStatus = OSKext::loadKextWithIdentifier(
            "com.apple.iokit.IOHIDEventDriver", /* startDependencies */ true,
            /* loadDependencies */ false, kOSKextExcludeNone, kOSKextExcludeNone, /* newKexts */ nullptr);
    }
    if (familyRcOut != nullptr) *familyRcOut = familyStatus;
    if (driverRcOut != nullptr) *driverRcOut = driverStatus;
    return familyStatus == KERN_SUCCESS && driverStatus == KERN_SUCCESS;
}

/* ---- 2. the metaclass staging window --------------------------------------- */

/* Registers this kmod's undeferred metaclasses between OSMetaClass::preModLoad() and
 * postModLoad(): IOHIDDevice (and the event service it hangs off) live in
 * com.apple.iokit.IOHIDFamily, an external kext, so the class cannot register during XNU's early
 * single-threaded boot. `staticInit` is the caller's own deferred module initializer (the
 * `__GLOBAL__sub_I_<file>.cpp` symbol module.mk globalizes for a STAGE_SRCS object).
 *
 * The two failure stages need different log lines, so `postRcOut` doubles as the sentinel: the
 * caller stores kOSReturnSuccess in it before the call, and a false return with `postRcOut` still
 * kOSReturnSuccess means preModLoad itself failed (postModLoad is only ever reported when it ran).
 * Passing a null `postRcOut` loses that distinction but is otherwise safe. */
static inline BOOL dagu_hid_stage_classes(const CHAR8 *modName, VOID (*staticInit)(VOID),
                                          OSReturn *postRcOut)
{
    if (modName == nullptr || staticInit == nullptr) return false;
    VOID *handle = OSMetaClass::preModLoad(modName);
    if (handle == nullptr) return false;
    staticInit();
    const OSReturn status = OSMetaClass::postModLoad(handle);
    if (postRcOut != nullptr) *postRcOut = status;
    return status == kOSReturnSuccess;
}

/* ---- 3. the event driver under a device ------------------------------------ */

/* The event driver below this device, if one has attached: the first IOHIDEventDriver found down
 * the service plane (device -> interface -> driver, which is four levels on this board). The walk
 * starts at the caller's owned device so every device finds its own driver -- a single shared
 * latch would let the first device claim another one's driver. */
static inline IORegistryEntry *dagu_hid_find_event_driver(IORegistryEntry *node, UINT32 depth)
{
    if (depth == 0u || node == nullptr) return nullptr;
    OSIterator *children = node->getChildIterator(gIOServicePlane);
    if (children == nullptr) return nullptr;
    IORegistryEntry *found = nullptr;
    while (OSObject *child = children->getNextObject()) {
        IORegistryEntry *entry = OSDynamicCast(IORegistryEntry, child);
        if (entry == nullptr) continue;
        if (entry->metaCast("IOHIDEventDriver") != nullptr) {
            found = entry;
            break;
        }
        if ((found = dagu_hid_find_event_driver(entry, depth - 1u)) != nullptr) break;
    }
    children->release();
    return found;
}

/* ---- 4. the usage-pair stamp ---------------------------------------------- */

/* One DeviceUsagePairs entry IOHIDEventDriver publishes and backboardd/locationd read:
 * { DeviceUsagePage = page, DeviceUsage = usage }. */
struct DaguHidUsagePair {
    UINT32 page;
    UINT32 usage;
};

/* One owned device kind's identity, exactly as the two probes wrote it before this header:
 *
 *   primaryPage/primaryUsage  PrimaryUsagePage / PrimaryUsage -- what backboardd's digitizer
 *                             filter and locationd's sensor matcher read;
 *   pairs/pairCount           DeviceUsagePairs entries to demand and publish; 0 means "leave the
 *                             driver's own DeviceUsagePairs alone" (the descriptor already
 *                             declared them);
 *   builtIn                   write/require Built-In = true;
 *   displayIntegrated         write/require DisplayIntegrated = true (the digitizer only: a touch
 *                             screen is part of the display, a sensor is not);
 *   flatPair                  also publish the flat DeviceUsagePage / DeviceUsage spelling, which
 *                             the ambient-light consumers resolve through
 *                             IOHIDServiceClientConformsTo. Off everywhere else so the proven
 *                             property sets of the other five sensor kinds do not change.
 *
 * The properties a spec does not select are never written and never required. */
struct DaguHidStampSpec {
    UINT32 primaryPage;
    UINT32 primaryUsage;
    const DaguHidUsagePair *pairs;
    UINT32 pairCount;
    BOOL builtIn;
    BOOL displayIntegrated;
    BOOL flatPair;
};

/* The DeviceUsagePairs entries in the spec: every one of them must be present, in any order
 * (IOHIDDevice::start() builds the array from the descriptor, the stamp only has to see it). */
static inline BOOL dagu_hid_entry_has_usage_pairs(IORegistryEntry *entry, const DaguHidStampSpec *spec)
{
    if (spec->pairCount == 0u) return TRUE;
    if (spec->pairs == nullptr) return FALSE;
    OSObject *value = entry->copyProperty("DeviceUsagePairs");
    OSArray *pairs = OSDynamicCast(OSArray, value);
    UINT32 found = 0;
    if (pairs != nullptr) {
        const UINT32 count = pairs->getCount();
        for (UINT32 want = 0; want < spec->pairCount; want++) {
            for (UINT32 index = 0; index < count; index++) {
                OSDictionary *pair = OSDynamicCast(OSDictionary, pairs->getObject(index));
                if (pair == nullptr) continue;
                OSNumber *pairPage = OSDynamicCast(OSNumber, pair->getObject("DeviceUsagePage"));
                OSNumber *pairUsage = OSDynamicCast(OSNumber, pair->getObject("DeviceUsage"));
                if (pairPage != nullptr && pairUsage != nullptr &&
                    pairPage->unsigned32BitValue() == spec->pairs[want].page &&
                    pairUsage->unsigned32BitValue() == spec->pairs[want].usage) {
                    found = found + 1u;
                    break;
                }
            }
        }
    }
    OSSafeReleaseNULL(value);
    return found == spec->pairCount;
}

/* True when `entry` already carries everything the spec asks for. A missing entry counts as
 * stamped: both probes treat "the parent interface has not been created yet" as "there is nothing
 * to fix here", not as a reason to rewrite properties that are already right. */
static inline BOOL dagu_hid_entry_has_stamp(IORegistryEntry *entry, const DaguHidStampSpec *spec)
{
    if (entry == nullptr || spec == nullptr) return TRUE;
    OSObject *pageValue = entry->copyProperty("PrimaryUsagePage");
    OSObject *usageValue = entry->copyProperty("PrimaryUsage");
    OSObject *builtInValue = entry->copyProperty("Built-In");
    OSObject *dispIntValue = entry->copyProperty("DisplayIntegrated");
    OSNumber *page = OSDynamicCast(OSNumber, pageValue);
    OSNumber *usage = OSDynamicCast(OSNumber, usageValue);
    OSBoolean *builtIn = OSDynamicCast(OSBoolean, builtInValue);
    OSBoolean *dispInt = OSDynamicCast(OSBoolean, dispIntValue);
    BOOL ok = page != nullptr && usage != nullptr &&
              page->unsigned32BitValue() == spec->primaryPage &&
              usage->unsigned32BitValue() == spec->primaryUsage;
    if (ok && spec->builtIn) ok = builtIn != nullptr && builtIn->isTrue();
    if (ok && spec->displayIntegrated) ok = dispInt != nullptr && dispInt->isTrue();
    if (ok && spec->pairCount != 0u) ok = dagu_hid_entry_has_usage_pairs(entry, spec);
    OSSafeReleaseNULL(dispIntValue);
    OSSafeReleaseNULL(builtInValue);
    OSSafeReleaseNULL(usageValue);
    OSSafeReleaseNULL(pageValue);
    return ok;
}

/* The matched IOHIDEventDriver and its IOHIDInterface both have to carry the stamp: the registry
 * entry backboardd resolves the service through is the interface, while the event driver is what
 * is still writable after its start(). A parent that does not exist yet counts as stamped (see
 * above), exactly like the original probes. */
static inline BOOL dagu_hid_driver_has_stamp(IORegistryEntry *driver, const DaguHidStampSpec *spec)
{
    if (driver == nullptr) return FALSE;
    if (!dagu_hid_entry_has_stamp(driver, spec)) return FALSE;
    return dagu_hid_entry_has_stamp(driver->getParentEntry(gIOServicePlane), spec);
}

/* Writes the spec onto one registry entry: only the properties the spec selects, in the shapes
 * (32-bit OSNumber, kOSBooleanTrue) the system reads. DeviceUsagePairs is replaced only when the
 * spec declares pairs; pairCount 0 leaves the driver's own array untouched. */
static inline VOID dagu_hid_publish_stamp_on(IORegistryEntry *entry, const DaguHidStampSpec *spec)
{
    if (entry == nullptr || spec == nullptr) return;
    if (spec->builtIn) entry->setProperty("Built-In", kOSBooleanTrue);
    if (spec->displayIntegrated) entry->setProperty("DisplayIntegrated", kOSBooleanTrue);
    entry->setProperty("PrimaryUsagePage", (UINT64)spec->primaryPage, 32);
    entry->setProperty("PrimaryUsage", (UINT64)spec->primaryUsage, 32);
    if (spec->flatPair) {
        entry->setProperty("DeviceUsagePage", (UINT64)spec->primaryPage, 32);
        entry->setProperty("DeviceUsage", (UINT64)spec->primaryUsage, 32);
    }
    if (spec->pairCount == 0u || spec->pairs == nullptr) return;

    OSArray *pairs = OSArray::withCapacity(spec->pairCount);
    if (pairs == nullptr) return;
    for (UINT32 index = 0; index < spec->pairCount; index++) {
        OSDictionary *pair = OSDictionary::withCapacity(2);
        OSNumber *pageNumber =
            pair != nullptr ? OSNumber::withNumber((UINT64)spec->pairs[index].page, 32) : nullptr;
        OSNumber *usageNumber =
            pair != nullptr ? OSNumber::withNumber((UINT64)spec->pairs[index].usage, 32) : nullptr;
        const bool ok = pair != nullptr && pageNumber != nullptr && usageNumber != nullptr &&
                        pair->setObject("DeviceUsagePage", pageNumber) &&
                        pair->setObject("DeviceUsage", usageNumber) && pairs->setObject(pair);
        OSSafeReleaseNULL(usageNumber);
        OSSafeReleaseNULL(pageNumber);
        OSSafeReleaseNULL(pair);
        if (!ok) {
            pairs->release();
            return;
        }
    }
    entry->setProperty("DeviceUsagePairs", pairs);
    pairs->release();
}

/* Publishes the spec on the matched event driver and its interface (see driver_has_stamp). */
static inline VOID dagu_hid_publish_stamp(IORegistryEntry *driver, const DaguHidStampSpec *spec)
{
    if (driver == nullptr || spec == nullptr) return;
    dagu_hid_publish_stamp_on(driver, spec);
    dagu_hid_publish_stamp_on(driver->getParentEntry(gIOServicePlane), spec);
}

#endif /* DAGU_HID_STAGE_H */

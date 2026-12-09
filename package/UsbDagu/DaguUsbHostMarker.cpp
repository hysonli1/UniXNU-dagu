/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* DaguUsbHostMarker.cpp -- the IOKit marker service lockdownd's detect_connected_usb_host() reads.
 *
 * The header states why this exists and which kernel code makes `IOProviderClass` a class-name
 * restriction; this file is the mechanism only. Three properties of the implementation matter:
 *
 *   1. The class is literally named IOUSBDeviceInterface, because the kernel matches *instances of
 *      that class name* (OMetaClass::applyToInstancesOfClassName + metaCast on the candidate), and
 *      lockdownd reads USBDeviceFunction/IsActive from the matched object, not from its provider.
 *   2. The class's parent is IOService (in __kernel__), so this TU keeps its __DATA,__mod_init_func
 *      entry and the metaclass registers during XNU's early single-threaded boot. That is the same
 *      staging package/Sensors/hub/DaguPowerSource.cpp uses; preModLoad() from a runtime thread is
 *      the v11 deadlock and is not used here.
 *   3. Publishing happens only after the vendor interface is configured (dagu_usb_host_marker_publish
 *      is called from the console when SET_CONFIGURATION lands), and withdrawal is a detach, never a
 *      class unregistration: the metaclass lives for the boot.
 */
#include "DaguUsbHostMarker.h"

#include "DebugUtil/DebugUtil.h"

#include <IOKit/IOService.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSIterator.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>

/* The class lockdownd matches by name. Declared at file scope (not in a namespace) so the metaclass
 * is registered under exactly "IOUSBDeviceInterface"; no other class in this kernel carries that
 * name, which is what makes the registration legal (a duplicate name panics on iOS in
 * libkern/c++/OSMetaClass.cpp's preModLoad duplicate check). */
class IOUSBDeviceInterface : public IOService
{
    OSDeclareDefaultStructors(IOUSBDeviceInterface)

public:
    bool init() override;
    void free() override;
};

OSDefineMetaClassAndStructors(IOUSBDeviceInterface, IOService)

bool IOUSBDeviceInterface::init()
{
    return IOService::init();
}

void IOUSBDeviceInterface::free()
{
    IOService::free();
}

/* v45: the scan gate. lockdownd matches this class name first and only proceeds to the
 * IOUSBDeviceInterface scan when something matched (lockdownd 0x100023594 builds the dictionary with
 * scan mode 1, 0x100026a40-0x100026a48 consume the result), so an instance of this class with no
 * properties at all is what unblocks the property check the v44 marker is waiting for. The name is
 * free in this kernel: no `18AppleUSBDeviceMux` symbol and no NUL-terminated "AppleUSBDeviceMux"
 * string in the built image, so the metaclass registration cannot hit iOS's duplicate-name panic. */
class AppleUSBDeviceMux : public IOService
{
    OSDeclareDefaultStructors(AppleUSBDeviceMux)

public:
    bool init() override;
    void free() override;
};

OSDefineMetaClassAndStructors(AppleUSBDeviceMux, IOService)

bool AppleUSBDeviceMux::init()
{
    return IOService::init();
}

void AppleUSBDeviceMux::free()
{
    IOService::free();
}

/* The two published instances (the interface marker and the scan gate). Not released for the boot
 * unless withdrawn. */
static IOUSBDeviceInterface *gMarker = nullptr;
static AppleUSBDeviceMux *gMuxMarker = nullptr;
static bool gMarkerRegistered = false;
static bool gMuxMarkerRegistered = false;

static void daguHostMarkerCopy(char *dst, UINTN cap, const char *src)
{
    UINTN i = 0u;

    if (dst == nullptr || cap == 0u) return;
    if (src != nullptr) {
        for (; i + 1u < cap && src[i] != '\0'; ++i) dst[i] = src[i];
    }
    dst[i] = '\0';
}

BOOL dagu_usb_host_marker_publish(VOID)
{
    if (gMarker != nullptr && gMarkerRegistered) return TRUE;

    if (gMarker == nullptr) {
        IOUSBDeviceInterface *nub = OSTypeAlloc(IOUSBDeviceInterface);

        if (nub == nullptr) {
            LOG_ERROR(TAG_USB, USB_CORE, "hostmarker: allocation failed\n");
            return FALSE;
        }
        if (!nub->init()) {
            LOG_ERROR(TAG_USB, USB_CORE, "hostmarker: init failed\n");
            nub->release();
            return FALSE;
        }
        /* Exactly the two properties detect_connected_usb_host() inspects. The value is an explicit
         * OSString (-> CFString for the user-space reader), not the const char* overload: that one
         * goes through OSSymbol (iokit/Kernel/IORegistryEntry.cpp:883-890) and, although OSSymbol
         * inherits OSString's serialization, a plain OSString is what the CF side is specified to
         * compare against "AppleUSBMux" with CFEqual. IsActive is the shared kOSBooleanTrue, which
         * serializes as CFBoolean true. Both are set before attach so the values are in the property
         * table the moment the registration publishes them. */
        OSString *function = OSString::withCString(DAGU_USB_HOST_MARKER_FUNCTION);

        if (function != nullptr) {
            nub->setProperty("USBDeviceFunction", function);
            function->release();
        }
        nub->setProperty("IsActive", kOSBooleanTrue);
        gMarker = nub;
    }
    if (gMuxMarker == nullptr) {
        /* The scan gate: no properties, only a class name lockdownd looks for first. */
        gMuxMarker = OSTypeAlloc(AppleUSBDeviceMux);
        if (gMuxMarker == nullptr) {
            LOG_ERROR(TAG_USB, USB_CORE, "hostmarker: gate allocation failed\n");
            return FALSE;
        }
        if (!gMuxMarker->init()) {
            LOG_ERROR(TAG_USB, USB_CORE, "hostmarker: gate init failed\n");
            OSSafeReleaseNULL(gMuxMarker);
            return FALSE;
        }
    }

    /* The registry root is the natural parent for a nub nobody drives: attaching to it puts the
     * service in the IOService plane where a matching dictionary can find it. */
    IOService *root = IOService::getServiceRoot();

    if (root != nullptr && gMarker->getProvider() == nullptr) {
        if (!gMarker->attach(root)) {
            LOG_ERROR(TAG_USB, USB_CORE, "hostmarker: attach to the service root failed\n");
        }
    }
    gMarker->registerService(kIOServiceSynchronous);
    gMarkerRegistered = true;

    if (root != nullptr && gMuxMarker->getProvider() == nullptr) {
        if (!gMuxMarker->attach(root)) {
            LOG_ERROR(TAG_USB, USB_CORE, "hostmarker: gate attach to the service root failed\n");
        }
    }
    gMuxMarker->registerService(kIOServiceSynchronous);
    gMuxMarkerRegistered = true;
    LOG_INFO(TAG_USB, USB_CORE,
             "hostmarker: published class=%s function=%s active=1 gate=%s (registry entries now "
             "queryable)\n",
             DAGU_USB_HOST_MARKER_CLASS, DAGU_USB_HOST_MARKER_FUNCTION,
             DAGU_USB_HOST_MARKER_MUX_CLASS);
    return TRUE;
}

VOID dagu_usb_host_marker_withdraw(VOID)
{
    if (gMarker == nullptr) return;

    /* The properties stay on the object, but a detached, terminated service is no longer found by a
     * matching dictionary, which is exactly what a bus reset needs. The class itself stays
     * registered for the rest of the boot: unregistering a metaclass is not supported. */
    gMarker->terminate(kIOServiceSynchronous);
    IOService *provider = gMarker->getProvider();
    if (provider != nullptr) gMarker->detach(provider);
    OSSafeReleaseNULL(gMarker);
    gMarkerRegistered = false;

    /* The gate goes with it: leaving it published would tell lockdownd a mux device exists while the
     * interface marker it should scan no longer does. */
    gMuxMarker->terminate(kIOServiceSynchronous);
    provider = gMuxMarker->getProvider();
    if (provider != nullptr) gMuxMarker->detach(provider);
    OSSafeReleaseNULL(gMuxMarker);
    gMuxMarkerRegistered = false;
    LOG_INFO(TAG_USB, USB_CORE, "hostmarker: withdrawn (interface marker + scan gate)\n");
}

BOOL dagu_usb_host_marker_resync(struct DaguUsbHostMarkMsg *out)
{
    if (out == nullptr) return FALSE;

    memset(out, 0, sizeof(*out));
    if (gMuxMarker == nullptr || !gMuxMarkerRegistered) {
        out->disconnectRc = (INT32)kIOReturnNotReady;
        out->connectRc = (INT32)kIOReturnNotReady;
        return FALSE;
    }
    out->instances = 1u;
    /* messageClients walks this service's attached clients and its registered interest notifiers
     * (iokit/Kernel/IOService.cpp:2082-2127 messageClient -> notify->handler(target, ref, type,
     * this, argument, argSize)), which is exactly how a general-interest notification reaches
     * lockdownd: it registered on the AppleUSBDeviceMux instance it found, so the type it sees is
     * the number passed here. Both messages go out back to back: they are two independent
     * notifications with no ordering requirement between them, and the driver must not sleep. */
    out->disconnectRc = (INT32)gMuxMarker->messageClients(
        DAGU_USB_HOST_MARKER_MSG_DISCONNECTED, nullptr, 0);
    out->connectRc = (INT32)gMuxMarker->messageClients(
        DAGU_USB_HOST_MARKER_MSG_CONNECTED, nullptr, 0);
    LOG_INFO(TAG_USB, USB_CORE,
             "hostmarker: resync sent disconnect=0x%x (rc=%d) connect=0x%x (rc=%d)\n",
             DAGU_USB_HOST_MARKER_MSG_DISCONNECTED, out->disconnectRc,
             DAGU_USB_HOST_MARKER_MSG_CONNECTED, out->connectRc);
    return TRUE;
}

BOOL dagu_usb_host_marker_read(struct DaguUsbHostMarkInfo *out)
{
    if (out == nullptr) return FALSE;

    memset(out, 0, sizeof(*out));
    out->published = (gMarker != nullptr && gMarkerRegistered) ? 1u : 0u;
    out->classCount = (gMarker != nullptr) ? 1u : 0u;
    /* v45: the gate lockdownd matches first, and the interface marker it then scans. */
    out->interfaceInstances = (gMarker != nullptr && gMarkerRegistered) ? 1u : 0u;
    out->muxMarkerInstances = (gMuxMarker != nullptr && gMuxMarkerRegistered) ? 1u : 0u;

    /* The same dictionary user-space IOServiceMatching("IOUSBDeviceInterface") produces: it sets
     * IOProviderClass to the class name, which the kernel path turns into an instance-of-class
     * restriction (see the header). Built through the kernel's own helper so the two cannot drift. */
    OSDictionary *matching = IOService::serviceMatching(DAGU_USB_HOST_MARKER_CLASS);
    if (matching == nullptr) return FALSE;

    /* `auto` and no explicit OSPtr: this tree typedefs OSPtr<T> to a raw retained T*, and spelling
     * OSPtr outside a return type is a warnings-as-errors offence (-Wossharedptr-misuse). */
    auto iter = IOService::getMatchingServices(matching);
    if (iter != nullptr) {
        OSObject *object;

        while ((object = iter->getNextObject()) != nullptr) {
            IOService *service = OSDynamicCast(IOService, object);
            OSObject *property;
            UINT32 slot = out->matched;

            if (service == nullptr) continue;
            ++out->matched;
            if (slot >= DAGU_USB_HOST_MARKER_MAX) continue; /* count all, detail the first few */

            daguHostMarkerCopy(out->entries[slot].className, sizeof(out->entries[slot].className),
                               service->getMetaClass()->getClassName());
            property = service->getProperty("USBDeviceFunction");
            if (property != nullptr) {
                OSString *function = OSDynamicCast(OSString, property);

                if (function != nullptr) {
                    out->entries[slot].hasFunction = 1u;
                    daguHostMarkerCopy(out->entries[slot].function,
                                       sizeof(out->entries[slot].function),
                                       function->getCStringNoCopy());
                    if (strcmp(function->getCStringNoCopy(), DAGU_USB_HOST_MARKER_FUNCTION) == 0 ||
                        strcmp(function->getCStringNoCopy(), "PTP") == 0) {
                        ++out->muxCount;
                    }
                }
            }
            property = service->getProperty("IsActive");
            if (property != nullptr) {
                OSBoolean *active = OSDynamicCast(OSBoolean, property);

                if (active != nullptr && active->getValue()) {
                    out->entries[slot].active = 1u;
                    ++out->activeCount;
                }
            }
        }
    }
    OSSafeReleaseNULL(iter); /* getMatchingServices hands back a retained iterator */
    OSSafeReleaseNULL(matching);
    return TRUE;
}

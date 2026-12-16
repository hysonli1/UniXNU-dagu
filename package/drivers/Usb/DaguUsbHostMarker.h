/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* DaguUsbHostMarker.h -- publish an IOKit service that tells lockdownd "a USB host is connected".
 *
 * Why this exists (lockdownd, 21H461, disassembly):
 *   lockdownd's pairing path only reads one global byte, DAT_10019b2e8 bit 0. When it is clear the
 *   daemon logs "USB or proxy host no longer connected." and answers handle_pair with InvalidHostID;
 *   nothing else about the USB link matters to it. The only writer of that byte is
 *   detect_connected_usb_host():
 *       IOServiceMatching("IOUSBDeviceInterface") + IOServiceGetMatchingServices(...)
 *       for each matched service: USBDeviceFunction must be "AppleUSBMux" or "PTP",
 *                                 IsActive must be kOSBooleanTrue
 *   and then it sets the byte and calls usb_host_connected_block_invoke. On real hardware the
 *   device-mode USB stack publishes exactly such a service per USB function; this board has no
 *   native device-mode stack, so the console publishes the marker itself.
 *
 * Matching semantics (checked in this tree, not assumed): user-space IOServiceMatching(name) fills
 * in IOProviderClass = name, and the kernel path behind IOServiceGetMatchingServices
 * (iokit/Kernel/IOUserClient.cpp:internal_io_service_get_matching_services ->
 * IOService::getMatchingServices -> IOService::copyExistingServices) turns that key into a *class
 * name restriction*: IOService.cpp:6082-6086 does OSMetaClass::applyToInstancesOfClassName(name),
 * and IOService.cpp:7619-7626's match then accepts the candidate itself via metaCast(str). So the
 * object lockdownd reads the two properties from must be an instance *of a class named
 * IOUSBDeviceInterface*. That is why this file defines its own class with that name: the name is
 * free in this kernel (no OSMetaClass by that name is registered: no `18IOUSBDeviceInterface`
 * mangled symbol and no NUL-terminated "IOUSBDeviceInterface" string in the built kernel).
 *
 * Staging: the class's parent is IOService, which lives in __kernel__, so - exactly like
 * package/Sensors/hub/DaguPowerSource.cpp - the TU keeps its __DATA,__mod_init_func entry and the
 * metaclass registers during XNU's early single-threaded boot. The object is the console archive's
 * one "early class" member; every other object in that archive still has to carry none.
 */
#ifndef DAGU_USB_HOST_MARKER_H
#define DAGU_USB_HOST_MARKER_H

#include "types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The class name lockdownd matches on. Kept as a macro so the command that reports the matching
 * result and the class definition cannot drift apart. */
#define DAGU_USB_HOST_MARKER_CLASS "IOUSBDeviceInterface"
#define DAGU_USB_HOST_MARKER_FUNCTION "AppleUSBMux"
/* v45: lockdownd's detect_connected_usb_host() gates the whole IOUSBDeviceInterface scan on a
 * *separate* IOServiceMatching("AppleUSBDeviceMux") whose result is only counted (scan mode 1) --
 * with no instance of that class in the registry the gate byte is 0 and the interface scan is skipped
 * entirely (lockdownd 0x100023594/0x1000235e8 build the gate, 0x100026a40-0x100026a48 consume it).
 * So this second marker class exists purely to open that gate; it needs no properties. */
#define DAGU_USB_HOST_MARKER_MUX_CLASS "AppleUSBDeviceMux"

/* One matched registry service, flattened for the console: no IOKit types cross this boundary. */
#define DAGU_USB_HOST_MARKER_MAX 4u
struct DaguUsbHostMark {
    CHAR8 className[40];
    CHAR8 function[24]; /* USBDeviceFunction, empty when absent */
    UINT32 active;      /* IsActive read as a boolean */
    UINT32 hasFunction; /* 1 when USBDeviceFunction exists */
};

struct DaguUsbHostMarkInfo {
    UINT32 published;  /* our marker service exists and was registered */
    UINT32 matched;    /* services IOServiceMatching(IOUSBDeviceInterface) found */
    UINT32 activeCount;/* matched services whose IsActive is true */
    UINT32 muxCount;   /* matched services whose USBDeviceFunction is AppleUSBMux (or PTP) */
    UINT32 classCount; /* instances of our class, from the metaclass side */
    UINT32 interfaceInstances; /* live IOUSBDeviceInterface markers we published */
    UINT32 muxMarkerInstances; /* live AppleUSBDeviceMux markers we published (the scan gate) */
    struct DaguUsbHostMark entries[DAGU_USB_HOST_MARKER_MAX];
};

/* v46: the two general-interest messages Apple's device-mode mux sends around a host connect. We
 * deliver them on demand from `usb.muxhost resync`, which is what makes lockdownd's connection
 * generation (gConnGen) advance: its trust-request denial branch compares the generation recorded
 * from the last denied attempt against the current one, so a stale pair (denied generation == live
 * generation) refuses silently and never creates the trust dialog. Nudging the generation by one
 * host cycle is the fix; a new TCP connection cannot do it. */
#define DAGU_USB_HOST_MARKER_MSG_DISCONNECTED 0xe3ff8111u
#define DAGU_USB_HOST_MARKER_MSG_CONNECTED 0xe3ff8110u

struct DaguUsbHostMarkMsg {
    INT32 disconnectRc; /* IOReturn from messageClients(0xe3ff8111) */
    INT32 connectRc;    /* IOReturn from messageClients(0xe3ff8110) */
    UINT32 instances;   /* gate instances the messages were delivered on */
};

/* Publish (once) the marker service under the registry root, then register it so its properties are
 * queryable. Idempotent; safe to call from any thread that may run early in bring-up. Returns true
 * when the service is published (either now or from an earlier call). */
BOOL dagu_usb_host_marker_publish(VOID);

/* v46: deliver one disconnect + one connect general-interest message on the AppleUSBDeviceMux
 * instance. Only `usb.muxhost resync` calls this (never the normal path). Returns false when the
 * gate is not published; the per-message IOReturn values are reported either way. */
BOOL dagu_usb_host_marker_resync(struct DaguUsbHostMarkMsg *out);

/* Withdraw the marker (bus reset / teardown). The class stays registered; only the instance and its
 * registry entry go away, so a later publish starts from a clean slate. */
VOID dagu_usb_host_marker_withdraw(VOID);

/* Read-only snapshot for `usb.hostmarker`: our class's instance count, the matching result for
 * IOUSBDeviceInterface, and the two properties lockdownd checks on each match. Never publishes. */
BOOL dagu_usb_host_marker_read(struct DaguUsbHostMarkInfo *out);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* DAGU_USB_HOST_MARKER_H */

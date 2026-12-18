// SPDX-License-Identifier: BSD-2-Clause-Patent
// Sensors sink: the module's single staged IOKit object. One IOHIDDevice subclass publishes every
// HID sensor service dagu has -- the v12h synthetic motion persona (accelerometer, gyroscope,
// device orientation), the S1-A Compass and Temperature surfaces and the S1-B ambient-light host --
// each instance created only when its `dagu-sensors` bit is set.
//
// Why one file and one class: OSMetaClass staging is the scarce resource. Every staged source costs
// an OSKextLoadKextWithIdentifier + preModLoad/postModLoad pair on the probe thread, and the
// touch/display/GPU probes stage on the same boot. One class with a `kind` byte registers once and
// then publishes N devices (the DaguSensorHubProbe call site still runs before the poll thread
// exists), so the archive carries exactly one __GLOBAL__sub_I_* surface and one
// __DATA,__mod_init_func slot to strip.
//
// Motion (unchanged from v12h, deliberately): dagu's LSM6DSO sits behind SLPI, which is not up, so
// rotation is *synthesised*. The bench picks an orientation, DaguMotionCore.h turns it into a
// gravity vector, and this file publishes it at 25 Hz. Three facts shape that half and all three
// are inherited from the touch stack (package/drivers/Touch/DaguHidInput.cpp):
//
// 1. keyboard-first descriptor. The in-kernel IOHIDEventDriver personality on this board only
//    matches IOHIDInterface for (0x01,0x06/0x07), (0x0b,0x01), (0x0c,0x01) and (0xff0c,0x03); the
//    SafeBoot variant that owns the (0x20,0x73)/(0x20,0x8a) sensor personalities is not in dagu's
//    prelink root. So every device carries the Keyboard (Report 1) + Consumer (Report 2) head and
//    appends its sensor collection as Report 3 *after* it: the driver matches on the head, and
//    backboardd/locationd read the tail through the usage pair this file stamps onto the matched
//    event driver.
//
// 2. the timestamp travels inside the report. The orientation descriptor declares a 0xff00/0x23
//    Physical collection with a 0xff15/0x02 64-bit field, so IOHIDEventDriver's own
//    handleVendorMessageReport() turns that field into the timestamp child event: no vtable patch,
//    no dispatchEvent wrapper, no private kernel offset anywhere in this file.
//
// 3. staged metaclass. IOHIDDevice lives in com.apple.iokit.IOHIDFamily (external kext), so the
//    class cannot register during XNU's early single-threaded boot. scripts/dagu/module.mk
//    compiles this file as the archive's "late" object -- __DATA,__mod_init_func stripped,
//    __GLOBAL__sub_I_DaguSensorHidSink.cpp globalized -- and start() calls it between
//    OSMetaClass::preModLoad() and postModLoad(). Same path as DaguHidInput/DaguBacklight.
//
// Compass and Temperature (S1-A Wave 2) add no new mechanism: same descriptor head, same stamp
// dance, same own-work-loop report push. What differs is the data source -- the hub's arbitrated
// `get_effective_*` channel instead of a bench-selected orientation -- and the cadence: one report
// per accepted hub update (the hub stamps `seq` on each one) plus a slow heartbeat, because a
// compass reading is state, not a 25 Hz stream. All the wire/scale/safety arithmetic lives in
// sink/DaguSensorHidCore.h so the host test drives the same bytes.
//
// The temperature name is a hard red line, not a preference: this board claims to be a J120AP,
// whose /System/Library/ThermalMonitor/J120AP-Info.plist has 43 thermal zones and whose `heavy`
// mitigation sets dtBacklight = 0. A HID temperature service whose Product collides with a factory
// zone name can be adopted by that policy, so the name is "Dagu SoC Temp" and start() refuses to
// publish the device if dagu_sensor_temp_name_is_safe() disagrees.
//
// Ambient light (S1-B) is the one device whose *value* does not travel as a HID report, and the one
// whose identity had to be re-audited after disp.bl.level refused to move. Two facts from the
// 21H461 reverse engineering drive it:
//
// 1. the auto-brightness consumers (CBABModuleiOS, CBRearALSModule, AABC::registerService) match
//    IOHIDServiceClientConformsTo(service, 0xFF00, 0x04) + Built-In = true; (0x20, 0x41) is the
//    colour-side pair (CBColorModuleiOS / TrueTone) and is carried as well, not instead. Transport
//    and LocationID are never consulted.
// 2. that match happens inside IOHIDEventDriver::registerService(), which reads the DeviceUsagePairs
//    IOHIDDevice::start() built from the report descriptor. A property written 40 ms later cannot
//    re-trigger it, so the pairs are *declared* as two top-level collections in
//    kDaguSensorAlsDescriptor (sink/DaguSensorHidCore.h) rather than only stamped by refreshStamp --
//    which is why the descriptor has both a (0xFF00, 0x04) Report 3 and a (0x20, 0x41) Report 4 tail.
//
// The lux value is pushed straight into the audited original
// IOHIDEventService::dispatchAmbientLightSensorEvent, which builds the type-12 event, dispatches it
// and releases it in one call (scripts/dagu/dagu-gop-display.py proves the address and the three
// instructions in both the factory kernelcache and this build's candidate). The level is an integer
// lux -- never << 16 -- and the channel counts are placeholders derived from it when the hub's
// collector has no raw channels. gAlsStatus (filled by createDevice/refreshStamp/sendAlsEvent and
// printed by `sensor.status`) is the on-device evidence for both numbers: what the event driver
// actually advertises and how many type-12 events went out.
//
// D-019 gates: "types.h" widths throughout (the only non-project types are IOKit/XNU signatures and
// the IOReturn/kern_return_t values IOKit itself returns); DebugUtil v2 logging only, with INFO
// reserved for milestones, DEBUG for one-shot wiring and VERBOSE for the per-report stream;
// warning-clean under -Wall -Wextra -Werror -fno-exceptions -fno-rtti.
/* A kernel TU: IOKit/XNU headers first (they define BOOL/boolean_t and their own width types), then
 * the project headers, which reuse those names. */
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
/* Generated by scripts/dagu/dagu-gop-display.py from this board's own 21H461 audit: the original
 * IOHIDDevice declaration the prelinked com.apple.iokit.IOHIDFamily actually implements (207 vtable
 * slots, instance extent 0xd0). Not an SDK header. */
#include <IOKit/hid/IOHIDDevice.h>
#include <libkern/OSReturn.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSIterator.h>
#include <libkern/c++/OSKext.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <mach/kmod.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#include <string.h>

#include "types.h"
#include "debug/DebugUtil.h"
#include "DaguMotionCore.h"
#include "DaguSensorHub.h"
#include "DaguSensorHidCore.h"
#include "DaguSensorHidSink.h"
#include "Display/DaguHidStage.h"

extern kmod_info_t g_kernel_kmod_info;

/* The audited 21H461 original, bound with a content-verified .set by
 * scripts/dagu/dagu-gop-display.py (`_dagu_iokit_dispatch_als_event`): IOHIDEventService::
 * dispatchAmbientLightSensorEvent. One call builds the kIOHIDEventTypeAmbientLightSensor (type 12)
 * event, dispatches it through IOHIDEventService vtable slot 198 and releases it through OSObject
 * slot 5, so the caller never owns a reference -- that is the whole reason this bridge is one call
 * instead of a hand-built event plus a dispatch plus a release.
 *
 * The level is an *integer lux*: the original stores w2 straight into the event payload
 * (_data+0x10). Never pass a "<< 16" fixed-point value. The original returns IOReturn in w0; the
 * declaration is VOID on purpose, because a sensor update has no recovery path and the return value
 * would only be logged at VERBOSE rates. */
extern "C" VOID dagu_iokit_dispatch_als_event(VOID *eventService, UINT64 timestamp, UINT32 level,
                                              UINT32 channel0, UINT32 channel1, UINT32 channel2,
                                              UINT32 channel3, UINT32 options);

/* The IOHIDDevice subclass is defined below (its vtable has to see the whole IOHIDDevice
 * declaration first); the per-device state only needs the pointer, so it is forward-declared here. */
class DaguSensorHid;

namespace {

/* ---- what is published ---------------------------------------------------- */

constexpr UINT32 kKinds = 6u;
constexpr UINT32 kKindAccel = 0u;
constexpr UINT32 kKindGyro = 1u;
constexpr UINT32 kKindOrientation = 2u;
constexpr UINT32 kKindCompass = 3u;
constexpr UINT32 kKindTemp = 4u;
/* S1-B: the ambient-light *host*. Its only job is to be a live IOHIDEventService the original
 * dispatcher can push a type-12 event into; it never sends an input report of its own. */
constexpr UINT32 kKindAls = 5u;

constexpr UINT32 kMotionKinds = 3u;
constexpr UINT32 kOrients = 4u;

/* The devices are children of the first IOHIDResource; the probe's wait gives the family's
 * user-land bridge time to come up before anything is attached to it (same 5 s as touch). */
constexpr UINT64 kResourceWaitNs = 5000000000ULL;

/* The event driver attaches a few levels below its device (device -> interface -> driver), so the
 * downward search is bounded like the digitizer's: four levels is what IOHIDFamily nests. */
constexpr UINT32 kLookupDepth = 4u;

/* The probe drives dagu_sensor_hid_tick() every 100 ms (10 Hz): these are counted in those ticks. */
constexpr UINT32 kTicksPerSecond = 10u;

/* Stamp/wrapper retry budget (~6 min): the family and the event driver can attach well after the
 * device starts (boot order, late kext load). Generous on purpose because giving up on a late
 * event driver silently costs a rotation consumer. */
constexpr UINT32 kStampWaitTicks = 360u * kTicksPerSecond;
/* Then keep re-checking for 20 s after the first publish: IOHIDEventService::start() runs on another
 * core and can overwrite PrimaryUsagePage/PrimaryUsage right before registerService(), which is the
 * exact race touch's usageGuard holds its window open for. */
constexpr UINT32 kStampHoldTicks = 20u * kTicksPerSecond;

/* One VERBOSE line every 10 s instead of one per report. */
constexpr UINT32 kStreamLogTicks = 10u * kTicksPerSecond;

/* Orientation fallback period: 30 s, only for the boot-time window described in
 * sendOrientationReport(). A repeating 1 Hz report perturbs the rotation state machine (seen
 * against gts7xlwifi), so this is a bounded late-consumer fallback, not a heartbeat. */
constexpr UINT32 kOrientResendTicks = 30u * kTicksPerSecond;
/* How many of those fallback reports a boot may send before the report becomes event-only. */
constexpr UINT32 kOrientResendLimit = 2u;

/* Motion (accel/gyro) idle keepalive: 1.0 s when resting within deadband; active movement emits
 * immediately at the full 10 Hz sink cadence. */
constexpr UINT32 kMotionIdleHeartbeatTicks = 1u * kTicksPerSecond;
/* Compass heartbeat: 5.0 s when magnetic field is steady within deadband; movement emits at once. */
constexpr UINT32 kCompassHeartbeatTicks = 5u * kTicksPerSecond;
/* Temperature heartbeat: 10.0 s when die temperature is steady within 0.5 C; steps emit at once. */
constexpr UINT32 kTempHeartbeatTicks = 10u * kTicksPerSecond;
/* ALS heartbeat: 10.0 s. CoreBrightness keeps the last lux level it was given, and any lux change
 * dispatches immediately on the next tick. */
constexpr UINT32 kAlsHeartbeatTicks = 10u * kTicksPerSecond;

/* ---- the report descriptors ----------------------------------------------- */

/* Report 1 (Keyboard 0x01/0x06) + Report 2 (Consumer 0x0c/0x01): byte for byte the head of
 * package/drivers/Touch/DaguHidInput.cpp's descriptor, shared with the compass/temperature
 * descriptors in DaguSensorHidCore.h (DAGU_SENSOR_HID_KEYBOARD_FIRST) so the two files cannot drift
 * apart. */
#define DAGU_HID_KEYBOARD_FIRST DAGU_SENSOR_HID_KEYBOARD_FIRST

/* Report 3 (accelerometer 0x20/0x73, gyroscope 0x20/0x7a): three 16-bit axes in milli-units.
 *
 * Logical and Physical both span -32768..32767 with Unit Exponent -3 (0x55,0x0d), so every count is
 * one milli-g / one milli-radian-per-second. That is the unit pair 21H461's SensorEvent path expects
 * (it scales by 1e-3 before publishing g and rad/s), which makes 1 g = 1000 counts. v12b declared
 * Physical -2..+2 with exponent 0 instead: the same numbers then read as +/-2 g, and every published
 * vector came out 8x too small -- one of the two reasons v12b did not rotate.
 *
 * The gyroscope's collection usage is 0x7a (Gyrometer) rather than 0x76 (Uncalibrated Gyrometer):
 * the calibrated usage is the one the event driver maps to kIOHIDEventTypeGyro. */
#define DAGU_MOTION_HID_AXIS_TAIL(collection, axis0, axis1, axis2)                 \
    0x05, 0x20,                          /* Usage Page (Sensors, 0x20) */           \
    0x09, collection,                    /* Usage (0x73 accel / 0x7a gyro) */        \
    0xa1, 0x01,                          /* Collection (Application) */              \
    0x85, 0x03,                          /* Report ID 3 */                           \
    0x0a, axis0, 0x04,                   /* Usage 0x04xx: first axis */              \
    0x0a, axis1, 0x04,                   /* Usage 0x04xx: second axis */             \
    0x0a, axis2, 0x04,                   /* Usage 0x04xx: third axis */              \
    0x16, 0x00, 0x80,                    /* Logical Minimum -32768 */                \
    0x26, 0xff, 0x7f,                    /* Logical Maximum 32767 */                 \
    0x36, 0x00, 0x80,                    /* Physical Minimum -32768 (milli-units) */ \
    0x46, 0xff, 0x7f,                    /* Physical Maximum 32767 (milli-units) */  \
    0x55, 0x0d,                          /* Unit Exponent -3 */                      \
    0x75, 0x10,                          /* Report Size 16 */                        \
    0x95, 0x03,                          /* Report Count 3 */                        \
    0x81, 0x02,                          /* Input (Data, Variable, Absolute) */      \
    0xc0                                 /* End Collection */

/* Report 5 (orientation 0x20/0x8a): the 10-byte layout 21H461's HIDEventDriver is proven to accept.
 *
 * This is not a gravity vector. It is the orientation *flag* the panel-rotation consumer reads: seven
 * one-bit usages 0x64..0x6A on page 0xFF0C (AppleVendor), exactly one of them set for Portrait /
 * Landscape Left / Landscape Right / ... / Face Down. Reporting "which way the panel is held"
 * directly is what the reference device does.
 *
 * The trailing 0xFF00/0x23 Physical collection with its 0xFF15/0x02 64-bit field is what makes
 * IOHIDEventDriver's own handleVendorMessageReport() attach the timestamp child event. The stamp
 * travels inside the report: no vtable patch, no private kernel offsets, no per-instance wrapper. */
#define DAGU_MOTION_HID_ORIENTATION_TAIL                                            \
    0x05, 0x20,                          /* Usage Page (Sensors) */                   \
    0x09, 0x8a,                          /* Usage (Device Orientation) */             \
    0xa1, 0x01,                          /* Collection (Application) */               \
    0x85, 0x05,                          /*   Report ID (5) */                        \
    0x06, 0x0c, 0xff,                    /*   Usage Page (0xFF0C AppleVendor) */      \
    0x19, 0x64,                          /*   Usage Minimum (0x64 Ambiguous) */       \
    0x29, 0x6a,                          /*   Usage Maximum (0x6A Face Down) */       \
    0x15, 0x00,                          /*   Logical Minimum (0) */                  \
    0x25, 0x01,                          /*   Logical Maximum (1) */                  \
    0x75, 0x01,                          /*   Report Size (1) */                      \
    0x95, 0x07,                          /*   Report Count (7) */                     \
    0x81, 0x02,                          /*   Input (Data, Var, Abs) */               \
    0x75, 0x01, 0x95, 0x01, 0x81, 0x03,  /*   one bit of padding */                   \
    0x06, 0x00, 0xff,                    /*   Usage Page (0xFF00 AppleVendor) */      \
    0x09, 0x23,                          /*   Usage (0x23 AppleVendor Message) */     \
    0xa1, 0x00,                          /*   Collection (Physical) */                \
    0x06, 0x15, 0xff,                    /*     Usage Page (0xFF15) */                \
    0x09, 0x02,                          /*     Usage (0x02 Timestamp) */             \
    0x15, 0x00,                          /*     Logical Minimum (0) */                \
    0x26, 0xff, 0x00,                    /*     Logical Maximum (255) */              \
    0x75, 0x40,                          /*     Report Size (64) */                   \
    0x95, 0x01,                          /*     Report Count (1) */                   \
    0x81, 0x02,                          /*     Input (Data, Var, Abs) */             \
    0xc0,                                /*   End Collection */                       \
    0xc0                                 /* End Collection */

const UINT8 kDescriptorAccel[] = {
    DAGU_HID_KEYBOARD_FIRST,
    DAGU_MOTION_HID_AXIS_TAIL(0x73, 0x53, 0x54, 0x55),        /* 0x0453/0x0454/0x0455 */
};

const UINT8 kDescriptorGyro[] = {
    DAGU_HID_KEYBOARD_FIRST,
    DAGU_MOTION_HID_AXIS_TAIL(0x7a, 0x57, 0x58, 0x59),        /* 0x0457/0x0458/0x0459 */
};

const UINT8 kDescriptorOrientation[] = {
    DAGU_HID_KEYBOARD_FIRST,
    DAGU_MOTION_HID_ORIENTATION_TAIL,
};

/* Compass and Temperature descriptors live in DaguSensorHidCore.h (pure, host-tested): the sink only
 * selects one and hands it to IOHIDDevice::newReportDescriptor(). */
struct DescriptorSpec {
    const UINT8 *bytes;
    UINT32 length;
};

const DescriptorSpec kDescriptor[kKinds] = {
    {kDescriptorAccel, (UINT32)sizeof kDescriptorAccel},
    {kDescriptorGyro, (UINT32)sizeof kDescriptorGyro},
    {kDescriptorOrientation, (UINT32)sizeof kDescriptorOrientation},
    {kDaguSensorCompassDescriptor, (UINT32)sizeof kDaguSensorCompassDescriptor},
    {kDaguSensorTempDescriptor, (UINT32)sizeof kDaguSensorTempDescriptor},
    {kDaguSensorAlsDescriptor, (UINT32)sizeof kDaguSensorAlsDescriptor},
};

/* Bytes on the wire, Report ID included: 1 + 3 x INT16 for the axis and compass reports, 1 + 1 flag
 * byte + 8 timestamp bytes for the orientation report, 1 + 1 x INT16 for temperature. The ambient
 * light host sends no report at all (its value is a dispatched event, not a HID input), which is
 * what the 0 says in the INFO line. */
const UINT32 kReportBytes[kKinds] = {
    DAGU_MOTION_REPORT_BYTES,        /* 7 */
    DAGU_MOTION_REPORT_BYTES,        /* 7 */
    DAGU_MOTION_ORIENT_REPORT_BYTES, /* 10 */
    DAGU_SENSOR_COMPASS_REPORT_BYTES,/* 7 */
    DAGU_SENSOR_TEMP_REPORT_BYTES,   /* 3 */
    0u,                              /* ambient light: event-only, no input report */
};

/* The report ID each descriptor's collection carries (motion reports use 3 and 5; compass and
 * temperature both use 3 as the 21H461 evidence shows; the ALS placeholder field is Report 3 too,
 * for the same reason as the other sensor tails). */
const UINT8 kReportId[kKinds] = {
    DAGU_MOTION_REPORT_ID_SENSOR,
    DAGU_MOTION_REPORT_ID_SENSOR,
    DAGU_MOTION_REPORT_ID_ORIENT,
    DAGU_SENSOR_HID_REPORT_ID_SENSOR,
    DAGU_SENSOR_HID_REPORT_ID_SENSOR,
    DAGU_SENSOR_HID_REPORT_ID_SENSOR,
};

/* The usage pairs each device's event driver advertises, as the shared DaguHidStampSpec (see
 * Display/DaguHidStage.h). Accel and gyro carry two: the vendor pair (0xff00/3, 0xff00/9) is what
 * locationd asks for, and the sensor-page pair matches the collection the descriptor actually
 * declares. Orientation is single-pair on the standard sensor page, with pairCount 0 meaning
 * "leave the driver's own DeviceUsagePairs alone". Compass and temperature declare their own
 * sensor-page pair, which is what the 21H461 plugins match on.
 *
 * The ALS entry is the 21H461 correction: the primary pair is (0xFF00, 0x04) -- what
 * CBABModuleiOS / CBRearALSModule / AABC match on -- and (0x20, 0x41) rides along as the second
 * pair for the colour side. Both are also top-level collections in the descriptor, so they are in
 * the device's DeviceUsagePairs before registration; this stamp is the belt to that suspenders.
 * The ALS host is also the only kind that sets flatPair: the auto-brightness consumers resolve
 * their service with IOHIDServiceClientConformsTo, which reads the flat DeviceUsagePage /
 * DeviceUsage spelling, while the rest of the system reads PrimaryUsagePage / PrimaryUsage. It is
 * off for every other kind so their proven property sets do not change. The digitizer in
 * Touch/DaguTouchProbe.cpp is the other user of the spec: it sets displayIntegrated and writes no
 * DeviceUsagePairs (its descriptor declares them). */
const DaguHidUsagePair kStampPairsAccel[] = {{0xff00u, 3u}, {0x20u, 0x73u}};
const DaguHidUsagePair kStampPairsGyro[] = {{0xff00u, 9u}, {0x20u, 0x7au}};
const DaguHidUsagePair kStampPairsCompass[] = {{0x20u, 0x8bu}};
const DaguHidUsagePair kStampPairsTemp[] = {{0x20u, 0x33u}};
const DaguHidUsagePair kStampPairsAls[] = {
    {DAGU_HID_USAGE_PAGE_APPLE_VENDOR, DAGU_HID_USAGE_ALS_VENDOR},
    {DAGU_HID_USAGE_PAGE_SENSOR, DAGU_HID_USAGE_ALS},
};

const DaguHidStampSpec kStamp[kKinds] = {
    {0xff00u, 3u, kStampPairsAccel, 2u, TRUE, FALSE, FALSE},    /* accelerometer */
    {0xff00u, 9u, kStampPairsGyro, 2u, TRUE, FALSE, FALSE},     /* gyroscope */
    {0x20u, 0x8au, nullptr, 0u, TRUE, FALSE, FALSE},            /* device orientation */
    {0x20u, 0x8bu, kStampPairsCompass, 1u, TRUE, FALSE, FALSE}, /* compass */
    {0x20u, 0x33u, kStampPairsTemp, 1u, TRUE, FALSE, FALSE},    /* temperature */
    {DAGU_HID_USAGE_PAGE_APPLE_VENDOR, DAGU_HID_USAGE_ALS_VENDOR, kStampPairsAls, 2u, TRUE, FALSE,
     TRUE},                                                     /* ambient light */
};

/* Product names as the reference device advertises them; consumers match on these strings. The two
 * S1-A names come from DaguSensorHidCore.h, where the temperature one is also the red-line-checked
 * constant. */
const CHAR8 *const kProduct[kKinds] = {
    "Accelerometer",
    "Gyro",
    "Device orientation",
    DAGU_SENSOR_COMPASS_PRODUCT,
    DAGU_SENSOR_TEMP_PRODUCT,
    DAGU_SENSOR_ALS_PRODUCT,
};

/* HIDDefaultBehavior: the motion devices keep v12h's boolean (the generic in-kernel event
 * personality), while the two S1-A devices name their behaviour, which is what the corresponding
 * 21H461 plugins look for. nullptr = "set the boolean", the proven motion value. */
const CHAR8 *const kBehavior[kKinds] = {
    nullptr,
    nullptr,
    nullptr,
    DAGU_SENSOR_COMPASS_BEHAVIOR,
    DAGU_SENSOR_TEMP_BEHAVIOR,
    /* Ambient light keeps the proven motion value: the 21H461 ALS plugin matches the usage pair
     * stamped above, not a HIDDefaultBehavior string, and inventing one would be a guess. */
    nullptr,
};

const CHAR8 *const kShortName[kKinds] = {"accel", "gyro", "orient", "compass", "temp", "als"};

/* Which `dagu-sensors` bit has to be set for that device to exist. The three motion devices share
 * DAGU_SENS_MOTION, so `dagu-sensors=15` still creates exactly the v12h set. */
const UINT32 kKindMask[kKinds] = {
    DAGU_SENS_MOTION,
    DAGU_SENS_MOTION,
    DAGU_SENS_MOTION,
    DAGU_SENS_COMPASS,
    DAGU_SENS_TEMP,
    DAGU_SENS_ALS,
};

/* The log sub-bit each device reports under: motion keeps SENSOR_MOTION (v12h's stream), compass
 * reports under the hub bit and temperature under SENSOR_TEMP. All three are enabled by the probe. */
const SubOf_TAG_SENSOR kKindLogSub[kKinds] = {
    SENSOR_MOTION,
    SENSOR_MOTION,
    SENSOR_MOTION,
    SENSOR_HUB,
    SENSOR_TEMP,
    SENSOR_HUB,
};

/* ---- live state ----------------------------------------------------------- */

/* Per device: the instance, the stamp progress, the retry bookkeeping and the last sample the
 * channel logic acted on. Written by the one poll thread; read by the console thread for
 * `sensor.status`, where a torn read is a cosmetic defect only (the same trade-off
 * DaguTouchProbe's gTouchStats makes). */
struct HidState {
    DaguSensorHid *device = nullptr;
    BOOL stamped = FALSE;        /* its usage pairs are published (reports are worth sending) */
    BOOL stampLogged = FALSE;    /* the one INFO line per device has been printed */
    BOOL finished = FALSE;       /* stamp settled and the post-publish hold window elapsed */
    UINT32 waitTicks = 0;        /* ticks spent looking for the event driver */
    UINT32 holdTicks = 0;        /* ticks spent in the post-publish hold window */
    UINT32 publishes = 0;        /* usage-pair publishes (more than one means a start() overwrote it) */
    /* Orientation report policy (only the 0x8a device uses these). locationd consumes Report 5 as an
     * event, not as a stream: it is sent when the flag changes and once as soon as the event driver
     * matches. The only repetition allowed is the bounded late-consumer fallback in
     * sendOrientationReport(). */
    BOOL orientSent = FALSE;
    UINT32 orientVersion = 0;    /* gOrientVersion of the last report sent */
    UINT32 resendTicks = 0;      /* ticks since that report, for the 30 s fallback */
    /* Compass/temperature channel state: the last (seq, src) pair emitted and the ticks since that
     * report. `seq` is the hub's own monotonic per-slot counter, so "the value a consumer would read
     * changed" is a comparison, not a payload diff. */
    BOOL haveSent = FALSE;
    UINT32 lastSeq = 0;
    UINT8 lastSrc = 0;
    UINT32 sinceSend = 0;
    INT32 lastVal[3] = {0, 0, 0};
    /* The attached IOHIDEventDriver (as an IOHIDEventService) of the ambient-light host: the target
     * of the original dispatcher. Captured by refreshStamp() while it walks the service plane; the
     * driver lives for the boot, like the device itself, so the pointer is not re-walked at 25 Hz. */
    VOID *eventService = nullptr;
};

HidState gHid[kKinds];

/* 0 = never started, 1 = in flight, 2 = up (at least one device), 3 = failed,
 * 4 = settled with nothing to publish (mask selected no HID channel). */
constexpr UINT32 kStartNone = 0u;
constexpr UINT32 kStartBusy = 1u;
constexpr UINT32 kStartUp = 2u;
constexpr UINT32 kStartFailed = 3u;
constexpr UINT32 kStartIdle = 4u;

volatile UINT32 gStartState = kStartNone;
volatile UINT32 gDevicesUp = 0;
volatile UINT32 gReports = 0;
volatile UINT32 gErrors = 0;
volatile UINT32 gTsInjected = 0;  /* orientation reports sent, each one 0xff15/2 stamped */
volatile UINT32 gTicks = 0;
/* The `dagu-sensors` mask the probe handed in: kept for the status/debug lines, never re-read. */
volatile UINT32 gRequestedMask = 0;

/* The ambient-light host's live state (`sensor.status` prints it, refreshStamp fills it). POD and
 * zero-initialised, so this file still contributes no static constructor beyond the one staging
 * initializer module.mk strips. */
DaguAlsHidStatus gAlsStatus = {};
/* One-shot guard for the "als hid ready" INFO line: the read-back is what a bench boot needs to see
 * once, and it would be 25 Hz noise on every later pass through refreshStamp(). */
volatile BOOL gAlsReadyLogged = FALSE;

/* Motion state: what the gravity vector is derived from. `gRawOverride` switches the source from
 * DaguMotionCore's per-orientation vector to a literal triple (dagu_sensor_motion_set_raw). */
volatile BOOL gEnabled = TRUE;
volatile BOOL gRawOverride = FALSE;
/* Portrait, not landscape left: the panel must boot in the orientation it is physically held in. The
 * bench switches with `sensor.orient` / dagu-motion-orient. */
volatile UINT8 gOrient = DAGU_ORIENT_PORTRAIT;
volatile UINT8 gTsMode = DAGU_MOTION_TS_USAGE_DATA2;
volatile INT16 gRawX = 0;
volatile INT16 gRawY = 0;
volatile INT16 gRawZ = 0;
/* The triple actually pushed at the accelerometer last, reported as the status line's gv=(...). */
volatile INT16 gLastX = 0;
volatile INT16 gLastY = 0;
volatile INT16 gLastZ = 0;
/* Bumped by every setter that changes what the orientation report has to say. Comparing it against
 * the last sent version is how the tick tells "the bench moved the panel" from "nothing happened". */
volatile UINT32 gOrientVersion = 0;
/* Fallback reports sent so far this boot (bounded by kOrientResendLimit). */
volatile UINT32 gOrientResends = 0;
/* S3-2 Wave 1B: the gravity -> orientation debounce for a *real* accelerometer sample. Only the
 * HW source feeds it; the synthetic path keeps publishing the bench's chosen bucket verbatim, and
 * `gRawOverride` still bypasses both. POD, zero-initialised, so it adds nothing to
 * __mod_init_func. */
DaguOrientHysteresis gOrientHyst = {};

}  // namespace

/* ---- the device ----------------------------------------------------------- */

class DaguSensorHid : public IOHIDDevice {
    OSDeclareDefaultStructors(DaguSensorHid)

private:
    IOWorkLoop *inputLoop = nullptr;
    UINT8 kind = (UINT8)kKindAccel;
    volatile UINT32 reports = 0;
    volatile UINT32 errors = 0;

    /* A report and its length, passed to the work-loop action as one stack object: the report
     * lengths differ (7 / 10 / 3 bytes), so this cannot be a per-device constant. */
    struct ReportRef {
        const UINT8 *bytes;
        UINT32 length;
    };

    /* IOReturn here is the value IOHIDDevice::handleReport() returned, so it stays IOKit's own type
     * rather than a hand-written width (D-019 exception: an IOKit signature's return value). */
    static IOReturn reportAction(OSObject *owner, VOID *arg0, VOID *, VOID *, VOID *)
    {
        DaguSensorHid *self = OSDynamicCast(DaguSensorHid, owner);
        if (self == nullptr || arg0 == nullptr) return kIOReturnBadArgument;
        return self->reportLocked(*static_cast<const ReportRef *>(arg0));
    }

    /* Runs on inputLoop's gate, like the digitizer's touchSendLocked(). One input report: the report
     * ID the descriptor assigns to that collection, then its fields. */
    IOReturn reportLocked(const ReportRef &ref)
    {
        IOBufferMemoryDescriptor *buffer =
            IOBufferMemoryDescriptor::withBytes(ref.bytes, ref.length, kIODirectionNone);
        const IOReturn result = buffer != nullptr ? handleReport(buffer, kIOHIDReportTypeInput, 0)
                                                  : kIOReturnNoMemory;
        OSSafeReleaseNULL(buffer);
        if (result == kIOReturnSuccess) {
            reports = reports + 1u;
        } else {
            errors = errors + 1u;
        }
        return result;
    }

    /* Sets HIDDefaultBehavior before IOHIDDevice::start(): the motion devices keep v12h's boolean,
     * the S1-A devices name their behaviour (a matching property, not a client entitlement). */
    VOID setBehaviorProperty(UINT32 index)
    {
        const CHAR8 *behavior = kBehavior[index];
        if (behavior == nullptr) {
            setProperty("HIDDefaultBehavior", kOSBooleanTrue);
            return;
        }
        OSString *value = OSString::withCString(behavior);
        if (value != nullptr) {
            setProperty("HIDDefaultBehavior", value);
            value->release();
        }
    }

public:
    /* OSObject allocation takes no arguments, so the factory calls this between init() and attach():
     * the personality is fixed before start() runs, and start() then picks the descriptor from it. */
    bool initKind(UINT8 sensorKind)
    {
        if (sensorKind >= kKinds) return false;
        kind = sensorKind;
        return true;
    }

    UINT32 reportCount() const { return reports; }
    UINT32 errorCount() const { return errors; }

    /* Hands one report to the event driver. Serialised on the work loop so a report is never submitted
     * while the device is being torn down; the caller's buffer only has to outlive the call. */
    IOReturn send(const UINT8 *report, UINT32 length)
    {
        if (inputLoop == nullptr) return kIOReturnNotReady;
        ReportRef ref = {report, length};
        return inputLoop->runAction(&DaguSensorHid::reportAction, this, &ref);
    }

    IOWorkLoop *getWorkLoop() const override
    {
        return inputLoop;
    }

    /* `SPU`, not `Virtual`: the reference device publishes SPU for these services, and a HID service
     * whose transport reads Virtual does not reach window (its rotation consumer skips it). */
    OSString *newTransportString() const override
    {
        return OSString::withCString("SPU");
    }

    OSString *newProductString() const override
    {
        /* `kind` is bounded by initKind(), so no per-use clamp is needed (see initKind). */
        return OSString::withCString(kProduct[kind]);
    }

    IOReturn newReportDescriptor(IOMemoryDescriptor **out) const override
    {
        if (out == nullptr) return kIOReturnBadArgument;
        const DescriptorSpec &spec = kDescriptor[kind];
        *out = IOBufferMemoryDescriptor::withBytes(spec.bytes, spec.length, kIODirectionNone);
        return *out != nullptr ? kIOReturnSuccess : kIOReturnNoMemory;
    }

    bool start(IOService *provider) override
    {
        /* The temperature red line, checked before anything is published: a name that the J120AP
         * thermal monitor could adopt must never reach the registry, so the device refuses to start
         * instead of publishing under it. */
        if (kind == (UINT8)kKindTemp && !dagu_sensor_temp_name_is_safe(kProduct[kind])) {
            LOG_ERROR(TAG_SENSOR, SENSOR_TEMP,
                      "refusing to publish temperature HID: product name is not thermal-safe\n");
            return false;
        }

        inputLoop = IOWorkLoop::workLoop();
        if (inputLoop == nullptr) return false;
        /* Both properties are set before IOHIDDevice::start(): HIDDefaultBehavior asks for the generic
         * in-kernel event personality on an owned device, and Built-In is the flag backboardd filters
         * on for a device that is part of the machine. Neither can be added afterwards -- the
         * personality is chosen during start(). */
        setBehaviorProperty(kind);
        setProperty("Built-In", kOSBooleanTrue);
        /* The ambient-light host publishes its identity *before* start(): CoreBrightness resolves
         * the service through the (0x20, 0x41) pair plus Built-In, and on this board the matched
         * in-kernel personality is the generic keyboard one, which never derives the sensor usage
         * from the tail of the descriptor. Publishing it on the device itself as well as on the
         * matched event driver (refreshStamp) means both entries the registry can hand out answer
         * the same question. */
        if (kind == (UINT8)kKindAls) {
            dagu_hid_publish_stamp_on(this, &kStamp[kind]);
        }
        if (!IOHIDDevice::start(provider)) return false;
        /* INFO, because it is a milestone: the device exists and the system can now see it. */
        LOG_INFO(TAG_SENSOR, kKindLogSub[kind], "published %s (report %u, %u-byte report, %u-byte descriptor)\n",
                 kProduct[kind], (UINT32)kReportId[kind], kReportBytes[kind], kDescriptor[kind].length);
        return true;
    }

    /* RAII, not belt-and-braces: stop() can be skipped when start() itself failed after allocating
     * inputLoop (the object then goes straight to free()), so each of the two paths releases the
     * loop it created; OSSafeReleaseNULL makes the second one a no-op when both run. */
    void stop(IOService *provider) override
    {
        OSSafeReleaseNULL(inputLoop);
        IOHIDDevice::stop(provider);
    }

    void free() override
    {
        OSSafeReleaseNULL(inputLoop);
        IOHIDDevice::free();
    }
};

OSDefineMetaClassAndStructors(DaguSensorHid, IOHIDDevice)

namespace {

/* ---- bring-up ------------------------------------------------------------- */

/* `dagu-motion-off`, `dagu-motion-orient` and `dagu-motion-ts`: all optional, all defaulted, so
 * `dagu-sensors=15` alone brings the persona up in portrait with the 0xff15/2 stamp. They exist
 * because the timestamp usage still needs an on-device A/B and the axis signs need a bench check. */
VOID parseBootArgs(VOID)
{
    UINT32 value = 0;
    if (PE_parse_boot_argn("dagu-motion-off", &value, sizeof value) && value != 0u) gEnabled = FALSE;

    value = 0;
    if (PE_parse_boot_argn("dagu-motion-ts", &value, sizeof value)) {
        if (value <= (UINT32)DAGU_MOTION_TS_USAGE_DATA2) {
            gTsMode = (UINT8)value;
        } else {
            LOG_WARN(TAG_SENSOR, SENSOR_MOTION, "dagu-motion-ts=%u unknown; keeping mode %u\n", value,
                     (UINT32)gTsMode);
        }
    }

    CHAR8 orient[8] = {0};
    if (PE_parse_boot_argn("dagu-motion-orient", orient, sizeof orient)) {
        if (strcmp(orient, "p") == 0) {
            gOrient = (UINT8)DAGU_ORIENT_PORTRAIT;
        } else if (strcmp(orient, "ll") == 0) {
            gOrient = (UINT8)DAGU_ORIENT_LANDSCAPE_LEFT;
        } else if (strcmp(orient, "lr") == 0) {
            gOrient = (UINT8)DAGU_ORIENT_LANDSCAPE_RIGHT;
        } else if (strcmp(orient, "ud") == 0) {
            gOrient = (UINT8)DAGU_ORIENT_UPSIDE_DOWN;
        } else {
            LOG_WARN(TAG_SENSOR, SENSOR_MOTION, "dagu-motion-orient=%s unknown; keeping %s\n", orient,
                     dagu_motion_orient_name(gOrient));
        }
    }
}

BOOL createDevice(IOService *resource, UINT32 index)
{
    DaguSensorHid *device = OSTypeAlloc(DaguSensorHid);
    const BOOL valid = device != nullptr && device->init();
    const BOOL kindSet = valid && device->initKind((UINT8)index);
    const BOOL attached = kindSet && device->attach(resource);
    const BOOL started = attached && device->start(resource);
    if (!started) {
        LOG_ERROR(TAG_SENSOR, kKindLogSub[index], "%s device not started (init=%u kind=%u attach=%u)\n",
                  kShortName[index], (UINT32)valid, (UINT32)kindSet, (UINT32)attached);
        if (attached) device->detach(resource);
        OSSafeReleaseNULL(device);
        return FALSE;
    }
    /* The device lives for the boot: it stays attached, so no reference is kept beyond gHid. */
    gHid[index].device = device;
    if (index == kKindAls) gAlsStatus.dev = 1u;
    return TRUE;
}

/* ---- per-tick service ----------------------------------------------------- */

VOID refreshStamp(UINT32 index)
{
    HidState &state = gHid[index];
    if (state.device == nullptr || state.finished) return;

    IORegistryEntry *driver = dagu_hid_find_event_driver(state.device, kLookupDepth);
    if (driver == nullptr) {
        if (state.waitTicks < kStampWaitTicks) {
            state.waitTicks = state.waitTicks + 1u;
            return;
        }
        LOG_WARN(TAG_SENSOR, kKindLogSub[index],
                 "%s: no IOHIDEventDriver after %u ticks; usage pair and timestamp child given up\n",
                 kShortName[index], state.waitTicks);
        state.finished = TRUE;
        return;
    }
    state.waitTicks = 0;
    /* The ambient-light host's dispatch target. Captured here because this is the one place that
     * already walks the service plane; the other kinds never read it. */
    state.eventService = driver;

    const DaguHidStampSpec &spec = kStamp[index];
    if (!dagu_hid_driver_has_stamp(driver, &spec)) {
        dagu_hid_publish_stamp(driver, &spec);
        state.publishes = state.publishes + 1u;
        if (!state.stampLogged) {
            state.stampLogged = TRUE;
            LOG_INFO(TAG_SENSOR, kKindLogSub[index],
                     "stamp on %s: page=0x%llx usage=0x%llx pairs=%u builtIn=1\n", kShortName[index],
                     (UINT64)spec.primaryPage, (UINT64)spec.primaryUsage, spec.pairCount);
        }
    }
    state.stamped = TRUE;

    if (index == kKindAls) {
        /* The whole point of the descriptor change is what IOHIDDevice::start() put into
         * DeviceUsagePairs before registerService(), so read the truth back out of the registry
         * instead of assuming it. `sensor.status` prints this very tuple. */
        gAlsStatus.stamped = 1u;
        gAlsStatus.hasSvc = (state.eventService != nullptr) ? 1u : 0u;
        OSObject *pageValue = driver->copyProperty("PrimaryUsagePage");
        OSObject *usageValue = driver->copyProperty("PrimaryUsage");
        OSObject *pairsValue = driver->copyProperty("DeviceUsagePairs");
        OSNumber *page = OSDynamicCast(OSNumber, pageValue);
        OSNumber *usage = OSDynamicCast(OSNumber, usageValue);
        OSArray *pairs = OSDynamicCast(OSArray, pairsValue);
        if (page != nullptr) gAlsStatus.pubPage = page->unsigned32BitValue();
        if (usage != nullptr) gAlsStatus.pubUsage = usage->unsigned32BitValue();
        gAlsStatus.pubPairs = (pairs != nullptr) ? (UINT32)pairs->getCount() : 0u;
        OSSafeReleaseNULL(pairsValue);
        OSSafeReleaseNULL(usageValue);
        OSSafeReleaseNULL(pageValue);
        if (!gAlsReadyLogged) {
            gAlsReadyLogged = TRUE;
            LOG_INFO(TAG_SENSOR, SENSOR_HUB, "als hid ready: pub=0x%x/0x%x pairs=%u svc=%u\n",
                     gAlsStatus.pubPage, gAlsStatus.pubUsage, gAlsStatus.pubPairs,
                     gAlsStatus.hasSvc);
        }
    }

    /* Hold the window open: the event driver's own start() runs on another core and can put
     * PrimaryUsagePage/PrimaryUsage back to the descriptor head right before it registers. */
    if (state.holdTicks < kStampHoldTicks) {
        state.holdTicks = state.holdTicks + 1u;
    } else {
        state.finished = TRUE;
    }
}

/* 10 Hz axis pass with resting deadband: Report ID 3, three little-endian INT16 in milli-units.
 * Gravity -> orientation hysteresis still evaluates every 100 ms tick, while HID reports are
 * emitted immediately on movement (>= deadband), source change, or the 1 s idle keepalive so a
 * resting tablet does not flood backboardd/locationd with identical Mach IPC reports. */
VOID sendAxisReports(VOID)
{
    DaguMotionVec3 vector;
    DaguMotionVec3 gyroVec = {0, 0, 0};
    UINT8 srcTag = 0xFFu;

    if (gRawOverride) {
        /* The bench's literal triple still wins over everything, and it still says "no rotation":
         * a replay is a static attitude by definition. This is the pre-S3-2 behaviour, unchanged. */
        vector.x = gRawX;
        vector.y = gRawY;
        vector.z = gRawZ;
    } else {
        /* S3-2 Wave 1B: arbitrate the physical sample against the synthetic table first. The hub
         * owns the rule (`sensor.src motion auto|hw|sim|off`); this callback only obeys it:
         *   NONE -- nothing to publish, so no axis report goes out at all (off, or hw forced with
         *           no collector): a stale vector would fight whatever the user does next;
         *   HW   -- the accelerator's own milli-g sample drives both reports, and the gravity
         *           hysteresis turns it into an orientation with one clean event-only Report 5 per
         *           rotation instead of per-sample jitter;
         *   SIM  -- the synthesised gravity of the bench-chosen bucket, gyro still. */
        DaguMotionHwSample hw = {};
        DaguSensorActiveSource src = DAGU_ACTIVE_NONE;
        const BOOL have = dagu_sensor_hub_get_effective_motion_hw(&hw, &src);
        if (src == DAGU_ACTIVE_NONE) {
            return;
        }
        srcTag = (UINT8)src;

        if (have && (src == DAGU_ACTIVE_HW)) {
            vector.x = hw.accelX;
            vector.y = hw.accelY;
            vector.z = hw.accelZ;
            if (hw.hasGyro != FALSE) {
                gyroVec.x = hw.gyroX;
                gyroVec.y = hw.gyroY;
                gyroVec.z = hw.gyroZ;
            }

            BOOL orientChanged = FALSE;
            const UINT8 orient = dagu_orient_hyst_update(&gOrientHyst, vector, &orientChanged);
            if (orientChanged != FALSE) {
                /* One report, one version bump: sendOrientationReport() sends Report 5 exactly once
                 * because its last-sent version no longer matches, which is what locationd reads as
                 * "the panel turned" -- never a repeating stream. */
                gOrient = orient;
                gOrientVersion = gOrientVersion + 1u;
                LOG_DEBUG(TAG_SENSOR, SENSOR_MOTION, "gravity orient=%s accel=(%d,%d,%d)\n",
                          dagu_motion_orient_name(orient), (INT32)vector.x, (INT32)vector.y,
                          (INT32)vector.z);
            }
        } else {
            vector = dagu_motion_gravity_for_orient(gOrient);
        }
    }
    gLastX = vector.x;
    gLastY = vector.y;
    gLastZ = vector.z;

    UINT8 report[DAGU_MOTION_REPORT_BYTES];
    for (UINT32 index = 0; index < kMotionKinds; index++) {
        if (index == kKindOrientation) continue;   /* its own report, below */
        HidState &state = gHid[index];
        DaguSensorHid *device = state.device;
        if (device == nullptr || !state.stamped) continue;
        const DaguMotionVec3 &payload = index == kKindGyro ? gyroVec : vector;
        const INT32 deadband =
            (index == kKindGyro) ? DAGU_SENSOR_GYRO_DEADBAND_MRADS : DAGU_SENSOR_ACCEL_DEADBAND_MG;
        state.sinceSend = state.sinceSend + 1u;
        const BOOL changed =
            dagu_sensor_vec3_changed((INT32)payload.x, (INT32)payload.y, (INT32)payload.z,
                                     state.lastVal[0], state.lastVal[1], state.lastVal[2], deadband);
        if (!dagu_sensor_sink_value_due(state.haveSent, srcTag, state.lastSrc, changed,
                                        state.sinceSend, kMotionIdleHeartbeatTicks)) {
            continue;
        }
        if (dagu_motion_pack_vec3_report(DAGU_MOTION_REPORT_ID_SENSOR, payload, report) == 0u) continue;
        if (device->send(report, DAGU_MOTION_REPORT_BYTES) == kIOReturnSuccess) {
            gReports = gReports + 1u;
            state.haveSent = TRUE;
            state.lastSrc = srcTag;
            state.lastVal[0] = (INT32)payload.x;
            state.lastVal[1] = (INT32)payload.y;
            state.lastVal[2] = (INT32)payload.z;
            state.sinceSend = 0u;
        } else {
            gErrors = gErrors + 1u;
        }
    }
}

/* Report 5: which way the panel is held, plus the mach_absolute_time stamp that the descriptor's
 * 0xFF15/0x02 field carries (the event driver turns that field into the timestamp child event).
 *
 * This is not a 25 Hz stream. locationd reads it as an event -- "the panel is now landscape" -- so the
 * report goes out when the flag changes and once as soon as the event driver matches. The one
 * exception is a boot that has not switched direction yet: there, up to kOrientResendLimit reports may
 * go out kOrientResendTicks apart, so a locationd that starts after us still sees one. */
VOID sendOrientationReport(VOID)
{
    HidState &state = gHid[kKindOrientation];
    DaguSensorHid *device = state.device;
    if (device == nullptr || !state.stamped) return;

    const UINT32 version = gOrientVersion;
    const BOOL changed = !state.orientSent || state.orientVersion != version;
    /* The direction change (or the first report after the event driver matched) is the event itself.
     * The only other reason to send is the boot-time fallback for a locationd that starts after us:
     * it is allowed only while the boot has never seen a direction change (version 0) and at most
     * kOrientResendLimit times. Repeating Report 5 after that makes the rotation state machine flip
     * back to the previous frame on this board, so it is strictly event-only. */
    BOOL resend = FALSE;
    if (!changed && version == 0u && gOrientResends < kOrientResendLimit) {
        state.resendTicks = state.resendTicks + 1u;
        if (state.resendTicks >= kOrientResendTicks) resend = TRUE;
    }
    if (!changed && !resend) return;

    /* A literal triple wins over the orientation table, and so does the CUSTOM bucket: both mean "the
     * bench described the panel directly", which is the case the vector-derived flag index exists
     * for. */
    const BOOL useRawVector = gRawOverride || gOrient == (UINT8)DAGU_ORIENT_CUSTOM;
    DaguMotionVec3 vector;
    if (useRawVector) {
        vector.x = gRawX;
        vector.y = gRawY;
        vector.z = gRawZ;
    } else {
        vector = dagu_motion_gravity_for_orient(gOrient);
    }
    const UINT8 flags = useRawVector ? dagu_motion_orient_flag_index_from_vec(vector)
                                     : dagu_motion_orient_flag_index(gOrient);

    UINT8 report[DAGU_MOTION_ORIENT_REPORT_BYTES];
    (VOID)dagu_motion_pack_orient_report(flags, mach_absolute_time(), report);
    if (device->send(report, DAGU_MOTION_ORIENT_REPORT_BYTES) == kIOReturnSuccess) {
        gReports = gReports + 1u;
        __atomic_fetch_add(&gTsInjected, 1u, __ATOMIC_RELAXED);
        state.orientSent = TRUE;
        state.orientVersion = version;
        state.resendTicks = 0;
        if (resend) gOrientResends = gOrientResends + 1u;
        LOG_DEBUG(TAG_SENSOR, SENSOR_MOTION, "orientation report flags=0x%x orient=%s%s\n", flags,
                  dagu_motion_orient_name(gOrient), resend ? " (30 s fallback)" : "");
    } else {
        gErrors = gErrors + 1u;
    }
}

/* ---- the hub-driven channels (compass / temperature / ambient light) -------- */

/* The three hub-driven channels share one skeleton: a device that is up and stamped, one accepted
 * hub sample with an effective source, the `(seq, src)`-change + heartbeat gate (the arithmetic
 * lives in DaguSensorHidCore.h), one report or event, and one success/failure pair on the
 * sink-wide counters. What actually goes out is the only per-channel part, so that is the emitter;
 * keeping the cadence, the channel state and the accounting here is what makes gReports, gErrors
 * and the (lastSeq, lastSrc, sinceSend) triple mean the same thing on all three channels. */
enum DaguHubEmit : UINT32 {
    kHubEmitNothing = 0, /* the payload could not be built: nothing goes out, no error counted */
    kHubEmitSent = 1,    /* one report/event was delivered */
    kHubEmitFailed = 2,  /* the transfer failed and the error counter takes it */
};

template <typename Sample>
using DaguHubEmitter = UINT32 (*)(DaguSensorHid *device, Sample sample, UINT8 source);

template <typename Sample>
using DaguHubExtract = VOID (*)(const Sample &sample, INT32 out[3]);

template <typename Sample>
VOID serviceHubChannel(UINT32 index, UINT32 heartbeatTicks, INT32 deadband,
                       BOOL (*getSample)(Sample *, DaguSensorActiveSource *),
                       DaguHubExtract<Sample> extract, DaguHubEmitter<Sample> emit)
{
    HidState &state = gHid[index];
    DaguSensorHid *device = state.device;
    if (device == nullptr || !state.stamped) return;

    Sample sample = {};
    DaguSensorActiveSource source = DAGU_ACTIVE_NONE;
    if (!getSample(&sample, &source)) return;

    INT32 cur[3] = {0, 0, 0};
    extract(sample, cur);

    state.sinceSend = state.sinceSend + 1u;
    const BOOL changed = dagu_sensor_vec3_changed(cur[0], cur[1], cur[2], state.lastVal[0],
                                                  state.lastVal[1], state.lastVal[2], deadband);
    if (!dagu_sensor_sink_value_due(state.haveSent, (UINT8)source, state.lastSrc, changed,
                                    state.sinceSend, heartbeatTicks)) {
        return;
    }

    const UINT32 outcome = emit(device, sample, (UINT8)source);
    if (outcome == kHubEmitSent) {
        gReports = gReports + 1u;
        state.haveSent = TRUE;
        state.lastSeq = sample.seq;
        state.lastSrc = (UINT8)source;
        state.lastVal[0] = cur[0];
        state.lastVal[1] = cur[1];
        state.lastVal[2] = cur[2];
        state.sinceSend = 0u;
    } else if (outcome == kHubEmitFailed) {
        gErrors = gErrors + 1u;
    }
}

/* Compass: 3 x INT16 in 0.1 uT on Report ID 3. */
UINT32 emitCompass(DaguSensorHid *device, DaguCompassSample sample, UINT8 source)
{
    UINT8 report[DAGU_SENSOR_COMPASS_REPORT_BYTES];
    if (dagu_sensor_compass_pack_sample(sample, report) == 0u) return kHubEmitNothing;
    if (device->send(report, DAGU_SENSOR_COMPASS_REPORT_BYTES) != kIOReturnSuccess) return kHubEmitFailed;
    LOG_VERBOSE(TAG_SENSOR, SENSOR_HUB, "compass %d/%d/%d nT src=%u seq=%u\n", (INT32)sample.xMilliUT,
                (INT32)sample.yMilliUT, (INT32)sample.zMilliUT, (UINT32)source, sample.seq);
    return kHubEmitSent;
}

/* Temperature: 1 x INT16 in 0.01 C on Report ID 3. */
UINT32 emitTemp(DaguSensorHid *device, DaguTempSample sample, UINT8 source)
{
    UINT8 report[DAGU_SENSOR_TEMP_REPORT_BYTES];
    if (dagu_sensor_temp_pack_sample(sample, report) == 0u) return kHubEmitNothing;
    if (device->send(report, DAGU_SENSOR_TEMP_REPORT_BYTES) != kIOReturnSuccess) return kHubEmitFailed;
    LOG_VERBOSE(TAG_SENSOR, SENSOR_TEMP, "temp %d mC src=%u seq=%u\n", (INT32)sample.milliC,
                (UINT32)source, sample.seq);
    return kHubEmitSent;
}

/* Ambient light: no input report at all -- one audited type-12 event through the original
 * dispatcher. `level` is integer lux: the original stores w2 straight into the event payload, so
 * the clamp in DaguSensorHidCore.h is the only transformation allowed (a "<< 16" would arrive
 * 65536x too bright). The four channel counts are placeholders derived from the level when the
 * collector has none (see dagu_sensor_als_default_channels). The dispatch has no recovery path and
 * no return value, so the outcome is always "sent". */
UINT32 emitAls(DaguSensorHid *, DaguAlsSample sample, UINT8 source)
{
    const UINT32 level = dagu_sensor_als_clamp_lux(sample.lux);
    UINT32 channel0 = 0;
    UINT32 channel1 = 0;
    dagu_sensor_als_default_channels(level, sample.rawCh, &channel0, &channel1);
    dagu_iokit_dispatch_als_event(gHid[kKindAls].eventService, mach_absolute_time(), level, channel0,
                                  channel1, sample.rawCh[2], sample.rawCh[3], 0u);

    gAlsStatus.sent = gAlsStatus.sent + 1u;
    gAlsStatus.lastLux = level;
    if (gAlsStatus.sent <= 3u) {
        /* The first three dispatches are the proof that the bridge is live: an INFO line each, then
         * the per-report detail drops to VERBOSE (it is a 25 Hz-tick channel). */
        LOG_INFO(TAG_SENSOR, SENSOR_HUB, "als dispatch %u: %u lux ch=%u/%u src=%u\n",
                 gAlsStatus.sent, level, channel0, channel1, (UINT32)source);
    } else {
        LOG_VERBOSE(TAG_SENSOR, SENSOR_HUB, "als %u lux ch=%u/%u/%u/%u src=%u seq=%u\n", level,
                    channel0, channel1, sample.rawCh[2], sample.rawCh[3], (UINT32)source,
                    sample.seq);
    }
    return kHubEmitSent;
}

/* One compass report (0x20/0x8b, Report ID 3, 3 x INT16 in 0.1 uT).
 *
 * The hub is the source: it arbitrates the physical SLPI/S2 collector against the injectable
 * simulation and stamps `seq` on every accepted update, so the sink's whole policy is "emit when the
 * value a consumer would read changed, and at least every ~200 ms". A FALSE answer means the channel
 * has no effective source (`sensor.src mag off`, or HW forced with no physical sample) and nothing is
 * sent at all. */
VOID extractCompass(const DaguCompassSample &sample, INT32 out[3])
{
    out[0] = sample.xMilliUT;
    out[1] = sample.yMilliUT;
    out[2] = sample.zMilliUT;
}

VOID extractTemp(const DaguTempSample &sample, INT32 out[3])
{
    out[0] = sample.milliC;
    out[1] = 0;
    out[2] = 0;
}

VOID extractAls(const DaguAlsSample &sample, INT32 out[3])
{
    out[0] = (INT32)dagu_sensor_als_clamp_lux(sample.lux);
    out[1] = 0;
    out[2] = 0;
}

VOID sendCompassReport(VOID)
{
    serviceHubChannel(kKindCompass, kCompassHeartbeatTicks, DAGU_SENSOR_COMPASS_DEADBAND_NT,
                      dagu_sensor_hub_get_effective_compass, extractCompass, emitCompass);
}

/* One temperature report (0x20/0x33, Report ID 3, 1 x INT16 in 0.01 C).
 *
 * Emits immediately on a >= 0.50 C change or source switch, plus a 10 s keepalive heartbeat.
 * The published range is clamped to -40.00..+125.00 C in DaguSensorHidCore.h, which is what
 * keeps the INT16 from wrapping at 327.67 C. */
VOID sendTempReport(VOID)
{
    serviceHubChannel(kKindTemp, kTempHeartbeatTicks, DAGU_SENSOR_TEMP_DEADBAND_MC,
                      dagu_sensor_hub_get_effective_temp, extractTemp, emitTemp);
}

/* One ambient-light event (0x20/0x41, type 12), straight into the audited original dispatcher.
 *
 * This is not a HID report: the host device exists to be a live IOHIDEventService (and to satisfy
 * CoreBrightness's pair match), and the value is delivered as the kIOHIDEventTypeAmbientLightSensor
 * event the original builds, dispatches and releases in one call. Emits immediately on any lux
 * change (>= 1 lux) or source switch, plus a 10 s keepalive heartbeat. */
VOID sendAlsEvent(VOID)
{
    HidState &state = gHid[kKindAls];
    DaguSensorHid *device = state.device;
    if (device == nullptr || !state.stamped) return;
    if (state.eventService == nullptr) {
        /* Not captured during the stamp window (the driver attached after the hold window, or the
         * device came up late): one walk, not a registry iterator per tick. */
        state.eventService = dagu_hid_find_event_driver(device, kLookupDepth);
        if (state.eventService == nullptr) return;
    }
    serviceHubChannel(kKindAls, kAlsHeartbeatTicks, DAGU_SENSOR_ALS_DEADBAND_LUX,
                      dagu_sensor_hub_get_effective_als, extractAls, emitAls);
}

}  // namespace

/* ---- exported entry points ------------------------------------------------ */

/* The four motion setters are console-only (the hub answers every `sensor.*` command itself), so
 * their acknowledgement is DEBUG: D-019 keeps INFO for the boot milestones -- a device published, a
 * usage pair stamped. An A/B session that wants to see them sets dagu-log-sensor-d=1. */

extern "C" BOOL dagu_sensor_hid_start(UINT32 mask)
{
    const UINT32 state = __atomic_load_n(&gStartState, __ATOMIC_ACQUIRE);
    if (state != kStartNone) return state == kStartUp;
    __atomic_store_n(&gStartState, kStartBusy, __ATOMIC_RELEASE);

    gRequestedMask = mask;
    parseBootArgs();
    /* S3-2 Wave 1B: the debounce starts at the boot/bench attitude, so the first live accelerometer
     * sample cannot "change" the orientation just because the state was zero-initialised. */
    dagu_orient_hyst_init(&gOrientHyst, gOrient);

    const BOOL wantMotion = (mask & DAGU_SENS_MOTION) != 0u;
    const BOOL wantCompass = (mask & DAGU_SENS_COMPASS) != 0u;
    /* The temperature device is only created when its product name passes the J120AP red line. The
     * name is a compile-time constant, so a failure here is a coding error rather than a board
     * property -- refuse loudly and publish nothing. */
    const BOOL wantTemp = ((mask & DAGU_SENS_TEMP) != 0u) &&
                          dagu_sensor_temp_name_is_safe(kProduct[kKindTemp]);
    /* The ambient-light host is created only when its own bit is set: `dagu-sensors=15` (hall +
     * motion) and `dagu-sensors=623` (no bit 4) must keep publishing exactly what they published
     * before this bridge existed. */
    const BOOL wantAls = (mask & DAGU_SENS_ALS) != 0u;

    /* Channels this revision has no proven report layout for. Saying so once, precisely, is the whole
     * requirement: the hub, HWMonitor and the `sensor.*` console are already live for them, and
     * guessing a descriptor is exactly what must not happen. */
    const UINT32 deferred = mask & (DAGU_SENS_PROX | DAGU_SENS_BARO);
    if (deferred != 0u) {
        LOG_INFO(TAG_SENSOR, SENSOR_HUB,
                 "channels 0x%x (prox/baro): hub + hwmonitor + console ready; HID/event "
                 "publishing pending (no proven 21H461 usage yet)\n", (UINT32)deferred);
    }
    if ((mask & DAGU_SENS_TEMP) != 0u && !wantTemp) {
        LOG_ERROR(TAG_SENSOR, SENSOR_TEMP,
                  "temperature bit set but the product name failed the thermal-safety check; "
                  "no temperature HID will be published\n");
    }

    if (!wantMotion && !wantCompass && !wantTemp && !wantAls) {
        /* Nothing publishable: do not load a family, do not stage a metaclass, do not hold a poll
         * thread. The hub channels above keep working without any of that. */
        LOG_INFO(TAG_SENSOR, SENSOR_HUB, "mask=0x%x selects no publishable HID channel; sink idle\n",
                 (UINT32)mask);
        __atomic_store_n(&gStartState, kStartIdle, __ATOMIC_RELEASE);
        return FALSE;
    }

    /* The two shared stage helpers own the load order and the preModLoad/postModLoad window
     * (Display/DaguHidStage.h documents why they are `static inline`: this file is the archive's
     * STAGE_SRCS object, the only one allowed to emit those imports, and the header keeps it that
     * way). This function keeps the mask gate, the boot args and its own logging. */
    kern_return_t familyStatus = KERN_SUCCESS;
    kern_return_t driverStatus = KERN_SUCCESS;
    if (!dagu_hid_load_families(&familyStatus, &driverStatus)) {
        if (familyStatus != KERN_SUCCESS) {
            LOG_ERROR(TAG_SENSOR, SENSOR_MOTION, "IOHIDFamily load failed rc=%d\n", (INT32)familyStatus);
        } else {
            LOG_ERROR(TAG_SENSOR, SENSOR_MOTION, "IOHIDEventDriver load failed rc=%d\n", (INT32)driverStatus);
        }
        __atomic_store_n(&gStartState, kStartFailed, __ATOMIC_RELEASE);
        return FALSE;
    }

    /* Stage this file's own metaclass. IOHIDDevice is in an external kext, so the registration must
     * wait for IOHIDFamily to be loaded (above) and must not run at early boot -- the
     * preModLoad/postModLoad window is XNU's provision for exactly that (same as the
     * touch/backlight staging).
     *
     * The sensors probe is the only caller, and it stages this class before its poll thread exists, so
     * there is no second stager for this kmod here. `status` stays kOSReturnSuccess only when
     * preModLoad itself failed (the sentinel contract of dagu_hid_stage_classes). */
    OSReturn status = kOSReturnSuccess;
    if (!dagu_hid_stage_classes(g_kernel_kmod_info.name, dagu_sensor_hid_static_init, &status)) {
        if (status == kOSReturnSuccess) {
            LOG_ERROR(TAG_SENSOR, SENSOR_MOTION, "preModLoad failed\n");
        } else {
            LOG_ERROR(TAG_SENSOR, SENSOR_MOTION, "postModLoad failed rc=%d\n", (INT32)status);
        }
        __atomic_store_n(&gStartState, kStartFailed, __ATOMIC_RELEASE);
        return FALSE;
    }

    OSDictionary *matching = IOService::serviceMatching("IOHIDResource");
    IOService *resource = matching != nullptr ? IOService::waitForMatchingService(matching, kResourceWaitNs)
                                              : nullptr;
    OSSafeReleaseNULL(matching);
    if (resource == nullptr) {
        LOG_ERROR(TAG_SENSOR, SENSOR_MOTION, "no IOHIDResource service; sensor HID not created\n");
        __atomic_store_n(&gStartState, kStartFailed, __ATOMIC_RELEASE);
        return FALSE;
    }

    /* Create exactly the devices the mask asked for, in kind order: the three motion instances first
     * (so a build with only DAGU_SENS_MOTION behaves bit-for-bit like v12h), then compass,
     * temperature, and the ambient-light host last. */
    UINT32 requested = 0;
    UINT32 up = 0;
    for (UINT32 index = 0; index < kKinds; index++) {
        /* One rule for all six: the mask bit selects the kind, and the temperature kind has the
         * extra name gate. */
        const BOOL wanted = ((mask & kKindMask[index]) != 0u) &&
                            ((index != kKindTemp) || wantTemp);
        if (!wanted) continue;
        requested = requested + 1u;
        if (createDevice(resource, index)) up = up + 1u;
    }
    /* The devices are attached to the resource, so their references keep it alive; the probe's
     * temporary reference is not needed past this point (the digitizer does the same). */
    OSSafeReleaseNULL(resource);

    gDevicesUp = up;
    if (up == 0u) {
        LOG_ERROR(TAG_SENSOR, SENSOR_MOTION, "no sensor HID device started\n");
        __atomic_store_n(&gStartState, kStartFailed, __ATOMIC_RELEASE);
        return FALSE;
    }
    if (up < requested) {
        LOG_WARN(TAG_SENSOR, SENSOR_MOTION, "only %u of %u requested sensor HID devices started\n", up,
                 requested);
    }
    LOG_INFO(TAG_SENSOR, SENSOR_MOTION, "up: %u/%u devices mask=0x%x orient=%s ts=%u enabled=%u\n", up,
             requested, (UINT32)mask, dagu_motion_orient_name(gOrient), (UINT32)gTsMode,
             (UINT32)gEnabled);
    __atomic_store_n(&gStartState, kStartUp, __ATOMIC_RELEASE);
    return TRUE;
}

extern "C" VOID dagu_sensor_hid_tick(VOID)
{
    if (__atomic_load_n(&gStartState, __ATOMIC_ACQUIRE) != kStartUp) return;

    /* The sink-wide service counter: one unit per 40 ms probe tick. It advances even while the motion
     * stream is switched off, because the compass/temperature heartbeats are not motion state. */
    const UINT32 tick = gTicks + 1u;
    gTicks = tick;

    for (UINT32 index = 0; index < kKinds; index++) refreshStamp(index);

    /* `sensor.motion off` silences the motion stream only; the S1-A channels have their own mask bit
     * and their own `sensor.src <kind> off` arbitration. */
    if (gEnabled) {
        sendAxisReports();
        sendOrientationReport();
    }
    sendCompassReport();
    sendTempReport();
    sendAlsEvent();

    if ((tick % kStreamLogTicks) == 0u) {
        LOG_VERBOSE(TAG_SENSOR, SENSOR_MOTION,
                    "stream ticks=%u reports=%u errors=%u orientReports=%u orient=%s\n", tick, gReports,
                    gErrors, gTsInjected, dagu_motion_orient_name(gOrient));
    }
}

extern "C" VOID dagu_sensor_motion_set_orient(UINT8 orient)
{
    if (orient >= (UINT8)kOrients) {
        LOG_WARN(TAG_SENSOR, SENSOR_MOTION, "orient %u out of range 0..%u; ignored\n", (UINT32)orient,
                 kOrients - 1u);
        return;
    }
    gOrient = orient;
    /* The orientation-derived vector and a literal triple describe the same thing; choosing an
     * orientation is how the bench leaves the raw mode behind. The version bump is what makes the next
     * tick send this one immediately instead of waiting. */
    gRawOverride = FALSE;
    gOrientVersion = gOrientVersion + 1u;
    /* S3-2 Wave 1B: keep the hysteresis machine on the same bucket the console just chose, so a
     * later live sample measures drift from what the operator actually asked for -- and a pending
     * run toward some other direction is cancelled rather than committed on the next sample. */
    gOrientHyst.current = orient;
    gOrientHyst.pending = orient;
    gOrientHyst.count = 0u;
    const DaguMotionVec3 vector = dagu_motion_gravity_for_orient(orient);
    LOG_DEBUG(TAG_SENSOR, SENSOR_MOTION, "orient=%s gravity=(%d,%d,%d)\n", dagu_motion_orient_name(orient),
             (INT32)vector.x, (INT32)vector.y, (INT32)vector.z);
}

extern "C" VOID dagu_sensor_motion_set_raw(INT16 x, INT16 y, INT16 z)
{
    gRawX = x;
    gRawY = y;
    gRawZ = z;
    gRawOverride = TRUE;
    gOrientVersion = gOrientVersion + 1u;
    LOG_DEBUG(TAG_SENSOR, SENSOR_MOTION, "raw triple=(%d,%d,%d)\n", (INT32)x, (INT32)y, (INT32)z);
}

extern "C" VOID dagu_sensor_motion_set_enabled(BOOL enabled)
{
    gEnabled = enabled ? TRUE : FALSE;
    LOG_DEBUG(TAG_SENSOR, SENSOR_MOTION, "reporting %s\n", gEnabled ? "enabled" : "disabled");
}

extern "C" VOID dagu_sensor_motion_set_ts_mode(UINT8 tsMode)
{
    gTsMode = tsMode;
    const UINT32 usage = dagu_motion_ts_usage_for_mode(tsMode);
    if (usage == DAGU_MOTION_TS_USAGE_NONE) {
        LOG_DEBUG(TAG_SENSOR, SENSOR_MOTION, "timestamp off (mode %u)\n", (UINT32)tsMode);
    } else {
        LOG_DEBUG(TAG_SENSOR, SENSOR_MOTION, "timestamp mode %u -> page 0x%x usage %u\n", (UINT32)tsMode,
                 DAGU_MOTION_TS_USAGE_PAGE, usage);
    }
}

extern "C" BOOL dagu_sensor_motion_get_status(DaguMotionStatus *out)
{
    if (out == nullptr) return FALSE;
    /* Only a start attempt can answer: with no probe at all there is no row to print, which is what
     * keeps `sensor.status` from showing a device that was never asked for. */
    const UINT32 state = __atomic_load_n(&gStartState, __ATOMIC_ACQUIRE);
    if (state == kStartNone) return FALSE;

    BOOL stamped = FALSE;
    UINT32 devices = 0;
    for (UINT32 index = 0; index < kMotionKinds; index++) {
        if (gHid[index].stamped) stamped = TRUE;
        if (gHid[index].device != nullptr) devices = devices + 1u;
    }

    out->enabled = gEnabled;
    out->stamped = stamped;
    out->orient = gOrient;
    out->tsMode = gTsMode;
    out->gx = gLastX;
    out->gy = gLastY;
    out->gz = gLastZ;
    out->reports = gReports;
    out->errors = gErrors;
    out->tsInjected = gTsInjected;
    /* Device count, mask and tick are not part of the frozen status contract; the debug line carries
     * them so a partially started bring-up is visible without a second console command. */
    LOG_VERBOSE(TAG_SENSOR, SENSOR_MOTION, "status: devices=%u/%u mask=0x%x orientSent=%u ticks=%u\n",
                devices, gDevicesUp, gRequestedMask, (UINT32)gHid[kKindOrientation].orientSent,
                gTicks);
    return TRUE;
}

extern "C" BOOL dagu_sensor_als_get_status(DaguAlsHidStatus *out)
{
    if (out == nullptr) return FALSE;
    /* Same contract as the motion status: before the first start attempt there is no row to print,
     * so `sensor.status` does not claim an ALS host the boot never asked for. */
    const UINT32 state = __atomic_load_n(&gStartState, __ATOMIC_ACQUIRE);
    if (state == kStartNone) return FALSE;

    *out = gAlsStatus;
    return TRUE;
}

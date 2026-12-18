/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Sensors sink: the pure part of the S1-A Compass/Temperature and S1-B Ambient Light surfaces.
 *
 * The sink (`sink/DaguSensorHidSink.cpp`) owns the IOHIDDevice instances and nothing else;
 * everything that has to be exactly right about the two new report surfaces is decided here,
 * so the host test drives the same bytes the kernel sends:
 *
 *   - the shared Keyboard-First descriptor head. The in-kernel IOHIDEventDriver on this board
 *     only matches IOHIDInterface for (0x01,0x06/0x07), (0x0b,0x01), (0x0c,0x01) and
 *     (0xff0c,0x03); the (0x20,...) sensor personalities live in the SafeBoot variant that is
 *     not in dagu's prelink root. So every sensor collection is appended *after* the same
 *     Keyboard (Report 1) + Consumer (Report 2) head the digitizer and the motion devices use,
 *     and the sensor identity is stamped onto the matched event driver as an IORegistry
 *     property pair. Byte for byte identical to the head v12h ships.
 *
 *   - the Compass descriptor (21H461 `0xfffffff005af3a24`): page 0x20 usage 0x8b, Report ID 3,
 *     three INT16 axes 0x0485/0x0486/0x0487, Unit Exponent -1. One count is 0.1 uT, so the
 *     sample unit (milli-microtesla = nanotesla) is divided by 100 and saturated to
 *     +-32767 counts = +-3276.7 uT -- far beyond any field a bench or a magnet produces,
 *     which is the point: saturation must never wrap to the opposite direction.
 *
 *   - the Temperature descriptor (21H461 `0xfffffff005af3b40`): page 0x20 usage 0x33, Report
 *     ID 3, one INT16 0x0434, Unit Exponent -2. One count is 0.01 C, so milli-degree Celsius
 *     is divided by 10 *after* clamping to the LSM6DSO/TSENS-shaped -40.00..+125.00 C, which
 *     is what keeps 32.7 C (3270 counts, fine) from ever becoming the 16-bit overflow that a
 *     raw milli-Celsius report would hit at 32.767 C.
 *
 *   - the J120AP thermal-monitor red line. This board lies to iPadOS about being a J120AP, whose
 *     `/System/Library/ThermalMonitor/J120AP-Info.plist` has 43 thermal zones and whose `heavy`
 *     mitigation sets dtBacklight = 0 (a black screen). Any HID temperature service whose
 *     Product name collides with a factory zone name can be adopted by that policy, so every
 *     dagu temperature service must be named "Dagu ..." and must not contain a factory token.
 *     dagu_sensor_temp_name_is_safe() is that rule, in one place, and the sink refuses to
 *     publish a device whose name fails it.
 *
 *   - the ambient-light host (S1-B). 21H461's CoreBrightness resolves an ALS service through the
 *     Apple sensor page pair (0x20, 0x41) plus Built-In = true and consumes a type-12
 *     (kIOHIDEventTypeAmbientLightSensor) event; it never reads a HID input report. So what is pure
 *     and testable here is the identity -- the pair, the Keyboard-First host descriptor and an
 *     integer-lux clamp that must not be shifted -- while the event itself is dispatched by the
 *     sink through the audited original function.
 *
 * No IOKit, no MMIO, no floating point: this header is C++ over "types.h" + the frozen hub
 * sample ABI only, so a host test compiles exactly what the kernel links.
 */
#ifndef DAGU_SENSOR_HID_CORE_H
#define DAGU_SENSOR_HID_CORE_H

#include "types.h"
#include "DaguSensorTypes.h"

/* ---- the shared descriptor head (identical to the proven v12h motion head) ---- */

/* Report 1 (Keyboard 0x01/0x06) + Report 2 (Consumer 0x0c/0x01): the head that makes the
 * in-kernel IOHIDEventDriver personality match IOHIDInterface directly instead of falling
 * through to the DriverKit AppleUserHIDDrivers dext (which times out on this board). */
#define DAGU_SENSOR_HID_KEYBOARD_FIRST                                             \
    0x05, 0x01, 0x09, 0x06, 0xa1, 0x01, 0x85, 0x01,                                \
    0x05, 0x07, 0x19, 0xe0, 0x29, 0xe7, 0x15, 0x00, 0x25, 0x01,                    \
    0x75, 0x01, 0x95, 0x08, 0x81, 0x02,                                            \
    0x75, 0x08, 0x95, 0x01, 0x81, 0x03,                                            \
    0x19, 0x00, 0x29, 0x65, 0x15, 0x00, 0x25, 0x65,                                \
    0x75, 0x08, 0x95, 0x06, 0x81, 0x00,                                            \
    0x85, 0x02, 0x05, 0x0c, 0x09, 0x40, 0x09, 0x30, 0x09, 0xe9, 0x09, 0xea,        \
    0x15, 0x00, 0x25, 0x01,                                                        \
    0x75, 0x01, 0x95, 0x04, 0x81, 0x02,                                            \
    0x75, 0x04, 0x95, 0x01, 0x81, 0x03, 0xc0

/* 73 = the head's own byte count, spelled out because the sink's INFO line prints the whole
 * descriptor length and the host test pins head + tail == descriptor. */
#define DAGU_SENSOR_HID_KEYBOARD_FIRST_BYTES ((UINT32)73u)

/* ---- shared identities ---------------------------------------------------- */

/* The sensor collection of every sink device is Report ID 3 (the motion axis reports already
 * use it; a second report ID would need its own collection and its own consumer). */
#define DAGU_SENSOR_HID_REPORT_ID_SENSOR ((UINT8)3u)

#define DAGU_SENSOR_HID_USAGE_PAGE_SENSORS ((UINT32)0x20u)
#define DAGU_SENSOR_HID_USAGE_COMPASS ((UINT32)0x8bu)
#define DAGU_SENSOR_HID_USAGE_TEMP ((UINT32)0x33u)

/* ---- compass -------------------------------------------------------------- */

#define DAGU_SENSOR_COMPASS_USAGE_X ((UINT32)0x0485u) /* Magnetic Flux X */
#define DAGU_SENSOR_COMPASS_USAGE_Y ((UINT32)0x0486u) /* Magnetic Flux Y */
#define DAGU_SENSOR_COMPASS_USAGE_Z ((UINT32)0x0487u) /* Magnetic Flux Z */

/* Unit Exponent -1: one count is 10^-1 of the sample unit (microtesla), i.e. 0.1 uT. */
#define DAGU_SENSOR_COMPASS_EXPONENT (-1)
/* 1 count == 100 nT == 0.1 uT. The sample ABI stores nT, so this is the divisor. */
#define DAGU_SENSOR_COMPASS_NANO_PER_COUNT ((INT32)100)
/* Saturated count range: +-3276.7 uT. Symmetric because a wrapped field vector is not a
 * smaller field, it is a vector pointing the wrong way. */
#define DAGU_SENSOR_COMPASS_COUNTS_MAX ((INT32)32767)
#define DAGU_SENSOR_COMPASS_COUNTS_MIN ((INT32)-32767)

/* 1 byte Report ID + 3 x INT16 little-endian. */
#define DAGU_SENSOR_COMPASS_REPORT_BYTES ((UINT32)7u)

#define DAGU_SENSOR_COMPASS_PRODUCT "Dagu Compass"
#define DAGU_SENSOR_COMPASS_BEHAVIOR "Compass"

/* ---- temperature ---------------------------------------------------------- */

#define DAGU_SENSOR_TEMP_USAGE ((UINT32)0x0434u) /* Environmental Temperature */

/* Unit Exponent -2: one count is 10^-2 C, i.e. 0.01 C. */
#define DAGU_SENSOR_TEMP_EXPONENT (-2)
/* 1 count == 10 mC. */
#define DAGU_SENSOR_TEMP_MILLI_PER_COUNT ((INT32)10)
/* The published range, both as milli-Celsius (-40.00 .. +125.00 C, the datasheet shape the hub
 * already clamps to) and as counts (-4000 .. +12500). The count bound is the one that keeps
 * the INT16 report from overflowing: a raw 327.67 C would read as -327.68 C. */
#define DAGU_SENSOR_TEMP_MILLI_MIN ((INT32)-40000)
#define DAGU_SENSOR_TEMP_MILLI_MAX ((INT32)125000)
#define DAGU_SENSOR_TEMP_COUNTS_MIN ((INT32)-4000)
#define DAGU_SENSOR_TEMP_COUNTS_MAX ((INT32)12500)

/* 1 byte Report ID + 1 x INT16 little-endian. */
#define DAGU_SENSOR_TEMP_REPORT_BYTES ((UINT32)3u)

/* The one name a dagu temperature HID service may ever carry (see the header comment). */
#define DAGU_SENSOR_TEMP_PRODUCT "Dagu SoC Temp"
#define DAGU_SENSOR_TEMP_BEHAVIOR "Temperature"

/* ---- ambient light sensor (the S1-B CoreBrightness bridge) ----------------- */

/* The two pairs 21H461's auto-brightness stack resolves an ambient-light service through, and a
 * correction to the earlier reading of that audit: (0x20, 0x41) alone is not enough.
 *
 *   - (0x20, 0x41) is the Apple sensor-page ALS usage. The colour side uses it (CBColorModuleiOS,
 *     the TrueTone path), which is why earlier revisions stamped exactly that pair and saw the
 *     service appear.
 *   - (0xFF00, 0x04) is the pair the real auto-brightness consumers *hard-require*.
 *     CBABModuleiOS, CBRearALSModule and AABC::registerService each gate on Built-In ==
 *     kCFBooleanTrue and IOHIDServiceClientConformsTo(service, 0xFF00, 0x04). A service that only
 *     carries (0x20, 0x41) is therefore invisible to them, and disp.bl.level never follows the lux
 *     value we dispatch.
 *
 * Both pairs must be in the device's DeviceUsagePairs *before* registration. That array is built by
 * IOHIDDevice::start() from the report descriptor's top-level collections, and
 * IOHIDEventDriver::registerService() reads it when -[BLControl startHIDSystemClient]'s
 * IOHIDEventSystemClientSetMatchingMultiple dictionary is evaluated. Stamping the property 40 ms
 * later (refreshStamp) cannot retrigger that match -- the second root cause -- so both pairs are
 * declared in the descriptor below as top-level collections instead of being patched in afterwards.
 *
 * Transport and LocationID are not consulted. The lux value itself does not travel through a HID
 * report: it is handed to the audited original dispatcher
 * (IOHIDEventService::dispatchAmbientLightSensorEvent), which builds the
 * kIOHIDEventTypeAmbientLightSensor (12) event and delivers it to those plugins. */
#define DAGU_HID_USAGE_PAGE_SENSOR ((UINT32)0x20u)
#define DAGU_HID_USAGE_ALS ((UINT32)0x41u)

/* The pair the auto-brightness consumers (CBABModuleiOS / CBRearALSModule / AABC) require. */
#define DAGU_HID_USAGE_PAGE_APPLE_VENDOR ((UINT32)0xff00u)
#define DAGU_HID_USAGE_ALS_VENDOR ((UINT32)0x04u)

/* The published range: DaguAlsSample.lux is 0..100000 integer lux, the same range the hub clamps
 * to. */
#define DAGU_SENSOR_ALS_LUX_MAX ((UINT32)100000u)

/* The ALS service name. It deliberately contains "Ambient", a word the temperature-name red line
 * above rejects: that rule exists for the J120AP thermal monitor, which adopts its zone names
 * through HID *temperature* services (0x20/0x33). This device is (0x20, 0x41) and is never offered
 * to that policy, so the accurate name wins over a collision that cannot happen. */
#define DAGU_SENSOR_ALS_PRODUCT "Dagu Ambient Light"

/* ---- descriptors ---------------------------------------------------------- */

/* Compass: Keyboard-First head + (0x20/0x8b) collection, Report ID 3, three 16-bit axes.
 *
 * Logical and Physical both span -32768..32767 with Unit Exponent -1, exactly the shape the
 * proven motion axis tail uses: IOHIDEventDriver turns the report into a value with
 * getScaledFixedValue(kIOHIDValueScaleTypeExponent), which applies the exponent and nothing
 * else. Declaring a Physical range with exponent 0 instead would publish every field 10x too
 * large -- the same class of bug the accel's -3 exponent exists to prevent. */
const UINT8 kDaguSensorCompassDescriptor[] = {
    DAGU_SENSOR_HID_KEYBOARD_FIRST,
    0x05, 0x20,                          /* Usage Page (Sensors, 0x20) */
    0x09, 0x8b,                          /* Usage (0x8b Compass) */
    0xa1, 0x01,                          /* Collection (Application) */
    0x85, 0x03,                          /* Report ID 3 */
    0x0a, 0x85, 0x04,                    /* Usage 0x0485 Magnetic Flux X */
    0x0a, 0x86, 0x04,                    /* Usage 0x0486 Magnetic Flux Y */
    0x0a, 0x87, 0x04,                    /* Usage 0x0487 Magnetic Flux Z */
    0x16, 0x00, 0x80,                    /* Logical Minimum -32768 */
    0x26, 0xff, 0x7f,                    /* Logical Maximum 32767 */
    0x36, 0x00, 0x80,                    /* Physical Minimum -32768 (0.1 uT) */
    0x46, 0xff, 0x7f,                    /* Physical Maximum 32767 (0.1 uT) */
    0x55, 0x0f,                          /* Unit Exponent -1 */
    0x75, 0x10,                          /* Report Size 16 */
    0x95, 0x03,                          /* Report Count 3 */
    0x81, 0x02,                          /* Input (Data, Variable, Absolute) */
    0xc0                                 /* End Collection */
};

/* Temperature: Keyboard-First head + (0x20/0x33) collection, Report ID 3, one 16-bit field in
 * hundredths of a degree Celsius (Unit Exponent -2). Usage 0x0434 is Environmental Temperature,
 * the field IOHIDEventDriver maps to kIOHIDEventTypeTemperature. */
const UINT8 kDaguSensorTempDescriptor[] = {
    DAGU_SENSOR_HID_KEYBOARD_FIRST,
    0x05, 0x20,                          /* Usage Page (Sensors, 0x20) */
    0x09, 0x33,                          /* Usage (0x33 Environmental Temperature) */
    0xa1, 0x01,                          /* Collection (Application) */
    0x85, 0x03,                          /* Report ID 3 */
    0x0a, 0x34, 0x04,                    /* Usage 0x0434 */
    0x16, 0x00, 0x80,                    /* Logical Minimum -32768 */
    0x26, 0xff, 0x7f,                    /* Logical Maximum 32767 */
    0x36, 0x00, 0x80,                    /* Physical Minimum -32768 (0.01 C) */
    0x46, 0xff, 0x7f,                    /* Physical Maximum 32767 (0.01 C) */
    0x55, 0x0e,                          /* Unit Exponent -2 */
    0x75, 0x10,                          /* Report Size 16 */
    0x95, 0x01,                          /* Report Count 1 */
    0x81, 0x02,                          /* Input (Data, Variable, Absolute) */
    0xc0                                 /* End Collection */
};

/* Ambient light: Keyboard-First head + *two* top-level Application collections.
 *
 *   1. (0xFF00, 0x04) Report ID 3 -- what CBABModuleiOS / CBRearALSModule / AABC match on;
 *   2. (0x20, 0x41)   Report ID 4 -- the Apple sensor-page ALS identity the colour module and the
 *                                    rest of the sensor stack read.
 *
 * Why both, and why here rather than in refreshStamp(): see the pair comment above. IOHIDDevice::
 * start() turns every top-level collection into a DeviceUsagePairs entry before
 * IOHIDEventDriver::registerService() runs, so both pairs are already in the array the BLControl
 * match is evaluated against -- no 40 ms race, no vtable surgery.
 *
 * Neither collection is ever sent an input report. Each field is one 8-bit placeholder input
 * (0..255 lux, unit exponent 0, so no exponent item at all): a legal, readable HID surface, which
 * is all this descriptor has to be. The lux value travels as a type-12 event through the audited
 * original dispatcher, never through this report. */
const UINT8 kDaguSensorAlsDescriptor[] = {
    DAGU_SENSOR_HID_KEYBOARD_FIRST,
    0x06, 0x00, 0xff,                    /* Usage Page (AppleVendor, 0xFF00) */
    0x09, 0x04,                          /* Usage (0x04: the auto-brightness ALS usage) */
    0xa1, 0x01,                          /* Collection (Application) */
    0x85, 0x03,                          /*   Report ID 3 */
    0x09, 0x04,                          /*   Usage 0x04: the placeholder illuminance field */
    0x15, 0x00,                          /*   Logical Minimum 0 */
    0x26, 0xff, 0x00,                    /*   Logical Maximum 255 (lux, exponent 0) */
    0x75, 0x08,                          /*   Report Size 8 */
    0x95, 0x01,                          /*   Report Count 1 */
    0x81, 0x02,                          /*   Input (Data, Variable, Absolute) */
    0xc0,                                /* End Collection */
    0x05, 0x20,                          /* Usage Page (Sensors, 0x20) */
    0x09, 0x41,                          /* Usage (0x41 Ambient Light Sensor) */
    0xa1, 0x01,                          /* Collection (Application) */
    0x85, 0x04,                          /*   Report ID 4 */
    0x09, 0x41,                          /*   Usage 0x41: the placeholder illuminance field */
    0x15, 0x00,                          /*   Logical Minimum 0 */
    0x26, 0xff, 0x00,                    /*   Logical Maximum 255 (lux, exponent 0) */
    0x75, 0x08,                          /*   Report Size 8 */
    0x95, 0x01,                          /*   Report Count 1 */
    0x81, 0x02,                          /*   Input (Data, Variable, Absolute) */
    0xc0                                 /* End Collection */
};

/* The descriptor and its length, for the sink's descriptor table. Two accessors because the table
 * is a static initialiser (sizeof, not a call) while the host test reads the bytes through the
 * function: both name the same array, so they cannot drift. */
static inline const UINT8 *dagu_sensor_als_descriptor(VOID)
{
    return kDaguSensorAlsDescriptor;
}

static inline UINT32 dagu_sensor_als_descriptor_bytes(VOID)
{
    return (UINT32)sizeof kDaguSensorAlsDescriptor;
}

/* ---- scaling -------------------------------------------------------------- */

/* Clamp in the wide type, cast once: never cast first and clamp after, or INT32_MIN would
 * already have wrapped to 0 on the way into the report. */
static inline INT32 dagu_sensor_clamp_counts(INT32 value, INT32 low, INT32 high)
{
    if (value < low) {
        return low;
    }
    if (value > high) {
        return high;
    }
    return value;
}

/* milli-microtesla (nanotesla) -> compass counts (0.1 uT), saturated. */
static inline INT16 dagu_sensor_compass_counts(INT32 milliUT)
{
    const INT32 counts = milliUT / DAGU_SENSOR_COMPASS_NANO_PER_COUNT;
    return (INT16)dagu_sensor_clamp_counts(counts, DAGU_SENSOR_COMPASS_COUNTS_MIN,
                                           DAGU_SENSOR_COMPASS_COUNTS_MAX);
}

/* milli-degree Celsius -> temperature counts (0.01 C), clamped to -40.00..+125.00 C. The
 * milli-Celsius clamp happens first so the published value is the documented range rather
 * than "whatever fitted in 16 bits", and the count clamp is a second, cheap invariant. */
static inline INT16 dagu_sensor_temp_counts(INT32 milliC)
{
    const INT32 bounded = dagu_sensor_clamp_counts(milliC, DAGU_SENSOR_TEMP_MILLI_MIN,
                                                   DAGU_SENSOR_TEMP_MILLI_MAX);
    const INT32 counts = bounded / DAGU_SENSOR_TEMP_MILLI_PER_COUNT;
    return (INT16)dagu_sensor_clamp_counts(counts, DAGU_SENSOR_TEMP_COUNTS_MIN,
                                           DAGU_SENSOR_TEMP_COUNTS_MAX);
}

/* Integer lux, clamped to the range the hub publishes.
 *
 * There is deliberately no shift here. The audited original dispatcher
 * (IOHIDEventService::dispatchAmbientLightSensorEvent, 21H461 0xfffffff005b036c8) stores its w2
 * argument straight into the event payload as an integer lux (0xfffffff005b006bc, _data+0x10), so a
 * "<< 16" fixed-point value would reach CoreBrightness 65536x too bright. */
static inline UINT32 dagu_sensor_als_clamp_lux(UINT32 lux)
{
    return (lux > DAGU_SENSOR_ALS_LUX_MAX) ? DAGU_SENSOR_ALS_LUX_MAX : lux;
}

/* The two channel counts the dispatcher takes after the level.
 *
 * A collector with no raw channels leaves rawCh[0] / rawCh[1] zero (the seeded simulation does
 * exactly that), and a consumer that reads "all channels zero" as an invalid frame would then drop
 * a perfectly good lux reading. So a zero channel is replaced by a placeholder derived from the
 * level itself:
 *   ch0 = lux                  the total illuminance, the natural first channel
 *   ch1 = lux / 4 + 1          a quarter of it, never zero while there is light
 * A real raw value always wins, and a genuinely dark frame (lux 0, no raw channels) stays 0/0:
 * inventing light in the dark is worse than a frame an over-strict consumer ignores. */
static inline VOID dagu_sensor_als_default_channels(UINT32 lux, UINT32 rawCh[4], UINT32 *ch0,
                                                    UINT32 *ch1)
{
    const UINT32 level = dagu_sensor_als_clamp_lux(lux);
    const UINT32 raw0 = (rawCh != nullptr) ? rawCh[0] : 0u;
    const UINT32 raw1 = (rawCh != nullptr) ? rawCh[1] : 0u;

    if (ch0 != nullptr) {
        *ch0 = (raw0 != 0u) ? raw0 : level;
    }
    if (ch1 != nullptr) {
        *ch1 = (raw1 != 0u) ? raw1 : ((level / 4u) + ((level != 0u) ? 1u : 0u));
    }
}

/* ---- report packing ------------------------------------------------------- */

/* [reportId, x_lo, x_hi, y_lo, y_hi, z_lo, z_hi], little-endian two's complement per axis.
 * The shifts run on the UINT16 view so a negative axis is never right-shifted as signed. */
static inline UINT32 dagu_sensor_compass_pack_report(INT32 xMilliUT, INT32 yMilliUT,
                                                     INT32 zMilliUT,
                                                     UINT8 out[DAGU_SENSOR_COMPASS_REPORT_BYTES])
{
    if (out == nullptr) {
        return 0u;
    }

    const UINT16 x = (UINT16)dagu_sensor_compass_counts(xMilliUT);
    const UINT16 y = (UINT16)dagu_sensor_compass_counts(yMilliUT);
    const UINT16 z = (UINT16)dagu_sensor_compass_counts(zMilliUT);

    out[0] = DAGU_SENSOR_HID_REPORT_ID_SENSOR;
    out[1] = (UINT8)(x & 0xffu);
    out[2] = (UINT8)((x >> 8) & 0xffu);
    out[3] = (UINT8)(y & 0xffu);
    out[4] = (UINT8)((y >> 8) & 0xffu);
    out[5] = (UINT8)(z & 0xffu);
    out[6] = (UINT8)((z >> 8) & 0xffu);

    return DAGU_SENSOR_COMPASS_REPORT_BYTES;
}

/* [reportId, t_lo, t_hi]. */
static inline UINT32 dagu_sensor_temp_pack_report(INT32 milliC,
                                                  UINT8 out[DAGU_SENSOR_TEMP_REPORT_BYTES])
{
    if (out == nullptr) {
        return 0u;
    }

    const UINT16 t = (UINT16)dagu_sensor_temp_counts(milliC);

    out[0] = DAGU_SENSOR_HID_REPORT_ID_SENSOR;
    out[1] = (UINT8)(t & 0xffu);
    out[2] = (UINT8)((t >> 8) & 0xffu);

    return DAGU_SENSOR_TEMP_REPORT_BYTES;
}

/* The hub-sample conveniences: the sink reads one sample and hands it straight over, so no
 * caller ever re-derives the field order by hand. */
static inline UINT32 dagu_sensor_compass_pack_sample(const DaguCompassSample &sample,
                                                     UINT8 out[DAGU_SENSOR_COMPASS_REPORT_BYTES])
{
    return dagu_sensor_compass_pack_report(sample.xMilliUT, sample.yMilliUT, sample.zMilliUT,
                                           out);
}

static inline UINT32 dagu_sensor_temp_pack_sample(const DaguTempSample &sample,
                                                  UINT8 out[DAGU_SENSOR_TEMP_REPORT_BYTES])
{
    return dagu_sensor_temp_pack_report(sample.milliC, out);
}

/* ---- cadence -------------------------------------------------------------- */

/* Whether the sink owes the event driver another report for one channel.
 *
 * The hub stamps `seq` on every accepted update, so "(seq, src) changed" is exactly "the value
 * the consumer would read is a different one", and a heartbeat covers the case where nothing
 * changes but a late consumer (locationd / a thermal reader starting after us) still has to see
 * a report. A heartbeat of 0 means "every tick" and is only useful in tests. */
static inline BOOL dagu_sensor_sink_report_due(BOOL haveSent, UINT32 sampleSeq, UINT8 sampleSrc,
                                               UINT32 lastSeq, UINT8 lastSrc,
                                               UINT32 ticksSince, UINT32 heartbeatTicks)
{
    if (!haveSent) {
        return true;
    }
    if (sampleSeq != lastSeq) {
        return true;
    }
    if (sampleSrc != lastSrc) {
        return true;
    }
    return ticksSince >= heartbeatTicks;
}

/* Pure-integer deadbands for idle HID report throttling: suppress resting sensor noise while
 * letting any genuine tilt, turn, heading change, thermal step, or lux step emit on the very
 * next 100 ms sink tick. */
#define DAGU_SENSOR_ACCEL_DEADBAND_MG   ((INT32)25)    /* 0.025 g    */
#define DAGU_SENSOR_GYRO_DEADBAND_MRADS ((INT32)30)    /* ~1.7 deg/s */
#define DAGU_SENSOR_COMPASS_DEADBAND_NT ((INT32)1500)  /* 1.5 uT     */
#define DAGU_SENSOR_TEMP_DEADBAND_MC    ((INT32)500)   /* 0.50 C     */
#define DAGU_SENSOR_ALS_DEADBAND_LUX    ((INT32)1)     /* 1 lux      */

/* Overflow-safe |a - b| >= deadband in 64-bit integer arithmetic. A deadband <= 0 always reports
 * changed (convenient for tests or disabling gating). */
static inline BOOL dagu_sensor_scalar_changed(INT32 cur, INT32 last, INT32 deadband)
{
    if (deadband <= 0) {
        return true;
    }
    const INT64 diff = (INT64)cur - (INT64)last;
    const INT64 mag = (diff < 0) ? -diff : diff;
    return mag >= (INT64)deadband;
}

static inline BOOL dagu_sensor_vec3_changed(INT32 x, INT32 y, INT32 z,
                                            INT32 lastX, INT32 lastY, INT32 lastZ,
                                            INT32 deadband)
{
    return dagu_sensor_scalar_changed(x, lastX, deadband) ||
           dagu_sensor_scalar_changed(y, lastY, deadband) ||
           dagu_sensor_scalar_changed(z, lastZ, deadband);
}

/* Value-gated cadence decision used by all periodic HID channels: emit immediately on first
 * publish, on a source arbitration switch (SIM <-> HW / raw override), when the sample moved
 * past its deadband, or when the idle keepalive heartbeat elapses. */
static inline BOOL dagu_sensor_sink_value_due(BOOL haveSent, UINT8 sampleSrc, UINT8 lastSrc,
                                              BOOL valueChanged, UINT32 ticksSince,
                                              UINT32 heartbeatTicks)
{
    if (!haveSent) {
        return true;
    }
    if (sampleSrc != lastSrc) {
        return true;
    }
    if (valueChanged) {
        return true;
    }
    return ticksSince >= heartbeatTicks;
}

/* ---- the J120AP temperature-name red line --------------------------------- */

/* The factory thermal-zone tokens a dagu temperature service must never carry. Case-insensitive
 * substring match: "PMU tdev0", "PMGR SOC Die Temp Sensor", "ACC Temp Sensor", "gas gauge
 * battery", "Charger tbat", "Ambient", "SoCSkin", "CGCenterSkin", "FrontCameraDie" all contain
 * one of these, and a name that does is refused rather than published. */
static const CHAR8 *const kDaguSensorTempForbidden[] = {
    "PMU",
    "PMGR",
    "ACC",
    "gas gauge",
    "Charger",
    "Ambient",
    "SoCSkin",
    "CGCenterSkin",
    "CameraDie",
};

#define DAGU_SENSOR_TEMP_FORBIDDEN_COUNT \
    ((UINT32)(sizeof kDaguSensorTempForbidden / sizeof kDaguSensorTempForbidden[0]))

static inline CHAR8 dagu_sensor_ascii_lower(CHAR8 c)
{
    return ((c >= 'A') && (c <= 'Z')) ? (CHAR8)(c - 'A' + 'a') : c;
}

/* Case-insensitive substring. An empty needle counts as absent: a token table entry that went
 * empty must not reject every name. */
static inline BOOL dagu_sensor_text_contains_no_case(const CHAR8 *haystack, const CHAR8 *needle)
{
    if ((haystack == nullptr) || (needle == nullptr) || (needle[0] == '\0')) {
        return false;
    }
    for (UINTN i = 0; haystack[i] != '\0'; ++i) {
        UINTN j = 0;
        while ((needle[j] != '\0') && (haystack[i + j] != '\0') &&
               (dagu_sensor_ascii_lower(haystack[i + j]) == dagu_sensor_ascii_lower(needle[j]))) {
            ++j;
        }
        if (needle[j] == '\0') {
            return true;
        }
    }
    return false;
}

/* true only for a name that carries the "Dagu " vendor prefix and no factory thermal token.
 * The prefix is matched case-sensitively on purpose: "dagu SoC Temp" is not the spelling the
 * rest of the tree uses, and a mismatch here is cheap to fix, whereas a name that slips past
 * the thermal monitor is a black screen. */
static inline BOOL dagu_sensor_temp_name_is_safe(const CHAR8 *name)
{
    if (name == nullptr) {
        return false;
    }
    if ((name[0] != 'D') || (name[1] != 'a') || (name[2] != 'g') || (name[3] != 'u') ||
        (name[4] != ' ')) {
        return false;
    }
    for (UINT32 index = 0; index < DAGU_SENSOR_TEMP_FORBIDDEN_COUNT; ++index) {
        if (dagu_sensor_text_contains_no_case(name, kDaguSensorTempForbidden[index])) {
            return false;
        }
    }
    return true;
}

/* What the temperature device must be called; spelled once so a rename cannot miss the check. */
static inline const CHAR8 *dagu_sensor_temp_product_name(VOID)
{
    return DAGU_SENSOR_TEMP_PRODUCT;
}

#endif /* DAGU_SENSOR_HID_CORE_H */

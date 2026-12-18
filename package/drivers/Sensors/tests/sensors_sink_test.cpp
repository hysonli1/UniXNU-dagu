/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host unit test for the S1-A Wave 2 / S1-B sensors sink (Compass, Temperature, Ambient Light).
 *
 * The sink driver itself (sink/DaguSensorHidSink.cpp) is IOKit and cannot be hosted. Everything in
 * it that can be wrong silently lives in sink/DaguSensorHidCore.h -- the two report descriptors, the
 * scale/direction of every axis, the saturation clamps, the report-due cadence rule and the J120AP
 * temperature-name red line -- and that header is what this suite drives:
 *
 *   1. descriptors: the byte-for-byte layout the 21H461 audit pinned (keyboard-first head, 0x20/0x8b
 *      + Report ID 3 + 0x0485..0x0487 + exponent -1 for the compass; 0x20/0x33 + Report ID 3 +
 *      0x0434 + exponent -2 for the temperature), including the traps: a report ID other than 3, an
 *      exponent of the wrong sign, or a physical range with exponent 0 would each publish values
 *      10x off and are asserted against explicitly;
 *   2. packing: little-endian two's complement, negative axes, and saturation at +-32767 counts for
 *      the field and -4000..+12500 counts for temperature -- the bound that stops 32.767 C from
 *      wrapping to -327.68 C;
 *   3. the temperature product name: "Dagu SoC Temp" must pass, every J120AP thermal-zone token must
 *      fail, and the name the sink actually publishes must be the one that passes;
 *   4. the report-due rule (first report / seq change / source change / heartbeat);
 *   5. the real DaguSensorHub.cpp (hosted, -DDAGU_SENSORS_HOSTED) as the data source: the seeded sim
 *      slots, the AUTO->SIM resolution, the seq bumps, HW/SIM/OFF arbitration and the fact that a
 *      channel with no effective source produces no report at all.
 *   6. the S1-B ambient-light identity: the Keyboard-First host descriptor with its (0x20, 0x41)
 *      collection, the integer-lux clamp (no "<< 16" anywhere) and the placeholder channel counts
 *      that keep an all-zero channel set from turning a good lux reading into "no sample".
 *
 * The hub's weak hooks are given strong stand-ins here, exactly like sensors_motion_test.cpp, so the
 * "driver linked" branch of the hub runs. */
#include "DaguMotionCore.h"
#include "DaguSensorHub.h"
#include "DaguSensorHidCore.h"
#include "DaguSensorHidSink.h"
#include <cstdio>

/* ---- stand-ins for the hooks the hub calls but this test does not exercise ---- */

extern "C" VOID dagu_hall_set_override(UINT8 /* mode */)
{
}

extern "C" VOID dagu_sensor_motion_set_orient(UINT8 /* orient */)
{
}

extern "C" VOID dagu_sensor_motion_set_raw(INT16 /* x */, INT16 /* y */, INT16 /* z */)
{
}

extern "C" VOID dagu_sensor_motion_set_enabled(BOOL /* enabled */)
{
}

extern "C" VOID dagu_sensor_motion_set_ts_mode(UINT8 /* tsMode */)
{
}

/* FALSE: this suite never asserts on the motion status line, and an explicit "not answering" keeps
 * the hub from printing it. */
extern "C" BOOL dagu_sensor_motion_get_status(DaguMotionStatus * /* out */)
{
    return false;
}

static int gChecks = 0;
static int gFailures = 0;

#define CHECK(cond)                                                       \
    do {                                                                  \
        ++gChecks;                                                        \
        if (!(cond)) {                                                    \
            std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);   \
            ++gFailures;                                                  \
        }                                                                 \
    } while (0)

/* ---- descriptor helpers --------------------------------------------------- */

static UINT32 ByteAt(const UINT8 *bytes, UINT32 at)
{
    return (UINT32)bytes[at];
}

/* Assert one contiguous descriptor fragment: `len` bytes at `at` must equal `want`. */
static void CheckBytes(const UINT8 *bytes, UINT32 at, const UINT8 *want, UINT32 len,
                       const char *what)
{
    for (UINT32 i = 0; i < len; ++i) {
        if (bytes[at + i] != want[i]) {
            std::printf("FAIL descriptor %s: byte %u is 0x%02x, want 0x%02x\n", what, at + i,
                        (unsigned)bytes[at + i], (unsigned)want[i]);
            ++gFailures;
            return;
        }
    }
}

/* TRUE when the pair `first,second` occurs anywhere in [from, to). Used for the "must not contain"
 * assertions (a wrong exponent is a two-byte item, not an item at a fixed offset). */
static BOOL ContainsPair(const UINT8 *bytes, UINT32 from, UINT32 to, UINT8 first, UINT8 second)
{
    for (UINT32 i = from; (i + 1u) < to; ++i) {
        if ((bytes[i] == first) && (bytes[i + 1u] == second)) {
            return true;
        }
    }
    return false;
}

static void TestCompassDescriptor(void)
{
    const UINT8 *d = kDaguSensorCompassDescriptor;
    const UINT32 head = DAGU_SENSOR_HID_KEYBOARD_FIRST_BYTES;

    /* 73-byte keyboard/consumer head + 38-byte sensor collection. The total is printed by the sink's
     * INFO line, so pinning it here keeps the log honest too. */
    CHECK((UINT32)sizeof(kDaguSensorCompassDescriptor) == (head + 38u));
    CHECK((UINT32)sizeof(kDaguSensorCompassDescriptor) == 111u);

    /* The keyboard-first head: Keyboard (0x01/0x06) with Report ID 1, then Consumer (0x0c/0x01) with
     * Report ID 2, ending with the head's own End Collection. Without this prefix the in-kernel
     * IOHIDEventDriver does not match the interface at all. */
    static const UINT8 kKeyboard[] = {0x05, 0x01, 0x09, 0x06, 0xa1, 0x01, 0x85, 0x01};
    static const UINT8 kConsumer[] = {0x85, 0x02, 0x05, 0x0c, 0x09, 0x40};
    CheckBytes(d, 0u, kKeyboard, (UINT32)sizeof kKeyboard, "head/keyboard");
    CheckBytes(d, 44u, kConsumer, (UINT32)sizeof kConsumer, "head/consumer");
    CHECK(ByteAt(d, head - 1u) == 0xc0u);   /* the head closes its own collection */

    /* The sensor collection: 0x20/0x8b, Report ID 3, three INT16 axes 0x0485..0x0487, Unit Exponent
     * -1 (0x55, 0x0f = 0.1 uT per count). */
    static const UINT8 kUsagePage[] = {0x05, 0x20};
    static const UINT8 kUsage[] = {0x09, 0x8b};
    static const UINT8 kCollection[] = {0xa1, 0x01};
    static const UINT8 kReportId[] = {0x85, 0x03};
    static const UINT8 kAxisX[] = {0x0a, 0x85, 0x04};   /* 0x0485 Magnetic Flux X */
    static const UINT8 kAxisY[] = {0x0a, 0x86, 0x04};   /* 0x0486 Magnetic Flux Y */
    static const UINT8 kAxisZ[] = {0x0a, 0x87, 0x04};   /* 0x0487 Magnetic Flux Z */
    static const UINT8 kLogicalMin[] = {0x16, 0x00, 0x80};
    static const UINT8 kLogicalMax[] = {0x26, 0xff, 0x7f};
    static const UINT8 kPhysicalMin[] = {0x36, 0x00, 0x80};
    static const UINT8 kPhysicalMax[] = {0x46, 0xff, 0x7f};
    static const UINT8 kExponent[] = {0x55, 0x0f};
    static const UINT8 kReportSize[] = {0x75, 0x10};
    static const UINT8 kReportCount[] = {0x95, 0x03};
    static const UINT8 kInput[] = {0x81, 0x02};

    CheckBytes(d, 73u, kUsagePage, 2u, "compass/usage-page");
    CheckBytes(d, 75u, kUsage, 2u, "compass/usage");
    CheckBytes(d, 77u, kCollection, 2u, "compass/collection");
    CheckBytes(d, 79u, kReportId, 2u, "compass/report-id");
    CheckBytes(d, 81u, kAxisX, 3u, "compass/axis-x");
    CheckBytes(d, 84u, kAxisY, 3u, "compass/axis-y");
    CheckBytes(d, 87u, kAxisZ, 3u, "compass/axis-z");
    CheckBytes(d, 90u, kLogicalMin, 3u, "compass/logical-min");
    CheckBytes(d, 93u, kLogicalMax, 3u, "compass/logical-max");
    CheckBytes(d, 96u, kPhysicalMin, 3u, "compass/physical-min");
    CheckBytes(d, 99u, kPhysicalMax, 3u, "compass/physical-max");
    CheckBytes(d, 102u, kExponent, 2u, "compass/exponent");
    CheckBytes(d, 104u, kReportSize, 2u, "compass/report-size");
    CheckBytes(d, 106u, kReportCount, 2u, "compass/report-count");
    CheckBytes(d, 108u, kInput, 2u, "compass/input");
    CHECK(ByteAt(d, 110u) == 0xc0u);        /* the last byte closes the collection */

    /* The traps, spelled as "must not appear": the temperature exponent, and any 16-bit collection
     * that is not the audited one. */
    CHECK(!ContainsPair(d, head, (UINT32)sizeof kDaguSensorCompassDescriptor, 0x55, 0x0e));
    CHECK(ContainsPair(d, head, (UINT32)sizeof kDaguSensorCompassDescriptor, 0x55, 0x0f));
}

static void TestTempDescriptor(void)
{
    const UINT8 *d = kDaguSensorTempDescriptor;
    const UINT32 head = DAGU_SENSOR_HID_KEYBOARD_FIRST_BYTES;

    /* 73-byte head + 32-byte collection. */
    CHECK((UINT32)sizeof(kDaguSensorTempDescriptor) == (head + 32u));
    CHECK((UINT32)sizeof(kDaguSensorTempDescriptor) == 105u);

    /* Same head: one shared keyboard/consumer prefix for every sensor device on this board. */
    static const UINT8 kKeyboard[] = {0x05, 0x01, 0x09, 0x06, 0xa1, 0x01, 0x85, 0x01};
    static const UINT8 kConsumer[] = {0x85, 0x02, 0x05, 0x0c, 0x09, 0x40};
    CheckBytes(d, 0u, kKeyboard, (UINT32)sizeof kKeyboard, "head/keyboard");
    CheckBytes(d, 44u, kConsumer, (UINT32)sizeof kConsumer, "head/consumer");
    CHECK(ByteAt(d, head - 1u) == 0xc0u);

    /* The collection: 0x20/0x33, Report ID 3, one INT16 0x0434, Unit Exponent -2 (0x55, 0x0e =
     * 0.01 C per count). */
    static const UINT8 kUsagePage[] = {0x05, 0x20};
    static const UINT8 kUsage[] = {0x09, 0x33};        /* Environmental Temperature */
    static const UINT8 kCollection[] = {0xa1, 0x01};
    static const UINT8 kReportId[] = {0x85, 0x03};
    static const UINT8 kField[] = {0x0a, 0x34, 0x04};  /* 0x0434 */
    static const UINT8 kLogicalMin[] = {0x16, 0x00, 0x80};
    static const UINT8 kLogicalMax[] = {0x26, 0xff, 0x7f};
    static const UINT8 kPhysicalMin[] = {0x36, 0x00, 0x80};
    static const UINT8 kPhysicalMax[] = {0x46, 0xff, 0x7f};
    static const UINT8 kExponent[] = {0x55, 0x0e};
    static const UINT8 kReportSize[] = {0x75, 0x10};
    static const UINT8 kReportCount[] = {0x95, 0x01};
    static const UINT8 kInput[] = {0x81, 0x02};

    CheckBytes(d, 73u, kUsagePage, 2u, "temp/usage-page");
    CheckBytes(d, 75u, kUsage, 2u, "temp/usage");
    CheckBytes(d, 77u, kCollection, 2u, "temp/collection");
    CheckBytes(d, 79u, kReportId, 2u, "temp/report-id");
    CheckBytes(d, 81u, kField, 3u, "temp/field");
    CheckBytes(d, 84u, kLogicalMin, 3u, "temp/logical-min");
    CheckBytes(d, 87u, kLogicalMax, 3u, "temp/logical-max");
    CheckBytes(d, 90u, kPhysicalMin, 3u, "temp/physical-min");
    CheckBytes(d, 93u, kPhysicalMax, 3u, "temp/physical-max");
    CheckBytes(d, 96u, kExponent, 2u, "temp/exponent");
    CheckBytes(d, 98u, kReportSize, 2u, "temp/report-size");
    CheckBytes(d, 100u, kReportCount, 2u, "temp/report-count");
    CheckBytes(d, 102u, kInput, 2u, "temp/input");
    CHECK(ByteAt(d, 104u) == 0xc0u);

    /* One field, not three: the compass exponent and a three-axis count must not appear. */
    CHECK(!ContainsPair(d, head, (UINT32)sizeof kDaguSensorTempDescriptor, 0x55, 0x0f));
    CHECK(ContainsPair(d, head, (UINT32)sizeof kDaguSensorTempDescriptor, 0x55, 0x0e));
    CHECK(!ContainsPair(d, head, (UINT32)sizeof kDaguSensorTempDescriptor, 0x95, 0x03));

    /* The two descriptors share the head byte for byte (one DAGU_SENSOR_HID_KEYBOARD_FIRST). */
    for (UINT32 i = 0; i < head; ++i) {
        CHECK(kDaguSensorCompassDescriptor[i] == kDaguSensorTempDescriptor[i]);
    }
}

/* ---- the S1-B ambient-light host identity --------------------------------- */

static void TestAlsDescriptor(void)
{
    const UINT8 *d = dagu_sensor_als_descriptor();
    const UINT32 head = DAGU_SENSOR_HID_KEYBOARD_FIRST_BYTES;
    const UINT32 total = (UINT32)sizeof(kDaguSensorAlsDescriptor);

    /* The accessor and the array are the same bytes, and the length accessor agrees with sizeof: the
     * sink's descriptor table is a static initialiser, so a drifting accessor would be a build-time
     * surprise there and a silent mismatch here. */
    CHECK(d == kDaguSensorAlsDescriptor);
    CHECK(dagu_sensor_als_descriptor_bytes() == total);

    /* 73-byte head + two top-level collections: 23 bytes of (0xFF00, 0x04) Report ID 3 and 22 bytes
     * of (0x20, 0x41) Report ID 4. Both collections are what put the two usage pairs into the
     * device's DeviceUsagePairs before IOHIDEventDriver::registerService() runs. */
    CHECK(total == (head + 23u + 22u));
    CHECK(total == 118u);

    /* The keyboard-first head is mandatory: without it the in-kernel IOHIDEventDriver does not match
     * the interface at all, and the host would never become an event service. */
    static const UINT8 kKeyboard[] = {0x05, 0x01, 0x09, 0x06, 0xa1, 0x01, 0x85, 0x01};
    static const UINT8 kConsumer[] = {0x85, 0x02, 0x05, 0x0c, 0x09, 0x40};
    CheckBytes(d, 0u, kKeyboard, (UINT32)sizeof kKeyboard, "als/head-keyboard");
    CheckBytes(d, 44u, kConsumer, (UINT32)sizeof kConsumer, "als/head-consumer");
    CHECK(ByteAt(d, head - 1u) == 0xc0u);

    /* Collection 1 -- (0xFF00, 0x04), Report ID 3: the pair CBABModuleiOS / CBRearALSModule / AABC
     * gate on. Declaring it as a top-level Application collection (not as an IORegistry property) is
     * the whole fix: only the descriptor is parsed early enough to reach those consumers. */
    static const UINT8 k1Page[] = {0x06, 0x00, 0xff};
    static const UINT8 k1Usage[] = {0x09, 0x04};
    static const UINT8 k1Collection[] = {0xa1, 0x01};
    static const UINT8 k1ReportId[] = {0x85, 0x03};
    static const UINT8 k1Field[] = {0x09, 0x04};
    static const UINT8 kLogicalMin[] = {0x15, 0x00};
    static const UINT8 kLogicalMax[] = {0x26, 0xff, 0x00};
    static const UINT8 kReportSize[] = {0x75, 0x08};
    static const UINT8 kReportCount[] = {0x95, 0x01};
    static const UINT8 kInput[] = {0x81, 0x02};

    CheckBytes(d, head + 0u, k1Page, (UINT32)sizeof k1Page, "als/1/page-ff00");
    CheckBytes(d, head + 3u, k1Usage, (UINT32)sizeof k1Usage, "als/1/usage-04");
    CheckBytes(d, head + 5u, k1Collection, (UINT32)sizeof k1Collection, "als/1/collection");
    CheckBytes(d, head + 7u, k1ReportId, (UINT32)sizeof k1ReportId, "als/1/report-id-3");
    CheckBytes(d, head + 9u, k1Field, (UINT32)sizeof k1Field, "als/1/field");
    CheckBytes(d, head + 11u, kLogicalMin, (UINT32)sizeof kLogicalMin, "als/1/logical-min");
    CheckBytes(d, head + 13u, kLogicalMax, (UINT32)sizeof kLogicalMax, "als/1/logical-max");
    CheckBytes(d, head + 16u, kReportSize, (UINT32)sizeof kReportSize, "als/1/report-size");
    CheckBytes(d, head + 18u, kReportCount, (UINT32)sizeof kReportCount, "als/1/report-count");
    CheckBytes(d, head + 20u, kInput, (UINT32)sizeof kInput, "als/1/input");
    CHECK(ByteAt(d, head + 22u) == 0xc0u);

    /* Collection 2 -- (0x20, 0x41), Report ID 4: the Apple sensor-page ambient-light identity the
     * colour module and the rest of the sensor stack read. */
    static const UINT8 k2Page[] = {0x05, 0x20};
    static const UINT8 k2Usage[] = {0x09, 0x41};
    static const UINT8 k2ReportId[] = {0x85, 0x04};

    CheckBytes(d, head + 23u, k2Page, (UINT32)sizeof k2Page, "als/2/page-20");
    CheckBytes(d, head + 25u, k2Usage, (UINT32)sizeof k2Usage, "als/2/usage-41");
    CheckBytes(d, head + 27u, k1Collection, (UINT32)sizeof k1Collection, "als/2/collection");
    CheckBytes(d, head + 29u, k2ReportId, (UINT32)sizeof k2ReportId, "als/2/report-id-4");
    CheckBytes(d, head + 31u, k2Usage, (UINT32)sizeof k2Usage, "als/2/field");
    CheckBytes(d, head + 33u, kLogicalMin, (UINT32)sizeof kLogicalMin, "als/2/logical-min");
    CheckBytes(d, head + 35u, kLogicalMax, (UINT32)sizeof kLogicalMax, "als/2/logical-max");
    CheckBytes(d, head + 38u, kReportSize, (UINT32)sizeof kReportSize, "als/2/report-size");
    CheckBytes(d, head + 40u, kReportCount, (UINT32)sizeof kReportCount, "als/2/report-count");
    CheckBytes(d, head + 42u, kInput, (UINT32)sizeof kInput, "als/2/input");
    CHECK(ByteAt(d, head + 44u) == 0xc0u);

    /* The two identity pairs are the constants the sink stamps, spelled once in the core header. */
    CHECK(DAGU_HID_USAGE_PAGE_SENSOR == 0x20u);
    CHECK(DAGU_HID_USAGE_ALS == 0x41u);
    CHECK(DAGU_HID_USAGE_PAGE_APPLE_VENDOR == 0xff00u);
    CHECK(DAGU_HID_USAGE_ALS_VENDOR == 0x04u);

    /* Exactly the two sensor collections: no other sensors usage, no second Report 3 collection, and
     * no report ID the keyboard/consumer head does not already own (1, 2) other than 3 and 4. */
    CHECK(!ContainsPair(d, head, total, 0x09, 0x8b));
    CHECK(!ContainsPair(d, head, total, 0x09, 0x33));
    CHECK(!ContainsPair(d, head, total, 0x85, 0x05));
    CHECK(ContainsPair(d, head, total, 0x85, 0x03));
    CHECK(ContainsPair(d, head, total, 0x85, 0x04));
    CHECK(ContainsPair(d, head, total, 0x06, 0x00));

    /* No unit exponent item on either placeholder field: lux is the unit, and an exponent would scale
     * every count (the 21H461 desaturation trap the compass asserts against from the other side). */
    CHECK(!ContainsPair(d, head, total, 0x55, 0x00));
    CHECK(!ContainsPair(d, head, total, 0x55, 0x0f));
    CHECK(!ContainsPair(d, head, total, 0x55, 0x0e));

    /* One shared head for every sensor device on this board. */
    for (UINT32 i = 0; i < head; ++i) {
        CHECK(kDaguSensorAlsDescriptor[i] == kDaguSensorCompassDescriptor[i]);
    }
}

/* ---- the S1-B host's status contract -------------------------------------- */

static void TestAlsStatusContract(void)
{
    /* The struct the hub reads is eight UINT32 with no padding and no constructor: POD, because the
     * sink must not add a __mod_init_func slot for it. */
    CHECK(sizeof(DaguAlsHidStatus) == (8u * sizeof(UINT32)));

    /* This suite links the real hub but deliberately not the staged sink object, which is exactly
     * the `dagu-sensors=15` shape: the hub's weak definition has to answer false, and the status
     * line must then carry none of the hid= fields. The declaration is not weak-imported (only the
     * hub's definition is), so a pointer compare would be tautological; the call is the assertion. */
    DaguAlsHidStatus status = {};
    CHECK(!dagu_sensor_als_get_status(&status));
    CHECK(status.dev == 0u);
    CHECK(status.stamped == 0u);
    CHECK(status.pubPairs == 0u);
    CHECK(status.sent == 0u);
    CHECK(!dagu_sensor_als_get_status(nullptr));
}

/* ---- scaling and packing -------------------------------------------------- */

static void TestCompassScale(void)
{
    /* 0.1 uT per count: nT / 100. */
    CHECK(dagu_sensor_compass_counts(0) == 0);
    CHECK(dagu_sensor_compass_counts(25000) == 250);     /* 25 uT */
    CHECK(dagu_sensor_compass_counts(-40000) == -400);
    CHECK(dagu_sensor_compass_counts(99) == 0);          /* truncation, not rounding */
    CHECK(dagu_sensor_compass_counts(3276700) == 32767); /* exactly the top of the range */

    /* Saturation, not wrap: the far side of +-32.767 uT * 100 would flip the direction. */
    CHECK(dagu_sensor_compass_counts(3276800) == 32767);
    CHECK(dagu_sensor_compass_counts(4000000) == 32767);
    CHECK(dagu_sensor_compass_counts(-3276800) == -32767);
    CHECK(dagu_sensor_compass_counts(-4000000) == -32767);
    CHECK(dagu_sensor_compass_counts(2147483647) == 32767);
    CHECK(dagu_sensor_compass_counts((-2147483647 - 1)) == -32767);
}

static void TestTempScale(void)
{
    /* 0.01 C per count: mC / 10, after the -40.00..+125.00 C clamp. */
    CHECK(dagu_sensor_temp_counts(32000) == 3200);       /* 32.000 C */
    CHECK(dagu_sensor_temp_counts(0) == 0);
    CHECK(dagu_sensor_temp_counts(-5000) == -500);
    CHECK(dagu_sensor_temp_counts(125000) == 12500);
    CHECK(dagu_sensor_temp_counts(-40000) == -4000);

    /* The published range is the datasheet range, not the int16 range: 32.767 C is fine, 327.67 C
     * would wrap, and neither can escape the clamp. */
    CHECK(dagu_sensor_temp_counts(32767) == 3276);
    CHECK(dagu_sensor_temp_counts(125001) == 12500);
    CHECK(dagu_sensor_temp_counts(999999) == 12500);
    CHECK(dagu_sensor_temp_counts(-40001) == -4000);
    CHECK(dagu_sensor_temp_counts(-999999) == -4000);
    CHECK(dagu_sensor_temp_counts(2147483647) == 12500);
    CHECK(dagu_sensor_temp_counts((-2147483647 - 1)) == -4000);
}

static void TestAlsLux(void)
{
    /* Integer lux, clamped to the hub's published 0..100000 range. */
    CHECK(DAGU_SENSOR_ALS_LUX_MAX == 100000u);
    CHECK(dagu_sensor_als_clamp_lux(0u) == 0u);
    CHECK(dagu_sensor_als_clamp_lux(1u) == 1u);
    CHECK(dagu_sensor_als_clamp_lux(300u) == 300u);
    CHECK(dagu_sensor_als_clamp_lux(100000u) == 100000u);
    CHECK(dagu_sensor_als_clamp_lux(100001u) == 100000u);
    CHECK(dagu_sensor_als_clamp_lux(0xffffffffu) == 100000u);

    /* The one trap this bridge has: the audited original stores w2 straight into the event payload
     * as an integer lux, so a "16.16 fixed point" value (lux << 16) would arrive 65536x too bright.
     * The clamp must be the identity for any in-range level -- in particular it must NOT scale. */
    CHECK(dagu_sensor_als_clamp_lux(1u) != (1u << 16));
    CHECK(dagu_sensor_als_clamp_lux(300u) != (300u << 16));
    CHECK(dagu_sensor_als_clamp_lux(300u) == 300u);          /* unchanged, not multiplied */
    CHECK(dagu_sensor_als_clamp_lux(50000u) + 1u == 50001u); /* no hidden shift/mask */
}

static void TestAlsChannels(void)
{
    UINT32 ch0 = 0;
    UINT32 ch1 = 0;

    /* Real raw channels always win, whatever the level says. */
    UINT32 raw[4] = {11u, 22u, 33u, 44u};
    dagu_sensor_als_default_channels(300u, raw, &ch0, &ch1);
    CHECK(ch0 == 11u);
    CHECK(ch1 == 22u);

    /* The seeded simulation (and a collector without raw diodes) reports 0/0/0/0. A consumer that
     * reads "all channels zero" as an invalid frame must still see a usable set, so the counts are
     * derived from the level: ch0 = lux, ch1 = lux / 4 + 1. */
    UINT32 none[4] = {0u, 0u, 0u, 0u};
    dagu_sensor_als_default_channels(300u, none, &ch0, &ch1);
    CHECK(ch0 == 300u);
    CHECK(ch1 == 76u);        /* 300 / 4 + 1 */
    CHECK(ch0 != 0u && ch1 != 0u);

    /* Each channel is defaulted on its own: a collector with only channel 0 keeps it and still gets
     * a usable channel 1. */
    UINT32 half[4] = {0u, 500u, 0u, 0u};
    dagu_sensor_als_default_channels(300u, half, &ch0, &ch1);
    CHECK(ch0 == 300u);
    CHECK(ch1 == 500u);

    /* One lux still yields two non-zero counts (integer division alone would make ch1 zero). */
    dagu_sensor_als_default_channels(1u, none, &ch0, &ch1);
    CHECK(ch0 == 1u);
    CHECK(ch1 == 1u);

    /* The level is clamped before it becomes a placeholder, so an out-of-range lux cannot leak. */
    dagu_sensor_als_default_channels(200000u, none, &ch0, &ch1);
    CHECK(ch0 == 100000u);
    CHECK(ch1 == 25001u);

    /* Genuinely dark: with no raw channels the frame stays 0/0. Inventing light in the dark would be
     * worse than a frame an over-strict consumer ignores. */
    dagu_sensor_als_default_channels(0u, none, &ch0, &ch1);
    CHECK(ch0 == 0u);
    CHECK(ch1 == 0u);

    /* A null raw array is "no collector channels", not a fault. */
    dagu_sensor_als_default_channels(300u, nullptr, &ch0, &ch1);
    CHECK(ch0 == 300u);
    CHECK(ch1 == 76u);

    /* Null outputs are ignored rather than dereferenced: the sink only ever asks for both, but the
     * helper must not be a landmine for a future caller. */
    dagu_sensor_als_default_channels(300u, none, nullptr, nullptr);
    dagu_sensor_als_default_channels(300u, nullptr, &ch0, nullptr);
    CHECK(ch0 == 300u);
    dagu_sensor_als_default_channels(300u, nullptr, nullptr, &ch1);
    CHECK(ch1 == 76u);
}

static void TestPack(void)
{
    UINT8 report[DAGU_SENSOR_COMPASS_REPORT_BYTES];

    /* 0 / 25 uT / -40 uT: report ID 3, then little-endian INT16 per axis. */
    CHECK(dagu_sensor_compass_pack_report(0, 25000, -40000, report) ==
          DAGU_SENSOR_COMPASS_REPORT_BYTES);
    CHECK(report[0] == 0x03u);
    CHECK(report[1] == 0x00u && report[2] == 0x00u);     /* x = 0 */
    CHECK(report[3] == 0xfau && report[4] == 0x00u);     /* y = 250 = 0x00fa */
    CHECK(report[5] == 0x70u && report[6] == 0xfeu);     /* z = -400 = 0xfe70 */

    /* Saturation writes the clamp, never a wrapped value. */
    (VOID)dagu_sensor_compass_pack_report(4000000, -4000000, 0, report);
    CHECK(report[1] == 0xffu && report[2] == 0x7fu);     /* +32767 */
    CHECK(report[3] == 0x01u && report[4] == 0x80u);     /* -32767 = 0x8001 */
    CHECK(report[5] == 0x00u && report[6] == 0x00u);

    /* A null buffer is refused rather than dereferenced. */
    CHECK(dagu_sensor_compass_pack_report(0, 0, 0, nullptr) == 0u);

    /* The sample-taking wrapper must produce the same bytes as the field-taking one. */
    DaguCompassSample sample{};
    sample.xMilliUT = 0;
    sample.yMilliUT = 25000;
    sample.zMilliUT = -40000;
    UINT8 viaSample[DAGU_SENSOR_COMPASS_REPORT_BYTES] = {0};
    CHECK(dagu_sensor_compass_pack_sample(sample, viaSample) == DAGU_SENSOR_COMPASS_REPORT_BYTES);
    /* report[] currently holds the saturated values from the call above, so re-pack the clean triple
     * before comparing. */
    (VOID)dagu_sensor_compass_pack_report(0, 25000, -40000, report);
    for (UINT32 i = 0; i < DAGU_SENSOR_COMPASS_REPORT_BYTES; ++i) {
        CHECK(viaSample[i] == report[i]);
    }

    UINT8 temp[DAGU_SENSOR_TEMP_REPORT_BYTES];
    /* 32.000 C -> 3200 counts = 0x0c80. */
    CHECK(dagu_sensor_temp_pack_report(32000, temp) == DAGU_SENSOR_TEMP_REPORT_BYTES);
    CHECK(temp[0] == 0x03u);
    CHECK(temp[1] == 0x80u && temp[2] == 0x0cu);

    /* -5.00 C -> -500 = 0xfe0c; the high byte is 0xfe, i.e. the two's-complement sign. */
    (VOID)dagu_sensor_temp_pack_report(-5000, temp);
    CHECK(temp[1] == 0x0cu && temp[2] == 0xfeu);

    /* Clamped ends: +125.00 C = 12500 = 0x30d4, -40.00 C = -4000 = 0xf060. */
    (VOID)dagu_sensor_temp_pack_report(999999, temp);
    CHECK(temp[1] == 0xd4u && temp[2] == 0x30u);
    (VOID)dagu_sensor_temp_pack_report(-999999, temp);
    CHECK(temp[1] == 0x60u && temp[2] == 0xf0u);

    CHECK(dagu_sensor_temp_pack_report(32000, nullptr) == 0u);

    DaguTempSample tsample{};
    tsample.milliC = 32000;
    UINT8 viaTempSample[DAGU_SENSOR_TEMP_REPORT_BYTES] = {0};
    CHECK(dagu_sensor_temp_pack_sample(tsample, viaTempSample) == DAGU_SENSOR_TEMP_REPORT_BYTES);
    CHECK(viaTempSample[1] == 0x80u && viaTempSample[2] == 0x0cu);
}

/* ---- the J120AP temperature-name red line --------------------------------- */

static void TestTempNameSafety(void)
{
    /* The one name the sink publishes. */
    CHECK(dagu_sensor_temp_product_name() != nullptr);
    CHECK(dagu_sensor_temp_product_name()[0] == 'D');
    CHECK(dagu_sensor_temp_name_is_safe(DAGU_SENSOR_TEMP_PRODUCT));
    CHECK(dagu_sensor_temp_name_is_safe(dagu_sensor_temp_product_name()));

    /* Prefix rule: "Dagu " exactly, case-sensitively. */
    CHECK(!dagu_sensor_temp_name_is_safe(nullptr));
    CHECK(!dagu_sensor_temp_name_is_safe(""));
    CHECK(!dagu_sensor_temp_name_is_safe("D"));
    CHECK(!dagu_sensor_temp_name_is_safe("Dagu"));
    CHECK(!dagu_sensor_temp_name_is_safe("SoC Temp"));
    CHECK(!dagu_sensor_temp_name_is_safe("dagu SoC Temp"));
    CHECK(!dagu_sensor_temp_name_is_safe("DAGU SoC Temp"));
    CHECK(!dagu_sensor_temp_name_is_safe("XDagu SoC Temp"));

    /* Every factory token in the J120AP thermal table, wrapped in a Dagu name: each must be refused
     * (this is the black-screen red line -- `heavy` mitigation sets dtBacklight = 0). */
    static const char *const kBad[] = {
        "Dagu PMU tdev0",
        "Dagu PMU tdev1",
        "Dagu PMU tjunc",
        "Dagu PMGR SOC Die Temp Sensor0",
        "Dagu ACC Temp Sensor",
        "Dagu gas gauge battery",
        "Dagu Charger tbat",
        "Dagu Ambient",
        "Dagu SoCSkin",
        "Dagu CGCenterSkin",
        "Dagu FrontCameraDie",
        "Dagu RearCameraDie",
    };
    for (UINT32 i = 0; i < (UINT32)(sizeof kBad / sizeof kBad[0]); ++i) {
        if (dagu_sensor_temp_name_is_safe(kBad[i])) {
            std::printf("FAIL unsafe name accepted: %s\n", kBad[i]);
            ++gFailures;
        }
    }

    /* Case-insensitive token match: an all-lowercase collision is still a collision. */
    CHECK(!dagu_sensor_temp_name_is_safe("Dagu pmu tdev0"));
    CHECK(!dagu_sensor_temp_name_is_safe("Dagu ambient"));
    CHECK(!dagu_sensor_temp_name_is_safe("Dagu PMU"));
    CHECK(!dagu_sensor_temp_name_is_safe("Dagu xACCx"));
    CHECK(!dagu_sensor_temp_name_is_safe("Dagu pmgr soc"));
    CHECK(!dagu_sensor_temp_name_is_safe("Dagu Gas Gauge"));

    /* Benign dagu names stay publishable. */
    CHECK(dagu_sensor_temp_name_is_safe("Dagu Temp"));
    CHECK(dagu_sensor_temp_name_is_safe("Dagu SoC Temp"));
    CHECK(dagu_sensor_temp_name_is_safe("Dagu Battery Temp"));
    CHECK(dagu_sensor_temp_name_is_safe("Dagu "));
}

/* ---- cadence -------------------------------------------------------------- */

static void TestReportDue(void)
{
    /* First report always goes out. */
    CHECK(dagu_sensor_sink_report_due(false, 7u, 2u, 0u, 0u, 0u, 5u));
    CHECK(dagu_sensor_sink_report_due(false, 1u, 1u, 1u, 1u, 0u, 5u));

    /* Nothing changed and the heartbeat has not elapsed: do not send. */
    CHECK(!dagu_sensor_sink_report_due(true, 7u, 2u, 7u, 2u, 0u, 5u));
    CHECK(!dagu_sensor_sink_report_due(true, 7u, 2u, 7u, 2u, 4u, 5u));

    /* A new accepted sample (seq bump) is a reason even between heartbeats... */
    CHECK(dagu_sensor_sink_report_due(true, 8u, 2u, 7u, 2u, 1u, 5u));
    /* ...and so is a source flip at the same seq (AUTO falling back to another slot). */
    CHECK(dagu_sensor_sink_report_due(true, 7u, 1u, 7u, 2u, 1u, 5u));
    /* The heartbeat fires exactly on its tick. */
    CHECK(dagu_sensor_sink_report_due(true, 7u, 2u, 7u, 2u, 5u, 5u));
    CHECK(dagu_sensor_sink_report_due(true, 7u, 2u, 7u, 2u, 100u, 5u));
    /* A zero heartbeat means every tick (test-only convenience). */
    CHECK(dagu_sensor_sink_report_due(true, 7u, 2u, 7u, 2u, 0u, 0u));
}

static void TestValueDueAndDeadband(void)
{
    /* Scalar deadband: strictly below is suppressed, exact threshold fires (both signs). */
    CHECK(!dagu_sensor_scalar_changed(1000, 1000, DAGU_SENSOR_ACCEL_DEADBAND_MG));
    CHECK(!dagu_sensor_scalar_changed(1024, 1000, DAGU_SENSOR_ACCEL_DEADBAND_MG));
    CHECK(!dagu_sensor_scalar_changed(976, 1000, DAGU_SENSOR_ACCEL_DEADBAND_MG));
    CHECK(dagu_sensor_scalar_changed(1025, 1000, DAGU_SENSOR_ACCEL_DEADBAND_MG));
    CHECK(dagu_sensor_scalar_changed(975, 1000, DAGU_SENSOR_ACCEL_DEADBAND_MG));
    /* Zero/negative deadband disables suppression. */
    CHECK(dagu_sensor_scalar_changed(1000, 1000, 0));
    CHECK(dagu_sensor_scalar_changed(1000, 1000, -5));
    /* INT32 extreme subtraction must not overflow 32-bit signed arithmetic. */
    CHECK(dagu_sensor_scalar_changed(2147483647, -2147483647 - 1, 1000));
    CHECK(dagu_sensor_scalar_changed(-2147483647 - 1, 2147483647, 1000));

    /* Vec3 deadband: any single axis crossing threshold fires; all below suppresses. */
    CHECK(!dagu_sensor_vec3_changed(10, -24, 999, 0, 0, 980, DAGU_SENSOR_ACCEL_DEADBAND_MG));
    CHECK(dagu_sensor_vec3_changed(25, 0, 980, 0, 0, 980, DAGU_SENSOR_ACCEL_DEADBAND_MG));
    CHECK(dagu_sensor_vec3_changed(0, -25, 980, 0, 0, 980, DAGU_SENSOR_ACCEL_DEADBAND_MG));
    CHECK(dagu_sensor_vec3_changed(0, 0, 1005, 0, 0, 980, DAGU_SENSOR_ACCEL_DEADBAND_MG));
    CHECK(!dagu_sensor_vec3_changed(1499, -1499, 0, 0, 0, 0, DAGU_SENSOR_COMPASS_DEADBAND_NT));
    CHECK(dagu_sensor_vec3_changed(0, 0, 1500, 0, 0, 0, DAGU_SENSOR_COMPASS_DEADBAND_NT));

    /* Value-gated cadence: first report always fires, stationary jitter suppresses until heartbeat,
     * movement or source switch fires immediately. */
    CHECK(dagu_sensor_sink_value_due(false, 2u, 2u, false, 0u, 10u));
    CHECK(!dagu_sensor_sink_value_due(true, 2u, 2u, false, 0u, 10u));
    CHECK(!dagu_sensor_sink_value_due(true, 2u, 2u, false, 9u, 10u));
    CHECK(dagu_sensor_sink_value_due(true, 2u, 2u, false, 10u, 10u));
    CHECK(dagu_sensor_sink_value_due(true, 2u, 2u, true, 1u, 10u));
    CHECK(dagu_sensor_sink_value_due(true, 1u, 2u, false, 1u, 10u));
}

/* ---- the hub as the sink's data source ------------------------------------ */

static void TestHubCompassSource(void)
{
    DaguCompassSample sample{};
    DaguSensorActiveSource source = DAGU_ACTIVE_NONE;

    /* The sim slot is seeded by dagu_sensor_hub_init(), and AUTO resolves to it: a boot with no
     * SLPI/compass collector still has something to publish. */
    CHECK(dagu_sensor_hub_get_effective_compass(&sample, &source));
    CHECK(source == DAGU_ACTIVE_SIM);
    CHECK(sample.valid);
    CHECK(sample.xMilliUT == 0);
    CHECK(sample.yMilliUT == 25000);
    CHECK(sample.zMilliUT == -40000);
    const UINT32 seededSeq = sample.seq;

    /* End to end: what the hub answers is exactly the 7-byte report the sink sends. */
    UINT8 report[DAGU_SENSOR_COMPASS_REPORT_BYTES] = {0};
    CHECK(dagu_sensor_compass_pack_sample(sample, report) == DAGU_SENSOR_COMPASS_REPORT_BYTES);
    CHECK(report[0] == 0x03u);
    CHECK(report[1] == 0x00u && report[2] == 0x00u);
    CHECK(report[3] == 0xfau && report[4] == 0x00u);
    CHECK(report[5] == 0x70u && report[6] == 0xfeu);

    /* A console-style injection bumps seq, which is the sink's "the value changed" signal. */
    DaguCompassSample injected{};
    injected.valid = true;
    injected.xMilliUT = 10000;
    injected.yMilliUT = -20000;
    injected.zMilliUT = 30000;
    injected.seq = 1u;                 /* the hub stamps its own counter, this is overwritten */
    dagu_sensor_hub_update_compass_sim(&injected);
    CHECK(dagu_sensor_hub_get_effective_compass(&sample, &source));
    CHECK(sample.seq == (seededSeq + 1u));
    CHECK(sample.xMilliUT == 10000);
    CHECK(dagu_sensor_sink_report_due(true, sample.seq, (UINT8)source, seededSeq,
                                      (UINT8)DAGU_ACTIVE_SIM, 0u, 5u));
    CHECK(dagu_sensor_compass_pack_sample(sample, report) == DAGU_SENSOR_COMPASS_REPORT_BYTES);
    CHECK(report[1] == 0x64u && report[2] == 0x00u);   /* 100 = 0x0064 */
    CHECK(report[3] == 0x38u && report[4] == 0xffu);   /* -200 = 0xff38 */
    CHECK(report[5] == 0x2cu && report[6] == 0x01u);   /* 300 = 0x012c */

    /* `sensor.src mag off`: no effective source, so the sink sends nothing (a FALSE answer zeroes
     * the sample -- a caller can never mistake a stale local for a fresh reading). */
    dagu_sensor_hub_set_source(DAGU_SENSOR_KIND_COMPASS, DAGU_SRC_OFF);
    CHECK(!dagu_sensor_hub_get_effective_compass(&sample, &source));
    CHECK(source == DAGU_ACTIVE_NONE);
    CHECK(sample.xMilliUT == 0 && sample.yMilliUT == 0 && sample.zMilliUT == 0 && sample.seq == 0u);

    /* Forcing HW with no physical slot must not silently fall back to the simulation. */
    dagu_sensor_hub_set_source(DAGU_SENSOR_KIND_COMPASS, DAGU_SRC_HW);
    CHECK(!dagu_sensor_hub_get_effective_compass(&sample, &source));

    /* A physical sample then takes over, with src=HW -- and flipping back to AUTO keeps it. */
    DaguCompassSample hw{};
    hw.valid = true;
    hw.xMilliUT = -5000;
    hw.yMilliUT = 15000;
    hw.zMilliUT = 0;
    dagu_sensor_hub_update_compass_hw(&hw);
    CHECK(dagu_sensor_hub_get_effective_compass(&sample, &source));
    CHECK(source == DAGU_ACTIVE_HW);
    CHECK(sample.xMilliUT == -5000);
    dagu_sensor_hub_set_source(DAGU_SENSOR_KIND_COMPASS, DAGU_SRC_AUTO);
    CHECK(dagu_sensor_hub_get_effective_compass(&sample, &source));
    CHECK(source == DAGU_ACTIVE_HW);
}

static void TestHubTempSource(void)
{
    DaguTempSample sample{};
    DaguSensorActiveSource source = DAGU_ACTIVE_NONE;

    /* Seeded sim slot: 32.000 C, AUTO -> SIM. */
    CHECK(dagu_sensor_hub_get_effective_temp(&sample, &source));
    CHECK(source == DAGU_ACTIVE_SIM);
    CHECK(sample.milliC == 32000);
    const UINT32 seededSeq = sample.seq;

    UINT8 report[DAGU_SENSOR_TEMP_REPORT_BYTES] = {0};
    CHECK(dagu_sensor_temp_pack_sample(sample, report) == DAGU_SENSOR_TEMP_REPORT_BYTES);
    CHECK(report[0] == 0x03u);
    CHECK(report[1] == 0x80u && report[2] == 0x0cu);   /* 3200 = 0x0c80 */

    /* `sensor.temp <mC>`: the sim slot is refreshed and seq bumps. */
    DaguTempSample injected{};
    injected.valid = true;
    injected.milliC = 85000;                            /* 85.000 C */
    dagu_sensor_hub_update_temp_sim(&injected);
    CHECK(dagu_sensor_hub_get_effective_temp(&sample, &source));
    CHECK(sample.seq == (seededSeq + 1u));
    CHECK(sample.milliC == 85000);
    CHECK(dagu_sensor_sink_report_due(true, sample.seq, (UINT8)source, seededSeq,
                                      (UINT8)DAGU_ACTIVE_SIM, 0u, 25u));
    CHECK(dagu_sensor_temp_pack_sample(sample, report) == DAGU_SENSOR_TEMP_REPORT_BYTES);
    CHECK(report[1] == 0x34u && report[2] == 0x21u);   /* 8500 = 0x2134 */

    /* A wild injected value is clamped on the way into the report, so no int16 wrap can reach the
     * event driver even if a collector misbehaves. */
    injected.milliC = 999999;
    dagu_sensor_hub_update_temp_sim(&injected);
    CHECK(dagu_sensor_hub_get_effective_temp(&sample, &source));
    CHECK(dagu_sensor_temp_pack_sample(sample, report) == DAGU_SENSOR_TEMP_REPORT_BYTES);
    CHECK(report[1] == 0xd4u && report[2] == 0x30u);   /* +125.00 C */

    /* Off, and HW-with-no-physical-sample: no report at all. */
    dagu_sensor_hub_set_source(DAGU_SENSOR_KIND_TEMP, DAGU_SRC_OFF);
    CHECK(!dagu_sensor_hub_get_effective_temp(&sample, &source));
    dagu_sensor_hub_set_source(DAGU_SENSOR_KIND_TEMP, DAGU_SRC_HW);
    CHECK(!dagu_sensor_hub_get_effective_temp(&sample, &source));

    /* A physical temperature lands in the hw slot and wins under HW. */
    DaguTempSample hw{};
    hw.valid = true;
    hw.milliC = -5000;                                 /* -5.000 C */
    dagu_sensor_hub_update_temp_hw(&hw);
    CHECK(dagu_sensor_hub_get_effective_temp(&sample, &source));
    CHECK(source == DAGU_ACTIVE_HW);
    CHECK(dagu_sensor_temp_pack_sample(sample, report) == DAGU_SENSOR_TEMP_REPORT_BYTES);
    CHECK(report[1] == 0x0cu && report[2] == 0xfeu);   /* -500 = 0xfe0c */
}

static void TestHubAlsSource(void)
{
    DaguAlsSample sample{};
    DaguSensorActiveSource source = DAGU_ACTIVE_NONE;

    /* Seeded sim slot: 300 lux with no raw channels, AUTO -> SIM. */
    CHECK(dagu_sensor_hub_get_effective_als(&sample, &source));
    CHECK(source == DAGU_ACTIVE_SIM);
    CHECK(sample.valid);
    CHECK(sample.lux == 300u);
    CHECK(sample.rawCh[0] == 0u && sample.rawCh[1] == 0u);
    const UINT32 seededSeq = sample.seq;

    /* End to end: the value the hub answers is exactly what the dispatcher is handed -- integer lux
     * (never lux << 16) plus the two placeholder counts. */
    const UINT32 level = dagu_sensor_als_clamp_lux(sample.lux);
    UINT32 ch0 = 0;
    UINT32 ch1 = 0;
    dagu_sensor_als_default_channels(level, sample.rawCh, &ch0, &ch1);
    CHECK(level == 300u);
    CHECK(ch0 == 300u && ch1 == 76u);

    /* A console-style injection (`sensor.als <lux>`) bumps seq, which is the sink's "the value a
     * consumer would read changed" signal. */
    DaguAlsSample injected{};
    injected.valid = true;
    injected.lux = 80000u;
    injected.cctKelvin = 5000u;
    dagu_sensor_hub_update_als_sim(&injected);
    CHECK(dagu_sensor_hub_get_effective_als(&sample, &source));
    CHECK(sample.seq == (seededSeq + 1u));
    CHECK(sample.lux == 80000u);
    CHECK(dagu_sensor_sink_report_due(true, sample.seq, (UINT8)source, seededSeq,
                                      (UINT8)DAGU_ACTIVE_SIM, 0u, 25u));
    CHECK(dagu_sensor_als_clamp_lux(sample.lux) == 80000u);

    /* `sensor.src als off`: no effective source, so the sink dispatches nothing at all. */
    dagu_sensor_hub_set_source(DAGU_SENSOR_KIND_ALS, DAGU_SRC_OFF);
    CHECK(!dagu_sensor_hub_get_effective_als(&sample, &source));
    CHECK(source == DAGU_ACTIVE_NONE);

    /* Forcing HW with no physical slot must not silently fall back to the simulation. */
    dagu_sensor_hub_set_source(DAGU_SENSOR_KIND_ALS, DAGU_SRC_HW);
    CHECK(!dagu_sensor_hub_get_effective_als(&sample, &source));

    /* A physical sample then takes over, and AUTO keeps it. */
    DaguAlsSample hw{};
    hw.valid = true;
    hw.lux = 12000u;
    dagu_sensor_hub_update_als_hw(&hw);
    CHECK(dagu_sensor_hub_get_effective_als(&sample, &source));
    CHECK(source == DAGU_ACTIVE_HW);
    CHECK(sample.lux == 12000u);
    dagu_sensor_hub_set_source(DAGU_SENSOR_KIND_ALS, DAGU_SRC_AUTO);
    CHECK(dagu_sensor_hub_get_effective_als(&sample, &source));
    CHECK(source == DAGU_ACTIVE_HW);
}

int main(void)
{
    /* COMPASS|TEMP|ALS, the bits Waves 2 and S1-B add; the hub seeds all five sim slots regardless
     * of the mask, so the arbitration tests below do not depend on the mask. */
    dagu_sensor_hub_init(DAGU_SENS_COMPASS | DAGU_SENS_TEMP | DAGU_SENS_ALS);

    TestCompassDescriptor();
    TestTempDescriptor();
    TestAlsDescriptor();
    TestAlsStatusContract();
    TestCompassScale();
    TestTempScale();
    TestAlsLux();
    TestAlsChannels();
    TestPack();
    TestTempNameSafety();
    TestReportDue();
    TestValueDueAndDeadband();

    TestHubCompassSource();
    TestHubTempSource();
    TestHubAlsSource();

    std::printf("%s: %d check(s), %d failure(s)\n", (gFailures == 0) ? "PASS" : "FAIL",
                gChecks, gFailures);
    return (gFailures == 0) ? 0 : 1;
}

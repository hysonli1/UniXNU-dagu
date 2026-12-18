/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* M1 Sensors Hub P0-4: the pure part of the synthetic motion HID path.
 *
 * dagu has no accelerometer we can read (the ADSP/DSPS sensor PD is not brought up), so the
 * motion persona is *synthesised*: the HID driver publishes a gravity vector derived from the
 * user-visible device orientation instead of from hardware. Everything that has to be exactly
 * right about that synthesis -- the gravity vector per orientation, the 7-byte accel report,
 * the 10-byte orientation report and the descriptor usage a timestamp mode maps to -- is
 * decided here. No IOKit, no MMIO, no hardware address, no floating point: DaguSensorHidSink.cpp
 * owns the IOHIDDevice and calls in, and the host test drives the same functions.
 *
 * Units are set by the descriptor's Unit Exponent, NOT by a Logical/Physical ratio. The accel
 * collection declares Unit Exponent -3 (milli-g), and IOHIDEventDriver turns the report into a
 * value with getScaledFixedValue(kIOHIDValueScaleTypeExponent) -- which applies the exponent
 * and nothing else. So 1.0 g == 1000 counts (DAGU_MOTION_ONE_G); a 16384-style fixed-point scale
 * would report every value 16.4x too large, which is exactly the "reports 1 g but macOS reads
 * 16 g" bug this constant exists to prevent. Each axis is INT16 little-endian, sign-extended
 * two's complement: -1000 is 0x18 0xfc.
 *
 * The orientation is a *separate* collection (Report ID 5), because macOS derives the device
 * orientation from a 7-bit flag byte plus a 64-bit mach timestamp instead of from the gravity
 * vector: byte 1 carries exactly one of 0xff0c/{0x64..0x6a} as a bit, and IOHIDEventDriver
 * emits the (0xa,4) orientation field from it natively. Both layouts are packed here so the
 * driver never hand-rolls a wire format.
 *
 * Like package/Sensors/qcom/hall/DaguHallCore.h this is a C++ header (the inline helpers use
 * nullptr/true/false); every consumer is a .cpp driver or a host test, never a .c file.
 */
#ifndef DAGU_MOTION_CORE_H
#define DAGU_MOTION_CORE_H

#include "types.h"

/* ---- the HID report contract --------------------------------------------- */

/* 1.0 g in the accel report's units. Unit Exponent -3 means the raw count is milli-g, so one
 * g is exactly 1000 -- not a power-of-two fixed-point constant. Every gravity vector below is
 * written in these units. */
#define DAGU_MOTION_ONE_G ((INT32)1000)

/* Report ID of the synthetic accelerometer collection. Fixed: the descriptor and every pack
 * call below must agree, and a second report ID would need its own collection. */
#define DAGU_MOTION_REPORT_ID_SENSOR ((UINT8)3u)

/* 1 byte Report ID + 3 x INT16 little-endian. The kernel's GetReport handler and the pack
 * helper both use this length; a mismatch is a silently truncated HID packet. */
#define DAGU_MOTION_REPORT_BYTES ((UINT32)7u)

/* Report ID of the orientation collection: the one macOS reads to decide portrait/landscape.
 * Distinct from the accel report on purpose -- it has a different field layout (flags +
 * timestamp) and a different consumer (device-orientation, not the accelerometer). */
#define DAGU_MOTION_REPORT_ID_ORIENT ((UINT8)5u)

/* 1 byte Report ID + 1 byte flag bitmask + 8 bytes little-endian UINT64 mach timestamp. */
#define DAGU_MOTION_ORIENT_REPORT_BYTES ((UINT32)10u)

/* Boot-arg timestamp modes (`dagu-motion-ts=`): 0 = the descriptor carries no timestamp,
 * 1/2 = it claims one of the two data-field usages below. See dagu_motion_ts_usage_for_mode. */
#define DAGU_MOTION_TS_USAGE_NONE ((UINT32)0u)
#define DAGU_MOTION_TS_USAGE_DATA1 ((UINT32)1u)
#define DAGU_MOTION_TS_USAGE_DATA2 ((UINT32)2u)

/* The two 0xff15 (vendor-defined, sensor page) data-field usages a timestamp can ride on:
 * 0xff15/1 is the byte-stream "arm-then-send" style, 0xff15/2 the self-describing one. */
#define DAGU_MOTION_TS_USAGE_PAGE ((UINT32)0xff15u)

/* ---- orientation --------------------------------------------------------- */

/* The four portrait/landscape buckets plus the escape hatch the bench uses when a real
 * accelerometer sample (or a boot-arg override) has to be published verbatim. Stored in
 * DaguMotionStatus.orient and in the driver's `fOrient`; values are on the wire nowhere, so
 * they may be renumbered only by touching the driver and the `sensor.orient` parser together. */
enum DaguMotionOrient : UINT8 {
    DAGU_ORIENT_PORTRAIT        = 0u,
    DAGU_ORIENT_LANDSCAPE_LEFT  = 1u,
    DAGU_ORIENT_LANDSCAPE_RIGHT = 2u,
    DAGU_ORIENT_UPSIDE_DOWN     = 3u,
    DAGU_ORIENT_CUSTOM          = 4u
};

struct DaguMotionVec3 {
    INT16 x;
    INT16 y;
    INT16 z;
};

/* Read back by `sensor.status`. `stamped`/`tsInjected` are the timestamp story in one line:
 * stamped = the last report carried an injected timestamp, tsInjected = how many did. */
struct DaguMotionStatus {
    BOOL   enabled;
    BOOL   stamped;
    UINT8  orient;
    UINT8  tsMode;
    INT16  gx;
    INT16  gy;
    INT16  gz;
    UINT32 reports;
    UINT32 errors;
    UINT32 tsInjected;
};

/* ---- pure helpers -------------------------------------------------------- */

/* The gravity vector the panel's current orientation implies, in milli-g.
 *
 * In portrait the bezel bottom points down, so gravity is reported on -Y (the axis pointing
 * to the user's feet is +Y, hence -1000); rotating the device to either landscape moves the
 * sign onto X. UPSIDE_DOWN flips Y positive. An unknown or CUSTOM orient falls back to
 * LANDSCAPE_LEFT: it is the orientation a 2-in-1 sits in most of the time on a desk stand,
 * and a wrong-but-stable vector is far better than a zeroed one (a zero vector makes the
 * cursor fly off on some HID consumers). */
static inline DaguMotionVec3 dagu_motion_gravity_for_orient(UINT8 orient)
{
    DaguMotionVec3 v;

    switch (orient) {
    case DAGU_ORIENT_PORTRAIT:
        v.x = 0;
        v.y = (INT16)(-(INT32)DAGU_MOTION_ONE_G);
        v.z = 0;
        break;
    case DAGU_ORIENT_LANDSCAPE_RIGHT:
        v.x = (INT16)DAGU_MOTION_ONE_G;
        v.y = 0;
        v.z = 0;
        break;
    case DAGU_ORIENT_UPSIDE_DOWN:
        v.x = 0;
        v.y = (INT16)DAGU_MOTION_ONE_G;
        v.z = 0;
        break;
    case DAGU_ORIENT_LANDSCAPE_LEFT:
    default:
        v.x = (INT16)(-(INT32)DAGU_MOTION_ONE_G);
        v.y = 0;
        v.z = 0;
        break;
    }
    return v;
}

/* Short name for the console (`sensor.orient`, `sensor.status`) -- keep it terse: the status
 * line already carries five other fields. */
static inline const CHAR8 *dagu_motion_orient_name(UINT8 orient)
{
    switch (orient) {
    case DAGU_ORIENT_PORTRAIT:
        return "p";
    case DAGU_ORIENT_LANDSCAPE_LEFT:
        return "ll";
    case DAGU_ORIENT_LANDSCAPE_RIGHT:
        return "lr";
    case DAGU_ORIENT_UPSIDE_DOWN:
        return "ud";
    default:
        return "raw";
    }
}

/* Serialise one accel report: [reportId, x_lo, x_hi, y_lo, y_hi, z_lo, z_hi].
 *
 * The shifts are done on the UINT16 view of each axis so a negative INT16 is never
 * right-shifted as signed (implementation-defined pre-C++20), and the low byte is taken with
 * an explicit mask instead of relying on truncation. Returns the number of bytes written,
 * which is always DAGU_MOTION_REPORT_BYTES. */
static inline UINT32 dagu_motion_pack_vec3_report(UINT8 reportId, DaguMotionVec3 v,
                                                  UINT8 out[DAGU_MOTION_REPORT_BYTES])
{
    if (out == nullptr) {
        return 0u;
    }

    const UINT16 x = (UINT16)v.x;
    const UINT16 y = (UINT16)v.y;
    const UINT16 z = (UINT16)v.z;

    out[0] = reportId;
    out[1] = (UINT8)(x & 0xffu);
    out[2] = (UINT8)((x >> 8) & 0xffu);
    out[3] = (UINT8)(y & 0xffu);
    out[4] = (UINT8)((y >> 8) & 0xffu);
    out[5] = (UINT8)(z & 0xffu);
    out[6] = (UINT8)((z >> 8) & 0xffu);

    return DAGU_MOTION_REPORT_BYTES;
}

/* Which bit of the orientation report's flag byte this orient means.
 *
 * The values follow Apple's 0xff0c usage set {0x64..0x6a} as `gts7xlwifi` drives it: the
 * report carries `1 << index`, so index 1 (0x65) = portrait, 2 (0x66) = upside down,
 * 3 (0x67) = landscape left, 4 (0x68) = landscape right. Index 0 (0x64) is the "face up"
 * usage this board never reports; anything unknown falls back to LANDSCAPE_LEFT, matching
 * dagu_motion_gravity_for_orient's own default so the two reports can never disagree. */
static inline UINT8 dagu_motion_orient_flag_index(UINT8 orient)
{
    switch (orient) {
    case DAGU_ORIENT_PORTRAIT:
        return 1u; /* 0xff0c/0x65 */
    case DAGU_ORIENT_UPSIDE_DOWN:
        return 2u; /* 0xff0c/0x66 */
    case DAGU_ORIENT_LANDSCAPE_LEFT:
        return 3u; /* 0xff0c/0x67 */
    case DAGU_ORIENT_LANDSCAPE_RIGHT:
        return 4u; /* 0xff0c/0x68 */
    default:
        return 3u; /* CUSTOM and unknown: same default as the gravity table */
    }
}

/* Derive the flag index from a gravity vector, for DAGU_ORIENT_CUSTOM.
 *
 * The caller only uses this when the orient byte says "raw": the bench has set a literal
 * vector, and the orientation report still has to say something consistent with it. The
 * dominant axis wins (|x| >= |y| picks the X pair, ties included), and the sign picks which
 * of the two. A zero vector lands on LANDSCAPE_LEFT because it ties on X and x <= 0. */
static inline UINT8 dagu_motion_orient_flag_index_from_vec(DaguMotionVec3 v)
{
    /* Widen before negating: |INT16_MIN| does not fit an INT16. */
    const INT32 ax = (v.x < 0) ? -(INT32)v.x : (INT32)v.x;
    const INT32 ay = (v.y < 0) ? -(INT32)v.y : (INT32)v.y;

    if (ax >= ay) {
        return (v.x <= 0) ? 3u : 4u; /* landscape left / right */
    }
    return (v.y <= 0) ? 1u : 2u; /* portrait / upside down */
}

/* Serialise one orientation report: [reportId, 1 << flagIndex, timestamp LE x8].
 *
 * The flag byte is a single bit, not a small enum: IOHIDEventDriver reads it as a bitmap of
 * 0xff0c usages. An out-of-range index (>= 7, i.e. outside {0x64..0x6a}) writes 0 -- "no
 * orientation bit set" is a report the driver ignores, which is the safe outcome; wrapping the
 * shift would silently claim the wrong usage. The 8 timestamp bytes are little-endian because
 * the descriptor declares the field as an 8-byte little-endian data field. */
static inline UINT32 dagu_motion_pack_orient_report(UINT8 flagIndex, UINT64 machTime,
                                                    UINT8 out[DAGU_MOTION_ORIENT_REPORT_BYTES])
{
    if (out == nullptr) {
        return 0u;
    }

    out[0] = DAGU_MOTION_REPORT_ID_ORIENT;
    out[1] = (flagIndex <= 6u) ? (UINT8)(1u << flagIndex) : (UINT8)0u;

    for (UINTN i = 0; i < 8u; ++i) {
        out[2u + i] = (UINT8)((machTime >> (8u * i)) & 0xffu);
    }

    return DAGU_MOTION_ORIENT_REPORT_BYTES;
}

/* Which 0xff15 data-field usage the current timestamp mode claims: 0 = none (no timestamp
 * field in the descriptor at all), 1 = 0xff15/1, 2 = 0xff15/2. Any other value is treated as
 * 0 -- an unknown boot arg must not silently invent a descriptor field. UINT32 because the
 * descriptor builder stores it in a usage slot next to DAGU_MOTION_TS_USAGE_PAGE. */
static inline UINT32 dagu_motion_ts_usage_for_mode(UINT8 tsMode)
{
    if (tsMode == 1u) {
        return DAGU_MOTION_TS_USAGE_DATA1;
    }
    if (tsMode == 2u) {
        return DAGU_MOTION_TS_USAGE_DATA2;
    }
    return DAGU_MOTION_TS_USAGE_NONE;
}

/* ---- S3-2 Wave 1B: gravity -> orientation hysteresis ----------------------
 *
 * A real accelerometer sample is noisy, and the panel already sits at one of five attitudes, so
 * mapping every sample straight to an orientation makes the cursor flip while the device rests on
 * a desk. The helper below is the whole "auto-rotate" rule, pure integer, and it is deliberately
 * the *only* place the thresholds live:
 *
 *   - a sample whose larger horizontal axis is below DAGU_ORIENT_HYST_MIN_HORIZ_MG is "flat on
 *     the desk": gravity is on Z, both X and Y are near zero, and the orientation must not move;
 *   - a sample whose two horizontal axes are within DAGU_ORIENT_HYST_AXIS_MARGIN_MG of each other
 *     is diagonal: the winner is ambiguous, so it is also ignored (a pure deadband -- the bench
 *     holds the panel at 45 degrees for a moment all the time);
 *   - only a clear new direction held for DAGU_ORIENT_HYST_DEBOUNCE consecutive samples commits.
 *     At the sink's 25 Hz stream that is 200 ms, long enough to swallow a jolt, short enough that
 *     a real rotation still feels immediate.
 *
 * Units are milli-g, the accel report's own unit (DAGU_MOTION_ONE_G == 1000): the caller passes
 * the vector it is about to publish, so there is no second conversion to get wrong.
 */

/* Both horizontal axes below this means the panel is flat: never rotate. Flat on a desk the true
 * mechanical bias is a few tens of milli-g, so 600 leaves a wide margin while still reacting to a
 * genuine tilt. */
#define DAGU_ORIENT_HYST_MIN_HORIZ_MG ((INT32)600)

/* |ax - ay| below this is diagonal: the dominant axis is ambiguous, so hold the current bucket. */
#define DAGU_ORIENT_HYST_AXIS_MARGIN_MG ((INT32)200)

/* Consecutive agreeing samples before the new orientation is committed (3 x 100 ms = 300 ms). */
#define DAGU_ORIENT_HYST_DEBOUNCE ((UINT8)3u)

/* One channel's debounce state. `current` is what the HID orientation report says, `pending` is
 * the candidate being counted, `count` its run length. POD and zero-initialisable, so the sink can
 * keep it in __BSS; `reserved` keeps the size at 4 bytes and lets a later revision add a field
 * without moving `count`. */
struct DaguOrientHysteresis {
    UINT8 current;
    UINT8 pending;
    UINT8 count;
    UINT8 reserved;
};

/* Start the machine at a known orientation (the driver's start-time gOrient). `pending` starts
 * equal to `current` so the first sample for the current bucket is a no-op, not a commit. */
static inline VOID dagu_orient_hyst_init(DaguOrientHysteresis *h, UINT8 initialOrient)
{
    if (h == nullptr) {
        return;
    }
    h->current = initialOrient;
    h->pending = initialOrient;
    h->count = 0u;
    h->reserved = 0u;
}

/* Feed one accelerometer sample (milli-g) and return the orientation that should be published now.
 *
 * `*changedOut` (optional) is FALSE on every call that did not move `current` and TRUE on the one
 * call that did, which is exactly the edge the report path needs: one clean event-only Report 5 per
 * rotation, never a per-sample stream. A null `h` returns PORTRAIT and changes nothing -- there is
 * no state to corrupt, and portrait is the boot attitude (same default the gravity table uses).
 *
 * The mapping matches dagu_motion_gravity_for_orient() exactly: X dominates -> landscape
 * (x < 0 is LANDSCAPE_LEFT, x > 0 is LANDSCAPE_RIGHT); Y dominates -> portrait/upside down
 * (y < 0 is PORTRAIT, y > 0 is UPSIDE_DOWN). Integer only: no float, no divide, no libm. */
static inline UINT8 dagu_orient_hyst_update(DaguOrientHysteresis *h, DaguMotionVec3 accelMg,
                                            BOOL *changedOut)
{
    if (changedOut != nullptr) {
        *changedOut = false;
    }
    if (h == nullptr) {
        return (UINT8)DAGU_ORIENT_PORTRAIT;
    }

    /* Widen before negating: |INT16_MIN| does not fit an INT16 (same rule as the flag helper). */
    const INT32 ax = (accelMg.x < 0) ? -(INT32)accelMg.x : (INT32)accelMg.x;
    const INT32 ay = (accelMg.y < 0) ? -(INT32)accelMg.y : (INT32)accelMg.y;
    const INT32 maxXY = (ax >= ay) ? ax : ay;
    const INT32 diff = (ax >= ay) ? (ax - ay) : (ay - ax);

    /* Flat, or too close to 45 degrees: no candidate this sample, and a pending run is dropped --
     * a roll through the diagonal is a rotation in progress, not a direction. */
    if ((maxXY < DAGU_ORIENT_HYST_MIN_HORIZ_MG) || (diff < DAGU_ORIENT_HYST_AXIS_MARGIN_MG)) {
        h->count = 0u;
        return h->current;
    }

    UINT8 cand;
    if (ax > ay) {
        cand = (accelMg.x < 0) ? (UINT8)DAGU_ORIENT_LANDSCAPE_LEFT
                               : (UINT8)DAGU_ORIENT_LANDSCAPE_RIGHT;
    } else {
        cand = (accelMg.y < 0) ? (UINT8)DAGU_ORIENT_PORTRAIT : (UINT8)DAGU_ORIENT_UPSIDE_DOWN;
    }

    /* Already there: nothing to count, and a half-finished run toward somewhere else is dead. */
    if (cand == h->current) {
        h->count = 0u;
        return h->current;
    }

    if (cand == h->pending) {
        h->count = (UINT8)(h->count + 1u);
    } else {
        h->pending = cand;
        h->count = 1u;
    }

    if (h->count >= DAGU_ORIENT_HYST_DEBOUNCE) {
        h->current = cand;
        h->count = 0u;
        if (changedOut != nullptr) {
            *changedOut = true;
        }
    }

    return h->current;
}

#endif /* DAGU_MOTION_CORE_H */

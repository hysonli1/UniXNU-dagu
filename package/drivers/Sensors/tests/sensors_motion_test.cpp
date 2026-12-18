/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host unit test for the M1 Sensors Hub P0-4 motion persona.
 *
 * Two halves, both without a device:
 *   1. DaguMotionCore.h -- the gravity table per orientation (milli-g, Unit Exponent -3), the
 *      orient names, the 7-byte accel packer (negative two's complement), the 10-byte
 *      orientation packer (0xff0c flag bit + 64-bit little-endian mach timestamp) and the
 *      timestamp-mode -> 0xff15 usage mapping.
 *   2. DaguSensorHub.cpp, built with -DDAGU_SENSORS_HOSTED like the kernel object, so the
 *      `sensor.orient` / `sensor.motion` dispatcher and the extra `sensor.status` line are
 *      exercised against the same code the console runs. The hub's weak motion hooks get
 *      strong definitions here; the "driver not linked" branch is covered by
 *      sensors_hub_test.cpp, which links the same object without these definitions. */
#include "DaguMotionCore.h"
#include "DaguSensorHub.h"
#include <cstdio>

/* ---- stand-in for the hall hook the hub calls but this test does not care about ---- */

extern "C" VOID dagu_hall_set_override(UINT8 /* mode */)
{
}

/* ---- strong motion hooks: what DaguSensorHidSink.cpp will provide in the kernel ---- */

static UINT8  gOrient    = 0xffu; /* 0xff = never called */
static INT16  gRaw[3]    = { 0, 0, 0 };
static UINT32 gRawCalls  = 0u;
static BOOL   gEnabled   = false;
static UINT32 gEnableCalls = 0u;
static UINT8  gTsMode    = 0xffu;
static UINT32 gTsCalls   = 0u;

static BOOL            gStatusAnswer = true;
static UINT32          gStatusCalls  = 0u;
static DaguMotionStatus gStatus      = {};

extern "C" VOID dagu_sensor_motion_set_orient(UINT8 orient)
{
    gOrient = orient;
}

extern "C" VOID dagu_sensor_motion_set_raw(INT16 x, INT16 y, INT16 z)
{
    gRaw[0] = x;
    gRaw[1] = y;
    gRaw[2] = z;
    ++gRawCalls;
}

extern "C" VOID dagu_sensor_motion_set_enabled(BOOL enabled)
{
    gEnabled = enabled;
    ++gEnableCalls;
}

extern "C" VOID dagu_sensor_motion_set_ts_mode(UINT8 tsMode)
{
    gTsMode = tsMode;
    ++gTsCalls;
}

extern "C" BOOL dagu_sensor_motion_get_status(DaguMotionStatus *out)
{
    ++gStatusCalls;
    if ((!gStatusAnswer) || (out == nullptr)) {
        return false;
    }
    *out = gStatus;
    return true;
}

static int gFailures = 0;

#define CHECK(cond)                                                       \
    do {                                                                  \
        if (!(cond)) {                                                    \
            std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);   \
            ++gFailures;                                                  \
        }                                                                 \
    } while (0)

struct Capture {
    int   lines;
    UINTN used;
    CHAR8 text[4096];
};

static VOID EmitLine(VOID *ctx, const CHAR8 *str)
{
    Capture *c = static_cast<Capture *>(ctx);
    if ((c == nullptr) || (str == nullptr)) {
        return;
    }
    ++c->lines;
    for (UINTN i = 0; (str[i] != '\0') && ((c->used + 1u) < sizeof(c->text)); ++i) {
        c->text[c->used++] = str[i];
    }
    if ((c->used + 1u) < sizeof(c->text)) {
        c->text[c->used++] = '\n';
    }
    c->text[c->used] = '\0';
}

/* Case-insensitive substring, same rule the hub test uses: the console text is ASCII and the
 * comparisons must not depend on the exact case the handler chose. */
static BOOL Contains(const CHAR8 *hay, const CHAR8 *needle)
{
    for (UINTN i = 0; hay[i] != '\0'; ++i) {
        UINTN j = 0;
        while ((needle[j] != '\0') && (hay[i + j] != '\0')) {
            CHAR8 a = hay[i + j];
            CHAR8 b = needle[j];
            if ((a >= 'A') && (a <= 'Z')) {
                a = static_cast<CHAR8>(a - 'A' + 'a');
            }
            if ((b >= 'A') && (b <= 'Z')) {
                b = static_cast<CHAR8>(b - 'A' + 'a');
            }
            if (a != b) {
                break;
            }
            ++j;
        }
        if (needle[j] == '\0') {
            return true;
        }
    }
    return false;
}

/* Fresh capture per command, so `Contains` can never match text left over from a previous
 * command that happened to print the same substring. */
static BOOL Run(const CHAR8 *cmd, Capture *cap)
{
    *cap = Capture();
    return dagu_sensors_handle_command(cmd, EmitLine, cap);
}

/* ---- 1. pure core -------------------------------------------------------- */

static VOID TestConstants(VOID)
{
    /* Unit Exponent -3: the raw count is milli-g, so one g is 1000 and NOT a 16384-style
     * fixed-point constant (getScaledFixedValue(kIOHIDValueScaleTypeExponent) applies the
     * exponent only). */
    CHECK(DAGU_MOTION_ONE_G == 1000);
    CHECK(DAGU_MOTION_REPORT_ID_SENSOR == 3u);
    CHECK(DAGU_MOTION_REPORT_BYTES == 7u);
    CHECK(DAGU_MOTION_REPORT_ID_ORIENT == 5u);
    CHECK(DAGU_MOTION_ORIENT_REPORT_BYTES == 10u);
    CHECK(DAGU_MOTION_TS_USAGE_PAGE == 0xff15u);
    CHECK(sizeof(DaguMotionVec3) == 6u);
    CHECK(sizeof(DaguMotionStatus) >= 24u);
}

static VOID TestGravity(VOID)
{
    DaguMotionVec3 v;

    /* Portrait: gravity on -Y, the axis pointing at the user's feet is +Y. Values are milli-g
     * (Unit Exponent -3), so one g is 1000. */
    v = dagu_motion_gravity_for_orient(DAGU_ORIENT_PORTRAIT);
    CHECK(v.x == 0 && v.y == -1000 && v.z == 0);

    v = dagu_motion_gravity_for_orient(DAGU_ORIENT_LANDSCAPE_LEFT);
    CHECK(v.x == -1000 && v.y == 0 && v.z == 0);

    v = dagu_motion_gravity_for_orient(DAGU_ORIENT_LANDSCAPE_RIGHT);
    CHECK(v.x == 1000 && v.y == 0 && v.z == 0);

    v = dagu_motion_gravity_for_orient(DAGU_ORIENT_UPSIDE_DOWN);
    CHECK(v.x == 0 && v.y == 1000 && v.z == 0);

    /* CUSTOM and any unknown byte fall back to LANDSCAPE_LEFT: a stable, plausibly-correct
     * vector instead of a zeroed one that makes HID consumers run away. */
    v = dagu_motion_gravity_for_orient(DAGU_ORIENT_CUSTOM);
    CHECK(v.x == -1000 && v.y == 0 && v.z == 0);
    v = dagu_motion_gravity_for_orient(0xfeu);
    CHECK(v.x == -1000 && v.y == 0 && v.z == 0);

    /* Magnitude is exactly 1 g (1000 mg) for every real orientation, and the vector is always
     * one-axis-only -- a tilted synthetic vector would read as a device lying at an angle. */
    v = dagu_motion_gravity_for_orient(DAGU_ORIENT_PORTRAIT);
    CHECK(((INT32)v.x == 0) && (v.y == -1000) && ((INT32)v.z == 0));
    v = dagu_motion_gravity_for_orient(DAGU_ORIENT_LANDSCAPE_RIGHT);
    CHECK((v.x == 1000) && ((INT32)v.y == 0) && ((INT32)v.z == 0));
}

static VOID TestOrientNames(VOID)
{
    CHECK(dagu_motion_orient_name(DAGU_ORIENT_PORTRAIT)[0] == 'p');
    CHECK(dagu_motion_orient_name(DAGU_ORIENT_PORTRAIT)[1] == '\0');

    CHECK(dagu_motion_orient_name(DAGU_ORIENT_LANDSCAPE_LEFT)[0] == 'l');
    CHECK(dagu_motion_orient_name(DAGU_ORIENT_LANDSCAPE_LEFT)[1] == 'l');

    CHECK(dagu_motion_orient_name(DAGU_ORIENT_LANDSCAPE_RIGHT)[0] == 'l');
    CHECK(dagu_motion_orient_name(DAGU_ORIENT_LANDSCAPE_RIGHT)[1] == 'r');

    CHECK(dagu_motion_orient_name(DAGU_ORIENT_UPSIDE_DOWN)[0] == 'u');
    CHECK(dagu_motion_orient_name(DAGU_ORIENT_UPSIDE_DOWN)[1] == 'd');

    CHECK(dagu_motion_orient_name(DAGU_ORIENT_CUSTOM)[0] == 'r'); /* "raw" */
    CHECK(dagu_motion_orient_name(0xffu)[0] == 'r');
}

static VOID TestPack(VOID)
{
    UINT8 out[DAGU_MOTION_REPORT_BYTES];
    UINT32 n;

    /* Report ID prefixes every packet; a descriptor that forgot it desynchronises the stream. */
    for (UINTN i = 0; i < sizeof(out); ++i) {
        out[i] = 0xaa;
    }
    DaguMotionVec3 portrait = dagu_motion_gravity_for_orient(DAGU_ORIENT_PORTRAIT);
    n = dagu_motion_pack_vec3_report(DAGU_MOTION_REPORT_ID_SENSOR, portrait, out);
    CHECK(n == DAGU_MOTION_REPORT_BYTES);
    CHECK(out[0] == 3);
    /* x = 0 */
    CHECK(out[1] == 0x00 && out[2] == 0x00);
    /* y = -1000 = 0xFC18 -> little-endian 0x18 0xFC */
    CHECK(out[3] == 0x18 && out[4] == 0xFC);
    /* z = 0 */
    CHECK(out[5] == 0x00 && out[6] == 0x00);

    /* Positive axis: +1000 = 0x03E8 -> 0xE8 0x03. */
    DaguMotionVec3 right = dagu_motion_gravity_for_orient(DAGU_ORIENT_LANDSCAPE_RIGHT);
    (VOID)dagu_motion_pack_vec3_report(DAGU_MOTION_REPORT_ID_SENSOR, right, out);
    CHECK(out[0] == 3);
    CHECK(out[1] == 0xE8 && out[2] == 0x03);

    /* Extremes and a caller-chosen report ID: -1, -32768, +32767. */
    DaguMotionVec3 edge;
    edge.x = -1;
    edge.y = -32768;
    edge.z = 32767;
    n = dagu_motion_pack_vec3_report(0x22u, edge, out);
    CHECK(n == DAGU_MOTION_REPORT_BYTES);
    CHECK(out[0] == 0x22);
    CHECK(out[1] == 0xFF && out[2] == 0xFF); /* -1 */
    CHECK(out[3] == 0x00 && out[4] == 0x80); /* -32768 */
    CHECK(out[5] == 0xFF && out[6] == 0x7F); /* +32767 */

    /* A null buffer must not be written and must report zero bytes. */
    CHECK(dagu_motion_pack_vec3_report(DAGU_MOTION_REPORT_ID_SENSOR, portrait, nullptr) == 0u);

    /* Unpacking the little-endian pair back must reproduce the signed value (round trip). */
    DaguMotionVec3 rt;
    (VOID)dagu_motion_pack_vec3_report(DAGU_MOTION_REPORT_ID_SENSOR, edge, out);
    const UINT16 ux = (UINT16)((UINT16)out[1] | ((UINT16)out[2] << 8));
    const UINT16 uy = (UINT16)((UINT16)out[3] | ((UINT16)out[4] << 8));
    const UINT16 uz = (UINT16)((UINT16)out[5] | ((UINT16)out[6] << 8));
    rt.x = (INT16)ux;
    rt.y = (INT16)uy;
    rt.z = (INT16)uz;
    CHECK(rt.x == -1 && rt.y == -32768 && rt.z == 32767);
}

static VOID TestTsUsage(VOID)
{
    CHECK(dagu_motion_ts_usage_for_mode(0u) == 0u);
    CHECK(dagu_motion_ts_usage_for_mode(1u) == 1u);
    CHECK(dagu_motion_ts_usage_for_mode(2u) == 2u);
    /* Anything else means "no timestamp field": an unknown boot arg must not invent one. */
    CHECK(dagu_motion_ts_usage_for_mode(3u) == 0u);
    CHECK(dagu_motion_ts_usage_for_mode(0xffu) == 0u);
}

static VOID TestOrientFlagIndex(VOID)
{
    /* 0xff0c usage index == the bit the report carries. As `gts7xlwifi` drives it: portrait
     * is 0x65 (index 1), upside down 0x66, landscape left 0x67, landscape right 0x68. */
    CHECK(dagu_motion_orient_flag_index(DAGU_ORIENT_PORTRAIT) == 1u);
    CHECK(dagu_motion_orient_flag_index(DAGU_ORIENT_UPSIDE_DOWN) == 2u);
    CHECK(dagu_motion_orient_flag_index(DAGU_ORIENT_LANDSCAPE_LEFT) == 3u);
    CHECK(dagu_motion_orient_flag_index(DAGU_ORIENT_LANDSCAPE_RIGHT) == 4u);

    /* CUSTOM and any unknown byte fall back to LANDSCAPE_LEFT -- the same default the gravity
     * table uses, so the accel report and the orientation report can never disagree. */
    CHECK(dagu_motion_orient_flag_index(DAGU_ORIENT_CUSTOM) == 3u);
    CHECK(dagu_motion_orient_flag_index(0xfeu) == 3u);
    CHECK(dagu_motion_orient_flag_index(0xffu) == 3u);

    /* Four distinct single bits inside the legal 0x64..0x6a window: a collision would make one
     * rotation indistinguishable from another. */
    const UINT8 pIdx = dagu_motion_orient_flag_index(DAGU_ORIENT_PORTRAIT);
    const UINT8 udIdx = dagu_motion_orient_flag_index(DAGU_ORIENT_UPSIDE_DOWN);
    const UINT8 llIdx = dagu_motion_orient_flag_index(DAGU_ORIENT_LANDSCAPE_LEFT);
    const UINT8 lrIdx = dagu_motion_orient_flag_index(DAGU_ORIENT_LANDSCAPE_RIGHT);
    CHECK(pIdx != udIdx && pIdx != llIdx && pIdx != lrIdx);
    CHECK(udIdx != llIdx && udIdx != lrIdx && llIdx != lrIdx);
    CHECK(pIdx >= 1u && pIdx <= 6u && udIdx >= 1u && udIdx <= 6u);
    CHECK(llIdx >= 1u && llIdx <= 6u && lrIdx >= 1u && lrIdx <= 6u);
}

static VOID TestOrientFlagIndexFromVec(VOID)
{
    DaguMotionVec3 v;

    /* Every vector the gravity table produces must derive its own flag back: this is the
     * consistency link between the two synthetic reports. */
    v = dagu_motion_gravity_for_orient(DAGU_ORIENT_PORTRAIT);
    CHECK(dagu_motion_orient_flag_index_from_vec(v) == 1u);
    v = dagu_motion_gravity_for_orient(DAGU_ORIENT_UPSIDE_DOWN);
    CHECK(dagu_motion_orient_flag_index_from_vec(v) == 2u);
    v = dagu_motion_gravity_for_orient(DAGU_ORIENT_LANDSCAPE_LEFT);
    CHECK(dagu_motion_orient_flag_index_from_vec(v) == 3u);
    v = dagu_motion_gravity_for_orient(DAGU_ORIENT_LANDSCAPE_RIGHT);
    CHECK(dagu_motion_orient_flag_index_from_vec(v) == 4u);

    /* Dominant axis wins; an exact |x| == |y| tie goes to X. */
    v.x = -5; v.y = 5; v.z = 0;
    CHECK(dagu_motion_orient_flag_index_from_vec(v) == 3u);
    v.x = 5; v.y = -5; v.z = 0;
    CHECK(dagu_motion_orient_flag_index_from_vec(v) == 4u);
    v.x = 1; v.y = 40; v.z = 0;
    CHECK(dagu_motion_orient_flag_index_from_vec(v) == 2u);
    v.x = 1; v.y = -40; v.z = 0;
    CHECK(dagu_motion_orient_flag_index_from_vec(v) == 1u);

    /* A zero vector ties on X and takes x <= 0, so it lands on LANDSCAPE_LEFT rather than
     * "no bit set" -- the driver must always have an orientation to report. */
    v.x = 0; v.y = 0; v.z = 0;
    CHECK(dagu_motion_orient_flag_index_from_vec(v) == 3u);

    /* INT16_MIN must not overflow the |x| computation (widened to INT32 before negating), on
     * either axis. Note the asymmetry is real: |y| = 32768 beats |x| = 32767. */
    v.x = -32768; v.y = 32767; v.z = 0;
    CHECK(dagu_motion_orient_flag_index_from_vec(v) == 3u);
    v.x = 32767; v.y = 0; v.z = 0;
    CHECK(dagu_motion_orient_flag_index_from_vec(v) == 4u);
    v.x = 0; v.y = -32768; v.z = 0;
    CHECK(dagu_motion_orient_flag_index_from_vec(v) == 1u);
    v.x = 0; v.y = 32767; v.z = 0;
    CHECK(dagu_motion_orient_flag_index_from_vec(v) == 2u);
}

static VOID TestPackOrientReport(VOID)
{
    UINT8 out[DAGU_MOTION_ORIENT_REPORT_BYTES];
    UINT32 n;

    for (UINTN i = 0; i < sizeof(out); ++i) {
        out[i] = 0xaa;
    }

    /* Report ID 5, one flag bit, then the mach timestamp little-endian. */
    n = dagu_motion_pack_orient_report(1u, (UINT64)0x1122334455667788ull, out);
    CHECK(n == DAGU_MOTION_ORIENT_REPORT_BYTES);
    CHECK(out[0] == 5);
    CHECK(out[1] == 0x02); /* 1 << 1 = portrait (0xff0c/0x65) */
    CHECK(out[2] == 0x88 && out[3] == 0x77 && out[4] == 0x66 && out[5] == 0x55);
    CHECK(out[6] == 0x44 && out[7] == 0x33 && out[8] == 0x22 && out[9] == 0x11);

    /* Every legal index is exactly one bit, and no two indices share a bit. */
    for (UINT32 index = 0u; index <= 6u; ++index) {
        (VOID)dagu_motion_pack_orient_report((UINT8)index, (UINT64)0u, out);
        CHECK(out[0] == 5);
        CHECK(out[1] == (UINT8)(1u << index));
    }

    /* Zero timestamp: all eight trailing bytes stay zero (no stale buffer contents). */
    (VOID)dagu_motion_pack_orient_report(3u, (UINT64)0u, out);
    CHECK(out[1] == 0x08); /* 1 << 3 = landscape left (0xff0c/0x67) */
    CHECK(out[2] == 0x00 && out[3] == 0x00 && out[4] == 0x00 && out[5] == 0x00);
    CHECK(out[6] == 0x00 && out[7] == 0x00 && out[8] == 0x00 && out[9] == 0x00);

    /* Out of range: no bit at all. 1 << 7 would alias a usage the descriptor never declares,
     * and a wrapped shift could claim the wrong orientation silently. */
    (VOID)dagu_motion_pack_orient_report(7u, (UINT64)0u, out);
    CHECK(out[0] == 5 && out[1] == 0x00);
    (VOID)dagu_motion_pack_orient_report(0xffu, (UINT64)0u, out);
    CHECK(out[1] == 0x00);

    /* All-ones timestamp: each of the eight bytes is 0xff. */
    (VOID)dagu_motion_pack_orient_report(4u, (UINT64)0xffffffffffffffffull, out);
    CHECK(out[1] == 0x10); /* 1 << 4 = landscape right (0xff0c/0x68) */
    CHECK(out[2] == 0xFF && out[3] == 0xFF && out[4] == 0xFF && out[5] == 0xFF);
    CHECK(out[6] == 0xFF && out[7] == 0xFF && out[8] == 0xFF && out[9] == 0xFF);

    /* Round trip: reassembling the eight bytes little-endian must reproduce the timestamp. */
    (VOID)dagu_motion_pack_orient_report(2u, (UINT64)0x0123456789abcdefull, out);
    UINT64 rt = 0;
    for (UINTN i = 0; i < 8u; ++i) {
        rt |= ((UINT64)out[2u + i]) << (8u * i);
    }
    CHECK(rt == (UINT64)0x0123456789abcdefull);

    /* Null buffer: nothing written, zero bytes reported. */
    CHECK(dagu_motion_pack_orient_report(1u, (UINT64)0u, nullptr) == 0u);
}

/* ---- 1b. S3-2 Wave 1B: gravity -> orientation hysteresis ------------------ */

/* Feed `ticks` copies of one gravity vector and count the commits. Writes the vector as the sink
 * would: the accelerometer sample it is about to publish, in milli-g. */
static UINT8 FeedGravity(DaguOrientHysteresis *h, INT16 x, INT16 y, INT16 z, UINT32 ticks,
                         UINT32 *changes)
{
    DaguMotionVec3 v;
    v.x = x;
    v.y = y;
    v.z = z;
    UINT8 orient = h->current;
    for (UINT32 i = 0u; i < ticks; ++i) {
        BOOL changed = false;
        orient = dagu_orient_hyst_update(h, v, &changed);
        if (changed) {
            *changes = *changes + 1u;
        }
    }
    return orient;
}

static VOID TestOrientHysteresis(VOID)
{
    DaguOrientHysteresis h;
    UINT32 changes = 0u;

    /* Init pins both the current and the pending bucket, so the first sample for the boot attitude
     * is a no-op instead of a half-counted commit. */
    dagu_orient_hyst_init(&h, DAGU_ORIENT_PORTRAIT);
    CHECK(h.current == DAGU_ORIENT_PORTRAIT);
    CHECK(h.pending == DAGU_ORIENT_PORTRAIT);
    CHECK(h.count == 0u && h.reserved == 0u);
    dagu_orient_hyst_init(&h, DAGU_ORIENT_LANDSCAPE_RIGHT);
    CHECK(h.current == DAGU_ORIENT_LANDSCAPE_RIGHT);
    CHECK(h.pending == DAGU_ORIENT_LANDSCAPE_RIGHT && h.count == 0u);

    /* Flat on a desk: gravity is on Z, both horizontal axes are tiny, and the orientation never
     * moves no matter how many samples arrive. This is the jitter case the hysteresis exists for. */
    dagu_orient_hyst_init(&h, DAGU_ORIENT_PORTRAIT);
    CHECK(FeedGravity(&h, 0, 0, 1000, 20u, &changes) == DAGU_ORIENT_PORTRAIT);
    CHECK(FeedGravity(&h, 300, -250, 900, 20u, &changes) == DAGU_ORIENT_PORTRAIT);
    CHECK(changes == 0u && h.count == 0u);

    /* All four transitions commit on exactly the DAGU_ORIENT_HYST_DEBOUNCE-th agreeing sample. */
    const UINT32 almost = (UINT32)DAGU_ORIENT_HYST_DEBOUNCE - 1u;
    CHECK(FeedGravity(&h, -1000, 0, 0, almost, &changes) == DAGU_ORIENT_PORTRAIT);
    CHECK(changes == 0u && h.count == almost && h.pending == DAGU_ORIENT_LANDSCAPE_LEFT);
    CHECK(FeedGravity(&h, -1000, 0, 0, 1u, &changes) == DAGU_ORIENT_LANDSCAPE_LEFT);
    CHECK(changes == 1u && h.count == 0u);

    CHECK(FeedGravity(&h, 0, 1000, 0, almost, &changes) == DAGU_ORIENT_LANDSCAPE_LEFT);
    CHECK(FeedGravity(&h, 0, 1000, 0, 1u, &changes) == DAGU_ORIENT_UPSIDE_DOWN);
    CHECK(changes == 2u);

    CHECK(FeedGravity(&h, 1000, 0, 0, almost, &changes) == DAGU_ORIENT_UPSIDE_DOWN);
    CHECK(FeedGravity(&h, 1000, 0, 0, 1u, &changes) == DAGU_ORIENT_LANDSCAPE_RIGHT);
    CHECK(changes == 3u);

    CHECK(FeedGravity(&h, 0, -1000, 0, almost, &changes) == DAGU_ORIENT_LANDSCAPE_RIGHT);
    CHECK(FeedGravity(&h, 0, -1000, 0, 1u, &changes) == DAGU_ORIENT_PORTRAIT);
    CHECK(changes == 4u);

    /* Diagonal (|ax - ay| < 200) is a deadband: 45 degrees is a rotation in progress, and the
     * sample must neither commit nor keep a run alive. 900/850 is well above the flat threshold,
     * so only the axis margin can reject it. */
    changes = 0u;
    dagu_orient_hyst_init(&h, DAGU_ORIENT_PORTRAIT);
    CHECK(FeedGravity(&h, 900, 850, 0, 20u, &changes) == DAGU_ORIENT_PORTRAIT);
    CHECK(changes == 0u && h.count == 0u);
    CHECK(FeedGravity(&h, 850, 900, 0, 20u, &changes) == DAGU_ORIENT_PORTRAIT);
    CHECK(changes == 0u && h.count == 0u);

    /* Threshold edges, pinned: max horizontal 599 is flat, 600 is a candidate; |ax - ay| 199 is
     * ambiguous, 200 is a candidate. */
    changes = 0u;
    dagu_orient_hyst_init(&h, DAGU_ORIENT_PORTRAIT);
    CHECK(FeedGravity(&h, 599, 0, 800, 10u, &changes) == DAGU_ORIENT_PORTRAIT);
    CHECK(changes == 0u);
    CHECK(FeedGravity(&h, 600, 0, 800, DAGU_ORIENT_HYST_DEBOUNCE, &changes) == DAGU_ORIENT_LANDSCAPE_RIGHT);
    CHECK(changes == 1u);

    changes = 0u;
    dagu_orient_hyst_init(&h, DAGU_ORIENT_PORTRAIT);
    CHECK(FeedGravity(&h, 700, 501, 0, 10u, &changes) == DAGU_ORIENT_PORTRAIT);
    CHECK(changes == 0u && h.count == 0u);
    CHECK(FeedGravity(&h, 700, 500, 0, DAGU_ORIENT_HYST_DEBOUNCE, &changes) == DAGU_ORIENT_LANDSCAPE_RIGHT);
    CHECK(changes == 1u);

    /* Bounce: a run that is interrupted -- here by a diagonal sample -- starts over, so two short
     * bursts never add up to a commit. */
    changes = 0u;
    dagu_orient_hyst_init(&h, DAGU_ORIENT_PORTRAIT);
    CHECK(FeedGravity(&h, 1000, 0, 0, almost, &changes) == DAGU_ORIENT_PORTRAIT);
    CHECK(h.count == almost && h.pending == DAGU_ORIENT_LANDSCAPE_RIGHT);
    CHECK(FeedGravity(&h, 900, 850, 0, 1u, &changes) == DAGU_ORIENT_PORTRAIT);
    CHECK(h.count == 0u);
    CHECK(FeedGravity(&h, 1000, 0, 0, almost, &changes) == DAGU_ORIENT_PORTRAIT);
    CHECK(changes == 0u && h.count == almost);
    CHECK(FeedGravity(&h, 1000, 0, 0, 1u, &changes) == DAGU_ORIENT_LANDSCAPE_RIGHT);
    CHECK(changes == 1u);

    /* A different candidate also restarts the count at 1 (it does not accumulate across
     * directions): `almost` samples toward landscape right, 1 toward upside down, then `almost`
     * toward landscape right must still not commit. */
    changes = 0u;
    dagu_orient_hyst_init(&h, DAGU_ORIENT_PORTRAIT);
    CHECK(FeedGravity(&h, 1000, 0, 0, almost, &changes) == DAGU_ORIENT_PORTRAIT);
    CHECK(FeedGravity(&h, 0, 1000, 0, 1u, &changes) == DAGU_ORIENT_PORTRAIT);
    CHECK(h.count == 1u && h.pending == DAGU_ORIENT_UPSIDE_DOWN);
    CHECK(FeedGravity(&h, 1000, 0, 0, almost, &changes) == DAGU_ORIENT_PORTRAIT);
    CHECK(changes == 0u && h.count == almost);

    /* A null `changedOut` still commits; a null machine is inert and answers portrait (the boot
     * attitude) instead of dereferencing anything. */
    dagu_orient_hyst_init(&h, DAGU_ORIENT_PORTRAIT);
    DaguMotionVec3 v;
    v.x = -1000;
    v.y = 0;
    v.z = 0;
    UINT8 last = h.current;
    for (UINT32 i = 0u; i < 5u; ++i) {
        last = dagu_orient_hyst_update(&h, v, nullptr);
    }
    CHECK(last == DAGU_ORIENT_LANDSCAPE_LEFT && h.current == DAGU_ORIENT_LANDSCAPE_LEFT);
    CHECK(dagu_orient_hyst_update(nullptr, v, nullptr) == DAGU_ORIENT_PORTRAIT);

    /* The INT16_MIN corner: |x| is widened before negating, so the sample is usable instead of
     * undefined. Both horizontal axes at the negative limit tie, so it is rejected as diagonal. */
    dagu_orient_hyst_init(&h, DAGU_ORIENT_PORTRAIT);
    v.x = (INT16)(-32768);
    v.y = (INT16)(-32768);
    v.z = 0;
    BOOL cornerChanged = true;
    CHECK(dagu_orient_hyst_update(&h, v, &cornerChanged) == DAGU_ORIENT_PORTRAIT);
    CHECK(cornerChanged == false && h.count == 0u);
}

/* ---- 2. console dispatch through the real hub object --------------------- */

static VOID TestOrientCommand(VOID)
{
    Capture cap;

    CHECK(Run("sensor.orient p", &cap));
    CHECK(gOrient == DAGU_ORIENT_PORTRAIT);
    CHECK(Contains(cap.text, "[sensor] orient=p gv=(0,-1000,0)"));

    CHECK(Run("sensor.orient ll", &cap));
    CHECK(gOrient == DAGU_ORIENT_LANDSCAPE_LEFT);
    CHECK(Contains(cap.text, "orient=ll gv=(-1000,0,0)"));

    CHECK(Run("sensor.orient lr", &cap));
    CHECK(gOrient == DAGU_ORIENT_LANDSCAPE_RIGHT);
    CHECK(Contains(cap.text, "orient=lr gv=(1000,0,0)"));

    CHECK(Run("sensor.orient ud", &cap));
    CHECK(gOrient == DAGU_ORIENT_UPSIDE_DOWN);
    CHECK(Contains(cap.text, "orient=ud gv=(0,1000,0)"));

    /* Case-insensitive and the numeric spellings the help text does not advertise. */
    CHECK(Run("SENSOR.ORIENT LL", &cap));
    CHECK(gOrient == DAGU_ORIENT_LANDSCAPE_LEFT);

    /* Invalid / missing argument must not reach the hook. */
    const UINT8 before = gOrient;
    CHECK(Run("sensor.orient sideways", &cap));
    CHECK(gOrient == before);
    CHECK(Contains(cap.text, "invalid orient"));

    CHECK(Run("sensor.orient", &cap));
    CHECK(Contains(cap.text, "usage: sensor.orient"));
}

static VOID TestOrientRawCommand(VOID)
{
    Capture cap;

    CHECK(Run("sensor.orient raw 100 -200 300", &cap));
    CHECK(gRawCalls == 1u);
    CHECK(gRaw[0] == 100 && gRaw[1] == -200 && gRaw[2] == 300);
    CHECK(Contains(cap.text, "orient=raw gv=(100,-200,300)"));

    /* The full INT16 range, including both ends. */
    CHECK(Run("sensor.orient raw -32768 32767 0", &cap));
    CHECK(gRawCalls == 2u);
    CHECK(gRaw[0] == -32768 && gRaw[1] == 32767 && gRaw[2] == 0);

    /* Malformed axes: trailing garbage, out-of-range, missing and empty. None may reach the
     * hook -- a silently clamped axis would look like a working calibration. */
    const UINT32 calls = gRawCalls;
    CHECK(Run("sensor.orient raw 12ab 0 0", &cap));
    CHECK(gRawCalls == calls);
    CHECK(Contains(cap.text, "usage: sensor.orient raw"));

    CHECK(Run("sensor.orient raw 40000 0 0", &cap));
    CHECK(gRawCalls == calls);

    CHECK(Run("sensor.orient raw -32769 0 0", &cap));
    CHECK(gRawCalls == calls);

    CHECK(Run("sensor.orient raw 1 2", &cap));
    CHECK(gRawCalls == calls);

    CHECK(Run("sensor.orient raw", &cap));
    CHECK(gRawCalls == calls);

    CHECK(Run("sensor.orient raw +7 8 -9", &cap));
    CHECK(gRawCalls == calls + 1u);
    CHECK(gRaw[0] == 7 && gRaw[1] == 8 && gRaw[2] == -9);
}

static VOID TestMotionCommand(VOID)
{
    Capture cap;

    CHECK(Run("sensor.motion off", &cap));
    CHECK(gEnableCalls == 1u && gEnabled == false);
    CHECK(Contains(cap.text, "motion enabled=0"));

    CHECK(Run("sensor.motion on", &cap));
    CHECK(gEnableCalls == 2u && gEnabled == true);
    CHECK(Contains(cap.text, "motion enabled=1"));

    /* ts <n>: the echo carries both the mode and the 0xff15 usage it maps to, so the
     * descriptor side and the report side can be checked from one line. */
    CHECK(Run("sensor.motion ts 0", &cap));
    CHECK(gTsCalls == 1u && gTsMode == 0u);
    CHECK(Contains(cap.text, "motion ts=0 usage=0xff15/0"));

    CHECK(Run("sensor.motion ts 1", &cap));
    CHECK(gTsMode == 1u);
    CHECK(Contains(cap.text, "usage=0xff15/1"));

    CHECK(Run("sensor.motion ts 2", &cap));
    CHECK(gTsMode == 2u);
    CHECK(Contains(cap.text, "usage=0xff15/2"));

    /* Out of range / garbage / missing: rejected before the hook. */
    const UINT32 tsCalls = gTsCalls;
    CHECK(Run("sensor.motion ts 3", &cap));
    CHECK(gTsCalls == tsCalls);
    CHECK(Contains(cap.text, "usage: sensor.motion ts"));

    CHECK(Run("sensor.motion ts -1", &cap));
    CHECK(gTsCalls == tsCalls);

    CHECK(Run("sensor.motion ts x", &cap));
    CHECK(gTsCalls == tsCalls);

    CHECK(Run("sensor.motion ts", &cap));
    CHECK(gTsCalls == tsCalls);

    CHECK(Run("sensor.motion bogus", &cap));
    CHECK(Contains(cap.text, "invalid motion state"));

    CHECK(Run("sensor.motion", &cap));
    CHECK(Contains(cap.text, "usage: sensor.motion"));

    /* Still owned by the caller's dispatcher. */
    CHECK(Run("sensor.bogus", &cap) == false);
    CHECK(Run("hud.status", &cap) == false);
}

static VOID TestStatusLine(VOID)
{
    Capture cap;

    /* No motion answer: the hub must print its three base lines (hub, hall and the battery
     * pointer) and stay silent about motion rather than inventing a row of zeroes. */
    gStatus = DaguMotionStatus();
    gStatusAnswer = false;
    const UINT32 callsBefore = gStatusCalls;
    CHECK(Run("sensor.status", &cap));
    CHECK(gStatusCalls == callsBefore + 1u);
    CHECK(cap.lines == 3);
    CHECK(Contains(cap.text, "battery.status"));
    CHECK(!Contains(cap.text, "motion on="));

    /* Driver answering: a fourth line, with every field where the format promises it. */
    gStatusAnswer = true;
    gStatus.enabled = true;
    gStatus.stamped = true;
    gStatus.orient = DAGU_ORIENT_LANDSCAPE_RIGHT;
    gStatus.tsMode = 2u;
    gStatus.gx = 1000;
    gStatus.gy = 0;
    gStatus.gz = 0;
    gStatus.reports = 9u;
    gStatus.errors = 1u;
    gStatus.tsInjected = 4u;

    CHECK(Run("sensor.status", &cap));
    CHECK(cap.lines == 4);
    CHECK(Contains(cap.text, "motion on=1 st=1 ori=lr ts=2 gv=(1000,0,0) rep=9 err=1 tsi=4"));

    /* And the base lines are untouched by the extra one; the battery is no longer here. */
    CHECK(Contains(cap.text, "hub mask="));
    CHECK(Contains(cap.text, "hall v="));
    CHECK(!Contains(cap.text, "fuel v="));
    CHECK(!Contains(cap.text, "pmic v="));
}

static VOID TestHelp(VOID)
{
    Capture cap;

    CHECK(Run("sensor.help", &cap));
    CHECK(Contains(cap.text, "sensor.orient <p|ll|lr|ud>"));
    CHECK(Contains(cap.text, "sensor.motion <on|off>"));
    CHECK(Contains(cap.text, "sensor.motion ts <0|1|2>"));
    CHECK(Contains(cap.text, "sensor.lid"));
}

int main(void)
{
    dagu_sensor_hub_init(DAGU_SENS_DEFAULT);

    TestConstants();
    TestGravity();
    TestOrientNames();
    TestPack();
    TestTsUsage();
    TestOrientFlagIndex();
    TestOrientFlagIndexFromVec();
    TestPackOrientReport();
    TestOrientHysteresis();

    TestOrientCommand();
    TestOrientRawCommand();
    TestMotionCommand();
    TestStatusLine();
    TestHelp();

    std::printf("%s: %d failure(s)\n", (gFailures == 0) ? "PASS" : "FAIL", gFailures);
    return (gFailures == 0) ? 0 : 1;
}

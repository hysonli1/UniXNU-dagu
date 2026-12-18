/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host test for the S3-2 Wave 1A SLPI SEE -> Hub/HID unit bridge
 * (package/drivers/Sensors/qcom/slpi/DaguSlpiBridgeCore.h).
 *
 * The header has no IOKit, no transport and no floating point, so this suite drives exactly the
 * code the kernel collector will run, with numbers taken off the live device:
 *
 *   1. the frozen unit contract (9807 milli-m/s^2 per g, 1000 milli-g per g, the -32767..+32767
 *      report range, the 100000 lux ceiling) and dagu_slpi_clamp_i16 on its boundaries;
 *   2. the accelerometer sign flip: a live flat face-up dagu reading (-364, -579, 9866) must
 *      become (+37, +59, -1006) mg -- the negate-and-divide is the whole point of the bridge, and
 *      a missing minus would make every HID axis report inverted gravity;
 *   3. the five exact cardinal gravity vectors, which are the values Apple's HID driver and
 *      CoreMotion treat as "portrait", "upside down", "landscape left", "landscape right" and
 *      "face up". They are also the same table DaguMotionCore.h synthesises for the motion
 *      persona, so a drift here is a physical/synthetic disagreement;
 *   4. the accelerometer saturating instead of wrapping at INT32_MAX / INT32_MIN, and the
 *      half-divisor rounding rule (truncation would under-report by one count);
 *   5. the gyroscope's 1:1 pass-through (no negation, no scale) plus its clamp;
 *   6. the magnetometer copy into DaguCompassSample, including null-pointer safety;
 *   7. the ambient-light milli-lux -> lux rounding, the zero/negative floor, the 100000 ceiling
 *      at both 200000000 and INT32_MAX (the INT32_MAX + 500 overflow path), and null safety.
 *
 * Build and run (the flags match package/drivers/Sensors/tests/run-host-tests.sh):
 *   clang++ -std=c++17 -Wall -Wextra -Werror -fno-exceptions -fno-rtti \
 *       -I package/core/Common \
 *       -I package/drivers/Sensors/hub \
 *       -I package/drivers/Sensors/simulated/motion \
 *       -I package/drivers/Sensors/qcom/slpi \
 *       package/drivers/Sensors/tests/sensors_slpi_bridge_test.cpp \
 *       -o /tmp/sensors_slpi_bridge_test && /tmp/sensors_slpi_bridge_test
 */
#include <cstdio>

#include "DaguSlpiBridgeCore.h"

static int gFail;
static int gPass;

#define CHECK(x)                                                    \
    do {                                                            \
        if (x) {                                                    \
            ++gPass;                                                \
        } else {                                                    \
            ++gFail;                                                \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); \
        }                                                           \
    } while (0)

/* Three field checks per vector, attributed to the caller's line. */
#define CHECK_VEC(actual, ex, ey, ez)                    \
    do {                                                 \
        const DaguMotionVec3 v_ = (actual);              \
        CHECK(v_.x == (INT16)(ex));                      \
        CHECK(v_.y == (INT16)(ey));                      \
        CHECK(v_.z == (INT16)(ez));                      \
    } while (0)

namespace {

/* ---------------------------------------------------------------------------------------------
 * 1. Frozen units and the shared clamp
 * ------------------------------------------------------------------------------------------- */
void test_contract()
{
    /* 1 g in each system. DAGU_SLPI_ACCEL_MG_PER_G must mirror DaguMotionCore.h's ONE_G. */
    CHECK(DAGU_SLPI_ACCEL_MG_PER_G == 1000);
    CHECK(DAGU_SLPI_ACCEL_MG_PER_G == (INT64)DAGU_MOTION_ONE_G);
    CHECK(DAGU_SLPI_ACCEL_ONE_G_MMPS2 == 9807);
    CHECK(DAGU_SLPI_ACCEL_HALF_MMPS2 == 4903);

    CHECK(DAGU_SLPI_AXIS_MAX == 32767);
    CHECK(DAGU_SLPI_AXIS_MIN == -32767);
    CHECK(DAGU_SLPI_ALS_LUX_MAX == 100000u);

    /* The clamp keeps in-range values untouched and saturates both ends, including the two
     * values the descriptor cannot express (+32768 / -32768). */
    CHECK(dagu_slpi_clamp_i16(0) == 0);
    CHECK(dagu_slpi_clamp_i16(1) == 1);
    CHECK(dagu_slpi_clamp_i16(-1) == -1);
    CHECK(dagu_slpi_clamp_i16(32767) == 32767);
    CHECK(dagu_slpi_clamp_i16(-32767) == -32767);
    CHECK(dagu_slpi_clamp_i16(32768) == 32767);
    CHECK(dagu_slpi_clamp_i16(-32768) == -32767);
    CHECK(dagu_slpi_clamp_i16(100000) == 32767);
    CHECK(dagu_slpi_clamp_i16(-100000) == -32767);
    CHECK(dagu_slpi_clamp_i16(INT32_MAX) == 32767);
    CHECK(dagu_slpi_clamp_i16(INT32_MIN) == -32767);
}

/* ---------------------------------------------------------------------------------------------
 * 2. Accelerometer: the live flat-face-up reading
 * ------------------------------------------------------------------------------------------- */
void test_accel_live()
{
    /* Captured from dagu lying flat, screen up: SEE proper acceleration in milli-m/s^2. */
    const DaguMotionVec3 v = dagu_slpi_accel_to_apple_mg(-364, -579, 9866);

    CHECK(v.x == (INT16)37);
    CHECK(v.y == (INT16)59);
    CHECK(v.z == (INT16)-1006);
    CHECK_VEC(v, 37, 59, -1006);

    /* Axis-level entry point agrees with the vector wrapper. */
    CHECK(dagu_slpi_accel_axis_to_apple_mg(-364) == 37);
    CHECK(dagu_slpi_accel_axis_to_apple_mg(-579) == 59);
    CHECK(dagu_slpi_accel_axis_to_apple_mg(9866) == -1006);

    /* A zero vector stays zero (no half-divisor drift at the origin). */
    CHECK_VEC(dagu_slpi_accel_to_apple_mg(0, 0, 0), 0, 0, 0);

    /* Round half away from zero, not truncation: half a g (4903.5 milli-m/s^2) lands on 500,
     * and a magnitude below half a count lands on 0. */
    CHECK(dagu_slpi_accel_axis_to_apple_mg(4903) == -500);
    CHECK(dagu_slpi_accel_axis_to_apple_mg(-4903) == 500);
    CHECK(dagu_slpi_accel_axis_to_apple_mg(1) == 0);
    CHECK(dagu_slpi_accel_axis_to_apple_mg(-1) == 0);
}

/* ---------------------------------------------------------------------------------------------
 * 3. Accelerometer: the exact cardinal gravity vectors
 * ------------------------------------------------------------------------------------------- */
void test_accel_cardinals()
{
    /* A perfectly still device reports +9807 along whichever body axis points UP (proper
     * acceleration is the table's normal force), so the HID value is -1000 on that axis. */
    CHECK_VEC(dagu_slpi_accel_to_apple_mg(0, 9807, 0), 0, -1000, 0);    /* portrait       */
    CHECK_VEC(dagu_slpi_accel_to_apple_mg(0, -9807, 0), 0, 1000, 0);    /* upside down    */
    CHECK_VEC(dagu_slpi_accel_to_apple_mg(9807, 0, 0), -1000, 0, 0);    /* landscape left */
    CHECK_VEC(dagu_slpi_accel_to_apple_mg(-9807, 0, 0), 1000, 0, 0);    /* landscape right*/
    CHECK_VEC(dagu_slpi_accel_to_apple_mg(0, 0, 9807), 0, 0, -1000);    /* face up        */
    CHECK_VEC(dagu_slpi_accel_to_apple_mg(0, 0, -9807), 0, 0, 1000);    /* face down      */

    /* The bridge's table must equal the synthetic motion persona's gravity table for the four
     * physical orientations, i.e. the hardware and the simulation cannot disagree. */
    {
        const DaguMotionVec3 p = dagu_motion_gravity_for_orient(DAGU_ORIENT_PORTRAIT);
        const DaguMotionVec3 a = dagu_slpi_accel_to_apple_mg(0, 9807, 0);
        CHECK(a.x == p.x && a.y == p.y && a.z == p.z);
    }
    {
        const DaguMotionVec3 g = dagu_motion_gravity_for_orient(DAGU_ORIENT_UPSIDE_DOWN);
        const DaguMotionVec3 a = dagu_slpi_accel_to_apple_mg(0, -9807, 0);
        CHECK(a.x == g.x && a.y == g.y && a.z == g.z);
    }
    {
        const DaguMotionVec3 g = dagu_motion_gravity_for_orient(DAGU_ORIENT_LANDSCAPE_LEFT);
        const DaguMotionVec3 a = dagu_slpi_accel_to_apple_mg(9807, 0, 0);
        CHECK(a.x == g.x && a.y == g.y && a.z == g.z);
    }
    {
        const DaguMotionVec3 g = dagu_motion_gravity_for_orient(DAGU_ORIENT_LANDSCAPE_RIGHT);
        const DaguMotionVec3 a = dagu_slpi_accel_to_apple_mg(-9807, 0, 0);
        CHECK(a.x == g.x && a.y == g.y && a.z == g.z);
    }
}

/* ---------------------------------------------------------------------------------------------
 * 4. Accelerometer: saturation, not wrap
 * ------------------------------------------------------------------------------------------- */
void test_accel_clamp()
{
    /* INT32_MIN is -2147483648: widening BEFORE negating is what keeps this defined, and the
     * result must be the positive rail, not a wrap to a negative value. */
    CHECK(dagu_slpi_accel_axis_to_apple_mg(INT32_MAX) == -32767);
    CHECK(dagu_slpi_accel_axis_to_apple_mg(INT32_MIN) == 32767);
    CHECK(dagu_slpi_accel_axis_to_apple_mg(-2147483647 - 1) == 32767);

    /* 1e6 milli-m/s^2 is ~102 g: off the scale in the negative direction. */
    CHECK(dagu_slpi_accel_axis_to_apple_mg(1000000) == -32767);
    CHECK(dagu_slpi_accel_axis_to_apple_mg(-1000000) == 32767);

    /* The all-rails vector, as an unclamped multiply would have produced garbage here. */
    CHECK_VEC(dagu_slpi_accel_to_apple_mg(INT32_MIN, INT32_MAX, INT32_MIN),
              32767, -32767, 32767);
    CHECK_VEC(dagu_slpi_accel_to_apple_mg(INT32_MAX, INT32_MIN, INT32_MAX),
              -32767, 32767, -32767);
}

/* ---------------------------------------------------------------------------------------------
 * 5. Gyroscope: 1:1
 * ------------------------------------------------------------------------------------------- */
void test_gyro()
{
    /* Live idle reading: milli-rad/s, same axes as CMRotationRate. Signs must survive. */
    CHECK_VEC(dagu_slpi_gyro_to_hid_mrads(-2, -11, 2), -2, -11, 2);

    /* Positive values stay positive (no hidden negation) and the scale is untouched. */
    CHECK_VEC(dagu_slpi_gyro_to_hid_mrads(100, 200, 300), 100, 200, 300);

    /* In-range rails pass through byte-identically. */
    CHECK_VEC(dagu_slpi_gyro_to_hid_mrads(32767, -32767, 0), 32767, -32767, 0);

    /* Out-of-range saturates on the matching side; +-32768 is outside the descriptor. */
    CHECK(dagu_slpi_gyro_to_hid_mrads(50000, -50000, 0).x == 32767);
    CHECK(dagu_slpi_gyro_to_hid_mrads(50000, -50000, 0).y == -32767);
    CHECK(dagu_slpi_gyro_to_hid_mrads(32768, -32768, 0).x == 32767);
    CHECK(dagu_slpi_gyro_to_hid_mrads(32768, -32768, 0).y == -32767);
    CHECK(dagu_slpi_gyro_to_hid_mrads(INT32_MAX, INT32_MIN, INT32_MAX).x == 32767);
    CHECK(dagu_slpi_gyro_to_hid_mrads(INT32_MAX, INT32_MIN, INT32_MAX).y == -32767);
}

/* ---------------------------------------------------------------------------------------------
 * 6. Magnetometer
 * ------------------------------------------------------------------------------------------- */
void test_mag()
{
    /* Captured on the live device: milli-uT around the same body axes as the sample struct. */
    DaguCompassSample s;
    s.valid = FALSE;
    s.xMilliUT = 1;
    s.yMilliUT = 1;
    s.zMilliUT = 1;
    s.seq = 77u;

    dagu_slpi_mag_to_sample(-4255, -94284, 73117, &s);

    CHECK(s.valid == TRUE);
    CHECK(s.xMilliUT == -4255);
    CHECK(s.yMilliUT == -94284);
    CHECK(s.zMilliUT == 73117);
    CHECK(s.seq == 0u);

    /* Full INT32 range survives untouched: the field is INT32 on both sides, no clamp. */
    {
        DaguCompassSample e;
        dagu_slpi_mag_to_sample(INT32_MIN, INT32_MAX, 0, &e);
        CHECK(e.valid == TRUE);
        CHECK(e.xMilliUT == INT32_MIN);
        CHECK(e.yMilliUT == INT32_MAX);
        CHECK(e.zMilliUT == 0);
    }

    /* Null pointer is ignored, not dereferenced. */
    dagu_slpi_mag_to_sample(1, 2, 3, nullptr);
    CHECK(true);
}

/* ---------------------------------------------------------------------------------------------
 * 7. Ambient light
 * ------------------------------------------------------------------------------------------- */
void test_als()
{
    DaguAlsSample a;

    /* Live reading: 57600 milli-lux = 57.6 lux -> 58 whole lux, with every other field clear. */
    a.valid = FALSE;
    a.lux = 12345u;
    a.cctKelvin = 6500u;
    a.rawCh[0] = 1u;
    a.rawCh[1] = 2u;
    a.rawCh[2] = 3u;
    a.rawCh[3] = 4u;
    a.seq = 99u;

    dagu_slpi_als_to_sample(57600, &a);

    CHECK(a.valid == TRUE);
    CHECK(a.lux == 58u);
    CHECK(a.cctKelvin == 0u);
    CHECK(a.rawCh[0] == 0u);
    CHECK(a.rawCh[1] == 0u);
    CHECK(a.rawCh[2] == 0u);
    CHECK(a.rawCh[3] == 0u);
    CHECK(a.seq == 0u);

    /* Zero and negative readings floor at 0 lux (never a wrapped UINT32). */
    dagu_slpi_als_to_sample(0, &a);
    CHECK(a.valid == TRUE);
    CHECK(a.lux == 0u);
    dagu_slpi_als_to_sample(-5000, &a);
    CHECK(a.valid == TRUE);
    CHECK(a.lux == 0u);
    dagu_slpi_als_to_sample(-1, &a);
    CHECK(a.lux == 0u);

    /* Round half up on the milli->whole step. */
    dagu_slpi_als_to_sample(499, &a);
    CHECK(a.lux == 0u);
    dagu_slpi_als_to_sample(500, &a);
    CHECK(a.lux == 1u);
    dagu_slpi_als_to_sample(57499, &a);
    CHECK(a.lux == 57u);
    dagu_slpi_als_to_sample(57500, &a);
    CHECK(a.lux == 58u);

    /* The hub's 100000 lux ceiling, from an absurd but legal reading and from INT32_MAX -- the
     * latter is the INT32_MAX + 500 overflow path, which only the INT64 widening saves. */
    dagu_slpi_als_to_sample(200000000, &a);
    CHECK(a.valid == TRUE);
    CHECK(a.lux == 100000u);
    CHECK(a.lux == DAGU_SLPI_ALS_LUX_MAX);
    dagu_slpi_als_to_sample(INT32_MAX, &a);
    CHECK(a.lux == 100000u);
    dagu_slpi_als_to_sample(100000000, &a);
    CHECK(a.lux == 100000u);

    /* Null pointer is ignored, not dereferenced. */
    dagu_slpi_als_to_sample(57600, nullptr);
    CHECK(true);
}

} /* namespace */

int main()
{
    test_contract();
    test_accel_live();
    test_accel_cardinals();
    test_accel_clamp();
    test_gyro();
    test_mag();
    test_als();

    if (gFail != 0) {
        std::printf("sensors_slpi_bridge_test: %d failure(s), %d check(s) passed\n", gFail, gPass);
        return 1;
    }
    std::printf("sensors_slpi_bridge_test: PASS (%d checks)\n", gPass);
    return 0;
}

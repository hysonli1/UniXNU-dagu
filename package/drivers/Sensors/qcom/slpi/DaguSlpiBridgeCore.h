/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* dagu S3-2 Wave 1A: the pure integer SLPI SEE -> Hub / Apple HID unit bridge.
 *
 * One job, deliberately: turn a Qualcomm SEE sample (the `accel`, `gyro`, `mag` and
 * `ambient_light` outputs the sns_client reports carry) into the exact integer units the two
 * consumers downstream expect -- DaguMotionVec3 for the synthetic motion HID, and
 * DaguCompassSample / DaguAlsSample for the sensor hub. No IOKit, no MMIO, no transport, no
 * allocation, no globals, no floating point: the collector owns the SEE session and calls these
 * inline helpers, and the host test drives the same functions with live-device numbers.
 *
 * ---- 1. Accelerometer: a_proper vs Apple's -a_proper --------------------
 *
 * Qualcomm SEE `accel` reports **proper acceleration**, a_proper = a_linear - g, in m/s^2,
 * scaled x1000 (milli-m/s^2) by QcomSee.h. Flat, face-up on dagu the Z axis therefore reads
 * +9807 (1 g = 9.80665 m/s^2 -> 9807 milli-m/s^2), not -9807: the part measures the normal
 * force the table exerts on it.
 *
 * Apple iPadOS does NOT consume that. The IOHIDEventDriver / CoreMotion accelerometer HID
 * collection (usage page 0x20, usage 0x73, Unit Exponent -3) expects milli-g (1 g == 1000,
 * exactly DAGU_MOTION_ONE_G) carrying -a_proper / g0:
 *   flat face-up          -> (0,    0, -1000)
 *   portrait, upright     -> (0, -1000,    0)
 *   upside-down           -> (0, +1000,    0)
 *   landscape left        -> (-1000, 0,   0)
 *   landscape right       -> (+1000, 0,   0)
 * These are the same vectors DaguMotionCore.h synthesises for the motion persona, so the
 * physical and the synthetic path agree by construction: dagu_slpi_accel_to_apple_mg(0,0,9807)
 * == dagu_motion_gravity_for_orient(DAGU_ORIENT_PORTRAIT)-rotated semantics, i.e. the -Z pair
 * of the table above.
 *
 * So EVERY axis is negated and divided by g0 = 9807, with symmetric rounding:
 *
 *     mg = round_symmetric(-milliMps2 * 1000 / 9807)
 *
 * The multiplication happens in INT64 (INT32 x 1000 overflows for |a| > ~2.1 g), and the
 * rounding adds half the divisor in the sign of the numerator, which is why +9807 gives exactly
 * -1000 and -9807 exactly +1000. A plain C `/` is truncation, i.e. rounding toward zero, which
 * would under-report every magnitude that is not an exact multiple; adding the half-divisor
 * instead makes the error <= 0.5 mg on both sides. There is no float anywhere in the chain,
 * for the same reason DaguMotionCore.h has none: the kernel compiles this file with
 * -mgeneral-regs-only and a `float` would be a compile error (or worse, a silent FPU trap).
 *
 * ---- 2. Gyroscope: 1:1, no negation --------------------------------------
 *
 * SEE `gyro` is angular velocity in rad/s scaled x1000 (milli-rad/s) around the SAME
 * right-hand +X/+Y/+Z body axes as Apple CMRotationRate, and Apple's gyro HID collection
 * (0x20/0x7a, Unit Exponent -3) also declares milli-rad/s. There is no frame change and no
 * scale change, so the only work is saturation to the INT16 report field.
 *
 * ---- 3. Magnetometer: 1:1 into milli-microtesla --------------------------
 *
 * SEE `mag` is magnetic field in uT scaled x1000 (milli-uT) around the same +X/+Y/+Z axes as
 * DaguCompassSample.{x,y,z}MilliUT (that struct is explicitly milli-microtesla == nanotesla).
 * Again a pure copy; the hub owns validity/seq, so the sample is published with valid = TRUE
 * and seq = 0 and the hub stamps the sequence when it accepts the update. The field is INT32
 * here and in the sample, so no clamp is applied -- a magnetometer that reports a value outside
 * INT32 is broken, and silently clipping it would hide that.
 *
 * ---- 4. Ambient light: milli-lux -> lux ----------------------------------
 *
 * SEE `ambient_light` carries lux in milli[0] scaled x1000 (milli-lux: 57600 == 57.6 lux).
 * DaguAlsSample.lux is whole lux 0..100000, so the conversion rounds half-up and saturates at
 * 100000. It is computed in INT64 because INT32_MAX + 500 overflows INT32 (UB, and the kernel
 * build runs with UBSan off -- this is what keeps the top of the range well-defined anyway).
 * cctKelvin and the four raw channels stay 0: SEE's ALS report carries no colour temperature
 * and no per-channel ADC words, and inventing them would make `sensor.status` lie.
 *
 * The clamp bound is +-32767 rather than the full INT16 range: the HID report packs each axis
 * as a signed 16-bit field and the descriptor's logical maximum is 32767, so -32768 is not a
 * value the sink can declare. Saturation here (instead of a wrap) means a violent shake reads
 * as "off the scale", never as a full-scale sample in the opposite direction.
 *
 * Like package/drivers/Sensors/simulated/motion/DaguMotionCore.h this is a C++ header (the
 * helpers use nullptr); every consumer is a .cpp driver or a host test, never a .c file.
 */
#ifndef DAGU_SLPI_BRIDGE_CORE_H
#define DAGU_SLPI_BRIDGE_CORE_H

#include "types.h"
#include "../../hub/DaguSensorTypes.h"
#include "../../simulated/motion/DaguMotionCore.h"

/* types.h deliberately does not define TRUE/FALSE (EDK2 and IOKit both bring their own); these
 * guards let the header sit next to either, exactly as DaguAdc5Core.h does. */
#ifndef TRUE
#define TRUE ((BOOL)1)
#endif
#ifndef FALSE
#define FALSE ((BOOL)0)
#endif

/* ---- the two unit systems, written down once ---------------------------- */

/* Apple accel HID: Unit Exponent -3, i.e. milli-g. 1 g is exactly 1000 counts, which is
 * DAGU_MOTION_ONE_G -- the constant the descriptor and the synthetic gravity table already
 * use, referenced here (not redefined) so a change there cannot desynchronise this file. */
#define DAGU_SLPI_ACCEL_MG_PER_G ((INT64)DAGU_MOTION_ONE_G)

/* SEE accel: milli-m/s^2, 1 g = 9.80665 m/s^2 -> 9807 milli-m/s^2. Integer 9807, not 9806.65:
 * the DSP's own milli scaling is already lossy, and the rounding below absorbs the 0.005. */
#define DAGU_SLPI_ACCEL_ONE_G_MMPS2 ((INT64)9807)

/* Half of the divisor above, 4903 (floor(9807/2)): added to a non-negative numerator and
 * subtracted from a negative one, this is the symmetric "round half away from zero" step. */
#define DAGU_SLPI_ACCEL_HALF_MMPS2 ((INT64)4903)

/* The signed 16-bit report field's usable range. -32768 is excluded on purpose: the HID
 * descriptor's logical minimum is -32767 and a value the descriptor cannot express is a bug,
 * not a sample. */
#define DAGU_SLPI_AXIS_MAX ((INT32)32767)
#define DAGU_SLPI_AXIS_MIN ((INT32)(-32767))

/* Whole-lux ceiling of DaguAlsSample.lux (the hub's documented range). */
#define DAGU_SLPI_ALS_LUX_MAX ((UINT32)100000u)

/* milli -> whole, and the half-unit that turns the division into round-half-up. */
#define DAGU_SLPI_ALS_MILLI_PER_LUX ((INT64)1000)
#define DAGU_SLPI_ALS_MILLI_HALF ((INT64)500)

/* ---- accelerometer: SEE milli-m/s^2 -> Apple milli-g ------------------- */

/* One axis, negated, scaled and rounded as documented at the top of the file.
 *
 * num is INT64 from the first operation: -(INT64)milliMps2 * 1000 cannot overflow even at
 * INT32_MIN (-2147483648 -> +2147483648000), and the half-divisor add below cannot either.
 * The division is on a value whose truncation now lands on the nearest integer, so the result
 * is the same for a given |milliMps2| regardless of sign. */
static inline INT16 dagu_slpi_accel_axis_to_apple_mg(INT32 milliMps2)
{
    INT64 num = -((INT64)milliMps2) * DAGU_SLPI_ACCEL_MG_PER_G;
    INT64 mg;

    if (num >= 0) {
        num += DAGU_SLPI_ACCEL_HALF_MMPS2;
    } else {
        num -= DAGU_SLPI_ACCEL_HALF_MMPS2;
    }

    mg = num / DAGU_SLPI_ACCEL_ONE_G_MMPS2;

    if (mg > (INT64)DAGU_SLPI_AXIS_MAX) {
        return (INT16)DAGU_SLPI_AXIS_MAX;
    }
    if (mg < (INT64)DAGU_SLPI_AXIS_MIN) {
        return (INT16)DAGU_SLPI_AXIS_MIN;
    }
    return (INT16)mg;
}

/* All three axes. The result is in the exact shape dagu_motion_pack_vec3_report() consumes,
 * so the SEE collector hands it straight to the sink without another conversion. */
static inline DaguMotionVec3 dagu_slpi_accel_to_apple_mg(INT32 x, INT32 y, INT32 z)
{
    DaguMotionVec3 v;

    v.x = dagu_slpi_accel_axis_to_apple_mg(x);
    v.y = dagu_slpi_accel_axis_to_apple_mg(y);
    v.z = dagu_slpi_accel_axis_to_apple_mg(z);
    return v;
}

/* ---- gyroscope: SEE milli-rad/s -> HID milli-rad/s --------------------- */

/* Saturate one signed sample into the report field's -32767..+32767. Used by the gyro path,
 * where the units already match and saturation is the only work. */
static inline INT16 dagu_slpi_clamp_i16(INT32 v)
{
    if (v > DAGU_SLPI_AXIS_MAX) {
        return (INT16)DAGU_SLPI_AXIS_MAX;
    }
    if (v < DAGU_SLPI_AXIS_MIN) {
        return (INT16)DAGU_SLPI_AXIS_MIN;
    }
    return (INT16)v;
}

/* All three axes: 1:1, same right-hand body frame, no negation and no scaling. */
static inline DaguMotionVec3 dagu_slpi_gyro_to_hid_mrads(INT32 x, INT32 y, INT32 z)
{
    DaguMotionVec3 v;

    v.x = dagu_slpi_clamp_i16(x);
    v.y = dagu_slpi_clamp_i16(y);
    v.z = dagu_slpi_clamp_i16(z);
    return v;
}

/* ---- magnetometer: SEE milli-uT -> DaguCompassSample -------------------- */

/* Fill the hub's compass sample from one SEE report. Null-safe (the caller may be a probe that
 * has no sink attached yet). seq = 0: the hub assigns the sequence on acceptance, and a
 * collector that pre-set it would make the seqlock look like it had already published. */
static inline VOID dagu_slpi_mag_to_sample(INT32 xMilliUT, INT32 yMilliUT, INT32 zMilliUT,
                                           DaguCompassSample *out)
{
    if (out == nullptr) {
        return;
    }

    out->valid = TRUE;
    out->xMilliUT = xMilliUT;
    out->yMilliUT = yMilliUT;
    out->zMilliUT = zMilliUT;
    out->seq = 0;
}

/* ---- ambient light: SEE milli-lux -> DaguAlsSample ---------------------- */

/* Fill the hub's ALS sample from one SEE report. milliLux <= 0 (or any negative reading, which
 * a saturated part can emit) becomes 0 lux, not a huge unsigned value: the cast to UINT32 must
 * happen only after the sign check. The 64-bit widening keeps INT32_MAX + 500 well-defined.
 * cctKelvin / rawCh are zero because SEE's ALS report carries neither -- see the header. */
static inline VOID dagu_slpi_als_to_sample(INT32 milliLux, DaguAlsSample *out)
{
    if (out == nullptr) {
        return;
    }

    out->valid = TRUE;
    out->cctKelvin = 0;
    out->rawCh[0] = 0;
    out->rawCh[1] = 0;
    out->rawCh[2] = 0;
    out->rawCh[3] = 0;
    out->seq = 0;

    if (milliLux <= 0) {
        out->lux = 0;
        return;
    }

    /* Round half-up in INT64, then clamp to the hub's documented 0..100000 lux range. The value
     * is strictly positive here, so the division truncates exactly the way round-half-up wants. */
    {
        INT64 lux = ((INT64)milliLux + DAGU_SLPI_ALS_MILLI_HALF) / DAGU_SLPI_ALS_MILLI_PER_LUX;

        if (lux > (INT64)DAGU_SLPI_ALS_LUX_MAX) {
            lux = (INT64)DAGU_SLPI_ALS_LUX_MAX;
        }
        out->lux = (UINT32)lux;
    }
}

#endif /* DAGU_SLPI_BRIDGE_CORE_H */

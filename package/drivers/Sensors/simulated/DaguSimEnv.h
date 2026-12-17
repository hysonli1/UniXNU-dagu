/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Sensors hub simulation environment: the safe defaults, the range clamps and the pure
 * source arbitration every S1-A channel shares.
 *
 * This header is the whole "what does the bench see when no physical collector exists"
 * policy, kept out of the hub so it can be exercised (and unit-tested) on its own:
 *
 *   - defaults:  one plausible, obviously synthetic value per channel -- 300 lux / 6500 K,
 *                a 50 uT field, 32.000 C, 1013.25 hPa, "not near". They are chosen to be
 *                *recognisable*, so a log line or a HID trace that still says 300 lux is
 *                immediately identifiable as "no real sensor behind this";
 *   - clamps:    the one place a range is enforced, so `sensor.temp 999999` cannot walk a
 *                weird value into a HID report. Same bounds the physical units' datasheets
 *                promise (LSM6DSO -40..+125 C, generic ALS 0..100000 lux, barometer
 *                300..1200 hPa, ToF 0..1000 mm);
 *   - arbitration: `dagu_sensor_select_source()` is the entire AUTO/HW/SIM/OFF rule. It is
 *                a pure function of (mode, hwValid, simValid), so the hub's snapshot, the
 *                effective getters and the host test all agree by construction.
 *
 * Deliberately no IOKit, no MMIO and no floating point: every value is an integer in the
 * engineering unit DaguSensorTypes.h froze, and every symbol here is `static inline`, so
 * this header adds no global and no static constructor to the kernel object.
 *
 * The hub seeds the five `sim` slots from here on the first dagu_sensor_hub_init(), which
 * is what makes `DAGU_SRC_AUTO` a seamless fallback on a device with no SLPI/TSENS
 * collector rather than an empty report.
 */
#ifndef DAGU_SIM_ENV_H
#define DAGU_SIM_ENV_H

#include "types.h"
#include "../hub/DaguSensorTypes.h"

namespace dagu_simenv {

/* ---- seeded defaults (the bench value every sim slot starts at) ---- */

constexpr UINT32 kAlsLux        = 300u;    /* dim indoor light, well inside the clamp */
constexpr UINT32 kAlsCctKelvin  = 6500u;   /* D65-ish white */
constexpr INT32  kCompassXMilliUT = 0;     /* a 50 uT field pointing down/forward */
constexpr INT32  kCompassYMilliUT = 25000;
constexpr INT32  kCompassZMilliUT = -40000;
constexpr INT32  kTempMilliC    = 32000;   /* 32.000 C */
constexpr BOOL   kProxNear      = false;   /* nothing in front of the screen */
constexpr UINT16 kProxDistMm    = 50u;
constexpr UINT32 kBaroPascal    = 101325u; /* 1013.25 hPa, sea level */
constexpr INT32  kBaroTempMilliC = 32000;

/* ---- clamp bounds (datasheet-shaped, enforced only through the helpers below) ---- */

constexpr UINT32 kAlsLuxMax       = 100000u;
constexpr UINT32 kAlsCctMax       = 100000u;
constexpr INT32  kTempMilliCMin   = -40000;   /* -40.000 C */
constexpr INT32  kTempMilliCMax   = 125000;   /* +125.000 C */
constexpr UINT32 kBaroPascalMin   = 30000u;   /* 300 hPa */
constexpr UINT32 kBaroPascalMax   = 120000u;  /* 1200 hPa */
constexpr UINT16 kProxDistMmMax   = 1000u;
constexpr INT32  kCompassMilliUTMax = 4000000; /* +-4000 uT, far beyond any field */

static inline UINT32 ClampAlsLux(UINT32 lux)
{
    return (lux > kAlsLuxMax) ? kAlsLuxMax : lux;
}

static inline UINT32 ClampAlsCct(UINT32 kelvin)
{
    return (kelvin > kAlsCctMax) ? kAlsCctMax : kelvin;
}

static inline INT32 ClampTempMilliC(INT32 milliC)
{
    if (milliC < kTempMilliCMin) {
        return kTempMilliCMin;
    }
    if (milliC > kTempMilliCMax) {
        return kTempMilliCMax;
    }
    return milliC;
}

static inline UINT32 ClampBaroPascal(UINT32 pascal)
{
    if (pascal < kBaroPascalMin) {
        return kBaroPascalMin;
    }
    return (pascal > kBaroPascalMax) ? kBaroPascalMax : pascal;
}

static inline UINT16 ClampProxDistMm(UINT32 distMm)
{
    return (distMm > (UINT32)kProxDistMmMax) ? kProxDistMmMax : (UINT16)distMm;
}

static inline INT32 ClampCompassMilliUT(INT32 milliUT)
{
    if (milliUT < -kCompassMilliUTMax) {
        return -kCompassMilliUTMax;
    }
    return (milliUT > kCompassMilliUTMax) ? kCompassMilliUTMax : milliUT;
}

/* ---- default samples: valid, seeded and sequence 1 (the hub takes the counter from here) ---- */

static inline DaguAlsSample MakeAlsSample(VOID)
{
    DaguAlsSample s{};
    s.valid = true;
    s.lux = kAlsLux;
    s.cctKelvin = kAlsCctKelvin;
    s.rawCh[0] = 0u;
    s.rawCh[1] = 0u;
    s.rawCh[2] = 0u;
    s.rawCh[3] = 0u;
    s.seq = 1u;
    return s;
}

static inline DaguCompassSample MakeCompassSample(VOID)
{
    DaguCompassSample s{};
    s.valid = true;
    s.xMilliUT = kCompassXMilliUT;
    s.yMilliUT = kCompassYMilliUT;
    s.zMilliUT = kCompassZMilliUT;
    s.seq = 1u;
    return s;
}

static inline DaguTempSample MakeTempSample(VOID)
{
    DaguTempSample s{};
    s.valid = true;
    s.milliC = kTempMilliC;
    s.seq = 1u;
    return s;
}

static inline DaguProxSample MakeProxSample(VOID)
{
    DaguProxSample s{};
    s.valid = true;
    s.near = kProxNear;
    s.distMm = kProxDistMm;
    s.seq = 1u;
    return s;
}

static inline DaguBaroSample MakeBaroSample(VOID)
{
    DaguBaroSample s{};
    s.valid = true;
    s.pascal = kBaroPascal;
    s.tempMilliC = kBaroTempMilliC;
    s.seq = 1u;
    return s;
}

} /* namespace dagu_simenv */

/* The entire source arbitration rule (design 3.2), as one pure function:
 *
 *   AUTO (default)  hw when the physical slot has a valid sample, else sim, else none;
 *   HW              hw only -- `!hw.valid` means "no output", never a silent sim fallback,
 *                   because an operator forcing HW is debugging the physical path;
 *   SIM             sim only -- this is what `sensor.als/mag/temp/prox/baro` switch to, so a
 *                   bench injection overrides a live physical sample immediately;
 *   OFF             none -- the sink stops reporting this channel.
 *
 * An out-of-range mode byte is treated as AUTO: a corrupted mode must not be able to
 * silence a channel, and AUTO is the value the ABI assigns to 0 anyway. */
static inline DaguSensorActiveSource dagu_sensor_select_source(UINT8 mode, BOOL hwValid,
                                                              BOOL simValid)
{
    const BOOL hw = (hwValid != false);
    const BOOL sim = (simValid != false);

    switch (mode) {
    case (UINT8)DAGU_SRC_HW:
        return hw ? DAGU_ACTIVE_HW : DAGU_ACTIVE_NONE;
    case (UINT8)DAGU_SRC_SIM:
        return sim ? DAGU_ACTIVE_SIM : DAGU_ACTIVE_NONE;
    case (UINT8)DAGU_SRC_OFF:
        return DAGU_ACTIVE_NONE;
    default: /* DAGU_SRC_AUTO and any unknown value */
        break;
    }

    if (hw) {
        return DAGU_ACTIVE_HW;
    }
    if (sim) {
        return DAGU_ACTIVE_SIM;
    }
    return DAGU_ACTIVE_NONE;
}

#endif /* DAGU_SIM_ENV_H */

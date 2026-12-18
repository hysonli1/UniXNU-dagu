/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Sensors hub: the frozen sample ABI between the collectors and the hub.
 *
 * package/Sensors is a **sensor-only** tree. The battery stack (BQ27Z561 fuel gauge,
 * PM8150B/qpnp-smb5 charger mirror, IOPMPowerSource) lives in package/Power/battery and
 * package/Power/charging; nothing here samples, caches or formats a battery value any more.
 * What is left is the hall switches (qcom/hall), the synthetic motion HID
 * (simulated/motion) and the S1-A environment/attitude channels, and this header is the
 * only shared contract between them and the hub.
 *
 * Collectors (package/Sensors/qcom/hall/DaguHall.cpp, the S2 tsens/adc5 pair, the S3 SLPI
 * client) fill their sample struct once per poll; DaguSensorHub merges it into a
 * DaguSensorSnapshot. Keeping the struct here -- pure types.h, no IOKit, no MMIO, no
 * floating point -- means the host test compiles the same layout the kernel reports, and
 * means a collector never has to include IOKit (or a hardware address) to hand its data
 * over.
 *
 * Field semantics are the raw register meanings, not iPad-visible units:
 *   - DaguHallSample.rawLid / rawTablet are the TLMM `io` register bits the board was read
 *     from (ACTIVE_LOW, so a closed lid reads 0 and gets inverted into lidClosed);
 *   - every S1-A sample is integer engineering units (lux, milli-microtesla, milli-degree
 *     Celsius, pascal, millimetre) -- never a float -- so the exact same value crosses the
 *     hub, the HWMonitor slot and a Wave 2 HID report without a rounding step.
 *
 * This file is the P0 contract: fields may be appended at the end, existing fields may not be
 * reordered or repurposed without touching every collector at once.
 */
#ifndef DAGU_SENSOR_TYPES_H
#define DAGU_SENSOR_TYPES_H

#include "types.h"

/* Which collectors the boot-arg probe brought up (`dagu-sensors=<mask>`). The hub only
 * reports this mask; it does not decide -- each collector installs itself.
 *
 * Bits 1 and 2 are **retired**: they used to select the fuel gauge and the PMIC charger
 * mirror, both of which moved to package/Power/battery. They are deliberately left unnamed
 * and unclaimed so the committed `dagu-sensors=15` in board.toml keeps selecting every
 * collector this tree still has (hall = bit 0, motion = bit 3) without a board change. */
enum {
    DAGU_SENS_HALL   = (1u << 0),
    DAGU_SENS_MOTION = (1u << 3),
    DAGU_SENS_DEFAULT = (DAGU_SENS_HALL | DAGU_SENS_MOTION)
};

/* S1-A: the environment/attitude channels the hub now arbitrates between a physical
 * collector (`hw` slot) and the injectable simulation (`sim` slot). Appended after the two
 * bits above, so every committed mask value keeps its meaning: `dagu-sensors=15` still
 * selects exactly hall+motion. Bits 9/10 reserve the S2 AP-thermal (TSENS + PMIC ADC5) and
 * S3 SLPI collectors; they are named here so the probe and the sink share one spelling, but
 * nothing sets them yet. */
enum {
    DAGU_SENS_ALS        = (1u << 4),
    DAGU_SENS_COMPASS    = (1u << 5),
    DAGU_SENS_TEMP       = (1u << 6),
    DAGU_SENS_PROX       = (1u << 7),
    DAGU_SENS_BARO       = (1u << 8),
    DAGU_SENS_AP_THERMAL = (1u << 9),
    DAGU_SENS_SLPI       = (1u << 10),
    DAGU_SENS_REAR_ALS   = (1u << 11)
};

/* Channel identity for the per-kind hub APIs (set_source / update_*_hw|sim /
 * get_effective_*). Positions are ABI: append only, never renumber. */
enum DaguSensorKind : UINT8 {
    DAGU_SENSOR_KIND_ALS = 0,
    DAGU_SENSOR_KIND_COMPASS,
    DAGU_SENSOR_KIND_TEMP,
    DAGU_SENSOR_KIND_PROX,
    DAGU_SENSOR_KIND_BARO,
    /* S3-2 Wave 1B: the motion channel. Appended after BARO, so every existing kind keeps its
     * number and `DAGU_SENSOR_KIND_COUNT` still bounds every per-kind array. It has no `sim` slot:
     * the synthetic side is the HID driver's own orient -> gravity table, which is always valid. */
    DAGU_SENSOR_KIND_MOTION,
    /* S3-3: the SLPI rear (world-facing, Rohm BU27030) ambient-light channel. Hardware-only
     * (no synthetic slot), folded into the standard channel arbitration model so `sensor.src`
     * and any future CBRearALSModule HID consumer use the same contract as every other sensor. */
    DAGU_SENSOR_KIND_REAR_ALS,
    DAGU_SENSOR_KIND_COUNT
};

/* Per-channel source arbitration (design 3.2). The mode is what an operator sets
 * (`sensor.src`); the active source is what the hub resolved from it plus both slots'
 * validity. AUTO is the default: a physical sample wins, otherwise the simulation answers,
 * which is what lets a build with no SLPI/TSENS collector still report a plausible value. */
enum DaguSensorSourceMode : UINT8 {
    DAGU_SRC_AUTO = 0,
    DAGU_SRC_HW   = 1,
    DAGU_SRC_SIM  = 2,
    DAGU_SRC_OFF  = 3
};

enum DaguSensorActiveSource : UINT8 {
    DAGU_ACTIVE_NONE = 0,
    DAGU_ACTIVE_HW   = 1,
    DAGU_ACTIVE_SIM  = 2
};

/* Two hall switches (lid, tablet/stand) after the collector's 3-sample debounce. */
struct DaguHallSample {
    BOOL   valid;        /* at least one settled read since boot */
    BOOL   lidClosed;    /* settled lid state, already inverted for ACTIVE_LOW */
    BOOL   tabletMode;   /* settled tablet/stand state, already inverted */
    UINT8  overrideMode; /* 0 = auto, 1 = forced open, 2 = forced closed */
    UINT32 rawLid;       /* last raw TLMM `io` bit for GPIO 110 */
    UINT32 rawTablet;    /* last raw TLMM `io` bit for GPIO 121 */
};

/* ---- S1-A unified sample units (all integers, zero floating point) -------
 *
 * `seq` is assigned by the hub, not by the collector: it increments on every accepted
 * update of that slot, so a consumer that keeps the last `seq` it acted on can tell a
 * refreshed sample from a stale one without comparing payloads. It is deliberately the last
 * field of every sample so a partial publish is visible as a sequence jump, never as a
 * mangled payload. */

/* `lux` 0..100000, `cctKelvin` 0 = the source cannot estimate a colour temperature,
 * `rawCh[4]` = the sensor's four raw ADC channels (0 when the source has none). */
struct DaguAlsSample {
    BOOL   valid;
    UINT32 lux;
    UINT32 cctKelvin;
    UINT32 rawCh[4];
    UINT32 seq;
};

/* Milli-microtesla (= nanotesla): 50 uT = 50000. Signed because a field vector has a
 * direction; the hub never normalises, the HID sink applies the descriptor's exponent. */
struct DaguCompassSample {
    BOOL   valid;
    INT32  xMilliUT;
    INT32  yMilliUT;
    INT32  zMilliUT;
    UINT32 seq;
};

/* Milli-degree Celsius: 32.000 C = 32000, the same unit TSENS (0.1 C) and the PMIC ADC5
 * conversions land in, so a physical collector never divides. */
struct DaguTempSample {
    BOOL   valid;
    INT32  milliC;
    UINT32 seq;
};

/* `near` is the presence edge the touch/display stack reacts to; `distMm` is the raw
 * time-of-flight distance (0 when the part only reports a binary edge). */
struct DaguProxSample {
    BOOL   valid;
    BOOL   near;
    UINT16 distMm;
    UINT32 seq;
};

/* `pascal`: 1013.25 hPa = 101325; `tempMilliC` is the barometer's own die temperature. */
struct DaguBaroSample {
    BOOL   valid;
    UINT32 pascal;
    INT32  tempMilliC;
    UINT32 seq;
};

/* One arbitrated channel: both slots, the operator's mode and the source the hub resolved
 * from them. `active` is recomputed on every write, so a reader of the snapshot sees the
 * same answer `dagu_sensor_hub_get_effective_*()` would return (that API recomputes it
 * anyway, which is why the field is informational). */
struct DaguAlsChannel {
    DaguAlsSample          hw;
    DaguAlsSample          sim;
    DaguSensorSourceMode   mode;
    DaguSensorActiveSource active;
};

struct DaguCompassChannel {
    DaguCompassSample      hw;
    DaguCompassSample      sim;
    DaguSensorSourceMode   mode;
    DaguSensorActiveSource active;
};

struct DaguTempChannel {
    DaguTempSample         hw;
    DaguTempSample         sim;
    DaguSensorSourceMode   mode;
    DaguSensorActiveSource active;
};

struct DaguProxChannel {
    DaguProxSample         hw;
    DaguProxSample         sim;
    DaguSensorSourceMode   mode;
    DaguSensorActiveSource active;
};

struct DaguBaroChannel {
    DaguBaroSample         hw;
    DaguBaroSample         sim;
    DaguSensorSourceMode   mode;
    DaguSensorActiveSource active;
};

/* S3-2 Wave 1B: the hardware motion sample, in the HID report's own units so the sink never
 * converts. `accel*` is milli-g (the accel collection's Unit Exponent -3: 1 g = 1000), `gyro*` is
 * milli-radian/s. `hasGyro` is the LSM6DSO's "this sample carried a rate" flag -- a collector that
 * only drained the accel FIFO must leave it FALSE, because a zero rate and "no rate" are different
 * facts and only the latter may publish a still gyro report. `seq` is stamped by the hub, exactly
 * like every other channel's sample. */
struct DaguMotionHwSample {
    BOOL   valid;
    BOOL   hasGyro;
    INT16  accelX;   /* Apple HID milli-g (1g = 1000) */
    INT16  accelY;
    INT16  accelZ;
    INT16  gyroX;    /* milli-rad/s */
    INT16  gyroY;
    INT16  gyroZ;
    UINT32 seq;
};

/* The motion channel is arbitrated like the five above, but its synthetic side is not a sample
 * struct in the snapshot: it is the sink's own orientation table. So the channel carries only the
 * hw slot plus the mode/active pair; a reader resolves the synthetic side through
 * dagu_motion_gravity_for_orient() and only ever needs the hardware sample from here. */
struct DaguMotionHwChannel {
    DaguMotionHwSample     hw;
    DaguSensorSourceMode   mode;
    DaguSensorActiveSource active;
};

/* Hardware-only rear ambient light channel (Rohm BU27030 via SLPI SEE). Arbitrated through the
 * same mode/active rules as every other channel (with simValid == false, so AUTO/HW resolve to
 * HW when a live sample is present and NONE/OFF otherwise). */
struct DaguRearAlsChannel {
    DaguAlsSample          hw;
    DaguSensorSourceMode   mode;
    DaguSensorActiveSource active;
};

/* The merged sensor view handed to the reporting layer and to `sensor.status`. pollCount is
 * monotonic since dagu_sensor_hub_init(); the hall sample is the last good value. The five
 * S1-A channels are appended after it: their `sim` slots are seeded with DaguSimEnv.h
 * defaults and their `mode` starts at DAGU_SRC_AUTO, so a boot with no physical collector
 * still answers with the simulated value instead of "no data". */
struct DaguSensorSnapshot {
    UINT32             activeMask;
    UINT32             pollCount;   /* hall poll rounds = the hub's 25 Hz heartbeat */
    DaguHallSample     hall;
    DaguAlsChannel     als;
    DaguCompassChannel compass;
    DaguTempChannel    temp;
    DaguProxChannel    prox;
    DaguBaroChannel    baro;
    /* S3-2 Wave 1B, appended last so every existing offset is unchanged. */
    DaguMotionHwChannel motionHw;
    /* S3-3, appended last: the SLPI rear (world-facing, Rohm BU27030) ALS channel. */
    DaguRearAlsChannel  rearAls;
};

#endif /* DAGU_SENSOR_TYPES_H */

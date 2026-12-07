/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* M1 Sensors Hub P0-1: the frozen sample ABI between the collectors and the hub.
 *
 * Collectors (package/Sensors/dagu/DaguHall, package/Sensors/dagu/DaguFuelGauge,
 * package/Sensors/qcom/DaguPmicPower) each own one of the sample structs below and fill it
 * once per poll; DaguSensorHub only merges them into a DaguSensorSnapshot. Keeping the
 * structs here -- pure types.h, no IOKit, no MMIO, no floating point -- means the host test
 * compiles the same layout the kernel reports, and means a collector never has to include
 * another collector's header (or IOKit, or a hardware address) to hand its data over.
 *
 * Field semantics are the raw register meanings, not iPad-visible units:
 *   - DaguHallSample.rawLid / rawTablet are the TLMM `io` register bits the board was read
 *     from (ACTIVE_LOW, so a closed lid reads 0 and gets inverted into lidClosed).
 *   - DaguFuelSample.voltageMv/currentMa/tempDeciC are the BQ27Z561 units (mV, mA signed,
 *     0.1 degC) with no rounding: the hub formats them, the collector never does.
 *   - DaguPmicSample.chgr/apsd/qc/powerPath/chgrFault/jeita registers are left as the raw
 *     bring-up session can compare them against the Android dump field by field.
 *
 * This file is the P0 contract: fields may be appended at the end, existing fields may not
 * be reordered or repurposed without touching every collector at once.
 */
#ifndef DAGU_SENSOR_TYPES_H
#define DAGU_SENSOR_TYPES_H

#include "types.h"

/* Which collectors the boot-arg probe brought up (`dagu-sensors=<mask>`). The hub only
 * reports this mask; it does not decide -- each collector installs itself. P0 ships hall +
 * fuel + PMIC, motion is listed here so P0-4 can be enabled without another header edit. */
enum {
    DAGU_SENS_HALL   = (1u << 0),
    DAGU_SENS_FUEL   = (1u << 1),
    DAGU_SENS_PMIC   = (1u << 2),
    DAGU_SENS_MOTION = (1u << 3),
    DAGU_SENS_P0_DEFAULT = (DAGU_SENS_HALL | DAGU_SENS_FUEL | DAGU_SENS_PMIC)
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

/* One BQ27Z561 read (master path over SE13; the slave path over SE0 feeds the same struct). */
struct DaguFuelSample {
    BOOL   valid;
    UINT8  gaugesOnline; /* bit0 = master gauge answered, bit1 = slave gauge answered */
    UINT8  rsocPct;      /* 0..100 */
    UINT8  reserved0;    /* pad: keeps the 16-bit block below on an even offset */
    UINT16 voltageMv;
    INT32  currentMa;    /* signed: negative = discharging */
    INT32  avgCurrentMa;
    INT16  tempDeciC;    /* 0.1 degC, signed */
    UINT16 remMah;
    UINT16 fccMah;
    UINT16 designMah;
    UINT16 cycleCount;
    UINT16 tteMin;       /* time-to-empty, minutes; 0xffff = not estimated */
    UINT16 ttfMin;       /* time-to-full */
    UINT16 flagsMaster;  /* raw BQ27Z561 Flags() of the master gauge */
    UINT16 flagsSlave;   /* raw Flags() of the slave gauge, 0 when absent */
};

/* One qpnp-smb5 (PM8150B) charger read. */
struct DaguPmicSample {
    BOOL  valid;
    BOOL  usbinPresent;
    BOOL  isCharging;
    BOOL  isFull;
    BOOL  hasFault;
    UINT8 chgrStatus;
    UINT8 apsdStatus;
    UINT8 apsdResult;
    UINT8 qcStatus;
    UINT8 powerPath;
    UINT8 chgrFault;
    UINT8 jeitaTemp;
};

/* The merged view handed to the reporting layer and to `sensor.status`. Counters are
 * monotonic since dagu_sensor_hub_init(); samples are the last good value per collector. */
struct DaguSensorSnapshot {
    UINT32          activeMask;
    UINT32          pollCount;   /* hall poll rounds = the hub's 10 ms heartbeat */
    UINT32          fuelErrors;  /* update_fuel(ok = false) calls */
    UINT32          pmicErrors;  /* update_pmic(ok = false) calls */
    DaguHallSample  hall;
    DaguFuelSample  fuel;
    DaguPmicSample  pmic;
};

#endif /* DAGU_SENSOR_TYPES_H */

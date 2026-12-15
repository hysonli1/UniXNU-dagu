/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Sensors hub: the frozen sample ABI between the collectors and the hub.
 *
 * package/Sensors is a **sensor-only** tree. The battery stack (BQ27Z561 fuel gauge,
 * PM8150B/qpnp-smb5 charger mirror, IOPMPowerSource) lives in package/Power/battery and
 * package/Power/charging; nothing here samples, caches or formats a battery value any more.
 * What is left is the hall switches (qcom/hall) and the synthetic motion HID
 * (simulated/motion), and this header is the only shared contract between them and the hub.
 *
 * Collectors (package/Sensors/qcom/hall/DaguHall.cpp) fill their sample struct once per poll;
 * DaguSensorHub merges it into a DaguSensorSnapshot. Keeping the struct here -- pure types.h,
 * no IOKit, no MMIO, no floating point -- means the host test compiles the same layout the
 * kernel reports, and means a collector never has to include IOKit (or a hardware address) to
 * hand its data over.
 *
 * Field semantics are the raw register meanings, not iPad-visible units:
 *   - DaguHallSample.rawLid / rawTablet are the TLMM `io` register bits the board was read
 *     from (ACTIVE_LOW, so a closed lid reads 0 and gets inverted into lidClosed).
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

/* Two hall switches (lid, tablet/stand) after the collector's 3-sample debounce. */
struct DaguHallSample {
    BOOL   valid;        /* at least one settled read since boot */
    BOOL   lidClosed;    /* settled lid state, already inverted for ACTIVE_LOW */
    BOOL   tabletMode;   /* settled tablet/stand state, already inverted */
    UINT8  overrideMode; /* 0 = auto, 1 = forced open, 2 = forced closed */
    UINT32 rawLid;       /* last raw TLMM `io` bit for GPIO 110 */
    UINT32 rawTablet;    /* last raw TLMM `io` bit for GPIO 121 */
};

/* The merged sensor view handed to the reporting layer and to `sensor.status`. pollCount is
 * monotonic since dagu_sensor_hub_init(); the hall sample is the last good value. */
struct DaguSensorSnapshot {
    UINT32          activeMask;
    UINT32          pollCount;   /* hall poll rounds = the hub's 10 ms heartbeat */
    DaguHallSample  hall;
};

#endif /* DAGU_SENSOR_TYPES_H */

/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* dagu battery: the frozen sample ABI inside package/Power/battery.
 *
 * This is package/Sensors' DaguSensorTypes.h reduced to the two structs the battery stack owns and
 * re-homed so the stack can stand on its own: the BQ27Z561 fuel-gauge sample and the qpnp-smb5
 * charger sample, plus the snapshot the hub keeps of both. Hall, clamshell and motion live in
 * package/Sensors and are deliberately not mentioned here -- package/Power/battery must compile,
 * link and run with no Sensors header on the include path at all.
 *
 * Why the structs are frozen, byte for byte, against the Sensors originals:
 *   DaguPowerSource.cpp publishes these fields straight into IOPMPowerSource, and the J716F /
 *   21H461 contract it was proven against was measured with exactly this layout. Moving the file
 *   must not move a byte: fields may be appended at the end, existing fields may not be reordered
 *   or repurposed.
 *
 * Field semantics are the raw register meanings, not iPad-visible units:
 *   - DaguFuelSample.voltageMv/currentMa/tempDeciC are the BQ27Z561 units (mV, mA signed,
 *     0.1 degC) with no rounding: DaguBatteryHub publishes them and DaguPowerSource converts the
 *     temperature to the centi-degC the power-management dictionary wants. The collector itself
 *     never formats anything.
 *   - DaguPmicSample.chgr/apsd/qc/powerPath/chgrFault/jeita registers are left as the raw values,
 *     and the appended control mirror (ccMode, the ICL/FCC mA fields, the raw CMD_IL/override/
 *     option bytes and the owner EE quad) stays verbatim so `battery.status` can print what the
 *     PMIC is programmed with. Nothing in this stack ever writes it back.
 */
#ifndef DAGU_BATTERY_TYPES_H
#define DAGU_BATTERY_TYPES_H

#include "types.h"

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

/* One qpnp-smb5 (PM8150B) charger read. The first twelve fields are the status decode and keep
 * their original meanings; the control-mirror block below is what `battery.status` prints without
 * writing to the PMIC. */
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
    /* ---- read-only control mirror (see DaguPmicPowerCore.h) ---- */
    UINT8 ccMode;        /* TYPEC 0x06 Rp class: 0 none, 1 std 500 mA, 2 1.5 A, 3 3.0 A */
    UINT8 usbinCmdIl;    /* USBIN 0x40 CMD_IL raw */
    UINT8 usbinIclOvr;   /* USBIN 0x42 CMD_ICL_OVERRIDE raw */
    UINT8 usbinLoadCfg;  /* USBIN 0x65 LOAD_CFG raw */
    UINT8 usbinIclOpt;   /* USBIN 0x66 ICL_OPTIONS raw */
    UINT8 usbinAiclOpt;  /* USBIN 0x80 AICL_OPTIONS_CFG raw */
    UINT8 chgrJeitaCfg;  /* CHGR 0x90 JEITA_EN_CFG raw */
    /* Owning EE per peripheral, from the cnfg ownership table. 0 = this AP (EE0) holds write
     * ownership; 0xff = the APID or the cnfg window itself was not found, so ownership is unknown. */
    UINT8 ownerChgr;
    UINT8 ownerDcdc;
    UINT8 ownerUsbin;
    UINT8 ownerTypec;
    UINT16 iclCfgMa;     /* USBIN 0x70 CURRENT_LIMIT_CFG * 50 mA */
    UINT16 iclMaxMa;     /* DCDC 0x06 ICL_MAX_STATUS * 50 mA */
    UINT16 iclNowMa;     /* DCDC 0x07 ICL_STATUS * 50 mA */
    UINT16 aiclMa;       /* DCDC 0x08 AICL_ICL_STATUS * 50 mA */
    UINT16 fccCfgMa;     /* CHGR 0x61 FAST_CHARGE_CURRENT_CFG * 50 mA */
};

/* The merged view the hub publishes and `battery.status` prints. Counters are monotonic since
 * dagu_battery_probe(); the samples are the last good value per collector (a failed poll never
 * overwrites them with zeroes). */
struct DaguBatterySnapshot {
    UINT32          pollCount;   /* collection rounds since probe */
    UINT32          fuelErrors;  /* failed fuel-gauge polls */
    UINT32          pmicErrors;  /* failed PMIC polls */
    DaguFuelSample  fuel;
    DaguPmicSample  pmic;
};

/* The frozen-ABI guard. These are the sizes package/Sensors' DaguPowerSource was proven against
 * (21H461: the PM dictionary fields it writes are keyed off these offsets), measured on arm64 with
 * BOOL = bool = 1 byte. A field reorder, a widened type or a dropped pad fails the kernel build here
 * instead of silently moving a battery field for the power manager. Appending a field at the end is
 * still allowed -- update the number with it. */
static_assert(sizeof(DaguFuelSample) == 36, "DaguFuelSample layout drifted from the frozen ABI");
static_assert(sizeof(DaguPmicSample) == 34, "DaguPmicSample layout drifted from the frozen ABI");
static_assert(sizeof(DaguBatterySnapshot) == 84, "DaguBatterySnapshot layout drifted");

#endif /* DAGU_BATTERY_TYPES_H */

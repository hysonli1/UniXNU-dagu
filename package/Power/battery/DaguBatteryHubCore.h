/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* dagu battery hub core: the HWMonitor value slots the battery stack publishes, and the one rule that
 * decides what a failed read does to them.
 *
 * DaguBatteryHub.cpp owns the thread, the two collectors and the IOPMPowerSource push; this header is
 * the part that has no IOKit in it, so package/Power/battery/tests can register the real slots in the
 * real registry (package/common/hwmonitor/core/HwMonRegistry.cpp) and check every publication and every
 * failure case without a device.
 *
 * The eight slots, and who reads them:
 *
 *   power.battery.soc            %     U64  BASIC    the published pack percentage
 *   power.battery.voltage_mv     mV    U64  BASIC    cell voltage
 *   power.battery.current_ma     mA    I64  BASIC    signed: negative = discharging
 *   power.battery.temp_deci_c    0.1C  I64  BASIC    **the authoritative battery temperature**
 *   power.battery.fcc_mah        mAh   U64  DETAIL   full charge capacity
 *   power.battery.rm_mah         mAh   U64  DETAIL   remaining capacity
 *   power.pmic.usbin             -     U64  BASIC    VBUS present
 *   power.pmic.charging          -     U64  BASIC    smb5 stage says charging
 *
 * `power.battery.temp_deci_c` is a contract, not a convenience: package/Power/charging's software JEITA
 * reads exactly this path through hw_mon_read_i64_fresh() with a 10 s freshness window, and treats
 * ESTALE/ENOENT as "no temperature" (its conservative 1.5 A row). The string therefore appears in two
 * places on purpose -- here as the slot the gauge publishes, and in DaguChargingCore.h as the reader --
 * and the two must be changed together.
 *
 * Failure policy (the reason this file exists as a testable unit):
 *   - a registered slot is only ever published with a *valid* sample. A failed fuel/PMIC poll publishes
 *     nothing at all, so the last legal value stays and a bus glitch can never be mistaken for 0 % or
 *     for "the cable was pulled out";
 *   - the exception is the temperature: a failed fuel poll invalidates its slot, because a stale
 *     temperature must not keep steering the charger. Freshness is a safety property there, not a
 *     display property;
 *   - every publish is a value write, never a read-modify-write, and the handles come from
 *     hw_mon_register_value(), so a slot whose group mask is off is a silent no-op (by design).
 */
#ifndef DAGU_BATTERY_HUB_CORE_H
#define DAGU_BATTERY_HUB_CORE_H

#include "types.h"
#include "DaguBatteryTypes.h"

/* The one group every slot lives in: `hwmon.mask power all` turns the whole family on, and a board that
 * wants the DETAIL-only capacity slots off keeps them off with `hwmon.mask power 1`. */
#define DAGU_BATTERY_HWMON_GROUP "power"

#define DAGU_BATTERY_NODE_SOC        "power.battery.soc"
#define DAGU_BATTERY_NODE_VOLTAGE_MV "power.battery.voltage_mv"
#define DAGU_BATTERY_NODE_CURRENT_MA "power.battery.current_ma"
#define DAGU_BATTERY_NODE_TEMP_DECIC "power.battery.temp_deci_c"
#define DAGU_BATTERY_NODE_FCC_MAH    "power.battery.fcc_mah"
#define DAGU_BATTERY_NODE_RM_MAH     "power.battery.rm_mah"
#define DAGU_BATTERY_NODE_PMIC_USBIN "power.pmic.usbin"
#define DAGU_BATTERY_NODE_PMIC_CHG   "power.pmic.charging"

/* Pulled in after the plain node names so this header stays readable as a table. HWMonitor.h is a pure
 * C ABI header (types.h only, no IOKit), which is what keeps this file host-compilable. */
#include "hwmonitor/HWMonitor.h"

/* The eight handles, in the order they are registered. HW_MON_INVALID_HANDLE means "this round has no
 * slot": a partially registered set is possible (the table is finite) and every publish helper below
 * treats an invalid handle as "nothing to do", never as an error path. */
struct DaguBatterySlots {
    HwMonHandle soc;
    HwMonHandle voltageMv;
    HwMonHandle currentMa;
    HwMonHandle tempDeciC;
    HwMonHandle fccMah;
    HwMonHandle rmMah;
    HwMonHandle pmicUsbin;
    HwMonHandle pmicCharging;
};

/* What one round did, for `battery.status` and for the tests: published = handles written from a valid
 * sample, held = handles deliberately left at their last legal value (failed read, non-temperature),
 * invalidated = handles marked untrustworthy (failed temperature read). */
struct DaguBatteryPublishResult {
    UINT32 published;
    UINT32 held;
    UINT32 invalidated;
};

static inline VOID daguBatterySlotsReset(DaguBatterySlots *slots)
{
    if (slots == nullptr) {
        return;
    }
    const DaguBatterySlots none = {};
    *slots = none;
}

/* Register (or idempotently re-register) the eight value slots. true only when every slot got a handle;
 * a partially registered set is still usable -- the publishes below skip the missing ones. */
static inline BOOL daguBatterySlotsRegister(DaguBatterySlots *slots)
{
    if (slots == nullptr) {
        return false;
    }
    daguBatterySlotsReset(slots);

    struct SlotDesc {
        const CHAR8 *path;
        const CHAR8 *unit;
        HwMonKind kind;
        UINT32 level;
        HwMonHandle *slot;
    };
    /* 0 for `level` means BASIC; HW_MON_LVL_* is spelled out for the two capacity slots so a board that
     * only wants the status-bar numbers can leave them off. */
    const SlotDesc table[] = {
        {DAGU_BATTERY_NODE_SOC, "%", HW_MON_U64, HW_MON_LVL_BASIC, &slots->soc},
        {DAGU_BATTERY_NODE_VOLTAGE_MV, "mV", HW_MON_U64, HW_MON_LVL_BASIC, &slots->voltageMv},
        {DAGU_BATTERY_NODE_CURRENT_MA, "mA", HW_MON_I64, HW_MON_LVL_BASIC, &slots->currentMa},
        {DAGU_BATTERY_NODE_TEMP_DECIC, "0.1C", HW_MON_I64, HW_MON_LVL_BASIC, &slots->tempDeciC},
        {DAGU_BATTERY_NODE_FCC_MAH, "mAh", HW_MON_U64, HW_MON_LVL_DETAIL, &slots->fccMah},
        {DAGU_BATTERY_NODE_RM_MAH, "mAh", HW_MON_U64, HW_MON_LVL_DETAIL, &slots->rmMah},
        {DAGU_BATTERY_NODE_PMIC_USBIN, "", HW_MON_U64, HW_MON_LVL_BASIC, &slots->pmicUsbin},
        {DAGU_BATTERY_NODE_PMIC_CHG, "", HW_MON_U64, HW_MON_LVL_BASIC, &slots->pmicCharging},
    };

    BOOL all = true;
    for (UINTN index = 0; index < (sizeof table / sizeof table[0]); ++index) {
        HwMonValueDesc desc = {};
        desc.path = table[index].path;
        desc.group = DAGU_BATTERY_HWMON_GROUP;
        desc.unit = table[index].unit;
        desc.kind = table[index].kind;
        desc.level = table[index].level;
        /* Read-only: nothing in this tree may write a battery or charger value through the monitor.
         * One writer (the hub's collection thread), so no per-slot write lock is needed. */
        desc.perms = HW_MON_PERM_R;
        desc.multi_writer = 0;
        *table[index].slot = hw_mon_register_value(&desc);
        if (*table[index].slot == HW_MON_INVALID_HANDLE) {
            all = false;
        }
    }
    return all;
}

/* ---- publication helpers (header-only so the host test drives the real ones) ---- */

static inline BOOL daguBatteryPublishU64(HwMonHandle handle, UINT64 value,
                                         DaguBatteryPublishResult *result)
{
    if (handle == HW_MON_INVALID_HANDLE) {
        return false;
    }
    if (!hw_mon_publish_u64(handle, value)) {
        return false;
    }
    if (result != nullptr) {
        result->published++;
    }
    return true;
}

static inline BOOL daguBatteryPublishI64(HwMonHandle handle, INT64 value,
                                         DaguBatteryPublishResult *result)
{
    if (handle == HW_MON_INVALID_HANDLE) {
        return false;
    }
    if (!hw_mon_publish_i64(handle, value)) {
        return false;
    }
    if (result != nullptr) {
        result->published++;
    }
    return true;
}

static inline BOOL daguBatteryInvalidate(HwMonHandle handle, DaguBatteryPublishResult *result)
{
    if (handle == HW_MON_INVALID_HANDLE) {
        return false;
    }
    if (!hw_mon_invalidate_handle(handle)) {
        return false;
    }
    if (result != nullptr) {
        result->invalidated++;
    }
    return true;
}

/* One collection round -> one publication. `fuelOk`/`pmicOk` are the collectors' own answers; a sample
 * is only trusted when the poll said ok AND the sample itself is valid, so a half-filled struct can
 * never slip through as real. See the header comment for the hold/invalidate policy. */
static inline BOOL daguBatteryPublish(const DaguBatterySlots *slots, const DaguFuelSample *fuel,
                                      BOOL fuelOk, const DaguPmicSample *pmic, BOOL pmicOk,
                                      DaguBatteryPublishResult *result)
{
    if (result != nullptr) {
        const DaguBatteryPublishResult none = {};
        *result = none;
    }
    if (slots == nullptr) {
        return false;
    }

    const BOOL fuelValid = (fuel != nullptr) && (fuel->valid != false) && (fuelOk != false);
    const BOOL pmicValid = (pmic != nullptr) && (pmic->valid != false) && (pmicOk != false);

    BOOL any = false;
    if (fuelValid) {
        any = daguBatteryPublishU64(slots->soc, (UINT64)fuel->rsocPct, result) || any;
        any = daguBatteryPublishU64(slots->voltageMv, (UINT64)fuel->voltageMv, result) || any;
        any = daguBatteryPublishI64(slots->currentMa, (INT64)fuel->currentMa, result) || any;
        any = daguBatteryPublishI64(slots->tempDeciC, (INT64)fuel->tempDeciC, result) || any;
        any = daguBatteryPublishU64(slots->fccMah, (UINT64)fuel->fccMah, result) || any;
        any = daguBatteryPublishU64(slots->rmMah, (UINT64)fuel->remMah, result) || any;
    } else {
        /* No temperature is a safety fact, not a display gap: charging must see ESTALE rather than a
         * number from the last time the gauge answered. The other five slots keep their last legal
         * value instead (a stale percentage still describes the pack; 0 % would be a lie). */
        any = daguBatteryInvalidate(slots->tempDeciC, result) || any;
        if (result != nullptr) {
            result->held += 5u;
        }
    }

    if (pmicValid) {
        any = daguBatteryPublishU64(slots->pmicUsbin, pmic->usbinPresent ? 1u : 0u, result) || any;
        any = daguBatteryPublishU64(slots->pmicCharging, pmic->isCharging ? 1u : 0u, result) || any;
    } else if (result != nullptr) {
        /* A failed charger read must not claim "unplugged": both slots keep the last legal value. */
        result->held += 2u;
    }

    return any;
}

#endif /* DAGU_BATTERY_HUB_CORE_H */

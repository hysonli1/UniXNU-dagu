/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host test for DaguBatteryHubCore.h — the eight HWMonitor value slots of package/Power/battery and the
 * rule that decides what a failed poll does to them.
 *
 * This is not a mock: the registry under test is the real package/common/hwmonitor/core/HwMonRegistry.cpp
 * (linked into this binary), so the handles, the per-slot SeqLock, the group masks, hw_mon_registry_reset()
 * and the injectable test clock are the ones the kernel runs. What is checked here:
 *
 *   1. the slot table: eight read-only nodes under the `power` group, with the documented units and levels
 *      (BASIC for the status-bar numbers, DETAIL for the two capacity mirrors);
 *   2. a good round publishes every value exactly once, with the exact numbers of the sample;
 *   3. the mask contract: with the default BASIC mask the two DETAIL slots are a silent no-op, and
 *      `hw_mon_set_mask("power", HW_MON_LVL_ALL)` brings them back;
 *   4. the freshness contract charging depends on: `power.battery.temp_deci_c` reads OK inside a 10 s
 *      window and ESTALE outside it (that ESTALE is what makes the charger fall back to its 1.5 A row);
 *   5. the failure policy: a failed fuel poll publishes nothing (never 0 %), invalidates the temperature
 *      and holds the other five; a failed PMIC poll never claims "unplugged";
 *   6. a sample that is not `valid` is refused even when the collector said ok, and a stale handle from a
 *      previous registration cannot write into the slot a re-registration handed out.
 *
 * Build/run: package/Power/battery/tests/run-host-tests.sh.
 */
#include <cstdio>

#include "DaguBatteryHubCore.h"
#include "DaguBatteryTypes.h"
#include "hwmonitor/HWMonitor.h"
#include "hwmonitor/core/HwMonRegistry.h"

static UINT32 gChecks;
static UINT32 gFailures;

static VOID Check(BOOL ok, const CHAR8 *what)
{
    gChecks++;
    if (!ok) {
        std::printf("FAIL %s\n", what);
        gFailures++;
    }
}

static VOID CheckEq(UINT64 actual, UINT64 expected, const CHAR8 *what)
{
    gChecks++;
    if (actual != expected) {
        std::printf("FAIL %s (got %llu, want %llu)\n", what, (unsigned long long)actual,
                    (unsigned long long)expected);
        gFailures++;
    }
}

/* The same injectable clock HwMonRegistry's own suite uses: freshness becomes a deterministic number
 * instead of a sleep, so "10 s old" is a test, not a timing race. */
static UINT64 gNowUs;

static UINT64 TestClock(VOID)
{
    return gNowUs;
}

static VOID AdvanceMs(UINT64 ms)
{
    gNowUs += ms * 1000u;
}

/* The v59-shaped sample: a healthy 1S2P pack on a 3.0 A port. Only the fields the slots publish are
 * interesting, so they carry distinct values a mix-up would expose. */
static DaguFuelSample Fuel(BOOL valid)
{
    DaguFuelSample fuel = {};
    fuel.valid = valid;
    fuel.gaugesOnline = 3u;
    fuel.rsocPct = 57u;
    fuel.voltageMv = 3810u;
    fuel.currentMa = -150;
    fuel.avgCurrentMa = -140;
    fuel.tempDeciC = 250;
    fuel.remMah = 2100u;
    fuel.fccMah = 4500u;
    fuel.designMah = 9000u;
    fuel.cycleCount = 12u;
    fuel.tteMin = 480u;
    fuel.ttfMin = 0xFFFFu;
    return fuel;
}

static DaguPmicSample Pmic(BOOL valid)
{
    DaguPmicSample pmic = {};
    pmic.valid = valid;
    pmic.usbinPresent = true;
    pmic.isCharging = true;
    pmic.chgrStatus = 3u;   /* FULLON */
    pmic.apsdResult = 1u;   /* SDP */
    pmic.ccMode = 3u;       /* Rp 3.0 A */
    pmic.iclCfgMa = 500u;
    pmic.fccCfgMa = 2000u;
    return pmic;
}

static UINT64 ReadU64(const CHAR8 *path, BOOL *ok)
{
    UINT64 value = 0u;
    const BOOL read = hw_mon_read_u64(path, &value);
    if (ok != nullptr) {
        *ok = read;
    }
    return value;
}

static INT64 ReadI64(const CHAR8 *path, BOOL *ok)
{
    INT64 value = 0;
    const BOOL read = hw_mon_read_i64(path, &value);
    if (ok != nullptr) {
        *ok = read;
    }
    return value;
}

/* ---------------------------------------------------------------------------------------------
 * 1. The slot table. */

static VOID TestRegistration(const DaguBatterySlots &slots)
{
    CheckEq(slots.soc != HW_MON_INVALID_HANDLE ? 1u : 0u, 1u, "soc slot registered");
    CheckEq(slots.voltageMv != HW_MON_INVALID_HANDLE ? 1u : 0u, 1u, "voltage slot registered");
    CheckEq(slots.currentMa != HW_MON_INVALID_HANDLE ? 1u : 0u, 1u, "current slot registered");
    CheckEq(slots.tempDeciC != HW_MON_INVALID_HANDLE ? 1u : 0u, 1u, "temperature slot registered");
    CheckEq(slots.fccMah != HW_MON_INVALID_HANDLE ? 1u : 0u, 1u, "FCC slot registered");
    CheckEq(slots.rmMah != HW_MON_INVALID_HANDLE ? 1u : 0u, 1u, "remaining-capacity slot registered");
    CheckEq(slots.pmicUsbin != HW_MON_INVALID_HANDLE ? 1u : 0u, 1u, "usbin slot registered");
    CheckEq(slots.pmicCharging != HW_MON_INVALID_HANDLE ? 1u : 0u, 1u, "charging slot registered");
    CheckEq(hw_mon_node_count(), 8u, "exactly the eight battery slots exist");

    /* The directory listing is what `hwmon.list power.` prints: path, group, unit, level. */
    CHAR8 listing[2048];
    const UINTN written = hw_mon_list("power.", listing, sizeof(listing));
    const CHAR8 *text = (written > 0u && written < sizeof(listing)) ? listing : "";
    Check(written > 0u, "the power group lists its nodes");
    const CHAR8 *tempRow = nullptr;
    for (const CHAR8 *p = text; *p != '\0'; p++) {
        if (p == text || p[-1] == '\n') {
            /* rows are TSV: path \t group \t unit \t kind \t perms \t level \t enabled */
            const CHAR8 *row = p;
            UINTN pathLen = 0u;
            while (row[pathLen] != '\t' && row[pathLen] != '\0') {
                pathLen++;
            }
            if (pathLen == 25u) {
                static const CHAR8 kTemp[] = "power.battery.temp_deci_c";
                BOOL same = true;
                for (UINTN i = 0u; i < 25u; i++) {
                    same = same && (row[i] == kTemp[i]);
                }
                if (same) {
                    tempRow = row;
                }
            }
        }
    }
    Check(tempRow != nullptr, "power.battery.temp_deci_c is in the directory");
    if (tempRow != nullptr) {
        /* "power.battery.temp_deci_c\tpower\t0.1C\t..." -- the unit is what the console prints. */
        const CHAR8 expected[] = "power.battery.temp_deci_c\tpower\t0.1C";
        BOOL prefix = true;
        for (UINTN i = 0u; i < sizeof(expected) - 1u; i++) {
            prefix = prefix && (tempRow[i] == expected[i]);
        }
        Check(prefix, "the temperature node carries group=power unit=0.1C");
    }

    CheckEq(hw_mon_get_mask(DAGU_BATTERY_HWMON_GROUP), HW_MON_LVL_BASIC,
            "a fresh `power` group defaults to the BASIC mask");
}

/* ---------------------------------------------------------------------------------------------
 * 2. A good round. */

static VOID TestGoodRound(const DaguBatterySlots &slots)
{
    const DaguFuelSample fuel = Fuel(true);
    const DaguPmicSample pmic = Pmic(true);
    DaguBatteryPublishResult result = {};
    Check(daguBatteryPublish(&slots, &fuel, true, &pmic, true, &result), "a good round publishes");
    CheckEq(result.published, 8u, "all eight slots are written");
    CheckEq(result.held, 0u, "nothing is held on a good round");
    CheckEq(result.invalidated, 0u, "nothing is invalidated on a good round");

    BOOL ok = false;
    CheckEq(ReadU64(DAGU_BATTERY_NODE_SOC, &ok), 57u, "soc reads back the pack percentage");
    Check(ok, "soc is readable");
    CheckEq(ReadU64(DAGU_BATTERY_NODE_VOLTAGE_MV, &ok), 3810u, "voltage reads back in mV");
    CheckEq((UINT64)(INT64)ReadI64(DAGU_BATTERY_NODE_CURRENT_MA, &ok), (UINT64)(INT64)-150,
            "current keeps its sign");
    CheckEq((UINT64)(INT64)ReadI64(DAGU_BATTERY_NODE_TEMP_DECIC, &ok), 250u, "temperature in 0.1 C");
    CheckEq(ReadU64(DAGU_BATTERY_NODE_FCC_MAH, &ok), 4500u, "FCC reads back");
    CheckEq(ReadU64(DAGU_BATTERY_NODE_RM_MAH, &ok), 2100u, "remaining capacity reads back");
    CheckEq(ReadU64(DAGU_BATTERY_NODE_PMIC_USBIN, &ok), 1u, "usbin presence reads back");
    CheckEq(ReadU64(DAGU_BATTERY_NODE_PMIC_CHG, &ok), 1u, "charging reads back");
}

/* ---------------------------------------------------------------------------------------------
 * 3. The DETAIL mask. */

static VOID TestDetailMask(const DaguBatterySlots &slots)
{
    /* Back to the default: BASIC on, DETAIL off. The two capacity slots become silent no-ops. */
    Check(hw_mon_set_mask(DAGU_BATTERY_HWMON_GROUP, HW_MON_LVL_BASIC), "the power mask is settable");
    const DaguFuelSample fuel = Fuel(true);
    const DaguPmicSample pmic = Pmic(true);
    DaguBatteryPublishResult result = {};
    Check(daguBatteryPublish(&slots, &fuel, true, &pmic, true, &result),
          "a BASIC-mask round still publishes something");
    CheckEq(result.published, 6u, "only the six BASIC slots are written");
    CheckEq(result.held, 0u, "a masked-off slot is a no-op, not a hold");

    UINT64 value = 0u;
    BOOL detailOk = false;
    CheckEq((UINT64)hw_mon_read_u64(DAGU_BATTERY_NODE_FCC_MAH, &value), (UINT64)0,
            "the FCC slot is unreadable while DETAIL is off");
    CheckEq((UINT64)hw_mon_read_u64(DAGU_BATTERY_NODE_RM_MAH, &value), (UINT64)0,
            "the remaining-capacity slot is unreadable while DETAIL is off");

    Check(hw_mon_set_mask(DAGU_BATTERY_HWMON_GROUP, HW_MON_LVL_ALL), "DETAIL can be turned back on");
    result = {};
    CheckEq((UINT64)daguBatteryPublish(&slots, &fuel, true, &pmic, true, &result), (UINT64)1,
            "the round publishes again with DETAIL on");
    CheckEq(result.published, 8u, "all eight slots are written once DETAIL is on");
    CheckEq(ReadU64(DAGU_BATTERY_NODE_FCC_MAH, &detailOk), 4500u,
            "FCC reads back with DETAIL on");
}

/* ---------------------------------------------------------------------------------------------
 * 4. The freshness contract charging depends on. */

static VOID TestFreshness(const DaguBatterySlots &slots)
{
    gNowUs = 1000000u; /* an arbitrary monotonic origin, not zero: "published at boot" must not alias it */
    const DaguFuelSample fuel = Fuel(true);
    const DaguPmicSample pmic = Pmic(true);
    DaguBatteryPublishResult result = {};
    (void)daguBatteryPublish(&slots, &fuel, true, &pmic, true, &result);

    INT64 temp = 0;
    UINT64 age = 0u;
    CheckEq((UINT64)hw_mon_read_i64_fresh(DAGU_BATTERY_NODE_TEMP_DECIC, 10000u, &temp, &age),
            (UINT64)HW_MON_OK, "a just-published temperature is fresh inside 10 s");
    CheckEq((UINT64)temp, 250u, "the fresh read returns the sample's temperature");
    CheckEq(age, 0u, "a just-published value has age 0");

    AdvanceMs(9000u); /* 9 s: still inside the window charging uses */
    CheckEq((UINT64)hw_mon_read_i64_fresh(DAGU_BATTERY_NODE_TEMP_DECIC, 10000u, &temp, &age),
            (UINT64)HW_MON_OK, "9 s old is still fresh for the charger");
    /* out_age_ms is milliseconds (the register's own unit), so 9 s of injected clock is 9000. */
    Check(age >= 9000u && age < 10000u, "age tracks the injected clock");

    AdvanceMs(2000u); /* 11 s: outside the window */
    CheckEq((UINT64)hw_mon_read_i64_fresh(DAGU_BATTERY_NODE_TEMP_DECIC, 10000u, &temp, &age),
            (UINT64)HW_MON_ESTALE, "11 s old is ESTALE, which is what makes JEITA degrade");

    /* An unknown path is ENOENT, the other code the charger treats as "no temperature". */
    CheckEq((UINT64)hw_mon_read_i64_fresh("power.battery.no_such_node", 10000u, &temp, &age),
            (UINT64)HW_MON_ENOENT, "an unregistered path is ENOENT");

    /* The next round refreshes the slot: ESTALE must not stick. */
    (void)daguBatteryPublish(&slots, &fuel, true, &pmic, true, &result);
    CheckEq((UINT64)hw_mon_read_i64_fresh(DAGU_BATTERY_NODE_TEMP_DECIC, 10000u, &temp, &age),
            (UINT64)HW_MON_OK, "a new round makes the temperature fresh again");
}

/* ---------------------------------------------------------------------------------------------
 * 5. The failure policy. */

static VOID TestFailures(const DaguBatterySlots &slots)
{
    /* A failed fuel poll: no value is published (0 % must never appear), the temperature is invalidated
     * and the other five keep the last legal value. */
    const DaguFuelSample fuel = Fuel(true);
    const DaguPmicSample pmic = Pmic(true);
    DaguBatteryPublishResult result = {};
    (void)daguBatteryPublish(&slots, &fuel, true, &pmic, true, &result);

    result = {};
    CheckEq((UINT64)daguBatteryPublish(&slots, nullptr, false, &pmic, true, &result), (UINT64)1,
            "a failed fuel poll still publishes the charger state");
    CheckEq(result.published, 2u, "only the two PMIC slots are written");
    CheckEq(result.invalidated, 1u, "the temperature is invalidated on a failed fuel poll");
    CheckEq(result.held, 5u, "the other five battery slots keep their last legal value");

    BOOL ok = false;
    INT64 temp = 0;
    UINT64 age = 0u;
    CheckEq((UINT64)hw_mon_read_i64_fresh(DAGU_BATTERY_NODE_TEMP_DECIC, 10000u, &temp, &age),
            (UINT64)HW_MON_ESTALE, "the invalidated temperature reads ESTALE");
    CheckEq(ReadU64(DAGU_BATTERY_NODE_SOC, &ok), 57u, "soc keeps the last legal value, never 0 %");
    Check(ok, "soc is still readable after a failed fuel poll");
    CheckEq(ReadU64(DAGU_BATTERY_NODE_VOLTAGE_MV, &ok), 3810u, "voltage keeps the last legal value");
    CheckEq(ReadU64(DAGU_BATTERY_NODE_FCC_MAH, &ok), 4500u, "FCC keeps the last legal value");
    CheckEq(ReadU64(DAGU_BATTERY_NODE_PMIC_USBIN, &ok), 1u, "the charger value is untouched");

    /* A failed PMIC poll: neither "unplugged" nor "not charging" is published, both keep the last
     * legal value; the battery values are published normally. */
    const DaguFuelSample fuel2 = Fuel(true);
    result = {};
    Check(daguBatteryPublish(&slots, &fuel2, true, nullptr, false, &result),
          "a failed PMIC poll still publishes the pack");
    CheckEq(result.published, 6u, "the six battery slots are written");
    CheckEq(result.held, 2u, "the two PMIC slots keep their last legal value");
    CheckEq(result.invalidated, 0u, "the temperature stays fresh while the gauge answers");
    CheckEq(ReadU64(DAGU_BATTERY_NODE_PMIC_USBIN, &ok), 1u, "a failed PMIC read never claims unplugged");
    CheckEq(ReadU64(DAGU_BATTERY_NODE_PMIC_CHG, &ok), 1u, "a failed PMIC read never claims idle");

    /* Both failing: nothing is published at all, but the temperature still goes stale. */
    result = {};
    CheckEq((UINT64)daguBatteryPublish(&slots, nullptr, false, nullptr, false, &result), (UINT64)1,
            "invalidating the temperature counts as work done");
    CheckEq(result.published, 0u, "a completely failed round publishes no value");
    CheckEq(result.held, 7u, "seven slots keep their last legal value");
    CheckEq(result.invalidated, 1u, "the temperature is still invalidated");

    /* A sample that says valid = false is refused even when the collector said ok: a half-filled struct
     * must never be published as real. */
    const DaguFuelSample bad = Fuel(false);
    result = {};
    (void)daguBatteryPublish(&slots, &bad, true, &pmic, true, &result);
    CheckEq(result.invalidated, 1u, "an invalid fuel sample still invalidates the temperature");
    CheckEq(result.held, 5u, "an invalid fuel sample publishes none of the pack values");

    /* NULL / unregistered-handle robustness. */
    result = {};
    Check(!daguBatteryPublish(nullptr, &fuel, true, &pmic, true, &result),
          "a NULL slot set publishes nothing");
    DaguBatterySlots empty;
    daguBatterySlotsReset(&empty);
    result = {};
    Check(!daguBatteryPublish(&empty, &fuel, true, &pmic, true, &result),
          "an unregistered slot set publishes nothing");
    CheckEq(result.published, 0u, "an unregistered slot set counts nothing");
    Check(daguBatteryPublish(&slots, &fuel, true, &pmic, true, nullptr),
          "a NULL result pointer is tolerated and the round still publishes");
}

/* ---------------------------------------------------------------------------------------------
 * 6. Re-registration invalidates the old handles. */

static VOID TestReRegistration(DaguBatterySlots &slots)
{
    const HwMonHandle oldSoc = slots.soc;
    const DaguFuelSample fuel = Fuel(true);
    const DaguPmicSample pmic = Pmic(true);
    DaguBatteryPublishResult result = {};
    (void)daguBatteryPublish(&slots, &fuel, true, &pmic, true, &result);

    DaguBatterySlots again;
    Check(daguBatterySlotsRegister(&again), "re-registering the slots succeeds");
    CheckEq(hw_mon_node_count(), 8u, "re-registration reuses the eight paths instead of growing");
    Check(again.soc != oldSoc, "re-registration hands out a new generation");

    /* The old handle must not be able to write into the slot the new registration owns. */
    result = {};
    Check(!daguBatteryPublishU64(oldSoc, 42u, &result), "a stale handle cannot publish");
    CheckEq(result.published, 0u, "a stale handle counts nothing");

    result = {};
    Check(daguBatteryPublish(&again, &fuel, true, &pmic, true, &result),
          "the new handles publish normally");
    BOOL ok = false;
    CheckEq(ReadU64(DAGU_BATTERY_NODE_SOC, &ok), 57u, "the new slot carries the new value");
    slots = again;
}

/* --------------------------------------------------------------------------------------------- */

int main(void)
{
    hw_mon_registry_reset();
    hw_mon_set_clock_for_test(TestClock);
    gNowUs = 0u;

    DaguBatterySlots slots;
    daguBatterySlotsReset(&slots);
    CheckEq(slots.soc, HW_MON_INVALID_HANDLE, "a reset slot set starts invalid");
    Check(daguBatterySlotsRegister(&slots), "the eight slots register");
    TestRegistration(slots);

    /* The DETAIL slots are off by default, so every value test first asks for the whole family. */
    Check(hw_mon_set_mask(DAGU_BATTERY_HWMON_GROUP, HW_MON_LVL_ALL), "the DETAIL slots are enabled");
    TestGoodRound(slots);
    TestDetailMask(slots);
    Check(hw_mon_set_mask(DAGU_BATTERY_HWMON_GROUP, HW_MON_LVL_ALL), "DETAIL stays on for the rest");
    TestFreshness(slots);
    TestFailures(slots);
    TestReRegistration(slots);

    std::printf("battery hub: %u checks, %u failure(s)\n", (unsigned)gChecks, (unsigned)gFailures);
    return gFailures == 0u ? 0 : 1;
}

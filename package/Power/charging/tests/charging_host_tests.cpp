/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host test for the dagu M5 charging core (package/Power/charging/DaguChargingCore.h).
 *
 * The core is the part of M5 that must not need a device, a kernel or an IOKit header to be checked:
 * it turns one SPMI observer pass plus one temperature reading into an ordered list of at most four
 * register writes, and it is the only place that decides how many milliamps this board draws from a
 * cable. Every case below is a shape the real PM8150B (or a plausible corruption of it) produces, so
 * the interesting failures are
 *
 *   (a) a port row that pulls more than the cable advertised -- a plain 500 mA USB port must stay at
 *       500 mA no matter what the policy would prefer;
 *   (b) a current that escapes the 3000 mA hard clamp or the 50 mA/LSB encoder;
 *   (c) a temperature that suspends late, resumes early, or resumes because the sensor died;
 *   (d) a write outside the four whitelisted registers -- float voltage, termination current and ship
 *       mode are battery-safety parameters and one wrong byte there is a damaged pack;
 *   (e) a plan whose order lets the input path open before its limit is programmed, or that is
 *       reported as applied when the PMIC ignored it.
 *
 * Section 11 is the other half of the safety story: the pack temperature the software JEITA consumes comes
 * from the HWMonitor slot package/Power/battery publishes, and it is checked against the **real**
 * HwMonRegistry (fresh / stale / absent / invalidated / implausible / sub-zero), so a charger that would
 * resume because its thermometer died fails here.
 *
 * The fake SPMI device at the bottom of this file is a real register file: the same
 * daguChargingExecutePlan() the kernel half calls is run against it, so the whitelist, the masked
 * read-modify-write, the write order and the readback verification are all exercised end to end.
 *
 * Build/run: package/Power/charging/tests/run-host-tests.sh (which also type-checks the kernel half
 * against compile-only IOKit/pexpert stubs and proves the object carries no static constructor).
 */
#include "DaguChargingCore.h"

#include <cstdio>

/* The real registry: the temperature the charger reads is a HWMonitor value slot now, so the freshness
 * cases below run against package/common/hwmonitor/core/HwMonRegistry.cpp (linked into this binary) and its
 * injectable clock -- not against a mock and not against a sleep. */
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

/* Equality with a name, so a failing number prints which assertion it was. */
static VOID CheckEq(UINT32 actual, UINT32 expected, const CHAR8 *what)
{
    gChecks++;
    if (actual != expected) {
        std::printf("FAIL %s (got %u, want %u)\n", what, (unsigned)actual, (unsigned)expected);
        gFailures++;
    }
}

/* Registers the driver must never write, named here so the refusal tests read as the red lines they
 * are: float voltage, the two termination-current thresholds, and ship mode. */
static const UINT16 kRegFloatVoltage = 0x1070; /* CHGR_FLOAT_VOLTAGE_CFG */
static const UINT16 kRegItermUpMsb = 0x1067;   /* CHGR_ADC_ITERM_UP_THD_MSB */
static const UINT16 kRegItermUpLsb = 0x1068;   /* CHGR_ADC_ITERM_UP_THD_LSB */
static const UINT16 kRegShipMode = 0x1240;     /* BATIF SHIP_MODE_REG */

/* ---------------------------------------------------------------------------------------------
 * Sample builders. The defaults are the v59 boot measurement on a Mac USB-C port with a healthy
 * battery, so a test only names the fields it is about. */

static DaguChargingSample Sample(UINT8 snkStatus, UINT8 apsdResult)
{
    DaguChargingSample sample = {};
    sample.rtSts = DAGU_CHG_USBIN_PLUGIN_BIT; /* VBUS present */
    sample.apsdStatus = DAGU_CHG_APSD_DONE_BIT;
    sample.apsdResult = apsdResult;
    sample.snkStatus = snkStatus;
    sample.chgrStatus1 = 0x03; /* FULLON */
    sample.chgrStatus7 = 0x00; /* the PMIC's own JEITA is off on this board */
    sample.iclCfg = 10;        /* 500 mA, exactly what the boot loader left */
    sample.fccCfg = 40;        /* 2000 mA */
    sample.cmdIl = 0x00;
    sample.iclOverride = 0x00;
    return sample;
}

static DaguChargingConfig Config(BOOL tempValid, INT32 tempDeciC, UINT32 userCapMa)
{
    DaguChargingConfig config = {};
    config.enabled = true;
    config.userCapMa = userCapMa;
    config.tempValid = tempValid;
    config.tempDeciC = tempDeciC;
    return config;
}

/* One full decision, with the latch reset first unless the caller passes its own state. */
static DaguChargingTarget Decide(const DaguChargingSample *sample, const DaguChargingConfig *config)
{
    DaguChargingState state;
    daguChargingStateReset(&state);
    DaguChargingTarget target = {};
    daguChargingComputeTarget(sample, config, &state, &target);
    return target;
}

/* ---------------------------------------------------------------------------------------------
 * 1. The encoder: 50 mA/LSB, floor, hard-clamped to [0, 3000] mA. */

static VOID TestEncoder(VOID)
{
    CheckEq(daguChargingMaToRaw(0), 0, "0 mA -> raw 0");
    CheckEq(daguChargingMaToRaw(49), 0, "49 mA floors to raw 0");
    CheckEq(daguChargingMaToRaw(50), 1, "50 mA -> raw 1");
    CheckEq(daguChargingMaToRaw(99), 1, "99 mA floors to raw 1");
    CheckEq(daguChargingMaToRaw(2500), 50, "2500 mA -> raw 50");
    CheckEq(daguChargingMaToRaw(2999), 59, "2999 mA floors to raw 59");
    CheckEq(daguChargingMaToRaw(3000), 60, "3000 mA -> raw 60");
    CheckEq(daguChargingMaToRaw(3001), 60, "3001 mA clamps to raw 60");
    CheckEq(daguChargingMaToRaw(5000), 60, "5000 mA clamps to raw 60");
    CheckEq(daguChargingMaToRaw(0xFFFF), 60, "65535 mA clamps to raw 60");

    CheckEq(daguChargingRawToMa(0), 0, "raw 0 -> 0 mA");
    CheckEq(daguChargingRawToMa(1), 50, "raw 1 -> 50 mA");
    CheckEq(daguChargingRawToMa(60), 3000, "raw 60 -> 3000 mA");
    CheckEq(daguChargingRawToMa(61), 3000, "raw 61 clamps to 3000 mA");
    CheckEq(daguChargingRawToMa(0xFF), 3000, "raw 255 clamps to 3000 mA");

    /* Round-trip on every representable step: the console prints raw*50, so the pair must agree. */
    for (UINT32 raw = 0u; raw <= DAGU_CHG_RAW_MAX; raw++) {
        CheckEq(daguChargingMaToRaw(daguChargingRawToMa((UINT8)raw)), raw, "raw round-trip");
    }

    CheckEq(DAGU_CHG_STEP_MA, 50, "step is 50 mA/LSB");
    CheckEq(DAGU_CHG_ICL_MAX_HARD_MA, 3000, "ICL hard clamp is 3000 mA");
    CheckEq(DAGU_CHG_FCC_MAX_HARD_MA, 3000, "FCC hard clamp is 3000 mA");
}

/* ---------------------------------------------------------------------------------------------
 * 2. The Rp class decode and the four port rows. */

static VOID TestCcClasses(VOID)
{
    CheckEq(daguChargingCcClass(DAGU_CHG_SNK_RP_3P0), DAGU_CHG_CC_3P0, "Rp 3.0 A decodes");
    CheckEq(daguChargingCcClass(DAGU_CHG_SNK_RP_1P5), DAGU_CHG_CC_1P5, "Rp 1.5 A decodes");
    CheckEq(daguChargingCcClass(DAGU_CHG_SNK_RP_STD), DAGU_CHG_CC_STD, "Rp std decodes");
    CheckEq(daguChargingCcClass(0x00), DAGU_CHG_CC_NONE, "nothing advertised decodes as none");
    CheckEq(daguChargingCcClass(0x01), DAGU_CHG_CC_NONE, "a shorted Rp is not a class");
    CheckEq(daguChargingCcClass(0x10), DAGU_CHG_CC_NONE, "a non-Rp bit is not a class");
    /* More than one Rp bit is not a real cable: the strongest advertisement wins. */
    CheckEq(daguChargingCcClass(DAGU_CHG_SNK_RP_3P0 | DAGU_CHG_SNK_RP_1P5 | DAGU_CHG_SNK_RP_STD),
            DAGU_CHG_CC_3P0, "strongest Rp wins");

    /* The four rows, with no cap and a normal temperature. */
    DaguChargingConfig config = Config(true, 250, 0u);

    DaguChargingSample s3 = Sample(DAGU_CHG_SNK_RP_3P0, DAGU_CHG_APSD_SDP);
    DaguChargingTarget t3 = Decide(&s3, &config);
    CheckEq(t3.iclMa, 2500, "cc=3.0A -> ICL 2500 mA");
    CheckEq(t3.fccMa, 2500, "cc=3.0A -> FCC 2500 mA");
    CheckEq(t3.iclRaw, 50, "cc=3.0A -> ICL raw 50");
    CheckEq(t3.ccMode, DAGU_CHG_CC_3P0, "cc=3.0A is decoded as 3.0A");
    CheckEq(t3.zone, DAGU_CHG_ZONE_NORMAL, "25.0 C is the normal zone");
    Check(!t3.suspend, "cc=3.0A at 25 C is not suspended");
    Check(t3.apply, "a plugged cable is something to apply");

    DaguChargingSample s15 = Sample(DAGU_CHG_SNK_RP_1P5, DAGU_CHG_APSD_SDP);
    DaguChargingTarget t15 = Decide(&s15, &config);
    CheckEq(t15.iclMa, 1500, "cc=1.5A -> ICL 1500 mA");
    CheckEq(t15.fccMa, 2000, "cc=1.5A -> FCC 2000 mA");

    /* No Rp class at all, but APSD negotiated a real charger: the DCP/CDP/HVDCP row. */
    const UINT8 strong[] = {DAGU_CHG_APSD_DCP, DAGU_CHG_APSD_CDP, DAGU_CHG_APSD_QC2, DAGU_CHG_APSD_QC3};
    for (UINTN i = 0u; i < ARRAY_SIZE(strong); i++) {
        DaguChargingSample sd = Sample(0x00, strong[i]);
        DaguChargingTarget td = Decide(&sd, &config);
        CheckEq(td.iclMa, 2000, "DCP/CDP/HVDCP -> ICL 2000 mA");
        CheckEq(td.fccMa, 2500, "DCP/CDP/HVDCP -> FCC 2500 mA");
    }
}

/* ---------------------------------------------------------------------------------------------
 * 3. Pure SDP: the 500 mA floor that protects an ordinary USB port. */

static VOID TestSdpFloor(VOID)
{
    DaguChargingConfig config = Config(true, 250, 0u);

    /* No Rp, APSD says SDP: 500 mA, which is what the port promised. */
    DaguChargingSample sdp = Sample(0x00, DAGU_CHG_APSD_SDP);
    DaguChargingTarget tsdp = Decide(&sdp, &config);
    CheckEq(tsdp.iclMa, 500, "pure SDP -> ICL stays 500 mA");
    CheckEq(tsdp.iclRaw, 10, "pure SDP -> ICL raw 10");
    CheckEq(tsdp.ccMode, DAGU_CHG_CC_NONE, "pure SDP has no Rp class");

    /* Rp std (a 500 mA advertisement) with an SDP APSD result: still 500 mA. */
    DaguChargingSample std = Sample(DAGU_CHG_SNK_RP_STD, DAGU_CHG_APSD_SDP);
    CheckEq(Decide(&std, &config).iclMa, 500, "cc=std + SDP -> ICL stays 500 mA");

    /* A FLOAT / unclassified adapter is not a licence to pull more either. */
    DaguChargingSample flt = Sample(0x00, DAGU_CHG_APSD_FLOAT);
    CheckEq(Decide(&flt, &config).iclMa, 500, "FLOAT -> ICL stays 500 mA");

    /* No APSD result at all (the done bit is clear, so the byte is stale and must not be trusted). */
    DaguChargingSample stale = Sample(0x00, 0x00);
    stale.apsdStatus = 0x00; /* APSD has not re-run since the plugin */
    stale.apsdResult = DAGU_CHG_APSD_DCP;
    CheckEq(Decide(&stale, &config).iclMa, 500, "APSD not done -> stale DCP ignored, 500 mA");

    /* Whatever the cap says, the SDP row cannot be raised: the cap only ever lowers. */
    for (UINT32 cap = 0u; cap <= 4000u; cap += 500u) {
        DaguChargingConfig capped = Config(true, 250, cap);
        DaguChargingTarget t = Decide(&sdp, &capped);
        Check(t.iclMa <= 500u, "an SDP row is never raised by chg.limit");
    }
}

/* ---------------------------------------------------------------------------------------------
 * 4. The hard clamp and the operator cap. */

static VOID TestClamp(VOID)
{
    DaguChargingSample port = Sample(DAGU_CHG_SNK_RP_3P0, DAGU_CHG_APSD_SDP);

    /* The cap lowers both rails. */
    DaguChargingConfig cap1000 = Config(true, 250, 1000u);
    DaguChargingTarget t1000 = Decide(&port, &cap1000);
    CheckEq(t1000.iclMa, 1000, "cap 1000 mA lowers ICL");
    CheckEq(t1000.fccMa, 1000, "cap 1000 mA lowers FCC");

    /* ...flooring to the register step, never up. */
    DaguChargingConfig cap1234 = Config(true, 250, 1234u);
    DaguChargingTarget t1234 = Decide(&port, &cap1234);
    CheckEq(t1234.iclMa, 1200, "cap 1234 mA floors to 1200 mA");
    CheckEq(t1234.iclRaw, 24, "cap 1234 mA -> raw 24");
    Check(t1234.iclMa <= 1234u, "a rounded cap never exceeds the request");

    /* Above the row it does nothing: a cap is a ceiling, not a target. */
    DaguChargingConfig capBig = Config(true, 250, 5000u);
    DaguChargingTarget tBig = Decide(&port, &capBig);
    CheckEq(tBig.iclMa, 2500, "a cap above the row leaves the row alone");
    CheckEq(tBig.fccMa, 2500, "a cap above the row leaves FCC alone");

    /* A cap above the hardware ceiling is still a legal (if pointless) request: it must not raise
     * anything past 3000 mA either. */
    DaguChargingConfig cap3000 = Config(true, 250, 3000u);
    DaguChargingTarget t3000 = Decide(&port, &cap3000);
    Check(t3000.iclMa <= DAGU_CHG_ICL_MAX_HARD_MA, "cap 3000 mA stays under the ICL clamp");
    Check(t3000.fccMa <= DAGU_CHG_FCC_MAX_HARD_MA, "cap 3000 mA stays under the FCC clamp");

    /* Property sweep: no (class, temperature, cap) triple can encode above 60 LSB. */
    const UINT8 rps[] = {0x00, DAGU_CHG_SNK_RP_STD, DAGU_CHG_SNK_RP_1P5, DAGU_CHG_SNK_RP_3P0, 0x0E};
    const UINT8 apsds[] = {0x00, DAGU_CHG_APSD_SDP, DAGU_CHG_APSD_DCP, DAGU_CHG_APSD_CDP,
                           DAGU_CHG_APSD_QC3, DAGU_CHG_APSD_FLOAT};
    const INT32 temps[] = {-500, 0, 1, 100, 101, 419, 420, 450, 480, 1500};
    const UINT32 caps[] = {0u, 1u, 500u, 1234u, 2999u, 3000u, 3001u, 8000u, 0xFFFFFFFFu};
    for (UINTN r = 0u; r < ARRAY_SIZE(rps); r++) {
        for (UINTN a = 0u; a < ARRAY_SIZE(apsds); a++) {
            DaguChargingSample sample = Sample(rps[r], apsds[a]);
            for (UINTN t = 0u; t < ARRAY_SIZE(temps); t++) {
                for (UINTN c = 0u; c < ARRAY_SIZE(caps); c++) {
                    DaguChargingConfig config = Config(true, temps[t], caps[c]);
                    DaguChargingTarget target = Decide(&sample, &config);
                    const BOOL ok = target.iclRaw <= DAGU_CHG_RAW_MAX &&
                                    target.fccRaw <= DAGU_CHG_RAW_MAX &&
                                    target.iclMa <= DAGU_CHG_ICL_MAX_HARD_MA &&
                                    target.fccMa <= DAGU_CHG_FCC_MAX_HARD_MA;
                    Check(ok, "no policy combination can exceed the 3000 mA clamp");
                }
            }
        }
    }
}

/* ---------------------------------------------------------------------------------------------
 * 5. SW JEITA: both directions, every band edge, and the hysteresis. */

static VOID TestJeita(VOID)
{
    DaguChargingSample hot = Sample(DAGU_CHG_SNK_RP_3P0, DAGU_CHG_APSD_SDP);

    /* The reduce band, hot side: 42.0 C in, 41.9 C out. */
    DaguChargingConfig c420 = Config(true, 420, 0u);
    DaguChargingTarget t420 = Decide(&hot, &c420);
    CheckEq(t420.zone, DAGU_CHG_ZONE_REDUCED, "42.0 C is the reduced zone");
    CheckEq(t420.iclMa, 1000, "42.0 C caps ICL at 1000 mA");
    CheckEq(t420.fccMa, 1000, "42.0 C caps FCC at 1000 mA");
    Check(!t420.suspend, "42.0 C does not suspend");

    DaguChargingConfig c419 = Config(true, 419, 0u);
    DaguChargingTarget t419 = Decide(&hot, &c419);
    CheckEq(t419.zone, DAGU_CHG_ZONE_NORMAL, "41.9 C is the normal zone");
    CheckEq(t419.iclMa, 2500, "41.9 C restores the full row");

    /* 47.9 C is still a reduce, not yet a suspend. */
    DaguChargingConfig c479 = Config(true, 479, 0u);
    DaguChargingTarget t479 = Decide(&hot, &c479);
    CheckEq(t479.zone, DAGU_CHG_ZONE_REDUCED, "47.9 C is still the reduced zone");
    Check(!t479.suspend, "47.9 C does not suspend yet");

    /* 48.0 C suspends. */
    DaguChargingConfig c480 = Config(true, 480, 0u);
    DaguChargingTarget t480 = Decide(&hot, &c480);
    CheckEq(t480.zone, DAGU_CHG_ZONE_SUSPEND, "48.0 C is the suspend zone");
    Check(t480.suspend, "48.0 C suspends charging");
    CheckEq(t480.why[0], 'j', "48.0 C is refused as jeita-suspend");

    /* The reduce band, cold side: 10.0 C in, 10.1 C out, and 0.1 C still a reduce. */
    DaguChargingConfig c100 = Config(true, 100, 0u);
    DaguChargingTarget t100 = Decide(&hot, &c100);
    CheckEq(t100.zone, DAGU_CHG_ZONE_REDUCED, "10.0 C is the reduced zone");
    CheckEq(t100.iclMa, 1000, "10.0 C caps ICL at 1000 mA");

    DaguChargingConfig c101 = Config(true, 101, 0u);
    CheckEq(Decide(&hot, &c101).zone, DAGU_CHG_ZONE_NORMAL, "10.1 C is the normal zone");

    DaguChargingConfig c001 = Config(true, 1, 0u);
    DaguChargingTarget t001 = Decide(&hot, &c001);
    CheckEq(t001.zone, DAGU_CHG_ZONE_REDUCED, "0.1 C is the reduced zone");
    Check(!t001.suspend, "0.1 C does not suspend yet");

    /* 0.0 C suspends, and so does anything below it. */
    DaguChargingConfig c0 = Config(true, 0, 0u);
    DaguChargingTarget t0 = Decide(&hot, &c0);
    CheckEq(t0.zone, DAGU_CHG_ZONE_SUSPEND, "0.0 C is the suspend zone");
    Check(t0.suspend, "0.0 C suspends charging");

    DaguChargingConfig cNeg = Config(true, -1, 0u);
    Check(Decide(&hot, &cNeg).suspend, "-0.1 C suspends charging");

    /* Hysteresis, hot: once suspended, 47.9 .. 45.1 C must NOT resume; 45.0 C does, into the
     * reduce band, and only a real cool-down reaches the full row again. */
    DaguChargingState state;
    daguChargingStateReset(&state);
    DaguChargingConfig hotConfig = Config(true, 490, 0u);
    DaguChargingTarget first = {};
    daguChargingComputeTarget(&hot, &hotConfig, &state, &first);
    Check(first.suspend, "49.0 C latches the suspend");
    Check(state.suspended, "the latch is recorded");

    for (INT32 t = 479; t >= 451; t--) {
        DaguChargingConfig stuck = Config(true, t, 0u);
        DaguChargingTarget target = {};
        daguChargingComputeTarget(&hot, &stuck, &state, &target);
        Check(target.suspend, "47.9 .. 45.1 C stays suspended inside the recovery window");
    }

    /* A lost reading must not release the latch either: this is the case the first version of the
     * core got wrong, so it is checked with the latch explicitly set. */
    DaguChargingConfig lost = Config(false, 0, 0u);
    DaguChargingTarget tLost = {};
    daguChargingComputeTarget(&hot, &lost, &state, &tLost);
    Check(state.suspended, "an invalid reading leaves the latch set");
    Check(tLost.suspend, "an invalid reading keeps a latched suspend");
    CheckEq(tLost.zone, DAGU_CHG_ZONE_UNKNOWN, "an invalid reading is the unknown zone");

    DaguChargingConfig recover = Config(true, 450, 0u);
    DaguChargingTarget tConv = {};
    daguChargingComputeTarget(&hot, &recover, &state, &tConv);
    Check(!state.suspended, "45.0 C clears the latch");
    Check(!tConv.suspend, "45.0 C resumes charging");
    CheckEq(tConv.zone, DAGU_CHG_ZONE_REDUCED, "45.0 C resumes straight into the reduce band");
    CheckEq(tConv.iclMa, 1000, "45.0 C resumes at 1000 mA, not at the full row");

    DaguChargingConfig cool = Config(true, 250, 0u);
    DaguChargingTarget tCool = {};
    daguChargingComputeTarget(&hot, &cool, &state, &tCool);
    CheckEq(tCool.iclMa, 2500, "25.0 C is back on the full row");

    /* Hysteresis, cold: 0.0 C suspends, 2.9 C must not resume, 3.0 C resumes into the reduce band. */
    DaguChargingState cold;
    daguChargingStateReset(&cold);
    DaguChargingConfig freezing = Config(true, 0, 0u);
    DaguChargingTarget tFreeze = {};
    daguChargingComputeTarget(&hot, &freezing, &cold, &tFreeze);
    Check(tFreeze.suspend, "0.0 C latches the cold suspend");

    DaguChargingConfig coldStuck = Config(true, 29, 0u);
    DaguChargingTarget tColdStuck = {};
    daguChargingComputeTarget(&hot, &coldStuck, &cold, &tColdStuck);
    Check(tColdStuck.suspend, "2.9 C stays suspended");

    DaguChargingConfig coldOk = Config(true, 30, 0u);
    DaguChargingTarget tColdOk = {};
    daguChargingComputeTarget(&hot, &coldOk, &cold, &tColdOk);
    Check(!tColdOk.suspend, "3.0 C resumes");
    CheckEq(tColdOk.zone, DAGU_CHG_ZONE_REDUCED, "3.0 C resumes into the reduce band");
    CheckEq(tColdOk.iclMa, 1000, "3.0 C resumes at 1000 mA");

    /* The unknown zone from a cold start: conservative currents, no suspend (charging slowly beats
     * refusing to charge because one sensor is missing). */
    DaguChargingState fresh;
    daguChargingStateReset(&fresh);
    DaguChargingConfig noTemp = Config(false, 0, 0u);
    DaguChargingTarget tNo = {};
    daguChargingComputeTarget(&hot, &noTemp, &fresh, &tNo);
    Check(!tNo.suspend, "no temperature does not suspend");
    CheckEq(tNo.zone, DAGU_CHG_ZONE_UNKNOWN, "no temperature is the unknown zone");
    CheckEq(tNo.iclMa, 1500, "no temperature -> ICL 1500 mA");
    CheckEq(tNo.fccMa, 1500, "no temperature -> FCC 1500 mA");

    /* An implausible reading is the same as no reading, and must never latch. */
    DaguChargingState weird;
    daguChargingStateReset(&weird);
    DaguChargingConfig insane = Config(true, 2500, 0u); /* 250 C: a broken sensor */
    DaguChargingTarget tInsane = {};
    daguChargingComputeTarget(&hot, &insane, &weird, &tInsane);
    CheckEq(tInsane.zone, DAGU_CHG_ZONE_UNKNOWN, "an implausible reading is unknown");
    Check(!weird.suspended, "an implausible reading never latches");
}

/* ---------------------------------------------------------------------------------------------
 * 6. chg.en and the cable. */

static VOID TestEnableAndCable(VOID)
{
    DaguChargingSample sample = Sample(DAGU_CHG_SNK_RP_3P0, DAGU_CHG_APSD_SDP);

    DaguChargingConfig off = Config(true, 250, 0u);
    off.enabled = false;
    DaguChargingTarget tOff = Decide(&sample, &off);
    Check(tOff.apply, "chg.en=0 with a cable still has something to write");
    Check(tOff.suspend, "chg.en=0 suspends the input path");
    CheckEq(tOff.why[3], '.', "chg.en=0 names itself as the reason");

    DaguChargingSample unplugged = Sample(0x00, 0x00);
    unplugged.rtSts = 0x00;
    DaguChargingConfig on = Config(true, 250, 0u);
    DaguChargingTarget tNoCable = Decide(&unplugged, &on);
    Check(!tNoCable.apply, "no VBUS means nothing to apply");
    Check(!tNoCable.suspend, "no VBUS is not a suspend");

    /* A NULL sample or config must answer a zeroed, non-applying target, never a crash. */
    DaguChargingState state;
    daguChargingStateReset(&state);
    DaguChargingTarget tNull = {};
    daguChargingComputeTarget(NULL, &on, &state, &tNull);
    Check(!tNull.apply, "a NULL sample applies nothing");
    daguChargingComputeTarget(&sample, NULL, &state, &tNull);
    Check(!tNull.apply, "a NULL config applies nothing");
    /* A NULL state is legal: only the hysteresis latch is missing, and the decision still happens --
     * with the temperature classed unknown, i.e. the conservative row. */
    daguChargingComputeTarget(&sample, &on, NULL, &tNull);
    Check(tNull.apply, "a NULL state still decides, just without a latch");
    CheckEq(tNull.zone, DAGU_CHG_ZONE_UNKNOWN, "a NULL state cannot classify a temperature");
}

/* ---------------------------------------------------------------------------------------------
 * 7. The whitelist: the closed set, and the registers that must never appear in a plan. */

static VOID TestWhitelist(VOID)
{
    Check(daguChargingIsWritable(DAGU_CHG_REG_USBIN_CMD_IL), "USBIN_CMD_IL is writable");
    Check(daguChargingIsWritable(DAGU_CHG_REG_USBIN_CMD_ICL_OVERRIDE), "ICL_OVERRIDE is writable");
    Check(daguChargingIsWritable(DAGU_CHG_REG_USBIN_CURRENT_LIMIT_CFG), "CURRENT_LIMIT_CFG is writable");
    Check(daguChargingIsWritable(DAGU_CHG_REG_CHGR_FAST_CHARGE_CFG), "FAST_CHARGE_CFG is writable");

    Check(!daguChargingIsWritable(kRegFloatVoltage), "float voltage is not writable");
    Check(!daguChargingIsWritable(kRegItermUpMsb), "the ITerm upper threshold is not writable");
    Check(!daguChargingIsWritable(kRegItermUpLsb), "the ITerm lower threshold is not writable");
    Check(!daguChargingIsWritable(kRegShipMode), "ship mode is not writable");
    Check(!daguChargingIsWritable(DAGU_CHG_REG_CHGR_STATUS1), "a status register is not writable");
    Check(!daguChargingIsWritable(DAGU_CHG_REG_USBIN_APSD_STATUS), "APSD status is not writable");
    Check(!daguChargingIsWritable(0x0000), "address 0 is not writable");
    Check(!daguChargingIsWritable(0xFFFF), "address 0xFFFF is not writable");

    /* Legal value/mask combinations. */
    Check(daguChargingWriteLegal(DAGU_CHG_REG_USBIN_CMD_IL, 0x01, 0x01), "suspend is a legal write");
    Check(daguChargingWriteLegal(DAGU_CHG_REG_USBIN_CMD_IL, 0x00, 0x01), "resume is a legal write");
    Check(!daguChargingWriteLegal(DAGU_CHG_REG_USBIN_CMD_IL, 0x02, 0x02), "bit 1 of CMD_IL is not ours");
    Check(!daguChargingWriteLegal(DAGU_CHG_REG_USBIN_CMD_IL, 0xFF, 0xFF), "CMD_IL is never a full byte");
    Check(!daguChargingWriteLegal(DAGU_CHG_REG_USBIN_CMD_IL, 0x02, 0x01), "a value outside its mask is refused");
    Check(daguChargingWriteLegal(DAGU_CHG_REG_USBIN_CURRENT_LIMIT_CFG, 60, 0xFF),
          "raw 60 (3000 mA) is a legal ICL");
    Check(!daguChargingWriteLegal(DAGU_CHG_REG_USBIN_CURRENT_LIMIT_CFG, 61, 0xFF),
          "raw 61 is above the clamp");
    Check(!daguChargingWriteLegal(DAGU_CHG_REG_USBIN_CURRENT_LIMIT_CFG, 10, 0x0F),
          "a current register is never a masked write");
    Check(daguChargingWriteLegal(DAGU_CHG_REG_CHGR_FAST_CHARGE_CFG, 50, 0xFF), "raw 50 FCC is legal");
    Check(!daguChargingWriteLegal(DAGU_CHG_REG_CHGR_FAST_CHARGE_CFG, 200, 0xFF), "raw 200 FCC is refused");
    Check(!daguChargingWriteLegal(kRegFloatVoltage, 0x2C, 0xFF), "a float-voltage write is refused");
}

/* ---------------------------------------------------------------------------------------------
 * 8. The plan: order, no-op skipping, suspension, and the property that no generated plan can
 *    contain a forbidden address. */

static VOID TestPlan(VOID)
{
    DaguChargingConfig config = Config(true, 250, 0u);
    DaguChargingSample sample = Sample(DAGU_CHG_SNK_RP_3P0, DAGU_CHG_APSD_SDP);
    DaguChargingTarget target = Decide(&sample, &config);

    struct DaguChargingWrite plan[DAGU_CHG_PLAN_MAX];
    /*
     * The v59 boot case: the cable is in, the charger is NOT suspended, the ICL sits at 500 mA and
     * the FCC at 2000 mA, so the plan is the three programming steps and no unsuspend -- there is
     * nothing to clear.
     */
    UINTN count = daguChargingPlanWrites(&sample, &target, false, plan, (UINTN)DAGU_CHG_PLAN_MAX);
    CheckEq(count, 3, "the v59 boot case needs three writes");
    if (count == 3u) {
        CheckEq(plan[0].addr, DAGU_CHG_REG_USBIN_CURRENT_LIMIT_CFG, "step 1 programs the ICL");
        CheckEq(plan[0].value, 50, "step 1 asks for 2500 mA");
        CheckEq(plan[0].mask, 0xFF, "step 1 is a whole-byte write");
        CheckEq(plan[1].addr, DAGU_CHG_REG_USBIN_CMD_ICL_OVERRIDE, "step 2 takes the ICL override");
        CheckEq(plan[1].value, DAGU_CHG_ICL_OVERRIDE_BIT, "step 2 sets the override bit");
        CheckEq(plan[2].addr, DAGU_CHG_REG_CHGR_FAST_CHARGE_CFG, "step 3 programs the FCC");
        CheckEq(plan[2].value, 50, "step 3 asks for 2500 mA");
    }

    /* A suspended charger with stale currents needs all four: program the limit, take the override,
     * raise the FCC, and only then clear the suspend -- the input path must not open on a limit that
     * has not been programmed yet. */
    DaguChargingSample dormant = Sample(DAGU_CHG_SNK_RP_3P0, DAGU_CHG_APSD_SDP);
    dormant.cmdIl = DAGU_CHG_USBIN_SUSPEND_BIT;
    count = daguChargingPlanWrites(&dormant, &target, false, plan, (UINTN)DAGU_CHG_PLAN_MAX);
    CheckEq(count, 4, "a suspended charger with stale currents needs all four writes");
    if (count == 4u) {
        CheckEq(plan[0].addr, DAGU_CHG_REG_USBIN_CURRENT_LIMIT_CFG, "dormant step 1 is the ICL");
        CheckEq(plan[1].addr, DAGU_CHG_REG_USBIN_CMD_ICL_OVERRIDE, "dormant step 2 is the override");
        CheckEq(plan[2].addr, DAGU_CHG_REG_CHGR_FAST_CHARGE_CFG, "dormant step 3 is the FCC");
        CheckEq(plan[3].addr, DAGU_CHG_REG_USBIN_CMD_IL, "dormant step 4 is the unsuspend, last");
        CheckEq(plan[3].value, 0, "dormant step 4 clears the suspend bit");
        CheckEq(plan[3].mask, DAGU_CHG_USBIN_SUSPEND_BIT, "dormant step 4 touches only the suspend bit");
    }

    /* Nothing to do when the registers already hold the target: a 1 Hz cycle must not write. */
    DaguChargingSample already = sample;
    already.iclCfg = target.iclRaw;
    already.fccCfg = target.fccRaw;
    already.iclOverride = DAGU_CHG_ICL_OVERRIDE_BIT;
    already.cmdIl = 0x00;
    CheckEq(daguChargingPlanWrites(&already, &target, false, plan, (UINTN)DAGU_CHG_PLAN_MAX), 0,
            "a converged charger needs no writes");

    /* force re-emits everything (chg.apply). */
    CheckEq(daguChargingPlanWrites(&already, &target, true, plan, (UINTN)DAGU_CHG_PLAN_MAX), 4,
            "chg.apply re-emits the whole plan");

    /* A suspend is exactly one write, and it is CMD_IL. */
    DaguChargingConfig hot = Config(true, 490, 0u);
    DaguChargingTarget tHot = Decide(&sample, &hot);
    UINTN suspends = daguChargingPlanWrites(&sample, &tHot, false, plan, (UINTN)DAGU_CHG_PLAN_MAX);
    CheckEq(suspends, 1, "a suspend is a single write");
    if (suspends == 1u) {
        CheckEq(plan[0].addr, DAGU_CHG_REG_USBIN_CMD_IL, "the suspend write is CMD_IL");
        CheckEq(plan[0].value, 0x01, "the suspend write sets bit 0");
    }

    /* Already suspended: no write until something changes. */
    DaguChargingSample suspended = sample;
    suspended.cmdIl = 0x01;
    CheckEq(daguChargingPlanWrites(&suspended, &tHot, false, plan, (UINTN)DAGU_CHG_PLAN_MAX), 0,
            "an already suspended charger needs no write");

    /* Resuming writes the limit first and clears the suspend last, whatever else is already right. */
    DaguChargingSample resumable = sample;
    resumable.cmdIl = 0x01;
    resumable.iclCfg = target.iclRaw;
    resumable.fccCfg = target.fccRaw;
    resumable.iclOverride = DAGU_CHG_ICL_OVERRIDE_BIT;
    count = daguChargingPlanWrites(&resumable, &target, false, plan, (UINTN)DAGU_CHG_PLAN_MAX);
    CheckEq(count, 1, "a resume from a converged state is one write");
    if (count == 1u) {
        CheckEq(plan[0].addr, DAGU_CHG_REG_USBIN_CMD_IL, "the resume write is CMD_IL");
        CheckEq(plan[0].value, 0, "the resume write clears bit 0");
    }

    /* A partial plan is refused outright rather than truncated. */
    CheckEq(daguChargingPlanWrites(&sample, &target, true, plan, 2), 0,
            "a plan that does not fit is not truncated");
    CheckEq(daguChargingPlanWrites(NULL, &target, true, plan, (UINTN)DAGU_CHG_PLAN_MAX), 0,
            "a NULL sample builds no plan");

    /* Property sweep: every generated plan is legal and touches only whitelisted registers, in the
     * documented relative order (the ICL is programmed before the override, and the unsuspend is the
     * last entry). */
    const UINT8 rps[] = {0x00, DAGU_CHG_SNK_RP_STD, DAGU_CHG_SNK_RP_1P5, DAGU_CHG_SNK_RP_3P0};
    const UINT8 apsds[] = {0x00, DAGU_CHG_APSD_SDP, DAGU_CHG_APSD_DCP, DAGU_CHG_APSD_QC3};
    const INT32 temps[] = {-50, 0, 1, 100, 101, 420, 450, 480, 900};
    const UINT32 caps[] = {0u, 500u, 1000u, 3000u};
    for (UINTN r = 0u; r < ARRAY_SIZE(rps); r++) {
        for (UINTN a = 0u; a < ARRAY_SIZE(apsds); a++) {
            DaguChargingSample s = Sample(rps[r], apsds[a]);
            for (UINTN t = 0u; t < ARRAY_SIZE(temps); t++) {
                for (UINTN c = 0u; c < ARRAY_SIZE(caps); c++) {
                    DaguChargingConfig cfg = Config(true, temps[t], caps[c]);
                    DaguChargingTarget tgt = Decide(&s, &cfg);
                    struct DaguChargingWrite p[DAGU_CHG_PLAN_MAX];
                    const UINTN n =
                        daguChargingPlanWrites(&s, &tgt, false, p, (UINTN)DAGU_CHG_PLAN_MAX);
                    Check(n <= (UINTN)DAGU_CHG_PLAN_MAX, "a plan never exceeds four entries");

                    UINTN iclAt = 0u;
                    UINTN overrideAt = 0u;
                    UINTN fccAt = 0u;
                    UINTN unsuspendAt = 0u;
                    BOOL legal = true;
                    for (UINTN i = 0u; i < n; i++) {
                        legal = legal && daguChargingWriteLegal(p[i].addr, p[i].value, p[i].mask);
                        legal = legal && daguChargingIsWritable(p[i].addr);
                        if (p[i].addr == DAGU_CHG_REG_USBIN_CURRENT_LIMIT_CFG) {
                            iclAt = i + 1u;
                        } else if (p[i].addr == DAGU_CHG_REG_USBIN_CMD_ICL_OVERRIDE) {
                            overrideAt = i + 1u;
                        } else if (p[i].addr == DAGU_CHG_REG_CHGR_FAST_CHARGE_CFG) {
                            fccAt = i + 1u;
                        } else if (p[i].addr == DAGU_CHG_REG_USBIN_CMD_IL && p[i].value == 0u) {
                            unsuspendAt = i + 1u;
                        }
                    }
                    Check(legal, "every generated plan entry is legal and whitelisted");
                    if (iclAt != 0u && overrideAt != 0u) {
                        Check(iclAt < overrideAt, "the ICL is programmed before the override");
                    }
                    if (overrideAt != 0u && fccAt != 0u) {
                        Check(overrideAt < fccAt, "the override is taken before the FCC is raised");
                    }
                    if (unsuspendAt != 0u) {
                        CheckEq(unsuspendAt, n, "the unsuspend is always the last step");
                    }
                }
            }
        }
    }
}

/* ---------------------------------------------------------------------------------------------
 * 9. The fake SPMI device. A real register file over the driver's own transport ABI: the executor
 *    below is the same function the kernel half calls, so everything it proves holds on the board. */

struct FakePmic {
    UINT8 regs[0x600];              /* addresses 0x1000 .. 0x15FF */
    UINT16 written[16];             /* every address a write actually reached, in order */
    UINT32 writes;
    UINT32 reads;
    INT32 nextWriteRc;              /* non-zero = make the next write fail with this rc */
    BOOL lieOnReadback;             /* "accept" the write but keep the old value */
    BOOL writeRefused;              /* refuse every write, like an unowned peripheral */
};

static VOID FakeReset(FakePmic *fake)
{
    for (UINTN i = 0u; i < sizeof(fake->regs); i++) {
        fake->regs[i] = 0u;
    }
    for (UINTN i = 0u; i < ARRAY_SIZE(fake->written); i++) {
        fake->written[i] = 0u;
    }
    fake->writes = 0u;
    fake->reads = 0u;
    fake->nextWriteRc = 0;
    fake->lieOnReadback = false;
    fake->writeRefused = false;
}

/* The v59 boot state, byte for byte: what package/Sensors/qcom/DaguPmicPower.cpp measured before
 * this driver existed. */
static VOID FakeLoadV59(FakePmic *fake)
{
    FakeReset(fake);
    fake->regs[0x1310 - 0x1000] = 0x10; /* USBIN INT_RT_STS: VBUS present */
    fake->regs[0x1307 - 0x1000] = 0x11; /* APSD_STATUS: DTC done + enumeration done */
    fake->regs[0x1308 - 0x1000] = 0x01; /* APSD_RESULT: SDP */
    fake->regs[0x1506 - 0x1000] = 0x02; /* TYPEC SNK: Rp 3.0 A */
    fake->regs[0x1006 - 0x1000] = 0x03; /* CHGR status 1: FULLON */
    fake->regs[0x100D - 0x1000] = 0x00; /* CHGR status 7: PMIC JEITA off */
    fake->regs[0x1370 - 0x1000] = 10;   /* ICL 500 mA */
    fake->regs[0x1061 - 0x1000] = 40;   /* FCC 2000 mA */
    fake->regs[0x1340 - 0x1000] = 0x00; /* not suspended */
    fake->regs[0x1342 - 0x1000] = 0x00; /* no override */
}

static INT32 FakeRead(VOID *ctx, UINT16 addr, UINT8 *value)
{
    FakePmic *fake = (FakePmic *)ctx;
    if (fake == NULL || value == NULL || addr < 0x1000u || addr > 0x15FFu) {
        return -5;
    }
    fake->reads++;
    *value = fake->regs[addr - 0x1000u];
    return 0;
}

static INT32 FakeWrite(VOID *ctx, UINT16 addr, UINT8 value)
{
    FakePmic *fake = (FakePmic *)ctx;
    if (fake == NULL || addr < 0x1000u || addr > 0x15FFu) {
        return -5;
    }
    if (fake->writeRefused) {
        return -5;
    }
    /* A forbidden address must never even reach the transport: fail loudly if the gate regressed. */
    if (!daguChargingIsWritable(addr)) {
        std::printf("FAIL the transport was asked to write non-whitelisted 0x%04x\n", (unsigned)addr);
        gFailures++;
        gChecks++;
        return -5;
    }
    if (fake->nextWriteRc != 0) {
        const INT32 rc = fake->nextWriteRc;
        fake->nextWriteRc = 0;
        return rc;
    }
    fake->writes++;
    if (fake->writes <= ARRAY_SIZE(fake->written)) {
        fake->written[fake->writes - 1u] = addr;
    }
    if (!fake->lieOnReadback) {
        fake->regs[addr - 0x1000u] = value;
    }
    return 0;
}

static DaguChargingTransport FakeTransport(FakePmic *fake)
{
    DaguChargingTransport io = {};
    io.read = FakeRead;
    io.write = FakeWrite;
    io.ctx = fake;
    return io;
}

/* Read the sample back out of the fake device exactly the way the kernel half fills it. */
static DaguChargingSample FakeSample(const FakePmic *fake)
{
    DaguChargingSample sample = {};
    sample.rtSts = fake->regs[0x1310 - 0x1000];
    sample.apsdStatus = fake->regs[0x1307 - 0x1000];
    sample.apsdResult = fake->regs[0x1308 - 0x1000];
    sample.snkStatus = fake->regs[0x1506 - 0x1000];
    sample.chgrStatus1 = fake->regs[0x1006 - 0x1000];
    sample.chgrStatus7 = fake->regs[0x100D - 0x1000];
    sample.iclCfg = fake->regs[0x1370 - 0x1000];
    sample.fccCfg = fake->regs[0x1061 - 0x1000];
    sample.cmdIl = fake->regs[0x1340 - 0x1000];
    sample.iclOverride = fake->regs[0x1342 - 0x1000];
    return sample;
}

static VOID TestEndToEnd(VOID)
{
    FakePmic fake;
    FakeLoadV59(&fake);
    DaguChargingTransport io = FakeTransport(&fake);
    DaguChargingState state;
    daguChargingStateReset(&state);
    DaguChargingCounters counters = {};
    DaguChargingConfig config = Config(true, 250, 0u);

    /* Cycle 1: the boot case. 3.0 A port, 500 mA limit -> 2500 mA, in the documented order. */
    DaguChargingSample sample = FakeSample(&fake);
    DaguChargingTarget target = {};
    daguChargingComputeTarget(&sample, &config, &state, &target);
    CheckEq(target.iclMa, 2500, "e2e: the boot row is 2500 mA");
    CheckEq(target.fccMa, 2500, "e2e: the boot row is 2500 mA on FCC too");

    struct DaguChargingWrite plan[DAGU_CHG_PLAN_MAX];
    UINTN count = daguChargingPlanWrites(&sample, &target, false, plan, (UINTN)DAGU_CHG_PLAN_MAX);
    CheckEq(count, 3, "e2e: three writes are planned (nothing to unsuspend)");
    CheckEq(daguChargingExecutePlan(&io, plan, count, &counters), 0, "e2e: the plan executes cleanly");
    CheckEq(counters.writes, 3, "e2e: three writes landed");
    CheckEq(counters.refused, 0, "e2e: nothing was refused");
    CheckEq(counters.mismatches, 0, "e2e: every write read back");
    CheckEq(counters.ioErrors, 0, "e2e: no transport errors");

    CheckEq(fake.regs[0x1370 - 0x1000], 50, "e2e: ICL is now raw 50 (2500 mA)");
    CheckEq(fake.regs[0x1342 - 0x1000], 0x01, "e2e: the ICL override is set");
    CheckEq(fake.regs[0x1061 - 0x1000], 50, "e2e: FCC is now raw 50 (2500 mA)");
    CheckEq(fake.regs[0x1340 - 0x1000], 0x00, "e2e: not suspended");
    CheckEq(fake.writes, 3, "e2e: the device saw exactly three writes");
    if (fake.writes == 3u) {
        CheckEq(fake.written[0], DAGU_CHG_REG_USBIN_CURRENT_LIMIT_CFG, "e2e: write order is ICL first");
        CheckEq(fake.written[1], DAGU_CHG_REG_USBIN_CMD_ICL_OVERRIDE, "e2e: then the override");
        CheckEq(fake.written[2], DAGU_CHG_REG_CHGR_FAST_CHARGE_CFG, "e2e: then the FCC");
    }

    /* Cycle 2, same cable: the registers already hold the target, so nothing is written. */
    sample = FakeSample(&fake);
    daguChargingComputeTarget(&sample, &config, &state, &target);
    count = daguChargingPlanWrites(&sample, &target, false, plan, (UINTN)DAGU_CHG_PLAN_MAX);
    CheckEq(count, 0, "e2e: the second cycle is a no-op");
    CheckEq(daguChargingExecutePlan(&io, plan, count, &counters), 0, "e2e: an empty plan executes");
    CheckEq(fake.writes, 3, "e2e: the no-op cycle wrote nothing");

    /* Hot pack: suspend with one write, and the reserved bits of CMD_IL survive the masked write. */
    fake.regs[0x1340 - 0x1000] = 0x80; /* a bit this driver does not own */
    DaguChargingConfig hot = Config(true, 490, 0u);
    sample = FakeSample(&fake);
    daguChargingComputeTarget(&sample, &hot, &state, &target);
    Check(target.suspend, "e2e: 49.0 C suspends");
    count = daguChargingPlanWrites(&sample, &target, false, plan, (UINTN)DAGU_CHG_PLAN_MAX);
    CheckEq(count, 1, "e2e: the suspend is one write");
    CheckEq(daguChargingExecutePlan(&io, plan, count, &counters), 0, "e2e: the suspend executes");
    CheckEq(fake.regs[0x1340 - 0x1000], 0x81, "e2e: the suspend preserves the other CMD_IL bits");
    CheckEq(fake.writes, 4, "e2e: one more write");

    /* Still hot: nothing to do. */
    sample = FakeSample(&fake);
    daguChargingComputeTarget(&sample, &hot, &state, &target);
    CheckEq(daguChargingPlanWrites(&sample, &target, false, plan, (UINTN)DAGU_CHG_PLAN_MAX), 0,
            "e2e: still hot, still suspended, nothing to write");

    /* Cooled to 45.0 C: the latch clears, and 45.0 C is already the reduce band, so the cycle
     * re-programs both rails down to 1000 mA and only then clears the suspend. */
    DaguChargingConfig coolEnough = Config(true, 450, 0u);
    sample = FakeSample(&fake);
    daguChargingComputeTarget(&sample, &coolEnough, &state, &target);
    Check(!target.suspend, "e2e: 45.0 C resumes");
    CheckEq(target.iclMa, 1000, "e2e: 45.0 C resumes into the reduce band");
    count = daguChargingPlanWrites(&sample, &target, false, plan, (UINTN)DAGU_CHG_PLAN_MAX);
    CheckEq(count, 3, "e2e: the resume is ICL + FCC + unsuspend");
    CheckEq(daguChargingExecutePlan(&io, plan, count, &counters), 0, "e2e: the resume executes");
    CheckEq(fake.regs[0x1370 - 0x1000], 20, "e2e: ICL is now raw 20 (1000 mA)");
    CheckEq(fake.regs[0x1061 - 0x1000], 20, "e2e: FCC is now raw 20 (1000 mA)");
    CheckEq(fake.regs[0x1340 - 0x1000], 0x80, "e2e: the resume clears only bit 0");
    CheckEq(counters.skipped, 0, "e2e: no write was skipped");

    /* A skip does happen when the masked write already holds its value: force an already-resumed
     * CMD_IL byte through a forced plan. */
    DaguChargingCounters skipCounters = {};
    struct DaguChargingWrite forced[DAGU_CHG_PLAN_MAX];
    UINTN forcedCount = daguChargingPlanWrites(&sample, &target, true, forced, (UINTN)DAGU_CHG_PLAN_MAX);
    CheckEq(forcedCount, 4, "e2e: a forced plan is always four writes");
    const UINT32 beforeSkip = fake.writes;
    (void)daguChargingExecutePlan(&io, forced, forcedCount, &skipCounters);
    CheckEq(skipCounters.skipped, 2, "e2e: the already-set override and clear unsuspend are skipped");
    CheckEq(fake.writes - beforeSkip, 2, "e2e: only the two whole-byte current writes landed");

    /* A write the PMIC ignored: the readback catches it instead of reporting success. */
    FakePmic lying;
    FakeLoadV59(&lying);
    lying.lieOnReadback = true;
    DaguChargingTransport lyingIo = FakeTransport(&lying);
    DaguChargingCounters lieCounters = {};
    daguChargingStateReset(&state);
    DaguChargingSample lieSample = FakeSample(&lying);
    DaguChargingTarget lieTarget = {};
    daguChargingComputeTarget(&lieSample, &config, &state, &lieTarget);
    count = daguChargingPlanWrites(&lieSample, &lieTarget, false, plan, (UINTN)DAGU_CHG_PLAN_MAX);
    CheckEq(daguChargingExecutePlan(&lyingIo, plan, count, &lieCounters), DAGU_CHG_RC_READBACK,
            "e2e: an ignored write is caught by the readback");
    CheckEq(lieCounters.mismatches, 1, "e2e: the mismatch is counted");
    CheckEq(lieCounters.writes, 0, "e2e: an unverified write is not counted as a write");

    /* A transport failure passes the transport's own code through. */
    FakePmic failing;
    FakeLoadV59(&failing);
    failing.nextWriteRc = -110;
    DaguChargingTransport failingIo = FakeTransport(&failing);
    DaguChargingCounters failCounters = {};
    daguChargingStateReset(&state);
    DaguChargingSample failSample = FakeSample(&failing);
    DaguChargingTarget failTarget = {};
    daguChargingComputeTarget(&failSample, &config, &state, &failTarget);
    count = daguChargingPlanWrites(&failSample, &failTarget, false, plan, (UINTN)DAGU_CHG_PLAN_MAX);
    CheckEq(daguChargingExecutePlan(&failingIo, plan, count, &failCounters), -110,
            "e2e: a timeout is returned unchanged");
    CheckEq(failCounters.ioErrors, 1, "e2e: the transport error is counted");

    /* Unplugged: no sample, no plan, no write. */
    FakePmic unplugged;
    FakeReset(&unplugged);
    DaguChargingTransport unpluggedIo = FakeTransport(&unplugged);
    DaguChargingCounters unpluggedCounters = {};
    DaguChargingState unpluggedState;
    daguChargingStateReset(&unpluggedState);
    DaguChargingSample unpluggedSample = FakeSample(&unplugged);
    DaguChargingTarget unpluggedTarget = {};
    daguChargingComputeTarget(&unpluggedSample, &config, &unpluggedState, &unpluggedTarget);
    count = daguChargingPlanWrites(&unpluggedSample, &unpluggedTarget, false, plan,
                                    (UINTN)DAGU_CHG_PLAN_MAX);
    CheckEq(count, 0, "e2e: an unplugged charger gets no plan");
    CheckEq(daguChargingExecutePlan(&unpluggedIo, plan, count, &unpluggedCounters), 0,
            "e2e: an empty plan is a success");
    CheckEq(unplugged.writes, 0, "e2e: an unplugged charger saw no writes");
}

/* ---------------------------------------------------------------------------------------------
 * 10. The forbidden writes, refused at the last possible moment. */

static VOID TestForbiddenWrites(VOID)
{
    FakePmic fake;
    FakeLoadV59(&fake);
    DaguChargingTransport io = FakeTransport(&fake);

    const UINT16 forbidden[] = {kRegFloatVoltage, kRegItermUpMsb, kRegItermUpLsb, kRegShipMode,
                                DAGU_CHG_REG_CHGR_STATUS1, 0x1200, 0x0000};
    for (UINTN i = 0u; i < ARRAY_SIZE(forbidden); i++) {
        const struct DaguChargingWrite plan[1] = {{forbidden[i], 0x2C, 0xFF}};
        DaguChargingCounters counters = {};
        CheckEq(daguChargingExecutePlan(&io, plan, 1, &counters), DAGU_CHG_RC_REFUSED,
                "a forbidden address is refused");
        CheckEq(counters.refused, 1, "the refusal is counted");
        CheckEq(fake.writes, 0, "a refused plan never reaches the device");
    }

    /* An illegal value on a whitelisted register is refused for the same reason: the gate is the
     * (address, value, mask) triple, not just the address. */
    const struct DaguChargingWrite tooMuch[1] = {
        {DAGU_CHG_REG_USBIN_CURRENT_LIMIT_CFG, 61, 0xFF}};
    DaguChargingCounters counters = {};
    CheckEq(daguChargingExecutePlan(&io, tooMuch, 1, &counters), DAGU_CHG_RC_REFUSED,
            "an over-clamp current is refused");
    CheckEq(fake.writes, 0, "the over-clamp current never reached the device");

    const struct DaguChargingWrite badMask[1] = {{DAGU_CHG_REG_USBIN_CMD_IL, 0x03, 0x03}};
    DaguChargingCounters maskCounters = {};
    CheckEq(daguChargingExecutePlan(&io, badMask, 1, &maskCounters), DAGU_CHG_RC_REFUSED,
            "a CMD_IL write that names bit 1 is refused");

    /* Over-long and NULL plans. */
    struct DaguChargingWrite longPlan[8] = {};
    CheckEq(daguChargingExecutePlan(&io, longPlan, 8, &counters), DAGU_CHG_RC_BADARG,
            "a plan longer than four entries is refused");
    CheckEq(daguChargingExecutePlan(&io, NULL, 0, &counters), DAGU_CHG_RC_BADARG,
            "a NULL plan is refused");
    DaguChargingTransport noTransport = {};
    CheckEq(daguChargingExecutePlan(&noTransport, longPlan, 0, &counters), DAGU_CHG_RC_BADARG,
            "a NULL transport is refused");
}

/* ---------------------------------------------------------------------------------------------
 * 11. The battery temperature: the real HWMonitor slot, fresh vs stale vs absent.
 *
 * This is the safety edge the module was reworked for. `power.battery.temp_deci_c` is published by
 * package/Power/battery; the charger accepts it only inside a 10 s window and only while it is plausible.
 * Everything else is "no temperature", which must land on the conservative temp-na row (both rails
 * 1500 mA, no suspend) and must never release a latched suspend.
 *
 * The registry's clock is injected, so "9 s later" and "11 s later" are exact test inputs. */

static UINT64 gTestClockUs;

static UINT64 TestClock(void)
{
    return gTestClockUs;
}

static HwMonHandle RegisterTempSlot(void)
{
    HwMonValueDesc desc = {};
    desc.path = DAGU_CHG_TEMP_NODE;
    desc.group = "power";
    desc.unit = "0.1C";
    desc.kind = HW_MON_I64;
    desc.level = HW_MON_LVL_BASIC;
    desc.perms = HW_MON_PERM_R;
    desc.multi_writer = 0;
    return hw_mon_register_value(&desc);
}

static void TestTemperature(VOID)
{
    hw_mon_registry_reset();
    gTestClockUs = 5000000u; /* an arbitrary origin: "published at boot" must not alias a zero clock */
    hw_mon_set_clock_for_test(TestClock);

    /* 1. Nothing registered yet: the charger links and refuses to guess. */
    INT32 temp = 0;
    Check(!daguChargingReadBatteryTemp(&temp, DAGU_CHG_TEMP_MAX_AGE_MS),
          "no battery stack -> no temperature (ENOENT)");
    DaguChargingConfig noTemp = Config(false, 0, 0u);
    DaguChargingSample portSample = Sample(DAGU_CHG_SNK_RP_3P0, DAGU_CHG_APSD_SDP);
    CheckEq(Decide(&portSample, &noTemp).iclMa, 1500,
            "no temperature -> the conservative 1500 mA temp-na row");

    /* 2. A fresh reading is accepted and drives the real bands. */
    const HwMonHandle handle = RegisterTempSlot();
    Check(handle != HW_MON_INVALID_HANDLE, "the temperature slot registers");
    Check(hw_mon_publish_i64(handle, 250), "25.0 C is published");
    Check(daguChargingReadBatteryTemp(&temp, DAGU_CHG_TEMP_MAX_AGE_MS), "a fresh temperature is read");
    CheckEq((UINT32)(INT16)temp, 250u, "the reading is the published 0.1 C value");

    /* 3. The window boundary: 9 s is fresh, 11 s is ESTALE (and therefore no temperature). */
    gTestClockUs += 9000000u;
    Check(daguChargingReadBatteryTemp(&temp, DAGU_CHG_TEMP_MAX_AGE_MS), "9 s old is still fresh");
    gTestClockUs += 2000000u;
    Check(!daguChargingReadBatteryTemp(&temp, DAGU_CHG_TEMP_MAX_AGE_MS),
          "11 s old is ESTALE -> no temperature");

    /* A stale reading must not steer JEITA: it is exactly the no-temperature row. */
    DaguChargingState stale;
    daguChargingStateReset(&stale);
    DaguChargingConfig staleConfig = Config(false, 0, 0u);
    DaguChargingSample hotPort = Sample(DAGU_CHG_SNK_RP_3P0, DAGU_CHG_APSD_SDP);
    DaguChargingTarget staleTarget = {};
    daguChargingComputeTarget(&hotPort, &staleConfig, &stale, &staleTarget);
    CheckEq(staleTarget.iclMa, 1500, "a stale temperature drops to the temp-na ICL row");
    CheckEq(staleTarget.fccMa, 1500, "a stale temperature drops to the temp-na FCC row");
    CheckEq(staleTarget.zone, DAGU_CHG_ZONE_UNKNOWN, "a stale temperature is the unknown zone");
    Check(!staleTarget.suspend, "a stale temperature does not itself suspend");

    /* 4. A new publication is fresh again: ESTALE never sticks. */
    Check(hw_mon_publish_i64(handle, 490), "49.0 C is published");
    Check(daguChargingReadBatteryTemp(&temp, DAGU_CHG_TEMP_MAX_AGE_MS), "the new reading is fresh");
    CheckEq((UINT32)(INT16)temp, 490u, "the fresh read returns 49.0 C");
    DaguChargingState hotState;
    daguChargingStateReset(&hotState);
    DaguChargingConfig hotConfig = Config(true, temp, 0u);
    DaguChargingTarget hotTarget = {};
    daguChargingComputeTarget(&hotPort, &hotConfig, &hotState, &hotTarget);
    Check(hotTarget.suspend, "49.0 C from the slot suspends charging");

    /* ...and once the slot goes stale while suspended, the latch must survive: a charger that resumed
     * because its thermometer died would be the exact failure this module exists to prevent. */
    gTestClockUs += 11000000u;
    DaguChargingConfig lost = Config(false, 0, 0u);
    DaguChargingTarget lostTarget = {};
    daguChargingComputeTarget(&hotPort, &lost, &hotState, &lostTarget);
    Check(hotState.suspended, "a stale temperature leaves the suspend latch set");
    Check(lostTarget.suspend, "a stale temperature keeps the latched suspend");
    CheckEq(lostTarget.zone, DAGU_CHG_ZONE_UNKNOWN, "a stale temperature stays in the unknown zone");

    /* 5. An explicitly invalidated slot is ESTALE even inside the window (the battery hub does this when a
     *    gauge read fails), and an implausible number is refused although it is fresh. */
    Check(hw_mon_publish_i64(handle, 250), "25.0 C is published again");
    Check(daguChargingReadBatteryTemp(&temp, DAGU_CHG_TEMP_MAX_AGE_MS), "the reading is fresh again");
    Check(hw_mon_invalidate_handle(handle), "the slot can be invalidated");
    Check(!daguChargingReadBatteryTemp(&temp, DAGU_CHG_TEMP_MAX_AGE_MS),
          "an invalidated slot is ESTALE even inside the window");

    Check(hw_mon_publish_i64(handle, 2500), "250.0 C is published");
    Check(!daguChargingReadBatteryTemp(&temp, DAGU_CHG_TEMP_MAX_AGE_MS),
          "a fresh but implausible 250 C is refused");

    /* 6. The sign survives the trip: a sub-zero pack keeps its sign instead of wrapping. */
    Check(hw_mon_publish_i64(handle, -50), "-5.0 C is published");
    Check(daguChargingReadBatteryTemp(&temp, DAGU_CHG_TEMP_MAX_AGE_MS), "a negative reading is read");
    CheckEq((UINT32)(UINT16)(INT16)temp, (UINT32)(UINT16)(INT16)-50, "-5.0 C keeps its sign");
    DaguChargingConfig cold = Config(true, temp, 0u);
    DaguChargingState coldState;
    daguChargingStateReset(&coldState);
    DaguChargingTarget coldTarget = {};
    daguChargingComputeTarget(&hotPort, &cold, &coldState, &coldTarget);
    Check(coldTarget.suspend, "-5.0 C from the slot suspends cold charging");

    /* 7. A NULL out pointer is refused rather than written through. */
    Check(!daguChargingReadBatteryTemp(NULL, DAGU_CHG_TEMP_MAX_AGE_MS), "a NULL out pointer is refused");

    hw_mon_set_clock_for_test(NULL);
    hw_mon_registry_reset();
}

/* --------------------------------------------------------------------------------------------- */

int main(void)
{
    TestEncoder();
    TestCcClasses();
    TestSdpFloor();
    TestClamp();
    TestJeita();
    TestEnableAndCable();
    TestWhitelist();
    TestPlan();
    TestEndToEnd();
    TestForbiddenWrites();
    TestTemperature();

    std::printf("charging core: %u checks, %u failure(s)\n", (unsigned)gChecks, (unsigned)gFailures);
    return gFailures == 0u ? 0 : 1;
}

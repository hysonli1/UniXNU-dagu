/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host test for the pure battery core headers of package/Power/battery:
 * fuel/DaguFuelGaugeCore.h (BQ27Z561 1S2P combine) and pmic/DaguPmicPowerCore.h (qpnp-smb5 decode).
 *
 * These two headers are the whole decision surface of the battery stack: they turn raw 16-bit gauge
 * words and raw arbiter bytes into the frozen DaguFuelSample / DaguPmicSample that DaguBatteryHub
 * publishes and DaguPowerSource hands to the power manager. Nothing here touches IOKit, MMIO or a
 * device, so a wrong unit, a lost sign or a mis-combined 1S2P field is caught here instead of on the
 * status bar.
 *
 * Ported from package/Sensors/tests/sensors_hw_test.cpp when the fuel gauge, the PMIC reader and the
 * power source moved into package/Power/battery; the hall/clamshell cases stayed behind in Sensors and
 * the fuel/PMIC cases moved with the code. Covered:
 *
 *   1. fuel units: 0.1 K -> 0.1 degC, the chip's inverted current sign (INT16_MIN included), the
 *      saturating capacity sum, the design-capacity fallback and the FCC-weighted RSOC;
 *   2. the 1S2P combine: MAX cell voltage, summed capacity/current, weighted RSOC, the single-gauge
 *      fallback for each half, and the both-dead case that must clear every field;
 *   3. the smb5 status decode: unplugged/charging/full/pause, APSD + QC gating on their done bits, and
 *      the over-voltage / JEITA fault bits that must not erase the stage;
 *   4. the smb5 control mirror: the CC Rp classes and the 50 mA/LSB conversions, including the
 *      0xFF -> 12750 mA boundary that would wrap if the step were wrong;
 *   5. the frozen-ABI guard: the two struct layouts DaguPowerSource was proven against.
 *
 * Build/run: package/Power/battery/tests/run-host-tests.sh.
 */
#include <cstdio>
#include <cstddef>

#include "DaguBatteryTypes.h"
#include "fuel/DaguFuelGaugeCore.h"
#include "pmic/DaguPmicPowerCore.h"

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

static VOID CheckEq(UINT32 actual, UINT32 expected, const CHAR8 *what)
{
    gChecks++;
    if (actual != expected) {
        std::printf("FAIL %s (got %u, want %u)\n", what, (unsigned)actual, (unsigned)expected);
        gFailures++;
    }
}

/* ---------------------------------------------------------------------------------------------
 * 1. Fuel units. */

static VOID TestFuelUnits(VOID)
{
    CheckEq((UINT32)(UINT16)dagu_fg_temp_decic(2981u), 250u, "298.1 K -> 25.0 degC");
    CheckEq((UINT32)(UINT16)dagu_fg_temp_decic(2731u), 0u, "273.1 K -> 0.0 degC");
    CheckEq((UINT32)(UINT16)dagu_fg_temp_decic(0u), (UINT32)(UINT16)(INT16)-2731,
            "0 K keeps a negative temperature");
    CheckEq((UINT32)(UINT16)dagu_fg_temp_decic(3000u), 269u, "0.1 degC stays on the 0.1 K scale");

    CheckEq((UINT32)(UINT16)(INT16)dagu_fg_current_ma(100u), (UINT32)(UINT16)(INT16)-100,
            "chip +100 (discharging) -> -100 mA");
    CheckEq((UINT32)(UINT16)(INT16)dagu_fg_current_ma((UINT16)0xFF9Cu), 100u,
            "chip -100 (charging) -> +100 mA");
    CheckEq((UINT32)(UINT16)(INT16)dagu_fg_current_ma(0x8000u), 32768u,
            "INT16_MIN negated without overflow");

    CheckEq(dagu_fg_max_valid(0xFFFFu, 7u), 7u, "unknown never beats known");
    CheckEq(dagu_fg_max_valid(7u, 0xFFFFu), 7u, "unknown on the other side");
    CheckEq(dagu_fg_max_valid(0xFFFFu, 0xFFFFu), 0xFFFFu, "two unknowns stay unknown");
    CheckEq(dagu_fg_sum16(60000u, 60000u), 0xFFFFu, "capacity sums saturate instead of wrapping");
    CheckEq(dagu_fg_design_or_default(0u), 9000u, "no programmed design -> the 9000 mAh pack");
    CheckEq(dagu_fg_design_or_default(4500u), 4500u, "a programmed design is kept");
    CheckEq(dagu_fg_rsoc_1s2p(80u, 0u, 40u, 0u), 60u, "no FCC -> plain average");
    CheckEq(dagu_fg_rsoc_1s2p(80u, 1500u, 90u, 3000u), 86u, "FCC-weighted RSOC");
    CheckEq(dagu_fg_rsoc_1s2p(250u, 1u, 0u, 0u), 100u, "each half is clamped before the weight");
    CheckEq(dagu_fg_clamp_pct(101u), 100u, "RSOC clamps at 100");
    CheckEq(dagu_fg_clamp16(0x10000u), 0xFFFFu, "clamp16 saturates");
}

/* ---------------------------------------------------------------------------------------------
 * 2. The 1S2P combine. */

static VOID TestFuelCombine(VOID)
{
    /* ok, tempRaw, voltMv, flags, currInst, currAvg, rm, fcc, design, cc, rsoc, tte, ttf */
    DaguRawGauge m{true, 2981u, 3800u, 0x1234u, 100u, 120u, 2000u, 2250u, 4500u, 10u, 80u, 100u, 200u};
    DaguRawGauge s{true, 3031u, 3810u, 0x5678u, 50u, (UINT16)0xFF9Cu, 2100u, 2250u, 4500u, 5u, 90u,
                   0xFFFFu, 150u};
    DaguFuelSample out{};

    dagu_fg_combine(&m, &s, &out);
    Check(out.valid && out.gaugesOnline == 3u, "both gauges -> valid, online mask 3");
    CheckEq(out.voltageMv, 3810u, "one cell: MAX of the two halves");
    CheckEq(out.remMah, 4100u, "remaining capacity sums");
    CheckEq(out.fccMah, 4500u, "full charge capacity sums");
    CheckEq(out.designMah, 9000u, "design capacity sums");
    CheckEq((UINT32)(UINT16)out.currentMa, (UINT32)(UINT16)(INT16)-150, "currents add, negated");
    CheckEq((UINT32)(UINT16)out.avgCurrentMa, (UINT32)(UINT16)(INT16)-20, "average currents add too");
    CheckEq(out.rsocPct, 85u, "RSOC is FCC-weighted across the halves");
    CheckEq((UINT32)(UINT16)out.tempDeciC, 300u, "temperature is the MAX half");
    CheckEq(out.cycleCount, 10u, "cycle count is the MAX half");
    CheckEq(out.tteMin, 100u, "0xFFFF loses the time-to-empty MAX");
    CheckEq(out.ttfMin, 200u, "time-to-full is the MAX");
    CheckEq(out.flagsMaster, 0x1234u, "master flags pass through");
    CheckEq(out.flagsSlave, 0x5678u, "slave flags pass through");

    /* Slave dead: the master describes the pack alone, with bit0 only. */
    s.ok = false;
    out = DaguFuelSample{};
    dagu_fg_combine(&m, &s, &out);
    Check(out.valid && out.gaugesOnline == 1u, "master only -> online mask 1");
    CheckEq(out.voltageMv, 3800u, "master voltage describes the pack");
    CheckEq((UINT32)(UINT16)out.currentMa, (UINT32)(UINT16)(INT16)-100, "master current alone");
    CheckEq(out.rsocPct, 80u, "master RSOC alone");
    CheckEq(out.flagsMaster, 0x1234u, "master flags kept");
    CheckEq(out.flagsSlave, 0u, "absent slave has no flags");

    /* Master dead, slave alive: design capacity falls back to the pack size. */
    m.dcMah = 0u;
    out = DaguFuelSample{};
    dagu_fg_combine(nullptr, &m, &out);
    Check(out.valid && out.gaugesOnline == 2u && out.designMah == 9000u,
          "slave only -> mask 2 and the 9000 mAh fallback");
    CheckEq(out.flagsSlave, 0x1234u, "slave flags land in the slave slot");
    CheckEq(out.flagsMaster, 0u, "absent master has no flags");

    /* Both dead: invalid and fully cleared, including a dirty caller slot. */
    m.ok = false;
    out = DaguFuelSample{};
    out.voltageMv = 1u;
    dagu_fg_combine(&m, &s, &out);
    Check(!out.valid && out.gaugesOnline == 0u && out.voltageMv == 0u && out.rsocPct == 0u,
          "both gauges dead -> invalid and cleared");
    out = DaguFuelSample{};
    dagu_fg_combine(nullptr, nullptr, &out);
    Check(!out.valid, "both pointers NULL -> invalid");
    dagu_fg_combine(&m, &s, nullptr); /* a NULL out must not crash */
    gChecks++;
}

/* ---------------------------------------------------------------------------------------------
 * 3. The smb5 status decode. */

static DaguPmicSample Smb5(UINT8 stage, BOOL plugged, UINT8 s2 = 0u, UINT8 s7 = 0u,
                           UINT8 apsd = 0u, UINT8 result = 0u, UINT8 qc = 0u)
{
    DaguSmb5Raw r{};
    DaguPmicSample p{};
    r.chgrStatus1 = stage;
    r.chgrStatus2 = s2;
    r.chgrStatus7 = s7;
    r.usbinRtSts = plugged ? (UINT8)DAGU_SMB5_USBIN_PLUGIN : (UINT8)0u;
    r.apsdStatus = apsd;
    r.apsdResult = result;
    r.qcStatus = qc;
    dagu_smb5_decode(&r, &p);
    return p;
}

static VOID TestPmic(VOID)
{
    DaguPmicSample p = Smb5(DAGU_SMB5_CHGR_INHIBIT, false);
    Check(p.valid && !p.usbinPresent && !p.isCharging && !p.isFull && !p.hasFault,
          "cable out, INHIBIT -> present/charging/full/fault all clear");

    for (UINT8 stage = DAGU_SMB5_CHGR_TRICKLE; stage <= DAGU_SMB5_CHGR_TAPER; ++stage) {
        p = Smb5(stage, true);
        Check(p.usbinPresent && p.isCharging && !p.isFull && p.chgrStatus == stage,
              "trickle..taper with VBUS is charging");
    }

    p = Smb5(DAGU_SMB5_CHGR_FULLON, false);
    Check(!p.usbinPresent && !p.isCharging && !p.isFull, "a stage alone means nothing with cable out");

    const UINT8 fullStages[2] = {DAGU_SMB5_CHGR_INHIBIT, DAGU_SMB5_CHGR_TERMINATE};
    for (UINTN i = 0u; i < 2u; ++i) {
        p = Smb5(fullStages[i], true);
        Check(p.isFull && !p.isCharging && p.usbinPresent, "INHIBIT/TERMINATE with VBUS is full");
    }

    for (UINT8 stage = DAGU_SMB5_CHGR_PAUSE; stage <= DAGU_SMB5_CHGR_DISABLE; ++stage) {
        p = Smb5(stage, true);
        Check(!p.isCharging && !p.isFull && p.chgrStatus == stage, "pause/disable is neither");
    }

    p = Smb5(DAGU_SMB5_CHGR_FULLON, true, 0u, 0u, 0u, 0x0Au);
    Check(p.apsdResult == 0u && p.apsdStatus == 0u, "APSD result without DONE is stale, so ignored");
    p = Smb5(DAGU_SMB5_CHGR_FULLON, true, 0u, 0u, DAGU_SMB5_APSD_DONE, 0x0Au);
    CheckEq(p.apsdResult, 0x0Au, "APSD result once DONE is set");
    p = Smb5(DAGU_SMB5_CHGR_FULLON, true, 0u, 0u, DAGU_SMB5_APSD_DONE, 0xFFu);
    CheckEq(p.apsdResult, 0x7Fu, "APSD result is masked to 7 bits");
    p = Smb5(DAGU_SMB5_CHGR_FULLON, true, 0u, 0u, DAGU_SMB5_APSD_DONE, 0u, 3u);
    CheckEq(p.qcStatus, 0u, "QC status without the QC pair is ignored");
    p = Smb5(DAGU_SMB5_CHGR_FULLON, true, 0u, 0u, DAGU_SMB5_APSD_DONE | DAGU_SMB5_APSD_QC, 0u, 3u);
    Check(p.qcStatus == 3u && p.apsdStatus == 3u, "QC status once APSD reports QC");

    p = Smb5(DAGU_SMB5_CHGR_FULLON, true, DAGU_SMB5_CHGR_STATUS2_OV);
    Check(p.hasFault && p.chgrFault == DAGU_SMB5_CHGR_STATUS2_OV && p.isCharging,
          "over-voltage is a fault and does not erase the stage");
    p = Smb5(DAGU_SMB5_CHGR_FULLON, true, 0u, 0x01u);
    Check(p.hasFault && p.jeitaTemp == 1u, "a status-7 flag bit is a fault");
    p = Smb5(DAGU_SMB5_CHGR_FULLON, true, 0u, 0x30u);
    Check(!p.hasFault && p.jeitaTemp == 0x30u, "JEITA temperature alone is not a fault");

    dagu_smb5_decode(nullptr, &p); /* NULLs tolerated */
    dagu_smb5_decode(nullptr, nullptr);
    gChecks += 2u;
}

/* ---------------------------------------------------------------------------------------------
 * 4. The read-only control mirror. */

static VOID TestPmicCtrl(VOID)
{
    CheckEq(dagu_smb5_cc_mode(0u), DAGU_SMB5_CC_NONE, "no Rp bit -> no class");
    CheckEq(dagu_smb5_cc_mode(DAGU_SMB5_SNK_RP_STD), DAGU_SMB5_CC_STD, "Rp standard -> 500 mA class");
    CheckEq(dagu_smb5_cc_mode(DAGU_SMB5_SNK_RP_1P5), DAGU_SMB5_CC_1P5, "Rp 1.5 A class");
    CheckEq(dagu_smb5_cc_mode(DAGU_SMB5_SNK_RP_3P0), DAGU_SMB5_CC_3P0, "Rp 3.0 A class");
    CheckEq(dagu_smb5_cc_mode(0x01u), DAGU_SMB5_CC_NONE, "a shorted Rp is not a class");
    CheckEq(dagu_smb5_cc_mode(0xFFu), DAGU_SMB5_CC_3P0, "several Rp bits: the strongest wins");

    DaguSmb5CtrlRaw r{};
    DaguPmicSample p{};
    p.valid = true;
    p.usbinPresent = true;
    dagu_smb5_decode_ctrl(&r, &p);
    Check(p.ccMode == DAGU_SMB5_CC_NONE && p.iclCfgMa == 0u && p.fccCfgMa == 0u,
          "all-zero mirror converts to zero and leaves the status decode alone");
    Check(p.valid && p.usbinPresent, "the mirror decoder never touches the status fields");

    r.currentLimit = 1u;
    r.iclMax = 1u;
    r.iclStatus = 1u;
    r.aiclIcl = 1u;
    r.chgrFccCfg = 1u;
    p = DaguPmicSample{};
    dagu_smb5_decode_ctrl(&r, &p);
    Check(p.iclCfgMa == 50u && p.iclMaxMa == 50u && p.iclNowMa == 50u && p.aiclMa == 50u &&
              p.fccCfgMa == 50u,
          "one LSB is 50 mA on every current register");

    r.currentLimit = 0xFFu;
    r.iclMax = 0xFFu;
    r.iclStatus = 0xFFu;
    r.aiclIcl = 0xFFu;
    r.chgrFccCfg = 0xFFu;
    p = DaguPmicSample{};
    dagu_smb5_decode_ctrl(&r, &p);
    Check(p.iclCfgMa == 12750u && p.iclMaxMa == 12750u && p.iclNowMa == 12750u &&
              p.aiclMa == 12750u && p.fccCfgMa == 12750u,
          "0xFF converts to 12750 mA without wrapping UINT16");

    r.cmdIl = 0x01u;
    r.iclOverride = 0x01u;
    r.loadCfg = 0x10u;
    r.iclOptions = 0x05u;
    r.aiclOptions = 0x8Cu;
    r.chgrJeitaCfg = 0x0Fu;
    r.typecSnk = DAGU_SMB5_SNK_RP_1P5;
    p = DaguPmicSample{};
    dagu_smb5_decode_ctrl(&r, &p);
    Check(p.usbinCmdIl == 0x01u && p.usbinIclOvr == 0x01u && p.usbinLoadCfg == 0x10u,
          "raw USBIN control bytes pass through");
    Check(p.usbinIclOpt == 0x05u && p.usbinAiclOpt == 0x8Cu && p.chgrJeitaCfg == 0x0Fu,
          "raw option/JEITA bytes pass through");
    CheckEq(p.ccMode, DAGU_SMB5_CC_1P5, "a real TYPEC byte decodes to its class");

    dagu_smb5_decode_ctrl(nullptr, &p);
    dagu_smb5_decode_ctrl(&r, nullptr);
    gChecks += 2u;
}

/* ---------------------------------------------------------------------------------------------
 * 5. The frozen ABI (the static_asserts in DaguBatteryTypes.h are the kernel-side half). */

static VOID TestLayout(VOID)
{
    CheckEq((UINT32)sizeof(DaguFuelSample), 36u, "DaguFuelSample stayed 36 bytes");
    CheckEq((UINT32)sizeof(DaguPmicSample), 34u, "DaguPmicSample stayed 34 bytes");
    CheckEq((UINT32)offsetof(DaguFuelSample, voltageMv), 4u, "voltageMv offset frozen");
    CheckEq((UINT32)offsetof(DaguFuelSample, currentMa), 8u, "currentMa offset frozen");
    CheckEq((UINT32)offsetof(DaguFuelSample, tempDeciC), 16u, "tempDeciC offset frozen");
    CheckEq((UINT32)offsetof(DaguPmicSample, ccMode), 12u, "ccMode offset frozen");
    CheckEq((UINT32)offsetof(DaguPmicSample, ownerChgr), 19u, "the ownership quad offset frozen");
    CheckEq((UINT32)offsetof(DaguPmicSample, iclCfgMa), 24u, "iclCfgMa offset frozen");
}

/* --------------------------------------------------------------------------------------------- */

int main(void)
{
    TestFuelUnits();
    TestFuelCombine();
    TestPmic();
    TestPmicCtrl();
    TestLayout();

    std::printf("battery core: %u checks, %u failure(s)\n", (unsigned)gChecks, (unsigned)gFailures);
    return gFailures == 0u ? 0 : 1;
}

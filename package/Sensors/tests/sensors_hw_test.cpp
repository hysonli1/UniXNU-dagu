/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host test for the pure Sensors core headers (no IOKit/MMIO): hall debounce + clamshell,
 * BQ27Z561 1S2P combine, qpnp-smb5 decode. -I package/common -I package/Sensors/{hub,dagu,qcom}. */
#include <cstdio>

#include "DaguFuelGaugeCore.h"
#include "DaguHallCore.h"
#include "DaguPmicPowerCore.h"

static int gFail, gPass;

#define CHECK(x)                                                    \
    do {                                                            \
        if (x) {                                                    \
            ++gPass;                                                \
        } else {                                                    \
            ++gFail;                                                \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); \
        }                                                           \
    } while (0)

/* 1. hall: ACTIVE_LOW bits, seed on first sample, 3-sample debounce, glitch reject. */
static void test_hall(VOID)
{
    CHECK(dagu_hall_raw_mask((BOOL)1, (BOOL)0) == 1u); /* bit0 lid, bit1 tablet */
    CHECK(dagu_hall_mask_lid_closed(3u) && dagu_hall_mask_tablet_mode(3u));

    /* rawLid, rawTablet (0 = asserted by the magnet), expected change, expected settled lid */
    const struct {
        UINT32 lid, tab;
        BOOL changed, closed;
    } steps[] = {
        {0u, 1u, false, true},  /* first sample seeds, never reports */
        {1u, 1u, false, true},  /* 1 of 3 */
        {1u, 1u, false, true},  /* 2 of 3 */
        {1u, 1u, true, false},  /* 3 of 3: transition */
        {0u, 1u, false, false}, /* glitch 1 */
        {0u, 1u, false, false}, /* glitch 2 (< 3, rejected) */
        {1u, 1u, false, false}, /* back to stable cancels the pending move */
        {0u, 1u, false, false}, /* streak restarts, still < 3 */
        {0u, 1u, false, false},
    };
    DaguHallDebouncer d;
    BOOL lid = false, tablet = false;
    CHECK(!dagu_hall_debouncer_step(nullptr, 0u, 0u, &lid, &tablet));
    dagu_hall_debouncer_init(&d);
    for (UINTN i = 0; i < sizeof steps / sizeof steps[0]; ++i) {
        CHECK(dagu_hall_debouncer_step(&d, steps[i].lid, steps[i].tab, &lid, &tablet) ==
              steps[i].changed);
        CHECK(lid == steps[i].closed);
    }
    dagu_hall_debouncer_reset(&d); /* reset re-seeds: the next sample is the baseline */
    CHECK(!dagu_hall_debouncer_step(&d, 0u, 0u, &lid, &tablet));
    CHECK(lid && tablet);
}

/* clamshell: boot-open suppressed, boot-closed reported, one message per settled transition. */
static void test_clamshell(VOID)
{
    static const struct {
        BOOL closed;
        DaguLidMessage expected;
    } bootOpen[] = {
        {false, kDaguLidMsgNone},   /* absorbed as baseline, no spurious wake */
        {false, kDaguLidMsgNone},
        {true, kDaguLidMsgClosed},
        {true, kDaguLidMsgNone},
        {false, kDaguLidMsgOpened}, /* open/close cycles */
        {true, kDaguLidMsgClosed},
        {false, kDaguLidMsgOpened},
    };
    DaguLidClamshellState s;
    dagu_lid_clamshell_reset(&s);
    CHECK(s.told == -1);
    for (UINTN i = 0; i < sizeof bootOpen / sizeof bootOpen[0]; ++i) {
        CHECK(dagu_lid_clamshell_step(&s, bootOpen[i].closed) == bootOpen[i].expected);
    }
    dagu_lid_clamshell_reset(&s); /* boot closed: the first "closed" is real */
    CHECK(dagu_lid_clamshell_step(&s, (BOOL)1) == kDaguLidMsgClosed);
    CHECK(dagu_lid_clamshell_step(&s, (BOOL)0) == kDaguLidMsgOpened);
    CHECK(dagu_lid_clamshell_step(nullptr, (BOOL)1) == kDaguLidMsgNone);
}

/* 2. fuel units: 0.1K -> 0.1degC, negated current (INT16_MIN included), combine helpers. */
static void test_fuel_units(VOID)
{
    CHECK(dagu_fg_temp_decic(2981u) == 250); /* 298.1 K -> 25.0 degC */
    CHECK(dagu_fg_temp_decic(2731u) == 0);
    CHECK(dagu_fg_temp_decic(0u) == -2731);  /* negative temperatures keep working */
    CHECK(dagu_fg_current_ma(100u) == -100); /* chip: + = discharging */
    CHECK(dagu_fg_current_ma((UINT16)0xFF9Cu) == 100);
    CHECK(dagu_fg_current_ma(0x8000u) == 32768); /* INT16_MIN negated, no overflow */
    CHECK(dagu_fg_max_valid(0xFFFFu, 7u) == 7u);
    CHECK(dagu_fg_max_valid(0xFFFFu, 0xFFFFu) == 0xFFFFu);
    CHECK(dagu_fg_sum16(60000u, 60000u) == 0xFFFFu); /* saturates, never wraps */
    CHECK(dagu_fg_design_or_default(0u) == 9000u);
    CHECK(dagu_fg_rsoc_1s2p(80u, 0u, 40u, 0u) == 60u);       /* FCC=0 -> average */
    CHECK(dagu_fg_rsoc_1s2p(80u, 1500u, 90u, 3000u) == 86u); /* FCC-weighted */
    CHECK(dagu_fg_rsoc_1s2p(250u, 1u, 0u, 0u) == 100u);      /* clamped first */
}

/* 1S2P combine: MAX cell voltage, summed capacity/current, weighted RSOC, single-gauge fallback. */
static void test_fuel_combine(VOID)
{
    /* ok, tempRaw, voltMv, flags, currInst, currAvg, rm, fcc, design, cc, rsoc, tte, ttf */
    DaguRawGauge m{true, 2981u, 3800u, 0x1234u, 100u, 120u, 2000u, 2250u, 4500u, 10u, 80u, 100u, 200u};
    DaguRawGauge s{true, 3031u, 3810u, 0x5678u, 50u, (UINT16)0xFF9Cu, 2100u, 2250u, 4500u, 5u, 90u,
                   0xFFFFu, 150u};
    DaguFuelSample out{};

    dagu_fg_combine(&m, &s, &out);
    CHECK(out.valid && out.gaugesOnline == 3u);
    CHECK(out.voltageMv == 3810u); /* MAX of the two halves */
    CHECK(out.remMah == 4100u && out.fccMah == 4500u && out.designMah == 9000u);
    CHECK(out.currentMa == -150 && out.avgCurrentMa == -20); /* summed negated halves */
    CHECK(out.rsocPct == 85u);   /* FCC-weighted */
    CHECK(out.tempDeciC == 300); /* MAX temp */
    CHECK(out.tteMin == 100u && out.ttfMin == 200u); /* 0xFFFF loses */
    CHECK(out.flagsMaster == 0x1234u && out.flagsSlave == 0x5678u);

    s.ok = false; /* single-gauge fallback: slave dead */
    out = DaguFuelSample{};
    dagu_fg_combine(&m, &s, &out);
    CHECK(out.valid && out.gaugesOnline == 1u);
    CHECK(out.voltageMv == 3800u && out.currentMa == -100 && out.rsocPct == 80u);
    CHECK(out.flagsMaster == 0x1234u && out.flagsSlave == 0u);
    m.dcMah = 0u; /* design capacity falls back to the 9000 mAh pack */
    out = DaguFuelSample{};
    dagu_fg_combine(nullptr, &m, &out);
    CHECK(out.valid && out.gaugesOnline == 2u && out.designMah == 9000u);
    CHECK(out.flagsSlave == 0x1234u && out.flagsMaster == 0u);

    m.ok = false; /* both offline: invalid and fully cleared */
    out = DaguFuelSample{};
    out.voltageMv = 1u;
    dagu_fg_combine(&m, &s, &out);
    CHECK(!out.valid && out.gaugesOnline == 0u && out.voltageMv == 0u && out.rsocPct == 0u);
    out = DaguFuelSample{};
    dagu_fg_combine(nullptr, nullptr, &out);
    CHECK(!out.valid);
    dagu_fg_combine(&m, &s, nullptr); /* null out must not crash */
}

/* 3. smb5: unplugged/charging/full/pause, APSD + QC gating, OV/JEITA faults. */
static DaguPmicSample smb5(UINT8 stage, BOOL plugged, UINT8 s2 = 0u, UINT8 s7 = 0u,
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

static void test_pmic(VOID)
{
    DaguPmicSample p = smb5(DAGU_SMB5_CHGR_INHIBIT, false); /* unplugged */
    CHECK(p.valid && !p.usbinPresent && !p.isCharging && !p.isFull && !p.hasFault);
    for (UINT8 stage = DAGU_SMB5_CHGR_TRICKLE; stage <= DAGU_SMB5_CHGR_TAPER; ++stage) {
        p = smb5(stage, true); /* charging states 1..4 need VBUS */
        CHECK(p.usbinPresent && p.isCharging && !p.isFull && p.chgrStatus == stage);
    }
    p = smb5(DAGU_SMB5_CHGR_FULLON, false); /* stage alone is meaningless with the cable out */
    CHECK(!p.usbinPresent && !p.isCharging && !p.isFull);
    const UINT8 fullStages[2] = {DAGU_SMB5_CHGR_INHIBIT, DAGU_SMB5_CHGR_TERMINATE};
    for (UINTN i = 0; i < 2u; ++i) {
        p = smb5(fullStages[i], true); /* full: 0 or 5 plugged */
        CHECK(p.isFull && !p.isCharging && p.usbinPresent);
    }
    for (UINT8 stage = DAGU_SMB5_CHGR_PAUSE; stage <= DAGU_SMB5_CHGR_DISABLE; ++stage) {
        p = smb5(stage, true); /* pause/disable: neither charging nor full */
        CHECK(!p.isCharging && !p.isFull && p.chgrStatus == stage);
    }
    p = smb5(DAGU_SMB5_CHGR_FULLON, true, 0u, 0u, 0u, 0x0Au); /* APSD result gated on DONE */
    CHECK(p.apsdResult == 0u && p.apsdStatus == 0u);
    p = smb5(DAGU_SMB5_CHGR_FULLON, true, 0u, 0u, DAGU_SMB5_APSD_DONE, 0x0Au);
    CHECK(p.apsdResult == 0x0Au);
    p = smb5(DAGU_SMB5_CHGR_FULLON, true, 0u, 0u, DAGU_SMB5_APSD_DONE, 0xFFu);
    CHECK(p.apsdResult == 0x7Fu); /* masked to 7 bits */
    p = smb5(DAGU_SMB5_CHGR_FULLON, true, 0u, 0u, DAGU_SMB5_APSD_DONE, 0u, 3u); /* QC gated */
    CHECK(p.qcStatus == 0u);
    p = smb5(DAGU_SMB5_CHGR_FULLON, true, 0u, 0u, DAGU_SMB5_APSD_DONE | DAGU_SMB5_APSD_QC, 0u, 3u);
    CHECK(p.qcStatus == 3u && p.apsdStatus == 3u);
    /* faults: status-2 over-voltage, or any status-7 flag bit; the stage survives */
    p = smb5(DAGU_SMB5_CHGR_FULLON, true, DAGU_SMB5_CHGR_STATUS2_OV);
    CHECK(p.hasFault && p.chgrFault == DAGU_SMB5_CHGR_STATUS2_OV && p.isCharging);
    p = smb5(DAGU_SMB5_CHGR_FULLON, true, 0u, 0x01u);
    CHECK(p.hasFault && p.jeitaTemp == 1u);
    p = smb5(DAGU_SMB5_CHGR_FULLON, true, 0u, 0x30u); /* JEITA temp only, no fault bit */
    CHECK(!p.hasFault && p.jeitaTemp == 0x30u);
    dagu_smb5_decode(nullptr, &p); /* nulls tolerated */
    dagu_smb5_decode(nullptr, nullptr);
}

/* 4. smb5 control mirror: CC Rp classes, the 50 mA/LSB conversion, raw bytes, boundaries. */
static void test_pmic_ctrl(VOID)
{
    /* CC Rp: one-hot bits 3/2/1; bit 0 (non-compliant short) is not a class this board charges on. */
    CHECK(dagu_smb5_cc_mode(0u) == DAGU_SMB5_CC_NONE);
    CHECK(dagu_smb5_cc_mode(DAGU_SMB5_SNK_RP_STD) == DAGU_SMB5_CC_STD);
    CHECK(dagu_smb5_cc_mode(DAGU_SMB5_SNK_RP_1P5) == DAGU_SMB5_CC_1P5);
    CHECK(dagu_smb5_cc_mode(DAGU_SMB5_SNK_RP_3P0) == DAGU_SMB5_CC_3P0);
    CHECK(dagu_smb5_cc_mode(0x01u) == DAGU_SMB5_CC_NONE);
    CHECK(dagu_smb5_cc_mode(0xFFu) == DAGU_SMB5_CC_3P0); /* several Rp bits: strongest wins */

    DaguSmb5CtrlRaw r{};
    DaguPmicSample p{};

    /* Zero: every byte converts to 0 mA and CC none, and the status decode is left alone. */
    p.valid = true;
    p.usbinPresent = true;
    dagu_smb5_decode_ctrl(&r, &p);
    CHECK(p.ccMode == DAGU_SMB5_CC_NONE && p.iclCfgMa == 0u && p.fccCfgMa == 0u);
    CHECK(p.valid && p.usbinPresent);

    /* One LSB = 50 mA on ICL and FCC alike (qpnp-smb5-dagu.c .step_u = 50000, not 25000). */
    r.currentLimit = 1u;
    r.iclMax = 1u;
    r.iclStatus = 1u;
    r.aiclIcl = 1u;
    r.chgrFccCfg = 1u;
    p = DaguPmicSample{};
    dagu_smb5_decode_ctrl(&r, &p);
    CHECK(p.iclCfgMa == 50u && p.iclMaxMa == 50u && p.iclNowMa == 50u && p.aiclMa == 50u &&
          p.fccCfgMa == 50u);

    /* Top boundary: 0xFF = 255 LSB = 12750 mA, still inside UINT16 (no wrap). */
    r.currentLimit = 0xFFu;
    r.iclMax = 0xFFu;
    r.iclStatus = 0xFFu;
    r.aiclIcl = 0xFFu;
    r.chgrFccCfg = 0xFFu;
    p = DaguPmicSample{};
    dagu_smb5_decode_ctrl(&r, &p);
    CHECK(p.iclCfgMa == 12750u && p.iclMaxMa == 12750u && p.iclNowMa == 12750u &&
          p.aiclMa == 12750u && p.fccCfgMa == 12750u);

    /* Raw control bytes pass through untouched, and a real CC byte decodes to its class. */
    r.cmdIl = 0x01u;
    r.iclOverride = 0x01u;
    r.loadCfg = 0x10u;
    r.iclOptions = 0x05u;
    r.aiclOptions = 0x8Cu;
    r.chgrJeitaCfg = 0x0Fu;
    r.typecSnk = DAGU_SMB5_SNK_RP_1P5;
    p = DaguPmicSample{};
    dagu_smb5_decode_ctrl(&r, &p);
    CHECK(p.usbinCmdIl == 0x01u && p.usbinIclOvr == 0x01u && p.usbinLoadCfg == 0x10u);
    CHECK(p.usbinIclOpt == 0x05u && p.usbinAiclOpt == 0x8Cu && p.chgrJeitaCfg == 0x0Fu);
    CHECK(p.ccMode == DAGU_SMB5_CC_1P5);

    dagu_smb5_decode_ctrl(nullptr, &p); /* nulls tolerated */
    dagu_smb5_decode_ctrl(&r, nullptr);
}

int main(VOID)
{
    test_hall();
    test_clamshell();
    test_fuel_units();
    test_fuel_combine();
    test_pmic();
    test_pmic_ctrl();
    std::printf("sensors_hw_test: %d passed, %d failed\n", gPass, gFail);
    return gFail == 0 ? 0 : 1;
}

// SPDX-License-Identifier: BSD-2-Clause-Patent
// qpnp-smb5 charger reader for dagu (Xiaomi Pad 5 Pro 12.4, SM8250-AC "kona").
//
// The kernel reads the charger, it never drives it. PM8150B is SID 2 of the SPMI PMIC arbiter and
// smb5 is four peripherals inside it (CHGR 0x1000, DCDC 0x1100, USBIN 0x1300, TYPEC 0x1500), each
// reachable through the arbiter's per-APID observer channels: a command written to a channel starts a
// bus read and the answer lands in RDATA0. Nothing here writes a PMIC configuration register, so the
// charger's own state machine, the fuel gauge's gauging and the boot loader's power-path setup keep
// running -- this is the same read-only path DaguButtonsRuntime.cpp uses for the PON keys. Charging
// Step 1 adds the control mirror (ICL/FCC/CC/override bytes) to that same pass: observing the
// programming must not change it.
//
// The arbiter is package/_Qcom/spmi/DaguSpmiV5.h/.cpp: ONE shared bus (one mapping, one transaction
// lock, one PPID->APID search) that this reader, Buttons, Power/charging and Power/rtc all run
// through. It used to map its own copy of core/cnfg/obsrvr and walk the PPID->APID table itself, which
// is how it ended up disagreeing with Buttons about the "cnfg" size and racing Buttons' key poll on the
// same observer channel (the board's `perr=4`). Nothing here maps a window or encodes a command now.
//
// Sequence, once, on the first init or poll:
//   shared   daguSpmiV5SharedBus(): maps the four windows once, checks v5, reads the APID count,
//            installs the transaction lock;
//   resolve  PPID 0x210/0x211/0x213/0x215 to APIDs through daguSpmiV5SharedFindApid(), which prefers
//            the APID this EE owns when a PPID maps more than one and reports the owning EE that each
//            peripheral's cnfg entry names (0 = this AP may write, 0xff = cannot say);
//   read     the eight status bytes and the twelve control-mirror bytes (DaguPmicPowerCore.h), then
//            decode both.
//
// The state is POD only and lives for the boot: the archive must carry no static C++ constructor, so
// nothing here is a class with a nontrivial initializer. `dagu-battery.py` proves that on the object
// (no __mod_init_func entry, no __GLOBAL__sub_I_*).
#include "types.h"
#include "DebugUtil/DebugUtil.h"
#include "DaguPmicPower.h"
#include "DaguPmicPowerCore.h"
// package/_Qcom/spmi: the one shared SPMI v5 arbiter bus (mapping, transaction lock, PPID->APID search).
#include "_Qcom/spmi/DaguSpmiV5.h"

namespace {

/* One observer byte out of a peripheral, through the shared arbiter bus.
 *
 * The bus owns the observer window, the command encoding, the STATUS poll and the transaction lock;
 * this module owns only which APID and which register. Returns 0 on success, -5 for a transaction the
 * bus refused or the arbiter reported an error on, -110 for a timeout -- the two codes the reference
 * board's read8 and Linux's spmi-pmic-arb already speak. */
INT32 read8(UINT32 apid, UINT8 address, UINT8 *value)
{
    DaguSpmiV5Bus *bus = daguSpmiV5SharedBus();

    if ((bus == NULL) || (value == NULL)) {
        return -5;
    }
    if (!daguSpmiV5ReadByte(bus, apid, (UINT32)address, value)) {
        return (bus->lastError == DAGU_SPMI_V5_ERR_TIMEOUT) ? -110 : -5;
    }
    return 0;
}

/* Resolve one smb5 peripheral through the shared bus, recording both its APID and the EE the ownership
 * table names for it. A miss leaves the APID at -1 and the owner "unknown", which is "cannot say" --
 * never "owned by us", because charging Step 1 is a question about ownership. */
VOID resolvePeripheral(UINT32 ppid, INT32 *apid, UINT8 *owner)
{
    UINT32 value = 0U;
    UINT32 ownerEe = DAGU_SPMI_V5_OWNER_UNKNOWN;

    if (daguSpmiV5SharedFindApid(ppid, &value, &ownerEe)) {
        *apid = (INT32)value;
        *owner = (UINT8)ownerEe;
        return;
    }
    *apid = -1;
    *owner = (UINT8)DAGU_SPMI_V5_OWNER_UNKNOWN;
}

/* 0 = not initialised, 1 = shared bus up and APIDs resolved, <0 = this arbiter cannot serve us. The
 * shared bus's mappings live for the boot (package/_Qcom/spmi/DaguSpmiV5.cpp never releases them). */
volatile INT32 gStage = 0;
INT32 gChgrApid = -1;
INT32 gDcdcApid = -1;
INT32 gUsbinApid = -1;
INT32 gTypecApid = -1;
/* Owning EE of each peripheral's APID, from the cnfg ownership table (0 = this AP EE0 owns it,
 * 0xff = the APID or the cnfg window did not answer). */
UINT8 gOwnerChgr = 0xFFu;
UINT8 gOwnerDcdc = 0xFFu;
UINT8 gOwnerUsbin = 0xFFu;
UINT8 gOwnerTypec = 0xFFu;
UINT32 gVersion;
UINT32 gApids;
UINT32 gErrors;

/* Only this module's bits, read back first: the hub, the fuel-gauge reader and the rest of
 * package/Power own the other TAG_CORE sub-bits and must keep whatever mask they set. */
VOID openLogMasks(VOID)
{
    constexpr UINT64 kOwn = DEBUGUTIL_SUB_BIT(CORE_POWER);
    constexpr UINT32 kLevels = MASK_I | MASK_W | MASK_E;
    for (UINT32 lvl = LVL_V; lvl < LVL_COUNT; lvl++) {
        if ((kLevels & (1u << lvl)) == 0u) {
            continue;
        }
        const LevelIdx level = static_cast<LevelIdx>(lvl);
        DebugUtil::SetMask(TAG_CORE, level, DebugUtil::GetMask(TAG_CORE, level) | kOwn);
    }
    DebugUtil::ApplyBootArgs(TAG_CORE, MASK_ALL);
}

VOID failStage(INT32 stage, const CHAR8 *why)
{
    __atomic_store_n(&gStage, stage, __ATOMIC_RELEASE);
    LOG_ERROR(TAG_CORE, CORE_POWER, "%s (arbiter=0x%08x apids=%u)\n", why, gVersion, gApids);
}

} // namespace

extern "C" BOOL dagu_pmic_power_init(VOID)
{
    const INT32 stage = __atomic_load_n(&gStage, __ATOMIC_ACQUIRE);
    if (stage == 1) {
        return TRUE;
    }
    if (stage < 0) {
        return FALSE;
    }

    openLogMasks();

    /* The four windows, the v5 check, the APID count and the transaction lock are the shared bus's
     * (package/_Qcom/spmi/DaguSpmiV5.cpp): mapped once for the boot, so there is nothing here to map or
     * release. NULL means absent / not v5 / an APID count that cannot be walked. */
    DaguSpmiV5Bus *bus = daguSpmiV5SharedBus();
    if (bus == NULL) {
        failStage(-1, "PMIC arbiter unavailable (absent, not v5, or bad APID count)");
        return FALSE;
    }
    /* Optional: only sharpens the APID choice, and a board whose cnfg window is absent still reads the
     * charger through the first match. */
    if (bus->cnfg == (ADDRESS)0) {
        LOG_WARN(TAG_CORE, CORE_POWER, "no ownership table; first APID match wins\n");
    }
    gVersion = daguSpmiV5SharedVersion();
    gApids = daguSpmiV5SharedApidCount();

    /* Read-only ownership probe folded into the search: the same question Step 1 asks -- whether write
     * ownership of CHGR/DCDC/USBIN/TYPEC already sits on the AP's EE0 or still belongs to another EE.
     * Nothing is written to that table; only the low three bits are read. */
    resolvePeripheral(DAGU_SMB5_CHGR_PPID, &gChgrApid, &gOwnerChgr);
    resolvePeripheral(DAGU_SMB5_DCDC_PPID, &gDcdcApid, &gOwnerDcdc);
    resolvePeripheral(DAGU_SMB5_USBIN_PPID, &gUsbinApid, &gOwnerUsbin);
    if (gChgrApid < 0 || gDcdcApid < 0 || gUsbinApid < 0) {
        failStage(-3, "smb5 PPID did not resolve to an APID");
        return FALSE;
    }
    /* TYPEC is the fourth peripheral and only the charging Step 1 needs it (the CC Rp class). It is
     * not fatal: a socket that cannot resolve it still has a working charger, so the sample keeps
     * cc = 0 and the boot log says the class is unknown instead of failing the whole PMIC. */
    resolvePeripheral(DAGU_SMB5_TYPEC_PPID, &gTypecApid, &gOwnerTypec);
    if (gTypecApid < 0) {
        LOG_WARN(TAG_CORE, CORE_POWER, "TYPEC PPID 0x215 unresolved; CC class stays unknown\n");
    }

    __atomic_store_n(&gStage, 1, __ATOMIC_RELEASE);

    /* One pass now, so the boot log says what the charger looked like before the hub's first cycle and
     * a mis-resolved APID shows up as a bus error here instead of as a quiet "unplugged". */
    DaguPmicSample first = {};
    const BOOL answered = dagu_pmic_power_poll(&first);
    LOG_INFO(TAG_CORE, CORE_POWER,
             "SMB5 charger ready: arbiter=0x%08x chgr=%d dcdc=%d usbin=%d typec=%d"
             " own=%u/%u/%u/%u usb=%u stage=%u cc=%u ok=%u\n",
             gVersion, gChgrApid, gDcdcApid, gUsbinApid, gTypecApid, (UINT32)gOwnerChgr,
             (UINT32)gOwnerDcdc, (UINT32)gOwnerUsbin, (UINT32)gOwnerTypec,
             first.usbinPresent ? 1u : 0u, (UINT32)first.chgrStatus, (UINT32)first.ccMode,
             answered ? 1u : 0u);
    return TRUE;
}

extern "C" BOOL dagu_pmic_power_poll(DaguPmicSample *out)
{
    if (out == NULL) {
        return FALSE;
    }

    /* Zero the sample up front: a failed pass must be visibly invalid, never a half-updated charger
     * state that the hub would publish as real. */
    const DaguPmicSample none = {};
    *out = none;

    if (__atomic_load_n(&gStage, __ATOMIC_ACQUIRE) != 1) {
        if (!dagu_pmic_power_init()) {
            return FALSE;
        }
    }

    /* The four APIDs the init resolved. -1 when TYPEC did not resolve; the plan below skips a
     * peripheral it cannot address rather than failing the whole pass, so a missing CC class costs one
     * field, not the charger state. */
    const INT32 chgr = gChgrApid;
    const INT32 dcdc = gDcdcApid;
    const INT32 usbin = gUsbinApid;
    const INT32 typec = gTypecApid;

    DaguSmb5Raw raw = {};
    DaguSmb5CtrlRaw ctrl = {};

    /* One pass, one error path: each entry names its peripheral's APID, the register inside it, and
     * the field the answer lands in. The status bytes stay first so their decode order is exactly what
     * it was before the control mirror existed; the mirror follows in DaguSmb5CtrlRaw field order. */
    const struct {
        INT32 apid;
        UINT8 address;
        UINT8 *destination;
    } plan[] = {
        {chgr, DAGU_SMB5_CHGR_STATUS1, &raw.chgrStatus1},
        {chgr, DAGU_SMB5_CHGR_STATUS2, &raw.chgrStatus2},
        {chgr, DAGU_SMB5_CHGR_STATUS7, &raw.chgrStatus7},
        {dcdc, DAGU_SMB5_DCDC_POWER_PATH, &raw.powerPath},
        {usbin, DAGU_SMB5_USBIN_INT_RT_STS, &raw.usbinRtSts},
        {usbin, DAGU_SMB5_USBIN_APSD_STATUS, &raw.apsdStatus},
        {usbin, DAGU_SMB5_USBIN_APSD_RESULT, &raw.apsdResult},
        {usbin, DAGU_SMB5_USBIN_QC_STATUS, &raw.qcStatus},
        {chgr, DAGU_SMB5_CHGR_FAST_CHARGE_CFG, &ctrl.chgrFccCfg},
        {chgr, DAGU_SMB5_CHGR_JEITA_EN_CFG, &ctrl.chgrJeitaCfg},
        {dcdc, DAGU_SMB5_DCDC_ICL_MAX_STATUS, &ctrl.iclMax},
        {dcdc, DAGU_SMB5_DCDC_ICL_STATUS, &ctrl.iclStatus},
        {dcdc, DAGU_SMB5_DCDC_AICL_ICL_STATUS, &ctrl.aiclIcl},
        {usbin, DAGU_SMB5_USBIN_CMD_IL, &ctrl.cmdIl},
        {usbin, DAGU_SMB5_USBIN_CMD_ICL_OVERRIDE, &ctrl.iclOverride},
        {usbin, DAGU_SMB5_USBIN_LOAD_CFG, &ctrl.loadCfg},
        {usbin, DAGU_SMB5_USBIN_ICL_OPTIONS, &ctrl.iclOptions},
        {usbin, DAGU_SMB5_USBIN_CURRENT_LIMIT, &ctrl.currentLimit},
        {usbin, DAGU_SMB5_USBIN_AICL_OPTIONS, &ctrl.aiclOptions},
        {typec, DAGU_SMB5_TYPEC_SNK_STATUS, &ctrl.typecSnk},
    };

    INT32 rc = 0;
    for (UINTN i = 0; (rc == 0) && (i < (sizeof(plan) / sizeof(plan[0]))); i++) {
        if (plan[i].apid < 0) {
            continue; /* peripheral not resolved: its fields stay zero */
        }
        rc = read8((UINT32)plan[i].apid, plan[i].address, plan[i].destination);
    }
    if (rc != 0) {
        const UINT32 errors = __atomic_fetch_add(&gErrors, 1u, __ATOMIC_RELAXED) + 1u;
        /* High frequency by nature (every failed cycle), so VERBOSE: the hub owns the aggregate error
         * count and logs it once per status line instead. */
        LOG_VERBOSE(TAG_CORE, CORE_POWER, "read failed rc=%d after %u errors\n", rc, errors);
        return FALSE;
    }

    dagu_smb5_decode(&raw, out);
    dagu_smb5_decode_ctrl(&ctrl, out);
    /* Ownership is module state, not a register: copy it in so the hub's status line can print it
     * without reaching back into the qcom layer. */
    out->ownerChgr = gOwnerChgr;
    out->ownerDcdc = gOwnerDcdc;
    out->ownerUsbin = gOwnerUsbin;
    out->ownerTypec = gOwnerTypec;
    return out->valid;
}

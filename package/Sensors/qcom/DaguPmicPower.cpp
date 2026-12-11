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
// Sequence, once, on the first init or poll:
//   map      the arbiter's "core", "cnfg" and "obsrvr" windows (kona.dtsi:2901-2907), uncached;
//   check    arbiter version in [0x50000000, 0x70000000): v5 is what this board is, and the observer
//            layout (0x80-byte channels, 27-bit command) only holds for it;
//   resolve  PPID 0x210/0x211/0x213/0x215 to APIDs through the core's PPID->APID table, preferring
//            the APID this EE owns when a PPID maps more than one, and record the owning EE that
//            each peripheral's cnfg entry names (0 = this AP may write, 0xff = cannot say);
//   read     the eight status bytes and the twelve control-mirror bytes (DaguPmicPowerCore.h), then
//            decode both.
//
// The state is POD only and lives for the boot: the archive must carry no static C++ constructor, so
// nothing here is a class with a nontrivial initializer. `dagu-sensors.py` proves that on the object
// (no __mod_init_func entry, no __GLOBAL__sub_I_*).
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>

#include "types.h"
#include "DebugUtil/DebugUtil.h"
#include "DaguPmicPower.h"
#include "DaguPmicPowerCore.h"

namespace {

/* One physical window, uncached: a register read must reach the arbiter, and the answer must not be a
 * cache line left over from a previous transaction. POD, zero-initialised by the loader. */
struct Window {
    IOMemoryMap *mapping;
    volatile UINT8 *va;
};

inline UINT32 rd(const volatile UINT8 *base, UINT32 offset)
{
    return *(const volatile UINT32 *)(base + offset);
}

inline VOID wr(volatile UINT8 *base, UINT32 offset, UINT32 value)
{
    *(volatile UINT32 *)(base + offset) = value;
}

/* `required` windows are the ones without which there is nothing to read; the optional ones (cnfg) are
 * allowed to fail quietly so the caller can say what that costs in one WARN instead of an ERROR pair. */
BOOL mapWindow(Window *window, UINT64 physical, UINT64 bytes, BOOL required)
{
    IOMemoryDescriptor *memory = IOMemoryDescriptor::withPhysicalAddress(
        (IOPhysicalAddress)physical, (IOByteCount)bytes, kIODirectionNone);
    if (memory == NULL) {
        if (required) {
            LOG_ERROR(TAG_SENSOR, SENSOR_PMIC, "window phys=0x%llx bytes=0x%llx: descriptor failed\n",
                      physical, bytes);
        }
        return FALSE;
    }
    window->mapping = memory->map(kIOMapAnywhere | kIOMapInhibitCache);
    memory->release();
    window->va = window->mapping != NULL ? (volatile UINT8 *)window->mapping->getVirtualAddress() : NULL;
    if (window->va == NULL) {
        if (required) {
            LOG_ERROR(TAG_SENSOR, SENSOR_PMIC, "window phys=0x%llx bytes=0x%llx: map failed\n", physical,
                      bytes);
        }
        return FALSE;
    }
    return TRUE;
}

/* One observer-channel byte read: PMIC_ARB_OP_EXT_READL with byte count 0, then poll STATUS until
 * DONE. Returns 0 on success, -5 for a failed transaction and -110 for a timeout (the reference
 * board's read8 and Linux's spmi-pmic-arb use the same two codes). */
INT32 read8(volatile UINT8 *channel, UINT8 address, UINT8 *value)
{
    if (channel == NULL) {
        return -5;
    }
    wr(channel, DAGU_SMB5_SPMI_CMD,
       DAGU_SMB5_SPMI_CMD_EXT_READL | ((UINT32)address << DAGU_SMB5_SPMI_CMD_ADDR_SHIFT));
    /* The arbiter must see the command before the first status poll. */
    OSSynchronizeIO();

    for (UINT32 poll = 0; poll < DAGU_SMB5_SPMI_MAX_POLLS; poll++) {
        const UINT32 status = rd(channel, DAGU_SMB5_SPMI_STATUS);
        if ((status & DAGU_SMB5_SPMI_STS_DONE) != 0u) {
            if ((status & DAGU_SMB5_SPMI_STS_ERR) != 0u) {
                return -5;
            }
            *value = (UINT8)rd(channel, DAGU_SMB5_SPMI_RDATA0);
            return 0;
        }
        IODelay(1);
    }
    return -110;
}

/* PPID -> APID over the core's PPID->APID table (pmic_arb_find_apid: entry = PPID << 8 for a valid
 * channel). The first match is kept, and a later entry owned by this EE wins: the ownership table is
 * how the arbiter decides whether it will serve reads for that channel at all. cnfg is optional --
 * without it the first match is used, which is what the reference board does. */
INT32 findApid(const Window *core, const Window *cnfg, UINT32 count, UINT32 ppid)
{
    INT32 found = -1;
    for (UINT32 apid = 0; apid < count; apid++) {
        const UINT32 entry = rd(core->va, DAGU_SMB5_APID_MAP + 4u * apid);
        if (entry == 0u) {
            continue; /* channel not mapped to any peripheral */
        }
        if (((entry >> DAGU_SMB5_PPID_SHIFT) & DAGU_SMB5_PPID_MASK) != ppid) {
            continue;
        }
        if (found < 0) {
            found = (INT32)apid;
        }
        if (cnfg == NULL) {
            continue;
        }
        if ((rd(cnfg->va, DAGU_SMB5_OWNERSHIP_MAP + 4u * apid) & DAGU_SMB5_OWNERSHIP_EE_MASK) ==
            DAGU_SMB5_EE) {
            return (INT32)apid; /* this EE owns it: the arbiter will serve reads for it */
        }
    }
    return found;
}

/* Owning EE of one APID, from the cnfg table's SPMI_OWNERSHIP_TABLE_REG (low 3 bits). 0 is the AP's
 * own EE0 -- the value Step 1 cares about, because a write would only be legal from there -- and
 * 0xff means "cannot say": either the APID never resolved or the cnfg window itself is absent. */
UINT8 ownerEe(const Window *cnfg, INT32 apid)
{
    if ((cnfg == NULL) || (apid < 0)) {
        return 0xFFu;
    }
    return (UINT8)(rd(cnfg->va, DAGU_SMB5_OWNERSHIP_MAP + 4u * (UINT32)apid) &
                   DAGU_SMB5_OWNERSHIP_EE_MASK);
}

/* One observer channel: obsrvr + 0x10000 * ee + 0x80 * apid. */
volatile UINT8 *observerChannel(const Window *observers, UINT32 apid)
{
    return observers->va + DAGU_SMB5_OBS_EE_BASE * DAGU_SMB5_EE + DAGU_SMB5_OBS_STRIDE * apid;
}

/* 0 = not initialised, 1 = mapped and APIDs resolved, <0 = this arbiter cannot serve us. The mapping
 * itself is never released: the windows live for the boot. */
volatile INT32 gStage = 0;
Window gCore;
Window gCnfg;
Window gObs;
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

/* Only this sub-module's bits, read back first: the hub and the hall/fuel readers own the other
 * TAG_SENSOR sub-bits and must keep whatever mask they set. */
VOID openLogMasks(VOID)
{
    constexpr UINT64 kOwn = DEBUGUTIL_SUB_BIT(SENSOR_PMIC);
    constexpr UINT32 kLevels = MASK_I | MASK_W | MASK_E;
    for (UINT32 lvl = LVL_V; lvl < LVL_COUNT; lvl++) {
        if ((kLevels & (1u << lvl)) == 0u) {
            continue;
        }
        const LevelIdx level = static_cast<LevelIdx>(lvl);
        DebugUtil::SetMask(TAG_SENSOR, level, DebugUtil::GetMask(TAG_SENSOR, level) | kOwn);
    }
    DebugUtil::ApplyBootArgs(TAG_SENSOR, MASK_ALL);
}

VOID failStage(INT32 stage, const CHAR8 *why)
{
    __atomic_store_n(&gStage, stage, __ATOMIC_RELEASE);
    LOG_ERROR(TAG_SENSOR, SENSOR_PMIC, "%s (arbiter=0x%08x apids=%u)\n", why, gVersion, gApids);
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

    if (!mapWindow(&gCore, DAGU_SMB5_SPMI_CORE, DAGU_SMB5_SPMI_CORE_BYTES, TRUE) ||
        !mapWindow(&gObs, DAGU_SMB5_SPMI_OBSRVR, DAGU_SMB5_SPMI_OBSRVR_BYTES, TRUE)) {
        failStage(-1, "PMIC arbiter windows unavailable");
        return FALSE;
    }
    /* Optional: only sharpens the APID choice, and a board whose cnfg window is absent still reads the
     * charger through the first match. */
    if (!mapWindow(&gCnfg, DAGU_SMB5_SPMI_CNFG, DAGU_SMB5_SPMI_CNFG_BYTES, FALSE)) {
        LOG_WARN(TAG_SENSOR, SENSOR_PMIC, "no ownership table; first APID match wins\n");
    }

    gVersion = rd(gCore.va, DAGU_SMB5_SPMI_VERSION);
    gApids = rd(gCore.va, DAGU_SMB5_SPMI_APID_COUNT) & DAGU_SMB5_APID_COUNT_MASK;
    if (gVersion < DAGU_SMB5_SPMI_VERSION_V5_MIN || gVersion >= DAGU_SMB5_SPMI_VERSION_V6_MIN) {
        failStage(-2, "arbiter is not v5; observer layout unknown");
        return FALSE;
    }
    if (gApids == 0u || gApids > DAGU_SMB5_MAX_APIDS) {
        failStage(-2, "arbiter reports an unusable APID count");
        return FALSE;
    }

    const Window *cnfg = gCnfg.va != NULL ? &gCnfg : NULL;
    gChgrApid = findApid(&gCore, cnfg, gApids, DAGU_SMB5_CHGR_PPID);
    gDcdcApid = findApid(&gCore, cnfg, gApids, DAGU_SMB5_DCDC_PPID);
    gUsbinApid = findApid(&gCore, cnfg, gApids, DAGU_SMB5_USBIN_PPID);
    if (gChgrApid < 0 || gDcdcApid < 0 || gUsbinApid < 0) {
        failStage(-3, "smb5 PPID did not resolve to an APID");
        return FALSE;
    }
    /* TYPEC is the fourth peripheral and only the charging Step 1 needs it (the CC Rp class). It is
     * not fatal: a socket that cannot resolve it still has a working charger, so the sample keeps
     * cc = 0 and the boot log says the class is unknown instead of failing the whole PMIC. */
    gTypecApid = findApid(&gCore, cnfg, gApids, DAGU_SMB5_TYPEC_PPID);
    if (gTypecApid < 0) {
        LOG_WARN(TAG_SENSOR, SENSOR_PMIC, "TYPEC PPID 0x215 unresolved; CC class stays unknown\n");
    }
    /* Read-only ownership probe: this is the whole Step-1 question -- whether write ownership of
     * CHGR/DCDC/USBIN/TYPEC already sits on the AP's EE0 or still belongs to another EE. Nothing is
     * written to that table; only the low three bits are read. */
    gOwnerChgr = ownerEe(cnfg, gChgrApid);
    gOwnerDcdc = ownerEe(cnfg, gDcdcApid);
    gOwnerUsbin = ownerEe(cnfg, gUsbinApid);
    gOwnerTypec = ownerEe(cnfg, gTypecApid);

    __atomic_store_n(&gStage, 1, __ATOMIC_RELEASE);

    /* One pass now, so the boot log says what the charger looked like before the hub's first cycle and
     * a mis-resolved APID shows up as a bus error here instead of as a quiet "unplugged". */
    DaguPmicSample first = {};
    const BOOL answered = dagu_pmic_power_poll(&first);
    LOG_INFO(TAG_SENSOR, SENSOR_PMIC,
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

    volatile UINT8 *chgr = observerChannel(&gObs, (UINT32)gChgrApid);
    volatile UINT8 *dcdc = observerChannel(&gObs, (UINT32)gDcdcApid);
    volatile UINT8 *usbin = observerChannel(&gObs, (UINT32)gUsbinApid);
    /* NULL when TYPEC did not resolve; the plan below skips a channel it cannot address rather than
     * failing the whole pass, so a missing CC class costs one field, not the charger state. */
    volatile UINT8 *typec = (gTypecApid >= 0) ? observerChannel(&gObs, (UINT32)gTypecApid) : NULL;

    DaguSmb5Raw raw = {};
    DaguSmb5CtrlRaw ctrl = {};

    /* One pass, one error path: each entry names its channel, the peripheral register, and the field
     * the answer lands in. The status bytes stay first so their decode order is exactly what it was
     * before the control mirror existed; the mirror follows in DaguSmb5CtrlRaw field order. */
    const struct {
        volatile UINT8 *channel;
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
        if (plan[i].channel == NULL) {
            continue; /* peripheral not resolved: its fields stay zero */
        }
        rc = read8(plan[i].channel, plan[i].address, plan[i].destination);
    }
    if (rc != 0) {
        const UINT32 errors = __atomic_fetch_add(&gErrors, 1u, __ATOMIC_RELAXED) + 1u;
        /* High frequency by nature (every failed cycle), so VERBOSE: the hub owns the aggregate error
         * count and logs it once per status line instead. */
        LOG_VERBOSE(TAG_SENSOR, SENSOR_PMIC, "read failed rc=%d after %u errors\n", rc, errors);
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

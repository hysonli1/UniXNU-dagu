// SPDX-License-Identifier: BSD-2-Clause-Patent
// M5 charging: the kernel half of the PM8150B (SMB5) safe-current-raise driver for dagu
// (Xiaomi Pad 5 Pro 12.4, SM8250-AC "kona", iPadOS 17.7.11-21H461).
//
// Step 1 (package/Sensors/qcom/DaguPmicPower.cpp) mirrored the charger over the arbiter's read-only
// observer channels and measured what the boot loader left behind on a Mac USB-C port:
//
//   v59:  own=0/0/0/0 (CHGR 0x210 / DCDC 0x211 / USBIN 0x213 / TYPEC 0x215 all owned by AP EE0),
//         apsd=17/1 (DTC done, result = SDP), cc=3.0 A, icl=500/500/500/500 mA, fcc=2000 mA,
//         ovr=0x00, opt=0x03, jeita=0x00.
//
// A 3.0 A port and a 500 mA input limit: APSD classified the Mac port as SDP and nothing raised the
// limit afterwards. This module is the other half -- it writes exactly four registers to raise it
// under a policy, and it suspends the input when the battery temperature leaves the safe band
// because this board runs with the PMIC's own JEITA disabled (jeita=0x00) and iOS has no idea the
// charger exists.
//
// Every decision is made in DaguChargingCore.h (pure, host-tested): the port row, the 3000 mA hard
// clamp, the 50 mA/LSB encoder, the SW JEITA bands and their hysteresis, the write whitelist and the
// ordered plan. This file only does what a host cannot: map the arbiter, resolve PPIDs to APIDs,
// prove write ownership, run one SPMI observer pass per cycle, and hand the plan to the executor.
//
// The four windows ("core", "cnfg", "obsrvr", "chnls"), the channel registers, the fmt_cmd_v2 command
// word and the STATUS bits are documented, with the device-tree and driver cross-check that makes each
// number load-bearing, in package/_Qcom/spmi/DaguSpmiV5.h -- the one copy this tree shares. They are
// deliberately NOT restated here: a second copy of an arbiter address is exactly the drift that made
// this module's "cnfg" size disagree with the device tree, so this file only references them through
// the bus. DaguSpmiV5.cpp owns the mapping of those windows and the transaction lock.
//
// A write is attempted only after the ownership table says this EE (0) owns the peripheral; that is
// the same test the arbiter itself makes (`write_ee != ee` is -EPERM), and daguSpmiV5WriteByte()
// enforces it again on every byte, so a mis-resolved PPID cannot even put a byte in the FIFO. The
// policy layer keeps its own two gates above that (DaguChargingCore.h refuses any address outside the
// four writable registers, then checks the value against the mask and the 3000 mA clamp), so the
// charger still has three independent refusals between a plan entry and the PMIC.
//
// The archive this lands in must carry no static C++ constructor, so nothing here is a class with a
// nontrivial initializer: the state is POD, zero-initialised by the loader, and
// tests/run-host-tests.sh proves the linked object has no __mod_init_func entry.

#include "DaguCharging.h"

#include "DaguChargingCore.h"
#include "DebugUtil/DebugUtil.h"
// package/_Qcom/spmi: the one shared SPMI v5 arbiter bus (window layout, mapping, transaction lock,
// command encoding, ownership decode, poll loop, and the write gate that refuses a byte unless EE0
// owns the peripheral).
#include "_Qcom/spmi/DaguSpmiV5.h"

// No IOMemoryDescriptor here any more: the mappings are the shared bus's. IOLockAlloc is still this
// module's own -- it serialises the console cycles, not the bus. kern/thread.h + IOLib are the module's
// own 1 s supervisor thread (daguChargingThread below), which replaced its dependence on the sensor
// hub's 10 ms heartbeat.
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>

extern "C" {
INT32 snprintf(CHAR8 *, UINTN, const CHAR8 *, ...) __printflike(3, 4);
}

// There is no temperature hook from package/Sensors any more. The battery stack (package/Power/battery)
// publishes the pack temperature into the HWMonitor value slot `power.battery.temp_deci_c`, and this
// module reads that slot with a 10 s freshness window (DaguChargingCore.h). A missing battery stack is
// HW_MON_ENOENT, a dead gauge is HW_MON_ESTALE, and both mean the core's `temp-na` row -- so the charger
// still links and still refuses to guess, without a cross-package weak symbol either way.

namespace {

// ---------------------------------------------------------------------------------------------
// SPMI PMIC arbiter v5. Every constant, the command encoding, the ownership decode, the poll loop, the
// window mapping and the transaction lock live in package/_Qcom/spmi/DaguSpmiV5.h/.cpp -- one shared bus
// for every PMIC consumer in this tree. What is left here is the board half and the policy gates: the
// PPID table of the four smb5 peripherals, the ownership check that decides whether the write window
// may be used at all, and the whitelist hand-off to DaguChargingCore.h.

// DaguSpmiV5Status -> the return codes the executor and the Step-1 mirror already speak: -110 for the
// one timeout, -5 for every "the bus answered no". The status itself stays in bus.lastError, so a log
// line can still say denied vs dropped without a lookup table.
INT32 spmiStatusRc(DaguSpmiV5Status status)
{
    return status == DAGU_SPMI_V5_ERR_TIMEOUT ? -110 : -5;
}

// The four smb5 peripherals of PM8150B (SID 2): PPID = (SID << 8) | (peripheral base >> 8).
struct Periph {
    UINT16 base;   // peripheral address, e.g. 0x1300 = USBIN
    UINT16 ppid;   // 0x213
    INT32  apid;   // -1 until resolved
    UINT8  owner;  // owning EE from the cnfg table; 0xFF = unknown
};

// ---------------------------------------------------------------------------------------------
// Board state. POD only, zero-initialised by the loader (no static constructor in the archive).
//
// There is no bus and no window here any more: both are package/_Qcom/spmi/DaguSpmiV5.cpp's, reached
// through daguSpmiV5SharedBus(), so the charger writer shares one mapping and one transaction lock with
// the buttons poll and the smb5 mirror instead of racing them on the same observer channel.

Periph gPeriph[] = {
    {0x1000u, 0x210u, -1, DAGU_SPMI_V5_OWNER_UNKNOWN},  // CHGR
    {0x1100u, 0x211u, -1, DAGU_SPMI_V5_OWNER_UNKNOWN},  // DCDC
    {0x1300u, 0x213u, -1, DAGU_SPMI_V5_OWNER_UNKNOWN},  // USBIN
    {0x1500u, 0x215u, -1, DAGU_SPMI_V5_OWNER_UNKNOWN},  // TYPEC
};
constexpr UINTN kPeriphCount = ARRAY_SIZE(gPeriph);

// 0 = not initialised, 1 = mapped and APIDs resolved, <0 = this arbiter cannot serve us.
volatile INT32 gStage = 0;
UINT32 gVersion;
UINT32 gApids;
BOOL gEnableFromBoot = true;  // dagu-chg: 0 = probe only, never write
BOOL gWriteArmed;             // chnls mapped and every write-capable peripheral owned by EE0
IOLock *gLock;
UINT32 gTicks;

DaguChargingSample gSample;
DaguChargingConfig gConfig;
DaguChargingState gState;
DaguChargingTarget gTarget;
DaguChargingCounters gCounters;
BOOL gTempValid;
INT32 gTempDeciC;
/* The three values this module publishes (group `power`), and the autonomous thread that drives the
 * 1 s cadence. HW_MON_INVALID_HANDLE = the slot was refused; publishing then is a no-op. */
HwMonHandle gIclHandle = HW_MON_INVALID_HANDLE;
HwMonHandle gFccHandle = HW_MON_INVALID_HANDLE;
HwMonHandle gActiveHandle = HW_MON_INVALID_HANDLE;
volatile UINT32 gThreadStarted = 0;
UINT32 gCycles;
UINT32 gSampleErrors;
UINT32 gPlans;
UINT32 gLastIclRaw = 0xFFu;
UINT32 gLastFccRaw = 0xFFu;
UINT32 gLastSuspend = 0xFFu;

const Periph *periphFor(UINT16 addr)
{
    const UINT16 base = (UINT16)(addr & 0xFF00u);
    for (UINTN i = 0u; i < kPeriphCount; i++) {
        if (gPeriph[i].base == base) {
            return &gPeriph[i];
        }
    }
    return NULL;
}

// The read side of one peripheral register, through the shared bus. A channel that never resolved
// answers -5 like any other bus refusal: refreshSample decides whether that costs one displayed field
// or the whole cycle. A bus that is not up at all answers the same -5: the caller cannot tell the two
// apart, and neither should it -- both mean "no reading this cycle".
INT32 readPeriph(const Periph *periph, UINT8 offset, UINT8 *value)
{
    DaguSpmiV5Bus *bus = daguSpmiV5SharedBus();

    if ((bus == NULL) || (periph == NULL) || (periph->apid < 0) || (value == NULL)) {
        return -5;
    }
    if (!daguSpmiV5ReadByte(bus, (UINT32)periph->apid, (UINT32)offset, value)) {
        return spmiStatusRc(bus->lastError);
    }
    return 0;
}

// The transport the executor sees: an address is resolved to its peripheral, and a write additionally
// requires that the whitelist allows the address AND that the ownership table put the peripheral on
// EE 0. The executor re-checks the whitelist itself and daguSpmiV5WriteByte() re-checks the owner
// before it touches the FIFO, so this is the second of three independent gates -- a mis-resolved PPID
// cannot reach the bus with a write.
INT32 transportRead(VOID *ctx, UINT16 addr, UINT8 *value)
{
    (void)ctx;
    return readPeriph(periphFor(addr), (UINT8)(addr & 0x00FFu), value);
}

INT32 transportWrite(VOID *ctx, UINT16 addr, UINT8 value)
{
    (void)ctx;
    if (!daguChargingIsWritable(addr)) {
        return -5;
    }
    const Periph *periph = periphFor(addr);
    if (periph == NULL || periph->apid < 0 || periph->owner != DAGU_SPMI_V5_OWNER_AP) {
        LOG_WARN(TAG_CORE, CORE_POWER, "chg write 0x%04x refused: peripheral owner=%u ee=%u\n",
                 (UINT32)addr, (UINT32)(periph != NULL ? periph->owner : 0xFFu),
                 (UINT32)DAGU_SPMI_V5_OWNER_AP);
        return -5;
    }
    DaguSpmiV5Bus *bus = daguSpmiV5SharedBus();
    if (bus == NULL) {
        return -5;
    }
    if (!daguSpmiV5WriteByte(bus, (UINT32)periph->apid, periph->owner, (UINT32)(addr & 0x00FFu),
                             value)) {
        return spmiStatusRc(bus->lastError);
    }
    return 0;
}

const DaguChargingTransport kTransport = {transportRead, transportWrite, NULL};

// ---------------------------------------------------------------------------------------------
// Log masks. Only TAG_CORE::CORE_POWER's bit, read back first, so the sibling CORE_* sub-modules
// keep whatever they set; `dagu-log-core-{v,d,i,w,e}` then overrides per level.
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

// ---------------------------------------------------------------------------------------------
// One SPMI observer pass. The plan reads the four control registers every cycle (both for the no-op
// detection and so `chg.status` shows the truth after someone else touched the PMIC), the four status
// bytes the policy needs, and two DCDC mirrors that are display-only.

BOOL refreshSample(DaguChargingSample *sample)
{
    const Periph *chgr = periphFor(0x1000u);
    const Periph *dcdc = periphFor(0x1100u);
    const Periph *usbin = periphFor(0x1300u);
    const Periph *typec = periphFor(0x1500u);
    if (chgr == NULL || usbin == NULL || chgr->apid < 0 || usbin->apid < 0) {
        return false;
    }

    const DaguChargingSample none = {};
    *sample = none;

    // Optional peripherals: an unresolved DCDC/TYPEC costs one displayed field, never the cycle.
    UINT8 iclNow = 0u;
    UINT8 aicl = 0u;
    const struct {
        const Periph *periph;
        UINT8 offset;
        UINT8 *destination;
    } plan[] = {
        {usbin, 0x10u, &sample->rtSts},       // INT_RT_STS, bit 4 = VBUS present
        {usbin, 0x07u, &sample->apsdStatus},  // APSD_STATUS, bit 0 = done
        {usbin, 0x08u, &sample->apsdResult},  // APSD_RESULT, bits 6:0
        {usbin, 0x40u, &sample->cmdIl},       // CMD_IL
        {usbin, 0x42u, &sample->iclOverride}, // CMD_ICL_OVERRIDE
        {usbin, 0x70u, &sample->iclCfg},      // CURRENT_LIMIT_CFG
        {chgr, 0x06u, &sample->chgrStatus1},  // BATTERY_CHARGER_STATUS_1
        {chgr, 0x0Du, &sample->chgrStatus7},  // BATTERY_CHARGER_STATUS_7 (the PMIC's JEITA field)
        {chgr, 0x61u, &sample->fccCfg},       // FAST_CHARGE_CURRENT_CFG
        {typec, 0x06u, &sample->snkStatus},   // TYPE_C_SNK_STATUS
        {dcdc, 0x07u, &iclNow},               // ICL_STATUS (display only)
        {dcdc, 0x08u, &aicl},                 // AICL_ICL_STATUS (display only)
    };

    INT32 rc = 0;
    for (UINTN i = 0u; (rc == 0) && (i < ARRAY_SIZE(plan)); i++) {
        if (plan[i].periph == NULL || plan[i].periph->apid < 0) {
            continue;
        }
        rc = readPeriph(plan[i].periph, plan[i].offset, plan[i].destination);
    }
    if (rc != 0) {
        gSampleErrors++;
        LOG_VERBOSE(TAG_CORE, CORE_POWER, "chg sample read failed rc=%d after %u errors\n", rc,
                    gSampleErrors);
        return false;
    }
    return true;
}

// The pack temperature, out of the HWMonitor slot package/Power/battery publishes. Only a fresh, plausible
// value counts: ESTALE (stale slot / gauge failure) and ENOENT (no battery stack) are both "no temperature",
// and an implausible number is dropped too -- a sensor that answers 250 C must not steer the charger.
BOOL readTemperature(INT32 *deciC)
{
    INT32 value = 0;
    if (!daguChargingReadBatteryTemp(&value, DAGU_CHG_TEMP_MAX_AGE_MS)) {
        return false;
    }
    *deciC = value;
    return true;
}

VOID formatTemp(CHAR8 *buf, UINTN cap, BOOL valid, INT32 deciC)
{
    if (buf == NULL || cap == 0u) {
        return;
    }
    if (!valid) {
        snprintf(buf, cap, "n/a");
        return;
    }
    const CHAR8 sign = deciC < 0 ? '-' : '+';
    const UINT32 magnitude = (UINT32)(deciC < 0 ? -deciC : deciC);
    snprintf(buf, cap, "%c%u.%uC", sign, (unsigned)(magnitude / 10u), (unsigned)(magnitude % 10u));
}

// Is this cycle allowed to actually write? Three independent conditions, none of which can be
// skipped by a caller: the arbiter was brought up, the boot argument permits writes, and the
// ownership table put every write-capable peripheral on this EE.
BOOL writesPermitted(VOID)
{
    if (__atomic_load_n(&gStage, __ATOMIC_ACQUIRE) != 1) {
        return false;
    }
    if (!gEnableFromBoot) {
        return false;
    }
    return gWriteArmed;
}

// ---------------------------------------------------------------------------------------------
// HWMonitor publication (group `power`), registered once by dagu_charging_init().
//
//   power.charging.icl_ma   mA  U64  BASIC   input current the applied target allows (0 while suspended)
//   power.charging.fcc_ma   mA  U64  BASIC   fast-charge current the applied target allows (0 suspended)
//   power.charging.active   -   U64  BASIC   1 only while the cable is in, chg.en is on and the pack is
//                                            inside the software JEITA band
//
// The last one is the value a HUD or a diagnostic wants ("is this machine charging at all?"): the smb5
// stage alone cannot answer it, because a suspended input path still reports FULLON.
//
// A refused registration leaves the handle invalid and every publish a no-op, which is the same
// "monitor absent" case the other modules tolerate; nothing in the decision path depends on it.

VOID registerSlots(VOID)
{
    const struct SlotDesc {
        const CHAR8 *path;
        const CHAR8 *unit;
        HwMonHandle *slot;
    } table[] = {
        {"power.charging.icl_ma", "mA", &gIclHandle},
        {"power.charging.fcc_ma", "mA", &gFccHandle},
        {"power.charging.active", "", &gActiveHandle},
    };

    for (UINTN index = 0u; index < ARRAY_SIZE(table); ++index) {
        HwMonValueDesc desc = {};
        desc.path = table[index].path;
        desc.group = "power";
        desc.unit = table[index].unit;
        desc.kind = HW_MON_U64;
        desc.level = HW_MON_LVL_BASIC;
        /* Read-only observation: this module writes the charger through SPMI, never through the monitor. */
        desc.perms = HW_MON_PERM_R;
        desc.multi_writer = 0u;
        *table[index].slot = hw_mon_register_value(&desc);
    }
}

// Publish the state that was just applied. Called from cycle() on every pass that actually ran a decision,
// so a reader always sees the truth of the last second instead of the boot cycle's values.
VOID publishValues(VOID)
{
    const BOOL plugged = (gSample.rtSts & DAGU_CHG_USBIN_PLUGIN_BIT) != 0u;
    const UINT64 icl = gTarget.suspend ? 0u : (UINT64)gTarget.iclMa;
    const UINT64 fcc = gTarget.suspend ? 0u : (UINT64)gTarget.fccMa;
    const UINT64 active = (gConfig.enabled && !gTarget.suspend && plugged) ? 1u : 0u;

    (void)hw_mon_publish_u64(gIclHandle, icl);
    (void)hw_mon_publish_u64(gFccHandle, fcc);
    (void)hw_mon_publish_u64(gActiveHandle, active);
}

// ---------------------------------------------------------------------------------------------
// One decision and, when asked, its application.

VOID cycle(BOOL force, const CHAR8 *why)
{
    if (__atomic_load_n(&gStage, __ATOMIC_ACQUIRE) != 1) {
        // Console/tick before the board glue reached its init call: bring the driver up here. The init
        // runs its own boot cycle, so there is nothing left for this call to do either way.
        dagu_charging_init();
        return;
    }
    if (gLock != nullptr) {
        IOLockLock(gLock);
    }

    if (refreshSample(&gSample)) {
        gCycles++;
        gTempValid = readTemperature(&gTempDeciC);
        gConfig.tempValid = gTempValid;
        gConfig.tempDeciC = gTempDeciC;

        daguChargingComputeTarget(&gSample, &gConfig, &gState, &gTarget);

        struct DaguChargingWrite plan[DAGU_CHG_PLAN_MAX];
        const UINTN count = daguChargingPlanWrites(&gSample, &gTarget, force, plan,
                                                   (UINTN)DAGU_CHG_PLAN_MAX);
        if (count > 0u && !writesPermitted()) {
            LOG_DEBUG(TAG_CORE, CORE_POWER,
                      "chg %s: %u write(s) held back (boot=%u armed=%u)\n", why, (UINT32)count,
                      gEnableFromBoot ? 1u : 0u, gWriteArmed ? 1u : 0u);
        } else if (count > 0u) {
            const INT32 rc = daguChargingExecutePlan(&kTransport, plan, count, &gCounters);
            gPlans++;
            if (rc != 0) {
                LOG_WARN(TAG_CORE, CORE_POWER,
                         "chg %s: plan failed rc=%d (w=%u s=%u r=%u m=%u e=%u)\n", why, rc,
                         gCounters.writes, gCounters.skipped, gCounters.refused,
                         gCounters.mismatches, gCounters.ioErrors);
            } else {
                LOG_INFO(TAG_CORE, CORE_POWER,
                         "chg %s: icl=%umA fcc=%umA suspend=%u plan=%u (%s temp=%s)\n", why,
                         (UINT32)gTarget.iclMa, (UINT32)gTarget.fccMa, gTarget.suspend ? 1u : 0u,
                         (UINT32)count, gTarget.why != nullptr ? gTarget.why : "?",
                         gTempValid ? "ok" : "n/a");
            }
        }

        // The monitor values follow the decision, not the log: they are what a HUD reads, so they must be
        // current even on the cycles where nothing is written and nothing is printed.
        publishValues();

        // One line when the applied state actually changed, not one per cycle: a 1 Hz INFO line would
        // bury the rest of the boot log.
        const UINT32 effectiveIcl = gTarget.suspend ? 0u : (UINT32)gTarget.iclRaw;
        const UINT32 effectiveFcc = gTarget.suspend ? 0u : (UINT32)gTarget.fccRaw;
        const UINT32 effectiveSuspend = gTarget.suspend ? 1u : 0u;
        if (force || effectiveIcl != gLastIclRaw || effectiveFcc != gLastFccRaw ||
            effectiveSuspend != gLastSuspend) {
            gLastIclRaw = effectiveIcl;
            gLastFccRaw = effectiveFcc;
            gLastSuspend = effectiveSuspend;
            CHAR8 temp[20];
            formatTemp(temp, sizeof(temp), gTempValid, gTempDeciC);
            LOG_INFO(TAG_CORE, CORE_POWER,
                     "chg: cc=%s apsd=0x%02x %s -> icl=%umA fcc=%umA%s temp=%s zone=%s\n",
                     daguChargingCcName(gTarget.ccMode), (UINT32)gTarget.apsd,
                     gTarget.why != nullptr ? gTarget.why : "?", (UINT32)gTarget.iclMa,
                     (UINT32)gTarget.fccMa, gTarget.suspend ? " SUSPEND" : "", temp,
                     daguChargingZoneName(gTarget.zone));
        }
    }

    if (gLock != nullptr) {
        IOLockUnlock(gLock);
    }
}

// ---------------------------------------------------------------------------------------------
// The autonomous 1 s supervisor.
//
// This module used to be driven by package/Sensors' 10 ms hub heartbeat, which meant the charger only ran
// while the sensor hub ran, and it stopped for good if that thread decided nothing had come up. It owns its
// own cadence now: 1 s is far slower than any thermal or cable event and far faster than a user notices a
// charge-rate change, and `chg.apply` still covers "now". The thread is started once, from
// dagu_charging_init(), and never returns.
VOID daguChargingThread(VOID *arg, wait_result_t waitResult)
{
    (VOID)arg;
    (VOID)waitResult;
    for (;;) {
        cycle(false, "tick");
        IOSleep(DAGU_CHG_THREAD_MS);
    }
}

// ---------------------------------------------------------------------------------------------
// Console output.

struct ChgOut {
    VOID (*emit)(VOID *, const CHAR8 *);
    VOID *ctx;

    VOID line(const CHAR8 *text) const
    {
        if (emit != nullptr && text != nullptr) {
            emit(ctx, text);
        }
    }
};

// The ICL/FCC actually programmed, read back from the sample rather than from the last target: that
// is the only number that says what the PMIC is doing right now.
VOID printStatus(const ChgOut &out)
{
    CHAR8 line[200];
    CHAR8 temp[20];
    formatTemp(temp, sizeof(temp), gTempValid, gTempDeciC);

    snprintf(line, sizeof(line),
             "[chg] boot(en=%u) chg.en=%u cap=%umA suspend=%u zone=%s temp=%s cycles=%u errs=%u\r\n",
             gEnableFromBoot ? 1u : 0u, gConfig.enabled ? 1u : 0u, gConfig.userCapMa,
             gState.suspended ? 1u : 0u, daguChargingZoneName(gTarget.zone), temp, gCycles,
             gSampleErrors);
    out.line(line);

    snprintf(line, sizeof(line),
             "[chg] port cc=%s apsd=0x%02x plug=%u stage=%u jeita=0x%02x why=%s\r\n",
             daguChargingCcName(gTarget.ccMode), (UINT32)gTarget.apsd,
             (gSample.rtSts & DAGU_CHG_USBIN_PLUGIN_BIT) != 0u ? 1u : 0u,
             (UINT32)(gSample.chgrStatus1 & DAGU_CHG_CHGR_STAGE_MASK),
             (UINT32)(gSample.chgrStatus7 & DAGU_CHG_CHGR_JEITA_MASK),
             gTarget.why != nullptr ? gTarget.why : "?");
    out.line(line);

    snprintf(line, sizeof(line), "[chg] target icl=%umA fcc=%umA%s\r\n", (UINT32)gTarget.iclMa,
             (UINT32)gTarget.fccMa, gTarget.suspend ? " (suspend)" : "");
    out.line(line);

    snprintf(line, sizeof(line),
             "[chg] regs il=0x%02x ovr=0x%02x icl=%umA fcc=%umA w=%u s=%u r=%u m=%u e=%u plans=%u\r\n",
             (UINT32)gSample.cmdIl, (UINT32)gSample.iclOverride,
             (UINT32)daguChargingRawToMa(gSample.iclCfg), (UINT32)daguChargingRawToMa(gSample.fccCfg),
             gCounters.writes, gCounters.skipped, gCounters.refused, gCounters.mismatches,
             gCounters.ioErrors, gPlans);
    out.line(line);

    snprintf(line, sizeof(line),
             "[chg] arbiter=0x%08x apids=%u chgr=%d dcdc=%d usbin=%d typec=%d"
             " own=%u/%u/%u/%u armed=%u\r\n",
             gVersion, gApids, gPeriph[0].apid, gPeriph[1].apid, gPeriph[2].apid, gPeriph[3].apid,
             (UINT32)gPeriph[0].owner, (UINT32)gPeriph[1].owner, (UINT32)gPeriph[2].owner,
             (UINT32)gPeriph[3].owner, gWriteArmed ? 1u : 0u);
    out.line(line);
}

VOID printHelp(const ChgOut &out)
{
    out.line("[chg] commands: chg.status | chg.limit <mA> | chg.en <0|1> | chg.apply | chg.help\r\n");
    out.line("[chg] chg.status           port class, temperature zone, last decision, programmed "
             "registers and counters\r\n");
    out.line("[chg] chg.limit <mA>       temporary ceiling for both rails (0 = clear). Clamped to "
             "3000 mA and to the port's own row\r\n");
    out.line("[chg] chg.en <0|1>         suspend/resume the input path (0 = stop charging now)\r\n");
    out.line("[chg] chg.apply            re-apply the whole plan even if the registers look right\r\n");
    out.line("[chg] writes are limited to USBIN 0x40/0x42/0x70 and CHGR 0x61; float voltage, "
             "termination current and ship mode are never written\r\n");
}

// ---------------------------------------------------------------------------------------------
// `chg.*` parsing (the same small helpers dagu_battery_handle_command uses; decimal only, since every argument
// here is a small unsigned number).

const CHAR8 *skipSpaces(const CHAR8 *p)
{
    while (*p == ' ' || *p == '\t') {
        p++;
    }
    return p;
}

BOOL parseDecimal(const CHAR8 **cursor, UINT32 *out)
{
    if (out == nullptr) {
        return false;
    }
    const CHAR8 *p = skipSpaces(*cursor);
    if (*p < '0' || *p > '9') {
        return false;
    }
    UINT32 value = 0u;
    while (*p >= '0' && *p <= '9') {
        if (value > 100000000u) {
            return false;  // keeps the multiply below in range
        }
        value = value * 10u + (UINT32)(*p - '0');
        p++;
    }
    *out = value;
    *cursor = p;
    return true;
}

VOID handleLimit(ChgOut &out, const CHAR8 *cursor)
{
    const CHAR8 *p = skipSpaces(cursor);
    if (*p == '\0' || *p == '\r' || *p == '\n') {
        out.line("[chg] usage: chg.limit <mA>   (0 clears the cap)\r\n");
        return;
    }
    UINT32 ma = 0u;
    if (!parseDecimal(&p, &ma)) {
        out.line("[chg] usage: chg.limit <mA>   (0 clears the cap)\r\n");
        return;
    }
    if (ma > DAGU_CHG_ICL_MAX_HARD_MA) {
        ma = DAGU_CHG_ICL_MAX_HARD_MA;
        out.line("[chg] cap clamped to the 3000 mA hardware ceiling\r\n");
    }
    gConfig.userCapMa = ma;
    cycle(true, "chg.limit");
    CHAR8 line[160];
    snprintf(line, sizeof(line), "[chg] cap=%umA -> icl=%umA fcc=%umA%s\r\n", gConfig.userCapMa,
             (UINT32)gTarget.iclMa, (UINT32)gTarget.fccMa, gTarget.suspend ? " (suspend)" : "");
    out.line(line);
    if (!writesPermitted()) {
        out.line("[chg] note: writes are disabled (dagu-chg=0 or the charger is not owned by this "
                 "EE); the intent is recorded\r\n");
    }
}

VOID handleEnable(ChgOut &out, const CHAR8 *cursor)
{
    const CHAR8 *p = skipSpaces(cursor);
    UINT32 on = 0u;
    if (!parseDecimal(&p, &on) || on > 1u) {
        out.line("[chg] usage: chg.en <0|1>\r\n");
        return;
    }
    gConfig.enabled = on != 0u;
    // A deliberate resume must not be re-suspended by the latch alone: the temperature decides again
    // from scratch on the next classify, so clear the latch only when the reading is in the safe band.
    if (on != 0u) {
        INT32 deciC = 0;
        const BOOL valid = readTemperature(&deciC);
        if (valid && deciC >= DAGU_CHG_TEMP_RECOVER_COLD_DECIC &&
            deciC <= DAGU_CHG_TEMP_RECOVER_HOT_DECIC) {
            daguChargingStateReset(&gState);
        }
    }
    cycle(true, "chg.en");
    if (!writesPermitted()) {
        out.line("[chg] note: writes are disabled (dagu-chg=0 or the charger is not owned by this "
                 "EE); the intent is recorded\r\n");
    }
    CHAR8 line[160];
    snprintf(line, sizeof(line), "[chg] chg.en=%u -> icl=%umA fcc=%umA suspend=%u (%s)\r\n",
             gConfig.enabled ? 1u : 0u, (UINT32)gTarget.iclMa, (UINT32)gTarget.fccMa,
             gTarget.suspend ? 1u : 0u, gTarget.why != nullptr ? gTarget.why : "?");
    out.line(line);
}

}  // namespace

// ---------------------------------------------------------------------------------------------
// Exports.

extern "C" VOID dagu_charging_init(VOID)
{
    if (__atomic_load_n(&gStage, __ATOMIC_ACQUIRE) != 0) {
        return;  // already running (1), or already failed (<0)
    }
    // -1 marks "claimed": a second caller (another CPU, or the console racing the board glue) must not
    // repeat the mapping, and a successful init must never be mistaken for the claimed marker.
    if (__atomic_exchange_n(&gStage, -1, __ATOMIC_ACQ_REL) != 0) {
        return;
    }

    openLogMasks();

    // `dagu-chg=0` = probe only. Absent or unparsed keeps the default 1, so a boot that does not know
    // the argument still gets the charger raised -- which is the point of the module.
    UINT32 enable = 1u;
    if (!PE_parse_boot_argn(DAGU_CHG_BOOTARG, &enable, sizeof(enable))) {
        enable = 1u;
    }
    gEnableFromBoot = enable != 0u;
    gConfig.enabled = true;
    gConfig.userCapMa = 0u;
    gConfig.tempValid = false;
    gConfig.tempDeciC = 0;

    /* The three monitor slots (`power.charging.*`), before the first decision so even the boot cycle's
     * values land. HWMonitor is package/Common's, not this module's: an absent registry (no monitor in the
     * build) only means the handles stay invalid and the publishes are no-ops. */
    registerSlots();

    gLock = IOLockAlloc();
    if (gLock == nullptr) {
        // Not fatal: the writes stay correct, they are only not serialised against a second console.
        LOG_WARN(TAG_CORE, CORE_POWER, "chg: IOLockAlloc failed; cycles run unlocked\n");
    }

    // The four windows, the v5 check, the APID count and the transaction lock are the shared bus's
    // (package/_Qcom/spmi/DaguSpmiV5.cpp): mapped once for the boot, so nothing here maps or releases
    // anything. NULL means absent / not v5 / an APID count that cannot be walked.
    DaguSpmiV5Bus *bus = daguSpmiV5SharedBus();
    if (bus == NULL) {
        __atomic_store_n(&gStage, -4, __ATOMIC_RELEASE);  // -4: the arbiter itself is unusable
        LOG_ERROR(TAG_CORE, CORE_POWER,
                  "chg: PMIC arbiter unavailable (absent, not v5, or bad APID count); driver idle\n");
        return;
    }
    if (bus->cnfg == (ADDRESS)0) {
        // Without the ownership table a write cannot be proven legal, so the driver degrades to the
        // Step-1 role (read and report) instead of writing blind.
        LOG_WARN(TAG_CORE, CORE_POWER, "chg: no ownership table; writes stay off\n");
    }
    gVersion = daguSpmiV5SharedVersion();
    gApids = daguSpmiV5SharedApidCount();

    for (UINTN i = 0u; i < kPeriphCount; i++) {
        UINT32 apid = 0u;
        UINT32 owner = DAGU_SPMI_V5_OWNER_UNKNOWN;
        if (daguSpmiV5SharedFindApid(gPeriph[i].ppid, &apid, &owner)) {
            gPeriph[i].apid = (INT32)apid;
            gPeriph[i].owner = (UINT8)owner;
        } else {
            // "cannot say" is not "owned by us": the peripheral stays unusable for a write.
            gPeriph[i].apid = -1;
            gPeriph[i].owner = DAGU_SPMI_V5_OWNER_UNKNOWN;
        }
    }
    if (gPeriph[0].apid < 0 || gPeriph[2].apid < 0) {
        __atomic_store_n(&gStage, -3, __ATOMIC_RELEASE);
        LOG_ERROR(TAG_CORE, CORE_POWER, "chg: CHGR/USBIN PPID did not resolve to an APID\n");
        return;
    }

    // Write capability needs the write window plus EE0 ownership of both writable peripherals. The
    // header's write gate repeats the ownership test on every byte, so an APID that changed owner
    // (or a PPID that resolved to another EE's copy) can never get a byte into the FIFO. This is the
    // outer of the three refusals the module keeps; DaguChargingCore.h still owns the other two.
    BOOL armed = true;
    if (bus->chnls == (ADDRESS)0) {
        armed = false;
        LOG_WARN(TAG_CORE, CORE_POWER, "chg: write window unavailable; driver stays read-only\n");
    }
    if (bus->cnfg == (ADDRESS)0 || gPeriph[0].owner != DAGU_SPMI_V5_OWNER_AP ||
        gPeriph[2].owner != DAGU_SPMI_V5_OWNER_AP) {
        armed = false;
        LOG_WARN(TAG_CORE, CORE_POWER,
                 "chg: charger not owned by EE%u (chgr=%u usbin=%u); writes stay off\n",
                 (UINT32)DAGU_SPMI_V5_OWNER_AP, (UINT32)gPeriph[0].owner,
                 (UINT32)gPeriph[2].owner);
    }
    gWriteArmed = armed;

    __atomic_store_n(&gStage, 1, __ATOMIC_RELEASE);

    LOG_INFO(TAG_CORE, CORE_POWER,
             "chg ready: arbiter=0x%08x apids=%u chgr=%d dcdc=%d usbin=%d typec=%d"
             " own=%u/%u/%u/%u boot=%u armed=%u\r\n",
             gVersion, gApids, gPeriph[0].apid, gPeriph[1].apid, gPeriph[2].apid, gPeriph[3].apid,
             (UINT32)gPeriph[0].owner, (UINT32)gPeriph[1].owner, (UINT32)gPeriph[2].owner,
             (UINT32)gPeriph[3].owner, gEnableFromBoot ? 1u : 0u, gWriteArmed ? 1u : 0u);

    // The boot cycle is the one that matters: it is what turns the v59 measurement (3.0 A port,
    // 500 mA limit) into the policy row before the system is anywhere near interactive.
    cycle(true, "boot");

    // ...and then the module keeps its own cadence. Reading the battery temperature is one HWMonitor slot
    // read now, so nothing here depends on another module's thread being alive. If the thread cannot be
    // created, dagu_charging_tick() still drives the same cycle from whatever heartbeat the board has, so a
    // failed start costs cadence, never correctness.
    thread_t worker = THREAD_NULL;
    const kern_return_t created = kernel_thread_start(daguChargingThread, nullptr, &worker);
    if (created == KERN_SUCCESS) {
        thread_deallocate(worker);
        __atomic_store_n(&gThreadStarted, 1u, __ATOMIC_RELEASE);
        LOG_DEBUG(TAG_CORE, CORE_POWER, "chg: %u ms supervisor thread started\n", DAGU_CHG_THREAD_MS);
    } else {
        LOG_WARN(TAG_CORE, CORE_POWER,
                 "chg: supervisor thread failed rc=%d; dagu_charging_tick() keeps the cadence\n",
                 (INT32)created);
    }
}

extern "C" VOID dagu_charging_tick(VOID)
{
    // Once the autonomous supervisor is up it owns the cadence, so an external heartbeat must not make the
    // module poll twice per second. The export stays for host tests (which drive the cycle directly) and for
    // a board that runs the charger from its own heartbeat because the thread could not be created.
    if (__atomic_load_n(&gThreadStarted, __ATOMIC_ACQUIRE) != 0u) {
        return;
    }
    const UINT32 tick = __atomic_add_fetch(&gTicks, 1u, __ATOMIC_RELAXED);
    if ((tick % DAGU_CHG_TICKS_PER_SECOND) != 0u) {
        return;
    }
    cycle(false, "tick");
}

extern "C" BOOL dagu_chg_handle_command(const CHAR8 *cmd, VOID (*emit)(VOID *, const CHAR8 *),
                                        VOID *ctx)
{
    if (cmd == nullptr || emit == nullptr) {
        return false;
    }

    const CHAR8 *p = skipSpaces(cmd);
    // Only the chg.* family is ours; every other command falls through to the console.
    if (!(p[0] == 'c' && p[1] == 'h' && p[2] == 'g' && p[3] == '.')) {
        return false;
    }

    // The archive can be reachable through the console before the board glue reached its init call,
    // so initialise lazily; the init itself is idempotent.
    if (__atomic_load_n(&gStage, __ATOMIC_ACQUIRE) == 0) {
        dagu_charging_init();
    }

    ChgOut out = {emit, ctx};
    const CHAR8 *tokenEnd = p;
    while (*tokenEnd != '\0' && *tokenEnd != ' ' && *tokenEnd != '\t' && *tokenEnd != '\r' &&
           *tokenEnd != '\n') {
        tokenEnd++;
    }
    const UINTN tokenLen = (UINTN)(tokenEnd - p);
    const CHAR8 *rest = tokenEnd;

    if (tokenLen == 8u && p[4] == 'h' && p[5] == 'e' && p[6] == 'l' && p[7] == 'p') {
        printHelp(out);
        return true;
    }
    if (tokenLen == 10u && p[4] == 's' && p[5] == 't') {  // chg.status
        printStatus(out);
        return true;
    }
    if (tokenLen == 9u && p[4] == 'l' && p[5] == 'i') {  // chg.limit
        handleLimit(out, rest);
        return true;
    }
    if (tokenLen == 6u && p[4] == 'e' && p[5] == 'n') {  // chg.en
        handleEnable(out, rest);
        return true;
    }
    if (tokenLen == 9u && p[4] == 'a' && p[5] == 'p') {  // chg.apply
        cycle(true, "chg.apply");
        CHAR8 line[128];
        snprintf(line, sizeof(line), "[chg] re-applied: icl=%umA fcc=%umA suspend=%u (%s)\r\n",
                 (UINT32)gTarget.iclMa, (UINT32)gTarget.fccMa, gTarget.suspend ? 1u : 0u,
                 gTarget.why != nullptr ? gTarget.why : "?");
        out.line(line);
        if (!writesPermitted()) {
            out.line("[chg] note: writes are disabled (dagu-chg=0 or the charger is not owned by "
                     "this EE)\r\n");
        }
        return true;
    }

    out.line("[chg] unknown chg command; try chg.help\r\n");
    return true;
}

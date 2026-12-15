// SPDX-License-Identifier: BSD-2-Clause-Patent
// M5 charging: the PM8150B SMB5 "safe current raise" + software JEITA decision engine for dagu
// (Xiaomi Pad 5 Pro 12.4, SM8250-AC "kona", iPadOS 17.7.11-21H461).
//
// Step 1 (package/Sensors/qcom/DaguPmicPower.cpp, `sensor.status`) mirrors the charger read-only and
// answered the one question this module needs: the AP already owns the charger and the boot loader
// left the input limit at its most conservative value.
//
//   v59, Mac USB-C port:  own=0/0/0/0 (CHGR 0x210 / DCDC 0x211 / USBIN 0x213 / TYPEC 0x215 all
//                         owned by AP EE0), apsd=17/1 (DTC done, result SDP), cc=3.0 A,
//                         icl=500/500/500/500 mA (cfg / max / now / aicl), fcc=2000 mA,
//                         ovr=0x00, opt=0x03, jeita=0x00.
//
// So the port advertises 3.0 A and the charger is running 500 mA because APSD classified the Mac
// port as SDP: the tablet charges at a fifth of what the cable offers. This module raises the input
// current limit to a *policy* value, and it is the only thing in the tree that writes a PMIC
// charger register, which is why every rewrite below is a red line rather than a preference.
//
// What may be written -- four registers, and nothing else (daguChargingIsWritable):
//
//   0x1340  USBIN_CMD_IL               bit 0 = USBIN_SUSPEND       (smb5-reg.h USBIN 0x40)
//   0x1342  USBIN_CMD_ICL_OVERRIDE     bit 0 = ICL_OVERRIDE        (USBIN 0x42)
//   0x1370  USBIN_CURRENT_LIMIT_CFG    input current limit, 50 mA/LSB (USBIN 0x70)
//   0x1061  CHGR_FAST_CHARGE_CURRENT_CFG  fast-charge current, 50 mA/LSB (CHGR 0x61)
//
// What may never be written, by construction (a plan containing one of these is refused before the
// transport is even called):
//
//   CHGR 0x1070  CHGR_FLOAT_VOLTAGE_CFG      float voltage is a battery-safety parameter and belongs
//                                            to the boot loader's pack-specific setting;
//   CHGR 0x1067/0x1068  ADC_ITERM_UP_THD     termination current: a wrong value either never
//                                            terminates (overcharge) or terminates early;
//   BATIF 0x1240 SHIP_MODE_REG               ship mode cuts the pack off -- it must stay a deliberate
//                                            operator action, never a side effect of a charge cycle;
//   anything else at all.
//
// The step size is 50 mA/LSB on all four current registers. Evidence: qpnp-smb5-dagu.c:112-150 (the
// PM8150B parameter table sets .step_u = 50000 for fcc, usb_icl, icl_max_stat and icl_stat) and
// smblib_set_charge_param()'s `val_raw = (val_u - min_u) / step_u`; the Step-1 mirror reads the same
// registers at the same scale (fcc=2000 mA = raw 40). Not 25 mA -- that is only the JEITA CCC
// reduction registers 0x92/0x93, which this module does not touch.
//
// The write order is Linux's, because it is the order the PMIC expects (smb5-lib.c
// smblib_set_icl_current: configure the current, then the override, then unsuspend last):
//
//   1. USBIN_CURRENT_LIMIT_CFG = raw(iclMa)          (smb5-lib.c:1935 via smblib_set_charge_param)
//   2. USBIN_CMD_ICL_OVERRIDE bit 0 = 1              (smblib_icl_override, SW_OVERRIDE_*_MODE)
//   3. CHGR_FAST_CHARGE_CURRENT_CFG = raw(fccMa)
//   4. USBIN_CMD_IL bit 0 = 0 / 1                    (unsuspend last, or suspend on its own)
//
// Linux's third leg of icl_override -- USBIN_ICL_OPTIONS, the USB 2.0/3.0 500-vs-900 mA selector --
// is not in the whitelist and is not needed: it only tells the PMIC what to use when the AP is not
// overriding, and bit 0 of USBIN_CMD_ICL_OVERRIDE is exactly what says the AP is. The Step-1 mirror
// reads it (opt=0x03) so a boot can see it was left alone.
//
// Zero IOKit, zero XNU, zero libc, zero allocation, zero global state: every function here is a pure
// transformation of its arguments -- with exactly one read-only exception, daguChargingReadBatteryTemp(),
// which pulls the pack temperature out of the HWMonitor value slot package/Power/battery publishes. That
// is a memory read of one registry slot, not hardware: no lock is taken on this side and nothing blocks.
// It is what lets package/Power/charging/tests drive the whole
// policy -- four CC classes, the SDP 500 mA floor, the 3000 mA hard clamp, both JEITA directions and
// their hysteresis, and an end-to-end run against a fake SPMI device -- without a kernel or a board.
//
// The input side is the arbiter's "obsrvr" window, which is read-only by construction, and the
// output side is the "chnls" window, which only serves a write when the ownership table says this
// EE owns the peripheral (spmi-pmic-arb.c pmic_arb_offset_v5: `write_ee != ee` is -EPERM). The
// kernel half (DaguCharging.cpp) proves both before it passes a plan down; this header is the
// reason a plan can be trusted in the first place.
#ifndef DAGU_CHARGING_CORE_H
#define DAGU_CHARGING_CORE_H

#include "types.h"
/* package/Common/hwmonitor: the battery temperature this core reads (see the temperature node below).
 * A pure C ABI header -- types.h only, no IOKit -- so this core stays host-testable. */
#include "hwmonitor/HWMonitor.h"

// ---------------------------------------------------------------------------------------------
// Limits. Everything the module can ask for is bounded by these, and the encoders clamp to the
// same numbers, so a policy bug cannot become an over-current.

// 3000 mA on both rails: the hard ceiling for this board. The PM8150B parameter table allows more
// (usb_icl 5 A, fcc 8 A), which is exactly why the clamp is here and not left to the register width.
#define DAGU_CHG_ICL_MAX_HARD_MA    3000U
#define DAGU_CHG_FCC_MAX_HARD_MA    3000U
// One LSB of every current register this module writes (qpnp-smb5-dagu.c:112-150).
#define DAGU_CHG_STEP_MA            50U
// 3000 / 50: the largest raw value a plan may carry. Also the sanity bound the executor enforces.
#define DAGU_CHG_RAW_MAX            60U

// Conservative defaults, one row per source class. The SDP row is the one that protects a plain
// 500 mA USB port: classified without a Type-C Rp advertisement, the charger must not pull more than
// the port promised, whatever the policy would prefer.
#define DAGU_CHG_ICL_CC_3P0_MA      2500U
#define DAGU_CHG_FCC_CC_3P0_MA      2500U
#define DAGU_CHG_ICL_CC_1P5_MA      1500U
#define DAGU_CHG_FCC_CC_1P5_MA      2000U
#define DAGU_CHG_ICL_DCP_MA         2000U   // DCP / CDP / HVDCP: a dedicated charger, no Rp class
#define DAGU_CHG_FCC_DCP_MA         2500U
// Pure SDP (and FLOAT, which is an SDP the charger could not classify): constant 500 mA input.
// The FCC row is the one number the policy does not state; 1000 mA keeps the battery current inside
// what a 500 mA input can actually sustain without cycling the input path on every load step.
#define DAGU_CHG_ICL_SDP_MA         500U
#define DAGU_CHG_FCC_SDP_MA         1000U
// Temp not available: never guess a temperature. Both rails drop to the 1.5 A row, which is the same
// conservative ceiling the `cc=1.5A` port gets, so a dead sensor can only cost charge speed.
#define DAGU_CHG_ICL_TEMP_NA_MA     1500U
#define DAGU_CHG_FCC_TEMP_NA_MA     1500U
// SW JEITA reduction band (42..48 C and 0..10 C): both rails at or below this.
#define DAGU_CHG_REDUCED_MA         1000U

// ---------------------------------------------------------------------------------------------
// Register addresses, spelled the way the task and the Step-1 log spell them: peripheral base plus
// the offset smb5-reg.h uses, so 0x1340 is USBIN 0x40 and every address in a plan is unambiguous.

#define DAGU_CHG_REG_USBIN_CMD_IL             0x1340U
#define DAGU_CHG_REG_USBIN_CMD_ICL_OVERRIDE   0x1342U
#define DAGU_CHG_REG_USBIN_CURRENT_LIMIT_CFG  0x1370U
#define DAGU_CHG_REG_CHGR_FAST_CHARGE_CFG     0x1061U

// Read-only: the status and control mirror one cycle reads (ten required, plus two DCDC mirrors that
// are display-only). Listed here, next to the write set, so the asymmetry -- a dozen reads, four
// writes -- is visible in one place.
#define DAGU_CHG_REG_CHGR_STATUS1             0x1006U  // BATTERY_CHARGER_STATUS_1, bits 2:0 stage
#define DAGU_CHG_REG_CHGR_STATUS7             0x100DU  // BATTERY_CHARGER_STATUS_7, bits 5:0 JEITA
#define DAGU_CHG_REG_USBIN_APSD_STATUS        0x1307U  // bit 0 DTC done, bit 1 QC
#define DAGU_CHG_REG_USBIN_APSD_RESULT        0x1308U  // bits 6:0 adapter class
#define DAGU_CHG_REG_USBIN_INT_RT_STS         0x1310U  // bit 4 = VBUS present
#define DAGU_CHG_REG_TYPEC_SNK_STATUS         0x1506U  // bits 3:1 = Rp class

// Bits. The two named ones are the only bits this module ever changes.
#define DAGU_CHG_USBIN_SUSPEND_BIT            0x01U
#define DAGU_CHG_ICL_OVERRIDE_BIT             0x01U
#define DAGU_CHG_USBIN_PLUGIN_BIT             0x10U
#define DAGU_CHG_APSD_DONE_BIT                0x01U
#define DAGU_CHG_APSD_RESULT_MASK             0x7FU
#define DAGU_CHG_CHGR_STAGE_MASK              0x07U
#define DAGU_CHG_CHGR_JEITA_MASK              0x3FU

// APSD_RESULT classes (smb5-reg.h APSD_RESULT_STATUS_REG): one bit per adapter type.
#define DAGU_CHG_APSD_SDP                     0x01U
#define DAGU_CHG_APSD_CDP                     0x04U
#define DAGU_CHG_APSD_DCP                     0x08U
#define DAGU_CHG_APSD_FLOAT                   0x10U
#define DAGU_CHG_APSD_QC2                     0x20U
#define DAGU_CHG_APSD_QC3                     0x40U

// Type-C Rp class, one-hot in TYPE_C_SNK_STATUS bits 3:1. The decoded class is what
// daguChargingSample.ccMode carries: strongest advertisement wins, a shorted/non-compliant Rp
// (bit 0) is not a source this board charges from.
#define DAGU_CHG_SNK_RP_STD                   0x08U  // 500 mA
#define DAGU_CHG_SNK_RP_1P5                   0x04U  // 1.5 A
#define DAGU_CHG_SNK_RP_3P0                   0x02U  // 3.0 A

enum {
    DAGU_CHG_CC_NONE = 0U,  // nothing advertised (or a shorted Rp): treat as SDP
    DAGU_CHG_CC_STD  = 1U,  // 500 mA
    DAGU_CHG_CC_1P5  = 2U,  // 1.5 A
    DAGU_CHG_CC_3P0  = 3U   // 3.0 A
};

// ---------------------------------------------------------------------------------------------
// SW JEITA. All thresholds are 0.1 degC, the unit the fuel gauge reports (DaguFuelSample.tempDeciC),
// so nothing here rounds through a float.
//
//   t <= 0.0 C  or t >= 48.0 C                 suspend (CMD_IL bit 0 = 1)
//   recover only inside [3.0 C .. 45.0 C]      hysteresis: a 47 C pack does not resume, a 3 C one does
//   42.0 C <= t < 48.0 C, or 0.0 < t <= 10.0 C reduce (ICL and FCC <= 1000 mA)
//   10.0 C < t < 42.0 C                         normal: the port's own row
//
// The bands deliberately overlap the recovery window at 42..45 C and 3..10 C: recovering out of a
// suspend lands in the reduce band on the same pass, which is why classify-before-decide is a rule
// and not a convenience.
#define DAGU_CHG_TEMP_SUSPEND_COLD_DECIC   0     // <= 0.0 C
#define DAGU_CHG_TEMP_RECOVER_COLD_DECIC   30    // >= 3.0 C
#define DAGU_CHG_TEMP_REDUCE_COLD_DECIC    100   // <= 10.0 C
#define DAGU_CHG_TEMP_REDUCE_HOT_DECIC     420   // >= 42.0 C
#define DAGU_CHG_TEMP_RECOVER_HOT_DECIC    450   // <= 45.0 C
#define DAGU_CHG_TEMP_SUSPEND_HOT_DECIC    480   // >= 48.0 C
// A reading outside this window is not a temperature; it is a broken sensor or a broken caller. It
// is treated exactly like "no reading", never like a temperature in the normal band.
#define DAGU_CHG_TEMP_PLAUSIBLE_MIN_DECIC  (-500)
#define DAGU_CHG_TEMP_PLAUSIBLE_MAX_DECIC  1500

enum {
    DAGU_CHG_ZONE_UNKNOWN = 0U,  // no trustworthy reading: conservative currents, latch untouched
    DAGU_CHG_ZONE_NORMAL  = 1U,  // 10 < t < 42 C: full policy currents
    DAGU_CHG_ZONE_REDUCED = 2U,  // 42 <= t < 48 C, or 0 < t <= 10 C: both rails <= 1000 mA
    DAGU_CHG_ZONE_SUSPEND = 3U   // t <= 0 C or t >= 48 C (or latched): no charge
};

// A write plan is at most four entries: ICL, override, FCC, unsuspend. A caller passes an array of
// at least this size; daguChargingPlanWrites() refuses to build a partial plan (see below).
#define DAGU_CHG_PLAN_MAX 4U

// Return codes of the executor. Deliberately outside the SPMI range (-5 transaction failed,
// -110 timeout), which the transport passes through unchanged, so a log line can say which layer
// refused without a lookup table.
#define DAGU_CHG_RC_BADARG   (-1000)  // NULL transport/plan, or a plan longer than DAGU_CHG_PLAN_MAX
#define DAGU_CHG_RC_REFUSED  (-1001)  // a write outside the whitelist / illegal value or mask
#define DAGU_CHG_RC_READBACK (-1002)  // the register did not read back what was written

// ---------------------------------------------------------------------------------------------
// The one cycle's worth of register state. Filled by the kernel half from one SPMI observer pass;
// the fake device in tests fills it the same way.

struct DaguChargingSample {
    UINT8  rtSts;       // USBIN 0x1310, bit 4 = VBUS present
    UINT8  apsdStatus;  // USBIN 0x1307, bit 0 = done
    UINT8  apsdResult;  // USBIN 0x1308, bits 6:0
    UINT8  snkStatus;   // TYPEC 0x1506, Rp class
    UINT8  chgrStatus1; // CHGR 0x1006, bits 2:0 = stage
    UINT8  chgrStatus7; // CHGR 0x100D, bits 5:0 = the PMIC's own JEITA field
    UINT8  iclCfg;      // USBIN 0x1370 (raw)
    UINT8  fccCfg;      // CHGR 0x1061 (raw)
    UINT8  cmdIl;       // USBIN 0x1340 (raw)
    UINT8  iclOverride; // USBIN 0x1342 (raw)
};

// Caller-side knobs for one decision: the boot-arg/console enable, the operator's temporary ceiling
// (0 = none) and the temperature the sensor hook answered.
struct DaguChargingConfig {
    BOOL   enabled;    // chg.en, and dagu-chg at boot: false means "suspend the input"
    UINT32 userCapMa;  // chg.limit <mA>; 0 = no cap. Still limited by the hard clamp and the port
    INT32  tempDeciC;  // 0.1 degC
    BOOL   tempValid;  // false = no reading; config->tempDeciC is then ignored
};

// The decision carries the hysteresis latch, so it must survive between cycles -- but it is plain
// state, not a resource: daguChargingStateReset() is the whole lifetime story.
struct DaguChargingState {
    BOOL suspended;  // SW JEITA suspend latch (or "chg.en=0"): only the recovery window clears it
};

// What one cycle decided. iclRaw/fccRaw are the exact bytes a plan will carry; iclMa/fccMa are the
// same bytes converted back, so the console never prints a number the register does not hold.
struct DaguChargingTarget {
    BOOL   apply;    // false = no cable / nothing to write
    BOOL   suspend;  // true = CMD_IL bit 0 must be 1
    UINT8  zone;     // DAGU_CHG_ZONE_*
    UINT8  ccMode;   // DAGU_CHG_CC_*
    UINT8  apsd;     // APSD_RESULT, gated on the done bit (0 when the gate is closed)
    UINT16 iclMa;
    UINT16 fccMa;
    UINT8  iclRaw;
    UINT8  fccRaw;
    const CHAR8 *why;  // static string naming the row/refusal, for logs and `chg.status`
};

struct DaguChargingWrite {
    UINT16 addr;
    UINT8  value;
    UINT8  mask;  // 0xFF = whole byte; otherwise read-modify-write of exactly these bits
};

struct DaguChargingCounters {
    UINT32 writes;     // writes that passed their readback
    UINT32 skipped;    // masked writes whose result was already what was asked for
    UINT32 refused;    // plan entries the whitelist/legal-value gate rejected
    UINT32 mismatches; // writes whose readback differed
    UINT32 ioErrors;   // transport failures (the transport's own rc is returned)
};

// The device access the executor needs. Kept as a function table so the kernel half can bind it to
// SPMI observer/chnls channels and the host test can bind it to a fake register file -- the executor
// is the same code in both, which is the point of the exercise.
struct DaguChargingTransport {
    INT32 (*read)(VOID *ctx, UINT16 addr, UINT8 *value);
    INT32 (*write)(VOID *ctx, UINT16 addr, UINT8 value);
    VOID *ctx;
};

// ---------------------------------------------------------------------------------------------
// Encoding: one LSB is 50 mA, always rounded down, always inside [0, 3000].

static inline UINT8 daguChargingMaToRaw(UINT16 ma)
{
    if (ma >= DAGU_CHG_ICL_MAX_HARD_MA) {
        return (UINT8)DAGU_CHG_RAW_MAX;  // 3000 mA and everything above it
    }
    const UINT32 raw = (UINT32)ma / DAGU_CHG_STEP_MA;  // floor: never ask for more than requested
    return (UINT8)(raw > DAGU_CHG_RAW_MAX ? DAGU_CHG_RAW_MAX : raw);
}

static inline UINT16 daguChargingRawToMa(UINT8 raw)
{
    const UINT32 value = (UINT32)raw * DAGU_CHG_STEP_MA;
    return (UINT16)(value > DAGU_CHG_ICL_MAX_HARD_MA ? DAGU_CHG_ICL_MAX_HARD_MA : value);
}

// ---------------------------------------------------------------------------------------------
// The write gate. Two levels on purpose:
//
//   daguChargingIsWritable()  address only -- the four registers above, nothing else. This is the
//                             predicate a reviewer (and the host test) checks against the red-line
//                             list, so it must stay a closed set.
//   daguChargingWriteLegal()  address + value + mask. A plan entry for a whitelisted register can
//                             still be wrong (a current above 60 LSB, a bit register written with
//                             mask 0xFF). The executor uses this one, so a hand-built plan cannot
//                             bypass the clamp.

static inline BOOL daguChargingIsWritable(UINT16 addr)
{
    return addr == DAGU_CHG_REG_USBIN_CMD_IL ||
           addr == DAGU_CHG_REG_USBIN_CMD_ICL_OVERRIDE ||
           addr == DAGU_CHG_REG_USBIN_CURRENT_LIMIT_CFG ||
           addr == DAGU_CHG_REG_CHGR_FAST_CHARGE_CFG;
}

static inline BOOL daguChargingWriteLegal(UINT16 addr, UINT8 value, UINT8 mask)
{
    switch (addr) {
    case DAGU_CHG_REG_USBIN_CMD_IL:
    case DAGU_CHG_REG_USBIN_CMD_ICL_OVERRIDE:
        // Bit registers: only bit 0 exists, so neither the mask nor the value may name another bit,
        // and a value outside its own mask would be silently dropped by the read-modify-write.
        return (mask & (UINT8)~DAGU_CHG_USBIN_SUSPEND_BIT) == 0u &&
               (value & (UINT8)~mask) == 0u &&
               (value & (UINT8)~DAGU_CHG_USBIN_SUSPEND_BIT) == 0u;
    case DAGU_CHG_REG_USBIN_CURRENT_LIMIT_CFG:
    case DAGU_CHG_REG_CHGR_FAST_CHARGE_CFG:
        // Whole-byte current registers: no masked write, and never above the hard clamp.
        return mask == 0xFFu && value <= (UINT8)DAGU_CHG_RAW_MAX;
    default:
        return false;
    }
}

// ---------------------------------------------------------------------------------------------
// Small name helpers, so a log line and a test failure say the same words.

static inline const CHAR8 *daguChargingZoneName(UINT8 zone)
{
    switch (zone) {
    case DAGU_CHG_ZONE_NORMAL:  return "normal";
    case DAGU_CHG_ZONE_REDUCED: return "reduced";
    case DAGU_CHG_ZONE_SUSPEND: return "suspend";
    default:                    return "unknown";
    }
}

static inline const CHAR8 *daguChargingCcName(UINT8 ccMode)
{
    switch (ccMode) {
    case DAGU_CHG_CC_3P0: return "3.0A";
    case DAGU_CHG_CC_1P5: return "1.5A";
    case DAGU_CHG_CC_STD: return "std";
    default:              return "none";
    }
}

// The decoded Rp class of one TYPE_C_SNK_STATUS byte. More than one Rp bit set is not a real cable;
// the strongest advertisement wins, because that is the one the port is claiming to sustain.
static inline UINT8 daguChargingCcClass(UINT8 snkStatus)
{
    if ((snkStatus & DAGU_CHG_SNK_RP_3P0) != 0u) {
        return (UINT8)DAGU_CHG_CC_3P0;
    }
    if ((snkStatus & DAGU_CHG_SNK_RP_1P5) != 0u) {
        return (UINT8)DAGU_CHG_CC_1P5;
    }
    if ((snkStatus & DAGU_CHG_SNK_RP_STD) != 0u) {
        return (UINT8)DAGU_CHG_CC_STD;
    }
    return (UINT8)DAGU_CHG_CC_NONE;
}

// The APSD result, gated on its own done bit: the register keeps the previous adapter's class until
// APSD re-runs after a plugin, so an ungated read would classify a new cable as the old charger.
static inline UINT8 daguChargingApsdClass(const struct DaguChargingSample *sample)
{
    if (sample == NULL || (sample->apsdStatus & DAGU_CHG_APSD_DONE_BIT) == 0u) {
        return 0u;
    }
    return (UINT8)(sample->apsdResult & DAGU_CHG_APSD_RESULT_MASK);
}

static inline BOOL daguChargingTempPlausible(INT32 tempDeciC)
{
    return tempDeciC >= DAGU_CHG_TEMP_PLAUSIBLE_MIN_DECIC &&
           tempDeciC <= DAGU_CHG_TEMP_PLAUSIBLE_MAX_DECIC;
}

// ---------------------------------------------------------------------------------------------
// The battery temperature: one HWMonitor value slot, read with a freshness window.
//
// It used to be a weak import of package/Sensors' dagu_sensor_get_battery_temp_dc(). That made the
// charger's software JEITA depend on the sensor hub's poll thread (and on the hub's snapshot lock), which
// is exactly the coupling the package/Power/battery split removes. The authority is now the slot the
// battery stack publishes from its own 2 s collection round:
//
//   power.battery.temp_deci_c   0.1 degC  I64  BASIC  group `power`
//
// and this side only accepts one answer: HW_MON_OK. HW_MON_ESTALE (the slot is older than the window
// below, or the gauge failed and the hub invalidated it) and HW_MON_ENOENT (no battery stack in this
// build) are both "no temperature": the caller then uses the temp-na row (both rails 1500 mA) instead of
// guessing. That is the whole safety argument -- a stale or absent reading can only cost charge speed, it
// can never walk past the 0 C / 48 C suspend lines.
//
// 10 s = five collection rounds of the battery hub. Short enough that a dead gauge stops steering the
// charger within one thermal time constant, long enough that one missed I2C pass does not trip JEITA.
#define DAGU_CHG_TEMP_NODE "power.battery.temp_deci_c"
#define DAGU_CHG_TEMP_MAX_AGE_MS 10000U

// True only when a *fresh* and plausible temperature was read. `maxAgeMs` is a parameter rather than the
// constant alone so the host test can drive the real registry's clock across the window boundary without
// sleeping for ten seconds; production always passes DAGU_CHG_TEMP_MAX_AGE_MS.
static inline BOOL daguChargingReadBatteryTemp(INT32 *outDeciC, UINT64 maxAgeMs)
{
    if (outDeciC == NULL) {
        return false;
    }
    INT64 value = 0;
    if (hw_mon_read_i64_fresh(DAGU_CHG_TEMP_NODE, maxAgeMs, &value, NULL) != HW_MON_OK) {
        return false;
    }
    if (!daguChargingTempPlausible((INT32)value)) {
        return false;
    }
    *outDeciC = (INT32)value;
    return true;
}

// ---------------------------------------------------------------------------------------------
// Classification with hysteresis.

static inline VOID daguChargingStateReset(struct DaguChargingState *state)
{
    if (state != NULL) {
        state->suspended = false;
    }
}

// Classify one reading and update the latch. A missing/implausible reading answers UNKNOWN and
// leaves the latch exactly as it was: "no data" must never be able to *release* a suspend, and it
// must never latch one either.
static inline UINT8 daguChargingClassifyTemp(struct DaguChargingState *state, INT32 tempDeciC,
                                             BOOL tempValid)
{
    if (state == NULL || !tempValid || !daguChargingTempPlausible(tempDeciC)) {
        return (UINT8)DAGU_CHG_ZONE_UNKNOWN;
    }

    if (state->suspended) {
        // Recovery is the narrow window only: 3.0 .. 45.0 C inclusive. Anything else keeps the
        // charge suspended, which is what makes 47 C -> 46 C not a resume.
        if (tempDeciC >= DAGU_CHG_TEMP_RECOVER_COLD_DECIC &&
            tempDeciC <= DAGU_CHG_TEMP_RECOVER_HOT_DECIC) {
            state->suspended = false;
        } else {
            return (UINT8)DAGU_CHG_ZONE_SUSPEND;
        }
    } else if (tempDeciC <= DAGU_CHG_TEMP_SUSPEND_COLD_DECIC ||
               tempDeciC >= DAGU_CHG_TEMP_SUSPEND_HOT_DECIC) {
        state->suspended = true;
        return (UINT8)DAGU_CHG_ZONE_SUSPEND;
    }

    // Not suspended: the reduce bands, edges included (42.0 / 10.0 are both "reduce").
    if (tempDeciC >= DAGU_CHG_TEMP_REDUCE_HOT_DECIC || tempDeciC <= DAGU_CHG_TEMP_REDUCE_COLD_DECIC) {
        return (UINT8)DAGU_CHG_ZONE_REDUCED;
    }
    return (UINT8)DAGU_CHG_ZONE_NORMAL;
}

// ---------------------------------------------------------------------------------------------
// The policy.

// One port's row: the CC class first (what the cable/port advertises), then the APSD class (what the
// charger negotiated). A 3.0 A Rp outranks an SDP APSD result -- the v59 Mac port is exactly that
// case (Rp 3.0 A, APSD SDP) and running it at 500 mA is the bug this module exists to fix. A port
// with no Rp class and only an SDP/FLOAT result gets the constant 500 mA row, which is the only
// value that is safe for an unclassified 500 mA port.
static inline VOID daguChargingPortRow(UINT8 ccMode, UINT8 apsd, UINT16 *iclMa, UINT16 *fccMa,
                                       const CHAR8 **why)
{
    if (ccMode == DAGU_CHG_CC_3P0) {
        *iclMa = (UINT16)DAGU_CHG_ICL_CC_3P0_MA;
        *fccMa = (UINT16)DAGU_CHG_FCC_CC_3P0_MA;
        *why = "cc-3.0a";
        return;
    }
    if (ccMode == DAGU_CHG_CC_1P5) {
        *iclMa = (UINT16)DAGU_CHG_ICL_CC_1P5_MA;
        *fccMa = (UINT16)DAGU_CHG_FCC_CC_1P5_MA;
        *why = "cc-1.5a";
        return;
    }
    if ((apsd & (DAGU_CHG_APSD_DCP | DAGU_CHG_APSD_CDP | DAGU_CHG_APSD_QC2 | DAGU_CHG_APSD_QC3)) != 0u) {
        *iclMa = (UINT16)DAGU_CHG_ICL_DCP_MA;
        *fccMa = (UINT16)DAGU_CHG_FCC_DCP_MA;
        *why = "dcp";
        return;
    }
    // SDP, FLOAT, no APSD result, or no Rp class at all.
    *iclMa = (UINT16)DAGU_CHG_ICL_SDP_MA;
    *fccMa = (UINT16)DAGU_CHG_FCC_SDP_MA;
    *why = "sdp-500ma";
}

// The whole decision for one cycle. `state` carries the JEITA latch in and out; nothing else is
// remembered, so two identical calls with identical inputs answer identically.
static inline VOID daguChargingComputeTarget(const struct DaguChargingSample *sample,
                                             const struct DaguChargingConfig *config,
                                             struct DaguChargingState *state,
                                             struct DaguChargingTarget *out)
{
    if (out == NULL) {
        return;
    }

    const struct DaguChargingTarget none = {};
    *out = none;
    if (sample == NULL || config == NULL) {
        out->why = "no-input";
        return;
    }

    // The classification runs first and unconditionally: `chg.status` reports the zone even with the
    // cable out, and the latch has to move on the same edges whether or not anything gets written.
    out->zone = daguChargingClassifyTemp(state, config->tempDeciC, config->tempValid);
    out->ccMode = daguChargingCcClass(sample->snkStatus);
    out->apsd = daguChargingApsdClass(sample);

    if ((sample->rtSts & DAGU_CHG_USBIN_PLUGIN_BIT) == 0u) {
        // No VBUS: there is no input path to configure, and writing currents "for later" would arm a
        // value nobody validated against the next cable. Nothing to apply.
        out->apply = false;
        out->why = "no-vbus";
        return;
    }

    out->apply = true;

    if (!config->enabled) {
        // chg.en 0: stop charging, which for this charger means gate the input path.
        out->suspend = true;
        out->why = "chg.en=0";
        return;
    }

    // The latch is authoritative on its own: a latched suspend must survive a cycle whose temperature
    // reading was lost, otherwise a dying sensor would silently resume charging on a pack that was
    // too hot to charge. classify answers UNKNOWN in that case by design (it leaves the latch alone),
    // so the latch -- not the zone -- is what decides a suspend here.
    if (out->zone == (UINT8)DAGU_CHG_ZONE_SUSPEND || (state != NULL && state->suspended)) {
        out->suspend = true;
        out->why = "jeita-suspend";
        return;
    }

    UINT16 iclMa = 0u;
    UINT16 fccMa = 0u;
    const CHAR8 *why = "unknown";
    daguChargingPortRow(out->ccMode, out->apsd, &iclMa, &fccMa, &why);

    if (out->zone == (UINT8)DAGU_CHG_ZONE_UNKNOWN) {
        // No trustworthy temperature is not "cold": it is "unknown", and the answer to unknown is the
        // conservative 1.5 A row rather than a suspend (the pack may well be at 25 C and the sensor
        // is what failed -- refusing to charge would be a worse outcome than charging slowly).
        iclMa = (UINT16)DAGU_CHG_ICL_TEMP_NA_MA;
        fccMa = (UINT16)DAGU_CHG_FCC_TEMP_NA_MA;
        why = "temp-na";
    } else if (out->zone == (UINT8)DAGU_CHG_ZONE_REDUCED) {
        if (iclMa > DAGU_CHG_REDUCED_MA) {
            iclMa = (UINT16)DAGU_CHG_REDUCED_MA;
        }
        if (fccMa > DAGU_CHG_REDUCED_MA) {
            fccMa = (UINT16)DAGU_CHG_REDUCED_MA;
        }
        why = "jeita-reduced";
    }

    // The operator's temporary ceiling, still inside the hard clamp and the port's own row: it can
    // only ever lower what the policy chose.
    if (config->userCapMa != 0u) {
        const UINT32 cap = config->userCapMa > DAGU_CHG_ICL_MAX_HARD_MA ? DAGU_CHG_ICL_MAX_HARD_MA
                                                                       : config->userCapMa;
        if ((UINT32)iclMa > cap) {
            iclMa = (UINT16)cap;
        }
        if ((UINT32)fccMa > cap) {
            fccMa = (UINT16)cap;
        }
        why = "user-cap";
    }

    // The hard clamp, stated once more where the value is finally encoded: this is the last line of
    // defence and it must not depend on any row above being correct.
    if (iclMa > DAGU_CHG_ICL_MAX_HARD_MA) {
        iclMa = (UINT16)DAGU_CHG_ICL_MAX_HARD_MA;
    }
    if (fccMa > DAGU_CHG_FCC_MAX_HARD_MA) {
        fccMa = (UINT16)DAGU_CHG_FCC_MAX_HARD_MA;
    }

    out->iclRaw = daguChargingMaToRaw(iclMa);
    out->fccRaw = daguChargingMaToRaw(fccMa);
    out->iclMa = daguChargingRawToMa(out->iclRaw);
    out->fccMa = daguChargingRawToMa(out->fccRaw);
    out->why = why;
}

// ---------------------------------------------------------------------------------------------
// The plan.

static inline VOID daguChargingPush(struct DaguChargingWrite *plan, UINTN *count, UINT16 addr,
                                    UINT8 value, UINT8 mask)
{
    plan[*count].addr = addr;
    plan[*count].value = value;
    plan[*count].mask = mask;
    (*count)++;
}

// Turn a target plus the raw bytes we just read into the ordered writes that reach it.
//
//   suspend   one write: USBIN_CMD_IL bit 0 = 1
//   charge    ICL -> ICL_OVERRIDE -> FCC -> unsuspend (Linux's order; unsuspend is last so the input
//             path never opens on a limit that has not been programmed yet)
//
// A step is skipped when the register already holds the value (that is what keeps a 1 Hz cycle from
// writing four registers a second) unless `force` is set, which is what `chg.apply` uses to repair a
// PMIC that something else reprogrammed.
//
// A partial plan is never returned: if `capacity` cannot hold a whole plan this answers 0 rather than
// half of one, because a plan that programs a current but never clears suspend is a charger that
// silently stops charging.
static inline UINTN daguChargingPlanWrites(const struct DaguChargingSample *sample,
                                           const struct DaguChargingTarget *target, BOOL force,
                                           struct DaguChargingWrite *plan, UINTN capacity)
{
    if (sample == NULL || target == NULL || plan == NULL || capacity < (UINTN)DAGU_CHG_PLAN_MAX) {
        return 0u;
    }
    if (!target->apply) {
        return 0u;
    }

    UINTN count = 0u;

    if (target->suspend) {
        if (force || (sample->cmdIl & DAGU_CHG_USBIN_SUSPEND_BIT) == 0u) {
            daguChargingPush(plan, &count, DAGU_CHG_REG_USBIN_CMD_IL, DAGU_CHG_USBIN_SUSPEND_BIT,
                             DAGU_CHG_USBIN_SUSPEND_BIT);
        }
        return count;
    }

    if (force || sample->iclCfg != target->iclRaw) {
        daguChargingPush(plan, &count, DAGU_CHG_REG_USBIN_CURRENT_LIMIT_CFG, target->iclRaw, 0xFFu);
    }
    if (force || (sample->iclOverride & DAGU_CHG_ICL_OVERRIDE_BIT) == 0u) {
        daguChargingPush(plan, &count, DAGU_CHG_REG_USBIN_CMD_ICL_OVERRIDE, DAGU_CHG_ICL_OVERRIDE_BIT,
                         DAGU_CHG_ICL_OVERRIDE_BIT);
    }
    if (force || sample->fccCfg != target->fccRaw) {
        daguChargingPush(plan, &count, DAGU_CHG_REG_CHGR_FAST_CHARGE_CFG, target->fccRaw, 0xFFu);
    }
    if (force || (sample->cmdIl & DAGU_CHG_USBIN_SUSPEND_BIT) != 0u) {
        daguChargingPush(plan, &count, DAGU_CHG_REG_USBIN_CMD_IL, 0u, DAGU_CHG_USBIN_SUSPEND_BIT);
    }
    return count;
}

// ---------------------------------------------------------------------------------------------
// The executor: the only code in the module that calls a write, and it will not call one for an
// address that is not in the whitelist, for a value outside the register's range, or for a masked
// write whose result is already in place. After every write it reads the register back: a PMIC that
// silently ignored a command must not be reported as configured.

static inline INT32 daguChargingExecutePlan(const struct DaguChargingTransport *io,
                                            const struct DaguChargingWrite *plan, UINTN count,
                                            struct DaguChargingCounters *counters)
{
    if (io == NULL || io->read == NULL || io->write == NULL || plan == NULL) {
        return DAGU_CHG_RC_BADARG;
    }
    if (count > (UINTN)DAGU_CHG_PLAN_MAX) {
        // Refuse rather than truncate: a truncated plan is a plan that stops halfway through a
        // register sequence whose order is the safety property.
        return DAGU_CHG_RC_BADARG;
    }

    for (UINTN i = 0u; i < count; i++) {
        const struct DaguChargingWrite *write = &plan[i];

        if (!daguChargingWriteLegal(write->addr, write->value, write->mask)) {
            if (counters != NULL) {
                counters->refused++;
            }
            return DAGU_CHG_RC_REFUSED;
        }

        UINT8 value = write->value;
        if (write->mask != 0xFFu) {
            UINT8 before = 0u;
            const INT32 rc = io->read(io->ctx, write->addr, &before);
            if (rc != 0) {
                if (counters != NULL) {
                    counters->ioErrors++;
                }
                return rc;
            }
            value = (UINT8)((before & (UINT8)~write->mask) | (write->value & write->mask));
            if (value == before) {
                if (counters != NULL) {
                    counters->skipped++;
                }
                continue;
            }
        }

        INT32 rc = io->write(io->ctx, write->addr, value);
        if (rc != 0) {
            if (counters != NULL) {
                counters->ioErrors++;
            }
            return rc;
        }

        UINT8 after = 0u;
        rc = io->read(io->ctx, write->addr, &after);
        if (rc != 0) {
            if (counters != NULL) {
                counters->ioErrors++;
            }
            return rc;
        }
        if ((UINT8)(after & write->mask) != (UINT8)(value & write->mask)) {
            if (counters != NULL) {
                counters->mismatches++;
            }
            return DAGU_CHG_RC_READBACK;
        }
        if (counters != NULL) {
            counters->writes++;
        }
    }
    return 0;
}

#endif /* DAGU_CHARGING_CORE_H */

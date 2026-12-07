/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* qpnp-smb5 (PM8150B) charger state for dagu (Xiaomi Pad 5 Pro 12.4, SM8250-AC "kona", iPadOS
 * 17.7.11-21H461): the register map and the pure decode. No IOKit, no MMIO here -- DaguPmicPower.cpp
 * maps the three SPMI windows this header describes and a host test can drive dagu_smb5_decode()
 * without a device.
 *
 * Where the charger state lives (all read-only, SPMI observer channels):
 *
 *   PM8150B is SID 2 of the PMIC arbiter, and smb5 is three peripherals inside it: CHGR at 0x1000,
 *   DCDC at 0x1100, USBIN at 0x1300. The v5 arbiter addresses a peripheral by PPID, which is a
 *   compaction of that address:
 *
 *       PPID = (SID << 8) | (peripheral_address >> 8)
 *   0x210 = (2 << 8) | (0x1000 >> 8)    CHGR
 *   0x211 = (2 << 8) | (0x1100 >> 8)    DCDC
 *   0x213 = (2 << 8) | (0x1300 >> 8)    USBIN
 *
 *   The decodes below follow qcom's qpnp-smb5 (drivers/power/supply/qcom/smb5-lib.c and
 *   pm8150b_charger.c): BATTERY_CHARGER_STATUS_1 bits 2:0 are the charging stage, USBIN's
 *   INT_RT_STS bit 4 is the plugin line, DCDC's POWER_PATH_STATUS says which input the buck is
 *   running from, and APSD_STATUS/RESULT/QC_CHANGE_STATUS describe the adapter that woke the
 *   plugin interrupt.
 *
 * The arbiter constants are repeated here on purpose: this module must not depend on
 * package/Buttons (a different product, and an archive that may not be linked in at all), and the
 * two files are the only users of the constants, so a shared header would cost more than it saves.
 * DaguButtonsCore.h documents the same v5 layout from the PON/GPIO side. */
#ifndef DAGU_PMIC_POWER_CORE_H
#define DAGU_PMIC_POWER_CORE_H

#include "types.h"
#include "DaguSensorTypes.h"

/* ---- SPMI PMIC arbiter v5 (spmi-pmic-arb.c: PMIC_ARB_VERSION_V5_MIN, pmic_arb_offset_v5) ---- */
/* "core": version, APID count and the PPID->APID table (kona.dtsi:2901-2907 reg[0]). */
#define DAGU_SMB5_SPMI_CORE             0x0C440000ULL
#define DAGU_SMB5_SPMI_CORE_BYTES       0x1100ULL
/* "cnfg": the per-APID ownership table at 0x700 + 4*apid (reg[4]). Optional -- it only decides
 * which of several APIDs for one PPID this execution environment may read. */
#define DAGU_SMB5_SPMI_CNFG             0x0C40A000ULL
#define DAGU_SMB5_SPMI_CNFG_BYTES       0x1000ULL
/* "obsrvr": one 0x80-byte read-only observer channel per APID, per EE (reg[2]). */
#define DAGU_SMB5_SPMI_OBSRVR           0x0E600000ULL
#define DAGU_SMB5_SPMI_OBSRVR_BYTES     0x100000ULL
/* The AP the kernel runs as; Linux/Android bind the charger to EE 0 as well. */
#define DAGU_SMB5_EE                    0U
/* PPID -> APID table inside "core": PMIC_ARB_REG_CHNLn, 0x900 + 4*n. */
#define DAGU_SMB5_APID_MAP              0x900U
/* PMIC_ARB_MAX_PERIPHS, and the mask of the APID count word at core+0x4. */
#define DAGU_SMB5_MAX_APIDS             512U
#define DAGU_SMB5_APID_COUNT_MASK       0x7FFU
/* Entry layout: PPID in bits 19:8, so the compare is (entry >> 8) & 0xFFF. */
#define DAGU_SMB5_PPID_SHIFT            8U
#define DAGU_SMB5_PPID_MASK             0xFFFU
/* obsrvr offset of one observer channel: 0x10000 * ee + 0x80 * apid. */
#define DAGU_SMB5_OBS_STRIDE            0x80U
#define DAGU_SMB5_OBS_EE_BASE           0x10000U
/* Ownership table: SPMI_OWNERSHIP_TABLE_REG(n) = 0x700 + 4*n, low 3 bits = owning EE. */
#define DAGU_SMB5_OWNERSHIP_MAP         0x700U
#define DAGU_SMB5_OWNERSHIP_EE_MASK     0x7U
/* Short spellings of the same windows, for the bring-up notes and the host test. */
#define DAGU_SMB5_CORE                  DAGU_SMB5_SPMI_CORE
#define DAGU_SMB5_CNFG                  DAGU_SMB5_SPMI_CNFG
#define DAGU_SMB5_OBSRVR                DAGU_SMB5_SPMI_OBSRVR
/* PMIC_ARB_VERSION lives at core+0x00 and must be in [V5_MIN, V6_MIN): the observer channel
 * layout and the 27-bit command below only hold for v5. */
#define DAGU_SMB5_SPMI_VERSION          0x00U
#define DAGU_SMB5_SPMI_VERSION_V5_MIN   0x50000000U
#define DAGU_SMB5_SPMI_VERSION_V6_MIN   0x70000000U
#define DAGU_SMB5_SPMI_APID_COUNT       0x04U

/* ---- one observer channel (pmic_arb_offset_v5 + PMIC_ARB_*) ---- */
#define DAGU_SMB5_SPMI_CMD              0x00U
#define DAGU_SMB5_SPMI_STATUS           0x08U
#define DAGU_SMB5_SPMI_RDATA0           0x18U
/* fmt_cmd_v2 with opcode PMIC_ARB_OP_EXT_READL (1) and byte count 0: (1 << 27) | (addr << 4). */
#define DAGU_SMB5_SPMI_CMD_EXT_READL    (1U << 27)
#define DAGU_SMB5_SPMI_CMD_ADDR_SHIFT   4U
/* PMIC_ARB_STATUS_DONE = bit 0; FAILURE|DENIED|DROPPED = bits 1..3, any of which means no data. */
#define DAGU_SMB5_SPMI_STS_DONE         (1U << 0)
#define DAGU_SMB5_SPMI_STS_ERR          0xEU
/* PMIC_ARB_TIMEOUT_US: one poll per microsecond, a thousand tries (1 ms per byte). */
#define DAGU_SMB5_SPMI_MAX_POLLS        1000U

/* ---- PM8150B (SID 2) peripherals, as PPIDs ---- */
#define DAGU_SMB5_SID                   2U
#define DAGU_SMB5_CHGR_PPID             0x210U  /* SID 2, peripheral 0x1000 */
#define DAGU_SMB5_DCDC_PPID             0x211U  /* SID 2, peripheral 0x1100 */
#define DAGU_SMB5_USBIN_PPID            0x213U  /* SID 2, peripheral 0x1300 */

/* ---- CHGR (ppid 0x210) registers ---- */
/* BATTERY_CHARGER_STATUS_1 (smb5-lib.c::smblib_get_charge_param): bits 2:0 = stage. */
#define DAGU_SMB5_CHGR_STATUS1          0x06U
/* BATTERY_CHARGER_STATUS_2: bit 1 = BATTERY_CHARGER_STATUS_2_OVER_VOLTAGE. */
#define DAGU_SMB5_CHGR_STATUS2          0x07U
/* BATTERY_CHARGER_STATUS_7: JEITA temperature and the fault flags the decode reads. */
#define DAGU_SMB5_CHGR_STATUS7          0x0DU

/* ---- DCDC (ppid 0x211) registers ---- */
/* POWER_PATH_STATUS: which input the buck runs from, and whether USBIN is suspended. */
#define DAGU_SMB5_DCDC_POWER_PATH       0x0BU

/* ---- USBIN (ppid 0x213) registers ---- */
/* INT_RT_STS: bit 4 = USBIN_PLUGIN_RT_STS, set while VBUS is present. */
#define DAGU_SMB5_USBIN_INT_RT_STS      0x10U
/* APSD_STATUS: bit 0 = DTC_STATUS_DONE, bit 1 = QC_CHANGE_STATUS, both before the result is real. */
#define DAGU_SMB5_USBIN_APSD_STATUS     0x07U
/* APSD_RESULT: bits 6:0 = APSD_RESULT_STATUS. */
#define DAGU_SMB5_USBIN_APSD_RESULT     0x08U
/* QC_CHANGE_STATUS: quick-charge class, only meaningful once APSD reported QC. */
#define DAGU_SMB5_USBIN_QC_STATUS       0x09U

/* ---- bit fields of the bytes above ---- */
#define DAGU_SMB5_CHGR_STAGE_MASK       0x07U
#define DAGU_SMB5_CHGR_INHIBIT          0U  /* charger inhibited: full or offline */
#define DAGU_SMB5_CHGR_TRICKLE          1U
#define DAGU_SMB5_CHGR_PRE              2U
#define DAGU_SMB5_CHGR_FULLON           3U
#define DAGU_SMB5_CHGR_TAPER            4U
#define DAGU_SMB5_CHGR_TERMINATE        5U  /* charge done: full */
#define DAGU_SMB5_CHGR_PAUSE            6U
#define DAGU_SMB5_CHGR_DISABLE          7U
/* STATUS_2 bit 1 = over-voltage on the battery; STATUS_7 bits 3:0 = JEITA/fault flags. */
#define DAGU_SMB5_CHGR_STATUS2_OV       (1U << 1)
#define DAGU_SMB5_CHGR_STATUS7_FAULT    0x0FU
/* STATUS_7 bits 5:0 = JEITA temperature (pm8150b's FV/PWM thresholds index this). */
#define DAGU_SMB5_CHGR_JEITA_MASK       0x3FU
/* POWER_PATH_STATUS bits. */
#define DAGU_SMB5_PP_USBIN_SUSPEND      (1U << 6)
#define DAGU_SMB5_PP_USE_USBIN          (1U << 4)
#define DAGU_SMB5_PP_USE_DCIN           (1U << 3)
/* USBIN INT_RT_STS bit 4 = plug-in (1 while VBUS is present). */
#define DAGU_SMB5_USBIN_PLUGIN          (1U << 4)
/* APSD_STATUS bits, and the width of the result field. */
#define DAGU_SMB5_APSD_DONE             (1U << 0)
#define DAGU_SMB5_APSD_QC               (1U << 1)
#define DAGU_SMB5_APSD_RESULT_MASK      0x7FU

/* The eight bytes one poll reads, in the order the decode wants them: the three charger status
 * registers, the DCDC power path, and the four USBIN registers. */
struct DaguSmb5Raw {
    UINT8 chgrStatus1;   /* CHGR 0x06, bits 2:0 = stage */
    UINT8 chgrStatus2;   /* CHGR 0x07, bit 1 = over-voltage */
    UINT8 chgrStatus7;   /* CHGR 0x0D, bits 5:0 JEITA, bits 3:0 fault */
    UINT8 powerPath;     /* DCDC 0x0B POWER_PATH_STATUS */
    UINT8 usbinRtSts;    /* USBIN 0x10, bit 4 = plug-in */
    UINT8 apsdStatus;    /* USBIN 0x07, bit 0 = done, bit 1 = QC */
    UINT8 apsdResult;    /* USBIN 0x08, bits 6:0 */
    UINT8 qcStatus;      /* USBIN 0x09 */
};

/* The whole charger decision, in one place so the host test and the device run the same code.
 *
 * A charger is "charging" only while VBUS is present and the stage is one of trickle/pre/fullon/
 * taper: stage alone is meaningless with the cable out (smb5 parks in INHIBIT). "Full" is the same
 * condition on the two stages that mean finished -- INHIBIT with the cable in, and TERMINATE --
 * which is exactly what a 100% battery reads. A fault is either status-2 over-voltage or any bit in
 * status-7's flag nibble, and it does not clear the stage: iOS still shows the percentage.
 *
 * APSD and QC are gated on their own done bits: the result register holds the previous adapter's
 * value until the charger has re-run APSD after a plugin, so an ungated read would report a stale
 * adapter class on every boot. */
static inline VOID dagu_smb5_decode(const struct DaguSmb5Raw *raw, struct DaguPmicSample *out)
{
    if (raw == NULL || out == NULL) {
        return;
    }

    const UINT8 stage = (UINT8)(raw->chgrStatus1 & DAGU_SMB5_CHGR_STAGE_MASK);
    const BOOL plugged = (raw->usbinRtSts & DAGU_SMB5_USBIN_PLUGIN) != 0u;

    out->valid        = 1;
    out->usbinPresent = plugged;
    out->isCharging   = plugged && stage >= DAGU_SMB5_CHGR_TRICKLE && stage <= DAGU_SMB5_CHGR_TAPER;
    out->isFull       = plugged && (stage == DAGU_SMB5_CHGR_INHIBIT || stage == DAGU_SMB5_CHGR_TERMINATE);
    out->hasFault     = ((raw->chgrStatus2 & DAGU_SMB5_CHGR_STATUS2_OV) != 0u) ||
                        ((raw->chgrStatus7 & DAGU_SMB5_CHGR_STATUS7_FAULT) != 0u);

    /* Decoded state first, then the raw bytes that explain it: the hub publishes the former and the
     * monitor HUD/debug line prints the latter. */
    out->chgrStatus  = stage;
    out->apsdStatus  = raw->apsdStatus;
    out->apsdResult  = ((raw->apsdStatus & DAGU_SMB5_APSD_DONE) != 0u)
                           ? (UINT8)(raw->apsdResult & DAGU_SMB5_APSD_RESULT_MASK)
                           : 0u;
    out->qcStatus    = ((raw->apsdStatus & 3u) == 3u) ? raw->qcStatus : 0u;
    out->powerPath   = raw->powerPath;
    out->chgrFault   = raw->chgrStatus2;
    out->jeitaTemp   = (UINT8)(raw->chgrStatus7 & DAGU_SMB5_CHGR_JEITA_MASK);
}

#endif /* DAGU_PMIC_POWER_CORE_H */

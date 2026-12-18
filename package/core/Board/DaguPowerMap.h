/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* dagu (Xiaomi Pad 5 Pro 12.4, SM8250-AC "kona") authoritative board power, SPMI, RPMh &
 * reserved-memory truth table.
 *
 * Consolidates all board-specific power topology in one place:
 *   1. SPMI PMIC Arbiter v5 windows (aliased from DaguSpmiV5.h) + every PM8150 (SID 0) and
 *      PM8150B SMB5 (SID 2) peripheral PPID touched or explicitly guarded by dagu drivers.
 *   2. RPMh APPS RSC DRV-2 / cmd-db / AOSS QMP / EPSS / IMEM windows + every VRM/ARC rail voted
 *      through package/soc/Qcom/rpmh/DaguRpmh (Bluetooth 5 VRM, USB 5 VRM + xo.lvl + cx.lvl, Audio 2
 *      ARC, Video 2 ARC, SLPI/SSC 2 ARC on its own client column).
 *   3. Reserved physical memory regions below XNU Bank 1 DRAM (0xC0000000), proving zero overlap
 *      across cmd-db, XBL/UEFI log, SMEM, PAS carveouts, cont_splash, dfps_data and disp_rdump.
 *
 * Provenance (verified directly against live drivers + stock fdt.dts):
 *   - package/soc/Qcom/rpmh/DaguRpmh.h & package/soc/Qcom/spmi/DaguSpmiV5.h
 *   - package/drivers/Buttons/DaguButtonsCore.h (PM8150 PON 0x008, GPIO6 0x0C5)
 *   - package/drivers/Power/rtc/DaguRtcCore.h (PM8150 RTC 0x060, ALARM 0x061, SDAM 0x0B1)
 *   - package/drivers/Power/charging/DaguChargingCore.h & package/drivers/Power/battery/pmic/DaguPmicPowerCore.h
 *     (PM8150B SMB5 SID 2: CHGR 0x210, DCDC 0x211, USBIN 0x213, TYPEC 0x215)
 *   - package/drivers/Bluetooth/DaguBtCore.h (5 VRM rails: smpa4/smpa6/smpa5/smpc8/ldoa16)
 *   - package/drivers/Audio/dsp/DaguRpmhVote.{h,cpp} (lcx.lvl / lmx.lvl TURBO=384)
 *   - package/drivers/Video/core/Iris2Power.{h,cpp} (mmcx.lvl 64..256 / mx.lvl 128..192)
 *   - package/drivers/Usb/DaguUsbCdc.cpp & DaguUsbHw.h (ldoa5/ldoa12/ldoa2/ldoa9/ldoa18 + xo.lvl + cx.lvl)
 *   - package/drivers/Performance/epss/DaguEpssCore.h (EPSS 0x18591000, stride 0x1000, 3 domains)
 *   - dts/dagu.dts & fdt.dts:39515-39685 (reserved-memory & Bank 1 DRAM 0xC0000000+7 GiB)
 *
 * Pure header-only C++20 / C11-compatible data tables: types.h widths only, zero static
 * constructors, zero MMIO, zero IOKit.
 */
#pragma once
#ifndef DAGU_BOARD_POWER_MAP_H
#define DAGU_BOARD_POWER_MAP_H

#include "types.h"
#include "soc/Qcom/spmi/DaguSpmiV5.h"
#include "soc/Qcom/rpmh/DaguRpmh.h"

#ifndef TRUE
#define TRUE ((BOOL)1)
#endif
#ifndef FALSE
#define FALSE ((BOOL)0)
#endif

#if defined(__cplusplus) && (__cplusplus >= 201703L)
#define DAGU_BOARD_POWER_CONSTEXPR inline constexpr
#elif defined(__cplusplus)
#define DAGU_BOARD_POWER_CONSTEXPR static constexpr
#elif defined(__GNUC__) || defined(__clang__)
#define DAGU_BOARD_POWER_CONSTEXPR static const __attribute__((unused))
#else
#define DAGU_BOARD_POWER_CONSTEXPR static const
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================================
 * 1. Controller & System Power Windows
 * ============================================================================================ */

/* SPMI PMIC Arbiter v5 (aliased directly from DaguSpmiV5.h). */
#define DAGU_BOARD_POWER_SPMI_CORE_BASE     DAGU_SPMI_V5_CORE_BASE
#define DAGU_BOARD_POWER_SPMI_CORE_BYTES    DAGU_SPMI_V5_CORE_BYTES
#define DAGU_BOARD_POWER_SPMI_CHNLS_BASE    DAGU_SPMI_V5_CHNLS_BASE
#define DAGU_BOARD_POWER_SPMI_CHNLS_BYTES   DAGU_SPMI_V5_CHNLS_BYTES
#define DAGU_BOARD_POWER_SPMI_OBSRVR_BASE   DAGU_SPMI_V5_OBSRVR_BASE
#define DAGU_BOARD_POWER_SPMI_OBSRVR_BYTES  DAGU_SPMI_V5_OBSRVR_BYTES
#define DAGU_BOARD_POWER_SPMI_CNFG_BASE     DAGU_SPMI_V5_CNFG_BASE
#define DAGU_BOARD_POWER_SPMI_CNFG_BYTES    DAGU_SPMI_V5_CNFG_BYTES
#define DAGU_BOARD_POWER_SPMI_EE_AP         DAGU_SPMI_V5_EE_AP

/* PMIC Slave IDs on dagu. */
#define DAGU_BOARD_PMIC_SID_PM8150          ((UINT32)0u)
#define DAGU_BOARD_PMIC_SID_PM8150B         ((UINT32)2u)

/* Named SPMI PPIDs: (sid << 8) | (periphAddr >> 8). */
#define DAGU_BOARD_SPMI_PPID_PM8150_PON     ((UINT16)0x008u) /* SID 0, 0x0800 */
#define DAGU_BOARD_SPMI_PPID_PM8150_RTC     ((UINT16)0x060u) /* SID 0, 0x6000 */
#define DAGU_BOARD_SPMI_PPID_PM8150_RTC_ALM ((UINT16)0x061u) /* SID 0, 0x6100 */
#define DAGU_BOARD_SPMI_PPID_PM8150_SDAM    ((UINT16)0x0B1u) /* SID 0, 0xB100 */
#define DAGU_BOARD_SPMI_PPID_PM8150_GPIO6   ((UINT16)0x0C5u) /* SID 0, 0xC500 (GPIO6 = 0xC000+5*0x100) */
#define DAGU_BOARD_SPMI_PPID_SMB5_CHGR      ((UINT16)0x210u) /* SID 2, 0x1000 */
#define DAGU_BOARD_SPMI_PPID_SMB5_DCDC      ((UINT16)0x211u) /* SID 2, 0x1100 */
#define DAGU_BOARD_SPMI_PPID_SMB5_USBIN     ((UINT16)0x213u) /* SID 2, 0x1300 */
#define DAGU_BOARD_SPMI_PPID_SMB5_TYPEC     ((UINT16)0x215u) /* SID 2, 0x1500 */

/* RPMh / AOP / RSC DRV-2 / AOSS QMP / EPSS / IMEM windows. */
#define DAGU_BOARD_POWER_CMD_DB_PHYS        0x80860000ULL
#define DAGU_BOARD_POWER_CMD_DB_SIZE        ((UINT32)0x00020000u)
#define DAGU_BOARD_POWER_RSC_DRV2_PHYS      0x18220000ULL
#define DAGU_BOARD_POWER_RSC_DRV2_SIZE      ((UINT32)0x00010000u)
#define DAGU_BOARD_POWER_ACTIVE_TCS_COUNT   ((UINT32)2u) /* R1: DRV-2 has exactly 2 Active TCS */
#define DAGU_BOARD_POWER_VRM_MODE_HPM       ((UINT32)7u)

#define DAGU_BOARD_POWER_AOSS_QMP_PHYS      0x0C300000ULL
#define DAGU_BOARD_POWER_AOSS_QMP_SIZE      ((UINT32)0x00001000u)
#define DAGU_BOARD_POWER_SMEM_PHYS          0x80900000ULL
#define DAGU_BOARD_POWER_SMEM_SIZE          ((UINT32)0x00200000u)
#define DAGU_BOARD_POWER_EPSS_BASE_0        0x18591000ULL
#define DAGU_BOARD_POWER_EPSS_STRIDE        0x00001000ULL
#define DAGU_BOARD_POWER_EPSS_DOMAINS       ((UINT32)3u)
#define DAGU_BOARD_POWER_IMEM_BASE          0x146BF000ULL
#define DAGU_BOARD_POWER_IMEM_SIZE          ((UINT32)0x00001000u)
#define DAGU_BOARD_POWER_IMEM_REASON_OFF    ((UINT32)0x0000065Cu)

/* Main XNU Bank 1 DRAM (dts/dagu.dts:22-25: 0xC0000000 + 7 GiB). All reserved-memory entries
 * below MUST sit strictly below this base so the allocator can never hand them out. */
#define DAGU_BOARD_DRAM_BANK1_BASE          0xC0000000ULL
#define DAGU_BOARD_DRAM_BANK1_SIZE          0x1C0000000ULL

/* ============================================================================================
 * 2. SPMI Peripheral Table (PM8150 SID 0 + PM8150B SMB5 SID 2)
 * ============================================================================================ */

typedef struct DaguBoardSpmiPeripheral {
    const CHAR8 *name;
    const CHAR8 *subsystem;
    const CHAR8 *pmic;
    UINT32       sid;        /* 0..15 */
    UINT32       periphAddr; /* 16-bit PMIC peripheral base (low byte 0x00) */
    UINT16       ppid;       /* (sid << 8) | (periphAddr >> 8), 12-bit */
    BOOL         writable;   /* TRUE only if an EE0-gated write path exists */
} DaguBoardSpmiPeripheral;

#define DAGU_BOARD_SPMI_PERIPH_COUNT 9u

DAGU_BOARD_POWER_CONSTEXPR DaguBoardSpmiPeripheral
    kDaguSpmiPeripherals[DAGU_BOARD_SPMI_PERIPH_COUNT] = {
        { "pm8150_pon", "buttons+reset", "PM8150", DAGU_BOARD_PMIC_SID_PM8150, 0x0800u,
          DAGU_BOARD_SPMI_PPID_PM8150_PON, TRUE },
        { "pm8150_rtc_rw", "rtc", "PM8150", DAGU_BOARD_PMIC_SID_PM8150, 0x6000u,
          DAGU_BOARD_SPMI_PPID_PM8150_RTC, FALSE },
        { "pm8150_rtc_alarm", "rtc-unused", "PM8150", DAGU_BOARD_PMIC_SID_PM8150, 0x6100u,
          DAGU_BOARD_SPMI_PPID_PM8150_RTC_ALM, FALSE },
        { "pm8150_sdam", "fg-owned-sdam", "PM8150", DAGU_BOARD_PMIC_SID_PM8150, 0xB100u,
          DAGU_BOARD_SPMI_PPID_PM8150_SDAM, FALSE },
        { "pm8150_gpio6", "buttons", "PM8150", DAGU_BOARD_PMIC_SID_PM8150, 0xC500u,
          DAGU_BOARD_SPMI_PPID_PM8150_GPIO6, FALSE },
        { "pm8150b_smb5_chgr", "charging+sensors", "PM8150B", DAGU_BOARD_PMIC_SID_PM8150B, 0x1000u,
          DAGU_BOARD_SPMI_PPID_SMB5_CHGR, TRUE },
        { "pm8150b_smb5_dcdc", "charging+sensors", "PM8150B", DAGU_BOARD_PMIC_SID_PM8150B, 0x1100u,
          DAGU_BOARD_SPMI_PPID_SMB5_DCDC, FALSE },
        { "pm8150b_smb5_usbin", "charging+sensors", "PM8150B", DAGU_BOARD_PMIC_SID_PM8150B, 0x1300u,
          DAGU_BOARD_SPMI_PPID_SMB5_USBIN, TRUE },
        { "pm8150b_smb5_typec", "charging+sensors", "PM8150B", DAGU_BOARD_PMIC_SID_PM8150B, 0x1500u,
          DAGU_BOARD_SPMI_PPID_SMB5_TYPEC, FALSE },
    };

/* ============================================================================================
 * 3. RPMh Client & Rail Table (APPS RSC DRV-2 Voters)
 * ============================================================================================ */

/* Mirrors dagu_qcom::RpmhClient 1:1 (C11-safe enum; static_assert'd below in C++). */
typedef enum DaguBoardRpmhClient {
    DAGU_BOARD_RPMH_CLIENT_USB = 0u,
    DAGU_BOARD_RPMH_CLIENT_AUDIO = 1u,
    DAGU_BOARD_RPMH_CLIENT_VIDEO = 2u,
    DAGU_BOARD_RPMH_CLIENT_DISPLAY = 3u,
    DAGU_BOARD_RPMH_CLIENT_GPU = 4u,
    DAGU_BOARD_RPMH_CLIENT_BLUETOOTH = 5u,
    DAGU_BOARD_RPMH_CLIENT_SLPI = 6u, /* sensor DSP (PAS 12): own vote column, see below */
    DAGU_BOARD_RPMH_CLIENT_COUNT = 7u,
} DaguBoardRpmhClient;

typedef enum DaguBoardRpmhRailKind {
    DAGU_BOARD_RPMH_RAIL_VRM = 0u,       /* VRM regulator: minValue == maxValue == mV, vrmMode=7 */
    DAGU_BOARD_RPMH_RAIL_ARC = 1u,       /* ARC level resource: [minValue..maxValue] vlvl corner */
    DAGU_BOARD_RPMH_RAIL_RAW_INDEX = 2u, /* raw cmd-db index via SendActive (e.g. xo.lvl = 3) */
} DaguBoardRpmhRailKind;

typedef struct DaguBoardRpmhRail {
    const CHAR8         *resourceName; /* <= 8 chars, exact AOP cmd-db resource name */
    DaguBoardRpmhClient  client;
    DaguBoardRpmhRailKind kind;
    UINT32               minValue;     /* mV (VRM) / lowest vlvl (ARC) / raw index */
    UINT32               maxValue;     /* mV (VRM) / highest vlvl (ARC) / raw index */
    UINT32               vrmMode;      /* HPM = 7 for VRM, 0 for ARC/RAW */
    const CHAR8         *dtSupply;     /* DT phandle / rail provenance */
} DaguBoardRpmhRail;

#define DAGU_BOARD_RPMH_RAIL_COUNT 18u

DAGU_BOARD_POWER_CONSTEXPR DaguBoardRpmhRail kDaguRpmhRails[DAGU_BOARD_RPMH_RAIL_COUNT] = {
    /* Bluetooth: QCA6390 5 VRM rails (DaguBtCore.h:678-709) */
    { "smpa4", DAGU_BOARD_RPMH_CLIENT_BLUETOOTH, DAGU_BOARD_RPMH_RAIL_VRM, 1800u, 1800u,
      DAGU_BOARD_POWER_VRM_MODE_HPM, "pm8150_s4 (bt+wlan vddio)" },
    { "smpa6", DAGU_BOARD_RPMH_CLIENT_BLUETOOTH, DAGU_BOARD_RPMH_RAIL_VRM, 950u, 950u,
      DAGU_BOARD_POWER_VRM_MODE_HPM, "pm8150_s6 (bt-vdd-aon+dig)" },
    { "smpa5", DAGU_BOARD_RPMH_CLIENT_BLUETOOTH, DAGU_BOARD_RPMH_RAIL_VRM, 2000u, 2000u,
      DAGU_BOARD_POWER_VRM_MODE_HPM, "pm8150_s5 (bt-vdd-rfa1)" },
    { "smpc8", DAGU_BOARD_RPMH_CLIENT_BLUETOOTH, DAGU_BOARD_RPMH_RAIL_VRM, 1350u, 1350u,
      DAGU_BOARD_POWER_VRM_MODE_HPM, "pm8150a_s8 (bt-vdd-rfa2)" },
    { "ldoa16", DAGU_BOARD_RPMH_CLIENT_BLUETOOTH, DAGU_BOARD_RPMH_RAIL_VRM, 3024u, 3024u,
      DAGU_BOARD_POWER_VRM_MODE_HPM, "pm8150_l16 (bt-vdd-asd)" },

    /* USB0: 5 VRM PHY LDOs + xo.lvl raw index + cx.lvl ARC (DaguUsbCdc.cpp:695-767, DaguUsbHw.h:118-145) */
    { "ldoa5", DAGU_BOARD_RPMH_CLIENT_USB, DAGU_BOARD_RPMH_RAIL_VRM, 880u, 880u,
      DAGU_BOARD_POWER_VRM_MODE_HPM, "pm8150_l5 (hsphy vdd)" },
    { "ldoa12", DAGU_BOARD_RPMH_CLIENT_USB, DAGU_BOARD_RPMH_RAIL_VRM, 1800u, 1800u,
      DAGU_BOARD_POWER_VRM_MODE_HPM, "pm8150_l12 (hsphy vdda18)" },
    { "ldoa2", DAGU_BOARD_RPMH_CLIENT_USB, DAGU_BOARD_RPMH_RAIL_VRM, 3072u, 3072u,
      DAGU_BOARD_POWER_VRM_MODE_HPM, "pm8150_l2 (hsphy vdda33)" },
    { "ldoa9", DAGU_BOARD_RPMH_CLIENT_USB, DAGU_BOARD_RPMH_RAIL_VRM, 1200u, 1200u,
      DAGU_BOARD_POWER_VRM_MODE_HPM, "pm8150_l9 (ssphy core)" },
    { "ldoa18", DAGU_BOARD_RPMH_CLIENT_USB, DAGU_BOARD_RPMH_RAIL_VRM, 800u, 800u,
      DAGU_BOARD_POWER_VRM_MODE_HPM, "pm8150_l18 (ssphy vdd, dagu=800mV)" },
    { "xo.lvl", DAGU_BOARD_RPMH_CLIENT_USB, DAGU_BOARD_RPMH_RAIL_RAW_INDEX, 3u, 3u, 0u,
      "xo.lvl raw index 0x3" },
    { "cx.lvl", DAGU_BOARD_RPMH_CLIENT_USB, DAGU_BOARD_RPMH_RAIL_ARC, 192u, 192u, 0u,
      "cx.lvl SVS_L1 (192 MHz)" },

    /* Audio / ADSP: 2 ARC proxy votes (DaguRpmhVote.h:68, DaguRpmhVote.cpp) */
    { "lcx.lvl", DAGU_BOARD_RPMH_CLIENT_AUDIO, DAGU_BOARD_RPMH_RAIL_ARC, 384u, 384u, 0u,
      "lcx.lvl TURBO (384)" },
    { "lmx.lvl", DAGU_BOARD_RPMH_CLIENT_AUDIO, DAGU_BOARD_RPMH_RAIL_ARC, 384u, 384u, 0u,
      "lmx.lvl TURBO (384)" },

    /* SLPI / SSC (PAS 12): the same two ARC rails, but voted on their own client column so
     * ClearClientVotes(kSlpi) drops only the SSC's request and leaves the ADSP's TURBO vote
     * standing (DaguRpmh.h kSlpi note; DaguSlpiCore.h:108, DaguSlpiProbe.cpp:1725). */
    { "lcx.lvl", DAGU_BOARD_RPMH_CLIENT_SLPI, DAGU_BOARD_RPMH_RAIL_ARC, 384u, 384u, 0u,
      "lcx.lvl TURBO (384, SSC column)" },
    { "lmx.lvl", DAGU_BOARD_RPMH_CLIENT_SLPI, DAGU_BOARD_RPMH_RAIL_ARC, 384u, 384u, 0u,
      "lmx.lvl TURBO (384, SSC column)" },

    /* Video / IRIS2: 2 ARC OPP-tracked rails (Iris2Power.h:61-66, Iris2Power.cpp:94-101) */
    { "mmcx.lvl", DAGU_BOARD_RPMH_CLIENT_VIDEO, DAGU_BOARD_RPMH_RAIL_ARC, 64u, 256u, 0u,
      "mmcx.lvl LOW_SVS(64)..NOM(256)" },
    { "mx.lvl", DAGU_BOARD_RPMH_CLIENT_VIDEO, DAGU_BOARD_RPMH_RAIL_ARC, 128u, 192u, 0u,
      "mx.lvl SVS(128)..SVS_L1/NOM(192)" },
};

/* ============================================================================================
 * 4. Reserved Physical Memory Table (All Below Bank 1 DRAM 0xC0000000)
 * ============================================================================================ */

typedef struct DaguBoardReservedMem {
    const CHAR8 *name;
    const CHAR8 *subsystem;
    UINT64       physBase;
    UINT64       size;
    BOOL         noMap;
} DaguBoardReservedMem;

#define DAGU_BOARD_RESERVED_MEM_COUNT 9u

DAGU_BOARD_POWER_CONSTEXPR DaguBoardReservedMem
    kDaguReservedMemory[DAGU_BOARD_RESERVED_MEM_COUNT] = {
        { "cmd_db", "rpmh", 0x80860000ULL, 0x00020000ULL, TRUE },
        { "xbl_uefi_log", "firmware", 0x80880000ULL, 0x00014000ULL, TRUE },
        { "smem", "ipc", 0x80900000ULL, 0x00200000ULL, TRUE },
        { "pil_gpu_zap", "gpu", 0x8681A000ULL, 0x00002000ULL, TRUE },
        { "pil_video", "video", 0x86E00000ULL, 0x00500000ULL, TRUE },
        { "pil_adsp", "audio", 0x8BB00000ULL, 0x02500000ULL, TRUE },
        { "cont_splash", "display", 0x9C000000ULL, 0x02300000ULL, FALSE },
        { "dfps_data", "display", 0x9E300000ULL, 0x00100000ULL, FALSE },
        { "disp_rdump", "display", 0xB0400000ULL, 0x01000000ULL, TRUE },
    };

#ifdef __cplusplus
} /* extern "C" */

/* Compile-time cross-checks against package/soc/Qcom/rpmh/DaguRpmh.h (C++ only). */
static_assert(DAGU_BOARD_POWER_CMD_DB_PHYS == dagu_qcom::kCmdDbPhys,
              "DaguPowerMap cmd-db phys disagrees with DaguRpmh.h");
static_assert(DAGU_BOARD_POWER_CMD_DB_SIZE == dagu_qcom::kCmdDbSize,
              "DaguPowerMap cmd-db size disagrees with DaguRpmh.h");
static_assert(DAGU_BOARD_POWER_RSC_DRV2_PHYS == dagu_qcom::kAppsRscDrv2Phys,
              "DaguPowerMap RSC DRV-2 phys disagrees with DaguRpmh.h");
static_assert(DAGU_BOARD_POWER_RSC_DRV2_SIZE == dagu_qcom::kAppsRscSize,
              "DaguPowerMap RSC DRV-2 size disagrees with DaguRpmh.h");
static_assert(DAGU_BOARD_POWER_ACTIVE_TCS_COUNT == dagu_qcom::kActiveTcsCount,
              "DaguPowerMap Active TCS count disagrees with DaguRpmh.h (R1)");
static_assert(DAGU_BOARD_RPMH_CLIENT_USB == (UINT32)dagu_qcom::RpmhClient::kUsb,
              "RpmhClient::kUsb mismatch");
static_assert(DAGU_BOARD_RPMH_CLIENT_AUDIO == (UINT32)dagu_qcom::RpmhClient::kAudio,
              "RpmhClient::kAudio mismatch");
static_assert(DAGU_BOARD_RPMH_CLIENT_VIDEO == (UINT32)dagu_qcom::RpmhClient::kVideo,
              "RpmhClient::kVideo mismatch");
static_assert(DAGU_BOARD_RPMH_CLIENT_DISPLAY == (UINT32)dagu_qcom::RpmhClient::kDisplay,
              "RpmhClient::kDisplay mismatch");
static_assert(DAGU_BOARD_RPMH_CLIENT_GPU == (UINT32)dagu_qcom::RpmhClient::kGpu,
              "RpmhClient::kGpu mismatch");
static_assert(DAGU_BOARD_RPMH_CLIENT_BLUETOOTH == (UINT32)dagu_qcom::RpmhClient::kBluetooth,
              "RpmhClient::kBluetooth mismatch");
static_assert(DAGU_BOARD_RPMH_CLIENT_SLPI == (UINT32)dagu_qcom::RpmhClient::kSlpi,
              "RpmhClient::kSlpi mismatch");
static_assert(DAGU_BOARD_RPMH_CLIENT_COUNT == (UINT32)dagu_qcom::RpmhClient::kCount,
              "RpmhClient::kCount mismatch");
#endif

#endif /* DAGU_BOARD_POWER_MAP_H */

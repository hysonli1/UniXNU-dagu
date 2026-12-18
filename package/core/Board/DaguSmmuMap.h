/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* dagu (Xiaomi Pad 5 Pro 12.4, SM8250-AC "kona") authoritative board SMMU stream truth table.
 *
 * Covers BOTH SMMU controllers on this SoC, kept strictly separate:
 *   1. Apps SMMU (apps-smmu@15000000, 1 MiB, 87 SMR groups, 74 context banks, bypass CB = 73,
 *      36-bit IAS/OAS): shared by USB0, UFS, DPU (unsec + sec), ADSP, PCIe0/Wi-Fi, Venus/IRIS2,
 *      and bootloader/TZ-protected streams (SDC1, QUP wrappers, MDP/Venus secure banks).
 *   2. GPU SMMU (kgsl-smmu@03da0000, 64 KiB, separate controller — NEVER mixed with Apps SMMU):
 *      owned exclusively by package/Adreno650 (CB0 GPU/CP + CB1 GMU).
 *
 * Hardware rules pinned by this table:
 *   - Pairwise disjointness: for every distinct pair (a, b) on the same controller,
 *     `((a.sid ^ b.sid) & ~(a.mask | b.mask)) != 0` MUST hold so no two SMRs can double-match a
 *     transaction (which triggers ARM SMMUv2 SMR multi-hit fault).
 *   - Bypass means a translating S2CR (TYPE=0) targeting the shared bypass CB (SCTLR.M=0,
 *     CBAR=0x10000, CBA2R.VA64=1): writing S2CR.TYPE=BYPASS reads back as FAULT on SM8250.
 *   - ADSP (0x1801) MUST have mask == 0: SM8250 TZ-virtualised apps_smmu silently drops SMR
 *     writes whose MASK field is non-zero for that stream (DaguRpmhVote.cpp:540-544).
 *   - UFS is confirmed live on silicon (U4, `usb.smmu`) as SID 0x00E0, mask 0, Bypass.
 *   - DPU unsec (0x0820 / mask 0x0402) and Venus NS (0x2100 / mask 0x0400) both require
 *     CBn_ACTLR = 0x103 per stock fdt.dts:11865 `qcom,actlr`.
 *
 * Provenance:
 *   - package/NativeUfs-dagu/NativeUfs.cpp & SmmuTakeover.h (UFS 0x00E0, DPU 0x0820/0x0402 & 0x0821/0x0400)
 *   - package/drivers/Usb/DaguUsbHw.h & DaguUsbCdc.cpp (USB0 0x0000 + 17 protected firmware SIDs)
 *   - package/drivers/Audio/dsp/DaguRpmhVote.cpp & board/DaguAudioBoard.h (ADSP 0x1801, exact mask 0)
 *   - package/drivers/Wifi/DaguWifiBoard.h (PCIe0 EP 0x1C01, Translate, IOVA 0xA0000000)
 *   - package/drivers/Video/core/Iris2Smmu.h & fdt.dts:37625-37668 (Venus NS 0x2100/0x0400 + sec banks)
 *   - package/drivers/Adreno650/include/A650SmmuRegs.h & A650PlatformData.cpp (GPU SMMU 0x03DA0000)
 *
 * Pure header-only C++20 / C11-compatible data tables: types.h widths only, zero static
 * constructors, zero MMIO, zero IOKit.
 */
#pragma once
#ifndef DAGU_BOARD_SMMU_MAP_H
#define DAGU_BOARD_SMMU_MAP_H

#include "types.h"

#ifndef TRUE
#define TRUE ((BOOL)1)
#endif
#ifndef FALSE
#define FALSE ((BOOL)0)
#endif

#if defined(__cplusplus) && (__cplusplus >= 201703L)
#define DAGU_BOARD_SMMU_CONSTEXPR inline constexpr
#elif defined(__cplusplus)
#define DAGU_BOARD_SMMU_CONSTEXPR static constexpr
#elif defined(__GNUC__) || defined(__clang__)
#define DAGU_BOARD_SMMU_CONSTEXPR static const __attribute__((unused))
#else
#define DAGU_BOARD_SMMU_CONSTEXPR static const
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================================
 * 1. Controller Geometry: Apps SMMU (0x15000000) vs Separate GPU SMMU (0x03DA0000)
 * ============================================================================================ */

/* Shared Apps SMMU (fdt.dts:11848 apps-smmu@15000000, measured live on dagu: 87 SMRs, 74 CBs). */
#define DAGU_BOARD_APPS_SMMU_BASE               0x15000000ULL
#define DAGU_BOARD_APPS_SMMU_SIZE               ((UINT32)0x00100000u)
/* Active MMIO window mapped by QcomAppsSmmu ((128 pages + 74 CBs) * 4 KiB = 0xCA000 <= 0xD0000). */
#define DAGU_BOARD_APPS_SMMU_MAPPED_SIZE        ((UINT32)0x000D0000u)
#define DAGU_BOARD_APPS_SMMU_GR1_OFFSET         ((UINT32)0x00001000u)
#define DAGU_BOARD_APPS_SMMU_NUM_SMRG           ((UINT32)87u)
#define DAGU_BOARD_APPS_SMMU_NUM_CB             ((UINT32)74u)
#define DAGU_BOARD_APPS_SMMU_BYPASS_CB          ((UINT32)73u) /* NUM_CB - 1: shared bypass bank */
#define DAGU_BOARD_APPS_SMMU_IAS_BITS           ((UINT32)36u)
#define DAGU_BOARD_APPS_SMMU_OAS_BITS           ((UINT32)36u)
#define DAGU_BOARD_APPS_SMMU_SID_MASK           ((UINT32)0x7FFFu)
#define DAGU_BOARD_APPS_SMMU_ACTLR_DPU_VENUS    ((UINT32)0x00000103u) /* fdt.dts:11865 */
#define DAGU_BOARD_APPS_SMMU_RESERVED_SLOT_MIN  ((UINT32)2u)  /* DaguRpmhVote.cpp:271-272 */
#define DAGU_BOARD_APPS_SMMU_RESERVED_SLOT_MAX  ((UINT32)4u)

/* Named Apps SMMU Stream IDs & Masks. */
#define DAGU_BOARD_SMMU_SID_USB0                ((UINT16)0x0000u)
#define DAGU_BOARD_SMMU_MASK_USB0               ((UINT16)0x0000u)

#define DAGU_BOARD_SMMU_SID_UFS                 ((UINT16)0x00E0u) /* confirmed live on silicon U4 */
#define DAGU_BOARD_SMMU_MASK_UFS                ((UINT16)0x0000u)

#define DAGU_BOARD_SMMU_SID_DPU_UNSEC           ((UINT16)0x0820u) /* matches 820/822/c20/c22 */
#define DAGU_BOARD_SMMU_MASK_DPU_UNSEC          ((UINT16)0x0402u)
#define DAGU_BOARD_SMMU_SID_DPU_SEC             ((UINT16)0x0821u) /* matches 821/c21, UEFI/TZ */
#define DAGU_BOARD_SMMU_MASK_DPU_SEC            ((UINT16)0x0400u)

#define DAGU_BOARD_SMMU_SID_ADSP                ((UINT16)0x1801u)
#define DAGU_BOARD_SMMU_MASK_ADSP               ((UINT16)0x0000u) /* MUST be 0 (TZ apps_smmu rule) */
#define DAGU_BOARD_SMMU_ADSP_DT_LEGACY_MASK     ((UINT16)0x000Fu) /* DT note only; NEVER write */

#define DAGU_BOARD_SMMU_SID_PCIE0_BASE          ((UINT16)0x1C00u) /* qcom,smmu-sid-base */
#define DAGU_BOARD_SMMU_SID_PCIE0_EP            ((UINT16)0x1C01u) /* QCA6390 RID 0x0100 -> 0x1C01 */
#define DAGU_BOARD_SMMU_MASK_PCIE0_EP           ((UINT16)0x0000u)
#define DAGU_BOARD_SMMU_PCIE0_TBU_BASE          0x151A1000ULL
#define DAGU_BOARD_SMMU_PCIE0_IOVA_BASE         0xA0000000ULL

#define DAGU_BOARD_SMMU_SID_VENUS_NS            ((UINT16)0x2100u) /* matches 0x2100 / 0x2500 */
#define DAGU_BOARD_SMMU_MASK_VENUS_NS           ((UINT16)0x0400u)
#define DAGU_BOARD_SMMU_VENUS_NS_IOVA_BASE      0x25800000ULL
#define DAGU_BOARD_SMMU_VENUS_NS_IOVA_LIMIT     0xE0000000ULL
#define DAGU_BOARD_SMMU_SID_VENUS_SEC_BITSTREAM ((UINT16)0x2101u) /* fdt.dts:37651 VMID 0x09 */
#define DAGU_BOARD_SMMU_MASK_VENUS_SEC_BITSTREAM ((UINT16)0x0404u)
#define DAGU_BOARD_SMMU_SID_VENUS_SEC_PIXEL     ((UINT16)0x2103u) /* fdt.dts:37663 VMID 0x0A */
#define DAGU_BOARD_SMMU_MASK_VENUS_SEC_PIXEL    ((UINT16)0x0400u)
#define DAGU_BOARD_SMMU_SID_VENUS_SEC_NON_PIXEL ((UINT16)0x2104u) /* fdt.dts:37638 VMID 0x0B */
#define DAGU_BOARD_SMMU_MASK_VENUS_SEC_NON_PIXEL ((UINT16)0x0400u)

/* SLPI FastRPC compute context banks: fdt.dts:7532-7557, compute-cb13/cb14/cb15 with label
 * "sdsprpc-smd" and iommus = <0x47 0x541|0x542|0x543 0x00> (third cell = SMR mask 0).
 * The sensor DSP's FastRPC sink addresses these banks itself, so XNU installs the shared
 * bypass route only and never translates for them (QcomFastRpc.h is the wire format). */
#define DAGU_BOARD_SMMU_SID_SLPI_FASTRPC_CB13   ((UINT16)0x0541u) /* fdt.dts:7532-7557 */
#define DAGU_BOARD_SMMU_SID_SLPI_FASTRPC_CB14   ((UINT16)0x0542u)
#define DAGU_BOARD_SMMU_SID_SLPI_FASTRPC_CB15   ((UINT16)0x0543u)
#define DAGU_BOARD_SMMU_MASK_SLPI_FASTRPC       ((UINT16)0x0000u)

/* Separate GPU SMMU Controller (NOT on Apps SMMU; fdt.dts:11810 kgsl-smmu@3da0000). */
#define DAGU_BOARD_GPU_SMMU_BASE                0x03DA0000ULL
#define DAGU_BOARD_GPU_SMMU_SIZE                ((UINT32)0x00010000u)
#define DAGU_BOARD_GPU_SMMU_TCU_BASE            0x03DC2000ULL
#define DAGU_BOARD_GPU_SMMU_TCU_SIZE            ((UINT32)0x00000020u)
#define DAGU_BOARD_GPU_SMMU_TBU0_BASE           0x03DC5000ULL
#define DAGU_BOARD_GPU_SMMU_TBU0_SIZE           ((UINT32)0x00001000u)
#define DAGU_BOARD_GPU_SMMU_TBU1_BASE           0x03DC9000ULL
#define DAGU_BOARD_GPU_SMMU_TBU1_SIZE           ((UINT32)0x00001000u)
#define DAGU_BOARD_GPU_SMMU_ACTLR               ((UINT32)0x0000032Bu) /* fdt.dts:11828 */
#define DAGU_BOARD_GPU_SMMU_CB_GPU              ((UINT32)0u)
#define DAGU_BOARD_GPU_SMMU_CB_GMU              ((UINT32)1u)

/* ============================================================================================
 * 2. Stream Table Types & Helpers
 * ============================================================================================ */

typedef enum DaguBoardSmmuMode {
    DAGU_BOARD_SMMU_BYPASS = 0u,    /* shared bypass CB (S2CR.TYPE=0, SCTLR.M=0) */
    DAGU_BOARD_SMMU_TRANSLATE = 1u, /* dedicated Stage-1 translating CB */
    DAGU_BOARD_SMMU_PROTECTED = 2u, /* UEFI / TZ / firmware-owned stream */
} DaguBoardSmmuMode;

typedef struct DaguBoardSmmuStream {
    const CHAR8      *name;
    const CHAR8      *subsystem;
    UINT16            sid;
    UINT16            mask;            /* SMR[30:16] don't-care bits */
    DaguBoardSmmuMode mode;
    UINT32            actlr;           /* CBn_ACTLR required by DT (0 = default/unset) */
    UINT32            oasBits;         /* output address width */
    UINT64            iovaBase;        /* Stage-1 IOVA window base (0 if bypass/unspecified) */
    UINT64            iovaLimit;       /* Stage-1 IOVA exclusive upper bound (0 if N/A) */
    BOOL              protectedStream; /* never clobbered by another driver */
    BOOL              immutable;       /* TZ/UEFI-owned, never modified by XNU */
} DaguBoardSmmuStream;

/* Returns TRUE iff (sidA, maskA) and (sidB, maskB) share at least one matching 15-bit SID.
 * ARM SMMUv2 disjointness invariant: `((a.sid ^ b.sid) & ~(a.mask | b.mask)) != 0`. */
static inline BOOL daguBoardSmmuStreamsOverlap(UINT16 sidA, UINT16 maskA, UINT16 sidB, UINT16 maskB)
{
    const UINT32 diff = (UINT32)(sidA ^ sidB);
    const UINT32 care = ~((UINT32)(maskA | maskB)) & DAGU_BOARD_APPS_SMMU_SID_MASK;
    return ((diff & care) == 0u) ? TRUE : FALSE;
}

/* ============================================================================================
 * 3. Apps SMMU (0x15000000) Master Stream Truth Table (23 Disjoint Entries)
 * ============================================================================================ */

#define DAGU_BOARD_APPS_SMMU_STREAM_COUNT 23u

DAGU_BOARD_SMMU_CONSTEXPR DaguBoardSmmuStream
    kDaguAppsSmmuStreams[DAGU_BOARD_APPS_SMMU_STREAM_COUNT] = {
        /* Active XNU driver streams & bootloader/TZ-protected streams (sorted by SID). */
        { "usb0", "usb", DAGU_BOARD_SMMU_SID_USB0, DAGU_BOARD_SMMU_MASK_USB0,
          DAGU_BOARD_SMMU_BYPASS, 0u, 36u, 0ULL, 0ULL, FALSE, FALSE },

        { "qup_wrap1", "qup-fw", 0x0043u, 0x0000u, DAGU_BOARD_SMMU_PROTECTED, 0u, 36u, 0ULL, 0ULL,
          TRUE, TRUE },
        { "qup_fw_0056", "qup-fw", 0x0056u, 0x0000u, DAGU_BOARD_SMMU_PROTECTED, 0u, 36u, 0ULL, 0ULL,
          TRUE, TRUE },
        { "ufs_fw_0060", "ufs-fw", 0x0060u, 0x0000u, DAGU_BOARD_SMMU_PROTECTED, 0u, 36u, 0ULL, 0ULL,
          TRUE, TRUE },
        { "qup_fw_0076", "qup-fw", 0x0076u, 0x0000u, DAGU_BOARD_SMMU_PROTECTED, 0u, 36u, 0ULL, 0ULL,
          TRUE, TRUE },
        { "sdc1_00c0", "sdc1-fw", 0x00C0u, 0x0000u, DAGU_BOARD_SMMU_PROTECTED, 0u, 36u, 0ULL, 0ULL,
          TRUE, TRUE },

        { "ufs_card", "ufs", DAGU_BOARD_SMMU_SID_UFS, DAGU_BOARD_SMMU_MASK_UFS,
          DAGU_BOARD_SMMU_BYPASS, 0u, 36u, 0ULL, 0ULL, TRUE, FALSE },

        { "sdc1_04a0", "sdc1-fw", 0x04A0u, 0x0000u, DAGU_BOARD_SMMU_PROTECTED, 0u, 36u, 0ULL, 0ULL,
          TRUE, TRUE },
        { "ufs_fw_04e0", "ufs-fw", 0x04E0u, 0x0000u, DAGU_BOARD_SMMU_PROTECTED, 0u, 36u, 0ULL, 0ULL,
          TRUE, TRUE },
        { "qup_wrap0", "qup-fw", 0x05A3u, 0x0000u, DAGU_BOARD_SMMU_PROTECTED, 0u, 36u, 0ULL, 0ULL,
          TRUE, TRUE },
        { "qup_fw_05b6", "qup-fw", 0x05B6u, 0x0000u, DAGU_BOARD_SMMU_PROTECTED, 0u, 36u, 0ULL, 0ULL,
          TRUE, TRUE },

        { "mdp_fw_0800", "display-fw", 0x0800u, 0x0000u, DAGU_BOARD_SMMU_PROTECTED,
          DAGU_BOARD_APPS_SMMU_ACTLR_DPU_VENUS, 36u, 0ULL, 0ULL, TRUE, TRUE },
        { "dpu_unsec", "display", DAGU_BOARD_SMMU_SID_DPU_UNSEC, DAGU_BOARD_SMMU_MASK_DPU_UNSEC,
          DAGU_BOARD_SMMU_TRANSLATE, DAGU_BOARD_APPS_SMMU_ACTLR_DPU_VENUS, 36u, 0x10000000ULL,
          0x18000000ULL, TRUE, FALSE },
        { "dpu_sec", "display-sec", DAGU_BOARD_SMMU_SID_DPU_SEC, DAGU_BOARD_SMMU_MASK_DPU_SEC,
          DAGU_BOARD_SMMU_PROTECTED, DAGU_BOARD_APPS_SMMU_ACTLR_DPU_VENUS, 36u, 0ULL, 0ULL, TRUE,
          TRUE },

        { "adsp_lpass", "audio", DAGU_BOARD_SMMU_SID_ADSP, DAGU_BOARD_SMMU_MASK_ADSP,
          DAGU_BOARD_SMMU_BYPASS, 0u, 36u, 0ULL, 0ULL, FALSE, FALSE },

        { "pcie0_wifi", "wifi", DAGU_BOARD_SMMU_SID_PCIE0_EP, DAGU_BOARD_SMMU_MASK_PCIE0_EP,
          DAGU_BOARD_SMMU_TRANSLATE, 0u, 36u, DAGU_BOARD_SMMU_PCIE0_IOVA_BASE, 0xA4000000ULL, FALSE,
          FALSE },

        { "venus_ns", "video", DAGU_BOARD_SMMU_SID_VENUS_NS, DAGU_BOARD_SMMU_MASK_VENUS_NS,
          DAGU_BOARD_SMMU_TRANSLATE, DAGU_BOARD_APPS_SMMU_ACTLR_DPU_VENUS, 36u,
          DAGU_BOARD_SMMU_VENUS_NS_IOVA_BASE, DAGU_BOARD_SMMU_VENUS_NS_IOVA_LIMIT, FALSE, FALSE },
        { "venus_sec_bitstream", "video-sec", DAGU_BOARD_SMMU_SID_VENUS_SEC_BITSTREAM,
          DAGU_BOARD_SMMU_MASK_VENUS_SEC_BITSTREAM, DAGU_BOARD_SMMU_PROTECTED,
          DAGU_BOARD_APPS_SMMU_ACTLR_DPU_VENUS, 36u, 0x00500000ULL, 0xE0000000ULL, TRUE, TRUE },
        { "venus_sec_pixel", "video-sec", DAGU_BOARD_SMMU_SID_VENUS_SEC_PIXEL,
          DAGU_BOARD_SMMU_MASK_VENUS_SEC_PIXEL, DAGU_BOARD_SMMU_PROTECTED,
          DAGU_BOARD_APPS_SMMU_ACTLR_DPU_VENUS, 36u, 0x00500000ULL, 0xE0000000ULL, TRUE, TRUE },
        { "venus_sec_non_pixel", "video-sec", DAGU_BOARD_SMMU_SID_VENUS_SEC_NON_PIXEL,
          DAGU_BOARD_SMMU_MASK_VENUS_SEC_NON_PIXEL, DAGU_BOARD_SMMU_PROTECTED,
          DAGU_BOARD_APPS_SMMU_ACTLR_DPU_VENUS, 36u, 0x01000000ULL, 0x25800000ULL, TRUE, TRUE },

        /* SLPI FastRPC compute-cb13..15 (fdt.dts:7532-7557): bypass, mask 0, exactly as the DT
         * declares them. Not protectedStream (the FastRPC sink owns them, but they are ordinary
         * shared-bypass streams) and not immutable (not TZ/UEFI-owned firmware SIDs). */
        { "slpi_fastrpc_cb13", "slpi-fastrpc", DAGU_BOARD_SMMU_SID_SLPI_FASTRPC_CB13,
          DAGU_BOARD_SMMU_MASK_SLPI_FASTRPC, DAGU_BOARD_SMMU_BYPASS, 0u, 36u, 0ULL, 0ULL, FALSE,
          FALSE },
        { "slpi_fastrpc_cb14", "slpi-fastrpc", DAGU_BOARD_SMMU_SID_SLPI_FASTRPC_CB14,
          DAGU_BOARD_SMMU_MASK_SLPI_FASTRPC, DAGU_BOARD_SMMU_BYPASS, 0u, 36u, 0ULL, 0ULL, FALSE,
          FALSE },
        { "slpi_fastrpc_cb15", "slpi-fastrpc", DAGU_BOARD_SMMU_SID_SLPI_FASTRPC_CB15,
          DAGU_BOARD_SMMU_MASK_SLPI_FASTRPC, DAGU_BOARD_SMMU_BYPASS, 0u, 36u, 0ULL, 0ULL, FALSE,
          FALSE },
    };

/* Exact 17-entry firmware protection list mirrored by UsbDagu and Audio (DaguUsbCdc.cpp:816-821,
 * DaguRpmhVote.cpp:277-282). Every entry below MUST be covered by a protectedStream==TRUE row in
 * kDaguAppsSmmuStreams[]. */
#define DAGU_BOARD_APPS_SMMU_PROTECTED_SID_COUNT 17u

DAGU_BOARD_SMMU_CONSTEXPR UINT16
    kDaguAppsSmmuProtectedSids[DAGU_BOARD_APPS_SMMU_PROTECTED_SID_COUNT] = {
        0x0060u, 0x00E0u, 0x04E0u,                                   /* UFS */
        0x00C0u, 0x04A0u,                                            /* SDC1 */
        0x0043u, 0x0056u, 0x0076u, 0x05A3u, 0x05B6u,                 /* QUP / touch */
        0x0800u, 0x0820u, 0x0821u, 0x0822u, 0x0C20u, 0x0C21u, 0x0C22u, /* MDP / display */
    };

/* ============================================================================================
 * 4. Separate GPU SMMU (0x03DA0000) Stream Table (NOT on Apps SMMU!)
 * ============================================================================================ */

#define DAGU_BOARD_GPU_SMMU_STREAM_COUNT 4u

DAGU_BOARD_SMMU_CONSTEXPR DaguBoardSmmuStream
    kDaguGpuSmmuStreams[DAGU_BOARD_GPU_SMMU_STREAM_COUNT] = {
        { "gpu_cb0_user", "gpu", 0x0000u, 0x0401u, DAGU_BOARD_SMMU_TRANSLATE,
          DAGU_BOARD_GPU_SMMU_ACTLR, 36u, 0ULL, 0x100000000ULL, FALSE, FALSE },
        { "gpu_cb0_cp", "gpu", 0x0002u, 0x0400u, DAGU_BOARD_SMMU_TRANSLATE,
          DAGU_BOARD_GPU_SMMU_ACTLR, 36u, 0ULL, 0x100000000ULL, FALSE, FALSE },
        { "gpu_cb1_gmu_a", "gpu-gmu", 0x0004u, 0x0400u, DAGU_BOARD_SMMU_TRANSLATE,
          DAGU_BOARD_GPU_SMMU_ACTLR, 36u, 0ULL, 0x100000000ULL, FALSE, FALSE },
        { "gpu_cb1_gmu_b", "gpu-gmu", 0x0005u, 0x0400u, DAGU_BOARD_SMMU_TRANSLATE,
          DAGU_BOARD_GPU_SMMU_ACTLR, 36u, 0ULL, 0x100000000ULL, FALSE, FALSE },
    };

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* DAGU_BOARD_SMMU_MAP_H */

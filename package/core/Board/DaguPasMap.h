/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* dagu (Xiaomi Pad 5 Pro 12.4, SM8250-AC "kona") authoritative board PAS / PIL truth table.
 *
 * Records all three Qualcomm Peripheral Authentication Service (PAS) remote processors booted by
 * UniXNU-dagu via package/soc/Qcom/scm/QcomPas:
 *   - PAS 1  (ADSP / LPASS):  0x8BB00000 + 0x02500000 (37 MiB), FATFS split `image/adsp.mdt`,
 *                             ELF32, kQcomPasAdspPolicy
 *   - PAS 9  (IRIS2 / Venus): 0x86E00000 + 0x00500000 (5 MiB), embedded split/monolithic
 *                             `venus.mdt`/`venus.mbn`, ELF32/ELF64, kQcomPasVenusPolicy
 *   - PAS 13 (GPU ZAP):       0x8681A000 + 0x00002000 (8 KiB), embedded monolithic `a650_zap.elf`,
 *                             ELF32, kQcomPasZapPolicy
 *
 * Provenance (verified directly against live loaders + QcomPas.cpp + stock fdt.dts):
 *   - package/drivers/Audio/board/DaguAudioBoard.h:22-27 & dsp/DaguAdspLoad.{h,cpp}
 *   - package/drivers/Video/core/Iris2Pas.{h,cpp} & dts/dagu.dts:51-56
 *   - package/drivers/Adreno650/kernel/zap/A650Zap.cpp:42-49
 *   - package/soc/Qcom/scm/QcomPas.cpp:41-56
 *   - fdt.dts:39579-39625 (pil_gpu_region / pil_video_region / pil_adsp_region, all `no-map`)
 *
 * Pure header-only C++20 / C11-compatible data tables: types.h widths only, zero static
 * constructors, zero MMIO, zero IOKit.
 */
#pragma once
#ifndef DAGU_BOARD_PAS_MAP_H
#define DAGU_BOARD_PAS_MAP_H

#include "types.h"
#include "soc/Qcom/scm/QcomPas.h"

#ifndef TRUE
#define TRUE ((BOOL)1)
#endif
#ifndef FALSE
#define FALSE ((BOOL)0)
#endif

#if defined(__cplusplus) && (__cplusplus >= 201703L)
#define DAGU_BOARD_PAS_CONSTEXPR inline constexpr
#elif defined(__cplusplus)
#define DAGU_BOARD_PAS_CONSTEXPR static constexpr
#elif defined(__GNUC__) || defined(__clang__)
#define DAGU_BOARD_PAS_CONSTEXPR static const __attribute__((unused))
#else
#define DAGU_BOARD_PAS_CONSTEXPR static const
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================================
 * 1. Named PAS IDs & Physical Carveout Constants
 * ============================================================================================ */

/* PAS 1: ADSP / LPASS (DaguAudioBoard.h:22-27, fdt.dts:39621 pil_adsp_region@8bb00000). */
#define DAGU_BOARD_PAS_ADSP_ID              ((UINT32)1u)
#define DAGU_BOARD_PAS_ADSP_SSCTL           ((UINT32)0x14u)
#define DAGU_BOARD_PAS_ADSP_REMOTE_PID      ((UINT32)2u)
#define DAGU_BOARD_PAS_ADSP_CARVEOUT_PHYS   0x8BB00000ULL
#define DAGU_BOARD_PAS_ADSP_CARVEOUT_SIZE   0x02500000ULL /* 37 MiB */
#define DAGU_BOARD_PAS_ADSP_META_MAX_BYTES  ((UINT32)0x00010000u)
#define DAGU_BOARD_PAS_ADSP_MDT_MAX_BYTES   ((UINT32)0x00008000u)

/* PAS 9: IRIS2 / Venus (Iris2Pas.h:69-71, fdt.dts:39593 pil_video_region@86e00000). */
#define DAGU_BOARD_PAS_VENUS_ID             ((UINT32)9u)
#define DAGU_BOARD_PAS_VENUS_CARVEOUT_PHYS  0x86E00000ULL
#define DAGU_BOARD_PAS_VENUS_CARVEOUT_SIZE  0x00500000ULL /* 5 MiB */
#define DAGU_BOARD_PAS_VENUS_TAIL_META      ((UINT32)0x00010000u) /* 64 KiB fallback tail */

/* PAS 13: Adreno 650 GPU ZAP (A650Zap.cpp:42-49, fdt.dts:39579 pil_gpu_region@8681a000). */
#define DAGU_BOARD_PAS_GPU_ZAP_ID           ((UINT32)13u)
#define DAGU_BOARD_PAS_GPU_ZAP_CARVEOUT_PHYS 0x8681A000ULL
#define DAGU_BOARD_PAS_GPU_ZAP_CARVEOUT_SIZE 0x00002000ULL /* 8 KiB */
#define DAGU_BOARD_PAS_GPU_ZAP_META_MAX     ((UINT32)0x00004000u) /* 16 KiB */
#define DAGU_BOARD_PAS_GPU_ZAP_META_MASK    0x000000FFFFFFF000ULL

/* ============================================================================================
 * 2. PAS Region Table
 * ============================================================================================ */

typedef enum DaguBoardPasFwSource {
    DAGU_BOARD_PAS_FW_FATFS_SPLIT = 1u,    /* UFS modem FAT32: image/adsp.mdt + .bNN */
    DAGU_BOARD_PAS_FW_EMBEDDED_TABLE = 2u, /* embedded DaguVideoFwSegment table (.mdt+.bNN or .mbn) */
    DAGU_BOARD_PAS_FW_EMBEDDED_BLOB = 3u,  /* embedded monolithic ELF blob */
} DaguBoardPasFwSource;

typedef enum DaguBoardPasElfClass {
    DAGU_BOARD_PAS_ELF32 = 1u,          /* ELF32 only */
    DAGU_BOARD_PAS_ELF32_OR_ELF64 = 2u, /* ELF32 or ELF64 (QcomMdt supports both) */
} DaguBoardPasElfClass;

typedef struct DaguBoardPasRegion {
    const CHAR8         *name;
    const CHAR8         *subsystem;
    UINT32               pasId;
    UINT32               ssctl;        /* PAS SSCTL value, 0 if N/A */
    UINT32               remotePid;    /* SMEM/SMP2P remote PID, 0 if N/A */
    UINT64               carveoutPhys; /* no-map physical carveout base */
    UINT64               carveoutSize; /* carveout length in bytes */
    const CHAR8         *firmwarePath; /* primary image path / symbol name */
    DaguBoardPasFwSource fwSource;
    DaguBoardPasElfClass elfClass;
    UINT32               metaMaxBytes; /* metadata allocation or tail-reserve bound */
    QcomPasPolicy        policy;       /* exact QcomPasPolicy matching package/soc/Qcom/scm/QcomPas.cpp */
} DaguBoardPasRegion;

#define DAGU_BOARD_PAS_REGION_COUNT 3u

DAGU_BOARD_PAS_CONSTEXPR DaguBoardPasRegion kDaguPasRegions[DAGU_BOARD_PAS_REGION_COUNT] = {
    { "adsp",
      "audio",
      DAGU_BOARD_PAS_ADSP_ID,
      DAGU_BOARD_PAS_ADSP_SSCTL,
      DAGU_BOARD_PAS_ADSP_REMOTE_PID,
      DAGU_BOARD_PAS_ADSP_CARVEOUT_PHYS,
      DAGU_BOARD_PAS_ADSP_CARVEOUT_SIZE,
      "image/adsp.mdt",
      DAGU_BOARD_PAS_FW_FATFS_SPLIT,
      DAGU_BOARD_PAS_ELF32,
      DAGU_BOARD_PAS_ADSP_META_MAX_BYTES,
      { QCOM_PAS_META_ALLOC_DMA32, QCOM_PAS_MEM_SETUP_ALWAYS_CARVEOUT, QCOM_PAS_PLACE_ALWAYS_RELOC,
        QCOM_PAS_BSS_ZERO_PER_SEGMENT, QCOM_PAS_SPAN_ALIGN_LENGTH, QCOM_PAS_CLEAN_POC, 0u, TRUE } },
    { "venus",
      "video",
      DAGU_BOARD_PAS_VENUS_ID,
      0u,
      0u,
      DAGU_BOARD_PAS_VENUS_CARVEOUT_PHYS,
      DAGU_BOARD_PAS_VENUS_CARVEOUT_SIZE,
      "venus.mdt",
      DAGU_BOARD_PAS_FW_EMBEDDED_TABLE,
      DAGU_BOARD_PAS_ELF32_OR_ELF64,
      DAGU_BOARD_PAS_VENUS_TAIL_META,
      { QCOM_PAS_META_CARVEOUT_TAIL, QCOM_PAS_MEM_SETUP_IF_RELOC,
        QCOM_PAS_PLACE_ABS_IF_INSIDE_ELSE_RELOC, QCOM_PAS_BSS_ZERO_PER_SEGMENT,
        QCOM_PAS_SPAN_ALIGN_LENGTH, QCOM_PAS_CLEAN_BARRIER, DAGU_BOARD_PAS_VENUS_TAIL_META,
        FALSE } },
    { "gpu_zap",
      "gpu",
      DAGU_BOARD_PAS_GPU_ZAP_ID,
      0u,
      0u,
      DAGU_BOARD_PAS_GPU_ZAP_CARVEOUT_PHYS,
      DAGU_BOARD_PAS_GPU_ZAP_CARVEOUT_SIZE,
      "a650_zap.elf",
      DAGU_BOARD_PAS_FW_EMBEDDED_BLOB,
      DAGU_BOARD_PAS_ELF32,
      DAGU_BOARD_PAS_GPU_ZAP_META_MAX,
      { QCOM_PAS_META_ALLOC_DMA32, QCOM_PAS_MEM_SETUP_IF_RELOC, QCOM_PAS_PLACE_RELOC_OR_ABS,
        QCOM_PAS_BSS_ZERO_PER_SEGMENT, QCOM_PAS_SPAN_ALIGN_END, QCOM_PAS_CLEAN_BARRIER, 0u,
        TRUE } },
};

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* DAGU_BOARD_PAS_MAP_H */

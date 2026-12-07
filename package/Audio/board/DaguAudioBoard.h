/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* dagu (Xiaomi Pad 6, SM8250-AC) M2 audio subsystem hardware constants.
 *
 * Everything the ADSP bring-up needs that is board specific and not derivable from a
 * register read: the ADSP PAS/SSCTL identity, the firmware carveout, the SMMU stream
 * matching the LPASS audio devices, the IPCC/GIC doorbell, the SMEM/TOCSR/SMP2P/GLINK
 * item ids of the APPS<->ADSP link, the AOSS QMP and RPMh/RSC windows, the tertiary TDM
 * DAI ids of the four CS35L41, and the boot-arg bits that gate each phase.
 *
 * The values are shared with the j716f reference board (same SM8250 LPASS block); the
 * carveout, PAS id and the TDM DAI ids are dagu specific. No code, no includes beyond the
 * project types. */
#ifndef DAGU_AUDIO_BOARD_H
#define DAGU_AUDIO_BOARD_H

#include "types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- ADSP (LPASS) firmware load ---- */
#define DAGU_ADSP_CARVEOUT_PHYS      0x8BB00000ULL
#define DAGU_ADSP_CARVEOUT_SIZE      0x02500000ULL /* 37 MiB */
#define DAGU_ADSP_CARVEOUT_END       (DAGU_ADSP_CARVEOUT_PHYS + DAGU_ADSP_CARVEOUT_SIZE)
#define DAGU_ADSP_PAS_ID             1u
#define DAGU_ADSP_SSCTL              0x14u         /* PAS subsystem control value, index 1 */
#define DAGU_ADSP_REMOTE_PID         2u            /* LPASS pid in SMEM / SMP2P / GLINK */

/* Apps SMMU stream used by the Q6 audio devices (q6asmdai / msm-audio-ion). */
#define DAGU_ADSP_SMMU_SID           0x1801u
#define DAGU_ADSP_SMMU_SID_MASK      0x000Fu

/* ---- IPCC doorbell to the ADSP ---- */
#define DAGU_IPCC_PHYS               0x00408000ULL
#define DAGU_IPCC_SIZE               0x00001000u
#define DAGU_IPCC_SPI                229u          /* GIC SPI 229 */
#define DAGU_IPCC_INTID              (32u + DAGU_IPCC_SPI) /* 261 */

/* ---- Shared memory + SMEM hardware mutex ---- */
#define DAGU_SMEM_PHYS               0x80900000ULL
#define DAGU_SMEM_SIZE               0x00200000ULL /* 2 MiB */
#define DAGU_TCSR_MUTEX_BASE         0x01F40000ULL
#define DAGU_TCSR_MUTEX_STRIDE       0x00001000ULL
#define DAGU_TCSR_MUTEX_SMEM_INDEX   3u
#define DAGU_TCSR_MUTEX_SMEM_PHYS    (DAGU_TCSR_MUTEX_BASE + \
                                      DAGU_TCSR_MUTEX_STRIDE * DAGU_TCSR_MUTEX_SMEM_INDEX)

/* ---- AOSS QMP mailbox, RPMh command DB, RSC ---- */
#define DAGU_AOSS_QMP_PHYS           0x0C300000ULL
#define DAGU_AOSS_QMP_SIZE           0x00001000u
#define DAGU_CMD_DB_PHYS             0x80860000ULL
#define DAGU_CMD_DB_SIZE             0x00020000u
#define DAGU_RSC_DRV2_PHYS           0x18220000ULL
#define DAGU_RSC_DRV2_SIZE           0x00010000u
/* TCS 0 is shared by synchronous votes; the ADSP owns the active TCS below. */
#define DAGU_ADSP_RSC_TCS_INDEX      1u

/* ---- SMEM items of the APPS <-> ADSP link ---- */
#define DAGU_SMEM_HOST_APPS          0u
#define DAGU_SMEM_HOST_ADSP          2u
#define DAGU_SMP2P_ITEM_OUT          429u          /* APPS -> ADSP state bits */
#define DAGU_SMP2P_ITEM_IN           443u          /* ADSP -> APPS state bits */
#define DAGU_SMEM_ITEM_ADSP_CRASH    423u
#define DAGU_GLINK_ITEM_DESC         478u
#define DAGU_GLINK_ITEM_TX           479u
#define DAGU_GLINK_ITEM_RX           480u

/* SMP2P entry names: the outbound item carries "master-kernel", the inbound one
 * "slave-kernel" (the name the ADSP gives its own side). */
#define DAGU_SMP2P_ENTRY_OUT         "master-kernel"
#define DAGU_SMP2P_ENTRY_IN          "slave-kernel"

/* Bits of the inbound "slave-kernel" entry. */
#define DAGU_SMP2P_BIT_FATAL         (1u << 0)
#define DAGU_SMP2P_BIT_READY         (1u << 1)
#define DAGU_SMP2P_BIT_HANDOVER      (1u << 2)
#define DAGU_SMP2P_BIT_STOP_ACK      (1u << 3)

/* ---- Tertiary TDM (four CS35L41, 48 kHz / 16-bit / 2ch per RX pair) ---- */
#define DAGU_TDM_TERT_RX0_DAI        0x9020u       /* msm-dai-q6-tdm.36896 */
#define DAGU_TDM_TERT_RX1_DAI        0x9022u       /* msm-dai-q6-tdm.36898 */

/* ---- Boot-arg mask: one bit per audio bring-up phase ---- */
#define DAGU_AUDIO_MASK_ADSP_SURVEY  1u            /* read-only SMEM/SMP2P/QMP survey */
#define DAGU_AUDIO_MASK_AMP_PROBE    2u            /* read the four CS35L41 ids */
#define DAGU_AUDIO_MASK_ADSP_BOOT    4u            /* PAS authenticate + boot the ADSP */
#define DAGU_AUDIO_MASK_HAL          8u            /* publish the CoreAudio HAL */

#ifdef __cplusplus
}
#endif

#endif /* DAGU_AUDIO_BOARD_H */

/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* dagu (Xiaomi Pad 5 Pro 12.4, SM8250-AC) M2 audio subsystem hardware constants.
 *
 * Everything the ADSP bring-up needs that is board specific and not derivable from a
 * register read: the ADSP PAS/SSCTL identity, the firmware carveout, the SMMU stream
 * matching the LPASS audio devices, the IPCC/GIC doorbell, the SMEM/TOCSR/SMP2P/GLINK
 * item ids of the APPS<->ADSP link, the AOSS QMP and RPMh/RSC windows, the tertiary TDM
 * DAI ids of the four CS35L41, the Bolero VA/TX macro and the LPI DMIC capture block, and
 * the boot-arg bits that gate each phase.
 *
 * The values are shared with the j716f reference board (same SM8250 LPASS block); the
 * carveout, PAS id and the TDM DAI ids are dagu specific. No code; the only non-type header
 * is the shared ABI (DaguAudioAbi.h) so the capture channel count has one source of truth. */
#ifndef DAGU_AUDIO_BOARD_H
#define DAGU_AUDIO_BOARD_H

#include "types.h"
#include "DaguAudioAbi.h"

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

/* ---- Bolero VA/TX macro + LPASS LPI (DMIC) capture (Phase E) ----
 *
 * The LPI pinctrl is its own block, separate from the main TLMM: lpi_pinctrl@33c0000 with a
 * 0x1000 stride per LPI GPIO (qcom,lpi-offset-tbl), so the DMIC clock/data pins are addressed
 * there and never through the TLMM formula. */
#define DAGU_LPASS_LPI_TLMM_BASE      0x033C0000ULL   /* fdt.dts:35036 lpi_pinctrl@33c0000 */
#define DAGU_LPASS_LPI_TLMM_SIZE      0xE000u         /* 14 LPI GPIOs x 0x1000 stride */
#define DAGU_LPASS_LPI_STRIDE         0x1000u
#define DAGU_LPASS_VA_MACRO_BASE      0x03370000ULL   /* fdt.dts:34955 va-macro@3370000 */
#define DAGU_LPASS_VA_MACRO_SIZE      0x1000u
#define DAGU_LPASS_TX_MACRO_BASE      0x03220000ULL   /* fdt.dts:34818 tx-macro@3220000 */
#define DAGU_LPASS_TX_MACRO_SIZE      0x1000u

/* DMIC01 = clock on LPI GPIO 6 / data on 7, DMIC23 = clock on 8 / data on 9, function
 * "func1" (fdt.dts:36781-36890). */
#define DAGU_LPI_GPIO_DMIC01_CLK      6u
#define DAGU_LPI_GPIO_DMIC01_DATA     7u
#define DAGU_LPI_GPIO_DMIC23_CLK      8u
#define DAGU_LPI_GPIO_DMIC23_DATA     9u

/* Bolero capture defaults. DIV_2P4M is driven by the stock DT's tx-dmic-sample-rate = 2.4 MHz;
 * the MCLK root is the LPASS audio clock at 19.2 MHz, with 9.6 MHz as the legal fallback root.
 *
 * DECIMATOR is 0 (DEC0), not 2. Two reasons, both from the vendor stack:
 *   - The single-channel paths the vendor actually ships (`va-enroll-mic`, `speaker-mic`) all
 *     run `TX_CDC_DMA_TX_3` with decimator DEC0 and active_channels_mask 0x01. The pair
 *     "num_channels = 1, mask = 0x04" (DEC2) does not exist anywhere in the vendor code.
 *   - DEC0's register block starts at 0x0400/0x0100, so it is also the block every vendor
 *     reset value and the `bolero_clear_amic_tx_hold()` fixup assume. */
#define DAGU_BOLERO_DECIMATOR         0u
#define DAGU_BOLERO_DMIC_DIV_2P4M     2u
#define DAGU_BOLERO_MCLK_HZ           19200000u
#define DAGU_BOLERO_MCLK_FALLBACK_HZ  9600000u

/* PCM capture endpoints: TX_CODEC_DMA_TX_3 is the bolero TX macro backend the stock DT wires
 * the four AMICs (WCD938x) to (fdt.dts:34536); VA_CODEC_DMA_TX_0 is the VA macro path
 * (fdt.dts:34451). */
#define DAGU_AUDIO_MIC_PORT           0xB037u         /* TX_CODEC_DMA_TX_3 */
#define DAGU_AUDIO_VA_MIC_PORT        0xB021u         /* VA_CODEC_DMA_TX_0 */
#define DAGU_AUDIO_MIC_DMIC_COUNT     4u
#define DAGU_AUDIO_MIC_SAMPLE_RATE    48000u
#define DAGU_AUDIO_MIC_BITS           16u
/* Output ring (DAGU_AUDIO_MEM_OUT_RING) is the native 4ch J120 AURotationShading order
 * (ch0=BL, ch1=BR, ch2=TL, ch3=TR) published by DaguAudioAbi.h; the M2 tertiary TDM has four
 * fixed hardware slots (slot0=BR, slot1=BL, slot2=TL, slot3=TR), so the kernel maps
 * tdm = {ring[1], ring[0], ring[2], ring[3]}. The ring byte count derives from the channel
 * count: 65536 * 4 * 2 = 512 KiB. */
#define DAGU_AUDIO_OUT_RING_CHANNELS  DAGU_AUDIO_OUT_CHANNELS
#define DAGU_AUDIO_TDM_SLOTS          4u
/* HAL capture (DAGU_AUDIO_SEL_START_IN) is the native 2ch pair published by DaguAudioAbi.h:
 * ch0 = Top/AMIC5 (WCD ADC4, SWR ADC3) -> Bolero DEC0, ch1 = Main/AMIC1 (WCD ADC1, SWR ADC0)
 * -> Bolero DEC1, both on Q6AFE port 0xB037. */
#define DAGU_AUDIO_CAP_CHANNELS       DAGU_AUDIO_IN_CHANNELS
/* `audio.mic` / `audio.cap` single-mic diagnostic: one WCD938x ADC into Bolero DEC0, mono. */
#define DAGU_AUDIO_MIC_CHANNELS       1u

/* ---- Boot-arg mask: one bit per audio bring-up phase ---- */
#define DAGU_AUDIO_MASK_ADSP_SURVEY  1u            /* read-only SMEM/SMP2P/QMP survey */
#define DAGU_AUDIO_MASK_AMP_PROBE    2u            /* read the four CS35L41 ids */
#define DAGU_AUDIO_MASK_ADSP_BOOT    4u            /* PAS authenticate + boot the ADSP */
#define DAGU_AUDIO_MASK_HAL          8u            /* publish the CoreAudio HAL */

#ifdef __cplusplus
}
#endif

#endif /* DAGU_AUDIO_BOARD_H */

/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* QDSP6 APR v2 codec and the Q6AFE/Q6ADM/Q6ASM command builders for dagu (SM8250-AC).
 *
 * Everything here is byte-exact little endian wire format for the "apr_audio_svc" GLINK
 * channel (DaguAudioBoard.h: SMEM items 478/479/480, APR channel name in QcomGlink.h).
 * Pure C: no IOKit, no MMIO, no logging, no allocation, no globals. The host test
 * (tests/audio_glink_apr_test.cpp) pins every layout below.
 *
 * Source of truth for every constant and structure (verified, not copied blind):
 *   refs/dagu/vendor_qcom_opensource_audio-kernel/include/dsp/apr_audio-v2.h
 *   refs/dagu/vendor_qcom_opensource_audio-kernel/include/ipc/apr.h
 *
 * Phase B live probe
 * ------------------
 * dagu_q6afe_build_probe_get_param_v2() sends AFE_PORT_CMD_GET_PARAM_V2 (0x000100F0,
 * apr_audio-v2.h:5372; struct afe_port_cmd_get_param_v2 at :5378) against the tertiary
 * TDM RX0 port with AFE_MODULE_AUDIO_DEV_INTERFACE / AFE_PARAM_ID_TDM_CONFIG. It is a
 * read-only query ("Maximum data size of the parameter ID/module ID combination"), so it
 * cannot disturb the audio path, and the ADSP always answers it: with
 * AFE_PORT_CMDRSP_GET_PARAM_V2 (0x00010106, apr_audio-v2.h:5403) on success, or with
 * APR_BASIC_RSP_RESULT (0x000110E8) carrying our opcode when the port/parameter is not
 * ready (q6afe.c:1139-1146 documents exactly that split). Either reply proves that APR
 * v2, Q6AFE and the ADSP scheduler are alive; dagu_apr_decode_probe_rsp() accepts both.
 *
 * Phase C pre-wired commands
 * --------------------------
 * Q6AFE: AFE_PORT_CMD_SET_PARAM_V2 (0x000100EF) carrying AFE_PARAM_ID_TDM_CONFIG
 * (0x0001029D, apr_audio-v2.h:3621; struct afe_param_id_tdm_cfg at :3645) and
 * AFE_PARAM_ID_PORT_SLOT_MAPPING_CONFIG (0x00010297, apr_audio-v2.h:3757; struct
 * afe_param_id_slot_mapping_cfg at :3777) under AFE_MODULE_TDM (0x0001028A, :3752), then
 * AFE_PORT_CMD_DEVICE_START/STOP (0x000100E5/:5164, 0x000100E6/:5181).
 * Q6ADM: DEVICE_OPEN_V5 (0x00010326, :196; struct at :290), MATRIX_MAP_ROUTINGS_V5
 * (0x00010325, :132; struct at :176), DEVICE_CLOSE_V5 (0x00010327, :608).
 * Q6ASM: OPEN_WRITE_V3 (0x00010DB3, :7870), SHARED_MEM_MAP_REGIONS (0x00010D92, :7654),
 * MEDIA_FMT_UPDATE_V2 + ASM_MEDIA_FMT_MULTI_CHANNEL_PCM_V2 (0x00010D98/:5946,
 * 0x00010DA5/:5930), SESSION_RUN_V2 (0x00010DAA, :7667), DATA_WRITE_V2 (0x00010DAB,
 * :7245), STREAM_CLOSE (0x00010BCD, :8385).
 *
 * The dagu defaults for the tertiary TDM frame come from _work/modules/audio/s0-facts.md
 * §3.1 (stock FDT fdt.dts:37235-37246): 48 kHz, 4 slots x 32 bit, 16-bit samples, sync
 * mode 0 (short sync bit), sync source 1 (internal), inverted sync, one BCLK data delay.
 * The per-amplifier slot mapping is still uncalibrated (s0-facts §4.2 C-1), so the offset
 * table is an explicit argument, not a hard-coded guess. */
#ifndef DAGU_Q6_APR_H
#define DAGU_Q6_APR_H

#include "types.h"
/* The generic GLINK protocol engine moved to package/_Qcom/ipc/QcomGlink.{h,c} (Wave 2,
 * libDaguQcom.a). The APR half of it - the channel name and its intent pool - is a client
 * protocol detail and lives at the bottom of this header instead. */
#include "soc/Qcom/ipc/QcomGlink.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---------------- APR v2 framing (include/ipc/apr.h) ---------------- */
#define DAGU_APR_HDR_BYTES        20u
#define DAGU_APR_HDR_WORDS        5u
#define DAGU_APR_PKT_VER          0u

#define DAGU_APR_MSG_TYPE_EVENT   0u
#define DAGU_APR_MSG_TYPE_CMD_RSP 1u
#define DAGU_APR_MSG_TYPE_SEQ_CMD 2u
#define DAGU_APR_MSG_TYPE_NSEQ_CMD 3u

/* hdr_field: msg type[9:8], header words[7:4], version[3:0]. */
#define DAGU_APR_HDR_FIELD(mt, words, ver) \
    ((UINT16)((((UINT32)(mt) & 0x3u) << 8) | (((UINT32)(words) & 0xFu) << 4) | ((UINT32)(ver) & 0xFu)))
#define DAGU_APR_SEQ_CMD_HDR \
    DAGU_APR_HDR_FIELD(DAGU_APR_MSG_TYPE_SEQ_CMD, DAGU_APR_HDR_WORDS, DAGU_APR_PKT_VER)

/* Domains and services (apr.h:63-82). */
#define DAGU_APR_DOMAIN_ADSP      4u
#define DAGU_APR_DOMAIN_APPS      5u
#define DAGU_APR_SVC_ADSP_CORE    3u
#define DAGU_APR_SVC_CORE         0x03u /* APR_SVC_ADSP_CORE: Q6CORE / AVCS */
#define DAGU_APR_SVC_AFE          4u
#define DAGU_APR_SVC_ASM          7u
#define DAGU_APR_SVC_ADM          8u

/* Responses (apr.h:55-56). */
#define DAGU_APR_RSP_ACCEPTED         0x000100BEu
#define DAGU_APR_BASIC_RSP_RESULT     0x000110E8u
/* The QDSP6 APRV2 header calls the same opcode APRV2_IBASIC_RSP_RESULT. */
#define DAGU_APR_IBASIC_RSP_RESULT    DAGU_APR_BASIC_RSP_RESULT

/* ---------------- Q6AFE (apr_audio-v2.h) ---------------- */
#define DAGU_AFE_MODULE_AUDIO_DEV_INTERFACE 0x0001020Cu /* :2543 */
#define DAGU_AFE_MODULE_TDM                 0x0001028Au /* :3752 */
#define DAGU_AFE_PARAM_ID_TDM_CONFIG        0x0001029Du /* :3621 */
#define DAGU_AFE_PARAM_ID_PORT_SLOT_MAPPING_CONFIG 0x00010297u /* :3757 */
#define DAGU_AFE_API_VERSION_TDM_CONFIG     1u
#define DAGU_AFE_API_VERSION_SLOT_MAPPING_CONFIG 1u
#define DAGU_AFE_MAX_SLOTS                  8u
#define DAGU_AFE_SLOT_MAPPING_OFFSET_INVALID 0xFFFFu

#define DAGU_AFE_CMD_SET_PARAM_V2   0x000100EFu /* :2025, struct :2026 */
#define DAGU_AFE_CMD_DEVICE_START   0x000100E5u /* :5164 */
#define DAGU_AFE_CMD_DEVICE_STOP    0x000100E6u /* :5181 */
#define DAGU_AFE_CMD_GET_PARAM_V2   0x000100F0u /* :5372, struct :5378 */
#define DAGU_AFE_CMDRSP_GET_PARAM_V2 0x00010106u /* :5403 */

#define DAGU_AFE_PORT_TERT_TDM_RX0  0x9020u /* fdt.dts:37239 port id; == DAI 36896 */
#define DAGU_AFE_PORT_TERT_TDM_RX1  0x9022u
#define DAGU_AFE_PORT_SAMPLE_RATE_48K 48000u

/* ---- Phase E capture (Bolero VA/TX macro over LPASS LPI DMIC) ----
 * The two CODEC_DMA TX ports are the stock DT's bolero TX macro (0xB037) and VA macro (0xB021)
 * DMA backends; the values match J716fQ6Apr.h byte-for-byte. */
#define DAGU_AFE_PORT_TX_CODEC_DMA_TX_3      0xB037u
#define DAGU_AFE_PORT_VA_CODEC_DMA_TX_0      0xB021u

/* Remote LPASS hardware vote: the ADSP requires an explicit vote on the macro/dcodec block
 * before that block can be configured, and answers with an opaque client_handle that the
 * matching devote carries back. */
#define DAGU_AFE_CMD_LPASS_HW_VOTE           0x000100F4u
#define DAGU_AFE_CMDRSP_LPASS_HW_VOTE        0x000100F5u
#define DAGU_AFE_CMD_LPASS_HW_DEVOTE         0x000100F6u
#define DAGU_AFE_LPASS_HW_MACRO_BLOCK        3u
#define DAGU_AFE_LPASS_HW_DCODEC_BLOCK       4u
#define DAGU_AFE_API_VERSION_CODEC_DMA_CONFIG 1u
#define DAGU_AFE_PARAM_CODEC_DMA_CONFIG      0x000102B8u

/* LPASS clock ids of the two capture cores. */
#define DAGU_AFE_CLK_ID_VA_CORE_MCLK         0x0000030Bu
#define DAGU_AFE_CLK_ID_TX_CORE_MCLK         0x0000030Cu
#define DAGU_AFE_CLK_ID_TX_CORE_NPL_MCLK     0x0000030Du
#define DAGU_AFE_CLK_ID_VA_CORE_2X_MCLK      0x00000310u

/* ---- Q6AFE clock set (AFE_SVC_CMD_SET_PARAM): the bit clock behind DEVICE_START ----
 *
 * A TDM port does not clock itself: DEVICE_START only routes data once the LPASS clock for the
 * block is enabled, so Phase C sends AFE_MODULE_CLOCK_SET / AFE_PARAM_ID_CLOCK_SET with
 * struct afe_clk_set first. Sources:
 *   apr_audio-v2.h:12078  Q6AFE_LPASS_CLK_ID_TER_TDM_IBIT = 0x204
 *   apr_audio-v2.h:12149  struct afe_clk_set: u32 minor, u32 clk_id, u32 clk_freq_in_hz,
 *                         u16 clk_attri, u16 clk_root, u32 enable (20 packed bytes)
 *   apr_audio-v2.h:12239  AFE_PARAM_ID_CLOCK_SET = 0x00010290, module 0x0001028F (:12238)
 *   apr_audio-v2.h:12139  Q6AFE_LPASS_CLK_ATTRIBUTE_COUPLE_NO = 0x1 (NOT 0x5: 0x4 is
 *                         INVERT_COUPLE_NO, there is no 0x5 for this field)
 *   q6afe.c:8957 afe_set_lpass_clk_cfg() -> q6afe_svc_pack_and_set_param_in_band(), i.e. the
 *                         *service* SET_PARAM (0x000100F3), not AFE_PORT_CMD_SET_PARAM_V2.
 *
 * The 6.144 MHz is the TDM frame's own bit clock: 48 kHz x 4 slots x 32-bit slots. It is not
 * 48 kHz x 4 x 16: the slot width, not the sample width, sets the BCLK the amplifiers lock to. */
#define DAGU_AFE_CMD_SVC_SET_PARAM   0x000100F3u /* :11808 */
#define DAGU_AFE_MODULE_CLOCK_SET    0x0001028Fu /* :12238 */
#define DAGU_AFE_PARAM_ID_CLOCK_SET  0x00010290u /* :12239 */
#define DAGU_AFE_API_VERSION_CLOCK_SET 1u         /* Q6AFE_LPASS_CLK_CONFIG_API_VERSION */
#define DAGU_AFE_CLK_ATTRI_COUPLE_NO 1u
#define DAGU_AFE_CLK_ROOT_DEFAULT    0u
#define DAGU_AFE_LPASS_CLK_ID_TER_TDM_IBIT 0x204u
#define DAGU_AFE_LPASS_CLK_ID_TER_TDM_EBIT 0x205u

/* The tertiary TDM frame this board runs: four 32-bit slots at 48 kHz, 16-bit samples inside
 * them (so slot_width / bit_width are the two different numbers that matter). */
#define DAGU_AFE_TDM_SLOTS          4u
#define DAGU_AFE_TDM_SLOT_WIDTH     32u
#define DAGU_AFE_TDM_MAX_CHANNELS   4u
#define DAGU_AFE_TDM_BCLK_HZ        (DAGU_AFE_PORT_SAMPLE_RATE_48K * DAGU_AFE_TDM_SLOTS * \
                                     DAGU_AFE_TDM_SLOT_WIDTH) /* 6,144,000 Hz */
#define DAGU_AFE_TDM_SLOT_MASK_ALL  0xFu
/* Byte offset of each slot inside one frame, and the SLOT_MAPPING_CONFIG offsets built from
 * them (msm-dai-q6-v2.c:9552 tdm_param_set_slot_mask: slot = offset / (slot_width / 8)). */
#define DAGU_AFE_TDM_SLOT_BYTES     (DAGU_AFE_TDM_SLOT_WIDTH / 8u)
/* struct afe_param_id_tdm_cfg enums (apr_audio-v2.h:3623-3640, 2553). */
#define DAGU_AFE_LINEAR_PCM_DATA          0u
#define DAGU_AFE_TDM_SHORT_SYNC_BIT_MODE  0u
#define DAGU_AFE_TDM_LONG_SYNC_MODE       1u
#define DAGU_AFE_TDM_SHORT_SYNC_SLOT_MODE 2u
#define DAGU_AFE_TDM_SYNC_SRC_EXTERNAL    0u
#define DAGU_AFE_TDM_SYNC_SRC_INTERNAL    1u
#define DAGU_AFE_TDM_CTRL_DATA_OE_DISABLE 0u
#define DAGU_AFE_TDM_CTRL_DATA_OE_ENABLE  1u
#define DAGU_AFE_TDM_SYNC_NORMAL          0u
#define DAGU_AFE_TDM_SYNC_INVERT          1u
#define DAGU_AFE_TDM_DATA_DELAY_0_BCLK    0u
#define DAGU_AFE_TDM_DATA_DELAY_1_BCLK    1u
#define DAGU_AFE_TDM_DATA_DELAY_2_BCLK    2u

/* ---------------- Q6ADM (apr_audio-v2.h) ---------------- */
#define DAGU_ADM_CMD_MATRIX_MAP_ROUTINGS_V5 0x00010325u /* :132, struct :176 */
#define DAGU_ADM_CMD_DEVICE_OPEN_V5         0x00010326u /* :196, struct :290 */
#define DAGU_ADM_CMD_DEVICE_CLOSE_V5        0x00010327u /* :608 */
#define DAGU_ADM_CMDRSP_DEVICE_OPEN_V5      0x00010329u /* :715 */
#define DAGU_ADM_CMD_SHARED_MEM_MAP_REGIONS    0x00010322u /* :128, struct :5517/:5564 */
#define DAGU_ADM_CMDRSP_SHARED_MEM_MAP_REGIONS 0x00010323u /* :129, struct :5603 */
#define DAGU_ADM_CMD_SHARED_MEM_UNMAP_REGIONS  0x00010324u /* :130, struct :5588 */
#define DAGU_ADM_CMD_SET_PP_PARAMS_V5          0x00010328u /* :611, struct :620/:854 */
#define DAGU_ADM_CMD_ADD_TOPOLOGIES            0x00010335u /* :10817, struct :10820 */
#define DAGU_ADM_CMD_SET_PP_PARAMS_V6          0x0001035Du /* :612 */
#define DAGU_ADM_PARAM_HDR_V3_BYTES            16u         /* struct param_hdr_v3 :89 */
#define DAGU_ADM_SHMEM8_4K_POOL                3u          /* ADSP_MEMORY_MAP_SHMEM8_4K_POOL :5480 */
#define DAGU_ADM_NULL_COPP_TOPOLOGY         0x00010312u /* :5490 */
#define DAGU_ADM_LEGACY_DEVICE_SESSION      0u
#define DAGU_ADM_END_POINT_ID_2_IGNORE      0xFFFFu
#define DAGU_ADM_COPP_OPEN_RX               1u /* mode_of_operation */
#define DAGU_ADM_COPP_OPEN_TX_LIVE          2u
#define DAGU_ADM_MATRIX_AUDIO_RX            0u
#define DAGU_ADM_MATRIX_AUDIO_TX            1u

/* ---------------- AVCS / Q6CORE (include/ipc/q6core.h:105-124) ---------------- */
#define DAGU_AVCS_CMD_REGISTER_TOPOLOGIES        0x00012923u
#define DAGU_AVCS_CMD_SHARED_MEM_MAP_REGIONS     0x00012924u
#define DAGU_AVCS_CMDRSP_SHARED_MEM_MAP_REGIONS  0x00012925u
#define DAGU_AVCS_CMD_SHARED_MEM_UNMAP_REGIONS   0x00012926u

/* ---------------- Q6ASM (apr_audio-v2.h) ---------------- */
#define DAGU_ASM_CMD_OPEN_WRITE_V3      0x00010DB3u /* :7870 */
#define DAGU_ASM_CMD_OPEN_READ_V3       0x00010DB4u
#define DAGU_ASM_CMD_SHARED_MEM_MAP_REGIONS 0x00010D92u /* :7654 */
#define DAGU_ASM_CMDRSP_SHARED_MEM_MAP  0x00010D93u /* :7655 */
#define DAGU_ASM_CMD_SHARED_MEM_UNMAP   0x00010D94u
#define DAGU_ASM_DATA_CMD_MEDIA_FMT_UPD_V2 0x00010D98u /* :5946 */
#define DAGU_ASM_DATA_EVENT_WRITE_DONE_V2 0x00010D99u /* :7383 */
#define DAGU_ASM_MEDIA_FMT_MULTI_CHANNEL_PCM_V2 0x00010DA5u /* :5930 */
#define DAGU_ASM_SESSION_CMD_RUN_V2     0x00010DAAu /* :7667 */
#define DAGU_ASM_DATA_CMD_WRITE_V2      0x00010DABu /* :7245 */
#define DAGU_ASM_STREAM_CMD_CLOSE       0x00010BCDu /* :8385 */
#define DAGU_ASM_NULL_POPP_TOPOLOGY     0x00010C68u /* :5489 */
#define DAGU_ASM_SHMEM8_4K_POOL         3u
#define DAGU_ASM_END_POINT_DEVICE_MATRIX 0u

/* ---- Phase E read (capture) stream commands ---- */
#define DAGU_ASM_STREAM_CMD_SET_ENCDEC_PARAM 0x00010C10u
#define DAGU_ASM_PARAM_ENC_CFG_BLK_V2        0x00010DA3u
#define DAGU_ASM_DATA_EVENT_READ_DONE_V2     0x00010D9Au
#define DAGU_ASM_DATA_CMD_READ_V2            0x00010DACu
#define DAGU_ASM_STREAM_CMD_OPEN_READ_V3     0x00010DB4u /* == DAGU_ASM_CMD_OPEN_READ_V3 */

/* PCM channel mapping ids (apr_audio-v2.h:5793-5817). */
#define DAGU_PCM_CHANNEL_FL 1u
#define DAGU_PCM_CHANNEL_FR 2u
#define DAGU_PCM_CHANNEL_FC 3u
#define DAGU_PCM_CHANNEL_LS 4u
#define DAGU_PCM_CHANNEL_RS 5u
#define DAGU_PCM_CHANNEL_LFE 6u
#define DAGU_PCM_CHANNEL_LB 8u
#define DAGU_PCM_CHANNEL_RB 9u
/* ---------------- parsed incoming packet ---------------- */
typedef struct {
    UINT16 hdr_field;
    UINT16 pkt_size;
    UINT8  src_svc;
    UINT8  src_domain;
    UINT16 src_port;
    UINT8  dest_svc;
    UINT8  dest_domain;
    UINT16 dest_port;
    UINT32 token;
    UINT32 opcode;
    const UINT8 *payload;
    UINT32 payload_size;
} DaguAprMsg;

typedef struct {
    UINT32 cmd_opcode;
    UINT32 status;
} DaguAprBasicRsp;

typedef struct {
    UINT32 status;
    UINT16 copp_id;
} DaguAprAdmOpenRsp;

typedef struct {
    UINT32 mem_map_handle;
} DaguAprAsmMapRsp;

typedef struct {
    UINT32 buf_addr_lsw;
    UINT32 buf_addr_msw;
    UINT32 mem_map_handle;
    UINT32 status;
} DaguAprAsmWriteDone;

/* ASM_DATA_EVENT_READ_DONE_V2 (struct asm_data_event_read_done_v2, apr_audio-v2.h:7409):
 * status plus the shared-memory buffer the ADSP just filled. The full event is 44 bytes and
 * carries timestamp_lsw/timestamp_msw/flags at +24/+28/+32 (not exposed here) before
 * num_frames(+36) and seq_id(+40); the decoder also accepts the 24-byte prefix, in which case
 * num_frames and seq_id stay 0. */
typedef struct {
    UINT32 status;
    UINT32 buf_addr_lsw;
    UINT32 buf_addr_msw;
    UINT32 mem_map_handle;
    UINT32 total_size;
    UINT32 offset;
    UINT32 num_frames;
    UINT32 seq_id;
} DaguAprAsmReadDone;

/* AFE_CMDRSP_LPASS_HW_VOTE: the opaque handle the matching devote hands back. */
typedef struct {
    UINT32 client_handle;
} DaguAprAfeVoteRsp;

/* Phase B probe answer: either the AFE GET_PARAM response or a basic error response. */
typedef struct {
    UINT8  alive;    /* 1 when the packet answers the probe opcode with a real APR reply */
    UINT32 opcode;   /* the opcode the ADSP answered with */
    UINT32 command_opcode; /* for APR_BASIC_RSP_RESULT: the command it refers to */
    UINT32 status;   /* 0 = success; any other value is the APR/AFE error code */
} DaguAprProbeRsp;

/* Parse and decode. All return 0 on success, negative on a malformed/foreign packet. */
INT32 dagu_apr_parse(const UINT8 *buf, UINT32 length, DaguAprMsg *out);
INT32 dagu_apr_decode_basic_rsp(const DaguAprMsg *msg, DaguAprBasicRsp *out);
INT32 dagu_apr_decode_adm_open_rsp(const DaguAprMsg *msg, DaguAprAdmOpenRsp *out);
INT32 dagu_apr_decode_asm_map_rsp(const DaguAprMsg *msg, DaguAprAsmMapRsp *out);
INT32 dagu_apr_decode_asm_write_done(const DaguAprMsg *msg, DaguAprAsmWriteDone *out);
INT32 dagu_apr_decode_asm_read_done(const DaguAprMsg *msg, DaguAprAsmReadDone *out);
INT32 dagu_apr_decode_afe_vote_rsp(const DaguAprMsg *msg, DaguAprAfeVoteRsp *out);
INT32 dagu_apr_decode_probe_rsp(const DaguAprMsg *msg, DaguAprProbeRsp *out);

/* Phase B: read-only Q6AFE liveness probe (see the file comment for the sources). The
 * returned packet is a complete APR v2 sequence command, ready for qcom_glink_send().
 * param_size is the largest parameter the caller can accept back (TDM config: 36). */
UINT32 dagu_q6afe_build_probe_get_param_v2(UINT8 *dst, UINT32 cap, UINT32 token,
                                           UINT16 port_id, UINT32 module_id,
                                           UINT32 param_id, UINT16 param_size);

/* AFE_PORT_CMD_SET_PARAM_V2 with a caller-supplied parameter block (module/param + data).
 * The wire layout is struct afe_port_cmd_set_param_v2 (payload_size = 12 + param_bytes). */
UINT32 dagu_q6afe_build_set_param_v2(UINT8 *dst, UINT32 cap, UINT32 token, UINT16 port_id,
                                     UINT32 module_id, UINT32 param_id, const UINT8 *param,
                                     UINT16 param_bytes);

/* Tertiary TDM frame and per-channel slot mapping (Phase C order is TDM config -> slot
 * mapping -> device start; s0-facts.md §3.1). */
typedef struct {
    UINT32 num_channels;
    UINT32 sample_rate;
    UINT32 bit_width;
    UINT16 data_format;
    UINT16 sync_mode;
    UINT16 sync_src;
    UINT16 nslots_per_frame;
    UINT16 ctrl_data_out_enable;
    UINT16 ctrl_invert_sync_pulse;
    UINT16 ctrl_sync_data_delay;
    UINT16 slot_width;
    UINT32 slot_mask;
} DaguAfeTdmCfg;

typedef struct {
    UINT16 num_channel;
    UINT16 bit_width;
    UINT32 data_align_type;
    UINT16 offset[DAGU_AFE_MAX_SLOTS];
} DaguAfeSlotMap;

/* The stock-DT frame: 48 kHz, 4 x 32-bit slots, 16-bit samples, short-sync/internal/
 * inverted/one-BCLK-delay and slot_mask selecting the active slots (0x3 for L+R). */
VOID dagu_afe_tdm_default(UINT32 num_channels, UINT32 slot_mask, DaguAfeTdmCfg *out);
/* offsets: per-channel byte offset inside the frame, DAGU_AFE_SLOT_MAPPING_OFFSET_INVALID
 * for unused entries. */
VOID dagu_afe_slot_map_default(UINT16 channels, UINT16 bit_width, const UINT16 *offsets,
                               DaguAfeSlotMap *out);

UINT32 dagu_q6afe_build_tdm_config(UINT8 *dst, UINT32 cap, UINT32 token, UINT16 port_id,
                                   const DaguAfeTdmCfg *cfg);
UINT32 dagu_q6afe_build_slot_mapping(UINT8 *dst, UINT32 cap, UINT32 token, UINT16 port_id,
                                     const DaguAfeSlotMap *cfg);
UINT32 dagu_q6afe_build_device_start(UINT8 *dst, UINT32 cap, UINT32 token, UINT16 port_id,
                                     UINT8 start);

/* Q6ADM: open a playback COPP on the TDM endpoint, map an ASM session onto it, close. */
/* Same as dagu_q6adm_build_open_v5() but with a caller-chosen COPP topology_id, needed for
 * ACDB COPP calibration (the default builder always sends DAGU_ADM_NULL_COPP_TOPOLOGY). */
UINT32 dagu_q6adm_build_open_v5_topo(UINT8 *dst, UINT32 cap, UINT32 token, UINT16 endpoint_id,
                                     UINT16 mode_of_operation, UINT16 channels,
                                     UINT16 bits_per_sample, UINT32 sample_rate,
                                     UINT32 topology_id);
UINT32 dagu_q6adm_build_open_v5(UINT8 *dst, UINT32 cap, UINT32 token, UINT16 port_id,
                                UINT16 mode_of_operation, UINT16 channels, UINT16 bit_width,
                                UINT32 sample_rate);
UINT32 dagu_q6adm_build_matrix_map_v5(UINT8 *dst, UINT32 cap, UINT32 token, UINT32 matrix_id,
                                      UINT16 session_id, UINT16 copp_id);
UINT32 dagu_q6adm_build_close_v5(UINT8 *dst, UINT32 cap, UINT32 token, UINT16 port_id,
                                 UINT16 copp_id);

/* Q6ADM shared memory map/unmap (ADM_CMD_SHARED_MEM_MAP_REGIONS 0x00010322 /
 * ADM_CMDRSP_SHARED_MEM_MAP_REGIONS 0x00010323 / ADM_CMD_SHARED_MEM_UNMAP_REGIONS 0x00010324):
 * identical wire layout to the ASM pair, only the service differs. The map response decoder
 * reads the leading u32 mem_map_handle from the APR response payload (payload >= 4 bytes). */
UINT32 dagu_q6adm_build_mem_map(UINT8 *dst, UINT32 cap, UINT32 token, UINT64 phys_addr,
                                UINT32 region_bytes);
INT32 dagu_q6adm_parse_mem_map_rsp(const UINT8 *payload, UINT32 payload_len,
                                   UINT32 *out_handle);
UINT32 dagu_q6adm_build_mem_unmap(UINT8 *dst, UINT32 cap, UINT32 token, UINT32 mem_map_handle);

/* Q6ADM custom topology upload (ADM_CMD_ADD_TOPOLOGIES 0x00010335, out of band):
 * struct cmd_set_topologies is a 16-byte body carrying the shared-memory payload address, the
 * map handle returned by dagu_q6adm_build_mem_map() and the payload byte count. */
UINT32 dagu_q6adm_build_add_topologies(UINT8 *dst, UINT32 cap, UINT32 token, UINT64 phys_addr,
                                       UINT32 mem_map_handle, UINT32 payload_bytes);

/* Q6CORE / AVCS shared memory and topology registration, on APR_SVC_ADSP_CORE (0x03).
 * SM8250's ADSP rejects the legacy ADM_CMD_ADD_TOPOLOGIES (0x10335) with EBADPARAM and
 * instead expects AVCS_CMD_REGISTER_TOPOLOGIES (0x12923) over a CORE-service shared-memory
 * mapping. The wire bodies are identical to the ADM mem_map / add_topologies / mem_unmap
 * commands; only src_svc/dest_svc (CORE) and the opcodes differ. All ports are 0. */
UINT32 dagu_q6core_build_mem_map(UINT8 *dst, UINT32 cap, UINT32 token, UINT64 phys_addr,
                                 UINT32 region_bytes);
UINT32 dagu_q6core_build_mem_unmap(UINT8 *dst, UINT32 cap, UINT32 token, UINT32 mem_map_handle);
UINT32 dagu_q6core_build_register_topologies(UINT8 *dst, UINT32 cap, UINT32 token,
                                             UINT64 phys_addr, UINT32 mem_map_handle,
                                             UINT32 payload_bytes);

/* Q6ADM COPP post-processing params, out of band (ADM_CMD_SET_PP_PARAMS_V6 0x0001035D, and the
 * V5 fallback 0x00010328 for ADSPs without instance-ID support). The parameter block (a
 * 16-byte param_hdr_v3 followed by the COPP parameter payload) lives in the shared-memory
 * region; the command only carries its address, handle and byte count. dest_port is the COPP id. */
UINT32 dagu_q6adm_build_set_pp_params_v6_oob(UINT8 *dst, UINT32 cap, UINT32 token,
                                             UINT16 copp_id, UINT64 phys_addr,
                                             UINT32 mem_map_handle, UINT32 payload_bytes);
UINT32 dagu_q6adm_build_set_pp_params_v5_oob(UINT8 *dst, UINT32 cap, UINT32 token,
                                             UINT16 copp_id, UINT64 phys_addr,
                                             UINT32 mem_map_handle, UINT32 payload_bytes);

/* Q6ASM: session/stream = (session_id << 8) | stream_id. */
static inline UINT16 dagu_q6asm_port(UINT8 session_id, UINT8 stream_id)
{
    return (UINT16)(((UINT16)session_id << 8) | (UINT16)stream_id);
}

UINT32 dagu_q6asm_build_open_write_v3(UINT8 *dst, UINT32 cap, UINT32 token, UINT8 session_id,
                                      UINT8 stream_id, UINT16 bits_per_sample);
UINT32 dagu_q6asm_build_mem_map(UINT8 *dst, UINT32 cap, UINT32 token, UINT64 phys_addr,
                                UINT32 bytes);
UINT32 dagu_q6asm_build_mem_unmap(UINT8 *dst, UINT32 cap, UINT32 token, UINT32 mem_map_handle);
UINT32 dagu_q6asm_build_media_fmt_pcm_v2(UINT8 *dst, UINT32 cap, UINT32 token,
                                         UINT8 session_id, UINT8 stream_id, UINT16 channels,
                                         UINT16 bits_per_sample, UINT32 sample_rate);
UINT32 dagu_q6asm_build_run_v2(UINT8 *dst, UINT32 cap, UINT32 token, UINT8 session_id,
                               UINT8 stream_id);
UINT32 dagu_q6asm_build_write_v2(UINT8 *dst, UINT32 cap, UINT32 token, UINT8 session_id,
                                 UINT8 stream_id, UINT64 phys_addr, UINT32 mem_map_handle,
                                 UINT32 bytes, UINT32 seq_id);
UINT32 dagu_q6asm_build_close(UINT8 *dst, UINT32 cap, UINT32 token, UINT8 session_id,
                              UINT8 stream_id);
/* Phase E capture Q6ASM builders: read session open, the PCM encoder block config and the
 * per-buffer read command (the read-done event is decoded by
 * dagu_apr_decode_asm_read_done()). */
UINT32 dagu_q6asm_build_open_read_v3(UINT8 *dst, UINT32 cap, UINT32 token, UINT8 session_id,
                                    UINT8 stream_id, UINT16 bits_per_sample);
UINT32 dagu_q6asm_build_enc_cfg_pcm_v2(UINT8 *dst, UINT32 cap, UINT32 token, UINT8 session_id,
                                       UINT8 stream_id, UINT16 channels, UINT16 bits_per_sample,
                                       UINT32 sample_rate);
UINT32 dagu_q6asm_build_read_v2(UINT8 *dst, UINT32 cap, UINT32 token, UINT8 session_id,
                                UINT8 stream_id, UINT64 phys_addr, UINT32 mem_map_handle,
                                UINT32 buf_bytes, UINT32 seq_id);
/* AFE_SVC_CMD_SET_PARAM carrying struct afe_clk_set: the TDM bit clock, enable = 1 before
 * DEVICE_START and enable = 0 after DEVICE_STOP (clk_freq_in_hz / clk_attri / clk_root are
 * ignored by the ADSP when enable = 0, but the builder writes what the caller passed so the
 * teardown packet is byte-identical to the reference board's). 68 bytes total. */
UINT32 dagu_q6afe_build_clock_set(UINT8 *dst, UINT32 cap, UINT32 token, UINT32 clk_id,
                                  UINT32 freq_hz, UINT32 enable);

/* Phase E capture Q6AFE builders: one CODEC_DMA TX interface config and the two remote
 * LPASS hardware votes that must bracket any VA/TX macro access. */
UINT32 dagu_q6afe_build_cdc_dma_cfg(UINT8 *dst, UINT32 cap, UINT32 token, UINT16 port_id,
                                    UINT32 sample_rate, UINT16 bit_width, UINT16 num_channels,
                                    UINT16 active_ch_mask);
UINT32 dagu_q6afe_build_lpass_hw_vote(UINT8 *dst, UINT32 cap, UINT32 token, UINT32 hw_block_id,
                                      const CHAR8 *client_name);
UINT32 dagu_q6afe_build_lpass_hw_devote(UINT8 *dst, UINT32 cap, UINT32 token, UINT32 hw_block_id,
                                        UINT32 client_handle);

/* Phase C 4-channel TDM filler: DAGU_AFE_TDM_MAX_CHANNELS interleaved 16-bit channels per
 * frame, one sine of freq_hz on every channel whose bit is set in channel_mask (bit 0 = slot 0
 * = the first TDM slot) and digital silence on the others, so a single speaker can be tested by
 * masking the rest. peak_amp is clamped to [0, 16384] (-6 dBFS). `phase` is the 32-bit
 * accumulator carried across buffers (one per frame, so switching channel_mask mid-stream
 * never causes a phase jump). */
VOID dagu_audio_gen_tone_tdm_s16le(INT16 *dst, UINT32 frames, UINT32 sample_rate, UINT32 freq_hz,
                                   UINT32 channel_mask, INT16 peak_amp, UINT32 *phase);

/* Phase C test tone: 16-bit LE interleaved stereo (L then R), fixed-point quarter-wave
 * table. peak_amp is clamped to [0, 16384] (-6 dBFS) so an accidental full scale cannot
 * clip the CS35L41 path. phase_l/phase_r are 32-bit phase accumulators carried across
 * buffers for a glitch-free stream. */
VOID dagu_audio_gen_tone_s16le(INT16 *dst_stereo, UINT32 frames, UINT32 sample_rate,
                               UINT32 freq_l_hz, UINT32 freq_r_hz, INT16 peak_amp,
                               UINT32 *phase_l, UINT32 *phase_r);

/* ---------------- APR over GLINK: the "apr_audio_svc" transport channel ----------------
 *
 * qcom_glink_channel() (package/_Qcom/ipc/QcomGlink.h) only moves bytes: a channel's NAME, its
 * receive-intent size and its intent count belong to the client protocol on top. For audio that
 * protocol is QDSP6 APR v2, and the ADSP expects the literal name "apr_audio_svc" with a 512-byte
 * x 8 receive-intent pool on it, so both live here rather than in the shared engine (which used
 * to carry them and would otherwise know about audio).
 *
 * One QcomGlinkApr per link, static or embedded in the owner's state: it is the 4 KiB intent
 * pool. qcom_glink_open_apr() registers the channel with the same open_now semantics as
 * qcom_glink_channel() and remembers it in apr->channel (null when the link has no slot left). */
#define QCOM_GLINK_APR_CHANNEL         "apr_audio_svc"
#define QCOM_GLINK_APR_INTENT_BYTES    512u
#define QCOM_GLINK_APR_INTENT_COUNT    8u

typedef struct {
    UINT8             intent[QCOM_GLINK_APR_INTENT_BYTES * QCOM_GLINK_APR_INTENT_COUNT];
    QcomGlinkChannel *channel;
} QcomGlinkApr;

/* Registers "apr_audio_svc" with its 512-byte x 8 intent pool (QcomGlinkApr holds the storage). */
QcomGlinkChannel *qcom_glink_open_apr(QcomGlink *g, QcomGlinkApr *apr,
                                      const QcomGlinkClient *client, VOID *context,
                                      UINT8 open_now);
#ifdef __cplusplus
}
#endif
#endif /* DAGU_Q6_APR_H */

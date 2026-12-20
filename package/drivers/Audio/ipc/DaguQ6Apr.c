/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* APR v2 codec and Q6AFE/Q6ADM/Q6ASM command builders for dagu (see DaguQ6Apr.h).
 *
 * All multi-byte fields are little endian, all packets are a 20-byte APR v2 sequence
 * command header followed by the payload. Nothing here allocates, logs, or touches
 * hardware, so the same code runs in the host test and in the kernel build. */
#include "types.h"
#include "DaguQ6Apr.h"

static VOID put16(UINT8 *p, UINT16 v)
{
    p[0] = (UINT8)(v & 0xffu);
    p[1] = (UINT8)(v >> 8);
}

static VOID put32(UINT8 *p, UINT32 v)
{
    p[0] = (UINT8)(v & 0xffu);
    p[1] = (UINT8)((v >> 8) & 0xffu);
    p[2] = (UINT8)((v >> 16) & 0xffu);
    p[3] = (UINT8)(v >> 24);
}

static UINT16 get16(const UINT8 *p)
{
    return (UINT16)((UINT16)p[0] | (UINT16)((UINT16)p[1] << 8));
}

static UINT32 get32(const UINT8 *p)
{
    return (UINT32)p[0] | ((UINT32)p[1] << 8) | ((UINT32)p[2] << 16) | ((UINT32)p[3] << 24);
}

static VOID zero(UINT8 *p, UINT32 n)
{
    UINT32 i;
    for (i = 0; i < n; ++i) p[i] = 0;
}

/* Fills the 8-byte dev_channel_mapping block, mirroring q6adm.c:2560-2602 exact
 * channel order. Every slot is cleared first so that unused entries stay
 * PCM_CHANNEL_NULL (0) instead of whatever the caller left behind. */
static VOID fill_pcm_channel_map(UINT8 map[8], UINT16 channels)
{
    UINT32 i;
    for (i = 0; i < 8u; ++i) map[i] = 0u;
    switch (channels) {
    case 1u:
        map[0] = (UINT8)DAGU_PCM_CHANNEL_FC;
        break;
    case 2u:
        map[0] = (UINT8)DAGU_PCM_CHANNEL_FL;
        map[1] = (UINT8)DAGU_PCM_CHANNEL_FR;
        break;
    case 3u:
        map[0] = (UINT8)DAGU_PCM_CHANNEL_FL;
        map[1] = (UINT8)DAGU_PCM_CHANNEL_FR;
        map[2] = (UINT8)DAGU_PCM_CHANNEL_FC;
        break;
    case 4u:
        map[0] = (UINT8)DAGU_PCM_CHANNEL_FL;
        map[1] = (UINT8)DAGU_PCM_CHANNEL_FR;
        map[2] = (UINT8)DAGU_PCM_CHANNEL_LS;
        map[3] = (UINT8)DAGU_PCM_CHANNEL_RS;
        break;
    case 5u:
        map[0] = (UINT8)DAGU_PCM_CHANNEL_FL;
        map[1] = (UINT8)DAGU_PCM_CHANNEL_FR;
        map[2] = (UINT8)DAGU_PCM_CHANNEL_FC;
        map[3] = (UINT8)DAGU_PCM_CHANNEL_LS;
        map[4] = (UINT8)DAGU_PCM_CHANNEL_RS;
        break;
    case 6u:
        map[0] = (UINT8)DAGU_PCM_CHANNEL_FL;
        map[1] = (UINT8)DAGU_PCM_CHANNEL_FR;
        map[2] = (UINT8)DAGU_PCM_CHANNEL_LFE;
        map[3] = (UINT8)DAGU_PCM_CHANNEL_FC;
        map[4] = (UINT8)DAGU_PCM_CHANNEL_LS;
        map[5] = (UINT8)DAGU_PCM_CHANNEL_RS;
        break;
    case 8u:
        map[0] = (UINT8)DAGU_PCM_CHANNEL_FL;
        map[1] = (UINT8)DAGU_PCM_CHANNEL_FR;
        map[2] = (UINT8)DAGU_PCM_CHANNEL_LFE;
        map[3] = (UINT8)DAGU_PCM_CHANNEL_FC;
        map[4] = (UINT8)DAGU_PCM_CHANNEL_LS;
        map[5] = (UINT8)DAGU_PCM_CHANNEL_RS;
        map[6] = (UINT8)DAGU_PCM_CHANNEL_LB;
        map[7] = (UINT8)DAGU_PCM_CHANNEL_RB;
        break;
    default:
        /* 7 channels has no upstream mapping; leave the whole block NULL. */
        break;
    }
}

/* Fills a complete APR v2 sequence command header. */
static VOID wr_hdr(UINT8 *dst, UINT32 pkt_size, UINT8 svc, UINT16 src_port, UINT16 dest_port,
                   UINT32 token, UINT32 opcode)
{
    put16(dst + 0, DAGU_APR_SEQ_CMD_HDR);
    put16(dst + 2, (UINT16)pkt_size);
    dst[4] = svc;
    dst[5] = DAGU_APR_DOMAIN_APPS;
    put16(dst + 6, src_port);
    dst[8] = svc;
    dst[9] = DAGU_APR_DOMAIN_ADSP;
    put16(dst + 10, dest_port);
    put32(dst + 12, token);
    put32(dst + 16, opcode);
}

/* ---------------- parsing ---------------- */

INT32 dagu_apr_parse(const UINT8 *buf, UINT32 length, DaguAprMsg *out)
{
    UINT16 hdr_field, pkt_size;
    UINT32 hdr_bytes;
    if (!buf || !out || length < DAGU_APR_HDR_BYTES) return -1;
    hdr_field = get16(buf + 0);
    pkt_size = get16(buf + 2);
    hdr_bytes = ((UINT32)(hdr_field >> 4) & 0xFu) * 4u;
    if (hdr_bytes < DAGU_APR_HDR_BYTES || (UINT32)pkt_size < hdr_bytes || (UINT32)pkt_size > length)
        return -2;
    out->hdr_field = hdr_field;
    out->pkt_size = pkt_size;
    out->src_svc = buf[4];
    out->src_domain = buf[5];
    out->src_port = get16(buf + 6);
    out->dest_svc = buf[8];
    out->dest_domain = buf[9];
    out->dest_port = get16(buf + 10);
    out->token = get32(buf + 12);
    out->opcode = get32(buf + 16);
    out->payload = buf + hdr_bytes;
    out->payload_size = (UINT32)pkt_size - hdr_bytes;
    return 0;
}

INT32 dagu_apr_decode_basic_rsp(const DaguAprMsg *msg, DaguAprBasicRsp *out)
{
    if (!msg || !out || msg->opcode != DAGU_APR_BASIC_RSP_RESULT || msg->payload_size < 8u)
        return -1;
    out->cmd_opcode = get32(msg->payload + 0);
    out->status = get32(msg->payload + 4);
    return 0;
}

INT32 dagu_apr_decode_adm_open_rsp(const DaguAprMsg *msg, DaguAprAdmOpenRsp *out)
{
    if (!msg || !out || msg->opcode != DAGU_ADM_CMDRSP_DEVICE_OPEN_V5 || msg->payload_size < 8u)
        return -1;
    out->status = get32(msg->payload + 0);
    out->copp_id = get16(msg->payload + 4);
    return 0;
}

INT32 dagu_apr_decode_asm_map_rsp(const DaguAprMsg *msg, DaguAprAsmMapRsp *out)
{
    if (!msg || !out || msg->opcode != DAGU_ASM_CMDRSP_SHARED_MEM_MAP ||
        msg->payload_size < 4u)
        return -1;
    out->mem_map_handle = get32(msg->payload + 0);
    return 0;
}

INT32 dagu_apr_decode_asm_write_done(const DaguAprMsg *msg, DaguAprAsmWriteDone *out)
{
    if (!msg || !out || msg->opcode != DAGU_ASM_DATA_EVENT_WRITE_DONE_V2 ||
        msg->payload_size < 16u)
        return -1;
    out->buf_addr_lsw = get32(msg->payload + 0);
    out->buf_addr_msw = get32(msg->payload + 4);
    out->mem_map_handle = get32(msg->payload + 8);
    out->status = get32(msg->payload + 12);
    return 0;
}

INT32 dagu_apr_decode_asm_read_done(const DaguAprMsg *msg, DaguAprAsmReadDone *out)
{
    /* struct asm_data_event_read_done_v2 (apr_audio-v2.h:7409):
     *   u32 status, u32 buf_addr_lsw, u32 buf_addr_msw, u32 mem_map_handle,
     *   u32 total_size, u32 offset, u32 timestamp_lsw, u32 timestamp_msw, u32 flags,
     *   u32 num_frames, u32 seq_id.
     * q6asm accepts the 24-byte prefix on its own; num_frames / seq_id only exist in the
     * longer forms, so they are read conditionally. The struct is zeroed first so no stale
     * field of a previous event can leak into the caller's frame counters. */
    if (!msg || !out || msg->opcode != DAGU_ASM_DATA_EVENT_READ_DONE_V2 ||
        msg->payload_size < 24u)
        return -1;
    zero((UINT8 *)out, (UINT32)sizeof(*out));
    out->status         = get32(msg->payload + 0);
    out->buf_addr_lsw   = get32(msg->payload + 4);
    out->buf_addr_msw   = get32(msg->payload + 8);
    out->mem_map_handle = get32(msg->payload + 12);
    out->total_size     = get32(msg->payload + 16);
    out->offset         = get32(msg->payload + 20);
    if (msg->payload_size >= 40u) out->num_frames = get32(msg->payload + 36);
    if (msg->payload_size >= 44u) out->seq_id     = get32(msg->payload + 40);
    return 0;
}

INT32 dagu_apr_decode_afe_vote_rsp(const DaguAprMsg *msg, DaguAprAfeVoteRsp *out)
{
    /* AFE_CMDRSP_LPASS_HW_VOTE payload: the opaque client_handle of this vote. */
    if (!msg || !out || msg->opcode != DAGU_AFE_CMDRSP_LPASS_HW_VOTE || msg->payload_size < 4u)
        return -1;
    out->client_handle = get32(msg->payload + 0);
    return 0;
}

INT32 dagu_apr_decode_probe_rsp(const DaguAprMsg *msg, DaguAprProbeRsp *out)
{
    if (!msg || !out) return -1;
    out->alive = 0;
    out->opcode = msg->opcode;
    out->command_opcode = 0;
    out->status = 0;
    if (msg->opcode == DAGU_APR_BASIC_RSP_RESULT) {
        if (msg->payload_size < 8u) return -2;
        out->command_opcode = get32(msg->payload + 0);
        out->status = get32(msg->payload + 4);
        if (out->command_opcode != DAGU_AFE_CMD_GET_PARAM_V2) return -3;
        out->alive = 1;
        return 0;
    }
    if (msg->opcode == DAGU_AFE_CMDRSP_GET_PARAM_V2) {
        if (msg->payload_size < 4u) return -2;
        out->command_opcode = DAGU_AFE_CMD_GET_PARAM_V2;
        out->status = get32(msg->payload + 0);
        out->alive = 1;
        return 0;
    }
    return -3;
}

/* ---------------- Q6AFE ---------------- */

UINT32 dagu_q6afe_build_set_param_v2(UINT8 *dst, UINT32 cap, UINT32 token, UINT16 port_id,
                                     UINT32 module_id, UINT32 param_id, const UINT8 *param,
                                     UINT16 param_bytes)
{
    /* struct afe_port_cmd_set_param_v2: hdr(20) + port_id(2) + payload_size(2) +
     * mem_hdr(12) + param_hdr_v1(12) + param data. payload_size counts the param header
     * and the parameter data (q6afe.c q6afe_set_params_v2). */
    const UINT32 total = DAGU_APR_HDR_BYTES + 16u + 12u + (UINT32)param_bytes;
    UINT8 *p;
    if (!dst || param_bytes > 0xFFF0u || (param_bytes != 0u && !param)) return 0;
    if (cap < total) return 0;
    zero(dst, total);
    wr_hdr(dst, total, DAGU_APR_SVC_AFE, 0u, 0u, token, DAGU_AFE_CMD_SET_PARAM_V2);
    p = dst + DAGU_APR_HDR_BYTES;
    put16(p + 0, port_id);
    put16(p + 2, (UINT16)(12u + (UINT32)param_bytes)); /* payload_size */
    put32(p + 4, 0u);                                  /* mem_hdr.data_payload_addr_lsw */
    put32(p + 8, 0u);                                  /* mem_hdr.data_payload_addr_msw */
    put32(p + 12, 0u);                                 /* mem_hdr.mem_map_handle: in-band */
    p += 16;
    put32(p + 0, module_id);
    put32(p + 4, param_id);
    put16(p + 8, param_bytes);
    put16(p + 10, 0u);
    p += 12;
    if (param_bytes != 0u) {
        UINT32 i;
        for (i = 0; i < (UINT32)param_bytes; ++i) p[i] = param[i];
    }
    return total;
}

UINT32 dagu_q6afe_build_probe_get_param_v2(UINT8 *dst, UINT32 cap, UINT32 token,
                                           UINT16 port_id, UINT32 module_id,
                                           UINT32 param_id, UINT16 param_size)
{
    /* struct afe_port_cmd_get_param_v2: hdr(20) + port_id(2) + payload_size(2) +
     * mem_hdr(12) + module_id(4) + param_id(4) + param_hdr_v1(12) = 56 bytes. The module
     * and parameter also appear in the param header at the end (q6afe.c
     * q6afe_get_params_v2). payload_size = sizeof(param_hdr_v1) + param_size. */
    const UINT32 total = DAGU_APR_HDR_BYTES + 16u + 12u + 8u;
    UINT8 *p;
    if (!dst || cap < total) return 0;
    zero(dst, total);
    wr_hdr(dst, total, DAGU_APR_SVC_AFE, 0u, 0u, token, DAGU_AFE_CMD_GET_PARAM_V2);
    p = dst + DAGU_APR_HDR_BYTES;
    put16(p + 0, port_id);
    put16(p + 2, (UINT16)(12u + (UINT32)param_size));
    put32(p + 4, 0u);  /* in-band */
    put32(p + 8, 0u);
    put32(p + 12, 0u);
    put32(p + 16, module_id);
    put32(p + 20, param_id);
    put32(p + 24, module_id); /* param_hdr_v1.module_id */
    put32(p + 28, param_id);  /* param_hdr_v1.param_id */
    put16(p + 32, param_size);
    put16(p + 34, 0u);
    return total;
}

UINT32 dagu_q6afe_build_tdm_config(UINT8 *dst, UINT32 cap, UINT32 token, UINT16 port_id,
                                   const DaguAfeTdmCfg *cfg)
{
    /* struct afe_param_id_tdm_cfg (apr_audio-v2.h:3645, 36 bytes packed):
     *   u32 minor(1), u32 num_channels, u32 sample_rate, u32 bit_width,
     *   u16 data_format, u16 sync_mode, u16 sync_src, u16 nslots_per_frame,
     *   u16 ctrl_data_out_enable, u16 ctrl_invert_sync_pulse, u16 ctrl_sync_data_delay,
     *   u16 slot_width, u32 slot_mask. */
    UINT8 param[36];
    if (!cfg) return 0;
    zero(param, sizeof param);
    put32(param + 0, DAGU_AFE_API_VERSION_TDM_CONFIG);
    put32(param + 4, cfg->num_channels);
    put32(param + 8, cfg->sample_rate);
    put32(param + 12, cfg->bit_width);
    put16(param + 16, cfg->data_format);
    put16(param + 18, cfg->sync_mode);
    put16(param + 20, cfg->sync_src);
    put16(param + 22, cfg->nslots_per_frame);
    put16(param + 24, cfg->ctrl_data_out_enable);
    put16(param + 26, cfg->ctrl_invert_sync_pulse);
    put16(param + 28, cfg->ctrl_sync_data_delay);
    put16(param + 30, cfg->slot_width);
    put32(param + 32, cfg->slot_mask);
    return dagu_q6afe_build_set_param_v2(dst, cap, token, port_id,
                                        DAGU_AFE_MODULE_AUDIO_DEV_INTERFACE,
                                        DAGU_AFE_PARAM_ID_TDM_CONFIG, param,
                                        (UINT16)sizeof param);
}

UINT32 dagu_q6afe_build_slot_mapping(UINT8 *dst, UINT32 cap, UINT32 token, UINT16 port_id,
                                     const DaguAfeSlotMap *cfg)
{
    /* struct afe_param_id_slot_mapping_cfg (apr_audio-v2.h:3777, 28 bytes packed):
     *   u32 minor_version, u16 num_channel, u16 bitwidth, u32 data_align_type,
     *   u16 offset[8]. */
    UINT8 param[28];
    UINT32 i;
    if (!cfg) return 0;
    zero(param, sizeof param);
    put32(param + 0, DAGU_AFE_API_VERSION_SLOT_MAPPING_CONFIG);
    put16(param + 4, cfg->num_channel);
    put16(param + 6, cfg->bit_width);
    put32(param + 8, cfg->data_align_type);
    for (i = 0; i < DAGU_AFE_MAX_SLOTS; ++i) put16(param + 12u + 2u * i, cfg->offset[i]);
    return dagu_q6afe_build_set_param_v2(dst, cap, token, port_id, DAGU_AFE_MODULE_TDM,
                                        DAGU_AFE_PARAM_ID_PORT_SLOT_MAPPING_CONFIG, param,
                                        (UINT16)sizeof param);
}

UINT32 dagu_q6afe_build_device_start(UINT8 *dst, UINT32 cap, UINT32 token, UINT16 port_id,
                                     UINT8 start)
{
    /* struct afe_port_cmd_device_start/stop: hdr(20) + port_id(2) + reserved(2). */
    const UINT32 total = DAGU_APR_HDR_BYTES + 4u;
    if (!dst || cap < total) return 0;
    zero(dst, total);
    wr_hdr(dst, total, DAGU_APR_SVC_AFE, 0u, 0u, token,
           start ? DAGU_AFE_CMD_DEVICE_START : DAGU_AFE_CMD_DEVICE_STOP);
    put16(dst + DAGU_APR_HDR_BYTES + 0, port_id);
    put16(dst + DAGU_APR_HDR_BYTES + 2, 0u);
    return total;
}

UINT32 dagu_q6afe_build_clock_set(UINT8 *dst, UINT32 cap, UINT32 token, UINT32 clk_id,
                                  UINT32 freq_hz, UINT32 enable)
{
    /* struct afe_svc_cmd_set_param_v1 (apr_audio-v2.h:12413): hdr(20) + payload_size(4) +
     * mem_hdr(12) + struct param_hdr_v1(12) + struct afe_clk_set(20) = 68 bytes.
     *
     * v1 and v2 order payload_size and mem_hdr differently (v2 puts mem_hdr first), but both
     * put param_data at offset 36, which is why the reference board's packet (built as v1,
     * opcode 0x000100F3, J716fQ6Apr.c:140-176) and q6afe.c's v2 path are byte-compatible here.
     * This builder follows v1 exactly: payload_size at 20, mem_hdr zero at 24..35. */
    const UINT32 partial = DAGU_APR_HDR_BYTES + 4u + 12u;
    const UINT32 total = partial + 12u + 20u;
    UINT8 *p;
    if (!dst || cap < total) return 0u;
    zero(dst, total);
    wr_hdr(dst, total, DAGU_APR_SVC_AFE, 0u, 0u, token, DAGU_AFE_CMD_SVC_SET_PARAM);
    p = dst + DAGU_APR_HDR_BYTES;
    put32(p + 0, 12u + 20u); /* payload_size: param_hdr_v1 + afe_clk_set */
    put32(p + 4, 0u);        /* mem_hdr.data_payload_addr_lsw: in-band */
    put32(p + 8, 0u);        /* mem_hdr.data_payload_addr_msw */
    put32(p + 12, 0u);       /* mem_hdr.mem_map_handle */
    p += 16;
    put32(p + 0, DAGU_AFE_MODULE_CLOCK_SET);
    put32(p + 4, DAGU_AFE_PARAM_ID_CLOCK_SET);
    put16(p + 8, 20u);
    put16(p + 10, 0u);
    p += 12;
    put32(p + 0, DAGU_AFE_API_VERSION_CLOCK_SET);
    put32(p + 4, clk_id);
    put32(p + 8, freq_hz);
    put16(p + 12, (UINT16)DAGU_AFE_CLK_ATTRI_COUPLE_NO);
    put16(p + 14, (UINT16)DAGU_AFE_CLK_ROOT_DEFAULT);
    put32(p + 16, enable != 0u ? 1u : 0u);
    return total;
}

UINT32 dagu_q6afe_build_cdc_dma_cfg(UINT8 *dst, UINT32 cap, UINT32 token, UINT16 port_id,
                                    UINT32 sample_rate, UINT16 bit_width, UINT16 num_channels,
                                    UINT16 active_ch_mask)
{
    /* struct afe_param_id_cdc_dma_cfg (apr_audio-v2.h, 16 bytes packed):
     *   u32 minor_version, u32 sample_rate, u16 bit_width, u16 data_format,
     *   u16 num_channels, u16 active_ch_mask. A zero active_ch_mask means "the low
     *   num_channels bits", which is what a freshly opened DMIC port needs. */
    UINT8 param[16];
    UINT16 mask;
    if (num_channels == 0u || num_channels > 8u) return 0;
    mask = active_ch_mask != 0u ? active_ch_mask : (UINT16)((1u << num_channels) - 1u);
    zero(param, sizeof param);
    put32(param + 0, DAGU_AFE_API_VERSION_CODEC_DMA_CONFIG);
    put32(param + 4, sample_rate);
    put16(param + 8, bit_width);
    put16(param + 10, (UINT16)DAGU_AFE_LINEAR_PCM_DATA);
    put16(param + 12, num_channels);
    put16(param + 14, mask);
    return dagu_q6afe_build_set_param_v2(dst, cap, token, port_id,
                                        DAGU_AFE_MODULE_AUDIO_DEV_INTERFACE,
                                        DAGU_AFE_PARAM_CODEC_DMA_CONFIG, param,
                                        (UINT16)sizeof param);
}

UINT32 dagu_q6afe_build_lpass_hw_vote(UINT8 *dst, UINT32 cap, UINT32 token, UINT32 hw_block_id,
                                      const CHAR8 *client_name)
{
    /* struct afe_cmd_remote_lpass_core_hw_vote_request (12 bytes packed):
     *   u32 hw_block_id, CHAR8 client_name[8] (NUL padded, at most 7 characters). */
    const UINT32 total = DAGU_APR_HDR_BYTES + 12u;
    UINT8 *p;
    UINT32 i;
    if (!dst || cap < total) return 0;
    zero(dst, total);
    wr_hdr(dst, total, DAGU_APR_SVC_AFE, 0u, 0u, token, DAGU_AFE_CMD_LPASS_HW_VOTE);
    p = dst + DAGU_APR_HDR_BYTES;
    put32(p + 0, hw_block_id);
    if (client_name) {
        for (i = 0; i < 7u && client_name[i] != 0; ++i) p[4u + i] = (UINT8)client_name[i];
    }
    return total;
}

UINT32 dagu_q6afe_build_lpass_hw_devote(UINT8 *dst, UINT32 cap, UINT32 token, UINT32 hw_block_id,
                                        UINT32 client_handle)
{
    /* struct afe_cmd_remote_lpass_core_hw_devote_request (8 bytes packed):
     *   u32 hw_block_id, u32 client_handle (the handle the vote response returned). */
    const UINT32 total = DAGU_APR_HDR_BYTES + 8u;
    if (!dst || cap < total) return 0;
    zero(dst, total);
    wr_hdr(dst, total, DAGU_APR_SVC_AFE, 0u, 0u, token, DAGU_AFE_CMD_LPASS_HW_DEVOTE);
    put32(dst + DAGU_APR_HDR_BYTES + 0, hw_block_id);
    put32(dst + DAGU_APR_HDR_BYTES + 4, client_handle);
    return total;
}

VOID dagu_afe_tdm_default(UINT32 num_channels, UINT32 slot_mask, DaguAfeTdmCfg *out)
{
    if (!out) return;
    out->num_channels = num_channels;
    out->sample_rate = DAGU_AFE_PORT_SAMPLE_RATE_48K;
    out->bit_width = 16u;
    out->data_format = DAGU_AFE_LINEAR_PCM_DATA;
    out->sync_mode = DAGU_AFE_TDM_SHORT_SYNC_BIT_MODE;
    out->sync_src = DAGU_AFE_TDM_SYNC_SRC_INTERNAL;
    out->nslots_per_frame = 4u;
    out->ctrl_data_out_enable = DAGU_AFE_TDM_CTRL_DATA_OE_DISABLE;
    out->ctrl_invert_sync_pulse = DAGU_AFE_TDM_SYNC_INVERT;
    out->ctrl_sync_data_delay = DAGU_AFE_TDM_DATA_DELAY_1_BCLK;
    out->slot_width = 32u;
    out->slot_mask = slot_mask;
}

VOID dagu_afe_slot_map_default(UINT16 channels, UINT16 bit_width, const UINT16 *offsets,
                               DaguAfeSlotMap *out)
{
    UINT32 i;
    if (!out) return;
    out->num_channel = channels;
    out->bit_width = bit_width;
    out->data_align_type = 0u; /* MSB aligned */
    for (i = 0; i < DAGU_AFE_MAX_SLOTS; ++i)
        out->offset[i] = (offsets && i < (UINT32)channels) ? offsets[i]
                                                          : DAGU_AFE_SLOT_MAPPING_OFFSET_INVALID;
}

/* ---------------- Q6ADM ---------------- */

UINT32 dagu_q6adm_build_open_v5_topo(UINT8 *dst, UINT32 cap, UINT32 token, UINT16 endpoint_id,
                                     UINT16 mode_of_operation, UINT16 channels,
                                     UINT16 bits_per_sample, UINT32 sample_rate,
                                     UINT32 topology_id)
{
    /* struct adm_cmd_device_open_v5 payload (apr_audio-v2.h:290, 28 bytes packed):
     *   u16 flags(0), u16 mode_of_operation, u16 endpoint_id_1, u16 endpoint_id_2,
     *   u32 topology_id, u16 dev_num_channel, u16 bit_width, u32 sample_rate,
     *   u8 dev_channel_mapping[8]. */
    const UINT32 total = DAGU_APR_HDR_BYTES + 28u;
    UINT8 *p;
    if (!dst || cap < total || channels == 0u || channels > 8u) return 0;
    zero(dst, total);
    wr_hdr(dst, total, DAGU_APR_SVC_ADM, endpoint_id, endpoint_id, token,
           DAGU_ADM_CMD_DEVICE_OPEN_V5);
    p = dst + DAGU_APR_HDR_BYTES;
    put16(p + 0, 0u); /* flags */
    put16(p + 2, mode_of_operation);
    put16(p + 4, endpoint_id);
    put16(p + 6, DAGU_ADM_END_POINT_ID_2_IGNORE);
    put32(p + 8, topology_id);
    put16(p + 12, channels);
    put16(p + 14, bits_per_sample);
    put32(p + 16, sample_rate);
    fill_pcm_channel_map(p + 20, channels);
    return total;
}

UINT32 dagu_q6adm_build_open_v5(UINT8 *dst, UINT32 cap, UINT32 token, UINT16 port_id,
                                UINT16 mode_of_operation, UINT16 channels, UINT16 bit_width,
                                UINT32 sample_rate)
{
    return dagu_q6adm_build_open_v5_topo(dst, cap, token, port_id, mode_of_operation, channels,
                                         bit_width, sample_rate, DAGU_ADM_NULL_COPP_TOPOLOGY);
}

UINT32 dagu_q6adm_build_matrix_map_v5(UINT8 *dst, UINT32 cap, UINT32 token, UINT32 matrix_id,
                                      UINT16 session_id, UINT16 copp_id)
{
    /* struct adm_cmd_matrix_map_routings_v5 (hdr + u32 matrix_id + u32 num_sessions) then
     * one struct adm_session_map_node_v5 (u16 session_id, u16 num_copps) and its u16 COPP
     * ids padded to a 32-bit boundary: 16 bytes of payload. */
    const UINT32 total = DAGU_APR_HDR_BYTES + 16u;
    UINT8 *p;
    if (!dst || cap < total) return 0;
    zero(dst, total);
    wr_hdr(dst, total, DAGU_APR_SVC_ADM, 0u, 0u, token, DAGU_ADM_CMD_MATRIX_MAP_ROUTINGS_V5);
    p = dst + DAGU_APR_HDR_BYTES;
    put32(p + 0, matrix_id);
    put32(p + 4, 1u); /* num_sessions */
    put16(p + 8, session_id);
    put16(p + 10, 1u); /* num_copps */
    put16(p + 12, copp_id);
    put16(p + 14, 0u); /* 32-bit alignment padding */
    return total;
}

UINT32 dagu_q6adm_build_close_v5(UINT8 *dst, UINT32 cap, UINT32 token, UINT16 port_id,
                                 UINT16 copp_id)
{
    /* Header-only command: the endpoint and COPP ride in src_port/dest_port. */
    const UINT32 total = DAGU_APR_HDR_BYTES;
    if (!dst || cap < total) return 0;
    zero(dst, total);
    wr_hdr(dst, total, DAGU_APR_SVC_ADM, port_id, copp_id, token,
           DAGU_ADM_CMD_DEVICE_CLOSE_V5);
    return total;
}

UINT32 dagu_q6adm_build_mem_map(UINT8 *dst, UINT32 cap, UINT32 token, UINT64 phys_addr,
                                UINT32 region_bytes)
{
    /* struct avs_cmd_shared_mem_map_regions (apr_audio-v2.h:5517: hdr + 8) followed by one
     * struct avs_shared_map_region_payload (:5564, 12): 20-byte payload, 40-byte packet.
     * Same layout as dagu_q6asm_build_mem_map(), only the destination service is ADM. */
    const UINT32 total = DAGU_APR_HDR_BYTES + 20u;
    UINT8 *p;
    if (!dst || cap < total) return 0;
    zero(dst, total);
    wr_hdr(dst, total, DAGU_APR_SVC_ADM, 0u, 0u, token,
           DAGU_ADM_CMD_SHARED_MEM_MAP_REGIONS);
    p = dst + DAGU_APR_HDR_BYTES;
    put16(p + 0, (UINT16)DAGU_ADM_SHMEM8_4K_POOL);
    put16(p + 2, 1u);  /* num_regions */
    put32(p + 4, 0u);  /* property_flag: physical address */
    put32(p + 8, (UINT32)(phys_addr & 0xFFFFFFFFu));
    put32(p + 12, (UINT32)(phys_addr >> 32));
    put32(p + 16, region_bytes);
    return total;
}

INT32 dagu_q6adm_parse_mem_map_rsp(const UINT8 *payload, UINT32 payload_len, UINT32 *out_handle)
{
    /* struct avs_cmdrsp_shared_mem_map_regions (apr_audio-v2.h:5603): u32 mem_map_handle. */
    if (!payload || !out_handle || payload_len < 4u) return -1;
    *out_handle = get32(payload + 0);
    return 0;
}

UINT32 dagu_q6adm_build_mem_unmap(UINT8 *dst, UINT32 cap, UINT32 token, UINT32 mem_map_handle)
{
    /* struct avs_cmd_shared_mem_unmap_regions (apr_audio-v2.h:5588): hdr + u32 handle. */
    const UINT32 total = DAGU_APR_HDR_BYTES + 4u;
    if (!dst || cap < total) return 0;
    zero(dst, total);
    wr_hdr(dst, total, DAGU_APR_SVC_ADM, 0u, 0u, token,
           DAGU_ADM_CMD_SHARED_MEM_UNMAP_REGIONS);
    put32(dst + DAGU_APR_HDR_BYTES, mem_map_handle);
    return total;
}

UINT32 dagu_q6adm_build_add_topologies(UINT8 *dst, UINT32 cap, UINT32 token, UINT64 phys_addr,
                                       UINT32 mem_map_handle, UINT32 payload_bytes)
{
    /* struct cmd_set_topologies (apr_audio-v2.h:10820): apr_hdr(20) + payload_addr_lsw(4) +
     * payload_addr_msw(4) + mem_map_handle(4) + payload_size(4) = 36 bytes. Out of band: the
     * topology data lives in the mapped shared-memory region at phys_addr. */
    const UINT32 total = DAGU_APR_HDR_BYTES + 16u;
    UINT8 *p;
    if (!dst || cap < total) return 0;
    zero(dst, total);
    wr_hdr(dst, total, DAGU_APR_SVC_ADM, 0u, 0u, token, DAGU_ADM_CMD_ADD_TOPOLOGIES);
    p = dst + DAGU_APR_HDR_BYTES;
    put32(p + 0, (UINT32)(phys_addr & 0xFFFFFFFFu));
    put32(p + 4, (UINT32)(phys_addr >> 32));
    put32(p + 8, mem_map_handle);
    put32(p + 12, payload_bytes);
    return total;
}

UINT32 dagu_q6core_build_mem_map(UINT8 *dst, UINT32 cap, UINT32 token, UINT64 phys_addr,
                                 UINT32 region_bytes)
{
    /* AVCS_CMD_SHARED_MEM_MAP_REGIONS (q6core.c / struct avs_cmd_shared_mem_map_regions):
     * identical 20-byte payload to the ADM/ASM builders, addressed to the CORE service. */
    const UINT32 total = DAGU_APR_HDR_BYTES + 20u;
    UINT8 *p;
    if (!dst || cap < total) return 0;
    zero(dst, total);
    wr_hdr(dst, total, DAGU_APR_SVC_CORE, 0u, 0u, token,
           DAGU_AVCS_CMD_SHARED_MEM_MAP_REGIONS);
    p = dst + DAGU_APR_HDR_BYTES;
    put16(p + 0, (UINT16)DAGU_ADM_SHMEM8_4K_POOL);
    put16(p + 2, 1u);  /* num_regions */
    put32(p + 4, 0u);  /* property_flag: physical address */
    put32(p + 8, (UINT32)(phys_addr & 0xFFFFFFFFu));
    put32(p + 12, (UINT32)(phys_addr >> 32));
    put32(p + 16, region_bytes);
    return total;
}

UINT32 dagu_q6core_build_mem_unmap(UINT8 *dst, UINT32 cap, UINT32 token, UINT32 mem_map_handle)
{
    /* AVCS_CMD_SHARED_MEM_UNMAP_REGIONS: 4-byte payload {mem_map_handle}. */
    const UINT32 total = DAGU_APR_HDR_BYTES + 4u;
    if (!dst || cap < total) return 0;
    zero(dst, total);
    wr_hdr(dst, total, DAGU_APR_SVC_CORE, 0u, 0u, token,
           DAGU_AVCS_CMD_SHARED_MEM_UNMAP_REGIONS);
    put32(dst + DAGU_APR_HDR_BYTES, mem_map_handle);
    return total;
}

UINT32 dagu_q6core_build_register_topologies(UINT8 *dst, UINT32 cap, UINT32 token,
                                             UINT64 phys_addr, UINT32 mem_map_handle,
                                             UINT32 payload_bytes)
{
    /* AVCS_CMD_REGISTER_TOPOLOGIES (q6core.c): apr_hdr(20) + payload_addr_lsw(4) +
     * payload_addr_msw(4) + mem_map_handle(4) + payload_size(4) = 36 bytes. Out of band: the
     * version-2 topology table lives in the mapped CORE shared-memory region. */
    const UINT32 total = DAGU_APR_HDR_BYTES + 16u;
    UINT8 *p;
    if (!dst || cap < total) return 0;
    zero(dst, total);
    wr_hdr(dst, total, DAGU_APR_SVC_CORE, 0u, 0u, token,
           DAGU_AVCS_CMD_REGISTER_TOPOLOGIES);
    p = dst + DAGU_APR_HDR_BYTES;
    put32(p + 0, (UINT32)(phys_addr & 0xFFFFFFFFu));
    put32(p + 4, (UINT32)(phys_addr >> 32));
    put32(p + 8, mem_map_handle);
    put32(p + 12, payload_bytes);
    return total;
}

static UINT32 build_pp_params_oob(UINT8 *dst, UINT32 cap, UINT32 token, UINT16 copp_id,
                                  UINT64 phys_addr, UINT32 mem_map_handle, UINT32 payload_bytes,
                                  UINT32 opcode)
{
    /* struct adm_cmd_set_pp_params (apr_audio-v2.h:620; identical layout to
     * adm_cmd_set_pp_params_v5 at :854): apr_hdr(20) + mem_mapping_hdr(12:
     * data_payload_addr_lsw, data_payload_addr_msw, mem_map_handle) + payload_size(4) = 36
     * bytes. V5 and V6 differ only by opcode; the COPP is the destination APR port. */
    const UINT32 total = DAGU_APR_HDR_BYTES + 16u;
    UINT8 *p;
    if (!dst || cap < total) return 0;
    zero(dst, total);
    wr_hdr(dst, total, DAGU_APR_SVC_ADM, 0u, copp_id, token, opcode);
    p = dst + DAGU_APR_HDR_BYTES;
    put32(p + 0, (UINT32)(phys_addr & 0xFFFFFFFFu));
    put32(p + 4, (UINT32)(phys_addr >> 32));
    put32(p + 8, mem_map_handle);
    put32(p + 12, payload_bytes);
    return total;
}

UINT32 dagu_q6adm_build_set_pp_params_v6_oob(UINT8 *dst, UINT32 cap, UINT32 token,
                                             UINT16 copp_id, UINT64 phys_addr,
                                             UINT32 mem_map_handle, UINT32 payload_bytes)
{
    return build_pp_params_oob(dst, cap, token, copp_id, phys_addr, mem_map_handle,
                               payload_bytes, DAGU_ADM_CMD_SET_PP_PARAMS_V6);
}

UINT32 dagu_q6adm_build_set_pp_params_v5_oob(UINT8 *dst, UINT32 cap, UINT32 token,
                                             UINT16 copp_id, UINT64 phys_addr,
                                             UINT32 mem_map_handle, UINT32 payload_bytes)
{
    return build_pp_params_oob(dst, cap, token, copp_id, phys_addr, mem_map_handle,
                               payload_bytes, DAGU_ADM_CMD_SET_PP_PARAMS_V5);
}

/* ---------------- Q6ASM ---------------- */

UINT32 dagu_q6asm_build_open_write_v3(UINT8 *dst, UINT32 cap, UINT32 token, UINT8 session_id,
                                      UINT8 stream_id, UINT16 bits_per_sample)
{
    /* struct asm_stream_cmd_open_write_v3 (apr_audio-v2.h:7881, 16-byte payload):
     *   u32 mode_flags(0), u16 sink_endpointype(device matrix), u16 bits_per_sample,
     *   u32 postprocopo_id, u32 dec_fmt_id(PCM V2). */
    const UINT32 total = DAGU_APR_HDR_BYTES + 16u;
    const UINT16 port = dagu_q6asm_port(session_id, stream_id);
    UINT8 *p;
    if (!dst || cap < total) return 0;
    zero(dst, total);
    wr_hdr(dst, total, DAGU_APR_SVC_ASM, port, port, token, DAGU_ASM_CMD_OPEN_WRITE_V3);
    p = dst + DAGU_APR_HDR_BYTES;
    put32(p + 0, 0u);
    put16(p + 4, (UINT16)DAGU_ASM_END_POINT_DEVICE_MATRIX);
    put16(p + 6, bits_per_sample);
    put32(p + 8, DAGU_ASM_NULL_POPP_TOPOLOGY);
    put32(p + 12, DAGU_ASM_MEDIA_FMT_MULTI_CHANNEL_PCM_V2);
    return total;
}

UINT32 dagu_q6asm_build_mem_map(UINT8 *dst, UINT32 cap, UINT32 token, UINT64 phys_addr,
                                UINT32 bytes)
{
    /* struct avs_cmd_shared_mem_map_regions (hdr + 8) followed by one
     * struct avs_shared_map_region_payload (12): 20-byte payload. */
    const UINT32 total = DAGU_APR_HDR_BYTES + 20u;
    UINT8 *p;
    if (!dst || cap < total) return 0;
    zero(dst, total);
    wr_hdr(dst, total, DAGU_APR_SVC_ASM, 0u, 0u, token,
           DAGU_ASM_CMD_SHARED_MEM_MAP_REGIONS);
    p = dst + DAGU_APR_HDR_BYTES;
    put16(p + 0, (UINT16)DAGU_ASM_SHMEM8_4K_POOL);
    put16(p + 2, 1u);  /* num_regions */
    put32(p + 4, 0u);  /* property_flag: physical address */
    put32(p + 8, (UINT32)(phys_addr & 0xFFFFFFFFu));
    put32(p + 12, (UINT32)(phys_addr >> 32));
    put32(p + 16, bytes);
    return total;
}

UINT32 dagu_q6asm_build_mem_unmap(UINT8 *dst, UINT32 cap, UINT32 token, UINT32 mem_map_handle)
{
    const UINT32 total = DAGU_APR_HDR_BYTES + 4u;
    if (!dst || cap < total) return 0;
    zero(dst, total);
    wr_hdr(dst, total, DAGU_APR_SVC_ASM, 0u, 0u, token,
           DAGU_ASM_CMD_SHARED_MEM_UNMAP);
    put32(dst + DAGU_APR_HDR_BYTES, mem_map_handle);
    return total;
}

UINT32 dagu_q6asm_build_media_fmt_pcm_v2(UINT8 *dst, UINT32 cap, UINT32 token,
                                         UINT8 session_id, UINT8 stream_id, UINT16 channels,
                                         UINT16 bits_per_sample, UINT32 sample_rate)
{
    /* struct asm_multi_channel_pcm_fmt_blk_v2 (apr_audio-v2.h:6013, 24-byte payload):
     *   u32 fmt_blk_size(20), u16 num_channels, u16 bits_per_sample, u32 sample_rate,
     *   u16 is_signed(1), u16 reserved, u8 channel_mapping[8]. */
    const UINT32 total = DAGU_APR_HDR_BYTES + 24u;
    const UINT16 port = dagu_q6asm_port(session_id, stream_id);
    UINT8 *p;
    if (!dst || cap < total || channels == 0u || channels > 8u) return 0;
    zero(dst, total);
    wr_hdr(dst, total, DAGU_APR_SVC_ASM, port, port, token,
           DAGU_ASM_DATA_CMD_MEDIA_FMT_UPD_V2);
    p = dst + DAGU_APR_HDR_BYTES;
    put32(p + 0, 20u);
    put16(p + 4, channels);
    put16(p + 6, bits_per_sample);
    put32(p + 8, sample_rate);
    put16(p + 12, 1u); /* is_signed */
    put16(p + 14, 0u);
    fill_pcm_channel_map(p + 16, channels);
    return total;
}

UINT32 dagu_q6asm_build_run_v2(UINT8 *dst, UINT32 cap, UINT32 token, UINT8 session_id,
                               UINT8 stream_id)
{
    /* struct asm_session_cmd_run_v2: u32 flags(0 = run immediately), u32 time_lsw(0),
     * u32 time_msw(0). */
    const UINT32 total = DAGU_APR_HDR_BYTES + 12u;
    const UINT16 port = dagu_q6asm_port(session_id, stream_id);
    if (!dst || cap < total) return 0;
    zero(dst, total);
    wr_hdr(dst, total, DAGU_APR_SVC_ASM, port, port, token, DAGU_ASM_SESSION_CMD_RUN_V2);
    return total;
}

UINT32 dagu_q6asm_build_write_v2(UINT8 *dst, UINT32 cap, UINT32 token, UINT8 session_id,
                                 UINT8 stream_id, UINT64 phys_addr, UINT32 mem_map_handle,
                                 UINT32 bytes, UINT32 seq_id)
{
    /* struct asm_data_cmd_write_v2 (apr_audio-v2.h:7247, 32-byte payload):
     *   u32 addr_lsw, u32 addr_msw, u32 mem_map_handle, u32 buf_size, u32 seq_id,
     *   u32 timestamp_lsw, u32 timestamp_msw, u32 flags. */
    const UINT32 total = DAGU_APR_HDR_BYTES + 32u;
    const UINT16 port = dagu_q6asm_port(session_id, stream_id);
    UINT8 *p;
    if (!dst || cap < total) return 0;
    zero(dst, total);
    wr_hdr(dst, total, DAGU_APR_SVC_ASM, port, port, token, DAGU_ASM_DATA_CMD_WRITE_V2);
    p = dst + DAGU_APR_HDR_BYTES;
    put32(p + 0, (UINT32)(phys_addr & 0xFFFFFFFFu));
    put32(p + 4, (UINT32)(phys_addr >> 32));
    put32(p + 8, mem_map_handle);
    put32(p + 12, bytes);
    put32(p + 16, seq_id);
    put32(p + 20, 0u); /* timestamp_lsw */
    put32(p + 24, 0u); /* timestamp_msw */
    put32(p + 28, 0u); /* flags: no timestamp */
    return total;
}

UINT32 dagu_q6asm_build_close(UINT8 *dst, UINT32 cap, UINT32 token, UINT8 session_id,
                              UINT8 stream_id)
{
    const UINT32 total = DAGU_APR_HDR_BYTES;
    const UINT16 port = dagu_q6asm_port(session_id, stream_id);
    if (!dst || cap < total) return 0;
    zero(dst, total);
    wr_hdr(dst, total, DAGU_APR_SVC_ASM, port, port, token, DAGU_ASM_STREAM_CMD_CLOSE);
    return total;
}

UINT32 dagu_q6asm_build_open_read_v3(UINT8 *dst, UINT32 cap, UINT32 token, UINT8 session_id,
                                    UINT8 stream_id, UINT16 bits_per_sample)
{
    /* struct asm_stream_cmd_open_read_v3 (apr_audio-v2.h:7870 family, 20-byte payload):
     *   u32 mode_flags(0 = legacy stream session), u32 src_endpointype(device matrix),
     *   u32 preprocopo_id(NULL_POPP_TOPOLOGY), u32 enc_fmt_id(PCM V2),
     *   u16 bits_per_sample, u16 reserved. */
    const UINT32 total = DAGU_APR_HDR_BYTES + 20u;
    const UINT16 port = dagu_q6asm_port(session_id, stream_id);
    UINT8 *p;
    if (!dst || cap < total) return 0;
    zero(dst, total);
    wr_hdr(dst, total, DAGU_APR_SVC_ASM, port, port, token, DAGU_ASM_STREAM_CMD_OPEN_READ_V3);
    p = dst + DAGU_APR_HDR_BYTES;
    put32(p + 0, 0u);
    put32(p + 4, (UINT32)DAGU_ASM_END_POINT_DEVICE_MATRIX);
    put32(p + 8, DAGU_ASM_NULL_POPP_TOPOLOGY);
    put32(p + 12, DAGU_ASM_MEDIA_FMT_MULTI_CHANNEL_PCM_V2);
    put16(p + 16, bits_per_sample);
    put16(p + 18, 0u);
    return total;
}

UINT32 dagu_q6asm_build_enc_cfg_pcm_v2(UINT8 *dst, UINT32 cap, UINT32 token, UINT8 session_id,
                                       UINT8 stream_id, UINT16 channels, UINT16 bits_per_sample,
                                       UINT32 sample_rate)
{
    /* struct asm_multi_channel_pcm_enc_cfg_v2 (36-byte payload): the encdec block
     *   u32 param_id(0x00010DA3 PARAM_ENC_CFG_BLK_V2), u32 enc_cfg_blk_size(28),
     *   u32 frames_per_buf(0)
     * followed by asm_multi_channel_pcm_fmt_blk_v2
     *   u32 fmt_blk_size(20), u16 num_channels, u16 bits_per_sample, u32 sample_rate,
     *   u16 is_signed(1), u16 reserved, u8 channel_mapping[8]. The mapping uses the same
     * q6adm/q6asm order as every other dagu builder (1ch = FC, 2ch = FL/FR), so the 1ch and
     * 2ch frames are byte-identical to the reference board's. */
    const UINT32 total = DAGU_APR_HDR_BYTES + 36u;
    const UINT16 port = dagu_q6asm_port(session_id, stream_id);
    UINT8 *p;
    if (!dst || cap < total || channels == 0u || channels > 8u) return 0;
    zero(dst, total);
    wr_hdr(dst, total, DAGU_APR_SVC_ASM, port, port, token,
           DAGU_ASM_STREAM_CMD_SET_ENCDEC_PARAM);
    p = dst + DAGU_APR_HDR_BYTES;
    put32(p + 0, DAGU_ASM_PARAM_ENC_CFG_BLK_V2);
    put32(p + 4, 28u);  /* enc_cfg_blk_size: fmt block header(8) + its 20 payload bytes */
    put32(p + 8, 0u);   /* frames_per_buf */
    put32(p + 12, 20u); /* fmt_blk_size: sizeof(fmt block) - 4 */
    put16(p + 16, channels);
    put16(p + 18, bits_per_sample);
    put32(p + 20, sample_rate);
    put16(p + 24, 1u); /* is_signed */
    put16(p + 26, 0u);
    fill_pcm_channel_map(p + 28, channels);
    return total;
}

UINT32 dagu_q6asm_build_read_v2(UINT8 *dst, UINT32 cap, UINT32 token, UINT8 session_id,
                                UINT8 stream_id, UINT64 phys_addr, UINT32 mem_map_handle,
                                UINT32 buf_bytes, UINT32 seq_id)
{
    /* struct asm_data_cmd_read_v2 (apr_audio-v2.h, 20-byte payload):
     *   u32 addr_lsw, u32 addr_msw, u32 mem_map_handle, u32 buf_size, u32 seq_id. */
    const UINT32 total = DAGU_APR_HDR_BYTES + 20u;
    const UINT16 port = dagu_q6asm_port(session_id, stream_id);
    UINT8 *p;
    if (!dst || cap < total) return 0;
    zero(dst, total);
    wr_hdr(dst, total, DAGU_APR_SVC_ASM, port, port, token, DAGU_ASM_DATA_CMD_READ_V2);
    p = dst + DAGU_APR_HDR_BYTES;
    put32(p + 0, (UINT32)(phys_addr & 0xFFFFFFFFu));
    put32(p + 4, (UINT32)(phys_addr >> 32));
    put32(p + 8, mem_map_handle);
    put32(p + 12, buf_bytes);
    put32(p + 16, seq_id);
    return total;
}

/* ---------------- test tone ---------------- */

/* 64-entry quarter-wave sine scaled to 32767 (0..pi/2). */
static const INT16 kQuarterSin[65] = {
        0,   804,  1608,  2410,  3212,  4011,  4808,  5602,
     6393,  7179,  7962,  8739,  9512, 10278, 11039, 11793,
    12539, 13279, 14010, 14732, 15446, 16151, 16846, 17530,
    18204, 18868, 19519, 20159, 20787, 21403, 22005, 22594,
    23170, 23731, 24279, 24811, 25329, 25832, 26319, 26790,
    27245, 27683, 28105, 28510, 28898, 29268, 29621, 29956,
    30273, 30571, 30852, 31113, 31356, 31580, 31785, 31971,
    32137, 32285, 32412, 32521, 32609, 32678, 32728, 32757,
    32767,
};

static INT16 fast_sin_q15(UINT32 phase)
{
    /* Top 8 bits index 0..255 across [0, 2*pi); the top 2 index the quadrant. */
    const UINT32 idx = (phase >> 24) & 0xFFu;
    const UINT32 quad = idx >> 6;
    const UINT32 off = idx & 0x3Fu;
    INT32 v;
    if (quad == 0u)      v = (INT32)kQuarterSin[off];
    else if (quad == 1u) v = (INT32)kQuarterSin[64u - off];
    else if (quad == 2u) v = -(INT32)kQuarterSin[off];
    else                 v = -(INT32)kQuarterSin[64u - off];
    return (INT16)v;
}

VOID dagu_audio_gen_tone_s16le(INT16 *dst_stereo, UINT32 frames, UINT32 sample_rate,
                               UINT32 freq_l_hz, UINT32 freq_r_hz, INT16 peak_amp,
                               UINT32 *phase_l, UINT32 *phase_r)
{
    UINT32 step_l, step_r, pl, pr, i;
    if (!dst_stereo || frames == 0u || sample_rate == 0u) return;
    if (peak_amp < 0) peak_amp = 0;
    if (peak_amp > 16384) peak_amp = 16384;
    step_l = (UINT32)(((UINT64)freq_l_hz << 32) / (UINT64)sample_rate);
    step_r = (UINT32)(((UINT64)freq_r_hz << 32) / (UINT64)sample_rate);
    pl = phase_l ? *phase_l : 0u;
    pr = phase_r ? *phase_r : 0u;
    for (i = 0; i < frames; ++i) {
        const INT32 sl = ((INT32)fast_sin_q15(pl) * (INT32)peak_amp) >> 15;
        const INT32 sr = ((INT32)fast_sin_q15(pr) * (INT32)peak_amp) >> 15;
        dst_stereo[2u * i + 0u] = (INT16)sl;
        dst_stereo[2u * i + 1u] = (INT16)sr;
        pl += step_l;
        pr += step_r;
    }
    if (phase_l) *phase_l = pl;
    if (phase_r) *phase_r = pr;
}

VOID dagu_audio_gen_tone_tdm_s16le(INT16 *dst, UINT32 frames, UINT32 sample_rate, UINT32 freq_hz,
                                   UINT32 channel_mask, INT16 peak_amp, UINT32 *phase)
{
    UINT32 step, ph, i, c;
    if (!dst || frames == 0u || sample_rate == 0u) return;
    if (peak_amp < 0) peak_amp = 0;
    if (peak_amp > 16384) peak_amp = 16384;
    step = (UINT32)(((UINT64)freq_hz << 32) / (UINT64)sample_rate);
    ph = phase ? *phase : 0u;
    for (i = 0; i < frames; ++i) {
        const INT32 sample = ((INT32)fast_sin_q15(ph) * (INT32)peak_amp) >> 15;
        for (c = 0; c < DAGU_AFE_TDM_MAX_CHANNELS; ++c) {
            dst[DAGU_AFE_TDM_MAX_CHANNELS * i + c] =
                (((channel_mask >> c) & 1u) != 0u) ? (INT16)sample : (INT16)0;
        }
        ph += step;
    }
    if (phase) *phase = ph;
}

/* The APR transport channel: see the declaration in DaguQ6Apr.h for why the name and the intent
 * pool live here instead of in the shared GLINK engine. qcom_glink_channel() is only imported
 * (the engine is package/_Qcom/ipc/QcomGlink.c, in libDaguQcom.a), so this archive owns exactly
 * one definition of qcom_glink_open_apr. */
QcomGlinkChannel *qcom_glink_open_apr(QcomGlink *g, QcomGlinkApr *apr,
                                      const QcomGlinkClient *client, VOID *context,
                                      UINT8 open_now)
{
    QcomGlinkChannel *c;
    if (!g || !apr) return 0;
    c = qcom_glink_channel(g, QCOM_GLINK_APR_CHANNEL, QCOM_GLINK_APR_INTENT_BYTES,
                           QCOM_GLINK_APR_INTENT_COUNT, apr->intent, client, context, open_now);
    apr->channel = c;
    return c;
}

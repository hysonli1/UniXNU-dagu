/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host test of the dagu Phase C playback path: the Q6AFE/Q6ADM/Q6ASM wire format the tone
 * engine sends (package/Audio/ipc/DaguQ6Apr.c) and the engine's published geometry
 * (package/Audio/dsp/DaguAudioTone.h). No IOKit, no hardware: every byte below is asserted
 * against refs/dagu/vendor_qcom_opensource_audio-kernel/include/dsp/apr_audio-v2.h and
 * dsp/q6afe.c, and the reference board's playTestToneLocked() sequence.
 *
 * Covered here:
 *   1. AFE_SVC_CMD_SET_PARAM clock set: clk 0x204 at 6,144,000 Hz, enable on and off, the
 *      param_hdr_v1 + struct afe_clk_set layout, and clk_attri = 0x1 (COUPLE_NO).
 *   2. The tertiary TDM frame: 4 channels, 4 slots, 32-bit slots, 16-bit samples, slot mask
 *      0xf, and the {0,4,8,12} slot mapping (and that the mapping really derives 0xf).
 *   3. Q6ADM DEVICE_OPEN_V5 / MATRIX_MAP_V5 / DEVICE_CLOSE_V5 at 4 channels, and the Q6ASM
 *      OPEN_WRITE_V3 / SHARED_MEM_MAP (36-bit address) / MEDIA_FMT_V2 / RUN_V2 / WRITE_V2 /
 *      CLOSE frames.
 *   4. The 4-channel channel_mask generator: masked slots are digital silence, all active slots
 *      share one phase accumulator, amplitude clamps at -6 dBFS.
 *   5. The engine's own constants and struct layout (BCLK, DMA geometry, ABI offsets).
 *
 * Build (macOS): clang -std=c11 for DaguQ6Apr.c, clang++ -std=c++17 for this file, both with
 * -Wall -Wextra -Werror; run-host-tests.sh also builds it with ASan/UBSan. */
#include "DaguQ6Apr.h"
#include "DaguAudioTone.h"

#include <cstddef>
#include <cstdio>

static int g_checks;
static int g_failures;

#define CHECK(cond)                                                     \
    do {                                                                \
        ++g_checks;                                                     \
        if (!(cond)) {                                                  \
            ++g_failures;                                               \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        }                                                               \
    } while (0)

#define SECTION(name) std::printf("== %s\n", name)

static UINT16 rd16(const UINT8 *p)
{
    return (UINT16)((UINT16)p[0] | (UINT16)((UINT16)p[1] << 8));
}

static UINT32 rd32(const UINT8 *p)
{
    return (UINT32)rd16(p) | ((UINT32)rd16(p + 2) << 16);
}

/* The clock every stage of the path has to agree on. */
static void test_clock_set(void)
{
    UINT8 pkt[128];
    UINT32 len;

    SECTION("AFE_SVC_CMD_SET_PARAM clock set (clk 0x204, 6.144 MHz)");

    CHECK(DAGU_AFE_TDM_BCLK_HZ == 6144000u);
    CHECK(DAGU_AFE_TDM_BCLK_HZ == 48000u * 4u * 32u);
    CHECK(DAGU_AFE_LPASS_CLK_ID_TER_TDM_IBIT == 0x204u);
    CHECK(DAGU_AFE_CLK_ATTRI_COUPLE_NO == 1u); /* COUPLE_NO; 0x5 is not a valid attribute */

    len = dagu_q6afe_build_clock_set(pkt, (UINT32)sizeof pkt, 0x1234u,
                                     DAGU_AFE_LPASS_CLK_ID_TER_TDM_IBIT, DAGU_AFE_TDM_BCLK_HZ, 1u);
    CHECK(len == 68u);
    CHECK(rd16(pkt + 0) == DAGU_APR_SEQ_CMD_HDR);
    CHECK(rd16(pkt + 2) == 68u);
    CHECK(pkt[4] == DAGU_APR_SVC_AFE && pkt[5] == DAGU_APR_DOMAIN_APPS);
    CHECK(rd16(pkt + 6) == 0u);  /* src_port: the clock set is a service command */
    CHECK(pkt[8] == DAGU_APR_SVC_AFE && pkt[9] == DAGU_APR_DOMAIN_ADSP);
    CHECK(rd16(pkt + 10) == 0u); /* dest_port */
    CHECK(rd32(pkt + 12) == 0x1234u);
    CHECK(rd32(pkt + 16) == DAGU_AFE_CMD_SVC_SET_PARAM);
    CHECK(rd32(pkt + 20) == 32u); /* payload_size = param_hdr_v1(12) + afe_clk_set(20) */
    CHECK(rd32(pkt + 24) == 0u && rd32(pkt + 28) == 0u && rd32(pkt + 32) == 0u);
    CHECK(rd32(pkt + 36) == DAGU_AFE_MODULE_CLOCK_SET);
    CHECK(rd32(pkt + 40) == DAGU_AFE_PARAM_ID_CLOCK_SET);
    CHECK(rd16(pkt + 44) == 20u && rd16(pkt + 46) == 0u);
    /* struct afe_clk_set, 20 packed bytes at offset 48. */
    CHECK(rd32(pkt + 48) == 1u);          /* clk_set_minor_version */
    CHECK(rd32(pkt + 52) == 0x204u);      /* clk_id: TER_TDM_IBIT */
    CHECK(rd32(pkt + 56) == 6144000u);    /* clk_freq_in_hz */
    CHECK(rd16(pkt + 60) == 1u);          /* clk_attri: COUPLE_NO */
    CHECK(rd16(pkt + 62) == 0u);          /* clk_root: default */
    CHECK(rd32(pkt + 64) == 1u);          /* enable */

    len = dagu_q6afe_build_clock_set(pkt, (UINT32)sizeof pkt, 0x1235u,
                                     DAGU_AFE_LPASS_CLK_ID_TER_TDM_IBIT, 0u, 0u);
    CHECK(len == 68u);
    CHECK(rd32(pkt + 56) == 0u && rd32(pkt + 64) == 0u); /* disable: freq and enable cleared */

    SECTION("clock set argument handling");
    CHECK(dagu_q6afe_build_clock_set(pkt, 67u, 0u, 0x204u, 6144000u, 1u) == 0u);
    CHECK(dagu_q6afe_build_clock_set(nullptr, (UINT32)sizeof pkt, 0u, 0x204u, 6144000u, 1u) == 0u);
}

static void test_tdm_frame(void)
{
    UINT8 pkt[128];
    UINT32 len;
    DaguAfeTdmCfg tdm;
    DaguAfeSlotMap map;
    const UINT16 offsets[4] = {0u, 4u, 8u, 12u};
    UINT32 mask = 0u;

    SECTION("tertiary TDM frame: 4 channels / 4 slots / 32-bit slots / 16-bit samples");

    dagu_afe_tdm_default(DAGU_AUDIO_TONE_CHANNELS, DAGU_AFE_TDM_SLOT_MASK_ALL, &tdm);
    tdm.slot_width = DAGU_AUDIO_TONE_SLOT_WIDTH;
    tdm.bit_width = DAGU_AUDIO_TONE_BITS;
    CHECK(tdm.num_channels == 4u);
    CHECK(tdm.nslots_per_frame == 4u);
    CHECK(tdm.slot_width == 32u);
    CHECK(tdm.bit_width == 16u);
    CHECK(tdm.sample_rate == 48000u);
    CHECK(tdm.slot_mask == 0xFu);
    CHECK(tdm.sync_mode == DAGU_AFE_TDM_SHORT_SYNC_BIT_MODE);
    CHECK(tdm.sync_src == DAGU_AFE_TDM_SYNC_SRC_INTERNAL);
    CHECK(tdm.ctrl_invert_sync_pulse == DAGU_AFE_TDM_SYNC_INVERT);
    CHECK(tdm.ctrl_sync_data_delay == DAGU_AFE_TDM_DATA_DELAY_1_BCLK);

    len = dagu_q6afe_build_tdm_config(pkt, (UINT32)sizeof pkt, 0x21u,
                                      (UINT16)DAGU_AUDIO_TONE_PORT, &tdm);
    CHECK(len == 84u); /* 20 hdr + 16 set_param_v2 + 12 param_hdr_v1 + 36 tdm_cfg */
    CHECK(rd16(pkt + 20) == 0x9020u);
    CHECK(rd16(pkt + 22) == 48u);
    CHECK(rd32(pkt + 36) == DAGU_AFE_MODULE_AUDIO_DEV_INTERFACE);
    CHECK(rd32(pkt + 40) == 0x0001029Du);
    CHECK(rd16(pkt + 44) == 36u);
    CHECK(rd32(pkt + 48) == 1u);      /* tdm_cfg_minor_version */
    CHECK(rd32(pkt + 52) == 4u);      /* num_channels */
    CHECK(rd32(pkt + 56) == 48000u);  /* sample_rate */
    CHECK(rd32(pkt + 60) == 16u);     /* bit_width: the sample, not the slot */
    CHECK(rd16(pkt + 64) == DAGU_AFE_LINEAR_PCM_DATA);
    CHECK(rd16(pkt + 66) == DAGU_AFE_TDM_SHORT_SYNC_BIT_MODE);
    CHECK(rd16(pkt + 68) == DAGU_AFE_TDM_SYNC_SRC_INTERNAL);
    CHECK(rd16(pkt + 70) == 4u);      /* nslots_per_frame */
    CHECK(rd16(pkt + 72) == DAGU_AFE_TDM_CTRL_DATA_OE_DISABLE);
    CHECK(rd16(pkt + 74) == DAGU_AFE_TDM_SYNC_INVERT);
    CHECK(rd16(pkt + 76) == DAGU_AFE_TDM_DATA_DELAY_1_BCLK);
    CHECK(rd16(pkt + 78) == 32u);     /* slot_width */
    CHECK(rd32(pkt + 80) == 0xFu);    /* slot_mask: all four slots */

    SECTION("slot mapping {0,4,8,12} and the slot mask it derives");

    dagu_afe_slot_map_default(4u, (UINT16)DAGU_AUDIO_TONE_BITS, offsets, &map);
    CHECK(map.num_channel == 4u);
    CHECK(map.bit_width == 16u);
    CHECK(map.data_align_type == 0u); /* MSB aligned */
    CHECK(map.offset[0] == 0u && map.offset[1] == 4u && map.offset[2] == 8u && map.offset[3] == 12u);
    CHECK(map.offset[4] == DAGU_AFE_SLOT_MAPPING_OFFSET_INVALID);

    /* msm-dai-q6-v2.c:9552 turns each offset into slot = offset / (slot_width / 8). */
    for (UINT32 i = 0; i < 4u; ++i) mask |= 1u << (map.offset[i] / (32u / 8u));
    CHECK(mask == 0xFu);
    CHECK(mask == tdm.slot_mask);

    len = dagu_q6afe_build_slot_mapping(pkt, (UINT32)sizeof pkt, 0x22u,
                                        (UINT16)DAGU_AUDIO_TONE_PORT, &map);
    CHECK(len == 76u); /* 20 hdr + 16 set_param_v2 + 12 param_hdr_v1 + 28 slot map */
    CHECK(rd32(pkt + 36) == DAGU_AFE_MODULE_TDM);
    CHECK(rd32(pkt + 40) == 0x00010297u);
    CHECK(rd16(pkt + 44) == 28u);
    CHECK(rd32(pkt + 48) == 1u);  /* minor_version */
    CHECK(rd16(pkt + 52) == 4u);  /* num_channel */
    CHECK(rd16(pkt + 54) == 16u); /* bitwidth */
    CHECK(rd32(pkt + 56) == 0u);
    CHECK(rd16(pkt + 60) == 0u && rd16(pkt + 62) == 4u);
    CHECK(rd16(pkt + 64) == 8u && rd16(pkt + 66) == 12u);
    CHECK(rd16(pkt + 68) == 0xFFFFu);
}

static void test_adm_asm_frames(void)
{
    UINT8 pkt[128];
    UINT32 len;
    const UINT64 dspAddr = 0x0000000180000000ull; /* pa 0x80000000 | (stream 1 << 32) */

    SECTION("Q6ADM: 4-channel playback COPP on 0x9020");

    len = dagu_q6adm_build_open_v5(pkt, (UINT32)sizeof pkt, 0x31u,
                                   (UINT16)DAGU_AUDIO_TONE_PORT, DAGU_ADM_COPP_OPEN_RX,
                                   DAGU_AUDIO_TONE_CHANNELS, DAGU_AUDIO_TONE_BITS,
                                   DAGU_AUDIO_TONE_SAMPLE_RATE);
    CHECK(len == 48u);
    CHECK(rd16(pkt + 2) == 48u);
    CHECK(rd32(pkt + 16) == DAGU_ADM_CMD_DEVICE_OPEN_V5);
    CHECK(rd16(pkt + 6) == 0x9020u && rd16(pkt + 10) == 0x9020u);
    CHECK(rd16(pkt + 20) == 0u);           /* flags */
    CHECK(rd16(pkt + 22) == 1u);           /* mode_of_operation: RX COPP */
    CHECK(rd16(pkt + 24) == 0x9020u);      /* endpoint_id_1 */
    CHECK(rd16(pkt + 26) == 0xFFFFu);      /* endpoint_id_2 ignored */
    CHECK(rd32(pkt + 28) == DAGU_ADM_NULL_COPP_TOPOLOGY);
    CHECK(rd16(pkt + 32) == 4u);           /* dev_num_channel */
    CHECK(rd16(pkt + 34) == 16u);          /* bit_width */
    CHECK(rd32(pkt + 36) == 48000u);
    /* 4ch must be FL, FR, LS, RS (q6adm.c:2560-2602) — never 0 in slots 3/4. */
    CHECK(pkt[40] == DAGU_PCM_CHANNEL_FL && pkt[41] == DAGU_PCM_CHANNEL_FR &&
          pkt[42] == DAGU_PCM_CHANNEL_LS && pkt[43] == DAGU_PCM_CHANNEL_RS);
    CHECK(pkt[44] == 0u && pkt[45] == 0u && pkt[46] == 0u && pkt[47] == 0u);

    len = dagu_q6adm_build_matrix_map_v5(pkt, (UINT32)sizeof pkt, 0x32u, 1u, 1u, 0x4u);
    CHECK(len == 36u);
    CHECK(rd32(pkt + 16) == DAGU_ADM_CMD_MATRIX_MAP_ROUTINGS_V5);
    CHECK(rd32(pkt + 20) == 1u); /* matrix_id */
    CHECK(rd32(pkt + 24) == 1u); /* num_sessions */
    CHECK(rd16(pkt + 28) == 1u); /* session_id */
    CHECK(rd16(pkt + 30) == 1u); /* num_copps */
    CHECK(rd16(pkt + 32) == 0x4u);
    CHECK(rd16(pkt + 34) == 0u);

    len = dagu_q6adm_build_close_v5(pkt, (UINT32)sizeof pkt, 0x33u,
                                    (UINT16)DAGU_AUDIO_TONE_PORT, 0x4u);
    CHECK(len == 20u);
    CHECK(rd32(pkt + 16) == DAGU_ADM_CMD_DEVICE_CLOSE_V5);
    CHECK(rd16(pkt + 6) == 0x9020u && rd16(pkt + 10) == 0x4u);

    SECTION("Q6ASM: open / 36-bit map / PCM_V2 4ch / run / write / unmap / close");

    len = dagu_q6asm_build_open_write_v3(pkt, (UINT32)sizeof pkt, 0x41u, 1u, 1u,
                                         (UINT16)DAGU_AUDIO_TONE_BITS);
    CHECK(len == 36u);
    CHECK(rd32(pkt + 16) == DAGU_ASM_CMD_OPEN_WRITE_V3);
    CHECK(rd16(pkt + 6) == 0x0101u && rd16(pkt + 10) == 0x0101u); /* session 1 / stream 1 */
    CHECK(rd32(pkt + 20) == 0u);
    CHECK(rd16(pkt + 24) == DAGU_ASM_END_POINT_DEVICE_MATRIX);
    CHECK(rd16(pkt + 26) == 16u);
    CHECK(rd32(pkt + 28) == DAGU_ASM_NULL_POPP_TOPOLOGY);
    CHECK(rd32(pkt + 32) == DAGU_ASM_MEDIA_FMT_MULTI_CHANNEL_PCM_V2);

    len = dagu_q6asm_build_mem_map(pkt, (UINT32)sizeof pkt, 0x42u, dspAddr,
                                   DAGU_AUDIO_TONE_DMA_BYTES);
    CHECK(len == 40u);
    CHECK(rd32(pkt + 16) == DAGU_ASM_CMD_SHARED_MEM_MAP_REGIONS);
    CHECK(rd16(pkt + 20) == DAGU_ASM_SHMEM8_4K_POOL);
    CHECK(rd16(pkt + 22) == 1u);  /* num_regions */
    CHECK(rd32(pkt + 24) == 0u);  /* physical address */
    CHECK(rd32(pkt + 28) == 0x80000000u);
    CHECK(rd32(pkt + 32) == 1u);  /* the stream index lives in the high word */
    CHECK(rd32(pkt + 36) == DAGU_AUDIO_TONE_DMA_BYTES);

    len = dagu_q6asm_build_media_fmt_pcm_v2(pkt, (UINT32)sizeof pkt, 0x43u, 1u, 1u,
                                            (UINT16)DAGU_AUDIO_TONE_CHANNELS,
                                            (UINT16)DAGU_AUDIO_TONE_BITS,
                                            DAGU_AUDIO_TONE_SAMPLE_RATE);
    CHECK(len == 44u);
    CHECK(rd32(pkt + 16) == DAGU_ASM_DATA_CMD_MEDIA_FMT_UPD_V2);
    CHECK(rd32(pkt + 20) == 20u); /* fmt_blk_size */
    CHECK(rd16(pkt + 24) == 4u);  /* num_channels */
    CHECK(rd16(pkt + 26) == 16u); /* bits_per_sample */
    CHECK(rd32(pkt + 28) == 48000u);
    CHECK(rd16(pkt + 32) == 1u);  /* is_signed */
    /* Same 4ch order as ADM; unused map slots stay PCM_CHANNEL_NULL. */
    CHECK(pkt[36] == DAGU_PCM_CHANNEL_FL && pkt[37] == DAGU_PCM_CHANNEL_FR &&
          pkt[38] == DAGU_PCM_CHANNEL_LS && pkt[39] == DAGU_PCM_CHANNEL_RS);
    CHECK(pkt[40] == 0u && pkt[41] == 0u && pkt[42] == 0u && pkt[43] == 0u);

    len = dagu_q6asm_build_run_v2(pkt, (UINT32)sizeof pkt, 0x44u, 1u, 1u);
    CHECK(len == 32u);
    CHECK(rd32(pkt + 16) == DAGU_ASM_SESSION_CMD_RUN_V2);
    CHECK(rd32(pkt + 20) == 0u && rd32(pkt + 24) == 0u && rd32(pkt + 28) == 0u);

    len = dagu_q6asm_build_write_v2(pkt, (UINT32)sizeof pkt, 0x45u, 1u, 1u, dspAddr + 0x4000u,
                                    0x77u, DAGU_AUDIO_TONE_PERIOD_BYTES, 3u);
    CHECK(len == 52u);
    CHECK(rd32(pkt + 16) == DAGU_ASM_DATA_CMD_WRITE_V2);
    CHECK(rd32(pkt + 20) == 0x80004000u); /* offset carried inside the buffer address */
    CHECK(rd32(pkt + 24) == 1u);
    CHECK(rd32(pkt + 28) == 0x77u);       /* mem_map_handle */
    CHECK(rd32(pkt + 32) == DAGU_AUDIO_TONE_PERIOD_BYTES);
    CHECK(rd32(pkt + 36) == 3u);          /* seq_id */
    CHECK(rd32(pkt + 40) == 0u && rd32(pkt + 44) == 0u && rd32(pkt + 48) == 0u);

    len = dagu_q6asm_build_mem_unmap(pkt, (UINT32)sizeof pkt, 0x46u, 0x77u);
    CHECK(len == 24u);
    CHECK(rd32(pkt + 16) == DAGU_ASM_CMD_SHARED_MEM_UNMAP);
    CHECK(rd32(pkt + 20) == 0x77u);

    len = dagu_q6asm_build_close(pkt, (UINT32)sizeof pkt, 0x47u, 1u, 1u);
    CHECK(len == 20u);
    CHECK(rd32(pkt + 16) == DAGU_ASM_STREAM_CMD_CLOSE);
    CHECK(rd16(pkt + 6) == 0x0101u && rd16(pkt + 10) == 0x0101u);
}

/* What the tone engine actually writes into a period: 4 interleaved S16 channels, one shared
 * phase, silence on the slots the mask leaves out. */
static void test_tone_generator(void)
{
    INT16 frames[4 * 256];
    UINT32 phase = 0u;
    INT32 peak = 0;

    SECTION("4-channel channel_mask tone generator");

    for (UINT32 i = 0; i < 4u * 256u; ++i) frames[i] = (INT16)0x7FFF;
    dagu_audio_gen_tone_tdm_s16le(frames, 256u, 48000u, 440u, 0xFu, 8192, &phase);
    CHECK(phase != 0u);
    CHECK(frames[0] == 0 && frames[1] == 0 && frames[2] == 0 && frames[3] == 0); /* phase 0 */
    for (UINT32 i = 0; i < 256u; ++i) {
        const INT16 a = frames[4u * i];
        if (a != frames[4u * i + 1u] || a != frames[4u * i + 2u] || a != frames[4u * i + 3u]) {
            CHECK(0 && "all four masked-in slots must carry the same sample");
            break;
        }
    }
    for (UINT32 i = 0; i < 4u * 256u; ++i) {
        const INT32 v = frames[i];
        const INT32 a = v < 0 ? -v : v;
        if (a > peak) peak = a;
    }
    CHECK(peak >= 7000 && peak <= 8192);

    SECTION("masked slots stay silent");

    {
        UINT32 p = 0u;
        dagu_audio_gen_tone_tdm_s16le(frames, 256u, 48000u, 440u, 0x5u, 8192, &p);
        UINT32 silentOk = 1u;
        UINT32 liveOk = 0u;
        for (UINT32 i = 0; i < 256u; ++i) {
            if (frames[4u * i + 1u] != 0 || frames[4u * i + 3u] != 0) silentOk = 0u;
            if (frames[4u * i + 0u] != 0 || frames[4u * i + 2u] != 0) liveOk = 1u;
        }
        CHECK(silentOk == 1u);
        CHECK(liveOk == 1u);
    }
    {
        UINT32 p = 0u;
        dagu_audio_gen_tone_tdm_s16le(frames, 64u, 48000u, 440u, 0x1u, 8192, &p);
        CHECK(frames[0] == 0); /* phase 0 */
        CHECK(frames[4u * 10u] != 0);
        CHECK(frames[4u * 10u + 1u] == 0 && frames[4u * 10u + 2u] == 0 &&
              frames[4u * 10u + 3u] == 0);
    }

    SECTION("continuity across periods and amplitude clamping");

    {
        UINT32 p = 0u;
        INT16 first[4 * 8];
        INT16 second[4 * 8];
        dagu_audio_gen_tone_tdm_s16le(first, 8u, 48000u, 440u, 0xFu, 4096, &p);
        const UINT32 afterFirst = p;
        dagu_audio_gen_tone_tdm_s16le(second, 8u, 48000u, 440u, 0xFu, 4096, &p);
        CHECK(afterFirst != 0u && p != afterFirst);
        CHECK(second[0] == first[4u * 8u - 4u] || second[0] != 0);
    }
    {
        UINT32 p = 0u;
        INT32 loud = 0;
        dagu_audio_gen_tone_tdm_s16le(frames, 256u, 48000u, 440u, 0xFu, 20000, &p);
        for (UINT32 i = 0; i < 4u * 256u; ++i) {
            const INT32 v = frames[i];
            const INT32 a = v < 0 ? -v : v;
            if (a > loud) loud = a;
        }
        CHECK(loud <= 16384 && loud >= 12000); /* clamped to -6 dBFS */
    }

    SECTION("degenerate arguments");

    {
        INT16 one[4] = {1, 2, 3, 4};
        UINT32 p = 0u;
        dagu_audio_gen_tone_tdm_s16le(one, 0u, 48000u, 440u, 0xFu, 8192, &p);
        CHECK(one[0] == 1 && p == 0u);
        dagu_audio_gen_tone_tdm_s16le(nullptr, 4u, 48000u, 440u, 0xFu, 8192, &p);
        dagu_audio_gen_tone_tdm_s16le(one, 1u, 0u, 440u, 0xFu, 8192, &p);
        CHECK(one[0] == 1 && p == 0u);
    }
}

static void test_pcm_channel_map_table(void)
{
    /* q6adm.c:2560-2602 channel order, checked on both wire formats. Slot counts that
     * have no upstream mapping (7) must leave the whole block PCM_CHANNEL_NULL. */
    static const UINT8 k1[8] = {DAGU_PCM_CHANNEL_FC, 0, 0, 0, 0, 0, 0, 0};
    static const UINT8 k2[8] = {DAGU_PCM_CHANNEL_FL, DAGU_PCM_CHANNEL_FR, 0, 0, 0, 0, 0, 0};
    static const UINT8 k3[8] = {DAGU_PCM_CHANNEL_FL, DAGU_PCM_CHANNEL_FR, DAGU_PCM_CHANNEL_FC,
                                0, 0, 0, 0, 0};
    static const UINT8 k4[8] = {DAGU_PCM_CHANNEL_FL, DAGU_PCM_CHANNEL_FR, DAGU_PCM_CHANNEL_LS,
                                DAGU_PCM_CHANNEL_RS, 0, 0, 0, 0};
    static const UINT8 k5[8] = {DAGU_PCM_CHANNEL_FL, DAGU_PCM_CHANNEL_FR, DAGU_PCM_CHANNEL_FC,
                                DAGU_PCM_CHANNEL_LS, DAGU_PCM_CHANNEL_RS, 0, 0, 0};
    static const UINT8 k6[8] = {DAGU_PCM_CHANNEL_FL, DAGU_PCM_CHANNEL_FR, DAGU_PCM_CHANNEL_LFE,
                                DAGU_PCM_CHANNEL_FC, DAGU_PCM_CHANNEL_LS, DAGU_PCM_CHANNEL_RS,
                                0, 0};
    static const UINT8 k8[8] = {DAGU_PCM_CHANNEL_FL, DAGU_PCM_CHANNEL_FR, DAGU_PCM_CHANNEL_LFE,
                                DAGU_PCM_CHANNEL_FC, DAGU_PCM_CHANNEL_LS, DAGU_PCM_CHANNEL_RS,
                                DAGU_PCM_CHANNEL_LB, DAGU_PCM_CHANNEL_RB};
    static const UINT8 k7[8] = {0, 0, 0, 0, 0, 0, 0, 0};
    struct {
        UINT16 channels;
        const UINT8 *map;
    } table[] = {{1u, k1}, {2u, k2}, {3u, k3}, {4u, k4},
                 {5u, k5}, {6u, k6}, {7u, k7}, {8u, k8}};
    UINT8 pkt[128];

    SECTION("PCM channel map matches q6adm.c for 1/2/3/4/5/6/7/8 channels");

    for (UINT32 t = 0; t < (UINT32)(sizeof table / sizeof table[0]); ++t) {
        UINT32 len = dagu_q6adm_build_open_v5(pkt, (UINT32)sizeof pkt, 0x50u + t, 0x9020u,
                                              DAGU_ADM_COPP_OPEN_RX, table[t].channels, 16u,
                                              48000u);
        CHECK(len == 48u);
        for (UINT32 i = 0; i < 8u; ++i) CHECK(pkt[40u + i] == table[t].map[i]);

        len = dagu_q6asm_build_media_fmt_pcm_v2(pkt, (UINT32)sizeof pkt, 0x60u + t, 1u, 1u,
                                                table[t].channels, 16u, 48000u);
        CHECK(len == 44u);
        for (UINT32 i = 0; i < 8u; ++i) CHECK(pkt[36u + i] == table[t].map[i]);
    }
}

static void test_engine_geometry(void)
{
    SECTION("engine geometry and ABI");

    CHECK(DAGU_AUDIO_TONE_BCLK_HZ == 6144000u);
    CHECK(DAGU_AUDIO_TONE_DMA_BYTES == 65536u);
    CHECK(DAGU_AUDIO_TONE_PERIODS == 4u);
    CHECK(DAGU_AUDIO_TONE_PERIOD_BYTES == 16384u);
    CHECK(DAGU_AUDIO_TONE_FRAME_BYTES == 8u);
    CHECK(DAGU_AUDIO_TONE_PERIOD_FRAMES == 2048u);
    CHECK(DAGU_AUDIO_TONE_ALL_CHANNELS == 0xFu);
    CHECK(DAGU_AUDIO_TONE_DSP_STREAM == 1u); /* DAGU_ADSP_SMMU_SID & 0xf */
    CHECK(DAGU_AUDIO_TONE_DSP_SID_SHIFT == 32u);

    /* A frame period: 2048 frames at 48 kHz = 42.67 ms, four in flight = 170.7 ms. */
    CHECK((DAGU_AUDIO_TONE_PERIOD_FRAMES * 1000u) / DAGU_AUDIO_TONE_SAMPLE_RATE == 42u);

    CHECK(offsetof(DaguAudioToneParams, freq_hz) == 0u);
    CHECK(offsetof(DaguAudioToneParams, duration_ms) == 4u);
    CHECK(offsetof(DaguAudioToneParams, channel_mask) == 8u);
    CHECK(offsetof(DaguAudioToneParams, peak) == 12u);
    CHECK(offsetof(DaguAudioToneParams, invert_sync) == 16u);

    CHECK(offsetof(DaguAudioToneResult, rc) == 0u);
    CHECK(offsetof(DaguAudioToneResult, stage) == 4u);
    CHECK(offsetof(DaguAudioToneResult, mem_handle) == 48u);
    CHECK(offsetof(DaguAudioToneResult, writes_sent) == 52u);
    CHECK(offsetof(DaguAudioToneResult, writes_done) == 56u);
    CHECK(offsetof(DaguAudioToneResult, elapsed_ms) == 60u);
    CHECK(offsetof(DaguAudioToneResult, dma_pa) == 64u);
}

int main(void)
{
    std::printf("-- dagu audio: Phase C tone engine (TDM frame, APR commands, generator)\n");
    test_clock_set();
    test_tdm_frame();
    test_adm_asm_frames();
    test_pcm_channel_map_table();
    test_tone_generator();
    test_engine_geometry();
    if (g_failures == 0) {
        std::printf("PASS: %d checks\n", g_checks);
        return 0;
    }
    std::printf("FAILED: %d of %d checks\n", g_failures, g_checks);
    return 1;
}

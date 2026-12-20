/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host test of the dagu M2 audio Phase B protocol cores: the SMEM GLINK engine
 * (package/_Qcom/ipc/QcomGlink.{h,c}, libDaguQcom.a) and the APR v2 / Q6AFE / Q6ADM / Q6ASM codec
 * (ipc/DaguQ6Apr.{h,c}, which also owns the "apr_audio_svc" channel it registers).
 *
 * Covered here, with no IOKit and no hardware:
 *   1. GLINK loopback on one 4-word SMEM descriptor and two FIFOs: VERSION handshake,
 *      OPEN "apr_audio_svc" both ways, the 512 B x 8 receive-intent exchange, sends that
 *      cross the FIFO end (TX_DATA and RX_DONE), intent exhaustion and recovery, and a
 *      corrupt stream stopping the link.
 *   2. APR v2 header encode/parse, APR_BASIC_RSP_RESULT, the Phase B read-only AFE
 *      liveness probe (request layout and both accepted answers), TDM/slot-mapping/
 *      ADM/ASM command byte layouts and the fixed-point test tone.
 *   3. End to end: the probe travels over the GLINK loopback, the simulated ADSP answers
 *      with AFE_PORT_CMDRSP_GET_PARAM_V2, and the APPS decodes it.
 *   4. Phase E DMIC capture: the Bolero VA/TX and LPI board constants, the CODEC_DMA TX
 *      interface config, the remote LPASS hardware vote/devote, the Q6ASM read session /
 *      PCM encoder config / per-buffer read frames, the READ_DONE_V2 and vote responses,
 *      and the 1-channel LIVE_REC ADM open (properly mapped to FC).
 *
 * Build (macOS): clang -std=c99 ... for the .c units, then clang++ -std=c++17 for this
 * file, both with -Wall -Wextra -Werror; the test also runs under ASan/UBSan. */
#include "soc/Qcom/ipc/QcomGlink.h"   /* package/soc/Qcom/ipc: the shared GLINK engine */
#include "DaguQ6Apr.h"             /* ipc/: APR v2 + the "apr_audio_svc" channel (open_apr) */
#include "DaguAudioBoard.h"

#include <cstdio>
#include <cstring>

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

static void wr16(UINT8 *p, UINT16 v)
{
    p[0] = (UINT8)(v & 0xffu);
    p[1] = (UINT8)(v >> 8);
}

static void wr32(UINT8 *p, UINT32 v)
{
    p[0] = (UINT8)(v & 0xffu);
    p[1] = (UINT8)((v >> 8) & 0xffu);
    p[2] = (UINT8)((v >> 16) & 0xffu);
    p[3] = (UINT8)(v >> 24);
}

/* ------------------------------------------------------------------ GLINK loopback */

static const UINT32 kFifoBytes = 4096u;

/* One 4-word SMEM descriptor shared by both sides, plus the two FIFO buffers. */
static volatile UINT32 gDesc[QCOM_GLINK_DESC_WORDS];
static UINT8 gFifoApps[4096]; /* APPS -> ADSP */
static UINT8 gFifoAdsp[4096]; /* ADSP -> APPS */

static QcomGlink gApps;
static QcomGlink gAdsp;
static QcomGlinkApr gAppsApr;
static QcomGlinkApr gAdspApr;

static UINT8 gAppsUp;
static UINT8 gAdspUp;

typedef struct {
    UINT32 packets;
    UINT32 bytes;
    UINT32 last_length;
    UINT8  last[512];
} RxLog;

static RxLog gAppsRx;
static RxLog gAdspRx;

static VOID apps_on_state(VOID *context, QcomGlinkChannel *channel, UINT8 up)
{
    (void)context;
    (void)channel;
    gAppsUp = up;
}

static VOID adsp_on_state(VOID *context, QcomGlinkChannel *channel, UINT8 up)
{
    (void)context;
    (void)channel;
    gAdspUp = up;
}

static VOID apps_on_rx(VOID *context, QcomGlinkChannel *channel, const UINT8 *data, UINT32 length)
{
    (void)context;
    (void)channel;
    gAppsRx.packets++;
    gAppsRx.bytes += length;
    gAppsRx.last_length = length;
    if (length <= 512u) std::memcpy(gAppsRx.last, data, length);
}

static VOID adsp_on_rx(VOID *context, QcomGlinkChannel *channel, const UINT8 *data, UINT32 length)
{
    (void)context;
    (void)channel;
    gAdspRx.packets++;
    gAdspRx.bytes += length;
    gAdspRx.last_length = length;
    if (length <= 512u) std::memcpy(gAdspRx.last, data, length);
}

static void drain_link(void)
{
    for (INT32 i = 0; i < 32; ++i) {
        const INT32 a = qcom_glink_poll(&gApps);
        const INT32 b = qcom_glink_poll(&gAdsp);
        if (a == 0 && b == 0) break;
    }
}

static void fill_pattern(UINT8 *p, UINT32 n, UINT8 seed)
{
    for (UINT32 i = 0; i < n; ++i) p[i] = (UINT8)((i * 7u + seed) & 0xffu);
}

static void test_glink_loopback(void)
{
    QcomGlinkFifo appsTx, appsRx, adspTx, adspRx;
    QcomGlinkClient appsClient = {apps_on_state, apps_on_rx};
    QcomGlinkClient adspClient = {adsp_on_state, adsp_on_rx};
    QcomGlinkChannel *appsCh;
    QcomGlinkChannel *adspCh;
    QcomGlinkStats stats;

    SECTION("GLINK loopback handshake");

    std::memset(gFifoApps, 0, sizeof gFifoApps);
    std::memset(gFifoAdsp, 0, sizeof gFifoAdsp);
    for (UINT32 i = 0; i < QCOM_GLINK_DESC_WORDS; ++i) gDesc[i] = 0;
    gAppsUp = gAdspUp = 0;
    std::memset(&gAppsRx, 0, sizeof gAppsRx);
    std::memset(&gAdspRx, 0, sizeof gAdspRx);

    qcom_glink_desc_fifos(gDesc, 0, gFifoApps, kFifoBytes, gFifoAdsp, kFifoBytes, &appsTx, &appsRx);
    qcom_glink_desc_fifos(gDesc, 1, gFifoAdsp, kFifoBytes, gFifoApps, kFifoBytes, &adspTx, &adspRx);

    /* The APPS side owns words 1/2, the ADSP side words 3/0 of the shared descriptor. */
    CHECK(appsTx.head == &gDesc[1] && appsTx.tail == &gDesc[0]);
    CHECK(appsRx.head == &gDesc[3] && appsRx.tail == &gDesc[2]);
    CHECK(adspTx.head == &gDesc[3] && adspTx.tail == &gDesc[2]);
    CHECK(adspRx.head == &gDesc[1] && adspRx.tail == &gDesc[0]);

    qcom_glink_init(&gApps, appsTx, appsRx, 0, 0);
    qcom_glink_init(&gAdsp, adspTx, adspRx, 0, 0);
    CHECK(gApps.features == QCOM_GLINK_FEATURE_INTENT_REUSE);
    CHECK(gDesc[0] == 0 && gDesc[1] == 0 && gDesc[2] == 0 && gDesc[3] == 0);

    appsCh = qcom_glink_open_apr(&gApps, &gAppsApr, &appsClient, 0, 1);
    adspCh = qcom_glink_open_apr(&gAdsp, &gAdspApr, &adspClient, 0, 0);
    CHECK(appsCh != 0 && adspCh != 0);
    CHECK(std::strcmp(appsCh->name, "apr_audio_svc") == 0);
    CHECK(appsCh->intent_size == 512u && appsCh->intent_count == 8u);
    CHECK(appsCh->lcid == 1u && adspCh->lcid == 1u);

    for (INT32 round = 0; round < 200; ++round) {
        QcomGlinkStats a, b;
        qcom_glink_poll(&gApps);
        qcom_glink_poll(&gAdsp);
        qcom_glink_stats(&gApps, appsCh, &a);
        qcom_glink_stats(&gAdsp, adspCh, &b);
        if (gAppsUp && gAdspUp && a.remote_intents == 8u && b.remote_intents == 8u) break;
    }
    CHECK(gAppsUp == 1 && gAdspUp == 1);
    CHECK(gDesc[0] == gDesc[1]); /* APPS TX drained by the ADSP */

    qcom_glink_stats(&gApps, appsCh, &stats);
    CHECK(stats.version_sent == 1);
    CHECK(stats.version_acked == 1);
    CHECK(stats.local_open == 1);
    CHECK(stats.open_acked == 1);
    CHECK(stats.remote_open == 1);
    CHECK(stats.up == 1);
    CHECK(stats.local_intents == 8u);
    CHECK(stats.local_intent_bytes == 512u);
    CHECK(stats.remote_intents == 8u);
    CHECK(stats.tx_packets == 0u && stats.rx_packets == 0u);
    qcom_glink_stats(&gAdsp, adspCh, &stats);
    CHECK(stats.up == 1 && stats.local_intents == 8u && stats.remote_intents == 8u);

    SECTION("GLINK single packet and error paths");

    {
        UINT8 packet[64];
        fill_pattern(packet, sizeof packet, 0x11u);
        CHECK(qcom_glink_send(&gApps, appsCh, packet, 64u) == QcomGlinkOk);
        CHECK(qcom_glink_send(&gApps, appsCh, packet, 3000u) == QcomGlinkTooBig);
        CHECK(qcom_glink_send(&gApps, appsCh, 0, 4u) == QcomGlinkArgument);
        drain_link();
        CHECK(gAdspRx.packets == 1u && gAdspRx.last_length == 64u);
        CHECK(std::memcmp(gAdspRx.last, packet, 64u) == 0);
        qcom_glink_stats(&gApps, appsCh, &stats);
        CHECK(stats.tx_packets == 1u && stats.tx_bytes == 64u);
        qcom_glink_stats(&gAdsp, adspCh, &stats);
        CHECK(stats.rx_packets == 1u && stats.rx_bytes == 64u);
    }

    SECTION("GLINK TX_DATA wrap across the FIFO end");

    {
        UINT8 big[400];
        UINT32 previous = *appsTx.head;
        UINT8 wrapped = 0;
        fill_pattern(big, sizeof big, 0x5Au);
        for (UINT32 i = 0; i < 10u; ++i) {
            CHECK(qcom_glink_send(&gApps, appsCh, big, sizeof big) == QcomGlinkOk);
            if (*appsTx.head < previous) wrapped = 1;
            previous = *appsTx.head;
            qcom_glink_poll(&gAdsp); /* consumes, sends RX_DONE into the other FIFO */
            qcom_glink_poll(&gApps);
        }
        CHECK(wrapped == 1);
        CHECK(gAdspRx.packets == 11u);
        CHECK(gAdspRx.bytes == 64u + 10u * 400u);
        CHECK(gAdspRx.last_length == 400u);
        CHECK(std::memcmp(gAdspRx.last, big, 400u) == 0);
        CHECK(gDesc[0] == gDesc[1]);
        CHECK(gDesc[2] == gDesc[3]);
    }

    SECTION("GLINK RX_DONE wrap at the FIFO end");

    {
        UINT8 small[32];
        fill_pattern(small, sizeof small, 0x77u);
        drain_link();
        /* Leave the ADSP->APPS pipe empty but positioned 8 bytes before the end, so the
         * RX_DONE of the next message ends exactly on the last byte. */
        *adspTx.head = kFifoBytes - 8u;
        *adspTx.tail = kFifoBytes - 8u;
        gAppsRx.packets = 0;
        CHECK(qcom_glink_send(&gApps, appsCh, small, sizeof small) == QcomGlinkOk);
        CHECK(qcom_glink_poll(&gAdsp) == 1);
        CHECK(*adspTx.head == 0u); /* the 8-byte RX_DONE wrapped to offset 0 */
        CHECK(qcom_glink_poll(&gApps) == 1);
        CHECK(*appsRx.tail == 0u);
        /* The intent was released, so the next send still fits. */
        CHECK(qcom_glink_send(&gApps, appsCh, small, sizeof small) == QcomGlinkOk);
        drain_link();
    }

    SECTION("GLINK remote intent exhaustion and recovery");

    {
        UINT8 small[32];
        fill_pattern(small, sizeof small, 0x22u);
        for (UINT32 i = 0; i < QCOM_GLINK_APR_INTENT_COUNT; ++i)
            CHECK(qcom_glink_send(&gApps, appsCh, small, sizeof small) == QcomGlinkOk);
        CHECK(qcom_glink_send(&gApps, appsCh, small, sizeof small) == QcomGlinkAgain);
        CHECK(appsCh->intent_asked == 1);
        drain_link();
        CHECK(qcom_glink_send(&gApps, appsCh, small, sizeof small) == QcomGlinkOk);
        drain_link();
    }

    SECTION("APR probe over GLINK end to end");

    {
        UINT8 probe[64];
        UINT8 rsp[32];
        UINT32 probeLength;
        DaguAprMsg msg;
        DaguAprProbeRsp probeRsp;

        gAdspRx.packets = 0;
        probeLength = dagu_q6afe_build_probe_get_param_v2(probe, sizeof probe, 0x42u,
                                                          DAGU_AFE_PORT_TERT_TDM_RX0,
                                                          DAGU_AFE_MODULE_AUDIO_DEV_INTERFACE,
                                                          DAGU_AFE_PARAM_ID_TDM_CONFIG, 36u);
        CHECK(probeLength == 56u);
        CHECK(qcom_glink_send(&gApps, appsCh, probe, probeLength) == QcomGlinkOk);
        drain_link();
        CHECK(gAdspRx.packets == 1u && gAdspRx.last_length == probeLength);
        CHECK(dagu_apr_parse(gAdspRx.last, gAdspRx.last_length, &msg) == 0);
        CHECK(msg.opcode == DAGU_AFE_CMD_GET_PARAM_V2 && msg.token == 0x42u);

        /* The simulated ADSP answers with AFE_PORT_CMDRSP_GET_PARAM_V2, status 0. */
        std::memset(rsp, 0, sizeof rsp);
        wr16(rsp + 0, DAGU_APR_HDR_FIELD(DAGU_APR_MSG_TYPE_CMD_RSP, DAGU_APR_HDR_WORDS, 0));
        wr16(rsp + 2, 24u);
        rsp[4] = (UINT8)DAGU_APR_SVC_AFE;
        rsp[5] = (UINT8)DAGU_APR_DOMAIN_ADSP;
        rsp[8] = (UINT8)DAGU_APR_SVC_AFE;
        rsp[9] = (UINT8)DAGU_APR_DOMAIN_APPS;
        wr16(rsp + 6, 0u);
        wr16(rsp + 10, 0u);
        wr32(rsp + 12, 0x42u);
        wr32(rsp + 16, DAGU_AFE_CMDRSP_GET_PARAM_V2);
        wr32(rsp + 20, 0u);
        gAppsRx.packets = 0;
        CHECK(qcom_glink_send(&gAdsp, adspCh, rsp, 24u) == QcomGlinkOk);
        drain_link();
        CHECK(gAppsRx.packets == 1u && gAppsRx.last_length == 24u);
        CHECK(dagu_apr_parse(gAppsRx.last, gAppsRx.last_length, &msg) == 0);
        CHECK(dagu_apr_decode_probe_rsp(&msg, &probeRsp) == 0);
        CHECK(probeRsp.alive == 1 && probeRsp.status == 0u);
        CHECK(probeRsp.command_opcode == DAGU_AFE_CMD_GET_PARAM_V2);
    }

    SECTION("GLINK corrupt stream stops the link");

    {
        drain_link();
        /* A command that is not part of the protocol. */
        std::memset(gFifoAdsp, 0, 16);
        gFifoAdsp[0] = 0x3Fu;
        *adspTx.head = 8u;
        *adspTx.tail = 0u;
        CHECK(qcom_glink_poll(&gApps) == QcomGlinkCorrupt);
        CHECK(gApps.broken == 1);
        CHECK(qcom_glink_poll(&gApps) == QcomGlinkCorrupt);
    }
}

/* ------------------------------------------------------------------ APR / AFE */

static void test_apr_parse(void)
{
    UINT8 pkt[64];
    UINT32 len;
    DaguAprMsg msg;
    DaguAprBasicRsp basic;

    SECTION("APR header and basic response");

    len = dagu_q6afe_build_probe_get_param_v2(pkt, sizeof pkt, 0x11223344u,
                                              DAGU_AFE_PORT_TERT_TDM_RX0,
                                              DAGU_AFE_MODULE_AUDIO_DEV_INTERFACE,
                                              DAGU_AFE_PARAM_ID_TDM_CONFIG, 36u);
    CHECK(len == 56u);
    CHECK(rd16(pkt + 0) == 0x0250u); /* seq cmd, 5 header words, version 0 */
    CHECK(rd16(pkt + 2) == 56u);
    CHECK(pkt[4] == 4u && pkt[5] == 5u);   /* AFE on APPS */
    CHECK(pkt[8] == 4u && pkt[9] == 4u);   /* AFE on ADSP */
    CHECK(rd32(pkt + 12) == 0x11223344u);
    CHECK(rd32(pkt + 16) == DAGU_AFE_CMD_GET_PARAM_V2);

    /* GET_PARAM_V2 payload: port, payload_size, mem_hdr, module, param, param_hdr_v1. */
    CHECK(rd16(pkt + 20) == 0x9020u);
    CHECK(rd16(pkt + 22) == 48u); /* 12 + 36 */
    CHECK(rd32(pkt + 24) == 0u && rd32(pkt + 28) == 0u && rd32(pkt + 32) == 0u);
    CHECK(rd32(pkt + 36) == DAGU_AFE_MODULE_AUDIO_DEV_INTERFACE);
    CHECK(rd32(pkt + 40) == DAGU_AFE_PARAM_ID_TDM_CONFIG);
    CHECK(rd32(pkt + 44) == DAGU_AFE_MODULE_AUDIO_DEV_INTERFACE);
    CHECK(rd32(pkt + 48) == DAGU_AFE_PARAM_ID_TDM_CONFIG);
    CHECK(rd16(pkt + 52) == 36u && rd16(pkt + 54) == 0u);

    CHECK(dagu_apr_parse(pkt, len, &msg) == 0);
    CHECK(msg.pkt_size == 56u && msg.payload_size == 36u);
    CHECK(msg.src_svc == DAGU_APR_SVC_AFE && msg.src_domain == DAGU_APR_DOMAIN_APPS);
    CHECK(msg.dest_svc == DAGU_APR_SVC_AFE && msg.dest_domain == DAGU_APR_DOMAIN_ADSP);
    CHECK(msg.token == 0x11223344u);
    CHECK(dagu_apr_parse(pkt, 19u, &msg) != 0);
    CHECK(dagu_apr_parse(pkt, 30u, &msg) != 0); /* pkt_size says 56 */
    CHECK(dagu_apr_parse(0, len, &msg) != 0);

    /* APR_BASIC_RSP_RESULT: cmd_opcode + status. */
    std::memset(pkt, 0, sizeof pkt);
    wr16(pkt + 0, DAGU_APR_HDR_FIELD(DAGU_APR_MSG_TYPE_CMD_RSP, DAGU_APR_HDR_WORDS, 0));
    wr16(pkt + 2, 28u);
    pkt[4] = (UINT8)DAGU_APR_SVC_AFE;
    pkt[5] = (UINT8)DAGU_APR_DOMAIN_ADSP;
    pkt[8] = (UINT8)DAGU_APR_SVC_AFE;
    pkt[9] = (UINT8)DAGU_APR_DOMAIN_APPS;
    wr32(pkt + 12, 7u);
    wr32(pkt + 16, DAGU_APR_BASIC_RSP_RESULT);
    wr32(pkt + 20, DAGU_AFE_CMD_GET_PARAM_V2);
    wr32(pkt + 24, 5u);
    CHECK(dagu_apr_parse(pkt, 28u, &msg) == 0);
    CHECK(msg.opcode == DAGU_APR_BASIC_RSP_RESULT);
    CHECK(dagu_apr_decode_basic_rsp(&msg, &basic) == 0);
    CHECK(basic.cmd_opcode == DAGU_AFE_CMD_GET_PARAM_V2 && basic.status == 5u);

    {
        DaguAprProbeRsp probeRsp;
        CHECK(dagu_apr_decode_probe_rsp(&msg, &probeRsp) == 0);
        CHECK(probeRsp.alive == 1 && probeRsp.status == 5u);
        wr32(pkt + 20, DAGU_AFE_CMD_DEVICE_START); /* a different command: not our probe */
        CHECK(dagu_apr_parse(pkt, 28u, &msg) == 0);
        CHECK(dagu_apr_decode_probe_rsp(&msg, &probeRsp) != 0);
        CHECK(probeRsp.alive == 0);
    }
}

static void test_afe_builders(void)
{
    UINT8 pkt[128];
    UINT32 len;
    DaguAfeTdmCfg tdm;
    DaguAfeSlotMap map;
    const UINT16 offsets[2] = {0u, 4u};

    SECTION("Q6AFE tertiary TDM config (AFE_PARAM_ID_TDM_CONFIG 0x1029D)");

    dagu_afe_tdm_default(2u, 0x3u, &tdm);
    CHECK(tdm.sample_rate == 48000u && tdm.bit_width == 16u);
    CHECK(tdm.nslots_per_frame == 4u && tdm.slot_width == 32u);
    CHECK(tdm.sync_mode == 0u && tdm.sync_src == 1u);
    CHECK(tdm.ctrl_invert_sync_pulse == 1u && tdm.ctrl_sync_data_delay == 1u);
    CHECK(tdm.slot_mask == 3u);

    len = dagu_q6afe_build_tdm_config(pkt, sizeof pkt, 0x99u, DAGU_AFE_PORT_TERT_TDM_RX0, &tdm);
    CHECK(len == 84u);
    CHECK(rd16(pkt + 2) == 84u);
    CHECK(rd32(pkt + 16) == DAGU_AFE_CMD_SET_PARAM_V2);
    CHECK(rd16(pkt + 20) == 0x9020u);
    CHECK(rd16(pkt + 22) == 48u); /* payload_size = 12 + 36 */
    CHECK(rd32(pkt + 24) == 0u && rd32(pkt + 28) == 0u && rd32(pkt + 32) == 0u);
    CHECK(rd32(pkt + 36) == DAGU_AFE_MODULE_AUDIO_DEV_INTERFACE);
    CHECK(rd32(pkt + 40) == 0x0001029Du);
    CHECK(rd16(pkt + 44) == 36u && rd16(pkt + 46) == 0u);
    /* struct afe_param_id_tdm_cfg, 36 packed bytes at offset 48. */
    CHECK(rd32(pkt + 48) == 1u);       /* tdm_cfg_minor_version */
    CHECK(rd32(pkt + 52) == 2u);       /* num_channels */
    CHECK(rd32(pkt + 56) == 48000u);   /* sample_rate */
    CHECK(rd32(pkt + 60) == 16u);      /* bit_width */
    CHECK(rd16(pkt + 64) == 0u);       /* data_format: linear PCM */
    CHECK(rd16(pkt + 66) == 0u);       /* sync_mode: short sync bit */
    CHECK(rd16(pkt + 68) == 1u);       /* sync_src: internal */
    CHECK(rd16(pkt + 70) == 4u);       /* nslots_per_frame */
    CHECK(rd16(pkt + 72) == 0u);       /* ctrl_data_out_enable */
    CHECK(rd16(pkt + 74) == 1u);       /* ctrl_invert_sync_pulse */
    CHECK(rd16(pkt + 76) == 1u);       /* ctrl_sync_data_delay */
    CHECK(rd16(pkt + 78) == 32u);      /* slot_width */
    CHECK(rd32(pkt + 80) == 3u);       /* slot_mask: slots 0 and 1 */

    SECTION("Q6AFE TDM slot mapping (AFE_PARAM_ID_PORT_SLOT_MAPPING_CONFIG 0x10297)");

    dagu_afe_slot_map_default(2u, 32u, offsets, &map);
    CHECK(map.offset[0] == 0u && map.offset[1] == 4u);
    CHECK(map.offset[2] == 0xFFFFu && map.offset[7] == 0xFFFFu);
    len = dagu_q6afe_build_slot_mapping(pkt, sizeof pkt, 0x9Au, DAGU_AFE_PORT_TERT_TDM_RX0, &map);
    CHECK(len == 76u);
    CHECK(rd32(pkt + 16) == DAGU_AFE_CMD_SET_PARAM_V2);
    CHECK(rd32(pkt + 36) == DAGU_AFE_MODULE_TDM);
    CHECK(rd32(pkt + 40) == 0x00010297u);
    CHECK(rd16(pkt + 44) == 28u);
    CHECK(rd16(pkt + 22) == 40u); /* 12 + 28 */
    CHECK(rd32(pkt + 48) == 1u);  /* minor_version */
    CHECK(rd16(pkt + 52) == 2u);
    CHECK(rd16(pkt + 54) == 32u);
    CHECK(rd32(pkt + 56) == 0u);  /* MSB aligned */
    CHECK(rd16(pkt + 60) == 0u && rd16(pkt + 62) == 4u);
    CHECK(rd16(pkt + 64) == 0xFFFFu);

    SECTION("Q6AFE device start/stop");

    len = dagu_q6afe_build_device_start(pkt, sizeof pkt, 1u, DAGU_AFE_PORT_TERT_TDM_RX1, 1u);
    CHECK(len == 24u);
    CHECK(rd32(pkt + 16) == 0x000100E5u);
    CHECK(rd16(pkt + 20) == 0x9022u && rd16(pkt + 22) == 0u);
    len = dagu_q6afe_build_device_start(pkt, sizeof pkt, 1u, DAGU_AFE_PORT_TERT_TDM_RX1, 0u);
    CHECK(len == 24u && rd32(pkt + 16) == 0x000100E6u);

    SECTION("builder capacity and argument handling");

    CHECK(dagu_q6afe_build_tdm_config(pkt, 83u, 0, DAGU_AFE_PORT_TERT_TDM_RX0, &tdm) == 0u);
    CHECK(dagu_q6afe_build_tdm_config(0, sizeof pkt, 0, DAGU_AFE_PORT_TERT_TDM_RX0, &tdm) == 0u);
    CHECK(dagu_q6afe_build_slot_mapping(pkt, sizeof pkt, 0, DAGU_AFE_PORT_TERT_TDM_RX0, 0) == 0u);
    CHECK(dagu_q6adm_build_open_v5(pkt, sizeof pkt, 0, 0x9020u, 1u, 0u, 16u, 48000u) == 0u);
    CHECK(dagu_q6asm_build_media_fmt_pcm_v2(pkt, sizeof pkt, 0, 1u, 1u, 9u, 16u, 48000u) == 0u);
}

static void test_adm_asm_builders(void)
{
    UINT8 pkt[128];
    UINT32 len;

    SECTION("Q6ADM device open / matrix map / close");

    len = dagu_q6adm_build_open_v5(pkt, sizeof pkt, 0x21u, DAGU_AFE_PORT_TERT_TDM_RX0,
                                   DAGU_ADM_COPP_OPEN_RX, 2u, 16u, 48000u);
    CHECK(len == 48u);
    CHECK(rd16(pkt + 2) == 48u);
    CHECK(rd32(pkt + 16) == 0x00010326u);
    CHECK(rd16(pkt + 6) == 0x9020u && rd16(pkt + 10) == 0x9020u);
    CHECK(rd16(pkt + 20) == 0u);      /* flags */
    CHECK(rd16(pkt + 22) == 1u);      /* mode_of_operation: RX COPP */
    CHECK(rd16(pkt + 26) == 0xFFFFu); /* endpoint_id_2 ignored */
    CHECK(rd32(pkt + 28) == 0x00010312u); /* NULL_COPP_TOPOLOGY */
    CHECK(rd16(pkt + 32) == 2u && rd16(pkt + 34) == 16u);
    CHECK(rd32(pkt + 36) == 48000u);
    CHECK(pkt[40] == 1u && pkt[41] == 2u); /* FL, FR */

    len = dagu_q6adm_build_matrix_map_v5(pkt, sizeof pkt, 0x22u, DAGU_ADM_MATRIX_AUDIO_RX,
                                         1u, 0x1234u);
    CHECK(len == 36u);
    CHECK(rd32(pkt + 16) == 0x00010325u);
    CHECK(rd32(pkt + 20) == 0u); /* AUDIO_RX */
    CHECK(rd32(pkt + 24) == 1u); /* num_sessions */
    CHECK(rd16(pkt + 28) == 1u && rd16(pkt + 30) == 1u);
    CHECK(rd16(pkt + 32) == 0x1234u && rd16(pkt + 34) == 0u);

    len = dagu_q6adm_build_close_v5(pkt, sizeof pkt, 0x23u, DAGU_AFE_PORT_TERT_TDM_RX0, 0x1234u);
    CHECK(len == 20u && rd32(pkt + 16) == 0x00010327u);
    CHECK(rd16(pkt + 6) == 0x9020u && rd16(pkt + 10) == 0x1234u);

    SECTION("Q6ASM open write / mem map / media fmt / run / write / close");

    len = dagu_q6asm_build_open_write_v3(pkt, sizeof pkt, 0x31u, 1u, 1u, 16u);
    CHECK(len == 36u);
    CHECK(rd32(pkt + 16) == 0x00010DB3u);
    CHECK(rd16(pkt + 6) == 0x0101u && rd16(pkt + 10) == 0x0101u); /* session 1, stream 1 */
    CHECK(rd32(pkt + 20) == 0u);
    CHECK(rd16(pkt + 24) == 0u); /* ASM_END_POINT_DEVICE_MATRIX */
    CHECK(rd16(pkt + 26) == 16u);
    CHECK(rd32(pkt + 28) == 0x00010C68u); /* NULL_POPP_TOPOLOGY */
    CHECK(rd32(pkt + 32) == 0x00010DA5u); /* ASM_MEDIA_FMT_MULTI_CHANNEL_PCM_V2 */

    len = dagu_q6asm_build_mem_map(pkt, sizeof pkt, 0x32u, 0x8bb00000u, 0x4000u);
    CHECK(len == 40u);
    CHECK(rd32(pkt + 16) == 0x00010D92u);
    CHECK(rd16(pkt + 20) == 3u); /* SHMEM8_4K_POOL */
    CHECK(rd16(pkt + 22) == 1u);
    CHECK(rd32(pkt + 24) == 0u);
    CHECK(rd32(pkt + 28) == 0x8bb00000u);
    CHECK(rd32(pkt + 32) == 0u);
    CHECK(rd32(pkt + 36) == 0x4000u);

    len = dagu_q6asm_build_media_fmt_pcm_v2(pkt, sizeof pkt, 0x33u, 1u, 1u, 2u, 16u, 48000u);
    CHECK(len == 44u);
    CHECK(rd32(pkt + 16) == 0x00010D98u);
    CHECK(rd32(pkt + 20) == 20u); /* fmt_blk_size */
    CHECK(rd16(pkt + 24) == 2u && rd16(pkt + 26) == 16u);
    CHECK(rd32(pkt + 28) == 48000u);
    CHECK(rd16(pkt + 32) == 1u); /* is_signed */
    CHECK(pkt[36] == 1u && pkt[37] == 2u);

    len = dagu_q6asm_build_run_v2(pkt, sizeof pkt, 0x34u, 1u, 1u);
    CHECK(len == 32u && rd32(pkt + 16) == 0x00010DAAu);
    CHECK(rd32(pkt + 20) == 0u && rd32(pkt + 24) == 0u && rd32(pkt + 28) == 0u);

    len = dagu_q6asm_build_write_v2(pkt, sizeof pkt, 0x35u, 1u, 1u, 0x90000000u, 0x77u,
                                    0x1000u, 0x55u);
    CHECK(len == 52u);
    CHECK(rd32(pkt + 16) == 0x00010DABu);
    CHECK(rd32(pkt + 20) == 0x90000000u && rd32(pkt + 24) == 0u);
    CHECK(rd32(pkt + 28) == 0x77u);
    CHECK(rd32(pkt + 32) == 0x1000u);
    CHECK(rd32(pkt + 36) == 0x55u);
    CHECK(rd32(pkt + 40) == 0u && rd32(pkt + 44) == 0u && rd32(pkt + 48) == 0u);

    len = dagu_q6asm_build_close(pkt, sizeof pkt, 0x36u, 1u, 1u);
    CHECK(len == 20u && rd32(pkt + 16) == 0x00010BCDu && rd16(pkt + 6) == 0x0101u);

    len = dagu_q6asm_build_mem_unmap(pkt, sizeof pkt, 0x37u, 0x77u);
    CHECK(len == 24u && rd32(pkt + 16) == 0x00010D94u && rd32(pkt + 20) == 0x77u);

    SECTION("APR response decoders");

    {
        DaguAprMsg msg;
        DaguAprAdmOpenRsp adm;
        DaguAprAsmMapRsp mapRsp;
        DaguAprAsmWriteDone done;

        std::memset(pkt, 0, sizeof pkt);
        wr16(pkt + 0, DAGU_APR_HDR_FIELD(DAGU_APR_MSG_TYPE_CMD_RSP, DAGU_APR_HDR_WORDS, 0));
        wr16(pkt + 2, 28u);
        wr32(pkt + 16, DAGU_ADM_CMDRSP_DEVICE_OPEN_V5);
        wr32(pkt + 20, 0u);
        wr16(pkt + 24, 0x4321u);
        CHECK(dagu_apr_parse(pkt, 28u, &msg) == 0);
        CHECK(dagu_apr_decode_adm_open_rsp(&msg, &adm) == 0);
        CHECK(adm.status == 0u && adm.copp_id == 0x4321u);

        std::memset(pkt, 0, sizeof pkt);
        wr16(pkt + 0, DAGU_APR_HDR_FIELD(DAGU_APR_MSG_TYPE_CMD_RSP, DAGU_APR_HDR_WORDS, 0));
        wr16(pkt + 2, 24u);
        wr32(pkt + 16, DAGU_ASM_CMDRSP_SHARED_MEM_MAP);
        wr32(pkt + 20, 0xCAFEu);
        CHECK(dagu_apr_parse(pkt, 24u, &msg) == 0);
        CHECK(dagu_apr_decode_asm_map_rsp(&msg, &mapRsp) == 0);
        CHECK(mapRsp.mem_map_handle == 0xCAFEu);

        std::memset(pkt, 0, sizeof pkt);
        wr16(pkt + 0, DAGU_APR_HDR_FIELD(DAGU_APR_MSG_TYPE_CMD_RSP, DAGU_APR_HDR_WORDS, 0));
        wr16(pkt + 2, 36u);
        wr32(pkt + 16, DAGU_ASM_DATA_EVENT_WRITE_DONE_V2);
        wr32(pkt + 20, 0x1000u);
        wr32(pkt + 24, 0x0u);
        wr32(pkt + 28, 0x77u);
        wr32(pkt + 32, 0u);
        CHECK(dagu_apr_parse(pkt, 36u, &msg) == 0);
        CHECK(dagu_apr_decode_asm_write_done(&msg, &done) == 0);
        CHECK(done.buf_addr_lsw == 0x1000u && done.mem_map_handle == 0x77u && done.status == 0u);
    }
}

static void test_dmic_capture_builders(void)
{
    UINT8 pkt[128];
    UINT32 len;
    DaguAprMsg msg;
    DaguAprAsmReadDone readDone;
    DaguAprAfeVoteRsp voteRsp;

    SECTION("Phase E board constants (Bolero VA/TX macro + LPI DMIC)");

    CHECK(DAGU_LPASS_LPI_TLMM_BASE == 0x033C0000ULL);
    CHECK(DAGU_LPASS_LPI_TLMM_SIZE == 0xE000u && DAGU_LPASS_LPI_STRIDE == 0x1000u);
    CHECK(DAGU_LPASS_VA_MACRO_BASE == 0x03370000ULL && DAGU_LPASS_VA_MACRO_SIZE == 0x1000u);
    CHECK(DAGU_LPASS_TX_MACRO_BASE == 0x03220000ULL && DAGU_LPASS_TX_MACRO_SIZE == 0x1000u);
    CHECK(DAGU_LPI_GPIO_DMIC01_CLK == 6u && DAGU_LPI_GPIO_DMIC01_DATA == 7u);
    CHECK(DAGU_LPI_GPIO_DMIC23_CLK == 8u && DAGU_LPI_GPIO_DMIC23_DATA == 9u);
    /* Single-channel capture rides DEC0 with active_channels_mask 0x01, matching the vendor's
     * va-enroll-mic / speaker-mic paths; DEC2 + mask 0x04 is a combination the vendor never uses. */
    CHECK(DAGU_BOLERO_DECIMATOR == 0u && DAGU_BOLERO_DMIC_DIV_2P4M == 2u);
    CHECK(DAGU_BOLERO_MCLK_HZ == 19200000u && DAGU_BOLERO_MCLK_FALLBACK_HZ == 9600000u);
    CHECK(DAGU_AUDIO_MIC_PORT == 0xB037u && DAGU_AUDIO_VA_MIC_PORT == 0xB021u);
    CHECK(DAGU_AUDIO_MIC_PORT == DAGU_AFE_PORT_TX_CODEC_DMA_TX_3);
    CHECK(DAGU_AUDIO_VA_MIC_PORT == DAGU_AFE_PORT_VA_CODEC_DMA_TX_0);
    CHECK(DAGU_AUDIO_MIC_DMIC_COUNT == 4u);
    CHECK(DAGU_AUDIO_MIC_SAMPLE_RATE == 48000u && DAGU_AUDIO_MIC_BITS == 16u &&
          DAGU_AUDIO_MIC_CHANNELS == 1u);
    /* ABI v2: the HAL capture publishes 2 channels (ch0 Top/AMIC5, ch1 Main/AMIC1); the
     * single-mic `audio.mic` diagnostic stays 1ch. */
    CHECK(DAGU_AUDIO_IN_CHANNELS == 2u);
    CHECK(DAGU_AUDIO_CAP_CHANNELS == DAGU_AUDIO_IN_CHANNELS);
    CHECK(DAGU_AUDIO_CAP_CHANNELS == 2u);
    CHECK(DAGU_AUDIO_OUT_RING_CHANNELS == DAGU_AUDIO_OUT_CHANNELS);
    CHECK(DAGU_AUDIO_OUT_RING_CHANNELS == 4u);
    CHECK(DAGU_AUDIO_TDM_SLOTS == 4u);

    SECTION("Q6AFE CODEC_DMA TX config (AFE_PARAM_CODEC_DMA_CONFIG 0x102B8)");

    len = dagu_q6afe_build_cdc_dma_cfg(pkt, sizeof pkt, 0x41u, DAGU_AFE_PORT_TX_CODEC_DMA_TX_3,
                                       DAGU_AUDIO_MIC_SAMPLE_RATE, DAGU_AUDIO_MIC_BITS,
                                       DAGU_AUDIO_MIC_DMIC_COUNT, 0u);
    CHECK(len == 64u);
    CHECK(rd16(pkt + 2) == 64u);
    CHECK(pkt[4] == DAGU_APR_SVC_AFE && pkt[5] == DAGU_APR_DOMAIN_APPS);
    CHECK(pkt[8] == DAGU_APR_SVC_AFE && pkt[9] == DAGU_APR_DOMAIN_ADSP);
    CHECK(rd32(pkt + 12) == 0x41u);
    CHECK(rd32(pkt + 16) == DAGU_AFE_CMD_SET_PARAM_V2);
    CHECK(rd16(pkt + 20) == 0xB037u);          /* TX_CODEC_DMA_TX_3 */
    CHECK(rd16(pkt + 22) == 28u);              /* payload_size = 12 + 16 */
    CHECK(rd32(pkt + 24) == 0u && rd32(pkt + 28) == 0u && rd32(pkt + 32) == 0u);
    CHECK(rd32(pkt + 36) == DAGU_AFE_MODULE_AUDIO_DEV_INTERFACE);
    CHECK(rd32(pkt + 40) == 0x000102B8u);
    CHECK(rd16(pkt + 44) == 16u && rd16(pkt + 46) == 0u);
    CHECK(rd32(pkt + 48) == 1u);               /* minor_version */
    CHECK(rd32(pkt + 52) == 48000u);           /* sample_rate */
    CHECK(rd16(pkt + 56) == 16u);              /* bit_width */
    CHECK(rd16(pkt + 58) == 0u);               /* linear PCM */
    CHECK(rd16(pkt + 60) == 4u);               /* num_channels */
    CHECK(rd16(pkt + 62) == 0xFu);             /* default mask = low 4 bits */
    CHECK(dagu_apr_parse(pkt, len, &msg) == 0);
    CHECK(msg.opcode == DAGU_AFE_CMD_SET_PARAM_V2 && msg.payload_size == 44u);

    /* The HAL 2ch capture config: 2 ch with DEC0+DEC1 selected (active mask 0x03, 1920 B per
     * 10 ms period at 48 kHz / 16-bit). */
    len = dagu_q6afe_build_cdc_dma_cfg(pkt, sizeof pkt, 0x43u, DAGU_AFE_PORT_TX_CODEC_DMA_TX_3,
                                       DAGU_AUDIO_MIC_SAMPLE_RATE, DAGU_AUDIO_MIC_BITS,
                                       DAGU_AUDIO_CAP_CHANNELS, 0x03u);
    CHECK(len == 64u && rd16(pkt + 20) == 0xB037u);
    CHECK(rd16(pkt + 60) == 2u);   /* num_channels */
    CHECK(rd16(pkt + 62) == 0x03u); /* active_ch_mask DEC0 + DEC1 */
    CHECK(DAGU_AUDIO_PERIOD_FRAMES * DAGU_AUDIO_CAP_CHANNELS * 2u == 1920u);

    /* Explicit mask and the VA macro port travel verbatim. */
    len = dagu_q6afe_build_cdc_dma_cfg(pkt, sizeof pkt, 0x42u, DAGU_AFE_PORT_VA_CODEC_DMA_TX_0,
                                       48000u, 16u, 1u, 0x1u);
    CHECK(len == 64u && rd16(pkt + 20) == 0xB021u);
    CHECK(rd16(pkt + 60) == 1u && rd16(pkt + 62) == 1u);

    SECTION("Q6AFE remote LPASS hardware vote / devote");

    len = dagu_q6afe_build_lpass_hw_vote(pkt, sizeof pkt, 0x51u, DAGU_AFE_LPASS_HW_MACRO_BLOCK,
                                         "VA");
    CHECK(len == 32u);
    CHECK(rd16(pkt + 2) == 32u);
    CHECK(rd16(pkt + 0) == 0x0250u); /* seq cmd, 5 header words, version 0 */
    CHECK(rd32(pkt + 16) == DAGU_AFE_CMD_LPASS_HW_VOTE);
    CHECK(rd32(pkt + 20) == DAGU_AFE_LPASS_HW_MACRO_BLOCK);
    CHECK(pkt[24] == 'V' && pkt[25] == 'A');
    CHECK(pkt[26] == 0u && pkt[31] == 0u); /* NUL padded to 8 bytes */

    len = dagu_q6afe_build_lpass_hw_vote(pkt, sizeof pkt, 0x52u, DAGU_AFE_LPASS_HW_DCODEC_BLOCK,
                                         "ABCDEFGHIJ");
    CHECK(len == 32u && rd32(pkt + 20) == DAGU_AFE_LPASS_HW_DCODEC_BLOCK);
    CHECK(pkt[24] == 'A' && pkt[30] == 'G');
    CHECK(pkt[31] == 0u); /* at most 7 characters, never an unterminated name */

    len = dagu_q6afe_build_lpass_hw_vote(pkt, sizeof pkt, 0x53u, DAGU_AFE_LPASS_HW_MACRO_BLOCK, 0);
    CHECK(len == 32u && pkt[24] == 0u && pkt[31] == 0u);

    len = dagu_q6afe_build_lpass_hw_devote(pkt, sizeof pkt, 0x54u, DAGU_AFE_LPASS_HW_MACRO_BLOCK,
                                           0xDEADBEEFu);
    CHECK(len == 28u);
    CHECK(rd16(pkt + 2) == 28u && rd32(pkt + 16) == DAGU_AFE_CMD_LPASS_HW_DEVOTE);
    CHECK(rd32(pkt + 20) == DAGU_AFE_LPASS_HW_MACRO_BLOCK);
    CHECK(rd32(pkt + 24) == 0xDEADBEEFu);

    SECTION("Q6ASM open read v3 / enc cfg PCM v2 / read v2");

    len = dagu_q6asm_build_open_read_v3(pkt, sizeof pkt, 0x61u, 2u, 1u, 16u);
    CHECK(len == 40u);
    CHECK(rd16(pkt + 2) == 40u);
    CHECK(rd32(pkt + 16) == DAGU_ASM_STREAM_CMD_OPEN_READ_V3);
    CHECK(rd16(pkt + 6) == 0x0201u && rd16(pkt + 10) == 0x0201u); /* session 2, stream 1 */
    CHECK(rd32(pkt + 20) == 0u);       /* mode_flags: legacy stream session */
    CHECK(rd32(pkt + 24) == 0u);       /* src_endpointype: device matrix */
    CHECK(rd32(pkt + 28) == DAGU_ASM_NULL_POPP_TOPOLOGY);
    CHECK(rd32(pkt + 32) == DAGU_ASM_MEDIA_FMT_MULTI_CHANNEL_PCM_V2);
    CHECK(rd16(pkt + 36) == 16u && rd16(pkt + 38) == 0u);

    len = dagu_q6asm_build_enc_cfg_pcm_v2(pkt, sizeof pkt, 0x62u, 2u, 1u, 1u, 16u, 48000u);
    CHECK(len == 56u);
    CHECK(rd16(pkt + 2) == 56u);
    CHECK(rd32(pkt + 16) == DAGU_ASM_STREAM_CMD_SET_ENCDEC_PARAM);
    CHECK(rd16(pkt + 6) == 0x0201u && rd16(pkt + 10) == 0x0201u);
    CHECK(rd32(pkt + 20) == DAGU_ASM_PARAM_ENC_CFG_BLK_V2);
    CHECK(rd32(pkt + 24) == 28u); /* enc_cfg_blk_size */
    CHECK(rd32(pkt + 28) == 0u);  /* frames_per_buf */
    CHECK(rd32(pkt + 32) == 20u); /* fmt_blk_size */
    CHECK(rd16(pkt + 36) == 1u && rd16(pkt + 38) == 16u);
    CHECK(rd32(pkt + 40) == 48000u);
    CHECK(rd16(pkt + 44) == 1u && rd16(pkt + 46) == 0u); /* is_signed, reserved */
    CHECK(pkt[48] == DAGU_PCM_CHANNEL_FC);               /* mono capture maps to FC */
    CHECK(pkt[49] == 0u && pkt[55] == 0u);

    len = dagu_q6asm_build_enc_cfg_pcm_v2(pkt, sizeof pkt, 0x63u, 2u, 1u, 2u, 16u, 48000u);
    CHECK(len == 56u);
    CHECK(pkt[48] == DAGU_PCM_CHANNEL_FL && pkt[49] == DAGU_PCM_CHANNEL_FR);
    CHECK(pkt[50] == 0u);

    len = dagu_q6asm_build_read_v2(pkt, sizeof pkt, 0x64u, 2u, 1u, 0x123456789ULL, 0x99u, 0x1000u,
                                   0x77u);
    CHECK(len == 40u);
    CHECK(rd16(pkt + 2) == 40u);
    CHECK(rd32(pkt + 16) == DAGU_ASM_DATA_CMD_READ_V2);
    CHECK(rd16(pkt + 6) == 0x0201u && rd16(pkt + 10) == 0x0201u);
    CHECK(rd32(pkt + 20) == 0x23456789u); /* addr_lsw */
    CHECK(rd32(pkt + 24) == 0x1u);        /* addr_msw */
    CHECK(rd32(pkt + 28) == 0x99u);
    CHECK(rd32(pkt + 32) == 0x1000u);
    CHECK(rd32(pkt + 36) == 0x77u);

    SECTION("APR read-done and LPASS vote response decoders");

    /* Full 44-byte struct asm_data_event_read_done_v2 (apr_audio-v2.h:7409): the
     * timestamp and flags words sit between offset and num_frames, not after them. */
    std::memset(pkt, 0, sizeof pkt);
    wr16(pkt + 0, DAGU_APR_HDR_FIELD(DAGU_APR_MSG_TYPE_CMD_RSP, DAGU_APR_HDR_WORDS, 0));
    wr16(pkt + 2, 64u);
    pkt[4] = (UINT8)DAGU_APR_SVC_ASM;
    pkt[9] = (UINT8)DAGU_APR_DOMAIN_APPS;
    wr32(pkt + 16, DAGU_ASM_DATA_EVENT_READ_DONE_V2);
    wr32(pkt + 20, 0u);      /* status */
    wr32(pkt + 24, 0x1000u); /* buf_addr_lsw */
    wr32(pkt + 28, 0x2u);    /* buf_addr_msw */
    wr32(pkt + 32, 0x77u);   /* mem_map_handle */
    wr32(pkt + 36, 0x4000u); /* total_size */
    wr32(pkt + 40, 0x200u);  /* offset */
    wr32(pkt + 44, 0x1234u); /* timestamp_lsw (skipped by the decoder) */
    wr32(pkt + 48, 0x5678u); /* timestamp_msw (skipped) */
    wr32(pkt + 52, 0x3u);    /* flags (skipped) */
    wr32(pkt + 56, 0x180u);  /* num_frames */
    wr32(pkt + 60, 0x55u);   /* seq_id */
    CHECK(dagu_apr_parse(pkt, 64u, &msg) == 0);
    CHECK(msg.payload_size == 44u);
    CHECK(dagu_apr_decode_asm_read_done(&msg, &readDone) == 0);
    CHECK(readDone.status == 0u);
    CHECK(readDone.buf_addr_lsw == 0x1000u && readDone.buf_addr_msw == 0x2u);
    CHECK(readDone.mem_map_handle == 0x77u);
    CHECK(readDone.total_size == 0x4000u && readDone.offset == 0x200u);
    CHECK(readDone.num_frames == 0x180u && readDone.seq_id == 0x55u);

    /* 40-byte form: num_frames is present at +36, seq_id is absent and stays 0. */
    wr16(pkt + 2, 60u);
    CHECK(dagu_apr_parse(pkt, 60u, &msg) == 0);
    CHECK(msg.payload_size == 40u);
    CHECK(dagu_apr_decode_asm_read_done(&msg, &readDone) == 0);
    CHECK(readDone.num_frames == 0x180u && readDone.seq_id == 0u);

    /* Minimal 24-byte prefix: status..offset only; the zero-init must clear stale
     * num_frames / seq_id from a previous event. */
    wr16(pkt + 2, 44u);
    CHECK(dagu_apr_parse(pkt, 44u, &msg) == 0);
    CHECK(msg.payload_size == 24u);
    readDone.num_frames = 0xBEEFu;
    readDone.seq_id = 0xBEEFu;
    CHECK(dagu_apr_decode_asm_read_done(&msg, &readDone) == 0);
    CHECK(readDone.status == 0u && readDone.offset == 0x200u);
    CHECK(readDone.num_frames == 0u && readDone.seq_id == 0u);

    /* 20-byte payload (four words) is below the 24-byte minimum: malformed, rejected. */
    wr16(pkt + 2, 40u);
    CHECK(dagu_apr_parse(pkt, 40u, &msg) == 0);
    CHECK(msg.payload_size == 20u);
    CHECK(dagu_apr_decode_asm_read_done(&msg, &readDone) != 0);
    CHECK(dagu_apr_decode_asm_read_done(0, &readDone) != 0);

    /* Right length, wrong event opcode: rejected. */
    wr16(pkt + 2, 64u);
    wr32(pkt + 16, DAGU_ASM_DATA_EVENT_WRITE_DONE_V2);
    CHECK(dagu_apr_parse(pkt, 64u, &msg) == 0);
    CHECK(dagu_apr_decode_asm_read_done(&msg, &readDone) != 0);

    std::memset(pkt, 0, sizeof pkt);
    wr16(pkt + 0, DAGU_APR_HDR_FIELD(DAGU_APR_MSG_TYPE_CMD_RSP, DAGU_APR_HDR_WORDS, 0));
    wr16(pkt + 2, 24u);
    pkt[4] = (UINT8)DAGU_APR_SVC_AFE;
    pkt[9] = (UINT8)DAGU_APR_DOMAIN_APPS;
    wr32(pkt + 16, DAGU_AFE_CMDRSP_LPASS_HW_VOTE);
    wr32(pkt + 20, 0xABCD1234u);
    CHECK(dagu_apr_parse(pkt, 24u, &msg) == 0);
    CHECK(dagu_apr_decode_afe_vote_rsp(&msg, &voteRsp) == 0);
    CHECK(voteRsp.client_handle == 0xABCD1234u);

    /* No payload at all: malformed, rejected. */
    wr16(pkt + 2, 20u);
    CHECK(dagu_apr_parse(pkt, 20u, &msg) == 0);
    CHECK(msg.payload_size == 0u);
    CHECK(dagu_apr_decode_afe_vote_rsp(&msg, &voteRsp) != 0);
    CHECK(dagu_apr_decode_afe_vote_rsp(0, &voteRsp) != 0);

    /* The vote command is not the vote response: rejected. */
    wr16(pkt + 2, 24u);
    wr32(pkt + 16, DAGU_AFE_CMD_LPASS_HW_VOTE);
    CHECK(dagu_apr_parse(pkt, 24u, &msg) == 0);
    CHECK(dagu_apr_decode_afe_vote_rsp(&msg, &voteRsp) != 0);

    SECTION("Q6ADM device open v5: mono live-rec maps to FC");

    len = dagu_q6adm_build_open_v5(pkt, sizeof pkt, 0x71u, DAGU_AFE_PORT_TX_CODEC_DMA_TX_3,
                                   DAGU_ADM_COPP_OPEN_TX_LIVE, 1u, 16u, 48000u);
    CHECK(len == 48u);
    CHECK(rd32(pkt + 16) == DAGU_ADM_CMD_DEVICE_OPEN_V5);
    CHECK(rd16(pkt + 6) == 0xB037u && rd16(pkt + 10) == 0xB037u);
    CHECK(rd16(pkt + 22) == DAGU_ADM_COPP_OPEN_TX_LIVE); /* path 2 = live record */
    CHECK(rd32(pkt + 28) == DAGU_ADM_NULL_COPP_TOPOLOGY);
    CHECK(rd16(pkt + 32) == 1u && rd16(pkt + 34) == 16u);
    CHECK(rd32(pkt + 36) == 48000u);
    CHECK(pkt[40] == DAGU_PCM_CHANNEL_FC);
    CHECK(pkt[41] == 0u && pkt[42] == 0u && pkt[43] == 0u);
    CHECK(pkt[44] == 0u && pkt[45] == 0u && pkt[46] == 0u && pkt[47] == 0u);

    /* 4ch keeps its FL/FR/LS/RS order (the 2ch FL/FR case is pinned above). */
    len = dagu_q6adm_build_open_v5(pkt, sizeof pkt, 0x72u, DAGU_AFE_PORT_TERT_TDM_RX0,
                                   DAGU_ADM_COPP_OPEN_RX, 4u, 16u, 48000u);
    CHECK(len == 48u);
    CHECK(pkt[40] == DAGU_PCM_CHANNEL_FL && pkt[41] == DAGU_PCM_CHANNEL_FR);
    CHECK(pkt[42] == DAGU_PCM_CHANNEL_LS && pkt[43] == DAGU_PCM_CHANNEL_RS);
    CHECK(pkt[44] == 0u && pkt[47] == 0u);

    SECTION("Phase E builder capacity and argument handling");

    CHECK(dagu_q6afe_build_cdc_dma_cfg(pkt, 63u, 0, DAGU_AFE_PORT_TX_CODEC_DMA_TX_3, 48000u, 16u,
                                       4u, 0u) == 0u);
    CHECK(dagu_q6afe_build_cdc_dma_cfg(pkt, sizeof pkt, 0, DAGU_AFE_PORT_TX_CODEC_DMA_TX_3,
                                       48000u, 16u, 0u, 0u) == 0u);
    CHECK(dagu_q6afe_build_cdc_dma_cfg(pkt, sizeof pkt, 0, DAGU_AFE_PORT_TX_CODEC_DMA_TX_3,
                                       48000u, 16u, 9u, 0u) == 0u);
    CHECK(dagu_q6afe_build_cdc_dma_cfg(0, sizeof pkt, 0, DAGU_AFE_PORT_TX_CODEC_DMA_TX_3, 48000u,
                                       16u, 4u, 0u) == 0u);

    CHECK(dagu_q6afe_build_lpass_hw_vote(pkt, 31u, 0, 3u, "VA") == 0u);
    CHECK(dagu_q6afe_build_lpass_hw_vote(0, sizeof pkt, 0, 3u, "VA") == 0u);
    CHECK(dagu_q6afe_build_lpass_hw_devote(pkt, 27u, 0, 3u, 1u) == 0u);
    CHECK(dagu_q6afe_build_lpass_hw_devote(0, sizeof pkt, 0, 3u, 1u) == 0u);

    CHECK(dagu_q6asm_build_open_read_v3(pkt, 39u, 0, 1u, 1u, 16u) == 0u);
    CHECK(dagu_q6asm_build_open_read_v3(0, sizeof pkt, 0, 1u, 1u, 16u) == 0u);
    CHECK(dagu_q6asm_build_enc_cfg_pcm_v2(pkt, 55u, 0, 1u, 1u, 1u, 16u, 48000u) == 0u);
    CHECK(dagu_q6asm_build_enc_cfg_pcm_v2(pkt, sizeof pkt, 0, 1u, 1u, 0u, 16u, 48000u) == 0u);
    CHECK(dagu_q6asm_build_enc_cfg_pcm_v2(pkt, sizeof pkt, 0, 1u, 1u, 9u, 16u, 48000u) == 0u);
    CHECK(dagu_q6asm_build_read_v2(pkt, 39u, 0, 1u, 1u, 0u, 0u, 16u, 1u) == 0u);
    CHECK(dagu_q6asm_build_read_v2(0, sizeof pkt, 0, 1u, 1u, 0u, 0u, 16u, 1u) == 0u);
}

static void test_adm_calibration_builders(void)
{
    UINT8 pkt[128];
    UINT32 len;

    SECTION("Q6ADM ACDB calibration opcodes and constants");

    CHECK(DAGU_ADM_CMD_SHARED_MEM_MAP_REGIONS == 0x00010322u);
    CHECK(DAGU_ADM_CMDRSP_SHARED_MEM_MAP_REGIONS == 0x00010323u);
    CHECK(DAGU_ADM_CMD_SHARED_MEM_UNMAP_REGIONS == 0x00010324u);
    CHECK(DAGU_ADM_CMD_SET_PP_PARAMS_V5 == 0x00010328u);
    CHECK(DAGU_ADM_CMD_ADD_TOPOLOGIES == 0x00010335u);
    CHECK(DAGU_ADM_CMD_SET_PP_PARAMS_V6 == 0x0001035Du);
    CHECK(DAGU_ADM_PARAM_HDR_V3_BYTES == 16u); /* module(4)+instance(2)+rsvd(2)+param(4)+size(4) */
    CHECK(DAGU_ADM_SHMEM8_4K_POOL == 3u);      /* ADSP_MEMORY_MAP_SHMEM8_4K_POOL */
    CHECK(DAGU_ADM_SHMEM8_4K_POOL == DAGU_ASM_SHMEM8_4K_POOL);

    SECTION("Q6ADM device open v5 with a custom COPP topology_id");

    len = dagu_q6adm_build_open_v5_topo(pkt, sizeof pkt, 0xA1B2C3D4u,
                                        DAGU_AFE_PORT_TERT_TDM_RX0, DAGU_ADM_COPP_OPEN_RX, 2u,
                                        16u, 48000u, 0x10028000u);
    CHECK(len == 48u);
    CHECK(rd16(pkt + 0) == 0x0250u); /* seq cmd, 5 header words, version 0 */
    CHECK(rd16(pkt + 2) == 48u);
    CHECK(pkt[4] == DAGU_APR_SVC_ADM && pkt[5] == DAGU_APR_DOMAIN_APPS);
    CHECK(pkt[8] == DAGU_APR_SVC_ADM && pkt[9] == DAGU_APR_DOMAIN_ADSP);
    CHECK(rd16(pkt + 6) == 0x9020u && rd16(pkt + 10) == 0x9020u);
    CHECK(rd32(pkt + 12) == 0xA1B2C3D4u);
    CHECK(rd32(pkt + 16) == DAGU_ADM_CMD_DEVICE_OPEN_V5);
    CHECK(rd16(pkt + 20) == 0u);                            /* flags */
    CHECK(rd16(pkt + 22) == DAGU_ADM_COPP_OPEN_RX);         /* mode_of_operation */
    CHECK(rd16(pkt + 24) == 0x9020u);                       /* endpoint_id_1 */
    CHECK(rd16(pkt + 26) == 0xFFFFu);                       /* endpoint_id_2 ignored */
    CHECK(rd32(pkt + 28) == 0x10028000u);                   /* caller topology_id */
    CHECK(rd16(pkt + 32) == 2u && rd16(pkt + 34) == 16u);
    CHECK(rd32(pkt + 36) == 48000u);
    CHECK(pkt[40] == DAGU_PCM_CHANNEL_FL && pkt[41] == DAGU_PCM_CHANNEL_FR);
    CHECK(pkt[42] == 0u && pkt[47] == 0u);

    /* The legacy builder stays byte-identical to open_v5_topo(..., NULL_COPP_TOPOLOGY). */
    {
        UINT8 legacy[64];
        UINT8 topo[64];
        const UINT32 legacyLen = dagu_q6adm_build_open_v5(legacy, sizeof legacy, 0xA1B2C3D4u,
                                                          DAGU_AFE_PORT_TERT_TDM_RX0,
                                                          DAGU_ADM_COPP_OPEN_RX, 2u, 16u,
                                                          48000u);
        const UINT32 topoLen = dagu_q6adm_build_open_v5_topo(topo, sizeof topo, 0xA1B2C3D4u,
                                                             DAGU_AFE_PORT_TERT_TDM_RX0,
                                                             DAGU_ADM_COPP_OPEN_RX, 2u, 16u,
                                                             48000u, DAGU_ADM_NULL_COPP_TOPOLOGY);
        CHECK(legacyLen == 48u && topoLen == 48u);
        CHECK(std::memcmp(legacy, topo, 48u) == 0);
        CHECK(rd32(legacy + 28) == DAGU_ADM_NULL_COPP_TOPOLOGY);
    }

    /* Mono open_v5_topo still maps to FC. */
    len = dagu_q6adm_build_open_v5_topo(pkt, sizeof pkt, 0xA2u, DAGU_AFE_PORT_TX_CODEC_DMA_TX_3,
                                        DAGU_ADM_COPP_OPEN_TX_LIVE, 1u, 16u, 48000u,
                                        0x10015002u);
    CHECK(len == 48u);
    CHECK(rd32(pkt + 28) == 0x10015002u);
    CHECK(pkt[40] == DAGU_PCM_CHANNEL_FC && pkt[41] == 0u);

    CHECK(dagu_q6adm_build_open_v5_topo(pkt, 47u, 0, 0x9020u, 1u, 2u, 16u, 48000u,
                                        0x10028000u) == 0u);
    CHECK(dagu_q6adm_build_open_v5_topo(0, sizeof pkt, 0, 0x9020u, 1u, 2u, 16u, 48000u,
                                        0x10028000u) == 0u);
    CHECK(dagu_q6adm_build_open_v5_topo(pkt, sizeof pkt, 0, 0x9020u, 1u, 0u, 16u, 48000u,
                                        0x10028000u) == 0u);
    CHECK(dagu_q6adm_build_open_v5_topo(pkt, sizeof pkt, 0, 0x9020u, 1u, 9u, 16u, 48000u,
                                        0x10028000u) == 0u);

    SECTION("Q6ADM shared memory map / unmap (0x10322 / 0x10323 / 0x10324)");

    len = dagu_q6adm_build_mem_map(pkt, sizeof pkt, 0xB1u, 0x000000018BB00000ULL, 0x4000u);
    CHECK(len == 40u);
    CHECK(rd16(pkt + 0) == 0x0250u && rd16(pkt + 2) == 40u);
    CHECK(pkt[4] == DAGU_APR_SVC_ADM && pkt[5] == DAGU_APR_DOMAIN_APPS);
    CHECK(rd16(pkt + 6) == 0u);
    CHECK(pkt[8] == DAGU_APR_SVC_ADM && pkt[9] == DAGU_APR_DOMAIN_ADSP);
    CHECK(rd16(pkt + 10) == 0u);
    CHECK(rd32(pkt + 12) == 0xB1u);
    CHECK(rd32(pkt + 16) == DAGU_ADM_CMD_SHARED_MEM_MAP_REGIONS);
    CHECK(rd16(pkt + 20) == DAGU_ADM_SHMEM8_4K_POOL);
    CHECK(rd16(pkt + 22) == 1u);   /* num_regions */
    CHECK(rd32(pkt + 24) == 0u);   /* property_flag: physical address */
    CHECK(rd32(pkt + 28) == 0x8BB00000u); /* shm_addr_lsw */
    CHECK(rd32(pkt + 32) == 0x1u);        /* shm_addr_msw */
    CHECK(rd32(pkt + 36) == 0x4000u);     /* mem_size_bytes */

    /* Same body as the ASM builder; only the service and opcode differ. */
    {
        UINT8 asmPkt[64];
        const UINT32 asmLen = dagu_q6asm_build_mem_map(asmPkt, sizeof asmPkt, 0xB1u,
                                                       0x000000018BB00000ULL, 0x4000u);
        CHECK(asmLen == 40u);
        CHECK(rd32(asmPkt + 16) == DAGU_ASM_CMD_SHARED_MEM_MAP_REGIONS);
        CHECK(std::memcmp(asmPkt + 20, pkt + 20, 20u) == 0);
    }

    {
        DaguAprMsg msg;
        UINT32 handle = 0u;

        /* ADM_CMDRSP_SHARED_MEM_MAP_REGIONS: status-less u32 mem_map_handle payload. */
        std::memset(pkt, 0, sizeof pkt);
        wr16(pkt + 0, DAGU_APR_HDR_FIELD(DAGU_APR_MSG_TYPE_CMD_RSP, DAGU_APR_HDR_WORDS, 0));
        wr16(pkt + 2, 24u);
        pkt[4] = (UINT8)DAGU_APR_SVC_ADM;
        pkt[5] = (UINT8)DAGU_APR_DOMAIN_ADSP;
        pkt[8] = (UINT8)DAGU_APR_SVC_ADM;
        pkt[9] = (UINT8)DAGU_APR_DOMAIN_APPS;
        wr32(pkt + 12, 0xB1u);
        wr32(pkt + 16, DAGU_ADM_CMDRSP_SHARED_MEM_MAP_REGIONS);
        wr32(pkt + 20, 0xCAFEBABEu);
        CHECK(dagu_apr_parse(pkt, 24u, &msg) == 0);
        CHECK(msg.opcode == DAGU_ADM_CMDRSP_SHARED_MEM_MAP_REGIONS);
        CHECK(msg.payload_size == 4u);
        CHECK(dagu_q6adm_parse_mem_map_rsp(msg.payload, msg.payload_size, &handle) == 0);
        CHECK(handle == 0xCAFEBABEu);

        /* Longer response accepted: the handle is the leading word. */
        wr16(pkt + 2, 28u);
        wr32(pkt + 24, 0x11111111u);
        CHECK(dagu_apr_parse(pkt, 28u, &msg) == 0);
        handle = 0u;
        CHECK(dagu_q6adm_parse_mem_map_rsp(msg.payload, msg.payload_size, &handle) == 0);
        CHECK(handle == 0xCAFEBABEu);

        /* Malformed / null arguments are rejected and leave the output untouched. */
        CHECK(dagu_q6adm_parse_mem_map_rsp(msg.payload, 3u, &handle) != 0);
        CHECK(dagu_q6adm_parse_mem_map_rsp(0, 4u, &handle) != 0);
        CHECK(dagu_q6adm_parse_mem_map_rsp(msg.payload, 4u, 0) != 0);
        CHECK(handle == 0xCAFEBABEu);
    }

    len = dagu_q6adm_build_mem_unmap(pkt, sizeof pkt, 0xB2u, 0x55AA55AAu);
    CHECK(len == 24u);
    CHECK(rd16(pkt + 0) == 0x0250u && rd16(pkt + 2) == 24u);
    CHECK(pkt[4] == DAGU_APR_SVC_ADM && pkt[5] == DAGU_APR_DOMAIN_APPS);
    CHECK(rd16(pkt + 6) == 0u);
    CHECK(pkt[8] == DAGU_APR_SVC_ADM && pkt[9] == DAGU_APR_DOMAIN_ADSP);
    CHECK(rd16(pkt + 10) == 0u);
    CHECK(rd32(pkt + 12) == 0xB2u);
    CHECK(rd32(pkt + 16) == DAGU_ADM_CMD_SHARED_MEM_UNMAP_REGIONS);
    CHECK(rd32(pkt + 20) == 0x55AA55AAu);

    CHECK(dagu_q6adm_build_mem_map(pkt, 39u, 0, 0x1000u, 0x1000u) == 0u);
    CHECK(dagu_q6adm_build_mem_map(0, sizeof pkt, 0, 0x1000u, 0x1000u) == 0u);
    CHECK(dagu_q6adm_build_mem_unmap(pkt, 23u, 0, 0x55AA55AAu) == 0u);
    CHECK(dagu_q6adm_build_mem_unmap(0, sizeof pkt, 0, 0x55AA55AAu) == 0u);

    SECTION("Q6ADM add custom topologies out of band (0x10335)");

    len = dagu_q6adm_build_add_topologies(pkt, sizeof pkt, 0xC1u, 0x0000000210001000ULL, 0x77u,
                                          0x200u);
    CHECK(len == 36u);
    CHECK(rd16(pkt + 0) == 0x0250u && rd16(pkt + 2) == 36u);
    CHECK(pkt[4] == DAGU_APR_SVC_ADM && pkt[5] == DAGU_APR_DOMAIN_APPS);
    CHECK(rd16(pkt + 6) == 0u);
    CHECK(pkt[8] == DAGU_APR_SVC_ADM && pkt[9] == DAGU_APR_DOMAIN_ADSP);
    CHECK(rd16(pkt + 10) == 0u);
    CHECK(rd32(pkt + 12) == 0xC1u);
    CHECK(rd32(pkt + 16) == DAGU_ADM_CMD_ADD_TOPOLOGIES);
    CHECK(rd32(pkt + 20) == 0x10001000u); /* payload_addr_lsw */
    CHECK(rd32(pkt + 24) == 0x2u);        /* payload_addr_msw */
    CHECK(rd32(pkt + 28) == 0x77u);       /* mem_map_handle */
    CHECK(rd32(pkt + 32) == 0x200u);      /* payload_size */

    CHECK(dagu_q6adm_build_add_topologies(pkt, 35u, 0, 0x1000u, 1u, 16u) == 0u);
    CHECK(dagu_q6adm_build_add_topologies(0, sizeof pkt, 0, 0x1000u, 1u, 16u) == 0u);

    SECTION("Q6ADM set PP params V6/V5 out of band (0x1035D / 0x10328)");

    len = dagu_q6adm_build_set_pp_params_v6_oob(pkt, sizeof pkt, 0xD1u, 0x1234u,
                                                0x0000000100002000ULL, 0x88u, 16u);
    CHECK(len == 36u);
    CHECK(rd16(pkt + 0) == 0x0250u && rd16(pkt + 2) == 36u);
    CHECK(pkt[4] == DAGU_APR_SVC_ADM && pkt[5] == DAGU_APR_DOMAIN_APPS);
    CHECK(rd16(pkt + 6) == 0u); /* src_port */
    CHECK(pkt[8] == DAGU_APR_SVC_ADM && pkt[9] == DAGU_APR_DOMAIN_ADSP);
    CHECK(rd16(pkt + 10) == 0x1234u); /* dest_port = copp_id */
    CHECK(rd32(pkt + 12) == 0xD1u);
    CHECK(rd32(pkt + 16) == DAGU_ADM_CMD_SET_PP_PARAMS_V6);
    CHECK(rd32(pkt + 20) == 0x2000u); /* data_payload_addr_lsw */
    CHECK(rd32(pkt + 24) == 0x1u);    /* data_payload_addr_msw */
    CHECK(rd32(pkt + 28) == 0x88u);   /* mem_map_handle */
    CHECK(rd32(pkt + 32) == 16u);     /* payload_size: one param_hdr_v3 */

    {
        UINT8 v5[64];
        const UINT32 v5Len = dagu_q6adm_build_set_pp_params_v5_oob(v5, sizeof v5, 0xD1u, 0x1234u,
                                                                   0x0000000100002000ULL, 0x88u,
                                                                   16u);
        CHECK(v5Len == 36u);
        CHECK(rd32(v5 + 16) == DAGU_ADM_CMD_SET_PP_PARAMS_V5);
        /* V5/V6 differ only by opcode: same header prefix (except opcode) and same body. */
        CHECK(std::memcmp(v5, pkt, 16u) == 0);
        CHECK(std::memcmp(v5 + 20, pkt + 20, 16u) == 0);
    }

    CHECK(dagu_q6adm_build_set_pp_params_v6_oob(pkt, 35u, 0, 1u, 0x1000u, 1u, 16u) == 0u);
    CHECK(dagu_q6adm_build_set_pp_params_v6_oob(0, sizeof pkt, 0, 1u, 0x1000u, 1u, 16u) == 0u);
    CHECK(dagu_q6adm_build_set_pp_params_v5_oob(pkt, 35u, 0, 1u, 0x1000u, 1u, 16u) == 0u);
    CHECK(dagu_q6adm_build_set_pp_params_v5_oob(0, sizeof pkt, 0, 1u, 0x1000u, 1u, 16u) == 0u);
}

static void test_q6core_builders(void)
{
    UINT8 pkt[64];
    UINT32 len;

    CHECK(DAGU_APR_SVC_CORE == 0x03u);
    CHECK(DAGU_AVCS_CMD_REGISTER_TOPOLOGIES == 0x00012923u);
    CHECK(DAGU_AVCS_CMD_SHARED_MEM_MAP_REGIONS == 0x00012924u);
    CHECK(DAGU_AVCS_CMDRSP_SHARED_MEM_MAP_REGIONS == 0x00012925u);
    CHECK(DAGU_AVCS_CMD_SHARED_MEM_UNMAP_REGIONS == 0x00012926u);

    SECTION("Q6CORE AVCS map/unmap/register topologies (0x12924 / 0x12925 / 0x12923 / 0x12926)");

    len = dagu_q6core_build_mem_map(pkt, sizeof pkt, 0xE1u, 0x000000018BB00000ULL, 0x4000u);
    CHECK(len == 40u);
    CHECK(rd16(pkt + 0) == 0x0250u && rd16(pkt + 2) == 40u);
    CHECK(pkt[4] == DAGU_APR_SVC_CORE && pkt[5] == DAGU_APR_DOMAIN_APPS);
    CHECK(rd16(pkt + 6) == 0u);
    CHECK(pkt[8] == DAGU_APR_SVC_CORE && pkt[9] == DAGU_APR_DOMAIN_ADSP);
    CHECK(rd16(pkt + 10) == 0u);
    CHECK(rd32(pkt + 12) == 0xE1u);
    CHECK(rd32(pkt + 16) == DAGU_AVCS_CMD_SHARED_MEM_MAP_REGIONS);
    CHECK(rd16(pkt + 20) == DAGU_ADM_SHMEM8_4K_POOL);
    CHECK(rd16(pkt + 22) == 1u);   /* num_regions */
    CHECK(rd32(pkt + 24) == 0u);   /* property_flag: physical address */
    CHECK(rd32(pkt + 28) == 0x8BB00000u);
    CHECK(rd32(pkt + 32) == 0x1u);
    CHECK(rd32(pkt + 36) == 0x4000u);

    /* Same body as the ADM builder; only the CORE service and AVCS opcode differ. */
    {
        UINT8 admPkt[64];
        const UINT32 admLen = dagu_q6adm_build_mem_map(admPkt, sizeof admPkt, 0xE1u,
                                                       0x000000018BB00000ULL, 0x4000u);
        CHECK(admLen == 40u);
        CHECK(rd32(admPkt + 16) == DAGU_ADM_CMD_SHARED_MEM_MAP_REGIONS);
        CHECK(std::memcmp(admPkt + 20, pkt + 20, 20u) == 0);
    }

    len = dagu_q6core_build_mem_unmap(pkt, sizeof pkt, 0xE2u, 0x55AA55AAu);
    CHECK(len == 24u);
    CHECK(rd16(pkt + 0) == 0x0250u && rd16(pkt + 2) == 24u);
    CHECK(pkt[4] == DAGU_APR_SVC_CORE && pkt[5] == DAGU_APR_DOMAIN_APPS);
    CHECK(rd16(pkt + 6) == 0u);
    CHECK(pkt[8] == DAGU_APR_SVC_CORE && pkt[9] == DAGU_APR_DOMAIN_ADSP);
    CHECK(rd16(pkt + 10) == 0u);
    CHECK(rd32(pkt + 12) == 0xE2u);
    CHECK(rd32(pkt + 16) == DAGU_AVCS_CMD_SHARED_MEM_UNMAP_REGIONS);
    CHECK(rd32(pkt + 20) == 0x55AA55AAu);

    len = dagu_q6core_build_register_topologies(pkt, sizeof pkt, 0xE3u,
                                                0x000000018BB00000ULL, 0x77u, 148u);
    CHECK(len == 36u);
    CHECK(rd16(pkt + 0) == 0x0250u && rd16(pkt + 2) == 36u);
    CHECK(pkt[4] == DAGU_APR_SVC_CORE && pkt[5] == DAGU_APR_DOMAIN_APPS);
    CHECK(rd16(pkt + 6) == 0u);
    CHECK(pkt[8] == DAGU_APR_SVC_CORE && pkt[9] == DAGU_APR_DOMAIN_ADSP);
    CHECK(rd16(pkt + 10) == 0u);
    CHECK(rd32(pkt + 12) == 0xE3u);
    CHECK(rd32(pkt + 16) == DAGU_AVCS_CMD_REGISTER_TOPOLOGIES);
    CHECK(rd32(pkt + 20) == 0x8BB00000u); /* payload_addr_lsw */
    CHECK(rd32(pkt + 24) == 0x1u);        /* payload_addr_msw */
    CHECK(rd32(pkt + 28) == 0x77u);       /* mem_map_handle */
    CHECK(rd32(pkt + 32) == 148u);        /* payload_size */

    /* Short/null arguments are rejected. */
    CHECK(dagu_q6core_build_mem_map(pkt, 39u, 0, 0x1000u, 0x1000u) == 0u);
    CHECK(dagu_q6core_build_mem_map(0, sizeof pkt, 0, 0x1000u, 0x1000u) == 0u);
    CHECK(dagu_q6core_build_mem_unmap(pkt, 23u, 0, 0x55AA55AAu) == 0u);
    CHECK(dagu_q6core_build_mem_unmap(0, sizeof pkt, 0, 0x55AA55AAu) == 0u);
    CHECK(dagu_q6core_build_register_topologies(pkt, 35u, 0, 0x1000u, 1u, 148u) == 0u);
    CHECK(dagu_q6core_build_register_topologies(0, sizeof pkt, 0, 0x1000u, 1u, 148u) == 0u);
}

static void test_tone(void)
{
    INT16 stereo[2 * 4800];
    UINT32 phaseL = 0;
    UINT32 phaseR = 0;
    INT32 peakL = 0;
    INT32 peakR = 0;
    UINT32 different = 0;
    UINT32 i;

    SECTION("fixed-point stereo test tone");

    dagu_audio_gen_tone_s16le(stereo, 4800u, 48000u, 440u, 554u, 8192, &phaseL, &phaseR);
    CHECK(phaseL != 0u && phaseR != 0u);
    CHECK(stereo[0] == 0 && stereo[1] == 0); /* phase 0 -> sin 0 */
    for (i = 0; i < 4800u; ++i) {
        const INT32 l = stereo[2u * i];
        const INT32 r = stereo[2u * i + 1u];
        const INT32 al = l < 0 ? -l : l;
        const INT32 ar = r < 0 ? -r : r;
        if (al > peakL) peakL = al;
        if (ar > peakR) peakR = ar;
        if (l != r) different++;
    }
    CHECK(peakL >= 8000 && peakL <= 8192);
    CHECK(peakR >= 8000 && peakR <= 8192);
    CHECK(different > 4000u); /* the two channels are different frequencies */

    /* Continuity: the next buffer starts where the previous one stopped. */
    {
        UINT32 phases[2] = {phaseL, phaseR};
        INT16 next[8];
        dagu_audio_gen_tone_s16le(next, 4u, 48000u, 440u, 554u, 8192, &phaseL, &phaseR);
        CHECK(phaseL != phases[0] && phaseR != phases[1]);
        CHECK(next[0] != 0 || next[1] != 0);
    }

    /* Clamping and degenerate arguments. */
    {
        INT16 one[4] = {1, 2, 3, 4};
        INT16 loud[400];
        INT32 loudPeak = 0;
        UINT32 p0 = 0, p1 = 0;
        UINT32 p2 = 0, p3 = 0;
        dagu_audio_gen_tone_s16le(one, 0u, 48000u, 440u, 440u, 20000, &p0, &p1);
        CHECK(one[0] == 1 && p0 == 0u);
        dagu_audio_gen_tone_s16le(loud, 200u, 48000u, 440u, 440u, 20000, &p0, &p1);
        for (i = 0; i < 200u; ++i) {
            const INT32 v = loud[2u * i];
            const INT32 a = v < 0 ? -v : v;
            if (a > loudPeak) loudPeak = a;
        }
        CHECK(loudPeak <= 16384 && loudPeak >= 12000); /* peak_amp clamped to -6 dBFS */
        dagu_audio_gen_tone_s16le(0, 4u, 48000u, 440u, 440u, 8192, &p2, &p3);
        CHECK(p2 == 0u && p3 == 0u);
    }
}

int main(void)
{
    std::printf("-- dagu audio: GLINK + APR v2 protocol cores\n");
    test_glink_loopback();
    test_apr_parse();
    test_afe_builders();
    test_adm_asm_builders();
    test_dmic_capture_builders();
    test_adm_calibration_builders();
    test_q6core_builders();
    test_tone();
    if (g_failures == 0) {
        std::printf("PASS: %d checks\n", g_checks);
        return 0;
    }
    std::printf("FAILED: %d of %d checks\n", g_failures, g_checks);
    return 1;
}

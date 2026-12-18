/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host test for the S3-0 SLPI/SSC probe's pure surface: QcomQrtr.h (the QRTR v1 codec) and
 * DaguSlpiCore.h (the frozen facts + the six-instrument judgement). No IOKit, no device.
 *
 * What is pinned here, and why each group matters:
 *
 *   1. the frozen S0-D platform facts (PAS 12, 0x88c00000 + 47 MiB, host 3, 424/430/478/479/
 *      480/481, IPCC client 4, "IPCRTR", QRTR service 400) -- a typo in any of them is a wrong
 *      address on device, and the probe would fail in a way that looks like a firmware problem;
 *   2. the 32-byte header and 20-byte control packet, field by field, on the wire: offsets,
 *      little-endian encoding, src/dst port and node, confirm_rx, size;
 *   3. every encoder the probe uses: HELLO, NEW_LOOKUP, NEW_SERVER, DEL_SERVER and the DATA
 *      header, each decoded back with the same codec the device path uses;
 *   4. the defensive paths: a truncated frame, a foreign version, a reserved type, a body
 *      length that runs past the buffer, a control body too short, a too-small output buffer,
 *      null pointers, and DATA handed to a control encoder;
 *   5. the service directory: recording, de-duplication, re-registration on a new port, the
 *      64-entry overflow flag, the service-400 flag, and dagu_slpi_has_service();
 *   6. the type histogram (including a type outside the table, which must count the frame but
 *      never index past the array);
 *   7. the A/B/C verdict: every branch and every combination of instruments that must NOT
 *      reach A -- the whole point of a cease-loss probe is that A is hard to get;
 *   8. S3-1: the dryrun verdict (its own D/E pair, because no PAS step runs and C would be a
 *      lie) and dagu_slpi_vote_level(), the pure TURBO-to-corner mapping the SSC's lcx/lmx
 *      vote uses -- the same corner the ADSP proxy vote asks for.
 *   9. S3-1 Wave 2: the SEE client's pure surface -- dagu_slpi_find_service400() (the endpoint
 *      comes out of the announced service directory, never from a hard-coded 9:11),
 *      dagu_slpi_see_kind_name()/_of_name() (the six frozen data types and their reverse map)
 *      and dagu_slpi_see_wire_len() (the 4-byte QRTR padding rule Linux' net/qrtr/qrtr.c
 *      enforces on every DATA frame).
 *
 * Build (host; the same command the wave's verification uses):
 *   clang++ -std=c++17 -Wall -Wextra -Werror \
 *       -I package/core/Common -I package/soc/Qcom/ipc -I package/drivers/Sensors/qcom/slpi \
 *       package/drivers/Sensors/tests/sensors_slpi_test.cpp -o /tmp/sensors_slpi_test
 */
#include <cstdio>
#include <cstring>
#include <string_view>

#include "QcomQrtr.h"
#include "DaguSlpiCore.h"

static int gFail;
static int gPass;

#define CHECK(x)                                                    \
    do {                                                            \
        if (x) {                                                    \
            ++gPass;                                                \
        } else {                                                    \
            ++gFail;                                                \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); \
        }                                                           \
    } while (0)

namespace {

/* ---------------------------------------------------------------------------------------------
 * 1. The frozen S0-D facts
 * ------------------------------------------------------------------------------------------- */
void test_platformFacts()
{
    /* PAS: id 12, 47 MiB carveout at 0x88c00000, firmware "slpi". */
    CHECK(DAGU_SLPI_PAS_ID == 12u);
    CHECK(DAGU_SLPI_CARVEOUT_PHYS == 0x88C00000ULL);
    CHECK(DAGU_SLPI_CARVEOUT_SIZE == 0x02F00000ULL);
    CHECK(DAGU_SLPI_CARVEOUT_SIZE == 47ULL * 1024ULL * 1024ULL);
    CHECK(std::string_view(DAGU_SLPI_FIRMWARE_NAME) == "slpi");
    CHECK(std::string_view(DAGU_SLPI_MDT_PATH) == "image/slpi.mdt");
    CHECK(std::string_view(DAGU_SLPI_SEGMENT_PATH) == "image/slpi.b00");
    /* The two decimal digits of image/slpi.bNN sit at 12 and 13, and the literal is 14 + NUL. */
    CHECK(std::strlen(DAGU_SLPI_SEGMENT_PATH) == 14u);
    CHECK(DAGU_SLPI_SEGMENT_PATH[12] == '0');
    CHECK(DAGU_SLPI_SEGMENT_PATH[13] == '0');
    CHECK(DAGU_SLPI_SEGMENT_PATH_BYTES >= 16u);

    /* SMEM: host 3 is the SLPI/SSC, the crash item is 424, the GLINK trio is 478/479/480 and
     * SMP2P is 430/481 -- the ADSP's numbers, in the *host-3* partition. */
    CHECK(DAGU_SLPI_SMEM_HOST_APPS == 0u);
    CHECK(DAGU_SLPI_SMEM_HOST_REMOTE == 3u);
    CHECK(DAGU_SLPI_ITEM_CRASH == 424u);
    CHECK(DAGU_SLPI_GLINK_ITEM_DESC == 478u);
    CHECK(DAGU_SLPI_GLINK_ITEM_TX == 479u);
    CHECK(DAGU_SLPI_GLINK_ITEM_RX == 480u);
    CHECK(DAGU_SLPI_SMP2P_ITEM_OUT == 430u);
    CHECK(DAGU_SLPI_SMP2P_ITEM_IN == 481u);
    CHECK(DAGU_SLPI_SMP2P_ITEM_IN == 0x1E1u);
    CHECK(DAGU_SLPI_SMP2P_ITEM_OUT == 0x1AEu);

    /* The slave-kernel bit order from the DT: fatal, ready, proxy-unvote, stop-ack. */
    CHECK(DAGU_SLPI_SMP2P_BIT_FATAL == 0x1u);
    CHECK(DAGU_SLPI_SMP2P_BIT_READY == 0x2u);
    CHECK(DAGU_SLPI_SMP2P_BIT_UNVOTE == 0x4u);
    CHECK(DAGU_SLPI_SMP2P_BIT_STOP_ACK == 0x8u);
    CHECK(std::string_view(DAGU_SLPI_SMP2P_ENTRY_IN) == "slave-kernel");
    CHECK(std::string_view(DAGU_SLPI_SMP2P_ENTRY_OUT) == "master-kernel");

    /* IPCC: block, client 4, GLINK on signal 0, SMP2P on signal 2. */
    CHECK(DAGU_SLPI_IPCC_PHYS == 0x00408000ULL);
    CHECK(DAGU_SLPI_IPCC_SIZE == 0x1000u);
    CHECK(DAGU_SLPI_IPCC_CLIENT_SSC == 4u);
    CHECK(DAGU_SLPI_IPCC_SIGNAL_GLINK == 0u);
    CHECK(DAGU_SLPI_IPCC_SIGNAL_SMP2P == 2u);
    CHECK(kDaguSlpiIpccClientSsc == DAGU_SLPI_IPCC_CLIENT_SSC);

    /* GLINK channel + the intent tier the engine binds out of the DT triplet. The pool is the
     * 0x2000 tier of fdt.dts:7144 (qcom,intents = <0x800 5 0x2000 3 0x4400 2>), not the 0x800
     * one: a SEE jumbo report does not fit in 2 KiB and the remote's RX_INTENT_REQ above the
     * pool size is refused, which is the "iref" the status line now reports. */
    CHECK(std::string_view(DAGU_SLPI_GLINK_CHANNEL) == "IPCRTR");
    CHECK(DAGU_SLPI_GLINK_DT_INTENTS == 3u);
    CHECK(DAGU_SLPI_GLINK_INTENT_BYTES == 0x2000u);
    CHECK(DAGU_SLPI_GLINK_INTENT_COUNT == 4u);
    CHECK(DAGU_SLPI_GLINK_INTENT_TOTAL == 0x8000u);
    CHECK(DAGU_SLPI_GLINK_INTENT_TOTAL == 32u * 1024u);
    CHECK(DAGU_SLPI_GLINK_FIFO_BYTES >= DAGU_SLPI_GLINK_RX_MIN);

    /* QRTR: local node 1, control port, service 400, the slot table size and the histogram. */
    CHECK(DAGU_SLPI_QRTR_LOCAL_NODE == 1u);
    CHECK(DAGU_SLPI_QRTR_SERVICE_REG == 400u);
    CHECK(DAGU_SLPI_QRTR_SERVICE_REG == 0x190u);
    CHECK(DAGU_SLPI_QRTR_SERVICES == 64u);
    CHECK(DAGU_SLPI_QRTR_TYPES == QCOM_QRTR_TYPE_COUNT);

    /* Bounded waits: the report's ~12 s worst case is the sum, so the constants are the budget. */
    CHECK(DAGU_SLPI_BOOT_TIMEOUT_MS == 5000u);
    CHECK(DAGU_SLPI_POLL_MS == 50u);
    CHECK(DAGU_SLPI_QRTR_REPLY_MS == 2000u);

    /* S3-1: the corner the SSC asks lcx.lvl/lmx.lvl for is the ADSP proxy vote's TURBO (384),
     * and a dryrun has its own stage + verdict codes so it can never be mistaken for a round. */
    CHECK(DAGU_SLPI_RPMH_TURBO_LEVEL == 384u);
    CHECK(DAGU_SLPI_RPMH_TURBO_LEVEL == 0x180u);
    CHECK(DaguSlpiStageDryRun == 12);
    CHECK(DaguSlpiVerdictDryRunPass == 4);
    CHECK(DaguSlpiVerdictDryRunFail == 5);
    CHECK(DaguSlpiNoSegment == -10);
}

/* ---------------------------------------------------------------------------------------------
 * S3-1: the dryrun verdict and the pure TURBO->corner mapping
 * ------------------------------------------------------------------------------------------- */
void test_dryRunVerdict()
{
    DaguSlpiProbeState state;

    dagu_slpi_state_init(&state);
    /* Fresh record: nothing of the S3-1 group is set. */
    CHECK(state.dryRun == 0);
    CHECK(state.segmentsPresent == 0u);
    CHECK(state.segmentsMissing == 0u);
    CHECK(state.qmpShared == 0);
    CHECK(state.rpmhVoted == 0);
    CHECK(state.rpmhReleased == 0);

    /* A dryrun with every precondition met is its own verdict, not A and not C. */
    state.dryRun = 1;
    state.stage = DaguSlpiStageDryRun;
    state.segmentsPresent = 3u;
    state.smemPartitionOk = 1;
    state.rpmhCmdDbReady = 1;
    state.rpmhVoted = 1;
    state.rpmhReleased = 1;
    state.rc = 0;
    CHECK(dagu_slpi_verdict(&state) == DaguSlpiVerdictDryRunPass);
    CHECK(std::string_view(dagu_slpi_verdict_name(dagu_slpi_verdict(&state))) ==
          "D (dryrun preconditions met)");

    /* One missing piece (or any other failed precondition) flips it, and the rc is the reason. */
    state.rc = DaguSlpiNoSegment;
    CHECK(dagu_slpi_verdict(&state) == DaguSlpiVerdictDryRunFail);
    CHECK(std::string_view(dagu_slpi_verdict_name(dagu_slpi_verdict(&state))) ==
          "E (dryrun preconditions missing)");
    /* The verdict reads rc only: the probe derives rc from the stage that failed (a missing
     * piece sets DaguSlpiNoSegment), so the two can never disagree once a round has run. */
    state.rc = 0;
    CHECK(dagu_slpi_verdict(&state) == DaguSlpiVerdictDryRunPass);

    /* The same zero PAS instruments on a *real* round still read C: the dryrun exception is
     * scoped to the flag, never to the fields. */
    dagu_slpi_state_init(&state);
    state.stage = DaguSlpiStageFirmware;
    CHECK(dagu_slpi_verdict(&state) == DaguSlpiVerdictC);
}

void test_voteLevel()
{
    /* This board's proxy-voter tables (rpmh-regulator.c corners, as DaguRpmh's host test uses). */
    static const UINT16 lmx[] = {0u, 128u, 192u, 256u, 384u};
    static const UINT16 low[] = {0u, 128u, 192u, 256u}; /* tops out under TURBO */
    static const UINT16 above[] = {0u, 400u, 512u};     /* first corner above TURBO */
    static const UINT16 off[] = {0u};

    CHECK(dagu_slpi_vote_level(lmx, 5u) == 384u);   /* exact TURBO */
    CHECK(dagu_slpi_vote_level(low, 4u) == 256u);   /* never a level outside the table */
    CHECK(dagu_slpi_vote_level(above, 3u) == 400u); /* the first corner at/above TURBO */
    CHECK(dagu_slpi_vote_level(off, 1u) == 0u);     /* a table with only the off corner */
    CHECK(dagu_slpi_vote_level(nullptr, 5u) == 0u);
    CHECK(dagu_slpi_vote_level(lmx, 0u) == 0u);
    /* The chosen level must be votable: the module maps it back to an index, and a level the
     * table does not contain would be refused there. */
    CHECK(dagu_slpi_vote_level(lmx, 5u) == lmx[4]);
    CHECK(dagu_slpi_vote_level(low, 4u) == low[3]);
}

/* ---------------------------------------------------------------------------------------------
 * 2. QRTR wire format: the constants and the exact byte layout
 * ------------------------------------------------------------------------------------------- */
void test_qrtrLayout()
{
    UINT8 frame[64];
    QcomQrtrHeader hdr = {};
    INT32 bytes;

    CHECK(QCOM_QRTR_VERSION == 1u);
    CHECK(QCOM_QRTR_HDR_BYTES == 32u);
    CHECK(QCOM_QRTR_CTRL_BYTES == 20u);
    CHECK(sizeof(QcomQrtrHeader) == QCOM_QRTR_HDR_BYTES);
    CHECK(sizeof(QcomQrtrControl) == QCOM_QRTR_CTRL_BYTES);
    CHECK(QCOM_QRTR_NODE_BCAST == 0xFFFFFFFFu);
    CHECK(QCOM_QRTR_PORT_CTRL == 0xFFFFFFFEu);
    CHECK(QCOM_QRTR_TYPE_DATA == 1u);
    CHECK(QCOM_QRTR_TYPE_HELLO == 2u);
    CHECK(QCOM_QRTR_TYPE_BYE == 3u);
    CHECK(QCOM_QRTR_TYPE_NEW_SERVER == 4u);
    CHECK(QCOM_QRTR_TYPE_DEL_SERVER == 5u);
    CHECK(QCOM_QRTR_TYPE_DEL_CLIENT == 6u);
    CHECK(QCOM_QRTR_TYPE_RESUME_TX == 7u);
    CHECK(QCOM_QRTR_TYPE_EXIT == 8u);
    CHECK(QCOM_QRTR_TYPE_PING == 9u);
    CHECK(QCOM_QRTR_TYPE_NEW_LOOKUP == 10u);
    CHECK(QCOM_QRTR_TYPE_DEL_LOOKUP == 11u);
    CHECK(QCOM_QRTR_TYPE_DEL_PROC == 13u);

    /* Little-endian, byte by byte, in `struct qrtr_hdr_v1` order
     * (refs/dagu/Xiaomi_Kernel_OpenSource/net/qrtr/qrtr.c:59-69):
     * version 0, type 4, src_node 8, src_port 12, confirm_rx 16, size 20, dst_node 24,
     * dst_port 28. The middle two are the ones a "group node/port together" decoder gets
     * wrong, so they are asserted byte for byte. */
    std::memset(frame, 0xAA, sizeof(frame));
    bytes = qcom_qrtr_encode_hdr(frame, sizeof(frame), QCOM_QRTR_TYPE_DATA, 0x11223344u,
                                 0x55667788u, 0x99AABBCCu, 0xDDEEFF00u, 0u, 1u);
    CHECK(bytes == (INT32)QCOM_QRTR_HDR_BYTES);
    CHECK(frame[0] == 1u && frame[1] == 0u && frame[2] == 0u && frame[3] == 0u);
    CHECK(frame[4] == QCOM_QRTR_TYPE_DATA && frame[5] == 0u);
    CHECK(qcom_qrtr_le32(frame + 8u) == 0x11223344u);
    CHECK(frame[8] == 0x44u && frame[9] == 0x33u && frame[10] == 0x22u && frame[11] == 0x11u);
    CHECK(qcom_qrtr_le32(frame + 12u) == 0x55667788u);
    CHECK(qcom_qrtr_le32(frame + 16u) == 1u);           /* confirm_rx */
    CHECK(qcom_qrtr_le32(frame + 20u) == 0u);           /* size */
    CHECK(qcom_qrtr_le32(frame + 24u) == 0x99AABBCCu);  /* dst_node_id */
    CHECK(frame[24] == 0xCCu && frame[25] == 0xBBu && frame[26] == 0xAAu && frame[27] == 0x99u);
    CHECK(qcom_qrtr_le32(frame + 28u) == 0xDDEEFF00u);  /* dst_port_id */
    /* Nothing past the header was touched. */
    CHECK(frame[32] == 0xAAu);

    CHECK(qcom_qrtr_decode_hdr(frame, QCOM_QRTR_HDR_BYTES, &hdr) == QcomQrtrOk);
    CHECK(hdr.version == 1u);
    CHECK(hdr.type == QCOM_QRTR_TYPE_DATA);
    CHECK(hdr.srcNode == 0x11223344u);
    CHECK(hdr.srcPort == 0x55667788u);
    CHECK(hdr.dstNode == 0x99AABBCCu);
    CHECK(hdr.dstPort == 0xDDEEFF00u);
    CHECK(hdr.confirmRx == 1u);
    CHECK(hdr.size == 0u);
}

/* ---------------------------------------------------------------------------------------------
 * 2b. A golden frame written by hand in the kernel's field order.
 *
 * A round trip through one encoder and one decoder agrees with itself even when both use the
 * wrong offsets, which is exactly how the dst_node/dst_port-vs-confirm_rx/size transposition
 * survived the first cut of this file. This frame is assembled the way
 * refs/dagu/Xiaomi_Kernel_OpenSource/net/qrtr/qrtr.c builds it -- pointer arithmetic over
 * struct qrtr_hdr_v1 -- and the decoder must read it back field for field.
 * ------------------------------------------------------------------------------------------- */
void test_qrtrGoldenFrame()
{
    UINT8 frame[64];
    QcomQrtrHeader hdr = {};

    std::memset(frame, 0, sizeof(frame));
    qcom_qrtr_put_le32(frame + 0u, 1u);            /* version */
    qcom_qrtr_put_le32(frame + 4u, 2u);            /* type = HELLO */
    qcom_qrtr_put_le32(frame + 8u, 3u);            /* src_node_id: the SSC */
    qcom_qrtr_put_le32(frame + 12u, 0xFFFFFFFEu);  /* src_port_id: QRTR_PORT_CTRL */
    qcom_qrtr_put_le32(frame + 16u, 0u);           /* confirm_rx */
    qcom_qrtr_put_le32(frame + 20u, 20u);          /* size: one control packet */
    qcom_qrtr_put_le32(frame + 24u, 1u);           /* dst_node_id: us */
    qcom_qrtr_put_le32(frame + 28u, 0xFFFFFFFEu);  /* dst_port_id: QRTR_PORT_CTRL */
    qcom_qrtr_put_le32(frame + 32u, 2u);           /* cmd = HELLO */
    qcom_qrtr_put_le32(frame + 36u, 0u);
    qcom_qrtr_put_le32(frame + 40u, 0u);
    qcom_qrtr_put_le32(frame + 44u, 0u);
    qcom_qrtr_put_le32(frame + 48u, 0u);

    CHECK(qcom_qrtr_decode_hdr(frame, 52u, &hdr) == QcomQrtrOk);
    CHECK(hdr.version == 1u);
    CHECK(hdr.type == QCOM_QRTR_TYPE_HELLO);
    CHECK(hdr.srcNode == 3u);
    CHECK(hdr.srcPort == QCOM_QRTR_PORT_CTRL);
    CHECK(hdr.confirmRx == 0u);
    CHECK(hdr.size == 20u);
    CHECK(hdr.dstNode == 1u);
    CHECK(hdr.dstPort == QCOM_QRTR_PORT_CTRL);

    /* The transposition this pins: had dst_port sat at +20, the decoder would have read
     * `size` as 0xFFFFFFFE and QcomQrtrLength would reject the frame. It does not. */
    qcom_qrtr_put_le32(frame + 20u, QCOM_QRTR_PORT_CTRL);
    CHECK(qcom_qrtr_decode_hdr(frame, 52u, &hdr) == QcomQrtrLength);
}

/* ---------------------------------------------------------------------------------------------
 * 3. Every encoder the probe uses, decoded back
 * ------------------------------------------------------------------------------------------- */
void test_qrtrEncodeDecode()
{
    UINT8 frame[64];
    QcomQrtrHeader hdr = {};
    QcomQrtrControl ctrl = {};
    INT32 bytes;

    /* HELLO: from our node to the remote node, both ports the control port, empty body. */
    bytes = qcom_qrtr_encode_hello(frame, sizeof(frame), DAGU_SLPI_QRTR_LOCAL_NODE,
                                   DAGU_SLPI_SMEM_HOST_REMOTE);
    CHECK(bytes == (INT32)(QCOM_QRTR_HDR_BYTES + QCOM_QRTR_CTRL_BYTES));
    CHECK(qcom_qrtr_decode_packet(frame, (UINTN)bytes, &hdr, &ctrl) == QcomQrtrOk);
    CHECK(hdr.type == QCOM_QRTR_TYPE_HELLO);
    CHECK(hdr.srcNode == 1u);
    CHECK(hdr.srcPort == QCOM_QRTR_PORT_CTRL);
    CHECK(hdr.dstNode == 3u);
    CHECK(hdr.dstPort == QCOM_QRTR_PORT_CTRL);
    CHECK(hdr.confirmRx == 0u);
    CHECK(hdr.size == QCOM_QRTR_CTRL_BYTES);
    CHECK(ctrl.cmd == QCOM_QRTR_TYPE_HELLO);
    CHECK(ctrl.service == 0u && ctrl.instance == 0u && ctrl.node == 0u && ctrl.port == 0u);

    /* NEW_LOOKUP(service 400, instance 0) -- the one question S3-0 asks. */
    bytes = qcom_qrtr_encode_new_lookup(frame, sizeof(frame), 1u, 5u, DAGU_SLPI_QRTR_SERVICE_REG,
                                        0u);
    CHECK(bytes == (INT32)(QCOM_QRTR_HDR_BYTES + QCOM_QRTR_CTRL_BYTES));
    CHECK(qcom_qrtr_decode_packet(frame, (UINTN)bytes, &hdr, &ctrl) == QcomQrtrOk);
    CHECK(hdr.type == QCOM_QRTR_TYPE_NEW_LOOKUP);
    CHECK(hdr.dstNode == 5u);
    CHECK(ctrl.cmd == QCOM_QRTR_TYPE_NEW_LOOKUP);
    CHECK(ctrl.service == 400u);
    CHECK(ctrl.instance == 0u);

    /* NEW_SERVER as the remote sends it: the service endpoint in node/port. */
    bytes = qcom_qrtr_encode_ctrl(frame, sizeof(frame), QCOM_QRTR_TYPE_NEW_SERVER, 3u,
                                  QCOM_QRTR_PORT_CTRL, QCOM_QRTR_NODE_BCAST,
                                  QCOM_QRTR_PORT_CTRL, 400u, 2u, 3u, 0x1234u);
    CHECK(bytes == 52);
    CHECK(qcom_qrtr_decode_packet(frame, (UINTN)bytes, &hdr, &ctrl) == QcomQrtrOk);
    CHECK(hdr.type == QCOM_QRTR_TYPE_NEW_SERVER);
    CHECK(hdr.srcNode == 3u);
    CHECK(hdr.dstNode == QCOM_QRTR_NODE_BCAST);
    CHECK(ctrl.service == 400u);
    CHECK(ctrl.instance == 2u);
    CHECK(ctrl.node == 3u);
    CHECK(ctrl.port == 0x1234u);

    /* DEL_SERVER shares the shape. */
    bytes = qcom_qrtr_encode_ctrl(frame, sizeof(frame), QCOM_QRTR_TYPE_DEL_SERVER, 3u,
                                  QCOM_QRTR_PORT_CTRL, 1u, QCOM_QRTR_PORT_CTRL, 400u, 2u, 3u,
                                  0x1234u);
    CHECK(bytes == 52);
    CHECK(qcom_qrtr_decode_packet(frame, (UINTN)bytes, &hdr, &ctrl) == QcomQrtrOk);
    CHECK(hdr.type == QCOM_QRTR_TYPE_DEL_SERVER);
    CHECK(ctrl.cmd == QCOM_QRTR_TYPE_DEL_SERVER);
    CHECK(ctrl.port == 0x1234u);

    /* RESUME_TX and DEL_LOOKUP are control types too (they appear in a live histogram). */
    CHECK(qcom_qrtr_encode_ctrl(frame, sizeof(frame), QCOM_QRTR_TYPE_RESUME_TX, 1u,
                                QCOM_QRTR_PORT_CTRL, 3u, QCOM_QRTR_PORT_CTRL, 0u, 0u, 0u, 0u) == 52);
    CHECK(qcom_qrtr_encode_ctrl(frame, sizeof(frame), QCOM_QRTR_TYPE_DEL_LOOKUP, 1u,
                                QCOM_QRTR_PORT_CTRL, 3u, QCOM_QRTR_PORT_CTRL, 400u, 0u, 0u,
                                0u) == 52);

    /* DATA: a header with a payload length, ports from the caller. The payload really is
     * there, because the header's size field is checked against the bytes supplied. */
    UINT8 dataFrame[QCOM_QRTR_HDR_BYTES + 64u];
    std::memset(dataFrame, 0x5A, sizeof(dataFrame));
    bytes = qcom_qrtr_encode_data_hdr(dataFrame, sizeof(dataFrame), 3u, 0x2000u, 1u, 0x0007u,
                                      64u, 1u);
    CHECK(bytes == (INT32)QCOM_QRTR_HDR_BYTES);
    CHECK(qcom_qrtr_decode_hdr(dataFrame, sizeof(dataFrame), &hdr) == QcomQrtrOk);
    CHECK(hdr.type == QCOM_QRTR_TYPE_DATA);
    CHECK(hdr.srcNode == 3u);
    CHECK(hdr.srcPort == 0x2000u);
    CHECK(hdr.dstNode == 1u);
    CHECK(hdr.dstPort == 0x0007u);
    CHECK(hdr.size == 64u);
    CHECK(hdr.confirmRx == 1u);
    /* A DATA frame has no control body: decode_packet must not invent one. */
    ctrl.cmd = 0xDEADBEEFu;
    CHECK(qcom_qrtr_decode_packet(dataFrame, sizeof(dataFrame), &hdr, &ctrl) == QcomQrtrOk);
    CHECK(ctrl.cmd == 0xDEADBEEFu);
    /* One byte short of the declared payload is a length error, not a truncation. */
    CHECK(qcom_qrtr_decode_hdr(dataFrame, sizeof(dataFrame) - 1u, &hdr) == QcomQrtrLength);
}

/* ---------------------------------------------------------------------------------------------
 * 4. The defensive paths
 * ------------------------------------------------------------------------------------------- */
void test_qrtrDefence()
{
    UINT8 frame[64];
    QcomQrtrHeader hdr = {};
    QcomQrtrControl ctrl = {};
    INT32 bytes = qcom_qrtr_encode_hello(frame, sizeof(frame), 1u, 3u);

    CHECK(bytes == 52);
    /* Nulls. */
    CHECK(qcom_qrtr_decode_hdr(nullptr, 32u, &hdr) == QcomQrtrArgument);
    CHECK(qcom_qrtr_decode_hdr(frame, 32u, nullptr) == QcomQrtrArgument);
    CHECK(qcom_qrtr_decode_ctrl(nullptr, 20u, &ctrl) == QcomQrtrArgument);
    CHECK(qcom_qrtr_decode_ctrl(frame + 32u, 20u, nullptr) == QcomQrtrArgument);
    CHECK(qcom_qrtr_encode_hdr(nullptr, 32u, QCOM_QRTR_TYPE_DATA, 0u, 0u, 0u, 0u, 0u, 0u) ==
          QcomQrtrArgument);
    CHECK(qcom_qrtr_encode_ctrl(nullptr, 64u, QCOM_QRTR_TYPE_HELLO, 1u, 0u, 3u, 0u, 0u, 0u, 0u,
                                0u) == QcomQrtrArgument);

    /* Truncation: 31 bytes is not a header, 51 is not a control frame. */
    CHECK(qcom_qrtr_decode_hdr(frame, 31u, &hdr) == QcomQrtrShort);
    CHECK(qcom_qrtr_decode_hdr(frame, 0u, &hdr) == QcomQrtrShort);
    CHECK(qcom_qrtr_decode_ctrl(frame + 32u, 19u, &ctrl) == QcomQrtrShort);
    /* 51 bytes leaves 19 for a body that claims 20: a length error, not a short header. */
    CHECK(qcom_qrtr_decode_packet(frame, 51u, &hdr, &ctrl) == QcomQrtrLength);
    CHECK(qcom_qrtr_decode_packet(frame, 40u, &hdr, &ctrl) == QcomQrtrLength);

    /* A foreign version. */
    frame[0] = 2u;
    CHECK(qcom_qrtr_decode_hdr(frame, 52u, &hdr) == QcomQrtrVersion);
    frame[0] = 0u;
    CHECK(qcom_qrtr_decode_hdr(frame, 52u, &hdr) == QcomQrtrVersion);
    frame[0] = 1u;
    CHECK(qcom_qrtr_decode_hdr(frame, 52u, &hdr) == QcomQrtrOk);

    /* A reserved type. */
    qcom_qrtr_put_le32(frame + 4u, 0u);
    CHECK(qcom_qrtr_decode_hdr(frame, 52u, &hdr) == QcomQrtrType);
    qcom_qrtr_put_le32(frame + 4u, QCOM_QRTR_TYPE_HELLO);

    /* A body length that runs past the caller's buffer: size 21 in a 52-byte frame. `size`
     * is the word at +20 in struct qrtr_hdr_v1 (+28 is dst_port_id). */
    qcom_qrtr_put_le32(frame + 20u, 21u);
    CHECK(qcom_qrtr_decode_hdr(frame, 52u, &hdr) == QcomQrtrLength);
    /* ... but 20 fits exactly. */
    qcom_qrtr_put_le32(frame + 20u, 20u);
    CHECK(qcom_qrtr_decode_hdr(frame, 52u, &hdr) == QcomQrtrOk);

    /* An output buffer one byte short of the header, and of a control frame. */
    CHECK(qcom_qrtr_encode_hdr(frame, 31u, QCOM_QRTR_TYPE_DATA, 0u, 0u, 0u, 0u, 0u, 0u) ==
          QcomQrtrSpace);
    CHECK(qcom_qrtr_encode_ctrl(frame, 51u, QCOM_QRTR_TYPE_HELLO, 1u, 0u, 3u, 0u, 0u, 0u, 0u,
                                0u) == QcomQrtrSpace);
    CHECK(qcom_qrtr_encode_hello(frame, 51u, 1u, 3u) == QcomQrtrSpace);
    CHECK(qcom_qrtr_encode_new_lookup(frame, 51u, 1u, 3u, 400u, 0u) == QcomQrtrSpace);

    /* DATA is not a control type: the control encoder and the type predicate both refuse it. */
    CHECK(qcom_qrtr_encode_ctrl(frame, sizeof(frame), QCOM_QRTR_TYPE_DATA, 1u, 0u, 3u, 0u, 0u, 0u,
                                0u, 0u) == QcomQrtrType);
    CHECK(qcom_qrtr_encode_hdr(frame, sizeof(frame), 0u, 1u, 0u, 3u, 0u, 0u, 0u) == QcomQrtrType);
    CHECK(!qcom_qrtr_type_is_ctrl(QCOM_QRTR_TYPE_DATA));
    CHECK(!qcom_qrtr_type_is_ctrl(0u));
    CHECK(!qcom_qrtr_type_is_ctrl(12u));
    CHECK(!qcom_qrtr_type_is_ctrl(0xFFFFFFFFu));
    CHECK(qcom_qrtr_type_is_ctrl(QCOM_QRTR_TYPE_HELLO));
    CHECK(qcom_qrtr_type_is_ctrl(QCOM_QRTR_TYPE_NEW_SERVER));
    CHECK(qcom_qrtr_type_is_ctrl(QCOM_QRTR_TYPE_DEL_LOOKUP));
    CHECK(qcom_qrtr_type_is_ctrl(QCOM_QRTR_TYPE_EXIT));
    CHECK(qcom_qrtr_type_is_ctrl(QCOM_QRTR_TYPE_PING));
    CHECK(qcom_qrtr_type_is_ctrl(QCOM_QRTR_TYPE_DEL_PROC));
    CHECK(!qcom_qrtr_type_is_ctrl(12u)); /* 12 is unassigned in this kernel's qrtr.h */

    /* The type-name table, including the types this probe never sends. */
    CHECK(std::string_view(qcom_qrtr_type_name(QCOM_QRTR_TYPE_DATA)) == "DATA");
    CHECK(std::string_view(qcom_qrtr_type_name(QCOM_QRTR_TYPE_HELLO)) == "HELLO");
    CHECK(std::string_view(qcom_qrtr_type_name(QCOM_QRTR_TYPE_BYE)) == "BYE");
    CHECK(std::string_view(qcom_qrtr_type_name(QCOM_QRTR_TYPE_NEW_SERVER)) == "NEW_SERVER");
    CHECK(std::string_view(qcom_qrtr_type_name(QCOM_QRTR_TYPE_DEL_SERVER)) == "DEL_SERVER");
    CHECK(std::string_view(qcom_qrtr_type_name(QCOM_QRTR_TYPE_DEL_CLIENT)) == "DEL_CLIENT");
    CHECK(std::string_view(qcom_qrtr_type_name(QCOM_QRTR_TYPE_RESUME_TX)) == "RESUME_TX");
    CHECK(std::string_view(qcom_qrtr_type_name(QCOM_QRTR_TYPE_EXIT)) == "EXIT");
    CHECK(std::string_view(qcom_qrtr_type_name(QCOM_QRTR_TYPE_PING)) == "PING");
    CHECK(std::string_view(qcom_qrtr_type_name(QCOM_QRTR_TYPE_NEW_LOOKUP)) == "NEW_LOOKUP");
    CHECK(std::string_view(qcom_qrtr_type_name(QCOM_QRTR_TYPE_DEL_LOOKUP)) == "DEL_LOOKUP");
    CHECK(std::string_view(qcom_qrtr_type_name(QCOM_QRTR_TYPE_DEL_PROC)) == "DEL_PROC");
    CHECK(std::string_view(qcom_qrtr_type_name(0u)) == "UNKNOWN");
    CHECK(std::string_view(qcom_qrtr_type_name(99u)) == "UNKNOWN");

    /* A control frame whose declared body is 19 bytes decodes as short even inside a big buffer. */
    qcom_qrtr_put_le32(frame + 20u, 19u);
    CHECK(qcom_qrtr_decode_packet(frame, 52u, &hdr, &ctrl) == QcomQrtrShort);
    CHECK(qcom_qrtr_decode_ctrl(frame + 32u, 19u, &ctrl) == QcomQrtrShort);
}

/* ---------------------------------------------------------------------------------------------
 * 5./6. The state record: service directory and type histogram
 * ------------------------------------------------------------------------------------------- */
void test_stateRecord()
{
    DaguSlpiProbeState state;

    dagu_slpi_state_init(nullptr); /* must be a no-op, not a crash */
    CHECK(true);
    dagu_slpi_state_init(&state);
    CHECK(state.stage == DaguSlpiStageIdle);
    CHECK(state.verdict == DaguSlpiVerdictNone);
    CHECK(state.rc == 0);
    CHECK(state.qrtrFrames == 0u);
    CHECK(state.serviceCount == 0u);
    CHECK(state.sawService400 == false);
    CHECK(!state.glinkOpened);
    /* The two S3-1 observability counters and the 769 marker start at zero, so a status line
     * that prints them is either this round's truth or "never happened". */
    CHECK(state.glinkIntentRefused == 0u);
    CHECK(state.glinkLastIntentReqSize == 0u);
    CHECK(state.seeDiscoveryDone == 0u);
    CHECK(state.verdict == DaguSlpiVerdictNone);

    /* Recording and de-duplication. */
    CHECK(dagu_slpi_note_service(&state, 16u, 0u, 3u, 0x10u) == 0);
    CHECK(state.serviceCount == 1u);
    CHECK(dagu_slpi_note_service(&state, 16u, 0u, 3u, 0x10u) == 1); /* re-announce */
    CHECK(state.serviceCount == 1u);
    CHECK(dagu_slpi_note_service(&state, 16u, 0u, 3u, 0x11u) == 0); /* re-registered */
    CHECK(state.serviceCount == 2u);
    CHECK(dagu_slpi_has_service(&state, 16u));
    CHECK(!dagu_slpi_has_service(&state, 17u));
    CHECK(!dagu_slpi_has_service(nullptr, 16u));
    CHECK(dagu_slpi_note_service(nullptr, 1u, 0u, 0u, 0u) == -2);

    /* Service 400 is the one the probe asks about; it must be flagged by number, not by port. */
    CHECK(!state.sawService400);
    CHECK(dagu_slpi_note_service(&state, DAGU_SLPI_QRTR_SERVICE_REG, 1u, 3u, 0x30u) == 0);
    CHECK(state.sawService400 == true);
    CHECK(dagu_slpi_has_service(&state, 400u));

    /* The table is bounded at 64 entries: the 66th distinct entry is refused and flagged, and
     * the count never leaves the array. */
    dagu_slpi_state_init(&state);
    for (UINT32 i = 0u; i < DAGU_SLPI_QRTR_SERVICES; ++i) {
        CHECK(dagu_slpi_note_service(&state, 1000u + i, 0u, 3u, 0x100u + i) == 0);
    }
    CHECK(state.serviceCount == DAGU_SLPI_QRTR_SERVICES);
    CHECK(dagu_slpi_note_service(&state, 2000u, 0u, 3u, 0x200u) == -1);
    CHECK(state.serviceOverflow == true);
    CHECK(state.serviceCount == DAGU_SLPI_QRTR_SERVICES);

    /* The histogram: per-type tallies plus the total, and a type outside the table counts the
     * frame without indexing past qrtrTypeCount. */
    dagu_slpi_state_init(&state);
    dagu_slpi_note_frame(&state, QCOM_QRTR_TYPE_HELLO);
    dagu_slpi_note_frame(&state, QCOM_QRTR_TYPE_HELLO);
    dagu_slpi_note_frame(&state, QCOM_QRTR_TYPE_NEW_SERVER);
    dagu_slpi_note_frame(&state, QCOM_QRTR_TYPE_DEL_SERVER);
    dagu_slpi_note_frame(&state, QCOM_QRTR_TYPE_DEL_CLIENT);
    dagu_slpi_note_frame(&state, QCOM_QRTR_TYPE_RESUME_TX);
    dagu_slpi_note_frame(&state, QCOM_QRTR_TYPE_NEW_LOOKUP);
    dagu_slpi_note_frame(&state, QCOM_QRTR_TYPE_DEL_LOOKUP);
    dagu_slpi_note_frame(&state, QCOM_QRTR_TYPE_DATA);
    dagu_slpi_note_frame(&state, 99u); /* unknown: counted, not indexed */
    CHECK(state.qrtrFrames == 10u);
    CHECK(state.qrtrHello == 2u);
    CHECK(state.qrtrNewServer == 1u);
    CHECK(state.qrtrDelServer == 1u);
    CHECK(state.qrtrDelClient == 1u);
    CHECK(state.qrtrResumeTx == 1u);
    CHECK(state.qrtrNewLookup == 1u);
    CHECK(state.qrtrDelLookup == 1u);
    CHECK(state.qrtrData == 1u);
    CHECK(state.qrtrTypeCount[QCOM_QRTR_TYPE_HELLO] == 2u);
    CHECK(state.qrtrTypeCount[QCOM_QRTR_TYPE_NEW_SERVER] == 1u);
    CHECK(state.qrtrTypeCount[QCOM_QRTR_TYPE_DATA] == 1u);
    CHECK(state.qrtrTypeCount[QCOM_QRTR_TYPE_BYE] == 0u);
    dagu_slpi_note_frame(nullptr, QCOM_QRTR_TYPE_HELLO); /* must not crash */
}

/* ---------------------------------------------------------------------------------------------
 * 7. The A/B/C verdict, every branch
 * ------------------------------------------------------------------------------------------- */
DaguSlpiProbeState goodBoot()
{
    DaguSlpiProbeState state;
    dagu_slpi_state_init(&state);
    state.pasInitRc = 0;
    state.pasMemRc = 0;
    state.pasAuthRc = 0;
    state.segmentsLoaded = 7u;
    state.smp2pReady = true;
    state.glinkUp = 1u;
    state.glinkOpened = true;
    return state;
}

void test_verdict()
{
    DaguSlpiProbeState state;

    /* Nothing ran: C, not A -- an unprobed board is not a working board. */
    dagu_slpi_state_init(&state);
    CHECK(dagu_slpi_verdict(&state) == DaguSlpiVerdictC);
    CHECK(dagu_slpi_verdict(nullptr) == DaguSlpiVerdictNone);

    /* Each PAS step alone failing is C. */
    for (int which = 0; which < 3; ++which) {
        state = goodBoot();
        if (which == 0) state.pasInitRc = -9;
        if (which == 1) state.pasMemRc = -10;
        if (which == 2) state.pasAuthRc = -11;
        CHECK(dagu_slpi_verdict(&state) == DaguSlpiVerdictC);
    }
    /* An image that parsed but loaded nothing is not a boot either. */
    state = goodBoot();
    state.segmentsLoaded = 0u;
    CHECK(dagu_slpi_verdict(&state) == DaguSlpiVerdictC);

    /* No READY, or FATAL with READY, is C. */
    state = goodBoot();
    state.smp2pReady = false;
    CHECK(dagu_slpi_verdict(&state) == DaguSlpiVerdictC);
    state = goodBoot();
    state.smp2pFatal = true;
    CHECK(dagu_slpi_verdict(&state) == DaguSlpiVerdictC);

    /* Booted but silent: B, in each of the three ways it can be silent. */
    state = goodBoot(); /* no GLINK, no frames */
    CHECK(dagu_slpi_verdict(&state) == DaguSlpiVerdictB);
    state = goodBoot();
    state.qrtrFrames = 4u; /* frames without the channel being up is not A */
    state.glinkUp = 0u;
    CHECK(dagu_slpi_verdict(&state) == DaguSlpiVerdictB);
    state = goodBoot();
    state.glinkUp = 1u;
    state.qrtrFrames = 3u; /* DATA only: a router that never introduces itself */
    state.qrtrData = 3u;
    CHECK(dagu_slpi_verdict(&state) == DaguSlpiVerdictB);

    /* A: the channel is up and the router introduced itself, either by HELLO or NEW_SERVER. */
    state = goodBoot();
    state.qrtrFrames = 3u;
    state.qrtrHello = 1u;
    CHECK(dagu_slpi_verdict(&state) == DaguSlpiVerdictA);
    state = goodBoot();
    state.qrtrFrames = 3u;
    state.qrtrNewServer = 2u;
    CHECK(dagu_slpi_verdict(&state) == DaguSlpiVerdictA);

    /* The names are stable text (the console prints them). */
    CHECK(std::string_view(dagu_slpi_verdict_name(DaguSlpiVerdictA)) ==
          "A (slpi up, ipcrtr alive)");
    CHECK(std::string_view(dagu_slpi_verdict_name(DaguSlpiVerdictB)) ==
          "B (slpi up, no ipcrtr)");
    CHECK(std::string_view(dagu_slpi_verdict_name(DaguSlpiVerdictC)) ==
          "C (slpi did not come up)");
    CHECK(std::string_view(dagu_slpi_verdict_name(DaguSlpiVerdictNone)) == "NONE");
    CHECK(std::string_view(dagu_slpi_verdict_name(42)) == "NONE");
}

/* ---------------------------------------------------------------------------------------------
 * The six instruments folded into one state: a full synthetic A round.
 * ------------------------------------------------------------------------------------------- */
void test_fullRound()
{
    DaguSlpiProbeState state;

    dagu_slpi_state_init(&state);
    /* 1. firmware + PAS */
    state.ufsSymbols = true;
    state.fatMounted = true;
    state.mdtFound = true;
    state.mdtBytes = 0x2000u;
    state.mdtPieces = 9u;
    state.carveoutOk = true;
    state.pasInitRc = 0;
    state.pasMemRc = 0;
    state.pasAuthRc = 0;
    state.pasMemSetupBytes = (UINT32)DAGU_SLPI_CARVEOUT_SIZE;
    state.segmentsLoaded = 7u;
    state.carveoutUnmapped = true;
    /* 2. SMP2P */
    state.smp2pOutReady = true;
    state.smp2pReady = true;
    state.smp2pBits = DAGU_SLPI_SMP2P_BIT_READY | DAGU_SLPI_SMP2P_BIT_UNVOTE;
    state.readyMs = 214u;
    /* 3. SMEM items */
    state.glinkItemsFound = true;
    state.smemGlinkDescOff = 0x1000u;
    state.smemGlinkDescSize = 32u;
    state.smemGlinkTxOff = 0x1040u;
    state.smemGlinkTxSize = DAGU_SLPI_GLINK_FIFO_BYTES;
    state.smemGlinkRxOff = 0x5040u;
    state.smemGlinkRxSize = DAGU_SLPI_GLINK_FIFO_BYTES;
    /* 4. GLINK */
    state.glinkOpened = true;
    state.glinkVersionAcked = 1u;
    state.glinkOpenAcked = 1u;
    state.glinkRemoteOpen = 1u;
    state.glinkUp = 1u;
    state.glinkLcid = 1u;
    state.glinkRcid = 1u;
    /* 5. the frames */
    state.remoteNode = 3u;
    state.remotePort = QCOM_QRTR_PORT_CTRL;
    dagu_slpi_note_frame(&state, QCOM_QRTR_TYPE_HELLO);
    state.qrtrHello = 1u;
    dagu_slpi_note_frame(&state, QCOM_QRTR_TYPE_NEW_SERVER);
    state.qrtrNewServer = 1u;
    CHECK(dagu_slpi_note_service(&state, DAGU_SLPI_QRTR_SERVICE_REG, 0u, 3u, 0x30u) == 0);
    CHECK(dagu_slpi_note_service(&state, 16u, 0u, 3u, 0x10u) == 0);
    /* 6. the answer */
    state.helloReplySent = true;
    state.newLookupSent = true;
    state.newLookupService = DAGU_SLPI_QRTR_SERVICE_REG;
    state.repliesSeen = 2u;
    state.replyWithinWindow = true;
    state.replyWaitMs = DAGU_SLPI_QRTR_REPLY_MS;
    state.stage = DaguSlpiStageAnswered;
    state.verdict = dagu_slpi_verdict(&state);

    CHECK(state.verdict == DaguSlpiVerdictA);
    CHECK(state.qrtrFrames == 2u);
    CHECK(state.serviceCount == 2u);
    CHECK(state.sawService400);
    CHECK(dagu_slpi_has_service(&state, 400u));
    CHECK(state.service[0].service == 400u);
    CHECK(state.service[0].node == 3u);
    CHECK(state.service[0].port == 0x30u);
    CHECK(state.remoteNode == DAGU_SLPI_SMEM_HOST_REMOTE);

    /* The same round without service 400 is still A, but the report says the registry is
     * missing -- that is the S3-1 decision point, not a probe failure. */
    dagu_slpi_state_init(&state);
    state.pasInitRc = 0;
    state.pasMemRc = 0;
    state.pasAuthRc = 0;
    state.segmentsLoaded = 1u;
    state.smp2pReady = true;
    state.glinkUp = 1u;
    state.qrtrFrames = 1u;
    state.qrtrHello = 1u;
    CHECK(dagu_slpi_verdict(&state) == DaguSlpiVerdictA);
    CHECK(!state.sawService400);
    CHECK(!dagu_slpi_has_service(&state, 400u));

    /* The QMP text is the AOP's key/value form, word for word. */
    CHECK(std::string_view(dagu_slpi_qmp_load_state()) ==
          "{class: image, res: load_state, name: slpi, val: on}");
    CHECK(std::string_view(dagu_slpi_qmp_load_state()).find("name: slpi") !=
          std::string_view::npos);
    CHECK(std::string_view(dagu_slpi_qmp_load_state()).find("val: on") !=
          std::string_view::npos);
}

/* ---------------------------------------------------------------------------------------------
 * S3-1 Wave 2: the SEE endpoint, the six kinds and the QRTR alignment rule
 * ------------------------------------------------------------------------------------------- */
void test_seeEndpoint()
{
    DaguSlpiProbeState state;
    UINT32 node = 0u;
    UINT32 port = 0u;

    /* An empty directory has no SEE endpoint, and that answer has its own code (-2), not
     * DaguSlpiBusy's: the router can be perfectly alive with the registry absent. */
    dagu_slpi_state_init(&state);
    CHECK(DAGU_SLPI_SEE_NO_SERVICE == -2);
    /* The two -2s are deliberate and never ambiguous in practice: DaguSlpiBusy comes back from a
     * *starter* (a thread was refused), DAGU_SLPI_SEE_NO_SERVICE from the round itself and is
     * recorded in seeRc -- the console prints the two from different fields. */
    CHECK(DaguSlpiBusy == -2);
    CHECK(dagu_slpi_find_service400(&state, &node, &port) == DAGU_SLPI_SEE_NO_SERVICE);

    /* What the S3-0 round actually recorded on this board: 400:1 @ node 9 port 11. */
    CHECK(dagu_slpi_note_service(&state, 400u, 1u, 9u, 11u) == 0);
    node = 0u;
    port = 0u;
    CHECK(dagu_slpi_find_service400(&state, &node, &port) == 0);
    CHECK(node == 9u);
    CHECK(port == 11u);

    /* The scan skips other services and finds 400 wherever it sits in the table. */
    dagu_slpi_state_init(&state);
    CHECK(dagu_slpi_note_service(&state, 16u, 0u, 3u, 0x10u) == 0);
    CHECK(dagu_slpi_note_service(&state, 69u, 0u, 3u, 0x20u) == 0);
    CHECK(dagu_slpi_find_service400(&state, &node, &port) == DAGU_SLPI_SEE_NO_SERVICE);
    CHECK(dagu_slpi_note_service(&state, 400u, 1u, 9u, 11u) == 0);
    CHECK(dagu_slpi_find_service400(&state, &node, &port) == 0);
    CHECK(node == 9u);
    CHECK(port == 11u);

    /* A node 0 / port 0 entry is a placeholder the router may announce before the service
     * binds: not addressable, so not a hit -- and it must not shadow a real one behind it. */
    dagu_slpi_state_init(&state);
    CHECK(dagu_slpi_note_service(&state, 400u, 0u, 0u, 0u) == 0);
    CHECK(dagu_slpi_find_service400(&state, &node, &port) == DAGU_SLPI_SEE_NO_SERVICE);
    CHECK(dagu_slpi_note_service(&state, 400u, 1u, 9u, 11u) == 0);
    CHECK(dagu_slpi_find_service400(&state, &node, &port) == 0);
    CHECK(node == 9u);
    CHECK(port == 11u);

    /* Outputs are optional and only written on a hit; a null state is an argument error. */
    node = 0xDEADu;
    port = 0xBEADu;
    CHECK(dagu_slpi_find_service400(&state, nullptr, nullptr) == 0);
    CHECK(node == 0xDEADu);
    CHECK(port == 0xBEADu);
    CHECK(dagu_slpi_find_service400(nullptr, &node, &port) == DaguSlpiArgument);
    CHECK(node == 0xDEADu);

    /* The advertised endpoint is turned into the two ports the client uses, and the six client
     * ports never collide with the one SUID session. */
    CHECK(DAGU_SLPI_SEE_PORT_SUID == 0x1001u);
    CHECK(DAGU_SLPI_SEE_PORT_CLIENT_BASE == 0x1010u);
    CHECK((DAGU_SLPI_SEE_PORT_CLIENT_BASE + DAGU_SLPI_SEE_KINDS - 1u) == 0x1016u);
    CHECK(DAGU_SLPI_SEE_COLLECT_MS == 2500u);
    CHECK(DAGU_SLPI_SEE_TX_BYTES == 384u);
    CHECK(DAGU_SLPI_SEE_IND_BYTES == 1200u);
    CHECK(DAGU_SLPI_SEE_EVENTS == 16u);
}

void test_seeKinds()
{
    DaguSlpiProbeState state;

    CHECK(DAGU_SLPI_SEE_KINDS == 7u);
    CHECK((UINT32)DaguSlpiSeeKindCount == DAGU_SLPI_SEE_KINDS);
    /* The order is frozen: it is the SUID lookup's transaction number minus one (txnId 1..6). The
     * S3-3 rear ALS was appended after `pressure`, so 0..5 keep both their numbers and their wire
     * order; it asks through its own txnId band (see DAGU_SLPI_SEE_REAR_ALS_TXN). */
    CHECK(DaguSlpiSeeAccel == 0);
    CHECK(DaguSlpiSeeGyro == 1);
    CHECK(DaguSlpiSeeMag == 2);
    CHECK(DaguSlpiSeeAmbientLight == 3);
    CHECK(DaguSlpiSeeProximity == 4);
    CHECK(DaguSlpiSeePressure == 5);
    CHECK(DaguSlpiSeeRearAls == 6);
    CHECK(std::string_view(dagu_slpi_see_kind_name(DaguSlpiSeeAccel)) == "accel");
    CHECK(std::string_view(dagu_slpi_see_kind_name(DaguSlpiSeeGyro)) == "gyro");
    CHECK(std::string_view(dagu_slpi_see_kind_name(DaguSlpiSeeMag)) == "mag");
    CHECK(std::string_view(dagu_slpi_see_kind_name(DaguSlpiSeeAmbientLight)) == "ambient_light");
    CHECK(std::string_view(dagu_slpi_see_kind_name(DaguSlpiSeeProximity)) == "proximity");
    CHECK(std::string_view(dagu_slpi_see_kind_name(DaguSlpiSeePressure)) == "pressure");
    CHECK(std::string_view(dagu_slpi_see_kind_name(DaguSlpiSeeRearAls)) == "rear_als");
    /* Out of range never indexes anything: it answers "?", which no data type can equal. */
    CHECK(std::string_view(dagu_slpi_see_kind_name(7u)) == "?");
    CHECK(std::string_view(dagu_slpi_see_kind_name(0xFFFFFFFFu)) == "?");

    /* The reverse map: every exact name, in both cases. */
    for (UINT32 kind = 0u; kind < DAGU_SLPI_SEE_KINDS; ++kind) {
        CHECK(dagu_slpi_see_kind_of_name(dagu_slpi_see_kind_name(kind)) == (INT32)kind);
    }
    CHECK(dagu_slpi_see_kind_of_name("Accel") == DaguSlpiSeeAccel);
    CHECK(dagu_slpi_see_kind_of_name("AMBIENT_LIGHT") == DaguSlpiSeeAmbientLight);
    CHECK(dagu_slpi_see_kind_of_name("Rear_ALS") == DaguSlpiSeeRearAls);

    /* Exact, not prefix: S3-3 made the match exact precisely because the rear part's aliases all
     * extend a front-part name. A prefix match would hand `ambient_light_back` to the TCS3701 and
     * the BU27030's stream would be decoded as a duplicate front sample. */
    CHECK(dagu_slpi_see_kind_of_name("accel_0") == -1);
    CHECK(dagu_slpi_see_kind_of_name("pressure1") == -1);
    CHECK(dagu_slpi_see_kind_of_name("ambient_light_back") == DaguSlpiSeeRearAls);
    CHECK(dagu_slpi_see_kind_of_name("ambient_light") == DaguSlpiSeeAmbientLight);
    CHECK(dagu_slpi_see_kind_of_name("AMBIENT_LIGHT_BACK") == DaguSlpiSeeRearAls);
    CHECK(dagu_slpi_see_kind_of_name("light_back") == DaguSlpiSeeRearAls);
    CHECK(dagu_slpi_see_kind_of_name("back_lux") == DaguSlpiSeeRearAls);
    CHECK(dagu_slpi_see_kind_of_name("bu27030_back") == DaguSlpiSeeRearAls);
    CHECK(dagu_slpi_see_kind_of_name("rear_ambient_light") == DaguSlpiSeeRearAls);
    /* Nothing partial matches, and an alias never steals a front name. */
    CHECK(dagu_slpi_see_kind_of_name("back") == -1);
    CHECK(dagu_slpi_see_kind_of_name("back_lux_0") == -1);
    CHECK(dagu_slpi_see_kind_of_name("ambient") == -1);
    CHECK(dagu_slpi_see_kind_of_name("rear") == -1);
    CHECK(dagu_slpi_see_kind_of_name("step_counter") == -1);
    CHECK(dagu_slpi_see_kind_of_name("acc") == -1);
    CHECK(dagu_slpi_see_kind_of_name(nullptr) == -1);

    /* The rear-ALS alias probe: five names, txnId band 20..24, clear of the physical 1..7 band,
     * the self test (100) and the registry (200). */
    CHECK(DAGU_SLPI_SEE_REAR_ALS_ALIASES == 5u);
    CHECK(DAGU_SLPI_SEE_REAR_ALS_TXN == 20u);
    CHECK(DAGU_SLPI_SEE_REAR_ALS_TXN > DAGU_SLPI_SEE_KINDS);
    CHECK((DAGU_SLPI_SEE_REAR_ALS_TXN + DAGU_SLPI_SEE_REAR_ALS_ALIASES) < DAGU_SLPI_SEE_SELFTEST_TXN);

    /* A fresh record's SEE group is all zero, which is what `seeRan == 0` reports to the
     * console: "no SEE round yet", never "a round found nothing". */
    dagu_slpi_state_init(&state);
    CHECK(state.seeRan == 0);
    CHECK(state.seeRc == 0);
    CHECK(state.seeNode == 0u);
    CHECK(state.seePort == 0u);
    CHECK(state.seeReqSent == 0u);
    CHECK(state.seeRespRx == 0u);
    CHECK(state.seeRespErr == 0u);
    CHECK(state.seeIndRx == 0u);
    CHECK(state.seeEventRx == 0u);
    CHECK(state.seeErrorEvents == 0u);
    CHECK(state.seeLastSnsResult == 0u);
    CHECK(state.seeResumeTx == 0u);
    CHECK(state.seeClientId == 0u);
    for (UINT32 kind = 0u; kind < DAGU_SLPI_SEE_KINDS; ++kind) {
        const DaguSlpiSeeChannel *ch = &state.see[kind];
        CHECK(ch->suidCount == 0);
        CHECK(ch->subscribed == 0);
        CHECK(ch->lastStatus == 0);
        CHECK(ch->lastCount == 0);
        CHECK(ch->suidLow == 0u);
        CHECK(ch->suidHigh == 0u);
        CHECK(ch->sampleCount == 0u);
        CHECK(ch->lastMilli[0] == 0);
        CHECK(ch->lastMilli[1] == 0);
        CHECK(ch->lastMilli[2] == 0);
    }
}

void test_seeWireLen()
{
    /* 32-byte header + ALIGN(body, 4), the rule qrtr_endpoint_post() enforces: a frame whose
     * length is not exactly the padded length is dropped by the remote with no error. */
    CHECK(dagu_slpi_see_wire_len(0u) == 32u);
    CHECK(dagu_slpi_see_wire_len(1u) == 36u);
    CHECK(dagu_slpi_see_wire_len(2u) == 36u);
    CHECK(dagu_slpi_see_wire_len(3u) == 36u);
    CHECK(dagu_slpi_see_wire_len(4u) == 36u);
    CHECK(dagu_slpi_see_wire_len(5u) == 40u);
    CHECK(dagu_slpi_see_wire_len(7u) == 40u);  /* a QMI header alone */
    CHECK(dagu_slpi_see_wire_len(8u) == 40u);
    /* The 58-byte golden S3-1 request: 32 + 60. */
    CHECK(dagu_slpi_see_wire_len(58u) == 92u);
    /* A full 384-byte frame is exactly the largest body a 352-byte QMI message pads to. */
    CHECK(dagu_slpi_see_wire_len(DAGU_SLPI_SEE_TX_BYTES - 32u) == DAGU_SLPI_SEE_TX_BYTES);
    CHECK(dagu_slpi_see_wire_len(DAGU_SLPI_SEE_TX_BYTES - 33u) == DAGU_SLPI_SEE_TX_BYTES);
    CHECK(dagu_slpi_see_wire_len(DAGU_SLPI_SEE_TX_BYTES - 36u) == DAGU_SLPI_SEE_TX_BYTES - 4u);
    /* The largest protobuf request the SEE codec allows (128 B) still fits one 0x800-byte GLINK
     * intent with the 32-byte header and the padding. */
    CHECK(dagu_slpi_see_wire_len(128u) == 160u);
    CHECK(dagu_slpi_see_wire_len(128u) < DAGU_SLPI_GLINK_INTENT_BYTES);
}

/* ---------------------------------------------------------------------------------------------
 * S3-1 Wave 2 (device round 1): QRTR flow control and the "suid" self test
 * ------------------------------------------------------------------------------------------- */
void test_seeFlowControl()
{
    UINT8 frame[64] = {};
    QcomQrtrHeader hdr = {};
    QcomQrtrControl ctrl = {};
    /* What the probe emits when a confirmed DATA frame arrives from the SEE endpoint: the
     * credit is addressed to that endpoint's node, and it names *our* (node, port) as the
     * client whose flow is being released. */
    const UINT32 kPeer = 9u;
    const UINT32 kClientNode = DAGU_SLPI_QRTR_LOCAL_NODE;
    const UINT32 kClientPort = DAGU_SLPI_SEE_PORT_CLIENT_BASE;

    /* The number that matters: RESUME_TX is 7. 5 is DEL_SERVER, and a credit sent as 5 would
     * tell the peer to drop a server entry instead of releasing a flow -- the exact mistake
     * the type name protects against (Xiaomi_Kernel_OpenSource/include/uapi/linux/qrtr.h:24
     * numbers it 7, and QcomQrtr.h follows the same file). */
    CHECK(QCOM_QRTR_TYPE_RESUME_TX == 7u);
    CHECK(QCOM_QRTR_TYPE_DEL_SERVER == 5u);
    CHECK(QCOM_QRTR_TYPE_RESUME_TX != QCOM_QRTR_TYPE_DEL_SERVER);

    /* The 52-byte frame, byte for byte as DaguSlpiProbe.cpp builds it: the shared header
     * encoder, then the `client` arm of struct qrtr_ctrl_pkt written by hand. */
    CHECK(qcom_qrtr_encode_hdr(frame, sizeof(frame), QCOM_QRTR_TYPE_RESUME_TX, kClientNode,
                               QCOM_QRTR_PORT_CTRL, kPeer, QCOM_QRTR_PORT_CTRL,
                               QCOM_QRTR_CTRL_BYTES, 0u) == (INT32)QCOM_QRTR_HDR_BYTES);
    qcom_qrtr_put_le32(frame + 32u, QCOM_QRTR_TYPE_RESUME_TX); /* cmd         */
    qcom_qrtr_put_le32(frame + 36u, kClientNode);              /* client.node */
    qcom_qrtr_put_le32(frame + 40u, kClientPort);              /* client.port */
    qcom_qrtr_put_le32(frame + 44u, 0u);
    qcom_qrtr_put_le32(frame + 48u, 0u);

    CHECK(qcom_qrtr_decode_packet(frame, 52u, &hdr, &ctrl) == QcomQrtrOk);
    CHECK(hdr.version == 1u);
    CHECK(hdr.type == QCOM_QRTR_TYPE_RESUME_TX);
    CHECK(hdr.srcNode == DAGU_SLPI_QRTR_LOCAL_NODE);
    CHECK(hdr.srcPort == QCOM_QRTR_PORT_CTRL); /* credits travel on the control port */
    CHECK(hdr.dstNode == kPeer);
    CHECK(hdr.dstPort == QCOM_QRTR_PORT_CTRL);
    CHECK(hdr.size == QCOM_QRTR_CTRL_BYTES);
    CHECK(hdr.confirmRx == 0u); /* a credit never asks to be credited */
    /* The `client` arm, not the `server` arm: +4 is node and +8 is port. The control decoder
     * names those two fields service/instance, which is exactly why this assertion exists. */
    CHECK(ctrl.cmd == QCOM_QRTR_TYPE_RESUME_TX);
    CHECK(ctrl.service == kClientNode);
    CHECK(ctrl.instance == kClientPort);
    CHECK(ctrl.node == 0u);
    CHECK(ctrl.port == 0u);
    /* 52 bytes is already a multiple of four: no padding, unlike a DATA frame. */
    CHECK((QCOM_QRTR_HDR_BYTES + QCOM_QRTR_CTRL_BYTES) % 4u == 0u);

    /* The window that the first device round hit: six frames, then four, then silence. */
    CHECK(DAGU_SLPI_QRTR_FLOW_LIMIT == 10u);
    CHECK(DAGU_SLPI_QRTR_FLOW_LIMIT > 0u);

    /* The "suid" self test rides outside the six physical transaction ids so a log line can
     * never be mistaken for one of them. */
    CHECK(std::string_view(DAGU_SLPI_SEE_SELFTEST_TYPE) == "suid");
    CHECK(DAGU_SLPI_SEE_SELFTEST_TXN == 100u);
    CHECK(DAGU_SLPI_SEE_SELFTEST_TXN > DAGU_SLPI_SEE_KINDS);
    /* ... and it is not one of the six data types the channel array names. */
    CHECK(dagu_slpi_see_kind_of_name(DAGU_SLPI_SEE_SELFTEST_TYPE) == -1);

    /* The registry handshake is libssc's: a "registry" lookup every 500 ms, for at most its
     * 8 s budget, and its own transaction-id band so no log line can be confused with the self
     * test or a physical type. */
    CHECK(std::string_view(DAGU_SLPI_SEE_REG_TYPE) == "registry");
    CHECK(DAGU_SLPI_SEE_REG_POLL_MS == 500u);
    CHECK(DAGU_SLPI_SEE_REG_POLLS == 16u);
    CHECK(DAGU_SLPI_SEE_REG_POLL_MS * DAGU_SLPI_SEE_REG_POLLS == 8000u);
    CHECK(DAGU_SLPI_SEE_REG_TXN > DAGU_SLPI_SEE_SELFTEST_TXN);
    CHECK((DAGU_SLPI_SEE_REG_TXN + DAGU_SLPI_SEE_REG_POLLS) <= 0xFFFFu);
    CHECK(DAGU_SLPI_SEE_QUERY_MS > 0u);
    CHECK(DAGU_SLPI_SEE_IND_WAIT_MS >= DAGU_SLPI_SEE_QUERY_MS);
}

} /* namespace */

int main()
{
    test_platformFacts();
    test_qrtrLayout();
    test_qrtrGoldenFrame();
    test_qrtrEncodeDecode();
    test_qrtrDefence();
    test_stateRecord();
    test_verdict();
    test_fullRound();
    test_dryRunVerdict();
    test_voteLevel();
    test_seeEndpoint();
    test_seeKinds();
    test_seeWireLen();
    test_seeFlowControl();

    std::printf("sensors_slpi_test: %d checks, %d failed\n", gPass, gFail);
    return gFail == 0 ? 0 : 1;
}

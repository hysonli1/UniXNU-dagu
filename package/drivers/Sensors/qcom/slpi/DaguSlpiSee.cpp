/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* dagu (Xiaomi Pad 6, SM8250-AC) S3-1/S3-2: the SEE client -- one-shot round and live stream.
 *
 * S3-0 (DaguSlpiBoot.cpp + DaguSlpiTransport.cpp) proved the transport: PAS 12 brings the SSC
 * up, GLINK "IPCRTR" comes up, and the name service announces service 400 (SNS_REG_SVC) at a
 * (node, port) pair -- 400:1 @ 9:11 on this board. This file uses that transport to ask the
 * sensor framework itself the one question S3 exists to answer: *are the physical chips behind
 * SUIDs, and do they deliver samples?* and then to either report the answer (the one-shot
 * round, `sensor.slpi see`) or keep feeding it into DaguSensorHub (the resident live stream,
 * S3-2).
 *
 *   Step A  one client port (0x1001) for the whole exchange, in libssc's order:
 *           A1 polls the "registry" pseudo-sensor every 500 ms until an indication arrives;
 *           A2 then asks the "suid" self test and the six physical data types on that *same*
 *           still-open port, and waits for the 768/769 indications.
 *   Step B  for every data type that answered, one subscribe request on its own client port
 *           (10 Hz SENSOR_CONFIG for accel/gyro/mag/pressure, ON_CHANGE_CONFIG for
 *           ambient_light/proximity), a 2.5 s capture, then one DEL_CLIENT per port.
 *
 * Four details are load-bearing and are the reasons this file looks the way it does:
 *
 *   1. The client port is NEVER deleted until the round is over. qcsi purges its TX queue and
 *      tears the session down the moment a DEL_CLIENT lands, so the old "wait 1.2 s, then
 *      DEL_CLIENT 0x1001" step turned every later lookup into a write into a dead session --
 *      the transport looked up, the framework simply had nobody to answer.
 *   2. useJumbo = TRUE everywhere, like libssc: a SEE report may legitimately exceed the
 *      0x800-byte tier, and the channel binds the 0x2000 tier of the DT's intent list
 *      (DaguSlpiCore.h, 4 x 8 KiB), so a jumbo indication has somewhere to land.
 *   3. The QRTR DATA frame is padded to the 4-byte boundary (dagu_slpi_see_wire_len). Linux'
 *      net/qrtr/qrtr.c sends `ALIGN(len, 4)` and qrtr_endpoint_post() refuses a frame whose
 *      length is not exactly that -- an unpadded frame is dropped by the remote with no error
 *      anywhere, which is the worst possible failure mode to debug from a serial console.
 *   4. Every subscription is deleted at the end of the round. A sensor streaming at 10 Hz into
 *      a channel whose reader has stopped is how the SSC's RX FIFO fills up and the whole GLINK
 *      channel wedges -- and it would keep filling it long after the probe returned.
 *
 * S3-2 keeps those subscriptions instead, because it *is* the reader: it pumps the link on its
 * own cadence and forwards each delivered sample into the hub through the five update_*_hw()
 * doors. The order there is forced, not chosen:
 *
 *   1. dagu_slpi_fastrpc_start() first, because the sensor PD does not exist until the FastRPC
 *      handshake (INIT_ATTACH_SNS + the reverse listener) has completed. That call also boots
 *      the SLPI when nothing has yet (dagu_slpi_ensure_booted -> the S3-0 round).
 *   2. then the registry: sns_reg compiles its configuration out of the DSP's file service, so a
 *      SUID sweep issued the instant the engine says SERVING can legitimately come back empty.
 *      The settle window waits for the engine's own write counter rather than for a fixed sleep.
 *   3. then the SUID sweep, which is seeDiscoverSuids() -- the exact sequence `sensor.slpi see`
 *      uses, shared so the two callers cannot drift.
 *   4. only then the subscriptions, and the streaming loop.
 *
 * Wave 2 deduplication: the one-shot round and the live stream used to carry two copies of
 * "find the endpoint", "subscribe everything that answered", "tear it all down" and "snapshot
 * the counters". They now share seeResolveEndpoint(), seeSubscribeAll(), seeTeardown() and
 * seeSnapshotStats(); the only differences are the log prefix ("see"/"slpi live"), the rate
 * (the one-shot round has no per-kind cadence, the live stream does) and whether a teardown
 * also clears the subscription flags and republishes the record. Both console/log text streams
 * are unchanged.
 *
 * Wave 2 performance + correctness:
 *   - the streaming loop polls at kLivePollStepMs (20 ms) instead of DAGU_SLPI_QRTR_POLL_MS
 *     (5 ms): 50 wakeups/s instead of 200, and pump() now takes a stop predicate so `stop`
 *     exits within one step instead of one 40 ms iteration;
 *   - a liveness watchdog runs on every 1-second snapshot: an SMP2P FATAL bit or a link that
 *     stops delivering samples for kLiveStallRounds rounds ends the stream with the right rc
 *     instead of leaving a zombie thread pumping a dead FIFO forever.
 *
 * No floating point anywhere (this module compiles with -mgeneral-regs-only): the sample values
 * stay UINT32 IEEE-754 bit patterns until QcomSee.h's integer converter turns them into
 * milli-units, and DaguSlpiBridgeCore.h converts those into the hub's units, also in integers.
 */
#include "types.h"
#include "DaguSlpiInternal.h"
#include "DaguSlpiProbe.h"

#if defined(DAGU_SLPI_KERNEL)

#include "ipc/QcomSee.h"    /* the pure-integer SEE/QMI codec */
#include "QcomQrtr.h"       /* package/soc/Qcom/ipc: the QRTR v1 frame codec */
#include "DaguSlpiBridgeCore.h"       /* SEE milli-units -> the hub's milli-g / mrad/s / lux */
#include "fastrpc/DaguSlpiFastRpc.h"  /* the engine whose INIT_ATTACH_SNS creates the sensor PD */
#include "../../hub/DaguSensorHub.h"  /* where the live samples land */
#include "debug/DebugUtil.h"

#include <IOKit/IOLib.h>
#include <kern/thread.h> /* thread_terminate */
#include <string.h>

namespace dagu_slpi_internal {

/* ---------------------------------------------------------------------------------------------
 * The SEE client's static buffers.
 * ------------------------------------------------------------------------------------------- */

/* Send buffer for one QRTR DATA frame: 32-byte header + a QMI request, rounded up to 4 bytes.
 * Deliberately NOT the transport's 64-byte control-frame buffer: the control frames and these
 * never share a buffer, so a HELD answer can never be overwritten by a half-written request. */
UINT8 gSeeTxFrame[DAGU_SLPI_SEE_TX_BYTES] = {};
/* The QMI request being encoded, before the QRTR header goes in front of it. */
UINT8 gSeeQmi[192] = {};
/* QcomQmiSnsInd is ~300 bytes and the decode happens inside qcom_glink_poll(); one static POD
 * keeps it off a kernel stack that also holds the caller's frames. 8-byte aligned because the
 * structure holds u64 fields. */
alignas(8) UINT8 gSeeIndPb[DAGU_SLPI_SEE_IND_BYTES] = {};
/* The 16 events one report indication may carry, and the SUID list one of them may decode to. */
QcomSeeEvent gSeeEvents[DAGU_SLPI_SEE_EVENTS] = {};
QcomSeeSuidList gSeeSuids = {};

static_assert(sizeof(QcomQmiSnsInd) <= DAGU_SLPI_SEE_IND_BYTES,
              "the SEE indicator decode buffer is smaller than the structure it holds");
static_assert(DAGU_SLPI_SEE_KINDS == (UINT32)DaguSlpiSeeKindCount,
              "the SEE channel array and the sensor kind enum have to agree");

/* ---- S3-2 Wave 2: the resident live stream's latches and working samples -------------------
 *
 * gLiveState is the three-state latch DaguSlpiProbe.cpp's dagu_slpi_live_*() claims with a CAS
 * (IDLE -> RUNNING -> STOPPING -> IDLE). It replaced a running flag plus a stop flag, because
 * those two could lose a stop: a `stop` that landed between the starter's "clear the stop flag"
 * and the thread's first load was erased, and the thread then streamed forever. One word with
 * three values has no such window.
 *
 * gLiveStreaming is TRUE exactly while samples are being forwarded into the hub. This is the one
 * latch the GLINK receive callback reads: an SEE sample only reaches DaguSensorHub while a
 * subscription this stream owns is live, so a console `sensor.slpi see` round (or any other
 * client) can never push samples the caller did not ask for.
 *
 * The four samples are the live stream's working copies, not the hub's: the hub copies them in
 * under its own seqlock and stamps its own `seq`, and `dagu_slpi_mag_to_sample()` /
 * `dagu_slpi_als_to_sample()` leave `seq` at 0 on purpose (DaguSlpiBridgeCore.h). They stay in
 * .bss because a kernel thread's 16 KiB stack is the wrong place for anything a receive callback
 * touches -- and because two different threads can be inside the link gate across a boot, so the
 * samples must not live in either frame.
 *
 * S3-3: the rear (Rohm BU27030) ALS has its own sample, because the front TCS3701 and the rear
 * part are two channels -- sharing `gLiveAls` would make one overwrite the other in the same
 * receive callback. Zero-initialised .bss like the other three (no constructor). */
volatile UINT32 gLiveState = DAGU_SLPI_LIVE_IDLE;
volatile UINT32 gLiveStreaming = 0u;
DaguMotionHwSample gLiveMotionHw = {};
DaguAlsSample gLiveAls = {};
DaguAlsSample gLiveRearAls = {};
DaguCompassSample gLiveMag = {};

/* Every wait in the stream, named once, so the constants and the log text cannot disagree. */
constexpr UINT32 kLiveBootPollMs = 100u;   /* the granularity of every bounded wait below        */
constexpr UINT32 kLiveBootTries = 250u;    /* 250 x 100 ms = the 25 s FastRPC handshake window   */
constexpr UINT32 kLiveSettleTries = 30u;   /* 30 x 100 ms = the 3 s sns_reg settle window        */
constexpr UINT32 kLiveSettleWrites = 20u;  /* ... left early once the DSP made this many fwrites */
constexpr UINT32 kLiveSuidRounds = 6u;     /* SUID discovery attempts before the stream gives up */
constexpr UINT32 kLiveSuidRetryMs = 1500u; /* ... the wait between two of them                   */
constexpr UINT32 kLiveBusyTries = 50u;     /* 50 x 100 ms waiting for another round to finish    */
constexpr UINT32 kLivePumpMs = 100u;       /* one streaming iteration = 100 ms of link service   */
constexpr UINT32 kLiveSnapshotEvery = 10u; /* 10 x 100 ms = a 1 s `sensor.slpi` refresh          */
/* Wave 2+: the streaming loop's own poll cadence. The probe/boot rounds keep the 5 ms
 * DAGU_SLPI_QRTR_POLL_MS (they are bounded and short); a stream that runs for the whole boot
 * costs 20 wakeups/s at 50 ms (comfortably within the 4-intent IPCRTR pool at 10/10/5 Hz), and
 * pump()'s stop predicate still cuts `stop` latency to one step. */
constexpr UINT32 kLivePollStepMs = 50u;
/* Wave 2 watchdog: how many consecutive 1-second snapshot rounds may show no new GLINK packet
 * and no new sample before the stream calls the link dead. 15 s is long enough for a sensor
 * whose rate is 1 Hz to prove it is alive, short enough that a wedged FIFO does not sit there
 * filling up. */
constexpr UINT32 kLiveStallRounds = 15u;

/* TRUE while the stream has been asked to stop (or was never running). This is pump()'s stop
 * predicate, so it is read once per step, and `stop` is a fact within kLivePollStepMs. */
static BOOL liveStopping(VOID)
{
    return (__atomic_load_n(&gLiveState, __ATOMIC_ACQUIRE) != DAGU_SLPI_LIVE_RUNNING) ? TRUE
                                                                                      : FALSE;
}

/* ---------------------------------------------------------------------------------------------
 * QRTR flow control (see DaguSlpiCore.h)
 *
 * One frame per confirmed DATA message. Built by hand rather than with qcom_qrtr_encode_ctrl()
 * because that helper fills the *server* arm (service/instance/node/port at +4/+8/+12/+16) while
 * RESUME_TX carries the *client* arm (node at +4, port at +8); qcom_qrtr_encode_hdr() and
 * qcom_qrtr_put_le32() are public, so the header is still the tested one and only the body is
 * written here.
 * ------------------------------------------------------------------------------------------- */
volatile UINT32 gSeeResumePending = 0u;
UINT32 gSeeResumeNode = 0u;
UINT32 gSeeResumeClient = 0u;
UINT32 gSeeResumeClientPort = 0u;

/* 52 bytes: the header plus the five words of struct qrtr_ctrl_pkt. No padding is needed (52 is
 * already a multiple of four). A single attempt and no glinkSend(): that helper may poll the
 * link, and its two callers are the receive callback and glinkService() itself. */
static INT32 seeSendResumeTxOnce(UINT32 peerNode, UINT32 clientNode, UINT32 clientPort)
{
    const INT32 hdr = qcom_qrtr_encode_hdr(gSeeTxFrame, sizeof(gSeeTxFrame),
                                           QCOM_QRTR_TYPE_RESUME_TX, DAGU_SLPI_QRTR_LOCAL_NODE,
                                           QCOM_QRTR_PORT_CTRL, peerNode, QCOM_QRTR_PORT_CTRL,
                                           QCOM_QRTR_CTRL_BYTES, 0u);
    if (hdr != (INT32)QCOM_QRTR_HDR_BYTES) return hdr;
    qcom_qrtr_put_le32(gSeeTxFrame + 32u, QCOM_QRTR_TYPE_RESUME_TX); /* cmd         */
    qcom_qrtr_put_le32(gSeeTxFrame + 36u, clientNode);               /* client.node */
    qcom_qrtr_put_le32(gSeeTxFrame + 40u, clientPort);               /* client.port */
    qcom_qrtr_put_le32(gSeeTxFrame + 44u, 0u);
    qcom_qrtr_put_le32(gSeeTxFrame + 48u, 0u);
    return glinkSendOnce(gSeeTxFrame, QCOM_QRTR_HDR_BYTES + QCOM_QRTR_CTRL_BYTES);
}

/* Issues the credit, or remembers it for glinkService(). Counting a credit that never left the
 * box would be a lie, so seeResumeTx only moves on a successful send. */
VOID seeResumeTx(UINT32 peerNode, UINT32 clientNode, UINT32 clientPort)
{
    if (seeSendResumeTxOnce(peerNode, clientNode, clientPort) == QcomGlinkOk) {
        activeState()->seeResumeTx++;
        return;
    }
    gSeeResumeNode = peerNode;
    gSeeResumeClient = clientNode;
    gSeeResumeClientPort = clientPort;
    __atomic_store_n(&gSeeResumePending, 1u, __ATOMIC_RELEASE);
}

VOID seeFlushResumeTx(VOID)
{
    if (__atomic_load_n(&gSeeResumePending, __ATOMIC_ACQUIRE) == 0u) return;
    if (channelUp() == FALSE) return;
    if (seeSendResumeTxOnce(gSeeResumeNode, gSeeResumeClient, gSeeResumeClientPort) !=
        QcomGlinkOk) {
        return;
    }
    __atomic_store_n(&gSeeResumePending, 0u, __ATOMIC_RELEASE);
    activeState()->seeResumeTx++;
    LOG_DEBUG(TAG_SENSOR, SENSOR_SLPI, "qrtr: RESUME_TX retried for %u:%u\n",
              (unsigned)gSeeResumeClient, (unsigned)gSeeResumeClientPort);
}

/* Up to 32 bytes as hex, for the diagnostics that have to survive a serial console (a refused
 * RESP is unreadable without its sns_result/client_id TLVs). Static POD, no libc. */
static const CHAR8 *seeHex32(const UINT8 *pb, UINT32 bytes)
{
    static const CHAR8 digits[] = "0123456789abcdef";
    static CHAR8 hex[3u * 32u + 2u];
    UINT32 i;
    UINTN pos = 0u;

    if (pb == nullptr) return "";
    if (bytes > 32u) bytes = 32u;
    for (i = 0u; i < bytes; ++i) {
        hex[pos++] = digits[(pb[i] >> 4) & 0x0Fu];
        hex[pos++] = digits[pb[i] & 0x0Fu];
        if (i + 1u < bytes) hex[pos++] = ' ';
    }
    hex[pos] = '\0';
    return hex;
}

/* Which kinds are subscribed as ON_CHANGE_CONFIG rather than at a rate.
 *
 * S3-1 measured ambient light and proximity as on-change; S3-3 adds the rear ALS (kind 6): a
 * world-facing light sensor on a phone steps only when the light does, and the BU27030's own
 * driver gates on a threshold, so asking for a rate would cost a 10 Hz bus read for a value that
 * does not move. Accel/gyro/mag/pressure stay on their rates. */
static BOOL seeKindIsOnChange(UINT32 kind)
{
    return (kind == (UINT32)DaguSlpiSeeAmbientLight || kind == (UINT32)DaguSlpiSeeProximity ||
            kind == (UINT32)DaguSlpiSeeRearAls)
               ? TRUE
               : FALSE;
}

/* The subscription rate per channel kind: accel and gyro at 10 Hz (matches the 10 Hz HID sink
 * cadence and halves LSM6DSO I3C/DSP/GLINK traffic compared to 25 Hz while keeping 300 ms
 * auto-rotate snappy), mag and pressure at 5 Hz, and ALS/proximity/rear-ALS on change (edge
 * events; a fixed rate would only fill the RX FIFO with identical words). */
static UINT32 seeKindRate(UINT32 kind)
{
    switch (kind) {
    case (UINT32)DaguSlpiSeeAccel:
    case (UINT32)DaguSlpiSeeGyro:
        return (UINT32)QCOM_SEE_RATE_10HZ;
    case (UINT32)DaguSlpiSeeMag:
    case (UINT32)DaguSlpiSeePressure:
        return (UINT32)QCOM_SEE_RATE_5HZ;
    default:
        /* Unused: ALS and proximity go out as ON_CHANGE_CONFIG, which carries no rate at all. */
        return (UINT32)QCOM_SEE_RATE_5HZ;
    }
}

/* The rate as the one word the subscription line prints. */
static const CHAR8 *seeKindRateName(UINT32 kind)
{
    if (seeKindIsOnChange(kind)) return "on-change";
    switch (seeKindRate(kind)) {
    case (UINT32)QCOM_SEE_RATE_25HZ:
        return "25 Hz";
    case (UINT32)QCOM_SEE_RATE_10HZ:
        return "10 Hz";
    case (UINT32)QCOM_SEE_RATE_5HZ:
        return "5 Hz";
    default:
        return "10 Hz";
    }
}

/* Clears one record's SEE group. Called at the start of a round so a failed second attempt can
 * never be read as a continuation of the first (the S3-0 instruments are left alone: a reused
 * record keeps the boot evidence that is still true). */
static VOID seeResetState(DaguSlpiProbeState *st)
{
    UINT32 kind;
    UINT32 axis;

    st->seeRan = FALSE;
    st->seeRc = 0;
    st->seeNode = 0u;
    st->seePort = 0u;
    st->seeReqSent = 0u;
    st->seeRespRx = 0u;
    st->seeRespErr = 0u;
    st->seeIndRx = 0u;
    st->seeEventRx = 0u;
    st->seeErrorEvents = 0u;
    st->seeLastSnsResult = 0u;
    st->seeResumeTx = 0u;
    st->seeClientId = 0u;
    st->seeDiscoveryDone = 0u;
    for (kind = 0u; kind < DAGU_SLPI_SEE_KINDS; ++kind) {
        DaguSlpiSeeChannel *ch = &st->see[kind];
        ch->suidCount = 0u;
        ch->subscribed = 0u;
        ch->lastStatus = 0u;
        ch->lastCount = 0u;
        ch->suidLow = 0u;
        ch->suidHigh = 0u;
        ch->sampleCount = 0u;
        for (axis = 0u; axis < 3u; ++axis) ch->lastMilli[axis] = 0;
    }
}

/* One QRTR DATA frame carrying `qmi` to the SEE endpoint. srcPort is this client's own port, so
 * the answer's dstPort says which of the six conversations it belongs to. The body is padded to
 * the 4-byte boundary with zeroes (see rule 3 above) and the total length is what glinkSend()
 * hands the transport -- padding is part of the frame, not of `size`. */
static INT32 seeSendQmi(DaguSlpiProbeState *st, UINT32 srcPort, const UINT8 *qmi, UINT32 qmiLen)
{
    const UINT32 wire = dagu_slpi_see_wire_len(qmiLen);
    const INT32 hdr = qcom_qrtr_encode_data_hdr(gSeeTxFrame, sizeof(gSeeTxFrame),
                                                DAGU_SLPI_QRTR_LOCAL_NODE, srcPort, st->seeNode,
                                                st->seePort, qmiLen, 0u);
    UINT32 i;

    if (qmi == nullptr || qmiLen == 0u) return DaguSlpiArgument;
    if (wire > (UINT32)sizeof(gSeeTxFrame)) return QcomGlinkTooBig;
    if (hdr != (INT32)QCOM_QRTR_HDR_BYTES) return hdr;
    for (i = 0u; i < qmiLen; ++i) gSeeTxFrame[QCOM_QRTR_HDR_BYTES + i] = qmi[i];
    for (i = QCOM_QRTR_HDR_BYTES + qmiLen; i < wire; ++i) gSeeTxFrame[i] = 0u;
    return glinkSend(gSeeTxFrame, wire);
}

/* One QRTR DEL_CLIENT for a client port this round opened. qrtr's control body repeats the type
 * in `cmd` and carries the *client's* own (node, port) in the last two fields -- that is what
 * the name service removes from its routing table, so the port is written twice on purpose.
 * 52 bytes, already a multiple of four, so no padding is involved. */
static VOID seeDelClient(DaguSlpiProbeState *st, UINT32 srcPort)
{
    const INT32 bytes = qcom_qrtr_encode_ctrl(gSeeTxFrame, sizeof(gSeeTxFrame),
                                              QCOM_QRTR_TYPE_DEL_CLIENT,
                                              DAGU_SLPI_QRTR_LOCAL_NODE, srcPort, st->seeNode,
                                              st->seePort, 0u, 0u, DAGU_SLPI_QRTR_LOCAL_NODE,
                                              srcPort);
    if (bytes <= 0) {
        LOG_DEBUG(TAG_SENSOR, SENSOR_SLPI, "see: DEL_CLIENT 0x%x encode rc=%d\n",
                  (unsigned)srcPort, (int)bytes);
        return;
    }
    LOG_DEBUG(TAG_SENSOR, SENSOR_SLPI, "see: DEL_CLIENT 0x%x -> %u:%u\n", (unsigned)srcPort,
              (unsigned)st->seeNode, (unsigned)st->seePort);
    (VOID)glinkSend(gSeeTxFrame, (UINT32)bytes);
}

/* SNS_CLIENT_REQ carrying either a sns_std_sensor_config at `rateBits` (SENSOR_CONFIG, 513) or
 * an empty sns_std_request (ON_CHANGE_CONFIG, 514), stamped with the SUID of the sensor being
 * subscribed.
 *
 * This is QcomSee.h's qcom_see_build_stream_qmi_req()/qcom_see_build_onchange_qmi_req() with
 * the discovered SUID in field 1: those two builders stamp the SUID_LOOKUP magic (0xabab...),
 * which is the "who are you" form the S3-1 golden frame pins -- a *subscription* that carries it
 * is a lookup, not a subscribe, and the DSP answers it with another SUID list. The three
 * primitives they are composed of are public, so the same bytes are produced here with the one
 * field that has to differ. */
static INT32 seeBuildSubscribe(UINT8 *buf, UINTN cap, UINT16 txnId, const QcomSeeSuid *suid,
                               BOOL onchange, UINT32 rateBits)
{
    UINT8 payload[8];
    UINT8 clientReq[QCOM_SEE_CLIENT_REQ_MAX_BYTES];
    INT32 payloadLen = 0;
    INT32 reqLen;

    if (!onchange) {
        payloadLen = qcom_see_encode_sensor_config(payload, sizeof(payload), rateBits);
        if (payloadLen < 0) return payloadLen;
    }
    reqLen = qcom_see_encode_client_req(clientReq, sizeof(clientReq), suid,
                                        onchange ? QCOM_SEE_MSG_ON_CHANGE_CONFIG
                                                 : QCOM_SEE_MSG_SENSOR_CONFIG,
                                        (payloadLen > 0) ? payload : nullptr,
                                        (UINTN)payloadLen);
    if (reqLen < 0) return reqLen;
    return qcom_qmi_encode_sns_req(buf, cap, txnId, QCOM_SEE_QMI_MSG_SNS_CLIENT_REQ, clientReq,
                                   (UINTN)reqLen, FALSE);
}

/* The channel a sensor event belongs to: its own SUID first (the event message carries one when
 * the framework has no doubt), the receiving client port as the fallback (each subscription has
 * its own port, so a SUID-less event is still attributable). -1 when neither says. */
static INT32 seeChannelForEvent(const DaguSlpiProbeState *st, UINT32 dstPort,
                                const QcomSeeSuid *suid)
{
    UINT32 kind;

    if (suid != nullptr) {
        for (kind = 0u; kind < DAGU_SLPI_SEE_KINDS; ++kind) {
            const DaguSlpiSeeChannel *ch = &st->see[kind];
            if (ch->suidCount != 0u && ch->suidLow == suid->low && ch->suidHigh == suid->high) {
                return (INT32)kind;
            }
        }
    }
    if (dstPort >= DAGU_SLPI_SEE_PORT_CLIENT_BASE &&
        (dstPort - DAGU_SLPI_SEE_PORT_CLIENT_BASE) < DAGU_SLPI_SEE_KINDS) {
        return (INT32)(dstPort - DAGU_SLPI_SEE_PORT_CLIENT_BASE);
    }
    return -1;
}

/* sns_suid_event (msg 768 under the SUID_LOOKUP magic suid): one data type and its SUIDs. The
 * first SUID is the one Step B subscribes to; the count says whether the registry knows more
 * than one instance of that chip (an ACCEL and a GYRO usually share one SUID, so both channels
 * legitimately show the same pair). */
static VOID seeHandleSuidEvent(DaguSlpiProbeState *st, const QcomSeeEvent *event)
{
    DaguSlpiSeeChannel *ch;
    INT32 kind;
    INT32 rc;

    rc = qcom_see_decode_suid_event(event->payload, event->payloadLen, &gSeeSuids);
    if (rc < 0) {
        LOG_DEBUG(TAG_SENSOR, SENSOR_SLPI, "see suid: decode rc=%d len=%u\n", (int)rc,
                  (unsigned)event->payloadLen);
        return;
    }
    kind = dagu_slpi_see_kind_of_name(gSeeSuids.dataType);
    if (kind < 0) {
        /* Not one of the six -- the framework's own "suid" self test lands here, and so do
         * legitimate virtual sensors. INFO, not DEBUG: an empty list is the answer that says
         * "the IND path works, the registry simply has nothing for that name", and that is
         * exactly the line the device round is read for. */
        LOG_INFO(TAG_SENSOR, SENSOR_SLPI, "see suid [%s]: count=%u (not one of the six)\n",
                 gSeeSuids.dataType, (unsigned)gSeeSuids.count);
        return;
    }
    ch = &st->see[kind];
    /* S3-3: the rear ALS is looked up through FIVE aliases, so the registry answers several of
     * them -- four with an empty list and one with the SUID. An empty answer must not erase the
     * SUID a previous alias already found: the probe sends the aliases in order, and "0 results
     * for bu27030_back" is not "the part disappeared". Every other kind keeps the overwrite: its
     * data type is asked exactly once, so a second, empty answer really is a re-registered part. */
    if (kind == (INT32)DaguSlpiSeeRearAls) {
        if (gSeeSuids.count == 0u) {
            LOG_DEBUG(TAG_SENSOR, SENSOR_SLPI, "see suid [rear_als/%s]: empty, kept count=%u\n",
                      gSeeSuids.dataType, (unsigned)ch->suidCount);
            return;
        }
        ch->suidCount = (UINT8)(gSeeSuids.count > 255u ? 255u : gSeeSuids.count);
        ch->suidLow = gSeeSuids.suid[0].low;
        ch->suidHigh = gSeeSuids.suid[0].high;
        LOG_INFO(TAG_SENSOR, SENSOR_SLPI, "see suid [rear_als/%s]: count=%u suid=%016llx:%016llx\n",
                 gSeeSuids.dataType, (unsigned)ch->suidCount,
                 (unsigned long long)ch->suidLow, (unsigned long long)ch->suidHigh);
        return;
    }
    ch->suidCount = (UINT8)(gSeeSuids.count > 255u ? 255u : gSeeSuids.count);
    if (gSeeSuids.count > 0u) {
        ch->suidLow = gSeeSuids.suid[0].low;
        ch->suidHigh = gSeeSuids.suid[0].high;
    }
    LOG_INFO(TAG_SENSOR, SENSOR_SLPI, "see suid [%s]: count=%u suid=%016llx:%016llx\n",
             dagu_slpi_see_kind_name((UINT32)kind), (unsigned)ch->suidCount,
             (unsigned long long)ch->suidLow, (unsigned long long)ch->suidHigh);
}

/* S3-2 Wave 2: hand one live SEE sample to the sensor hub.
 *
 * Called from seeHandleSensorEvent() -- i.e. from inside qcom_glink_poll(), on whichever thread
 * holds the link gate -- only while gLiveStreaming is set. The conversion is
 * DaguSlpiBridgeCore.h's, verbatim, because that header is the one place the two unit systems
 * (SEE's milli-m/s^2 + milli-rad/s + milli-uT + milli-lux, and the hub's milli-g + milli-rad/s +
 * milli-uT + whole lux) are written down; this function only chooses *which* door of the hub a
 * converted sample belongs to.
 *
 * The static samples are shared with no one else: a channel keeps one record per kind, and
 * the accel/gyro pair keeps one DaguMotionHwSample because the hub's motion contract is a single
 * sample carrying both (`hasGyro` says whether the gyro half is present). Note what is *not* done
 * here: a gyro sample only publishes when the accel half has already made the sample valid, so a
 * still accelerometer can never be flipped to "valid 0 g" by a gyro report that arrived first. */
static VOID seeLiveForwardSample(UINT32 kind, const DaguSlpiSeeChannel *ch)
{
    switch (kind) {
    case (UINT32)DaguSlpiSeeAccel: {
        const DaguMotionVec3 mg = dagu_slpi_accel_to_apple_mg(ch->lastMilli[0], ch->lastMilli[1],
                                                              ch->lastMilli[2]);
        gLiveMotionHw.valid = TRUE;
        gLiveMotionHw.accelX = mg.x;
        gLiveMotionHw.accelY = mg.y;
        gLiveMotionHw.accelZ = mg.z;
        dagu_sensor_hub_update_motion_hw(&gLiveMotionHw);
        break;
    }
    case (UINT32)DaguSlpiSeeGyro: {
        const DaguMotionVec3 gr = dagu_slpi_gyro_to_hid_mrads(ch->lastMilli[0], ch->lastMilli[1],
                                                             ch->lastMilli[2]);
        gLiveMotionHw.hasGyro = TRUE;
        gLiveMotionHw.gyroX = gr.x;
        gLiveMotionHw.gyroY = gr.y;
        gLiveMotionHw.gyroZ = gr.z;
        /* A gyro-only sample is not a motion sample: the accel half has to have arrived for the
         * hub's channel to be valid, so an ordering surprise in the DSP's reports can only delay
         * the first sample by one 25 Hz period, never publish a bogus zero-gravity vector. */
        if (gLiveMotionHw.valid) {
            dagu_sensor_hub_update_motion_hw(&gLiveMotionHw);
        }
        break;
    }
    case (UINT32)DaguSlpiSeeMag:
        dagu_slpi_mag_to_sample(ch->lastMilli[0], ch->lastMilli[1], ch->lastMilli[2], &gLiveMag);
        dagu_sensor_hub_update_compass_hw(&gLiveMag);
        break;
    case (UINT32)DaguSlpiSeeAmbientLight:
        dagu_slpi_als_to_sample(ch->lastMilli[0], &gLiveAls);
        dagu_sensor_hub_update_als_hw(&gLiveAls);
        break;
    case (UINT32)DaguSlpiSeeRearAls:
        /* S3-3: the rear part publishes through the hub's own rear door, never through the S1-A
         * als channel -- the front TCS3701 keeps `sensor.als.lux`, and this becomes
         * `sensor.als.rear_lux` + the ` rear=` suffix on `sensor.status`. Same integer conversion
         * (milli-lux -> whole lux, saturating), so the two parts report in one unit. */
        dagu_slpi_als_to_sample(ch->lastMilli[0], &gLiveRearAls);
        dagu_sensor_hub_update_rear_als_hw(&gLiveRearAls);
        break;
    default:
        /* proximity / pressure: SEE reports them as a 4-byte "far/near" or a one-axis pascal
         * reading, and the hub's Prox/Baro channels have no proven HID descriptor yet
         * (sink/DaguSensorHidSink.cpp says so too). Their samples are recorded in the channel
         * record -- the console shows them -- but not published as if they were usable. */
        break;
    }
}

/* SNS_STD_SENSOR_EVENT (msg 1025): the sample. Stored as milli-units; the first two samples of
 * each channel are printed at INFO because that is the proof S3-1 Wave 2 exists to produce, and
 * a 10 Hz stream must not fill the console after that. */
static VOID seeHandleSensorEvent(DaguSlpiProbeState *st, UINT32 dstPort, const QcomSeeSuid *suid,
                                 const QcomSeeEvent *event)
{
    QcomSeeSensorSample sample = {};
    DaguSlpiSeeChannel *ch;
    const INT32 kind = seeChannelForEvent(st, dstPort, suid);
    UINT32 axis;

    if (kind < 0) {
        LOG_DEBUG(TAG_SENSOR, SENSOR_SLPI, "see sample: no channel for dst=0x%x suid=%016llx\n",
                  (unsigned)dstPort, (unsigned long long)(suid != nullptr ? suid->low : 0u));
        return;
    }
    if (qcom_see_decode_sensor_event(event->payload, event->payloadLen, &sample) < 0) {
        LOG_DEBUG(TAG_SENSOR, SENSOR_SLPI, "see sample [%s]: decode failed (len=%u)\n",
                  dagu_slpi_see_kind_name((UINT32)kind), (unsigned)event->payloadLen);
        return;
    }
    ch = &st->see[kind];
    ch->sampleCount++;
    ch->lastStatus = sample.status;
    ch->lastCount = (UINT8)(sample.count > 3u ? 3u : sample.count);
    for (axis = 0u; axis < 3u; ++axis) {
        ch->lastMilli[axis] = (axis < (UINT32)sample.count) ? sample.milli[axis] : 0;
    }
    if (ch->sampleCount <= 2u) {
        /* INFO for the first two: the whole point of the 2.5 s window is this line existing. */
        LOG_INFO(TAG_SENSOR, SENSOR_SLPI, "see sample [%s] #%u st=%u v=(%d,%d,%d)\n",
                 dagu_slpi_see_kind_name((UINT32)kind), (unsigned)ch->sampleCount,
                 (unsigned)ch->lastStatus, (int)ch->lastMilli[0], (int)ch->lastMilli[1],
                 (int)ch->lastMilli[2]);
    } else {
        LOG_VERBOSE(TAG_SENSOR, SENSOR_SLPI, "see sample [%s] #%u v=(%d,%d,%d)\n",
                    dagu_slpi_see_kind_name((UINT32)kind), (unsigned)ch->sampleCount,
                    (int)ch->lastMilli[0], (int)ch->lastMilli[1], (int)ch->lastMilli[2]);
    }

    /* S3-2 Wave 2: the same sample, converted and published, while the live stream owns a
     * subscription. The latch is read on every sample: it is one relaxed-load-class compare and
     * it is what keeps a one-shot `sensor.slpi see` round from writing into a channel its caller
     * never asked to feed. */
    if (__atomic_load_n(&gLiveStreaming, __ATOMIC_ACQUIRE) != 0u) {
        seeLiveForwardSample((UINT32)kind, ch);
    }
}

/* One QMI message from the SEE endpoint. Only the three shapes this client can produce or
 * provoke are decoded; anything else is one DEBUG line, because the framework is allowed to
 * send events this revision does not know. */
VOID seeHandleQmi(UINT32 dstPort, const UINT8 *payload, UINT32 size)
{
    DaguSlpiProbeState *st = activeState();
    UINT8 flag;
    UINT16 msgId;

    if (payload == nullptr || size < QCOM_SEE_QMI_HDR_BYTES) return;
    flag = payload[0];
    msgId = qcom_see_le16(payload + 3u);

    /* Every QMI message the endpoint sends us, one line, before any decoding: the device
     * round's job is to explain a *sequence* (registry, suid, six data types), and that is
     * only possible when each arriving message names its own direction, msg id and length. */
    LOG_DEBUG(TAG_SENSOR, SENSOR_SLPI, "see qmi: dst=0x%x flag=0x%02x msg=0x%04x len=%u\n",
              (unsigned)dstPort, (unsigned)flag, (unsigned)msgId, (unsigned)size);

    /* ---- SNS_CLIENT_RESP_V01: one answer per request, with the client_id when granted ---- */
    if (flag == (UINT8)QCOM_SEE_QMI_CTRL_RESP && msgId == QCOM_SEE_QMI_MSG_SNS_CLIENT_RESP) {
        QcomQmiSnsResp resp = {};
        const INT32 rc = qcom_qmi_decode_sns_resp(payload, size, &resp);
        if (rc != QcomSeeOk) {
            /* A malformed answer on the first request is the one case where the raw bytes are
             * the only evidence: print them. */
            LOG_WARN(TAG_SENSOR, SENSOR_SLPI, "see resp: decode rc=%d (%u B) hex=%s\n", (int)rc,
                     (unsigned)size, seeHex32(payload, size));
            return;
        }
        st->seeRespRx++;
        if (resp.hasClientId) st->seeClientId = resp.clientId;
        if (resp.hasSnsResult) st->seeLastSnsResult = resp.snsResult;
        /* Three ways a RESP can be a refusal: the QMI result, the QMI error, and the SEE-level
         * sns_result (TLV 0x11) which the first device round never looked at. */
        if (resp.result != 0u || resp.error != 0u || resp.snsResult != 0u) st->seeRespErr++;
        if (st->seeRespRx <= 3u || resp.result != 0u || resp.error != 0u || resp.snsResult != 0u) {
            LOG_INFO(TAG_SENSOR, SENSOR_SLPI,
                     "see resp txn=%u qmi=%u/%u sns=%u(has=%u) cid=%llu (len=%u)\n",
                     (unsigned)resp.txnId, (unsigned)resp.result, (unsigned)resp.error,
                     (unsigned)resp.snsResult, (unsigned)resp.hasSnsResult,
                     (unsigned long long)resp.clientId, (unsigned)size);
            if (resp.result != 0u || resp.error != 0u || resp.snsResult != 0u) {
                /* 32 bytes = 7B header + 7B TLV 0x02 + 11B TLV 0x10 + 7B TLV 0x11 on this
                 * board; the hex makes the two payload TLVs readable without a second flash. */
                LOG_INFO(TAG_SENSOR, SENSOR_SLPI, "see resp hex: %s\n", seeHex32(payload, size));
            }
        } else {
            LOG_DEBUG(TAG_SENSOR, SENSOR_SLPI, "see resp txn=%u ok cid=%llu\n",
                      (unsigned)resp.txnId, (unsigned long long)resp.clientId);
        }
        return;
    }

    /* ---- SNS_CLIENT_REPORT_IND_V01 / JUMBO: one protobuf of events ---- */
    if (flag == (UINT8)QCOM_SEE_QMI_CTRL_IND &&
        (msgId == QCOM_SEE_QMI_MSG_SNS_CLIENT_REPORT_IND ||
         msgId == QCOM_SEE_QMI_MSG_SNS_CLIENT_JUMBO_REPORT_IND)) {
        QcomQmiSnsInd *ind = reinterpret_cast<QcomQmiSnsInd *>(gSeeIndPb);
        QcomSeeSuid suid = {};
        UINTN events = 0u;
        UINTN i;

        if (qcom_qmi_decode_sns_ind(payload, size, ind) != QcomSeeOk) {
            LOG_DEBUG(TAG_SENSOR, SENSOR_SLPI, "see ind: decode failed (%u B)\n",
                      (unsigned)size);
            return;
        }
        st->seeIndRx++;
        if (ind->hasClientId) st->seeClientId = ind->clientId;
        if (ind->truncated) {
            LOG_WARN(TAG_SENSOR, SENSOR_SLPI, "see ind: payload %u B truncated to %u\n",
                     (unsigned)ind->payloadLen, (unsigned)ind->copied);
        }
        if (qcom_see_decode_event_msg(ind->payload, ind->copied, &suid, gSeeEvents,
                                      DAGU_SLPI_SEE_EVENTS, &events) < 0) {
            LOG_WARN(TAG_SENSOR, SENSOR_SLPI, "see ind: event message rejected (%u B) hex=%s\n",
                     (unsigned)ind->copied, seeHex32(ind->payload, ind->copied));
            return;
        }
        if (st->seeIndRx <= 1u) {
            /* The first indication is the proof that QMI + protobuf + IND all work; the count
             * of events is what says whether the framework had anything to report. */
            LOG_INFO(TAG_SENSOR, SENSOR_SLPI, "see ind msg=0x%x cid=%llu pb=%uB ev=%u\n",
                     (unsigned)ind->msgId, (unsigned long long)ind->clientId,
                     (unsigned)ind->copied, (unsigned)events);
        }
        for (i = 0u; i < events; ++i) {
            const QcomSeeEvent *event = &gSeeEvents[i];
            st->seeEventRx++;
            if (event->msgId == QCOM_SEE_MSG_SUID_EVENT &&
                suid.low == QCOM_SEE_SUID_LOOKUP_LOW && suid.high == QCOM_SEE_SUID_LOOKUP_HIGH) {
                /* (suid, msg_id) is the dispatch key, not msg_id alone: 768 is also
                 * PHYS_CONFIG_EVENT when the SUID is a real sensor's. */
                seeHandleSuidEvent(st, event);
            } else if (event->msgId == QCOM_SEE_MSG_SUID_DONE) {
                /* 769: the framework's "the SUID list is complete" marker. libssc waits for
                 * exactly this before it stops polling the registry, so it is the one line
                 * that separates "discovery finished, nothing there" from "still waiting". */
                st->seeDiscoveryDone++;
                LOG_INFO(TAG_SENSOR, SENSOR_SLPI, "see: SUID_DISCOVERY_DONE (769)\n");
            } else if (event->msgId == QCOM_SEE_MSG_SENSOR_EVENT) {
                seeHandleSensorEvent(st, dstPort, &suid, event);
            } else if (event->msgId == 130u) {
                /* SNS_STD_ERROR_EVENT: the framework saying it could not honour a request. */
                st->seeErrorEvents++;
                LOG_WARN(TAG_SENSOR, SENSOR_SLPI,
                         "see error event suid=%016llx:%016llx len=%u\n",
                         (unsigned long long)suid.low, (unsigned long long)suid.high,
                         (unsigned)event->payloadLen);
            } else if (st->seeEventRx <= 8u) {
                /* The first eight unknown events, then silence: this is the "the framework is
                 * alive and talking" evidence, not a per-sample log. */
                LOG_DEBUG(TAG_SENSOR, SENSOR_SLPI,
                          "see event suid=%016llx:%016llx msg=%u len=%u\n",
                          (unsigned long long)suid.low, (unsigned long long)suid.high,
                          (unsigned)event->msgId, (unsigned)event->payloadLen);
            }
        }
        return;
    }

    /* The top-of-function DEBUG line already carried flag/msg/len; VERBOSE only adds that this
     * particular shape was not decoded (the framework may send events this revision ignores). */
    LOG_VERBOSE(TAG_SENSOR, SENSOR_SLPI, "see qmi: unhandled flag=0x%02x msg=0x%04x\n",
                (unsigned)flag, (unsigned)msgId);
}

/* S3-2 Wave 2: how many of the seven channels (S3-3 added the rear ALS) hold a SUID after a
 * discovery round. This is the number both callers act on ("at least one answered" for the live
 * stream, "these are what Step B subscribes" for the one-shot round), so it is computed in
 * exactly one place. */
static UINT32 seeSuidCount(const DaguSlpiProbeState *st)
{
    UINT32 kind;
    UINT32 count = 0u;

    for (kind = 0u; kind < DAGU_SLPI_SEE_KINDS; ++kind) {
        if (st->see[kind].suidCount != 0u) ++count;
    }
    return count;
}

/* S3-3: the rear (Rohm BU27030) ALS is not registered under one predictable data type. Xiaomi's
 * SSC images have used five different names for it, so the lookup is a probe: ask each alias in
 * turn, on the same SUID client port, and stop at the first one the registry answers with a SUID.
 * Stopping early matters -- every extra lookup costs DAGU_SLPI_SEE_QUERY_MS of pump(), and this
 * sequence runs inside the live stream's boot path too.
 *
 * Transaction ids 20..24 keep the five apart from the 1..7 physical band and from the self test
 * (100) / registry (200) bands, so a log line always names its owner. An alias that answers with
 * an empty list costs nothing but the pump; the channel stays `suidCount == 0` and the stream
 * simply has no rear part (which is the honest answer on a board without it). */
__attribute__((noinline)) static VOID seeDiscoverRearAls(DaguSlpiProbeState *st)
{
    static const CHAR8 *const kAliases[DAGU_SLPI_SEE_REAR_ALS_ALIASES] = {
        "back_lux", "ambient_light_back", "bu27030_back", "rear_ambient_light", "light_back"
    };
    UINT32 i;

    /* An SUID found by an earlier sweep is final: the registry is compiled, so re-probing five
     * aliases on every live retry would only spend 5 x QUERY_MS on a part already known. */
    if (st->see[DaguSlpiSeeRearAls].suidCount != 0u) {
        return;
    }

    for (i = 0u; i < DAGU_SLPI_SEE_REAR_ALS_ALIASES; ++i) {
        const UINT16 txnId = (UINT16)(DAGU_SLPI_SEE_REAR_ALS_TXN + i);
        const INT32 qmiLen = qcom_see_build_suid_qmi_req(gSeeQmi, sizeof(gSeeQmi), txnId,
                                                         kAliases[i], FALSE, TRUE, FALSE, TRUE);
        if (qmiLen <= 0) {
            LOG_WARN(TAG_SENSOR, SENSOR_SLPI, "see suid [rear_als/%s]: encode rc=%d\n",
                     kAliases[i], (int)qmiLen);
            continue;
        }
        if (seeSendQmi(st, DAGU_SLPI_SEE_PORT_SUID, gSeeQmi, (UINT32)qmiLen) == QcomGlinkOk) {
            st->seeReqSent++;
            LOG_INFO(TAG_SENSOR, SENSOR_SLPI, "see suid [rear_als/%s]: asked (txn %u)\n",
                     kAliases[i], (unsigned)txnId);
        } else {
            LOG_DEBUG(TAG_SENSOR, SENSOR_SLPI, "see suid [rear_als/%s]: send busy\n",
                      kAliases[i]);
        }
        pump(DAGU_SLPI_SEE_QUERY_MS, false);
        if (st->see[DaguSlpiSeeRearAls].suidCount != 0u) {
            return;
        }
    }
}

/* Step A of the SEE client: libssc's client handshake, on ONE port that stays open.
 *
 * Shared by the one-shot round (`sensor.slpi see`, seeLocked) and the resident live stream
 * (liveRun), so the proven wire sequence exists in one place and a fix to it cannot land in
 * one caller while missing the other. The two halves:
 *
 * A1 -- the registry poll. libssc-sensor.c:606-650 asks for the "registry" pseudo-sensor every
 * 500 ms (registry-only lookup: includeDefaultOnly = TRUE, defaultOnly = TRUE) and only moves on
 * once an indication arrives. This step was missing from the first device round, and it is the one
 * the SEE framework publishes its SUID table through: the six lookups that follow are answered out
 * of that table, so skipping it asks a registry that has not been built yet.
 *
 * The poll runs only while the registry has never answered (`st->seeIndRx == 0`). The live stream
 * calls this helper again every 1.5 s until a SUID appears, and re-running eight seconds of
 * registry polls on every one of those attempts would turn a slow DSP into a stalled stream; a
 * registry that has already emitted one indication is built, and the lookups below are what the
 * retry actually needs to repeat.
 *
 * A2 -- the "suid" self test, then the six physical data types, on the port A1 opened. The "suid"
 * query is the self test: every Qualcomm SEE firmware carries that sensor and answers it with the
 * SUID_LOOKUP magic, so an IND coming back proves the QMI + protobuf + report path end to end --
 * and then an empty list for "accel" is a registry fact, not a broken client. useJumbo = TRUE on
 * all seven is what libssc sends and what the 58-byte golden frame pins; the channel's 8 KiB
 * intents carry any of them with room to spare.
 *
 * Neither half deletes the client: qcsi purges its TX queue and drops the session the moment a
 * DEL_CLIENT lands, so the old "wait 1.2 s then DEL_CLIENT 0x1001" was writing every later request
 * into a dead session. The delete happens once, at the end of the caller's run, exactly like
 * libssc. Returns the number of the seven channels that answered with a SUID. */
__attribute__((noinline)) static UINT32 seeDiscoverSuids(DaguSlpiProbeState *st, BOOL registryPoll)
{
    UINT32 kind;

    /* `registryPoll` is the caller's decision, not this helper's: the one-shot round always sends
     * it once (that is the proven sequence), while the live stream only tries it on its first
     * sweep. An attempt that re-ran the poll after a failed sweep would spend eight more seconds
     * per retry on a registry that has already had its say -- and the guard below is still the
     * second half of the rule, because an indication that has already arrived means the table is
     * built and the retry only needs the lookups. */
    if (registryPoll && st->seeIndRx == 0u) {
        UINT32 polls = 0u;
        UINT32 ready = 0u;

        for (polls = 0u; polls < DAGU_SLPI_SEE_REG_POLLS; ++polls) {
            const INT32 qmiLen = qcom_see_build_suid_qmi_req(
                gSeeQmi, sizeof(gSeeQmi), (UINT16)(DAGU_SLPI_SEE_REG_TXN + polls),
                DAGU_SLPI_SEE_REG_TYPE, FALSE, TRUE, TRUE, TRUE);
            if (qmiLen <= 0) {
                LOG_WARN(TAG_SENSOR, SENSOR_SLPI, "see: registry lookup encode rc=%d\n",
                         (int)qmiLen);
                break;
            }
            if (seeSendQmi(st, DAGU_SLPI_SEE_PORT_SUID, gSeeQmi, (UINT32)qmiLen) == QcomGlinkOk) {
                st->seeReqSent++;
            } else {
                LOG_DEBUG(TAG_SENSOR, SENSOR_SLPI, "see: registry poll %u send busy\n",
                          (unsigned)(polls + 1u));
            }
            pump(DAGU_SLPI_SEE_REG_POLL_MS, false);
            if (st->seeIndRx > 0u) {
                ready = 1u;
                break;
            }
        }
        if (ready != 0u) {
            LOG_INFO(TAG_SENSOR, SENSOR_SLPI, "see: registry ready after %u polls (ind=%u)\n",
                     (unsigned)(polls + 1u), (unsigned)st->seeIndRx);
        } else {
            /* Not fatal: a firmware that answers the lookups without ever emitting a registry
             * indication is still worth asking. A2 runs anyway, so "no data" and "no attempt"
             * stay distinguishable in the log. */
            LOG_WARN(TAG_SENSOR, SENSOR_SLPI,
                     "see: registry not ready after %u polls (ind=%u), asking anyway\n",
                     (unsigned)DAGU_SLPI_SEE_REG_POLLS, (unsigned)st->seeIndRx);
        }
    }

    /* A2 -- the "suid" self test, then the six physical data types, on the port A1 opened.
     * The "suid" query is the self test: every Qualcomm SEE firmware carries that sensor and
     * answers it with the SUID_LOOKUP magic, so an IND coming back proves the QMI + protobuf +
     * report path end to end -- and then an empty list for "accel" is a registry fact, not a
     * broken client. useJumbo = TRUE on all seven is what libssc sends and what the 58-byte
     * golden frame pins; the channel's 8 KiB intents carry any of them with room to spare. */
    {
        const INT32 qmiLen = qcom_see_build_suid_qmi_req(
            gSeeQmi, sizeof(gSeeQmi), (UINT16)DAGU_SLPI_SEE_SELFTEST_TXN,
            DAGU_SLPI_SEE_SELFTEST_TYPE, FALSE, FALSE, FALSE, TRUE);
        if (qmiLen <= 0) {
            LOG_WARN(TAG_SENSOR, SENSOR_SLPI, "see: self test \"%s\" encode rc=%d\n",
                     DAGU_SLPI_SEE_SELFTEST_TYPE, (int)qmiLen);
        } else if (seeSendQmi(st, DAGU_SLPI_SEE_PORT_SUID, gSeeQmi, (UINT32)qmiLen) ==
                   QcomGlinkOk) {
            st->seeReqSent++;
            LOG_INFO(TAG_SENSOR, SENSOR_SLPI,
                     "see: self test \"%s\" sent (txn %u, jumbo=%u)\n",
                     DAGU_SLPI_SEE_SELFTEST_TYPE, (unsigned)DAGU_SLPI_SEE_SELFTEST_TXN, 1u);
        } else {
            LOG_WARN(TAG_SENSOR, SENSOR_SLPI, "see: self test \"%s\" send busy\n",
                     DAGU_SLPI_SEE_SELFTEST_TYPE);
        }
        pump(DAGU_SLPI_SEE_QUERY_MS, false);
    }

    for (kind = 0u; kind < DAGU_SLPI_SEE_KINDS; ++kind) {
        const UINT16 txnId = (UINT16)(kind + 1u);
        INT32 qmiLen;

        /* S3-3: the rear ALS has no single data type to ask for, so it runs its own alias probe
         * (which knows when to stop) instead of one lookup with txnId = kind + 1. */
        if (kind == (UINT32)DaguSlpiSeeRearAls) {
            seeDiscoverRearAls(st);
            continue;
        }
        qmiLen = qcom_see_build_suid_qmi_req(gSeeQmi, sizeof(gSeeQmi), txnId,
                                             dagu_slpi_see_kind_name(kind), FALSE, TRUE, FALSE,
                                             TRUE);
        if (qmiLen <= 0) {
            LOG_WARN(TAG_SENSOR, SENSOR_SLPI, "see suid [%s]: encode rc=%d\n",
                     dagu_slpi_see_kind_name(kind), (int)qmiLen);
            continue;
        }
        if (seeSendQmi(st, DAGU_SLPI_SEE_PORT_SUID, gSeeQmi, (UINT32)qmiLen) == QcomGlinkOk) {
            st->seeReqSent++;
        } else {
            LOG_DEBUG(TAG_SENSOR, SENSOR_SLPI, "see suid [%s]: send busy\n",
                      dagu_slpi_see_kind_name(kind));
        }
        pump(DAGU_SLPI_SEE_QUERY_MS, false);
    }
    /* The tail wait is for the 768 (SUID_EVENT) and 769 (SUID_DONE) indications of the whole
     * request sequence -- one self test, six physical lookups and up to five rear-ALS aliases.
     * The registry is only "discovered" once they have landed. */
    pump(DAGU_SLPI_SEE_IND_WAIT_MS, false);

    return seeSuidCount(st);
}

/* ---------------------------------------------------------------------------------------------
 * The four steps the one-shot round and the resident stream share.
 *
 * They differ in exactly three ways, and each one is a parameter instead of a copy: the log
 * prefix ("see" / "slpi live"), the subscription rate (the one-shot round asks for 10 Hz
 * whatever the sensor, the stream uses the per-kind cadence `seeKindRate()`), and whether a
 * teardown also clears the channel flags and republishes the record. Everything else -- the
 * endpoint retry, the DEL_CLIENT order, the counter snapshot -- is the same code, which is what
 * makes "a fix to it cannot land in one caller" true.
 * ------------------------------------------------------------------------------------------- */

/* The SEE endpoint, out of the service directory and never out of a constant. One more
 * NEW_LOOKUP when the directory the earlier round recorded has no usable 400 entry but the link
 * is up (the registry may have announced itself after that round's snapshot).
 *
 * `live` selects the two caller-specific log shapes only; the record fields written are
 * identical. Returns 0 and both fields on a hit, DAGU_SLPI_SEE_NO_SERVICE otherwise. */
static INT32 seeResolveEndpoint(DaguSlpiProbeState *st, const CHAR8 *prefix, BOOL live)
{
    UINT32 node = 0u;
    UINT32 port = 0u;
    INT32 rc = dagu_slpi_find_service400(st, &node, &port);
    const BOOL linkUp = (live != FALSE) ? channelUp() : (st->glinkUp != 0u);

    if (rc != 0 && linkUp) {
        /* The directory the earlier round recorded may predate the registry's announcement;
         * one more NEW_LOOKUP answers whether it is really absent. */
        const UINT32 remote = (st->remoteNode != 0u) ? st->remoteNode : DAGU_SLPI_QRTR_LOCAL_NODE;
        LOG_INFO(TAG_SENSOR, SENSOR_SLPI, "%s: service %u not recorded yet, asking again\n",
                 prefix, DAGU_SLPI_QRTR_SERVICE_REG);
        sendNewLookup(remote, DAGU_SLPI_QRTR_SERVICE_REG);
        pump(DAGU_SLPI_QRTR_REPLY_MS, false);
        rc = dagu_slpi_find_service400(st, &node, &port);
    }
    if (rc != 0) {
        if (live != FALSE) {
            LOG_WARN(TAG_SENSOR, SENSOR_SLPI,
                     "%s: no SEE endpoint (glinkUp=%u saw400=%u services=%u)\n", prefix,
                     (unsigned)st->glinkUp,
                     (unsigned)((st->sawService400 != FALSE) ? 1u : 0u),
                     (unsigned)st->serviceCount);
        } else {
            LOG_WARN(TAG_SENSOR, SENSOR_SLPI,
                     "%s: service %u is not in the directory (%u entries): no SEE endpoint\n",
                     prefix, DAGU_SLPI_QRTR_SERVICE_REG, (unsigned)st->serviceCount);
        }
        return DAGU_SLPI_SEE_NO_SERVICE;
    }
    st->seeNode = node;
    st->seePort = port;
    if (live != FALSE) {
        LOG_INFO(TAG_SENSOR, SENSOR_SLPI, "%s: ep=%u:%u glinkUp=%u\n", prefix, (unsigned)node,
                 (unsigned)port, (unsigned)st->glinkUp);
    } else {
        LOG_INFO(TAG_SENSOR, SENSOR_SLPI, "%s: ep=%u:%u (service %u instance 1)\n", prefix,
                 (unsigned)node, (unsigned)port, DAGU_SLPI_QRTR_SERVICE_REG);
    }
    return 0;
}

/* Step B: one subscription per channel that answered a SUID, on its own client port.
 *
 * `live` picks the rate (seeKindRate()/seeKindRateName()) over the one-shot round's fixed 10 Hz;
 * everything else -- the transaction ids, the per-port mapping, the 120 ms flush between two
 * subscribes -- is shared. Returns how many channels were subscribed. */
static UINT32 seeSubscribeAll(DaguSlpiProbeState *st, const CHAR8 *prefix, BOOL live)
{
    UINT32 kind;
    UINT32 subscribed = 0u;

    for (kind = 0u; kind < DAGU_SLPI_SEE_KINDS; ++kind) {
        DaguSlpiSeeChannel *ch = &st->see[kind];
        QcomSeeSuid suid;
        const BOOL onchange = seeKindIsOnChange(kind);
        const UINT32 clientPort = DAGU_SLPI_SEE_PORT_CLIENT_BASE + kind;
        const UINT32 rate = (live != FALSE) ? seeKindRate(kind) : (UINT32)QCOM_SEE_RATE_10HZ;
        const CHAR8 *rateName =
            (live != FALSE) ? seeKindRateName(kind) : (onchange ? "on-change" : "10 Hz");
        INT32 qmiLen;

        if (ch->suidCount == 0u) continue;
        suid.low = ch->suidLow;
        suid.high = ch->suidHigh;
        qmiLen = seeBuildSubscribe(gSeeQmi, sizeof(gSeeQmi), (UINT16)(10u + kind), &suid,
                                   onchange, rate);
        if (qmiLen <= 0) {
            LOG_WARN(TAG_SENSOR, SENSOR_SLPI, "%s [%s]: subscribe encode rc=%d\n", prefix,
                     dagu_slpi_see_kind_name(kind), (int)qmiLen);
            continue;
        }
        if (seeSendQmi(st, clientPort, gSeeQmi, (UINT32)qmiLen) == QcomGlinkOk) {
            st->seeReqSent++;
            ch->subscribed = 1u;
            subscribed++;
            LOG_INFO(TAG_SENSOR, SENSOR_SLPI, "%s: %s subscribed on 0x%x (%s)\n", prefix,
                     dagu_slpi_see_kind_name(kind), (unsigned)clientPort, rateName);
        } else {
            LOG_DEBUG(TAG_SENSOR, SENSOR_SLPI, "%s [%s]: subscribe send busy\n", prefix,
                      dagu_slpi_see_kind_name(kind));
        }
        pump(120u, false);
    }
    return subscribed;
}

/* The counter snapshot both the streaming loop and the SEE rounds publish. The seven GLINK
 * fields are the whole transport story a `sensor.slpi` read is looked at for. */
static VOID seeSnapshotStats(DaguSlpiProbeState *st)
{
    QcomGlinkStats stats = {};

    glinkStats(&stats);
    st->glinkTxPackets = stats.tx_packets;
    st->glinkRxPackets = stats.rx_packets;
    st->glinkRxBytes = stats.rx_bytes;
    st->glinkDropped = stats.dropped;
    st->glinkIntentRefused = stats.intent_req_refused;
    st->glinkLastIntentReqSize = stats.last_intent_req_size;
    st->glinkUp = stats.up;
}

/* Drops every client this round opened, then the Step A port, with one short pump() after each
 * control frame so it is on the wire before the port can be reused.
 *
 * `live` is the stream's variant: it also clears each channel's `subscribed` flag (so a later
 * report cannot claim a subscription that no longer exists) and republishes the record once the
 * counters have been refreshed. The one-shot round leaves both alone -- seeLocked() does its
 * counter copy as its own step 5, and a completed round's channel flags are its evidence. */
static VOID seeTeardown(DaguSlpiProbeState *st, BOOL live)
{
    UINT32 kind;

    for (kind = 0u; kind < DAGU_SLPI_SEE_KINDS; ++kind) {
        if (st->see[kind].subscribed == 0u) continue;
        seeDelClient(st, DAGU_SLPI_SEE_PORT_CLIENT_BASE + kind);
        if (live != FALSE) st->see[kind].subscribed = 0u;
        pump(100u, false);
    }
    /* And only now the Step A port: it stayed open across the registry poll, the self test and
     * all six lookups (or the whole stream), which is what keeps qcsi from purging the session's
     * TX queue mid-round. One DEL_CLIENT here is the whole teardown libssc performs. */
    seeDelClient(st, DAGU_SLPI_SEE_PORT_SUID);
    pump(100u, false);
    if (live != FALSE) {
        seeSnapshotStats(st);
        gState = *st;
    }
}

/* The SEE round itself, on a live GLINK "IPCRTR" channel. `st` is the record being filled and
 * is also the one glinkReceive() writes through activeState(), so an answer that arrives inside
 * a pump() lands in the same place as one that arrives between two of them. */
__attribute__((noinline)) static INT32 seeLocked(DaguSlpiProbeState *st)
{
    INT32 rc;

    /* ---- 1. the SEE endpoint, out of the directory and never out of a constant ---- */
    rc = seeResolveEndpoint(st, "see", FALSE);
    if (rc != 0) return rc;

    /* ---- 2. Step A: libssc's client handshake, on ONE port that stays open ----------------
     *
     * The exchange is seeDiscoverSuids(), shared verbatim with the resident live stream: registry
     * poll -> "suid" self test -> the six physical lookups -> the 768/769 tail wait, all on one
     * still-open client port. Its answer -- how many of the six channels hold a SUID -- is the
     * only thing Step B needs from it, and a one-shot round always runs the registry poll. */
    (VOID)seeDiscoverSuids(st, TRUE);

    /* ---- 3. Step B: subscribe everything that answered, capture 2.5 s ---- */
    {
        const UINT32 subscribed = seeSubscribeAll(st, "see", FALSE);

        if (subscribed != 0u) {
            LOG_INFO(TAG_SENSOR, SENSOR_SLPI, "see: %u sensor(s) subscribed, capturing %u ms\n",
                     (unsigned)subscribed, (unsigned)DAGU_SLPI_SEE_COLLECT_MS);
            pump(DAGU_SLPI_SEE_COLLECT_MS, false);
        } else {
            LOG_WARN(TAG_SENSOR, SENSOR_SLPI, "see: nothing answered a SUID lookup\n");
        }
    }

    /* ---- 4. every subscription is dropped before the round returns ---- */
    seeTeardown(st, FALSE);

    /* ---- 5. the GLINK counters last, so they cover this whole round (A1/A2 included) ----
     * The engine's counters used to be read once before Step A, so a round that refused an
     * RX_INTENT_REQ still printed drop/iref as 0 and looked like a clean transport. */
    seeSnapshotStats(st);

    LOG_INFO(TAG_SENSOR, SENSOR_SLPI, "see done: resp=%u err=%u ind=%u ev=%u errEv=%u\n",
             (unsigned)st->seeRespRx, (unsigned)st->seeRespErr, (unsigned)st->seeIndRx,
             (unsigned)st->seeEventRx, (unsigned)st->seeErrorEvents);
    return 0;
}

/* One SEE round, whichever way it is entered: boot/re-observe if there is no live channel, then
 * the SEE steps. Shares gBusy with probeRun(), so a console-typed `see` can never race a
 * boot-time round, and publishes the record through gActiveState() for glinkReceive(). */
__attribute__((noinline)) INT32 seeRun(VOID)
{
    DaguSlpiProbeState *state = &gWorkState;
    const BOOL booted = __atomic_load_n(&gBooted, __ATOMIC_ACQUIRE) != 0u;
    INT32 rc;

    if (__atomic_exchange_n(&gBusy, 1u, __ATOMIC_ACQ_REL) != 0u) return DaguSlpiBusy;

    /* A reused record keeps S3-0's boot evidence (that is still true); only the SEE group is
     * cleared. A first-ever round starts from a zeroed record. */
    if (booted) {
        *state = gState;
    } else {
        dagu_slpi_state_init(state);
    }
    state->dryRun = FALSE;
    seeResetState(state);
    __atomic_store_n(&gActiveState, state, __ATOMIC_RELEASE);

    if (!booted || channelUp() == FALSE) {
        /* Cold boot, or the channel that was up went away: the S3-0 round is what brings the
         * transport back, and it also re-fills the service directory Step A reads. */
        LOG_INFO(TAG_SENSOR, SENSOR_SLPI, "see: %s, running the boot round first\n",
                 booted ? "glink is down" : "no boot yet");
        if (booted) resetObservation(state);
        rc = probeLocked(state);
    } else {
        LOG_INFO(TAG_SENSOR, SENSOR_SLPI, "see: reusing glink %s up=%u node=%u svc=%u\n",
                 DAGU_SLPI_GLINK_CHANNEL, (unsigned)state->glinkUp,
                 (unsigned)state->remoteNode, (unsigned)state->serviceCount);
        rc = 0;
    }
    if (rc == 0) rc = seeLocked(state);

    state->seeRan = TRUE;
    state->seeRc = rc;
    __atomic_store_n(&gActiveState, nullptr, __ATOMIC_RELEASE);
    gState = *state;
    __atomic_store_n(&gBusy, 0u, __ATOMIC_RELEASE);
    LOG_INFO(TAG_SENSOR, SENSOR_SLPI, "see round finished rc=%d\n", (int)rc);
    return rc;
}

/* ============================================================================================
 * S3-2 Wave 2: the resident live stream (`dagu_slpi_live_start`, `sensor.slpi live`)
 *
 * The rounds above are one-shot observers: they prove the transport, list the SUIDs, record
 * 2.5 s of samples and then delete every client they opened, because a stalled reader attached to
 * a 10 Hz subscription is how the SSC's RX FIFO fills up and the whole GLINK channel wedges. This
 * block is the other half of that rule: it is the *reader*, so it keeps its subscriptions for as
 * long as it runs, pumps the link on its own cadence, and forwards every delivered sample into
 * DaguSensorHub through the five `update_*_hw()` doors.
 *
 * Stack discipline (the 16 KiB XNU rule): on the kernel stack the 1,808-byte record alone was
 * enough to panic inside the PAS load (see gWorkState's comment), so the record and the four
 * published samples are file-scope .bss, and every helper here is noinline so the compiler cannot
 * merge them back into the thread. What is left in liveRun()'s own frame is one
 * DaguSlpiFastRpcStatus (~200 B, the snapshot dagu_slpi_fastrpc_get_status() fills) plus a handful
 * of scalars -- well inside what a kernel thread may carry, and never the record.
 *
 * No floating point, no allocation, no lock beyond the link gate: the same D-019 rules as the
 * rest of this file.
 * ============================================================================================ */

/* Refreshes the record's GLINK counters and publishes it as the record `sensor.slpi` reads.
 *
 * The snapshot pattern is the one probeRun()/seeRun() use (`gState = *state`, under gBusy): the
 * record being filled is gWorkState, gState is the published copy, so a console read during
 * streaming sees live counters and live readings instead of the boot round's numbers. Called once
 * a second, which is also the cadence the console's own summary line is read at. */
__attribute__((noinline)) static VOID slpiLiveSnapshot(DaguSlpiProbeState *state)
{
    seeSnapshotStats(state);
    gState = *state;
}

/* Drops every client this stream opened, then the Step A port, and refreshes the counters once
 * more. Runs on the live thread only, with gBusy held. Each DEL_CLIENT is followed by one short
 * pump() so the control frame is on the wire before the port can be reused -- the same order
 * seeLocked() tears down in. */
__attribute__((noinline)) static VOID slpiLiveTeardown(DaguSlpiProbeState *state)
{
    seeTeardown(state, TRUE);
}

/* The stream, on liveThread(). Four bounded waits (25 s engine, 3 s registry settle, 6 x 1.5 s
 * SUID rounds, then the loop), then teardown -- one exit path, so no latch can be left set. */
__attribute__((noinline)) static INT32 liveRun(VOID)
{
    DaguSlpiProbeState *state = &gWorkState;
    DaguSlpiFastRpcStatus fSt = {};
    BOOL locked = FALSE;
    BOOL serving = FALSE;
    BOOL ok = TRUE;
    UINT32 tries;
    UINT32 round;
    UINT32 kind;
    UINT32 subscribed = 0u;
    INT32 rc = DaguSlpiOk;

    /* 1. Nothing may be published before the first real sample: a zeroed record that still carried
     *    valid = TRUE would read as a genuine "0 g, no field" measurement. */
    memset(&gLiveMotionHw, 0, sizeof(gLiveMotionHw));
    memset(&gLiveAls, 0, sizeof(gLiveAls));
    memset(&gLiveRearAls, 0, sizeof(gLiveRearAls));
    memset(&gLiveMag, 0, sizeof(gLiveMag));

    /* 2. The engine's handshake is what creates the sensor PD; it also boots the SLPI when nothing
     *    has yet. DaguSlpiBusy is not an error -- an engine already serving is exactly the state
     *    this stream wants. */
    {
        const INT32 startRc = dagu_slpi_fastrpc_start();

        if (startRc != DaguSlpiOk && startRc != DaguSlpiBusy) {
            LOG_WARN(TAG_SENSOR, SENSOR_SLPI, "slpi live: fastrpc start rc=%d\n", (int)startRc);
            rc = startRc;
            ok = FALSE;
        }
    }

    /* 3. Wait for SERVING. FAILED/STOPPED end the wait at once: the engine will not move again
     *    without a new start, and 25 s of polling would only delay the log that says so. */
    for (tries = 0u; ok && tries < kLiveBootTries; ++tries) {
        if (liveStopping()) {
            rc = DaguSlpiOk;
            ok = FALSE;
            break;
        }
        if (dagu_slpi_fastrpc_get_status(&fSt) != DaguSlpiOk) {
            rc = DaguSlpiNoKernel;
            ok = FALSE;
            break;
        }
        if (fSt.stage == DAGU_SLPI_FASTRPC_STAGE_SERVING) {
            serving = TRUE;
            break;
        }
        if (fSt.stage == DAGU_SLPI_FASTRPC_STAGE_FAILED ||
            fSt.stage == DAGU_SLPI_FASTRPC_STAGE_STOPPED) {
            rc = (fSt.rc != 0) ? fSt.rc : DaguSlpiTimeout;
            ok = FALSE;
            break;
        }
        IOSleep(kLiveBootPollMs);
    }
    if (ok && !serving) {
        LOG_WARN(TAG_SENSOR, SENSOR_SLPI,
                 "slpi live: the engine never reached SERVING (stage=%u rc=%d)\n",
                 (unsigned)fSt.stage, (int)fSt.rc);
        rc = DaguSlpiTimeout;
        ok = FALSE;
    }
    if (ok) {
        LOG_INFO(TAG_SENSOR, SENSOR_SLPI, "slpi live: fastrpc serving after %u ms\n",
                 (unsigned)((tries + 1u) * kLiveBootPollMs));
    }

    /* 4. The settle window. The engine's write counter is sns_reg's own fwrite count, so "20
     *    writes" is the DSP telling us the registry is compiled -- a fact, unlike a sleep. */
    for (tries = 0u; ok && tries < kLiveSettleTries; ++tries) {
        if (liveStopping()) {
            rc = DaguSlpiOk;
            ok = FALSE;
            break;
        }
        if (dagu_slpi_fastrpc_get_status(&fSt) != DaguSlpiOk) {
            rc = DaguSlpiNoKernel;
            ok = FALSE;
            break;
        }
        if (fSt.writes >= kLiveSettleWrites) break;
        IOSleep(kLiveBootPollMs);
    }
    if (ok) {
        LOG_INFO(TAG_SENSOR, SENSOR_SLPI, "slpi live: registry settle %u ms (fwrites=%u)\n",
                 (unsigned)((tries + 1u) * kLiveBootPollMs), (unsigned)fSt.writes);
    }

    /* 5. The round latch. Held until teardown, so a console `sensor.slpi see` answers Busy instead
     *    of opening a second SEE session on the same client ports while this one is streaming. */
    if (ok) {
        for (tries = 0u; tries < kLiveBusyTries; ++tries) {
            if (__atomic_exchange_n(&gBusy, 1u, __ATOMIC_ACQ_REL) == 0u) {
                locked = TRUE;
                break;
            }
            IOSleep(kLiveBootPollMs);
        }
        if (!locked) {
            LOG_WARN(TAG_SENSOR, SENSOR_SLPI,
                     "slpi live: another round holds the SLPI, giving up\n");
            rc = DaguSlpiBusy;
            ok = FALSE;
        }
    }

    /* 6. The recorded transport, then the endpoint. The FastRPC boot ran the S3-0 round, so the
     *    service directory is gState's; the (node, port) pair is looked up out of it, never a
     *    constant (9:11 happens to be this board's, and a second board will publish others). */
    if (ok) {
        *state = gState;
        state->dryRun = FALSE;
        seeResetState(state);
        /* The console's whole SEE block (`see ep=... req=... ind=...` plus one line per channel
         * with its `n=` sample count and last vector) is gated on `seeRan`, and for reporting
         * purposes this stream *is* a SEE round: those counters are its own, refreshed once a
         * second by slpiLiveSnapshot(). Without the flag a running stream would print nothing but
         * the hub's `live=1`, and the requirement that `sensor.slpi` show incrementing counts
         * would be invisible. `seeRc` stays 0 on purpose: the stream's failures are its WARN lines,
         * not a round's result code. */
        state->seeRan = TRUE;
        state->seeRc = DaguSlpiOk;
        __atomic_store_n(&gActiveState, state, __ATOMIC_RELEASE);

        if (state->glinkUp == 0u && channelUp() == FALSE) {
            LOG_WARN(TAG_SENSOR, SENSOR_SLPI, "slpi live: glink %s is not up\n",
                     DAGU_SLPI_GLINK_CHANNEL);
            rc = DaguSlpiNoGlink;
            ok = FALSE;
        }
        if (ok) {
            rc = seeResolveEndpoint(state, "slpi live", TRUE);
            if (rc != 0) ok = FALSE;
        }
    }

    /* 6b. The SUID sweep: the same Step A the one-shot round runs, up to six times 1.5 s apart,
     *     until at least one of the six physical kinds answers. A registry that has just been
     *     compiled can still be empty for the first attempt, which is why this retries at all.
     *     The retry wait polls at the streaming cadence and honours the stop predicate, so `stop`
     *     during a sweep leaves within one 20 ms step instead of a whole 1.5 s wait. */
    for (round = 0u; ok && round < kLiveSuidRounds; ++round) {
        const UINT32 found = seeDiscoverSuids(state, (round == 0u) ? TRUE : FALSE);

        if (found != 0u) {
            LOG_INFO(TAG_SENSOR, SENSOR_SLPI, "slpi live: %u of %u sensor kinds answered\n",
                     (unsigned)found, (unsigned)DAGU_SLPI_SEE_KINDS);
            break;
        }
        if (liveStopping()) {
            rc = DaguSlpiOk;
            ok = FALSE;
            break;
        }
        if ((round + 1u) < kLiveSuidRounds) {
            LOG_INFO(TAG_SENSOR, SENSOR_SLPI,
                     "slpi live: no SUID yet (attempt %u/%u), retrying\n",
                     (unsigned)(round + 1u), (unsigned)kLiveSuidRounds);
            pump(kLiveSuidRetryMs, false, kLivePollStepMs, liveStopping);
        }
    }
    if (ok && seeSuidCount(state) == 0u) {
        LOG_WARN(TAG_SENSOR, SENSOR_SLPI, "slpi live: no SUID answered (%u attempts)\n",
                 (unsigned)kLiveSuidRounds);
        rc = DAGU_SLPI_SEE_NO_SERVICE;
        ok = FALSE;
    }

    /* 7. One subscription per discovered kind, on its own client port, at the rate its data
     *    deserves (see seeKindRate). A send that the link refuses leaves that channel
     *    unsubscribed rather than failing the stream: the other sensors are still worth having. */
    if (ok) subscribed = seeSubscribeAll(state, "slpi live", TRUE);

    /* 8. Streaming. Everything the samples need happens inside pump(): qcom_glink_poll() ->
     *    glinkReceive() -> seeHandleQmi() -> seeHandleSensorEvent() -> seeLiveForwardSample() ->
     *    the hub. This loop only keeps the link serviced, watches the link's health and keeps the
     *    record fresh.
     *
     *    Wave 2: 20 ms per iteration instead of 40 ms of pump() plus a 5 ms step inside it, and a
     *    watchdog on every 1-second snapshot. `lastRxPackets`/`lastSamples` are this loop's only
     *    carried state; a link that stops delivering while accel/gyro/mag are all subscribed (the
     *    three continuous channels) for kLiveStallRounds rounds is dead, and the stream ends with
     *    a recorded reason instead of pumping a wedged FIFO for the rest of the boot. */
    if (ok && subscribed != 0u) {
        UINT32 lastRxPackets = 0u;
        UINT32 lastSamples = 0u;
        UINT32 stallRounds = 0u;

        LOG_INFO(TAG_SENSOR, SENSOR_SLPI,
                 "slpi live: streaming %u sensor(s) into DaguSensorHub\n", (unsigned)subscribed);
        __atomic_store_n(&gLiveStreaming, 1u, __ATOMIC_RELEASE);
        for (round = 1u;; ++round) {
            if (liveStopping()) break;
            pump(kLivePumpMs, false, kLivePollStepMs, liveStopping);
            if ((round % kLiveSnapshotEvery) != 0u) continue;

            /* 8a. The SMP2P FATAL bit first: the SSC telling us it died is the one answer that
             *     must not wait for a stall timeout. */
            {
                UINT32 bits = 0u;

                if (smp2pSlaveBits(state, &bits) && (bits & DAGU_SLPI_SMP2P_BIT_FATAL) != 0u) {
                    (VOID)readCrashReason(state);
                    LOG_ERROR(TAG_SENSOR, SENSOR_SLPI,
                              "slpi live: FATAL bits=0x%x crash=%s\n", (unsigned)bits,
                              state->crashReason);
                    state->rc = DaguSlpiNoSmp2p;
                    slpiLiveSnapshot(state);
                    rc = DaguSlpiNoSmp2p;
                    ok = FALSE;
                    break;
                }
            }

            /* 8b. Link health and stall. `channelUp() == FALSE` is fatal at once (the remote
             *     closed the channel); otherwise a stream whose three continuous channels are
             *     subscribed and which has neither received a packet nor produced a sample for
             *     kLiveStallRounds seconds is stalled. Both paths record the crash text, because
             *     "the link died and here is why" is the whole difference between a diagnosable
             *     reset and a silent zombie. */
            {
                QcomGlinkStats stats = {};
                UINT32 bits = 0u;
                UINT32 totalSamples = 0u;
                BOOL stalled;

                for (kind = 0u; kind < DAGU_SLPI_SEE_KINDS; ++kind) {
                    totalSamples += state->see[kind].sampleCount;
                }
                glinkStats(&stats);
                stalled = (channelUp() == FALSE) ? TRUE : FALSE;
                if (stalled == FALSE && state->see[DaguSlpiSeeAccel].subscribed != 0u &&
                    state->see[DaguSlpiSeeGyro].subscribed != 0u &&
                    state->see[DaguSlpiSeeMag].subscribed != 0u) {
                    if (stats.rx_packets == lastRxPackets && totalSamples == lastSamples) {
                        stallRounds++;
                        if (stallRounds >= kLiveStallRounds) stalled = TRUE;
                    } else {
                        stallRounds = 0u;
                    }
                }
                if (stalled) {
                    (VOID)smp2pSlaveBits(state, &bits);
                    (VOID)readCrashReason(state);
                    LOG_ERROR(TAG_SENSOR, SENSOR_SLPI,
                              "slpi live: link stalled (up=%u rx=%u samples=%u bits=0x%x"
                              " crash=%s)\n",
                              (unsigned)channelUp(), (unsigned)stats.rx_packets,
                              (unsigned)totalSamples, (unsigned)bits, state->crashReason);
                    state->rc = DaguSlpiTimeout;
                    slpiLiveSnapshot(state);
                    rc = DaguSlpiTimeout;
                    ok = FALSE;
                    break;
                }
                lastRxPackets = stats.rx_packets;
                lastSamples = totalSamples;
            }

            slpiLiveSnapshot(state);
        }
        __atomic_store_n(&gLiveStreaming, 0u, __ATOMIC_RELEASE);
        /* A stop request is not a failure: only the watchdog's rc survives this line. */
        if (ok) rc = DaguSlpiOk;
    } else if (ok) {
        LOG_WARN(TAG_SENSOR, SENSOR_SLPI, "slpi live: nothing could be subscribed\n");
        rc = DAGU_SLPI_SEE_NO_SERVICE;
        ok = FALSE;
    }

    /* 9. Teardown, once, whatever the reason. gBusy is released here and nowhere else, so a stream
     *    that fails at any step still hands the round latch back (a stuck latch would make every
     *    later `sensor.slpi run|see|live` answer Busy for the rest of the boot). */
    if (locked) {
        slpiLiveTeardown(state);
        __atomic_store_n(&gActiveState, nullptr, __ATOMIC_RELEASE);
        __atomic_store_n(&gBusy, 0u, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&gLiveStreaming, 0u, __ATOMIC_RELEASE);
    LOG_INFO(TAG_SENSOR, SENSOR_SLPI, "slpi live: stopped\n");
    /* The very last store: until this line the stream still exists (see
     * dagu_slpi_live_running()), and after it the latch is free for a later start. */
    __atomic_store_n(&gLiveState, DAGU_SLPI_LIVE_IDLE, __ATOMIC_RELEASE);
    return rc;
}

/* The live stream's thread entry. noinline for the same 16 KiB reason as probeThread(): the
 * record stays in .bss and the stream's own frame is a few hundred bytes, so this entry adds
 * nothing but the thread-terminate tail. */
__attribute__((noinline)) VOID liveThread(VOID *arg, wait_result_t waitResult)
{
    (VOID)arg;
    (VOID)waitResult;
    (VOID)liveRun();
    thread_terminate(current_thread());
}

} /* namespace dagu_slpi_internal */

#endif /* DAGU_SLPI_KERNEL */

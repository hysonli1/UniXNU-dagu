// SPDX-License-Identifier: BSD-2-Clause-Patent
/* DaguUsbMux.cpp -- pure codec + TCP state machine for the dagu usbmux channel.
 * See DaguUsbMux.h for the wire formats, the intentional simplifications and the
 * kernel-integration contract.  No IOKit, no USB, no sockets, no logging, no globals.
 */
#include "DaguUsbMux.h"

#include <string.h>

/* ------------------------------------------------------------------------- */
/* frame header                                                              */
/* ------------------------------------------------------------------------- */

static BOOL daguMuxProtoKnown(UINT32 proto)
{
    return proto == DAGU_MUX_PROTO_VERSION || proto == DAGU_MUX_PROTO_PLIST ||
           proto == DAGU_MUX_PROTO_TCP;
}

DaguMuxStatus dagu_mux_parse_header(const UINT8 *buf, UINTN len, DaguMuxHeader *out)
{
    UINT32 proto;
    UINT32 length;
    UINT32 magic;

    if (buf == 0 || out == 0) {
        return DaguMuxBadHeader;
    }
    if (len < DAGU_MUX_V1_HDR_LEN) {
        return DaguMuxNeedMore;
    }
    proto = daguBe32(buf);
    length = daguBe32(buf + 4);
    if (!daguMuxProtoKnown(proto)) {
        return DaguMuxBadProto;
    }
    if (length < DAGU_MUX_V1_HDR_LEN || length > DAGU_MUX_MAX_FRAME) {
        return DaguMuxBadLength;
    }

    out->proto = (UINT8)proto;
    out->length = length;
    out->magic = 0;
    out->txSeq = 0;
    out->rxSeq = 0;

    /* A v2 frame always declares at least its own 16-byte header, so the magic can never
     * be confused with a valid v2 length.  A truncated v2 header simply reports NeedMore
     * and is re-classified when the remaining bytes arrive. */
    if (len >= DAGU_MUX_V2_HDR_LEN && length >= DAGU_MUX_V2_HDR_LEN) {
        magic = daguBe32(buf + 8);
        /* Either value classifies as a v2 frame: the host writes 0xFEEDFACE, Apple's device-side
         * mux writes 0xFACEFACE, and neither side validates it on receive. */
        if (magic == DAGU_MUX_MAGIC || magic == DAGU_MUX_MAGIC_TX) {
            out->version = 2;
            out->headerLen = DAGU_MUX_V2_HDR_LEN;
            out->magic = magic;
            out->txSeq = daguBe16(buf + 12);
            out->rxSeq = daguBe16(buf + 14);
            if (len < length) {
                return DaguMuxNeedMore;
            }
            return DaguMuxOk;
        }
    }

    out->version = 1;
    out->headerLen = DAGU_MUX_V1_HDR_LEN;
    if (len < length) {
        return DaguMuxNeedMore;
    }
    return DaguMuxOk;
}

DaguMuxStatus dagu_mux_build_header(UINT8 *out, UINTN cap, UINT8 version, UINT8 proto,
                                    UINT32 length, UINT16 txSeq, UINT16 rxSeq, UINTN *outLen)
{
    UINTN headerLen;

    if (out == 0 || outLen == 0) {
        return DaguMuxBadHeader;
    }
    if (!daguMuxProtoKnown(proto)) {
        return DaguMuxBadProto;
    }
    if (version != 1 && version != 2) {
        return DaguMuxBadHeader;
    }
    /* The version-negotiation frame is sent before a version is agreed and therefore
     * always uses the 8-byte form, even when we are asked to build it as "v2". */
    headerLen = (version == 2 && proto != DAGU_MUX_PROTO_VERSION) ? DAGU_MUX_V2_HDR_LEN
                                                                  : DAGU_MUX_V1_HDR_LEN;
    if (length < headerLen || length > DAGU_MUX_MAX_FRAME) {
        return DaguMuxBadLength;
    }
    if (cap < headerLen) {
        return DaguMuxNoSpace;
    }

    daguBe32Put(out + 0, (UINT32)proto);
    daguBe32Put(out + 4, length);
    if (headerLen == DAGU_MUX_V2_HDR_LEN) {
        daguBe32Put(out + 8, DAGU_MUX_MAGIC_TX);
        daguBe16Put(out + 12, txSeq);
        daguBe16Put(out + 14, rxSeq);
    }
    *outLen = headerLen;
    return DaguMuxOk;
}

/* ------------------------------------------------------------------------- */
/* version negotiation                                                       */
/* ------------------------------------------------------------------------- */

VOID dagu_mux_build_version(UINT32 version, UINT8 out[DAGU_MUX_VERSION_FRAME_LEN])
{
    if (out == 0) {
        return;
    }
    daguBe32Put(out + 0, (UINT32)DAGU_MUX_PROTO_VERSION);
    daguBe32Put(out + 4, (UINT32)DAGU_MUX_VERSION_FRAME_LEN);
    daguBe32Put(out + 8, version);
    daguBe32Put(out + 12, (UINT32)DAGU_MUX_VERSION_FEATURES);
    daguBe32Put(out + 16, 0u);
}

DaguMuxStatus dagu_mux_parse_version(const UINT8 *buf, UINTN len, DaguMuxVersion *out)
{
    if (buf == 0 || out == 0) {
        return DaguMuxBadHeader;
    }
    if (len < DAGU_MUX_VERSION_FRAME_LEN) {
        return DaguMuxNeedMore;
    }
    if (daguBe32(buf + 0) != (UINT32)DAGU_MUX_PROTO_VERSION ||
        daguBe32(buf + 4) != (UINT32)DAGU_MUX_VERSION_FRAME_LEN) {
        return DaguMuxBadHeader;
    }
    out->proto = (UINT8)DAGU_MUX_PROTO_VERSION;
    out->length = (UINT32)DAGU_MUX_VERSION_FRAME_LEN;
    out->version = daguBe32(buf + 8);
    out->features = daguBe32(buf + 12);
    out->reserved = daguBe32(buf + 16);
    return DaguMuxOk;
}

/* ------------------------------------------------------------------------- */
/* TCP segments                                                              */
/* ------------------------------------------------------------------------- */

DaguMuxStatus dagu_tcp_parse(const UINT8 *buf, UINTN len, DaguTcpSegment *out)
{
    UINT8 dataOff;

    if (buf == 0 || out == 0) {
        return DaguMuxBadHeader;
    }
    if (len < DAGU_TCP_HDR_LEN) {
        return DaguMuxNeedMore;
    }
    dataOff = (UINT8)((buf[12] >> 4) & 0x0Fu);
    if (dataOff < 5u) {
        return DaguMuxBadHeader;
    }
    /* Options are never negotiated (the captured SYN is doff 5).  Rejecting doff > 5 is
     * what makes "20 + payload == len" hold for every accepted segment. */
    if (dataOff != 5u) {
        return DaguMuxBadLength;
    }

    out->sport = daguBe16(buf + 0);
    out->dport = daguBe16(buf + 2);
    out->seq = daguBe32(buf + 4);
    out->ack = daguBe32(buf + 8);
    out->dataOff = dataOff;
    out->flags = buf[13];
    out->window = daguBe16(buf + 14);
    out->checksum = daguBe16(buf + 16);
    out->urgent = daguBe16(buf + 18);
    out->payload = buf + DAGU_TCP_HDR_LEN;
    out->payloadLen = len - DAGU_TCP_HDR_LEN;
    /* A SYN consumes exactly one sequence number and Apple's usbmuxd sends it empty; data on
     * it would desynchronise both sides, so it is rejected rather than silently dropped. */
    if ((out->flags & DAGU_TCP_SYN) != 0u && out->payloadLen != 0u) {
        return DaguMuxBadLength;
    }
    return DaguMuxOk;
}

UINTN dagu_tcp_build(UINT8 *out, UINTN cap, UINT16 sport, UINT16 dport, UINT32 seq, UINT32 ack,
                     UINT8 flags, UINT16 window, const UINT8 *payload, UINTN payloadLen)
{
    UINTN total;

    if (out == 0) {
        return 0;
    }
    if ((UINT8)(flags & (UINT8)~DAGU_TCP_FLAG_MASK) != 0u) {
        return 0;
    }
    /* A SYN (with or without ACK) must not carry data: the sequence it consumes is one
     * byte and the host's parser keys on that. */
    if ((flags & DAGU_TCP_SYN) != 0u && payloadLen != 0u) {
        return 0;
    }
    if (payloadLen > 0u && payload == 0) {
        return 0;
    }
    if (payloadLen > cap || cap - payloadLen < DAGU_TCP_HDR_LEN) {
        return 0;
    }
    total = DAGU_TCP_HDR_LEN + payloadLen;

    daguBe16Put(out + 0, sport);
    daguBe16Put(out + 2, dport);
    daguBe32Put(out + 4, seq);
    daguBe32Put(out + 8, ack);
    out[12] = 0x50u; /* doff 5, no options */
    out[13] = flags;
    daguBe16Put(out + 14, window);
    daguBe16Put(out + 16, 0u); /* checksum: measured not validated by the host */
    daguBe16Put(out + 18, 0u);
    if (payloadLen > 0u) {
        memcpy(out + DAGU_TCP_HDR_LEN, payload, payloadLen);
    }
    return total;
}

static UINT32 daguTcpSum(const UINT8 *seg, UINTN len)
{
    UINT32 sum = 0;
    UINTN i;

    for (i = 0; i < len; ++i) {
        if (i == DAGU_TCP_CSUM_OFF || i == DAGU_TCP_CSUM_OFF + 1u) {
            continue; /* the field itself always reads as zero */
        }
        if ((i & 1u) == 0u) {
            sum += (UINT32)seg[i] << 8;
        } else {
            sum += (UINT32)seg[i];
        }
    }
    return sum;
}

static UINT32 daguTcpFold(UINT32 sum)
{
    while ((sum >> 16) != 0u) {
        sum = (sum & 0xFFFFu) + (sum >> 16);
    }
    return sum;
}

UINT16 dagu_tcp_checksum(const UINT8 *seg, UINTN len)
{
    if (seg == 0) {
        return 0;
    }
    return (UINT16)(~daguTcpFold(daguTcpSum(seg, len)));
}

UINT16 dagu_tcp_checksum_pseudo(UINT32 saddr, UINT32 daddr, const UINT8 *seg, UINTN len)
{
    UINT32 sum;

    if (seg == 0) {
        return 0;
    }
    sum = daguTcpSum(seg, len);
    sum += (saddr >> 16) + (saddr & 0xFFFFu);
    sum += (daddr >> 16) + (daddr & 0xFFFFu);
    sum += (UINT32)DAGU_MUX_PROTO_TCP;
    sum += (UINT32)(len & 0xFFFFu);
    return (UINT16)(~daguTcpFold(sum));
}

/* ------------------------------------------------------------------------- */
/* device-side TCP state machine                                             */
/* ------------------------------------------------------------------------- */

static VOID daguMuxStepInit(DaguMuxStep *out)
{
    UINT32 i;

    out->nextState = DaguMuxClosed;
    out->local.kind = DaguMuxActNone;
    out->local.port = 0;
    out->local.data = 0;
    out->local.len = 0;
    out->outCount = 0;
    for (i = 0; i < 2u; ++i) {
        out->out[i].flags = 0;
        out->out[i].seq = 0;
        out->out[i].ack = 0;
        out->out[i].payload = 0;
        out->out[i].payloadLen = 0;
    }
}

VOID dagu_mux_step_clear(DaguMuxStep *out)
{
    if (out != 0) {
        daguMuxStepInit(out);
    }
}

static BOOL daguMuxStepAdd(DaguMuxStep *out, UINT8 flags, UINT32 seq, UINT32 ack,
                           const UINT8 *payload, UINTN payloadLen)
{
    DaguMuxOutSegment *seg;

    if (out->outCount >= 2u) {
        return false;
    }
    seg = &out->out[out->outCount];
    seg->flags = flags;
    seg->seq = seq;
    seg->ack = ack;
    seg->payload = payload;
    seg->payloadLen = payloadLen;
    out->outCount++;
    return true;
}

static VOID daguMuxStepSynAck(DaguMuxSession *s, DaguMuxStep *out)
{
    (VOID)daguMuxStepAdd(out, (UINT8)(DAGU_TCP_SYN | DAGU_TCP_ACK), s->ourIsn, s->hostSeq, 0, 0);
}

/* Shared ESTABLISHED/FIN_WAIT input handling.  `deliver` is false once the local socket
 * has been closed (FIN_WAIT): the bytes are still acknowledged so the host can finish,
 * but there is no local reader left to receive them. */
static VOID daguMuxEstablishedInput(DaguMuxSession *s, const DaguTcpSegment *seg, BOOL deliver,
                                    DaguMuxStep *out)
{
    UINT32 seq = seg->seq;
    UINT32 plen = (UINT32)seg->payloadLen;

    if ((seg->flags & DAGU_TCP_FIN) != 0u) {
        if (seq != s->hostSeq) {
            /* Out-of-order or duplicate FIN: drop it, re-acknowledge what we do expect. */
            (VOID)daguMuxStepAdd(out, DAGU_TCP_ACK, s->ourSeq, s->hostSeq, 0, 0);
            return;
        }
        if (plen > 0u) {
            /* A FIN may carry data, but the local socket is closing: the bytes are only
             * acknowledged (this step reports a single local action and CLOSE wins). */
            s->hostSeq = s->hostSeq + plen;
        }
        s->hostSeq = s->hostSeq + 1u; /* FIN consumes one sequence number */
        /* The task asks for "answer ACK -> LAST_ACK"; LAST_ACK only makes sense if we
         * also close our half, so the answer is FIN|ACK and the host's final ACK (which
         * LAST_ACK waits for) acknowledges our FIN. */
        (VOID)daguMuxStepAdd(out, (UINT8)(DAGU_TCP_FIN | DAGU_TCP_ACK), s->ourSeq, s->hostSeq, 0,
                             0);
        s->ourSeq = s->ourSeq + 1u;
        out->local.kind = DaguMuxActClose;
        s->state = DaguMuxLastAck;
        return;
    }

    if (plen > 0u) {
        if (seq != s->hostSeq) {
            /* Duplicate or out-of-order data: intentional simplification, no reassembly
             * queue -- drop the payload and repeat the ACK we already owe. */
            (VOID)daguMuxStepAdd(out, DAGU_TCP_ACK, s->ourSeq, s->hostSeq, 0, 0);
            return;
        }
        if (deliver) {
            out->local.kind = DaguMuxActSend;
            out->local.data = seg->payload;
            out->local.len = seg->payloadLen;
        }
        s->hostSeq = s->hostSeq + plen;
        (VOID)daguMuxStepAdd(out, DAGU_TCP_ACK, s->ourSeq, s->hostSeq, 0, 0);
        return;
    }

    /* Pure ACK: only the expected sequence is meaningful; stale ones are dropped. */
    (VOID)seq;
}

VOID dagu_mux_tcp_input(DaguMuxSession *s, const DaguTcpSegment *seg, DaguMuxStep *out)
{
    UINT32 seq;

    if (s == 0 || seg == 0 || out == 0) {
        return;
    }
    daguMuxStepInit(out);
    seq = seg->seq;

    /* A RST tears the connection down from any live state and is harmless once closed. */
    if ((seg->flags & DAGU_TCP_RST) != 0u) {
        if (s->state != DaguMuxClosed && s->state != DaguMuxReset) {
            out->local.kind = DaguMuxActClose;
            s->state = DaguMuxReset;
        }
        out->nextState = s->state;
        return;
    }

    switch (s->state) {
    case DaguMuxClosed:
        if ((seg->flags & DAGU_TCP_SYN) != 0u && (seg->flags & DAGU_TCP_ACK) == 0u) {
            s->hostPort = seg->sport;
            s->localPort = seg->dport;
            s->hostIsn = seq;
            s->hostSeq = seq + 1u;
            s->ourIsn = DAGU_MUX_INITIAL_SEQ;
            s->ourSeq = DAGU_MUX_INITIAL_SEQ + 1u;
            s->localReady = false;
            s->hostAcked = false;
            out->local.kind = DaguMuxActConnect;
            out->local.port = seg->dport;
            daguMuxStepSynAck(s, out);
            s->state = DaguMuxSynRcvd;
        }
        /* Anything else in CLOSED is a stray segment (no session): drop silently. */
        break;

    case DaguMuxConnecting:
        /* The SYN was admitted by dagu_mux_tcp_connect_defer() and the answer is still held back
         * while the local connect(2) is retried.  A retransmitted SYN only records the newest
         * sequence -- the SYN-ACK that eventually goes out has to acknowledge that one -- and it
         * never produces a segment, a second session or a second CONNECT.  Anything else
         * (ACK/data/FIN) cannot legitimately exist before the answer; it is dropped rather than
         * answered, because a RST here is exactly what made the host give up on the link. */
        if ((seg->flags & DAGU_TCP_SYN) != 0u && (seg->flags & DAGU_TCP_ACK) == 0u) {
            s->hostIsn = seq;
            s->hostSeq = seq + 1u;
        }
        break;

    case DaguMuxSynRcvd:
        if ((seg->flags & DAGU_TCP_SYN) != 0u && (seg->flags & DAGU_TCP_ACK) == 0u) {
            /* Retransmitted SYN: repeat SYN-ACK, but never issue a second CONNECT. */
            daguMuxStepSynAck(s, out);
        } else if ((seg->flags & DAGU_TCP_ACK) != 0u) {
            if (seg->ack == s->ourSeq) {
                s->hostAcked = true;
                /* The host acknowledging our SYN-ACK completes the handshake (RFC 793), so the
                 * wire side is ESTABLISHED from this segment on.  It must not wait for the local
                 * loopback connect(2): that connect is still in progress on this link most of the
                 * time, and gating here left the host's first data segment -- which normally rides
                 * on this very ACK -- both unacknowledged and undelivered, so the host retransmitted
                 * it forever while the SYN-ACK deadline killed the session underneath it.
                 * Whether the local socket is ready is the caller's business, not the wire's: the
                 * ACK below is emitted unconditionally, and CALLER holds any bytes it cannot
                 * deliver yet. */
                s->state = DaguMuxEstablished;
                daguMuxEstablishedInput(s, seg, true, out);
            } else {
                /* Stale/bogus ACK: repeat SYN-ACK so the host can re-synchronise. */
                daguMuxStepSynAck(s, out);
            }
        }
        break;

    case DaguMuxEstablished:
        daguMuxEstablishedInput(s, seg, true, out);
        break;

    case DaguMuxFinWait:
        daguMuxEstablishedInput(s, seg, false, out);
        break;

    case DaguMuxLastAck:
        if ((seg->flags & DAGU_TCP_FIN) != 0u) {
            /* Retransmitted FIN: acknowledge it again (and our FIN stays outstanding). */
            (VOID)daguMuxStepAdd(out, DAGU_TCP_ACK, s->ourSeq, s->hostSeq, 0, 0);
        } else if ((seg->flags & DAGU_TCP_ACK) != 0u && seq == s->hostSeq &&
                   seg->ack == s->ourSeq) {
            s->state = DaguMuxClosed;
        }
        break;

    case DaguMuxReset:
    default:
        /* RESET is terminal: nothing is answered, the kernel frees the session. */
        break;
    }

    out->nextState = s->state;
}

BOOL dagu_mux_tcp_connect_defer(DaguMuxSession *s, const DaguTcpSegment *seg, DaguMuxStep *out)
{
    if (s == 0 || seg == 0 || out == 0) {
        return false;
    }
    /* Only a bare SYN into CLOSED is admitted here; a session that already exists is fed through
     * dagu_mux_tcp_input(), which knows how to treat a retransmitted SYN in every live state. */
    if ((seg->flags & DAGU_TCP_SYN) == 0u || (seg->flags & DAGU_TCP_ACK) != 0u) {
        return false;
    }
    if (s->state != DaguMuxClosed) {
        return false;
    }
    daguMuxStepInit(out);
    s->hostPort = seg->sport;
    s->localPort = seg->dport;
    s->hostIsn = seg->seq;
    s->hostSeq = seg->seq + 1u;
    s->ourIsn = DAGU_MUX_INITIAL_SEQ;
    s->ourSeq = DAGU_MUX_INITIAL_SEQ + 1u;
    s->localReady = false;
    s->hostAcked = false;
    s->state = DaguMuxConnecting;
    out->local.kind = DaguMuxActConnect;
    out->local.port = seg->dport;
    out->nextState = s->state;
    return true;
}

BOOL dagu_mux_tcp_local_ready(DaguMuxSession *s, DaguMuxStep *out)
{
    BOOL changed = false;

    if (s == 0 || out == 0) {
        return false;
    }
    daguMuxStepInit(out);
    s->localReady = true;
    if (s->state == DaguMuxConnecting) {
        /* The answer the SYN was admitted without: acknowledge the newest host sequence and open
         * the handshake.  From here the flow is the ordinary SYN_RCVD one. */
        daguMuxStepSynAck(s, out);
        s->state = DaguMuxSynRcvd;
        changed = true;
    } else if (s->state == DaguMuxSynRcvd && s->hostAcked) {
        s->state = DaguMuxEstablished;
        changed = true;
    }
    out->nextState = s->state;
    return changed;
}

BOOL dagu_mux_tcp_local_failed(DaguMuxSession *s, DaguMuxStep *out)
{
    if (s == 0 || out == 0) {
        return false;
    }
    daguMuxStepInit(out);
    if (s->state == DaguMuxClosed || s->state == DaguMuxReset) {
        out->nextState = s->state;
        return false;
    }
    /* connect(2) failed -- or a CONNECTING wait used up its retries: tell the host and stop.
     * There is no socket left to close. */
    (VOID)daguMuxStepAdd(out, (UINT8)(DAGU_TCP_RST | DAGU_TCP_ACK), s->ourSeq, s->hostSeq, 0, 0);
    s->state = DaguMuxReset;
    out->nextState = s->state;
    return true;
}

BOOL dagu_mux_tcp_local_data(DaguMuxSession *s, const UINT8 *data, UINTN len, DaguMuxStep *out)
{
    if (s == 0 || out == 0) {
        return false;
    }
    daguMuxStepInit(out);
    out->nextState = s->state;
    if (s->state != DaguMuxEstablished || data == 0 || len == 0u || len > 0xFFFFu) {
        return false;
    }
    /* Apple's device-side mux sends data on a plain ACK (0x10), never PSH|ACK: the host's stack
     * already reads whatever arrives, and 0x18 is not what it expects from a device. */
    (VOID)daguMuxStepAdd(out, DAGU_TCP_ACK, s->ourSeq, s->hostSeq, data, len);
    s->ourSeq = s->ourSeq + (UINT32)len;
    return true;
}

BOOL dagu_mux_tcp_local_close(DaguMuxSession *s, DaguMuxStep *out)
{
    if (s == 0 || out == 0) {
        return false;
    }
    daguMuxStepInit(out);
    out->nextState = s->state;
    if (s->state != DaguMuxEstablished) {
        return false;
    }
    (VOID)daguMuxStepAdd(out, (UINT8)(DAGU_TCP_FIN | DAGU_TCP_ACK), s->ourSeq, s->hostSeq, 0, 0);
    s->ourSeq = s->ourSeq + 1u;
    s->state = DaguMuxFinWait;
    out->nextState = s->state;
    return true;
}

/* ------------------------------------------------------------------------- */
/* session table                                                             */
/* ------------------------------------------------------------------------- */

VOID dagu_mux_table_init(DaguMuxSessionTable *t)
{
    UINT32 i;

    if (t == 0) {
        return;
    }
    memset(t, 0, sizeof(*t));
    for (i = 0; i < DAGU_MUX_MAX_SESSIONS; ++i) {
        t->sessions[i].state = DaguMuxClosed;
    }
}

DaguMuxSession *dagu_mux_session_alloc(DaguMuxSessionTable *t, UINT16 hostPort,
                                       UINT16 localPort)
{
    UINT32 i;

    if (t == 0) {
        return 0;
    }
    for (i = 0; i < DAGU_MUX_MAX_SESSIONS; ++i) {
        if (t->used[i] == 0u) {
            DaguMuxSession *s = &t->sessions[i];
            memset(s, 0, sizeof(*s));
            s->state = DaguMuxClosed;
            s->hostPort = hostPort;
            s->localPort = localPort;
            t->used[i] = 1u;
            return s;
        }
    }
    return 0;
}

VOID dagu_mux_session_free(DaguMuxSessionTable *t, DaguMuxSession *s)
{
    UINT32 i;

    if (t == 0 || s == 0) {
        return;
    }
    for (i = 0; i < DAGU_MUX_MAX_SESSIONS; ++i) {
        if (&t->sessions[i] == s) {
            memset(s, 0, sizeof(*s));
            s->state = DaguMuxClosed;
            t->used[i] = 0u;
            return;
        }
    }
}

DaguMuxSession *dagu_mux_session_find_by_port(DaguMuxSessionTable *t, UINT16 hostPort)
{
    UINT32 i;

    if (t == 0) {
        return 0;
    }
    for (i = 0; i < DAGU_MUX_MAX_SESSIONS; ++i) {
        if (t->used[i] != 0u && t->sessions[i].hostPort == hostPort) {
            return &t->sessions[i];
        }
    }
    return 0;
}

/* ------------------------------------------------------------------------- */
/* stream reassembly                                                         */
/* ------------------------------------------------------------------------- */

VOID dagu_mux_stream_init(DaguMuxStream *s)
{
    if (s == 0) {
        return;
    }
    memset(s, 0, sizeof(*s));
}

DaguMuxStatus dagu_mux_stream_push(DaguMuxStream *s, const UINT8 *data, UINTN len,
                                   DaguMuxFrame *out, UINTN outCap, UINTN *outCount)
{
    UINTN offset;
    UINTN frames;
    UINTN i;

    if (s == 0 || outCount == 0 || (out == 0 && outCap != 0u) ||
        (data == 0 && len != 0u)) {
        return DaguMuxBadHeader;
    }
    *outCount = 0;
    if (len > DAGU_MUX_STREAM_CAP - s->used) {
        s->overflows++;
        return DaguMuxOverflow;
    }
    if (len > 0u) {
        memcpy(s->buf + s->used, data, len);
        s->used += len;
    }

    /* First pass: count complete frames and reject a malformed stream before any frame
     * pointer is handed out. */
    offset = 0;
    frames = 0;
    while (offset < s->used) {
        DaguMuxHeader header;
        DaguMuxStatus status =
            dagu_mux_parse_header(s->buf + offset, s->used - offset, &header);
        if (status == DaguMuxNeedMore) {
            break;
        }
        if (status != DaguMuxOk) {
            /* A length-delimited stream cannot be resynchronised reliably: drop it all. */
            s->errors++;
            s->used = 0;
            return status;
        }
        frames++;
        offset += header.length;
    }

    if (frames > outCap) {
        /* Nothing consumed, so the frame pointers handed out next time stay valid. */
        return DaguMuxNoSpace;
    }

    offset = 0;
    for (i = 0; i < frames; ++i) {
        DaguMuxHeader header;
        DaguMuxStatus status =
            dagu_mux_parse_header(s->buf + offset, s->used - offset, &header);
        if (status != DaguMuxOk) {
            /* Cannot happen: the first pass parsed the same bytes; be defensive. */
            s->errors++;
            s->used = 0;
            *outCount = 0;
            return DaguMuxBadHeader;
        }
        out[i].header = header;
        out[i].payloadLen = (UINTN)(header.length - header.headerLen);
        out[i].payload =
            out[i].payloadLen > 0u ? (s->buf + offset + header.headerLen) : (const UINT8 *)0;
        offset += header.length;
    }

    if (offset > 0u) {
        s->used -= offset;
        if (s->used > 0u) {
            memmove(s->buf, s->buf + offset, s->used);
        }
    }
    s->frames += (UINT32)frames;
    *outCount = frames;
    return DaguMuxOk;
}

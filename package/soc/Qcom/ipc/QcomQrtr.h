/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* QRTR v1: the container header and control packet Qualcomm's IPC router puts on a GLINK
 * transport (the "IPCRTR" channel).
 *
 * QRTR is what runs above GLINK on the sensor DSP: every service (the SEE framework's sensor
 * manager included) is addressed as a (node, port) pair, and the service directory that maps a
 * service number to that pair is maintained by a name service that itself speaks QRTR on
 * QRTR_PORT_CTRL. This file is only the wire format: two fixed-size little-endian structures,
 * a decoder for each, and the three encoders a probe needs (HELLO, NEW_LOOKUP, the header of a
 * DATA frame). Protocol policy -- which node number is ours, when to answer, what a service
 * means -- belongs to the caller.
 *
 * Wire layout (little-endian, all fields u32) -- this is `struct qrtr_hdr_v1` verbatim from
 * the device's own kernel, refs/dagu/Xiaomi_Kernel_OpenSource/net/qrtr/qrtr.c:59-69, and the
 * field ORDER is the part that bites: confirm_rx and size sit *between* the source and the
 * destination fields, so a decoder that groups node/port together reads dst_port as `size`
 * and drops every frame.
 *
 *     0   version      1
 *     4   type         QCOM_QRTR_TYPE_*
 *     8   src_node_id
 *    12   src_port_id
 *    16   confirm_rx   1 when the sender wants a RESUME_TX in reply
 *    20   size         bytes of body *after* this header (20 for a control packet, a
 *                     payload length for DATA)
 *    24   dst_node_id
 *    28   dst_port_id
 *
 * A control packet is the 20-byte body of a control-typed frame:
 *
 *     0   cmd          QCOM_QRTR_TYPE_* again (HELLO, NEW_SERVER, ...)
 *     4   service
 *     8   instance
 *    12   node
 *    16   port
 *
 * Every accessor is byte-wise, so an unaligned frame in a FIFO is decoded without a
 * UINT32 pointer cast and an arm64 host is never assumed. No allocation, no I/O, no globals:
 * pure C99, C++11 clean, and the host test drives it with synthetic frames. */
#ifndef QCOM_QRTR_H
#define QCOM_QRTR_H

#include "types.h"

#ifdef __cplusplus
extern "C" {
#endif

#define QCOM_QRTR_VERSION      1u
/* struct qrtr_hdr_v1: eight 32-bit words. */
#define QCOM_QRTR_HDR_BYTES    32u
/* struct qrtr_ctrl_pkt: five 32-bit words, the body of every control frame. */
#define QCOM_QRTR_CTRL_BYTES   20u

/* Node numbers. 0 is reserved ("invalid" in qrtr), 1 is the first local node the router
 * hands out, and these two are special: BCAST addresses every node, PORT_CTRL is the name
 * service's own port. */
#define QCOM_QRTR_NODE_INVALID 0u
#define QCOM_QRTR_NODE_BCAST   0xFFFFFFFFu
#define QCOM_QRTR_PORT_CTRL    0xFFFFFFFEu

/* The histogram covers the types qrtr.h numbers 0..11; EXIT (8), PING (9) and DEL_PROC (13)
 * are real types in this kernel too, so they are named even though only 0..11 index the
 * histogram (QCOM_QRTR_TYPE_COUNT); see DaguSlpiCore.h's qrtrTypeCount[]. */
#define QCOM_QRTR_TYPE_COUNT          12u

enum {
    QCOM_QRTR_TYPE_INVALID = 0,
    QCOM_QRTR_TYPE_DATA = 1,
    QCOM_QRTR_TYPE_HELLO = 2,
    QCOM_QRTR_TYPE_BYE = 3,
    QCOM_QRTR_TYPE_NEW_SERVER = 4,
    QCOM_QRTR_TYPE_DEL_SERVER = 5,
    QCOM_QRTR_TYPE_DEL_CLIENT = 6,
    QCOM_QRTR_TYPE_RESUME_TX = 7,
    QCOM_QRTR_TYPE_EXIT = 8,
    QCOM_QRTR_TYPE_PING = 9,
    QCOM_QRTR_TYPE_NEW_LOOKUP = 10,
    QCOM_QRTR_TYPE_DEL_LOOKUP = 11,
    QCOM_QRTR_TYPE_DEL_PROC = 13,
};

enum {
    QcomQrtrOk = 0,
    QcomQrtrArgument = -1, /* null buffer or null output */
    QcomQrtrShort = -2,    /* fewer bytes than the structure needs */
    QcomQrtrVersion = -3,  /* not version 1 */
    QcomQrtrType = -4,     /* type 0, or a DATA type handed to a control encoder */
    QcomQrtrLength = -5,   /* the header's size runs past the bytes the caller supplied */
    QcomQrtrSpace = -6,    /* the caller's output buffer is too small */
};

/* A decoded v1 header. `size` is body bytes after the header, exactly as it arrived. */
typedef struct {
    UINT32 version;
    UINT32 type;
    UINT32 srcNode;
    UINT32 srcPort;
    UINT32 dstNode;
    UINT32 dstPort;
    UINT32 confirmRx;
    UINT32 size;
} QcomQrtrHeader;

/* A decoded 20-byte control body. */
typedef struct {
    UINT32 cmd;
    UINT32 service;
    UINT32 instance;
    UINT32 node;
    UINT32 port;
} QcomQrtrControl;

static inline UINT32 qcom_qrtr_le32(const UINT8 *p)
{
    return (UINT32)p[0] | ((UINT32)p[1] << 8) | ((UINT32)p[2] << 16) | ((UINT32)p[3] << 24);
}

static inline VOID qcom_qrtr_put_le32(UINT8 *p, UINT32 value)
{
    p[0] = (UINT8)(value & 0xFFu);
    p[1] = (UINT8)((value >> 8) & 0xFFu);
    p[2] = (UINT8)((value >> 16) & 0xFFu);
    p[3] = (UINT8)((value >> 24) & 0xFFu);
}

/* TRUE for the types whose body is a QcomQrtrControl (the `server`/`client`/`proc` union of
 * struct qrtr_ctrl_pkt). An unknown type answers FALSE, so a frame this codec does not know
 * is still accepted as a header and never reinterpreted as a control packet. */
static inline BOOL qcom_qrtr_type_is_ctrl(UINT32 type)
{
    switch (type) {
    case QCOM_QRTR_TYPE_HELLO:
    case QCOM_QRTR_TYPE_BYE:
    case QCOM_QRTR_TYPE_NEW_SERVER:
    case QCOM_QRTR_TYPE_DEL_SERVER:
    case QCOM_QRTR_TYPE_DEL_CLIENT:
    case QCOM_QRTR_TYPE_RESUME_TX:
    case QCOM_QRTR_TYPE_EXIT:
    case QCOM_QRTR_TYPE_PING:
    case QCOM_QRTR_TYPE_NEW_LOOKUP:
    case QCOM_QRTR_TYPE_DEL_LOOKUP:
    case QCOM_QRTR_TYPE_DEL_PROC:
        return 1;
    default:
        return 0;
    }
}

/* "DATA", "NEW_SERVER", ... ; "UNKNOWN" for anything outside the table. Never null. */
static inline const CHAR8 *qcom_qrtr_type_name(UINT32 type)
{
    switch (type) {
    case QCOM_QRTR_TYPE_DATA: return "DATA";
    case QCOM_QRTR_TYPE_HELLO: return "HELLO";
    case QCOM_QRTR_TYPE_BYE: return "BYE";
    case QCOM_QRTR_TYPE_NEW_SERVER: return "NEW_SERVER";
    case QCOM_QRTR_TYPE_DEL_SERVER: return "DEL_SERVER";
    case QCOM_QRTR_TYPE_DEL_CLIENT: return "DEL_CLIENT";
    case QCOM_QRTR_TYPE_RESUME_TX: return "RESUME_TX";
    case QCOM_QRTR_TYPE_EXIT: return "EXIT";
    case QCOM_QRTR_TYPE_PING: return "PING";
    case QCOM_QRTR_TYPE_NEW_LOOKUP: return "NEW_LOOKUP";
    case QCOM_QRTR_TYPE_DEL_LOOKUP: return "DEL_LOOKUP";
    case QCOM_QRTR_TYPE_DEL_PROC: return "DEL_PROC";
    default: return "UNKNOWN";
    }
}

/* Decodes the 32-byte header at buf, in the struct qrtr_hdr_v1 field order above. Refuses a
 * truncated frame, a version this codec does not speak, a reserved type 0, and a `size` that
 * claims more body than the caller supplied (the last check is what keeps a corrupt FIFO from
 * walking off the buffer). *out is written only on success.
 *
 * One deliberate difference to qrtr_endpoint_post()'s `len == ALIGN(size, 4) + hdrlen`: this
 * decoder accepts `size <= bytes - 32` instead of demanding the exact padded length, because a
 * caller may hand it a frame that sits inside a larger bounce buffer (the host test does) and
 * because a probe's job is to report what arrived, not to police the remote's padding. The
 * destination-port rule the kernel enforces on top of that (a non-control port is legal only
 * for DATA and RESUME_TX) is likewise not enforced here: a mismatched frame is recorded as it
 * is rather than silently dropped. */
static inline INT32 qcom_qrtr_decode_hdr(const UINT8 *buf, UINTN bytes, QcomQrtrHeader *out)
{
    QcomQrtrHeader hdr;

    if (buf == 0 || out == 0) return QcomQrtrArgument;
    if (bytes < QCOM_QRTR_HDR_BYTES) return QcomQrtrShort;
    hdr.version = qcom_qrtr_le32(buf + 0u);
    hdr.type = qcom_qrtr_le32(buf + 4u);
    hdr.srcNode = qcom_qrtr_le32(buf + 8u);
    hdr.srcPort = qcom_qrtr_le32(buf + 12u);
    hdr.confirmRx = qcom_qrtr_le32(buf + 16u);
    hdr.size = qcom_qrtr_le32(buf + 20u);
    hdr.dstNode = qcom_qrtr_le32(buf + 24u);
    hdr.dstPort = qcom_qrtr_le32(buf + 28u);
    if (hdr.version != QCOM_QRTR_VERSION) return QcomQrtrVersion;
    if (hdr.type == QCOM_QRTR_TYPE_INVALID) return QcomQrtrType;
    if ((UINTN)hdr.size > bytes - QCOM_QRTR_HDR_BYTES) return QcomQrtrLength;
    *out = hdr;
    return QcomQrtrOk;
}

/* Decodes a 20-byte control body (the bytes at buf + QCOM_QRTR_HDR_BYTES). */
static inline INT32 qcom_qrtr_decode_ctrl(const UINT8 *buf, UINTN bytes, QcomQrtrControl *out)
{
    if (buf == 0 || out == 0) return QcomQrtrArgument;
    if (bytes < QCOM_QRTR_CTRL_BYTES) return QcomQrtrShort;
    /* The body is copied field by field, so `out` may alias the frame only from its start. */
    out->cmd = qcom_qrtr_le32(buf + 0u);
    out->service = qcom_qrtr_le32(buf + 4u);
    out->instance = qcom_qrtr_le32(buf + 8u);
    out->node = qcom_qrtr_le32(buf + 12u);
    out->port = qcom_qrtr_le32(buf + 16u);
    return QcomQrtrOk;
}

/* Header plus, for a control type, its body. `ctrl` may be null when only the header matters;
 * for a DATA frame the payload is not copied. */
static inline INT32 qcom_qrtr_decode_packet(const UINT8 *buf, UINTN bytes, QcomQrtrHeader *hdr,
                                            QcomQrtrControl *ctrl)
{
    const INT32 rc = qcom_qrtr_decode_hdr(buf, bytes, hdr);
    if (rc != QcomQrtrOk) return rc;
    if (ctrl == 0 || !qcom_qrtr_type_is_ctrl(hdr->type)) return QcomQrtrOk;
    if (hdr->size < QCOM_QRTR_CTRL_BYTES) return QcomQrtrShort;
    return qcom_qrtr_decode_ctrl(buf + QCOM_QRTR_HDR_BYTES, hdr->size, ctrl);
}

/* Writes the header of any frame with a body of `bodyBytes` bytes, in the struct qrtr_hdr_v1
 * order above. srcPort/dstPort come from the caller so a DATA or a control frame share one
 * encoder. Returns QCOM_QRTR_HDR_BYTES. */
static inline INT32 qcom_qrtr_encode_hdr(UINT8 *buf, UINTN cap, UINT32 type, UINT32 srcNode,
                                         UINT32 srcPort, UINT32 dstNode, UINT32 dstPort,
                                         UINT32 bodyBytes, UINT32 confirmRx)
{
    if (buf == 0) return QcomQrtrArgument;
    if (cap < QCOM_QRTR_HDR_BYTES) return QcomQrtrSpace;
    if (type == QCOM_QRTR_TYPE_INVALID) return QcomQrtrType;
    qcom_qrtr_put_le32(buf + 0u, QCOM_QRTR_VERSION);
    qcom_qrtr_put_le32(buf + 4u, type);
    qcom_qrtr_put_le32(buf + 8u, srcNode);
    qcom_qrtr_put_le32(buf + 12u, srcPort);
    qcom_qrtr_put_le32(buf + 16u, confirmRx ? 1u : 0u);
    qcom_qrtr_put_le32(buf + 20u, bodyBytes);
    qcom_qrtr_put_le32(buf + 24u, dstNode);
    qcom_qrtr_put_le32(buf + 28u, dstPort);
    return (INT32)QCOM_QRTR_HDR_BYTES;
}

/* Header + 20-byte control body, the shape every control frame has. `type` is also the body's
 * cmd (qrtr repeats it). Returns the frame length (52) or a negative QcomQrtr code. */
static inline INT32 qcom_qrtr_encode_ctrl(UINT8 *buf, UINTN cap, UINT32 type, UINT32 srcNode,
                                          UINT32 srcPort, UINT32 dstNode, UINT32 dstPort,
                                          UINT32 service, UINT32 instance, UINT32 node,
                                          UINT32 port)
{
    INT32 rc;

    if (buf == 0) return QcomQrtrArgument;
    if (!qcom_qrtr_type_is_ctrl(type)) return QcomQrtrType;
    if (cap < QCOM_QRTR_HDR_BYTES + QCOM_QRTR_CTRL_BYTES) return QcomQrtrSpace;
    rc = qcom_qrtr_encode_hdr(buf, cap, type, srcNode, srcPort, dstNode, dstPort,
                              QCOM_QRTR_CTRL_BYTES, 0u);
    if (rc < 0) return rc;
    qcom_qrtr_put_le32(buf + 32u, type);
    qcom_qrtr_put_le32(buf + 36u, service);
    qcom_qrtr_put_le32(buf + 40u, instance);
    qcom_qrtr_put_le32(buf + 44u, node);
    qcom_qrtr_put_le32(buf + 48u, port);
    return (INT32)(QCOM_QRTR_HDR_BYTES + QCOM_QRTR_CTRL_BYTES);
}

/* HELLO: "this node exists". Both ports are the control port; the body is all zeroes, which is
 * what qrtr_ns sends and what the remote answers with its NEW_SERVER list. */
static inline INT32 qcom_qrtr_encode_hello(UINT8 *buf, UINTN cap, UINT32 srcNode, UINT32 dstNode)
{
    return qcom_qrtr_encode_ctrl(buf, cap, QCOM_QRTR_TYPE_HELLO, srcNode, QCOM_QRTR_PORT_CTRL,
                                 dstNode, QCOM_QRTR_PORT_CTRL, 0u, 0u, 0u, 0u);
}

/* NEW_LOOKUP: "who serves `service` (instance `instance`, 0 = any)?". The name service answers
 * with NEW_SERVER carrying the node/port that owns it. */
static inline INT32 qcom_qrtr_encode_new_lookup(UINT8 *buf, UINTN cap, UINT32 srcNode,
                                                UINT32 dstNode, UINT32 service, UINT32 instance)
{
    return qcom_qrtr_encode_ctrl(buf, cap, QCOM_QRTR_TYPE_NEW_LOOKUP, srcNode,
                                 QCOM_QRTR_PORT_CTRL, dstNode, QCOM_QRTR_PORT_CTRL, service,
                                 instance, 0u, 0u);
}

/* The 32-byte header that precedes a DATA payload; the caller appends the payload itself.
 * `payloadBytes` is what goes in `size`, and `confirmRx` asks the peer to acknowledge delivery
 * (qrtr sets it for messages the sender retransmits until confirmed). */
static inline INT32 qcom_qrtr_encode_data_hdr(UINT8 *buf, UINTN cap, UINT32 srcNode,
                                              UINT32 srcPort, UINT32 dstNode, UINT32 dstPort,
                                              UINT32 payloadBytes, UINT32 confirmRx)
{
    return qcom_qrtr_encode_hdr(buf, cap, QCOM_QRTR_TYPE_DATA, srcNode, srcPort, dstNode,
                                dstPort, payloadBytes, confirmRx);
}

#ifdef __cplusplus
}
#endif

#endif /* QCOM_QRTR_H */

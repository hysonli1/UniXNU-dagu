/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Qualcomm SEE (Sensors Execution Environment) over QMI: the QMI framing the sensor DSP's
 * sns_client service speaks, plus a hand-written protobuf codec for the handful of SEE
 * messages a kernel sensor client needs.
 *
 * Why this file exists: the SEE framework is reached through QRTR/GLINK (QcomQrtr.h), but
 * everything above QRTR is QMI (a 7-byte little-endian header plus type-length-value
 * elements) and, inside QMI, protobuf. Bringing in a protobuf runtime for the kernel is not
 * an option -- no allocation, no exceptions, no RTTI, no libc -- so the few messages below
 * are encoded and decoded by hand, byte for byte, with the wire format frozen by the S3-1
 * research and pinned by a golden frame in the host test.
 *
 * No floating point. XNU's arm64 kernel build runs with -mgeneral-regs-only: touching an
 * FP/SIMD register in kernel context is a trap. SEE carries sensor sample rates and sample
 * values as IEEE-754 single precision, so those stay UINT32 bit patterns end to end and any
 * conversion goes through the pure-integer decoder qcom_see_f32_to_milli() below.
 *
 * Wire format, all little-endian:
 *
 *   QMI header (7 bytes)
 *     0   ctrl_flag   0x00 REQ, 0x02 RESP, 0x04 IND
 *     1   txn_id      u16
 *     3   msg_id      u16   (0x0020 sns_client req/resp, 0x0021 report, 0x0022 jumbo)
 *     5   msg_len     u16   bytes of TLV stream that follow
 *
 *   TLV
 *     u8 type | u16 len | len bytes of value
 *
 *   sns_client_request_msg (protobuf, msg_id 0x0020)
 *     1  suid      message { 1 fixed64 low; 2 fixed64 high }   (18-byte body)
 *     2  msg_id    fixed32
 *     3  proc/delivery message { 1 varint proc_type; 2 varint delivery }
 *     4  sns_std_request message { 2 bytes payload }
 *
 *   The payload (sns_std_request field 2) is itself protobuf: sns_suid_req, sensor config
 *   (a single fixed32 sample rate), or empty for ON_CHANGE_CONFIG (514).
 *
 * Only types.h is included: no IOKit, no libc, no allocation, no globals, no static
 * constructors. Every entry point is `static inline` C99/C++11-clean so the header can be
 * dropped into a C unit or the kernel C++ tree and driven by the host test unchanged. */
#ifndef QCOM_SEE_H
#define QCOM_SEE_H

#include "types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* -------------------------------------------------------------------------------------------
 * QMI framing
 * ----------------------------------------------------------------------------------------- */
#define QCOM_SEE_QMI_HDR_BYTES      7u

#define QCOM_SEE_QMI_CTRL_REQ       0x00u
#define QCOM_SEE_QMI_CTRL_RESP      0x02u
#define QCOM_SEE_QMI_CTRL_IND       0x04u

/* sns_client: request and response share one message id; the two report indications are
 * separate ids so a jumbo payload can be told apart without inspecting the body. */
#define QCOM_SEE_QMI_MSG_SNS_CLIENT_REQ             0x0020u
#define QCOM_SEE_QMI_MSG_SNS_CLIENT_RESP            0x0020u
#define QCOM_SEE_QMI_MSG_SNS_CLIENT_REPORT_IND      0x0021u
#define QCOM_SEE_QMI_MSG_SNS_CLIENT_JUMBO_REPORT_IND 0x0022u

/* TLV ids. 0x10 and 0x01 carry a different meaning per message direction, which is why the
 * codec names them at the point of use as well.
 *
 * The indication's client_id is TLV **0x01**, not 0x10: sns_client_report_ind in Qualcomm's
 * .proto declares `optional uint64 client_id = 1; optional bytes msg = 2;`, and libqmi's
 * service/sns/qmi-sns.json carries exactly that pair. 0x10 is the *response* client_id (and the
 * request's use_jumbo flag) -- decoding an IND with 0x10 is why the S3-1 device round saw
 * `hasClientId=0` on every report and the registry handshake could not be told from silence. */
#define QCOM_SEE_QMI_TLV_PAYLOAD        0x01u  /* REQ: u16 len + protobuf                  */
#define QCOM_SEE_QMI_TLV_RESPONSE       0x02u  /* RESP: u16 result + u16 error             */
#define QCOM_SEE_QMI_TLV_USE_JUMBO      0x10u  /* REQ: u8, 1 = allow 0x0022 jumbo          */
#define QCOM_SEE_QMI_TLV_CLIENT_ID      0x10u  /* RESP: u64                                */
#define QCOM_SEE_QMI_TLV_SNS_RESULT     0x11u  /* RESP: u32                                */
#define QCOM_SEE_QMI_TLV_IND_CLIENT_ID  0x01u  /* IND: u64 client_id                       */
#define QCOM_SEE_QMI_TLV_IND_PAYLOAD    0x02u  /* IND: u16 len + protobuf                  */

/* A QMI message length is a u16, and the payload TLV spends two of those bytes on its own
 * u16 length prefix. */
#define QCOM_SEE_QMI_MAX_BODY       0xFFFFu
#define QCOM_SEE_QMI_MAX_PAYLOAD    0xFFF0u

/* -------------------------------------------------------------------------------------------
 * SEE protobuf constants (frozen by S3-1)
 * ----------------------------------------------------------------------------------------- */
#define QCOM_SEE_SUID_LOOKUP_LOW    0xABABABABABABABABULL
#define QCOM_SEE_SUID_LOOKUP_HIGH   0xABABABABABABABABULL

#define QCOM_SEE_MSG_SUID_REQ           512u
#define QCOM_SEE_MSG_SENSOR_CONFIG      513u
#define QCOM_SEE_MSG_ON_CHANGE_CONFIG   514u
#define QCOM_SEE_MSG_SUID_EVENT         768u
#define QCOM_SEE_MSG_PHYS_CONFIG_EVENT  768u
#define QCOM_SEE_MSG_SUID_DONE          769u
#define QCOM_SEE_MSG_SENSOR_EVENT       1025u

#define QCOM_SEE_PROC_APSS              1u
#define QCOM_SEE_DELIVERY_WAKEUP        0u

/* IEEE-754 single precision bit patterns for the rates a sensor client asks for. They are
 * UINT32 -- never `float` -- so the same values can be encoded from any build. */
#define QCOM_SEE_RATE_5HZ           0x40A00000u  /*  5.0f  */
#define QCOM_SEE_RATE_10HZ          0x41200000u  /* 10.0f  */
#define QCOM_SEE_RATE_25HZ          0x41C80000u  /* 25.0f  */
#define QCOM_SEE_RATE_50HZ          0x42480000u  /* 50.0f  */

/* -------------------------------------------------------------------------------------------
 * Bounds
 * ----------------------------------------------------------------------------------------- */
#define QCOM_SEE_SUID_MAX           8u   /* suid list a sns_suid_event may carry  */
#define QCOM_SEE_DATATYPE_MAX       32u  /* data_type[] of QcomSeeSuidList        */
#define QCOM_SEE_SAMPLE_AXES        6u   /* floats in a sns_std_sensor_event      */
#define QCOM_SEE_IND_PAYLOAD_MAX    256u /* report payload kept by the decoder    */

#define QCOM_SEE_SUID_REQ_MAX_BYTES     64u
#define QCOM_SEE_CLIENT_REQ_MAX_BYTES   128u

/* -------------------------------------------------------------------------------------------
 * Result codes
 * ----------------------------------------------------------------------------------------- */
enum {
    QcomSeeOk = 0,
    QcomSeeArgument = -1,  /* null buffer/output, or a payload without a buffer   */
    QcomSeeSpace = -2,     /* the caller's output buffer is too small             */
    QcomSeeShort = -3,     /* fewer bytes than the fixed structure needs          */
    QcomSeeType = -4,      /* ctrl_flag / msg_id a decoder does not handle        */
    QcomSeeLength = -5,    /* a length field runs past the bytes supplied         */
    QcomSeeRange = -6,     /* repeated field is larger than the caller's array    */
};

/* -------------------------------------------------------------------------------------------
 * Structures
 * ----------------------------------------------------------------------------------------- */

/* sns_std_suid: two fixed64 halves. Identity of a sensor on the SEE bus. */
typedef struct {
    UINT64 low;
    UINT64 high;
} QcomSeeSuid;

/* Decoded SNS_CLIENT_RESP_V01 (msg_id 0x0020, ctrl_flag RESP). */
typedef struct {
    UINT16 txnId;
    UINT16 msgId;
    UINT16 result;      /* qmi_response_type_v01.result, 0 = success */
    UINT16 error;       /* qmi_response_type_v01.error               */
    UINT64 clientId;
    UINT32 snsResult;
    BOOL hasClientId;
    BOOL hasSnsResult;
} QcomQmiSnsResp;

/* Decoded SNS_CLIENT_REPORT_IND_V01 / SNS_CLIENT_JUMBO_REPORT_IND_V01. The protobuf body is
 * copied into `payload`; `payloadLen` is the length the wire declared and `copied` is the
 * part that fit (a jumbo report can exceed the buffer, and truncation is reported instead of
 * failing the whole frame). */
typedef struct {
    UINT8 ctrlFlag;
    UINT16 txnId;
    UINT16 msgId;
    UINT64 clientId;
    UINT32 payloadLen;
    UINT32 copied;
    BOOL hasClientId;
    BOOL truncated;
    UINT8 payload[QCOM_SEE_IND_PAYLOAD_MAX];
} QcomQmiSnsInd;

/* One event of a sns_client_event_msg. `payload` borrows from the decoded buffer -- it is
 * valid only while that buffer lives -- and is never copied here. */
typedef struct {
    UINT32 msgId;
    UINT64 timestamp;
    const UINT8 *payload;
    UINT32 payloadLen;
} QcomSeeEvent;

/* Decoded sns_suid_event: the data type name and up to eight SUIDs. */
typedef struct {
    UINT32 count;
    CHAR8 dataType[QCOM_SEE_DATATYPE_MAX];
    QcomSeeSuid suid[QCOM_SEE_SUID_MAX];
} QcomSeeSuidList;

/* Decoded sns_std_sensor_event: the raw IEEE-754 bit patterns and their milli-unit
 * conversion (qcom_see_f32_to_milli), plus the sensor status enum. */
typedef struct {
    UINT8 count;
    UINT8 status;
    UINT32 rawF32[QCOM_SEE_SAMPLE_AXES];
    INT32 milli[QCOM_SEE_SAMPLE_AXES];
} QcomSeeSensorSample;

/* -------------------------------------------------------------------------------------------
 * Little-endian accessors (byte-wise: no unaligned pointer casts)
 * ----------------------------------------------------------------------------------------- */
static inline UINT16 qcom_see_le16(const UINT8 *p)
{
    return (UINT16)((UINT16)p[0] | ((UINT16)p[1] << 8));
}

static inline UINT32 qcom_see_le32(const UINT8 *p)
{
    return (UINT32)p[0] | ((UINT32)p[1] << 8) | ((UINT32)p[2] << 16) | ((UINT32)p[3] << 24);
}

static inline UINT64 qcom_see_le64(const UINT8 *p)
{
    return (UINT64)qcom_see_le32(p) | ((UINT64)qcom_see_le32(p + 4u) << 32);
}

static inline VOID qcom_see_put_le16(UINT8 *p, UINT16 value)
{
    p[0] = (UINT8)(value & 0xFFu);
    p[1] = (UINT8)((value >> 8) & 0xFFu);
}

static inline VOID qcom_see_put_le32(UINT8 *p, UINT32 value)
{
    p[0] = (UINT8)(value & 0xFFu);
    p[1] = (UINT8)((value >> 8) & 0xFFu);
    p[2] = (UINT8)((value >> 16) & 0xFFu);
    p[3] = (UINT8)((value >> 24) & 0xFFu);
}

static inline VOID qcom_see_put_le64(UINT8 *p, UINT64 value)
{
    qcom_see_put_le32(p, (UINT32)(value & 0xFFFFFFFFu));
    qcom_see_put_le32(p + 4u, (UINT32)((value >> 32) & 0xFFFFFFFFu));
}

/* -------------------------------------------------------------------------------------------
 * Protobuf primitives
 * ----------------------------------------------------------------------------------------- */

/* Bytes a base-128 varint occupies at minimum (1..10). */
static inline UINTN qcom_see_varint_len(UINT64 value)
{
    UINTN bytes = 1u;
    while (value >= 0x80u) {
        value >>= 7;
        ++bytes;
    }
    return bytes;
}

/* Writes a varint; returns the byte count or QcomSeeSpace. */
static inline INT32 qcom_see_put_varint(UINT8 *buf, UINTN cap, UINT64 value)
{
    UINTN pos = 0u;

    if (buf == 0) return QcomSeeArgument;
    do {
        UINT8 byte = (UINT8)(value & 0x7Fu);
        value >>= 7;
        if (value != 0u) byte |= 0x80u;
        if (pos >= cap) return QcomSeeSpace;
        buf[pos++] = byte;
    } while (value != 0u);
    return (INT32)pos;
}

/* Reads a varint from buf[*pos]; advances *pos only on success. Ten-byte/64-bit bounded, so a
 * hostile "continuation forever" stream stops at an error instead of looping. */
static inline BOOL qcom_see_get_varint(const UINT8 *buf, UINTN len, UINTN *pos, UINT64 *out)
{
    UINT64 value = 0u;
    UINTN shift = 0u;
    UINTN p;

    if (buf == 0 || pos == 0 || out == 0) return 0;
    p = *pos;
    while (p < len) {
        const UINT8 byte = buf[p++];
        if (shift >= 64u) return 0;
        if (shift == 63u && (byte & 0xFEu) != 0u) return 0; /* would overflow 64 bits */
        value |= ((UINT64)(byte & 0x7Fu)) << shift;
        if ((byte & 0x80u) == 0u) {
            *pos = p;
            *out = value;
            return 1;
        }
        shift += 7u;
    }
    return 0;
}

/* Reads a protobuf key into field number and wire type. Wire type 4 (end group) and the
 * reserved 6/7 are refused; groups are not part of SEE. */
static inline BOOL qcom_see_get_tag(const UINT8 *buf, UINTN len, UINTN *pos, UINT32 *field,
                                    UINT32 *wire)
{
    UINT64 key;

    if (!qcom_see_get_varint(buf, len, pos, &key)) return 0;
    *wire = (UINT32)(key & 0x7u);
    *field = (UINT32)(key >> 3);
    if (*field == 0u || *wire == 4u || *wire > 5u) return 0;
    return 1;
}

/* Reads a length prefix and checks it against the bytes left. */
static inline BOOL qcom_see_get_len(const UINT8 *buf, UINTN len, UINTN *pos, UINTN *subLen)
{
    UINT64 value;

    if (buf == 0 || pos == 0 || subLen == 0) return 0;
    if (!qcom_see_get_varint(buf, len, pos, &value)) return 0;
    if (value > (UINT64)(len - *pos)) return 0;
    *subLen = (UINTN)value;
    return 1;
}

/* Skips one field of the given wire type. */
static inline INT32 qcom_see_skip_field(const UINT8 *buf, UINTN len, UINTN *pos, UINT32 wire)
{
    UINTN subLen;
    UINT64 value;

    switch (wire) {
    case 0u:
        if (!qcom_see_get_varint(buf, len, pos, &value)) return QcomSeeLength;
        return QcomSeeOk;
    case 1u:
        if (len - *pos < 8u) return QcomSeeLength;
        *pos += 8u;
        return QcomSeeOk;
    case 2u:
        if (!qcom_see_get_len(buf, len, pos, &subLen)) return QcomSeeLength;
        *pos += subLen;
        return QcomSeeOk;
    case 5u:
        if (len - *pos < 4u) return QcomSeeLength;
        *pos += 4u;
        return QcomSeeOk;
    default:
        return QcomSeeLength;
    }
}

/* -------------------------------------------------------------------------------------------
 * Pure-integer IEEE-754 single -> milli conversion
 *
 * XNU's kernel forbids FP/SIMD registers, so a sample never becomes a `float`: the decoder
 * keeps the raw UINT32 bit pattern and this routine turns it into round(value * 1000) with
 * 64-bit integer arithmetic only. Values whose magnitude exceeds 2e9 milli saturate (the
 * clamp keeps the result representable as INT32 and far away from INT32_MIN); NaN and Inf
 * answer 0.
 *
 *   bits = sign | exponent | fraction
 *   normal: value = (fraction | 0x800000) * 2^(exponent - 150)
 *   milli  = significand * 1000 * 2^(exponent - 150)
 *
 * so a right shift of 150 - exponent with half-up rounding is the whole conversion. The
 * thresholds below avoid every shift that could overflow 64 bits:
 *   exponent > 150          -> shift <= 0: |value| >= 2^23 > 2e9 milli, saturate;
 *   148 <= exponent <= 150  -> shift 0..2: still > 2e9, saturate;
 *   116 <= exponent <= 147  -> shift 3..34: exact rounded shift;
 *   exponent < 116          -> shift >= 35: significand/2^35 < 0.5, rounds to 0.
 * ----------------------------------------------------------------------------------------- */
static inline INT32 qcom_see_f32_to_milli(UINT32 bits)
{
    const UINT32 sign = (bits >> 31) & 0x1u;
    const UINT32 exponent = (bits >> 23) & 0xFFu;
    const UINT32 fraction = bits & 0x7FFFFFu;
    const UINT64 scaled = ((UINT64)(fraction | 0x800000u)) * 1000u;
    UINT64 magnitude;

    if (exponent == 0xFFu) return 0;    /* NaN, +Inf, -Inf                      */
    if (exponent == 0u) return 0;       /* zero or subnormal: |v| < 2^-126      */

    if (exponent > 150u) {
        magnitude = 2000000001u;
    } else {
        const UINTN shift = (UINTN)(150u - exponent);
        if (shift <= 2u) {
            magnitude = 2000000001u;    /* 8.3e9 >> 2 still exceeds the clamp   */
        } else if (shift >= 35u) {
            magnitude = 0u;
        } else {
            magnitude = (scaled + ((UINT64)1u << (shift - 1u))) >> shift;
        }
    }
    if (magnitude > 2000000000u) magnitude = 2000000000u;
    return sign != 0u ? -(INT32)magnitude : (INT32)magnitude;
}

/* -------------------------------------------------------------------------------------------
 * Protobuf encoders
 * ----------------------------------------------------------------------------------------- */

/* sns_suid_req::encoded
 *   1 data_type          string
 *   2 register_updates   varint 1 when set
 *   3 default_only       varint, only present when includeDefaultOnly
 *
 * "accel" with neither flag is exactly `0A 05 61 63 63 65 6C` -- the payload of the golden
 * request frame. Returns the byte count or a negative QcomSee code. */
static inline INT32 qcom_see_encode_suid_req(UINT8 *buf, UINTN cap, const CHAR8 *dataType,
                                             BOOL registerUpdates, BOOL includeDefaultOnly,
                                             BOOL defaultOnly)
{
    UINTN nameLen = 0u;
    UINTN pos = 0u;
    INT32 written;

    if (buf == 0 || dataType == 0) return QcomSeeArgument;
    while (dataType[nameLen] != '\0') ++nameLen;
    if (nameLen > 0xFFu) return QcomSeeLength;
    if (cap < 2u + nameLen) return QcomSeeSpace;

    buf[pos++] = 0x0Au;                                    /* field 1, wire type 2 */
    written = qcom_see_put_varint(buf + pos, cap - pos, (UINT64)nameLen);
    if (written < 0) return written;
    pos += (UINTN)written;
    {
        UINTN i;
        for (i = 0u; i < nameLen; ++i) buf[pos++] = (UINT8)dataType[i];
    }
    if (registerUpdates) {
        if (cap - pos < 2u) return QcomSeeSpace;
        buf[pos++] = 0x10u;                                /* field 2, wire type 0 */
        buf[pos++] = 0x01u;
    }
    if (includeDefaultOnly) {
        if (cap - pos < 2u) return QcomSeeSpace;
        buf[pos++] = 0x18u;                                /* field 3, wire type 0 */
        buf[pos++] = defaultOnly ? 0x01u : 0x00u;
    }
    return (INT32)pos;
}

/* sns_std_sensor_config::encoded = field 1 fixed32 (tag 0x0D) + 4 bytes of sample rate. */
static inline INT32 qcom_see_encode_sensor_config(UINT8 *buf, UINTN cap, UINT32 sampleRateF32Bits)
{
    if (buf == 0) return QcomSeeArgument;
    if (cap < 5u) return QcomSeeSpace;
    buf[0] = 0x0Du;                                        /* field 1, wire type 5 */
    qcom_see_put_le32(buf + 1u, sampleRateF32Bits);
    return 5;
}

/* sns_client_request_msg::encoded
 *   1 suid      0A 12 09 <low LE8> 11 <high LE8>
 *   2 msg_id    15 <fixed32 LE>            (fixed32, not varint)
 *   3 proc      1A 04 08 01 10 00          (APSS, WAKEUP)
 *   4 request   22 <len> [12 <len> <payload>]   -- or `22 00` for an empty request
 *
 * The empty form is not a degenerate case: ON_CHANGE_CONFIG (514) is delivered as field 4
 * with a zero-length sns_std_request, and the DSP rejects a request message that omits the
 * field entirely.
 *
 * Returns the encoded length or a negative QcomSee code. */
static inline INT32 qcom_see_encode_client_req(UINT8 *buf, UINTN cap, const QcomSeeSuid *suid,
                                               UINT32 msgId, const UINT8 *payload,
                                               UINTN payloadLen)
{
    UINTN innerLen = 0u;
    UINTN total;
    UINTN pos = 0u;
    INT32 written;

    if (buf == 0 || suid == 0) return QcomSeeArgument;
    if (payload == 0 && payloadLen != 0u) return QcomSeeArgument;
    if (payloadLen > 0x00FFFFFFu) return QcomSeeLength;

    if (payloadLen > 0u) {
        innerLen = 1u + qcom_see_varint_len((UINT64)payloadLen) + payloadLen;
    }
    total = 2u + 18u                                     /* field 1 suid    */
          + 1u + 4u                                      /* field 2 msg_id  */
          + 2u + 4u                                      /* field 3 proc    */
          + 1u + qcom_see_varint_len((UINT64)innerLen) + innerLen; /* field 4 */
    if (cap < total) return QcomSeeSpace;

    buf[pos++] = 0x0Au;                                  /* field 1, wire type 2 */
    buf[pos++] = 18u;
    buf[pos++] = 0x09u;                                  /*   1 fixed64 low      */
    qcom_see_put_le64(buf + pos, suid->low);
    pos += 8u;
    buf[pos++] = 0x11u;                                  /*   2 fixed64 high     */
    qcom_see_put_le64(buf + pos, suid->high);
    pos += 8u;

    buf[pos++] = 0x15u;                                  /* field 2, wire type 5 */
    qcom_see_put_le32(buf + pos, msgId);
    pos += 4u;

    buf[pos++] = 0x1Au;                                  /* field 3, wire type 2 */
    buf[pos++] = 0x04u;
    buf[pos++] = 0x08u;                                  /*   1 proc_type        */
    buf[pos++] = (UINT8)QCOM_SEE_PROC_APSS;
    buf[pos++] = 0x10u;                                  /*   2 delivery         */
    buf[pos++] = (UINT8)QCOM_SEE_DELIVERY_WAKEUP;

    buf[pos++] = 0x22u;                                  /* field 4, wire type 2 */
    written = qcom_see_put_varint(buf + pos, cap - pos, (UINT64)innerLen);
    if (written < 0) return written;
    pos += (UINTN)written;
    if (payloadLen > 0u) {
        buf[pos++] = 0x12u;                              /* sns_std_request::payload */
        written = qcom_see_put_varint(buf + pos, cap - pos, (UINT64)payloadLen);
        if (written < 0) return written;
        pos += (UINTN)written;
        {
            UINTN i;
            for (i = 0u; i < payloadLen; ++i) buf[pos++] = payload[i];
        }
    }
    return (INT32)pos;
}

/* -------------------------------------------------------------------------------------------
 * QMI encoder
 * ----------------------------------------------------------------------------------------- */

/* Writes a SNS_CLIENT_REQ_V01 frame: 7-byte header, payload TLV (0x01, u16 length prefix +
 * protobuf), then -- when useJumbo -- TLV 0x10 with a single byte 1 asking the service to
 * allow 0x0022 jumbo reports. Returns the frame length or a negative QcomSee code. */
static inline INT32 qcom_qmi_encode_sns_req(UINT8 *buf, UINTN cap, UINT16 txnId, UINT16 msgId,
                                            const UINT8 *payload, UINTN payloadLen, BOOL useJumbo)
{
    UINTN tlvLen;
    UINTN bodyLen;
    UINTN pos = 0u;
    UINTN i;

    if (buf == 0) return QcomSeeArgument;
    if (payload == 0 && payloadLen != 0u) return QcomSeeArgument;
    if (payloadLen > (UINTN)QCOM_SEE_QMI_MAX_PAYLOAD) return QcomSeeLength;

    tlvLen = 2u + payloadLen;
    bodyLen = 3u + tlvLen + (useJumbo ? 4u : 0u);
    if (bodyLen > (UINTN)QCOM_SEE_QMI_MAX_BODY) return QcomSeeLength;
    if (cap < QCOM_SEE_QMI_HDR_BYTES + bodyLen) return QcomSeeSpace;

    buf[pos++] = QCOM_SEE_QMI_CTRL_REQ;
    qcom_see_put_le16(buf + pos, txnId);
    pos += 2u;
    qcom_see_put_le16(buf + pos, msgId);
    pos += 2u;
    qcom_see_put_le16(buf + pos, (UINT16)bodyLen);
    pos += 2u;

    buf[pos++] = (UINT8)QCOM_SEE_QMI_TLV_PAYLOAD;
    qcom_see_put_le16(buf + pos, (UINT16)tlvLen);
    pos += 2u;
    qcom_see_put_le16(buf + pos, (UINT16)payloadLen);
    pos += 2u;
    for (i = 0u; i < payloadLen; ++i) buf[pos++] = payload[i];

    if (useJumbo) {
        buf[pos++] = (UINT8)QCOM_SEE_QMI_TLV_USE_JUMBO;
        qcom_see_put_le16(buf + pos, 1u);
        pos += 2u;
        buf[pos++] = 0x01u;
    }
    return (INT32)pos;
}

/* Convenience wrappers: protobuf in, ready-to-send QMI frame out. */

/* SUID_LOOKUP request (msg 512) carrying sns_suid_req. With dataType "accel" and neither
 * flag set, txn 1 and useJumbo TRUE this is the 58-byte golden frame. */
static inline INT32 qcom_see_build_suid_qmi_req(UINT8 *buf, UINTN cap, UINT16 txnId,
                                                const CHAR8 *dataType, BOOL registerUpdates,
                                                BOOL includeDefaultOnly, BOOL defaultOnly,
                                                BOOL useJumbo)
{
    UINT8 payload[QCOM_SEE_SUID_REQ_MAX_BYTES];
    UINT8 clientReq[QCOM_SEE_CLIENT_REQ_MAX_BYTES];
    QcomSeeSuid lookup;
    INT32 payloadLen;
    INT32 reqLen;

    payloadLen = qcom_see_encode_suid_req(payload, sizeof payload, dataType, registerUpdates,
                                          includeDefaultOnly, defaultOnly);
    if (payloadLen < 0) return payloadLen;

    lookup.low = QCOM_SEE_SUID_LOOKUP_LOW;
    lookup.high = QCOM_SEE_SUID_LOOKUP_HIGH;
    reqLen = qcom_see_encode_client_req(clientReq, sizeof clientReq, &lookup,
                                        QCOM_SEE_MSG_SUID_REQ, payload, (UINTN)payloadLen);
    if (reqLen < 0) return reqLen;
    return qcom_qmi_encode_sns_req(buf, cap, txnId, QCOM_SEE_QMI_MSG_SNS_CLIENT_REQ, clientReq,
                                   (UINTN)reqLen, useJumbo);
}

/* SENSOR_CONFIG request (msg 513) at the given IEEE-754 bit-pattern rate. */
static inline INT32 qcom_see_build_stream_qmi_req(UINT8 *buf, UINTN cap, UINT16 txnId,
                                                  UINT32 sampleRateF32Bits, BOOL useJumbo)
{
    UINT8 payload[8];
    UINT8 clientReq[QCOM_SEE_CLIENT_REQ_MAX_BYTES];
    QcomSeeSuid lookup;
    INT32 payloadLen;
    INT32 reqLen;

    payloadLen = qcom_see_encode_sensor_config(payload, sizeof payload, sampleRateF32Bits);
    if (payloadLen < 0) return payloadLen;

    lookup.low = QCOM_SEE_SUID_LOOKUP_LOW;
    lookup.high = QCOM_SEE_SUID_LOOKUP_HIGH;
    reqLen = qcom_see_encode_client_req(clientReq, sizeof clientReq, &lookup,
                                        QCOM_SEE_MSG_SENSOR_CONFIG, payload, (UINTN)payloadLen);
    if (reqLen < 0) return reqLen;
    return qcom_qmi_encode_sns_req(buf, cap, txnId, QCOM_SEE_QMI_MSG_SNS_CLIENT_REQ, clientReq,
                                   (UINTN)reqLen, useJumbo);
}

/* ON_CHANGE_CONFIG request (msg 514): empty sns_std_request. */
static inline INT32 qcom_see_build_onchange_qmi_req(UINT8 *buf, UINTN cap, UINT16 txnId,
                                                    BOOL useJumbo)
{
    UINT8 clientReq[QCOM_SEE_CLIENT_REQ_MAX_BYTES];
    QcomSeeSuid lookup;
    INT32 reqLen;

    lookup.low = QCOM_SEE_SUID_LOOKUP_LOW;
    lookup.high = QCOM_SEE_SUID_LOOKUP_HIGH;
    reqLen = qcom_see_encode_client_req(clientReq, sizeof clientReq, &lookup,
                                        QCOM_SEE_MSG_ON_CHANGE_CONFIG, 0, 0u);
    if (reqLen < 0) return reqLen;
    return qcom_qmi_encode_sns_req(buf, cap, txnId, QCOM_SEE_QMI_MSG_SNS_CLIENT_REQ, clientReq,
                                   (UINTN)reqLen, useJumbo);
}

/* -------------------------------------------------------------------------------------------
 * Protobuf decoders
 * ----------------------------------------------------------------------------------------- */

/* sns_std_suid: field 1 fixed64 low, field 2 fixed64 high. */
static inline INT32 qcom_see_decode_suid_msg(const UINT8 *pb, UINTN len, QcomSeeSuid *out)
{
    UINTN pos = 0u;
    QcomSeeSuid suid;

    if (pb == 0 || out == 0) return QcomSeeArgument;
    suid.low = 0u;
    suid.high = 0u;
    while (pos < len) {
        UINT32 field;
        UINT32 wire;
        if (!qcom_see_get_tag(pb, len, &pos, &field, &wire)) return QcomSeeLength;
        if (field == 1u && wire == 1u) {
            if (len - pos < 8u) return QcomSeeLength;
            suid.low = qcom_see_le64(pb + pos);
            pos += 8u;
        } else if (field == 2u && wire == 1u) {
            if (len - pos < 8u) return QcomSeeLength;
            suid.high = qcom_see_le64(pb + pos);
            pos += 8u;
        } else {
            const INT32 rc = qcom_see_skip_field(pb, len, &pos, wire);
            if (rc < 0) return rc;
        }
    }
    *out = suid;
    return QcomSeeOk;
}

/* One sns_client_event_msg::events entry: fixed32 msg_id, fixed64 timestamp, bytes payload. */
static inline INT32 qcom_see_decode_event(const UINT8 *pb, UINTN len, QcomSeeEvent *out)
{
    UINTN pos = 0u;
    QcomSeeEvent event;

    if (pb == 0 || out == 0) return QcomSeeArgument;
    event.msgId = 0u;
    event.timestamp = 0u;
    event.payload = 0;
    event.payloadLen = 0u;
    while (pos < len) {
        UINT32 field;
        UINT32 wire;
        if (!qcom_see_get_tag(pb, len, &pos, &field, &wire)) return QcomSeeLength;
        if (field == 1u && wire == 5u) {
            if (len - pos < 4u) return QcomSeeLength;
            event.msgId = qcom_see_le32(pb + pos);
            pos += 4u;
        } else if (field == 2u && wire == 1u) {
            if (len - pos < 8u) return QcomSeeLength;
            event.timestamp = qcom_see_le64(pb + pos);
            pos += 8u;
        } else if (field == 3u && wire == 2u) {
            UINTN subLen;
            if (!qcom_see_get_len(pb, len, &pos, &subLen)) return QcomSeeLength;
            if (subLen > 0xFFFFFFFFu) return QcomSeeLength;
            event.payload = pb + pos;
            event.payloadLen = (UINT32)subLen;
            pos += subLen;
        } else {
            const INT32 rc = qcom_see_skip_field(pb, len, &pos, wire);
            if (rc < 0) return rc;
        }
    }
    *out = event;
    return QcomSeeOk;
}

/* sns_client_event_msg: field 1 suid, repeated field 2 events. `payload` of each event borrows
 * from pb. When the message carries more events than maxEvents the first maxEvents are
 * decoded, the count is their number, and QcomSeeRange is returned so the caller can tell
 * truncation from an exact fit. */
static inline INT32 qcom_see_decode_event_msg(const UINT8 *pb, UINTN pbLen, QcomSeeSuid *suidOut,
                                              QcomSeeEvent *eventsOut, UINTN maxEvents,
                                              UINTN *eventCountOut)
{
    UINTN pos = 0u;
    UINTN count = 0u;
    INT32 rc = QcomSeeOk;

    if (pb == 0 || eventCountOut == 0) return QcomSeeArgument;
    if (eventsOut == 0 && maxEvents != 0u) return QcomSeeArgument;
    *eventCountOut = 0u;

    while (pos < pbLen) {
        UINT32 field;
        UINT32 wire;
        if (!qcom_see_get_tag(pb, pbLen, &pos, &field, &wire)) return QcomSeeLength;
        if (field == 1u && wire == 2u) {
            UINTN subLen;
            if (!qcom_see_get_len(pb, pbLen, &pos, &subLen)) return QcomSeeLength;
            if (suidOut != 0) {
                const INT32 sub = qcom_see_decode_suid_msg(pb + pos, subLen, suidOut);
                if (sub < 0) return sub;
            }
            pos += subLen;
        } else if (field == 2u && wire == 2u) {
            UINTN subLen;
            if (!qcom_see_get_len(pb, pbLen, &pos, &subLen)) return QcomSeeLength;
            if (count < maxEvents) {
                const INT32 sub = qcom_see_decode_event(pb + pos, subLen, &eventsOut[count]);
                if (sub < 0) return sub;
                ++count;
            } else {
                rc = QcomSeeRange;   /* still validate the rest of the frame */
            }
            pos += subLen;
        } else {
            const INT32 sub = qcom_see_skip_field(pb, pbLen, &pos, wire);
            if (sub < 0) return sub;
        }
    }
    *eventCountOut = count;
    return rc;
}

/* sns_suid_event: field 1 data_type string, repeated field 2 sns_std_suid. The name is
 * truncated to QCOM_SEE_DATATYPE_MAX-1 bytes plus NUL; more than QCOM_SEE_SUID_MAX entries
 * answer QcomSeeRange with the first eight stored. */
static inline INT32 qcom_see_decode_suid_event(const UINT8 *pb, UINTN pbLen, QcomSeeSuidList *out)
{
    UINTN pos = 0u;
    UINTN count = 0u;
    INT32 rc = QcomSeeOk;

    if (pb == 0 || out == 0) return QcomSeeArgument;
    out->count = 0u;
    out->dataType[0] = '\0';
    while (pos < pbLen) {
        UINT32 field;
        UINT32 wire;
        if (!qcom_see_get_tag(pb, pbLen, &pos, &field, &wire)) return QcomSeeLength;
        if (field == 1u && wire == 2u) {
            UINTN subLen;
            UINTN i;
            if (!qcom_see_get_len(pb, pbLen, &pos, &subLen)) return QcomSeeLength;
            for (i = 0u; i < subLen && i + 1u < QCOM_SEE_DATATYPE_MAX; ++i) {
                out->dataType[i] = (CHAR8)pb[pos + i];
            }
            out->dataType[i] = '\0';
            pos += subLen;
        } else if (field == 2u && wire == 2u) {
            UINTN subLen;
            if (!qcom_see_get_len(pb, pbLen, &pos, &subLen)) return QcomSeeLength;
            if (count < (UINTN)QCOM_SEE_SUID_MAX) {
                const INT32 sub = qcom_see_decode_suid_msg(pb + pos, subLen, &out->suid[count]);
                if (sub < 0) return sub;
                ++count;
            } else {
                rc = QcomSeeRange;
            }
            pos += subLen;
        } else {
            const INT32 sub = qcom_see_skip_field(pb, pbLen, &pos, wire);
            if (sub < 0) return sub;
        }
    }
    out->count = (UINT32)count;
    return rc;
}

/* sns_std_sensor_event: field 1 repeated float data -- accepted both unpacked (wire type 5,
 * tag 0x0D) and packed (wire type 2, tag 0x0A) because both encodings are legal protobuf and
 * the DSP's proto version decides which one arrives -- and field 2 varint status. Extra axes
 * beyond QCOM_SEE_SAMPLE_AXES are dropped (a future sensor with more axes is not an error),
 * and every stored axis is converted with qcom_see_f32_to_milli(). */
static inline INT32 qcom_see_decode_sensor_event(const UINT8 *pb, UINTN pbLen,
                                                 QcomSeeSensorSample *out)
{
    UINTN pos = 0u;
    UINT32 count = 0u;
    UINT32 i;

    if (pb == 0 || out == 0) return QcomSeeArgument;
    out->count = 0u;
    out->status = 0u;
    for (i = 0u; i < (UINT32)QCOM_SEE_SAMPLE_AXES; ++i) {
        out->rawF32[i] = 0u;
        out->milli[i] = 0;
    }
    while (pos < pbLen) {
        UINT32 field;
        UINT32 wire;
        if (!qcom_see_get_tag(pb, pbLen, &pos, &field, &wire)) return QcomSeeLength;
        if (field == 1u && wire == 5u) {
            if (pbLen - pos < 4u) return QcomSeeLength;
            if (count < (UINT32)QCOM_SEE_SAMPLE_AXES) {
                out->rawF32[count] = qcom_see_le32(pb + pos);
                ++count;
            }
            pos += 4u;
        } else if (field == 1u && wire == 2u) {
            UINTN subLen;
            UINTN end;
            UINTN p;
            if (!qcom_see_get_len(pb, pbLen, &pos, &subLen)) return QcomSeeLength;
            if ((subLen & 3u) != 0u) return QcomSeeLength;   /* not a whole float array */
            end = pos + subLen;
            p = pos;
            while (p < end) {
                if (count < (UINT32)QCOM_SEE_SAMPLE_AXES) {
                    out->rawF32[count] = qcom_see_le32(pb + p);
                    ++count;
                }
                p += 4u;
            }
            pos = end;
        } else if (field == 2u && wire == 0u) {
            UINT64 value;
            if (!qcom_see_get_varint(pb, pbLen, &pos, &value)) return QcomSeeLength;
            out->status = (UINT8)(value & 0xFFu);
        } else {
            const INT32 sub = qcom_see_skip_field(pb, pbLen, &pos, wire);
            if (sub < 0) return sub;
        }
    }
    for (i = 0u; i < count; ++i) {
        out->milli[i] = qcom_see_f32_to_milli(out->rawF32[i]);
    }
    out->count = (UINT8)count;
    return QcomSeeOk;
}

/* -------------------------------------------------------------------------------------------
 * QMI decoders
 * ----------------------------------------------------------------------------------------- */

/* Walks the TLV stream of a frame whose 7-byte header has already been validated at *pos ..
 * end. Each callback-free case is inlined in the two callers below; this helper only walks
 * and returns the next element, so both directions share the bound checks. */
typedef struct {
    UINT8 type;
    UINT16 length;
    UINTN valuePos;
} QcomSeeTlv;

static inline BOOL qcom_see_next_tlv(const UINT8 *buf, UINTN end, UINTN *pos, QcomSeeTlv *tlv)
{
    UINTN p = *pos;

    if (end - p < 3u) return 0;
    tlv->type = buf[p];
    tlv->length = qcom_see_le16(buf + p + 1u);
    p += 3u;
    if ((UINTN)tlv->length > end - p) return 0;
    tlv->valuePos = p;
    *pos = p + (UINTN)tlv->length;
    return 1;
}

/* SNS_CLIENT_RESP_V01 (msg_id 0x0020, ctrl_flag RESP). The qmi_response_type_v01 TLV is
 * mandatory; client_id and sns_result are optional and flagged by hasClientId/hasSnsResult.
 * *out is written only on success. */
static inline INT32 qcom_qmi_decode_sns_resp(const UINT8 *buf, UINTN len, QcomQmiSnsResp *out)
{
    UINTN pos;
    UINTN end;
    UINT16 msgLen;
    BOOL haveResponse = 0;
    QcomQmiSnsResp resp;

    if (buf == 0 || out == 0) return QcomSeeArgument;
    if (len < (UINTN)QCOM_SEE_QMI_HDR_BYTES) return QcomSeeShort;
    if (buf[0] != (UINT8)QCOM_SEE_QMI_CTRL_RESP) return QcomSeeType;
    msgLen = qcom_see_le16(buf + 5u);
    if ((UINTN)msgLen > len - (UINTN)QCOM_SEE_QMI_HDR_BYTES) return QcomSeeLength;

    resp.txnId = qcom_see_le16(buf + 1u);
    resp.msgId = qcom_see_le16(buf + 3u);
    resp.result = 0u;
    resp.error = 0u;
    resp.clientId = 0u;
    resp.snsResult = 0u;
    resp.hasClientId = 0;
    resp.hasSnsResult = 0;

    pos = QCOM_SEE_QMI_HDR_BYTES;
    end = pos + (UINTN)msgLen;
    while (pos < end) {
        QcomSeeTlv tlv;
        if (!qcom_see_next_tlv(buf, end, &pos, &tlv)) return QcomSeeLength;
        if (tlv.type == (UINT8)QCOM_SEE_QMI_TLV_RESPONSE) {
            if (tlv.length < 4u) return QcomSeeLength;
            resp.result = qcom_see_le16(buf + tlv.valuePos);
            resp.error = qcom_see_le16(buf + tlv.valuePos + 2u);
            haveResponse = 1;
        } else if (tlv.type == (UINT8)QCOM_SEE_QMI_TLV_CLIENT_ID) {
            if (tlv.length < 8u) return QcomSeeLength;
            resp.clientId = qcom_see_le64(buf + tlv.valuePos);
            resp.hasClientId = 1;
        } else if (tlv.type == (UINT8)QCOM_SEE_QMI_TLV_SNS_RESULT) {
            if (tlv.length < 4u) return QcomSeeLength;
            resp.snsResult = qcom_see_le32(buf + tlv.valuePos);
            resp.hasSnsResult = 1;
        }
        /* Unknown TLV: skip (forward compatibility). */
    }
    if (!haveResponse) return QcomSeeLength;
    *out = resp;
    return QcomSeeOk;
}

/* SNS_CLIENT_REPORT_IND_V01 (0x0021) and SNS_CLIENT_JUMBO_REPORT_IND_V01 (0x0022). The
 * payload TLV declares a u16 protobuf length; a length that does not fit inside its own TLV
 * is a malformed frame, not a short read, so QcomSeeLength is returned rather than decoding
 * whatever follows. Oversized-but-consistent payloads are copied up to the buffer and flagged
 * with truncated = 1. */
static inline INT32 qcom_qmi_decode_sns_ind(const UINT8 *buf, UINTN len, QcomQmiSnsInd *out)
{
    UINTN pos;
    UINTN end;
    UINT16 msgLen;
    BOOL havePayload = 0;
    QcomQmiSnsInd ind;

    if (buf == 0 || out == 0) return QcomSeeArgument;
    if (len < (UINTN)QCOM_SEE_QMI_HDR_BYTES) return QcomSeeShort;
    if (buf[0] != (UINT8)QCOM_SEE_QMI_CTRL_IND) return QcomSeeType;
    if (qcom_see_le16(buf + 3u) != QCOM_SEE_QMI_MSG_SNS_CLIENT_REPORT_IND &&
        qcom_see_le16(buf + 3u) != QCOM_SEE_QMI_MSG_SNS_CLIENT_JUMBO_REPORT_IND) {
        return QcomSeeType;
    }
    msgLen = qcom_see_le16(buf + 5u);
    if ((UINTN)msgLen > len - (UINTN)QCOM_SEE_QMI_HDR_BYTES) return QcomSeeLength;

    ind.ctrlFlag = buf[0];
    ind.txnId = qcom_see_le16(buf + 1u);
    ind.msgId = qcom_see_le16(buf + 3u);
    ind.clientId = 0u;
    ind.payloadLen = 0u;
    ind.copied = 0u;
    ind.hasClientId = 0;
    ind.truncated = 0;

    pos = QCOM_SEE_QMI_HDR_BYTES;
    end = pos + (UINTN)msgLen;
    while (pos < end) {
        QcomSeeTlv tlv;
        if (!qcom_see_next_tlv(buf, end, &pos, &tlv)) return QcomSeeLength;
        if (tlv.type == (UINT8)QCOM_SEE_QMI_TLV_IND_PAYLOAD) {
            UINT32 payloadLen;
            UINT32 copy;
            UINT32 i;
            if (tlv.length < 2u) return QcomSeeLength;
            payloadLen = qcom_see_le16(buf + tlv.valuePos);
            if (payloadLen > (UINT32)tlv.length - 2u) return QcomSeeLength;
            copy = payloadLen;
            if (copy > (UINT32)QCOM_SEE_IND_PAYLOAD_MAX) {
                copy = (UINT32)QCOM_SEE_IND_PAYLOAD_MAX;
                ind.truncated = 1;
            }
            for (i = 0u; i < copy; ++i) {
                ind.payload[i] = buf[tlv.valuePos + 2u + i];
            }
            ind.payloadLen = payloadLen;
            ind.copied = copy;
            havePayload = 1;
        } else if (tlv.type == (UINT8)QCOM_SEE_QMI_TLV_IND_CLIENT_ID) {
            if (tlv.length < 8u) return QcomSeeLength;
            ind.clientId = qcom_see_le64(buf + tlv.valuePos);
            ind.hasClientId = 1;
        }
    }
    if (!havePayload) return QcomSeeLength;
    *out = ind;
    return QcomSeeOk;
}

#ifdef __cplusplus
}
#endif

#endif /* QCOM_SEE_H */

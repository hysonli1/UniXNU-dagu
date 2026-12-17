/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host test for the S3-1 Wave 1 Qualcomm SEE codec (QcomSee.h): the QMI framing around the
 * sns_client service and the hand-written protobuf encoder/decoder, plus the pure-integer
 * IEEE-754 -> milli conversion. No IOKit, no device, no floating point in this file either:
 * every sample is a UINT32 bit pattern, exactly as the kernel sees it.
 *
 * What is pinned here, and why each group matters:
 *
 *   1. the frozen constants (SUID halves, message ids, APSS/WAKEUP, the four rate bit
 *      patterns) -- a typo in any of them is a request the DSP silently ignores;
 *   2. the 58-byte golden SNS_CLIENT_REQ_V01 frame, byte for byte against a hand-written
 *      constant: header, payload TLV with its u16 length prefix, the protobuf body, and the
 *      optional use_jumbo TLV. This is the frame the S3-1 research captured from the sensor
 *      daemon; if the encoder drifts by one byte the device path is wrong even though every
 *      unit test still "passes";
 *   3. every encoder: sns_suid_req (four flag combinations), sns_std_sensor_config, the
 *      client request with and without a payload (the empty ON_CHANGE_CONFIG form), and the
 *      three convenience wrappers;
 *   4. qcom_see_f32_to_milli: known values from the research, both signs, rounding, the
 *      saturation clamp, NaN/Inf and subnormals -- all integer, so the same answers on the
 *      arm64 kernel build with -mgeneral-regs-only;
 *   5. both QMI decoders: response (mandatory response TLV, optional client_id/sns_result,
 *      unknown TLV skipped) and both report indications (0x0021 and 0x0022), including the
 *      u16 payload-length prefix rule;
 *   6. the protobuf decoders: sns_client_event_msg (suid + repeated events, borrowed payload
 *      pointer, maxEvents truncation), sns_suid_event (name + up to eight SUIDs) and
 *      sns_std_sensor_event (unpacked AND packed float arrays, status varint);
 *   7. the defensive paths: short frames, a body length past the buffer, a payload length
 *      past its own TLV, a TLV shorter than its mandatory content, a varint that never
 *      terminates, group wire types, unknown fields in every decoder, and null pointers.
 *
 * Build (host; the same command the wave's verification uses):
 *   clang++ -std=c++17 -Wall -Wextra -Werror \
 *       -I package/core/Common -I package/soc/Qcom/ipc \
 *       package/drivers/Sensors/tests/sensors_see_test.cpp -o /tmp/sensors_see_test
 */
#include <cstdio>
#include <cstring>

#include "QcomSee.h"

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

/* The frame the S3-1 research captured for SUID_LOOKUP("accel"), txn 1, jumbo requested. */
const UINT8 kGolden[58] = {
    0x00, 0x01, 0x00, 0x20, 0x00, 0x33, 0x00,             /* QMI header: REQ, txn 1, 0x0020, 51 */
    0x01, 0x2C, 0x00,                                     /* TLV 0x01 payload, length 44         */
    0x2A, 0x00,                                           /* u16 payload_len = 42                */
    0x0A, 0x12, 0x09,                                     /*   field 1 suid, 18 bytes, fixed64   */
    0xAB, 0xAB, 0xAB, 0xAB, 0xAB, 0xAB, 0xAB, 0xAB,       /*     low  = 0xABAB...                */
    0x11,                                                 /*     2 fixed64 high                  */
    0xAB, 0xAB, 0xAB, 0xAB, 0xAB, 0xAB, 0xAB, 0xAB,       /*     high = 0xABAB...                */
    0x15, 0x00, 0x02, 0x00, 0x00,                         /*   field 2 fixed32 msg_id = 512      */
    0x1A, 0x04, 0x08, 0x01, 0x10, 0x00,                   /*   field 3 APSS + WAKEUP             */
    0x22, 0x09, 0x12, 0x07, 0x0A, 0x05,                   /*   field 4 sns_std_request           */
    0x61, 0x63, 0x63, 0x65, 0x6C,                         /*     payload = "accel"               */
    0x10, 0x01, 0x00, 0x01,                               /* TLV 0x10 use_jumbo = 1              */
};

const UINT8 kAccel[5] = {0x61, 0x63, 0x63, 0x65, 0x6C};

/* ---------------------------------------------------------------------------------------------
 * 1. Frozen constants
 * ------------------------------------------------------------------------------------------- */
void test_constants()
{
    CHECK(QCOM_SEE_QMI_HDR_BYTES == 7u);
    CHECK(QCOM_SEE_QMI_CTRL_REQ == 0x00u);
    CHECK(QCOM_SEE_QMI_CTRL_RESP == 0x02u);
    CHECK(QCOM_SEE_QMI_CTRL_IND == 0x04u);

    CHECK(QCOM_SEE_QMI_MSG_SNS_CLIENT_REQ == 0x0020u);
    CHECK(QCOM_SEE_QMI_MSG_SNS_CLIENT_RESP == 0x0020u);
    CHECK(QCOM_SEE_QMI_MSG_SNS_CLIENT_REPORT_IND == 0x0021u);
    CHECK(QCOM_SEE_QMI_MSG_SNS_CLIENT_JUMBO_REPORT_IND == 0x0022u);

    CHECK(QCOM_SEE_SUID_LOOKUP_LOW == 0xABABABABABABABABULL);
    CHECK(QCOM_SEE_SUID_LOOKUP_HIGH == 0xABABABABABABABABULL);

    CHECK(QCOM_SEE_MSG_SUID_REQ == 512u);
    CHECK(QCOM_SEE_MSG_SENSOR_CONFIG == 513u);
    CHECK(QCOM_SEE_MSG_ON_CHANGE_CONFIG == 514u);
    CHECK(QCOM_SEE_MSG_SUID_EVENT == 768u);
    CHECK(QCOM_SEE_MSG_PHYS_CONFIG_EVENT == 768u);
    CHECK(QCOM_SEE_MSG_SUID_DONE == 769u);
    CHECK(QCOM_SEE_MSG_SENSOR_EVENT == 1025u);
    CHECK(QCOM_SEE_PROC_APSS == 1u);
    CHECK(QCOM_SEE_DELIVERY_WAKEUP == 0u);

    /* 5/10/25/50 Hz, expressed as the exact IEEE-754 single bit patterns. */
    CHECK(QCOM_SEE_RATE_5HZ == 0x40A00000u);
    CHECK(QCOM_SEE_RATE_10HZ == 0x41200000u);
    CHECK(QCOM_SEE_RATE_25HZ == 0x41C80000u);
    CHECK(QCOM_SEE_RATE_50HZ == 0x42480000u);
}

/* ---------------------------------------------------------------------------------------------
 * 2. The 58-byte golden frame
 * ------------------------------------------------------------------------------------------- */
void test_goldenFrame()
{
    UINT8 frame[256];
    QcomSeeSuid lookup;

    lookup.low = QCOM_SEE_SUID_LOOKUP_LOW;
    lookup.high = QCOM_SEE_SUID_LOOKUP_HIGH;

    const INT32 n = qcom_see_build_suid_qmi_req(frame, sizeof frame, 1u, "accel", 0, 0, 0, 1);
    CHECK(n == 58);
    CHECK(std::memcmp(frame, kGolden, sizeof kGolden) == 0);

    /* The header, field by field, so a failure says which byte moved. */
    CHECK(frame[0] == QCOM_SEE_QMI_CTRL_REQ);
    CHECK(qcom_see_le16(frame + 1) == 1u);
    CHECK(qcom_see_le16(frame + 3) == QCOM_SEE_QMI_MSG_SNS_CLIENT_REQ);
    CHECK(qcom_see_le16(frame + 5) == 51u);
    CHECK(frame[7] == QCOM_SEE_QMI_TLV_PAYLOAD);
    CHECK(qcom_see_le16(frame + 8) == 44u);       /* payload_len + 2 */
    CHECK(qcom_see_le16(frame + 10) == 42u);      /* protobuf bytes  */
    CHECK(qcom_see_le64(frame + 15) == QCOM_SEE_SUID_LOOKUP_LOW);
    CHECK(qcom_see_le64(frame + 24) == QCOM_SEE_SUID_LOOKUP_HIGH);
    CHECK(qcom_see_le32(frame + 33) == QCOM_SEE_MSG_SUID_REQ);
    CHECK(frame[54] == QCOM_SEE_QMI_TLV_USE_JUMBO);
    CHECK(qcom_see_le16(frame + 55) == 1u);
    CHECK(frame[57] == 1u);

    /* Decomposition: the suid_req payload is exactly 0A 05 "accel"... */
    {
        UINT8 payload[QCOM_SEE_SUID_REQ_MAX_BYTES];
        const INT32 pn = qcom_see_encode_suid_req(payload, sizeof payload, "accel", 0, 0, 0);
        CHECK(pn == 7);
        CHECK(payload[0] == 0x0Au);
        CHECK(payload[1] == 0x05u);
        CHECK(std::memcmp(payload + 2, kAccel, sizeof kAccel) == 0);

        /* ...and the client request built from it is the golden protobuf body. */
        UINT8 pb[QCOM_SEE_CLIENT_REQ_MAX_BYTES];
        const INT32 bn = qcom_see_encode_client_req(pb, sizeof pb, &lookup,
                                                    QCOM_SEE_MSG_SUID_REQ, payload, 7u);
        CHECK(bn == 42);
        CHECK(std::memcmp(pb, kGolden + 12, 42) == 0);
    }

    /* Without the jumbo TLV the same request is 54 bytes and ends after the protobuf. */
    {
        const INT32 plain = qcom_see_build_suid_qmi_req(frame, sizeof frame, 1u, "accel",
                                                        0, 0, 0, 0);
        CHECK(plain == 54);
        CHECK(qcom_see_le16(frame + 5) == 47u);
        /* Identical except the header's body length, which no longer counts TLV 0x10. */
        CHECK(std::memcmp(frame, kGolden, 5) == 0);
        CHECK(std::memcmp(frame + 7, kGolden + 7, 47) == 0);
    }
}

/* ---------------------------------------------------------------------------------------------
 * 3. Encoders
 * ------------------------------------------------------------------------------------------- */
void test_suidReqEncodings()
{
    UINT8 buf[64];

    /* Neither flag: just the name. */
    INT32 n = qcom_see_encode_suid_req(buf, sizeof buf, "accel", 0, 0, 0);
    CHECK(n == 7);
    CHECK(buf[0] == 0x0Au && buf[1] == 0x05u);

    /* register_updates. */
    n = qcom_see_encode_suid_req(buf, sizeof buf, "accel", 1, 0, 0);
    CHECK(n == 9);
    CHECK(buf[7] == 0x10u && buf[8] == 0x01u);

    /* include_default_only with default_only clear. */
    n = qcom_see_encode_suid_req(buf, sizeof buf, "accel", 0, 1, 0);
    CHECK(n == 9);
    CHECK(buf[7] == 0x18u && buf[8] == 0x00u);

    /* Both flags, default_only set. */
    n = qcom_see_encode_suid_req(buf, sizeof buf, "accel", 1, 1, 1);
    CHECK(n == 11);
    CHECK(buf[7] == 0x10u && buf[8] == 0x01u);
    CHECK(buf[9] == 0x18u && buf[10] == 0x01u);

    /* A long name still round-trips its length prefix. */
    n = qcom_see_encode_suid_req(buf, sizeof buf, "ambient_light", 0, 0, 0);
    CHECK(n == 2 + 13);
    CHECK(buf[1] == 13u);

    CHECK(qcom_see_encode_suid_req(0, sizeof buf, "accel", 0, 0, 0) == QcomSeeArgument);
    CHECK(qcom_see_encode_suid_req(buf, sizeof buf, 0, 0, 0, 0) == QcomSeeArgument);
    CHECK(qcom_see_encode_suid_req(buf, 4, "accel", 0, 0, 0) == QcomSeeSpace);
    CHECK(qcom_see_encode_suid_req(buf, 7, "accel", 1, 0, 0) == QcomSeeSpace);
}

void test_sensorConfig()
{
    UINT8 buf[8];

    const INT32 n = qcom_see_encode_sensor_config(buf, sizeof buf, QCOM_SEE_RATE_50HZ);
    CHECK(n == 5);
    CHECK(buf[0] == 0x0Du);
    CHECK(qcom_see_le32(buf + 1) == QCOM_SEE_RATE_50HZ);
    CHECK(buf[1] == 0x00u && buf[2] == 0x00u && buf[3] == 0x48u && buf[4] == 0x42u);

    CHECK(qcom_see_encode_sensor_config(0, sizeof buf, 0) == QcomSeeArgument);
    CHECK(qcom_see_encode_sensor_config(buf, 4, 0) == QcomSeeSpace);
}

void test_clientReqForms()
{
    QcomSeeSuid lookup;
    UINT8 pb[QCOM_SEE_CLIENT_REQ_MAX_BYTES];

    lookup.low = QCOM_SEE_SUID_LOOKUP_LOW;
    lookup.high = QCOM_SEE_SUID_LOOKUP_HIGH;

    /* ON_CHANGE_CONFIG: no payload -> `22 00`, and the whole message is 33 bytes. */
    INT32 n = qcom_see_encode_client_req(pb, sizeof pb, &lookup,
                                         QCOM_SEE_MSG_ON_CHANGE_CONFIG, 0, 0u);
    CHECK(n == 33);
    CHECK(pb[31] == 0x22u);
    CHECK(pb[32] == 0x00u);
    CHECK(qcom_see_le32(pb + 21) == QCOM_SEE_MSG_ON_CHANGE_CONFIG);

    CHECK(qcom_see_encode_client_req(0, sizeof pb, &lookup, 514, 0, 0) == QcomSeeArgument);
    CHECK(qcom_see_encode_client_req(pb, sizeof pb, 0, 514, 0, 0) == QcomSeeArgument);
    CHECK(qcom_see_encode_client_req(pb, sizeof pb, &lookup, 514, 0, 1u) == QcomSeeArgument);
    CHECK(qcom_see_encode_client_req(pb, 32, &lookup, 514, 0, 0) == QcomSeeSpace);
}

void test_wrappers()
{
    UINT8 frame[256];

    /* SUID request without jumbo is the golden frame minus its last TLV. */
    INT32 n = qcom_see_build_suid_qmi_req(frame, sizeof frame, 7u, "accel", 0, 0, 0, 1);
    CHECK(n == 58);
    CHECK(qcom_see_le16(frame + 1) == 7u);

    /* ON_CHANGE_CONFIG: 33-byte protobuf + 2-byte length prefix + 3-byte TLV + 7-byte header. */
    n = qcom_see_build_onchange_qmi_req(frame, sizeof frame, 2u, 0);
    CHECK(n == 45);
    CHECK(qcom_see_le16(frame + 5) == 38u);
    CHECK(qcom_see_le16(frame + 10) == 33u);
    CHECK(frame[43] == 0x22u && frame[44] == 0x00u);

    /* SENSOR_CONFIG at 50 Hz: 40-byte protobuf, 42-byte TLV, 45-byte body. */
    n = qcom_see_build_stream_qmi_req(frame, sizeof frame, 3u, QCOM_SEE_RATE_50HZ, 0);
    CHECK(n == 52);
    CHECK(qcom_see_le16(frame + 5) == 45u);
    CHECK(qcom_see_le16(frame + 10) == 40u);
    CHECK(frame[47] == 0x0Du);
    CHECK(qcom_see_le32(frame + 48) == QCOM_SEE_RATE_50HZ);

    CHECK(qcom_see_build_suid_qmi_req(frame, 57, 1u, "accel", 0, 0, 0, 1) == QcomSeeSpace);
    CHECK(qcom_see_build_onchange_qmi_req(frame, 44, 1u, 0) == QcomSeeSpace);
}

void test_qmiEncoder()
{
    UINT8 payload[8] = {0xDE, 0xAD, 0xBE, 0xEF, 0x01, 0x02, 0x03, 0x04};
    UINT8 frame[128];

    /* No jumbo TLV. */
    INT32 n = qcom_qmi_encode_sns_req(frame, sizeof frame, 0x1234u, 0x0020u,
                                      payload, sizeof payload, 0);
    CHECK(n == 7 + 3 + 2 + 8);
    CHECK(qcom_see_le16(frame + 1) == 0x1234u);
    CHECK(qcom_see_le16(frame + 3) == 0x0020u);
    CHECK(qcom_see_le16(frame + 5) == 13u);
    CHECK(frame[7] == 0x01u);
    CHECK(qcom_see_le16(frame + 8) == 10u);
    CHECK(qcom_see_le16(frame + 10) == 8u);
    CHECK(std::memcmp(frame + 12, payload, sizeof payload) == 0);

    /* With jumbo TLV. */
    n = qcom_qmi_encode_sns_req(frame, sizeof frame, 0x1234u, 0x0020u,
                                payload, sizeof payload, 1);
    CHECK(n == 7 + 3 + 2 + 8 + 4);
    CHECK(frame[20] == 0x10u);
    CHECK(qcom_see_le16(frame + 21) == 1u);
    CHECK(frame[23] == 0x01u);

    /* Empty payload: TLV length 2, no bytes after the prefix. */
    n = qcom_qmi_encode_sns_req(frame, sizeof frame, 1u, 0x0020u, 0, 0u, 1);
    CHECK(n == 16);
    CHECK(qcom_see_le16(frame + 8) == 2u);

    CHECK(qcom_qmi_encode_sns_req(0, sizeof frame, 1, 0x20, payload, 8, 0) == QcomSeeArgument);
    CHECK(qcom_qmi_encode_sns_req(frame, sizeof frame, 1, 0x20, 0, 1, 0) == QcomSeeArgument);
    CHECK(qcom_qmi_encode_sns_req(frame, 19, 1, 0x20, payload, 8, 0) == QcomSeeSpace);
    CHECK(qcom_qmi_encode_sns_req(frame, sizeof frame, 1, 0x20, payload,
                                  (UINTN)QCOM_SEE_QMI_MAX_PAYLOAD + 1u, 0) == QcomSeeLength);
}

/* ---------------------------------------------------------------------------------------------
 * 4. Pure-integer IEEE-754 conversion
 * ------------------------------------------------------------------------------------------- */
void test_f32ToMilli()
{
    /* Values from the research, then rounding, saturation and the special classes. */
    CHECK(qcom_see_f32_to_milli(0x411CE80Au) == 9807);       /*  9.80665  */
    CHECK(qcom_see_f32_to_milli(0xBF800000u) == -1000);      /* -1.0      */
    CHECK(qcom_see_f32_to_milli(0x00000000u) == 0);
    CHECK(qcom_see_f32_to_milli(0x80000000u) == 0);          /* -0.0      */
    CHECK(qcom_see_f32_to_milli(0x43960000u) == 300000);     /* 300.0     */
    CHECK(qcom_see_f32_to_milli(0x3F800000u) == 1000);       /*  1.0      */
    CHECK(qcom_see_f32_to_milli(0xC3960000u) == -300000);    /* -300.0    */
    CHECK(qcom_see_f32_to_milli(0x3F000000u) == 500);        /*  0.5      */
    CHECK(qcom_see_f32_to_milli(0xBB000000u) == -2);         /* -0.001953125 -> 2 */
    CHECK(qcom_see_f32_to_milli(0x447A0000u) == 1000000);    /* 1000.0    */
    CHECK(qcom_see_f32_to_milli(0x4B189680u) == 2000000000); /* 1e7 -> clamp        */
    CHECK(qcom_see_f32_to_milli(0xCB189680u) == -2000000000);/* -1e7 -> clamp       */
    CHECK(qcom_see_f32_to_milli(0x7F800000u) == 0);          /* +Inf     */
    CHECK(qcom_see_f32_to_milli(0xFF800000u) == 0);          /* -Inf     */
    CHECK(qcom_see_f32_to_milli(0x7FC00000u) == 0);          /* NaN      */
    CHECK(qcom_see_f32_to_milli(0x7FFFFFFFu) == 0);          /* NaN      */
    CHECK(qcom_see_f32_to_milli(0x00000001u) == 0);          /* subnormal */
    CHECK(qcom_see_f32_to_milli(0x00800000u) == 0);          /* min normal */
}

/* ---------------------------------------------------------------------------------------------
 * 5. QMI decoders
 * ------------------------------------------------------------------------------------------- */

/* Appends one TLV; returns the new offset. */
UINTN appendTlv(UINT8 *buf, UINTN pos, UINT8 type, const UINT8 *value, UINT16 len)
{
    buf[pos++] = type;
    qcom_see_put_le16(buf + pos, len);
    pos += 2u;
    for (UINT16 i = 0; i < len; ++i) buf[pos++] = value[i];
    return pos;
}

void test_qmiResponse()
{
    UINT8 buf[128];
    UINTN pos = 0u;
    UINTN lenPos;
    QcomQmiSnsResp resp;

    buf[pos++] = QCOM_SEE_QMI_CTRL_RESP;
    qcom_see_put_le16(buf + pos, 0x1234u); pos += 2u;
    qcom_see_put_le16(buf + pos, QCOM_SEE_QMI_MSG_SNS_CLIENT_RESP); pos += 2u;
    lenPos = pos;
    pos += 2u;

    {   /* mandatory qmi_response_type_v01: result 0, error 7 */
        UINT8 v[4];
        qcom_see_put_le16(v, 0u);
        qcom_see_put_le16(v + 2, 7u);
        pos = appendTlv(buf, pos, QCOM_SEE_QMI_TLV_RESPONSE, v, 4u);
    }
    {   /* optional client_id */
        UINT8 v[8];
        qcom_see_put_le64(v, 0x1122334455667788ULL);
        pos = appendTlv(buf, pos, QCOM_SEE_QMI_TLV_CLIENT_ID, v, 8u);
    }
    {   /* optional sns_result */
        UINT8 v[4];
        qcom_see_put_le32(v, 0xDEADBEEFu);
        pos = appendTlv(buf, pos, QCOM_SEE_QMI_TLV_SNS_RESULT, v, 4u);
    }
    {   /* unknown TLV, must be skipped */
        UINT8 v[2] = {0xAA, 0xBB};
        pos = appendTlv(buf, pos, 0x33u, v, 2u);
    }
    qcom_see_put_le16(buf + lenPos, (UINT16)(pos - QCOM_SEE_QMI_HDR_BYTES));

    INT32 rc = qcom_qmi_decode_sns_resp(buf, pos, &resp);
    CHECK(rc == QcomSeeOk);
    CHECK(resp.txnId == 0x1234u);
    CHECK(resp.msgId == QCOM_SEE_QMI_MSG_SNS_CLIENT_RESP);
    CHECK(resp.result == 0u);
    CHECK(resp.error == 7u);
    CHECK(resp.hasClientId == 1);
    CHECK(resp.clientId == 0x1122334455667788ULL);
    CHECK(resp.hasSnsResult == 1);
    CHECK(resp.snsResult == 0xDEADBEEFu);

    /* Wrong direction, short frame, body past the buffer. */
    buf[0] = QCOM_SEE_QMI_CTRL_REQ;
    CHECK(qcom_qmi_decode_sns_resp(buf, pos, &resp) == QcomSeeType);
    buf[0] = QCOM_SEE_QMI_CTRL_RESP;
    CHECK(qcom_qmi_decode_sns_resp(buf, 6u, &resp) == QcomSeeShort);
    {
        UINT8 saved[2];
        saved[0] = buf[lenPos];
        saved[1] = buf[lenPos + 1u];
        qcom_see_put_le16(buf + lenPos, (UINT16)(pos));
        CHECK(qcom_qmi_decode_sns_resp(buf, pos, &resp) == QcomSeeLength);
        qcom_see_put_le16(buf + lenPos, (UINT16)((saved[1] << 8) | saved[0]));
    }
    CHECK(qcom_qmi_decode_sns_resp(0, pos, &resp) == QcomSeeArgument);
    CHECK(qcom_qmi_decode_sns_resp(buf, pos, 0) == QcomSeeArgument);

    /* A response without its mandatory TLV is rejected rather than reported as success. */
    {
        UINT8 bare[16];
        UINTN p = 0u;
        bare[p++] = QCOM_SEE_QMI_CTRL_RESP;
        qcom_see_put_le16(bare + p, 1u); p += 2u;
        qcom_see_put_le16(bare + p, 0x0020u); p += 2u;
        const UINTN lp = p;
        p += 2u;
        {
            UINT8 v[4] = {1, 0, 0, 0};
            p = appendTlv(bare, p, QCOM_SEE_QMI_TLV_CLIENT_ID, v, 4u);
        }
        qcom_see_put_le16(bare + lp, (UINT16)(p - 7u));
        CHECK(qcom_qmi_decode_sns_resp(bare, p, &resp) == QcomSeeLength);
    }
}

/* Defect A pin. An indication carries its client_id in TLV **0x01** and its protobuf in TLV
 * 0x02 (sns_client_report_ind: `uint64 client_id = 1; bytes msg = 2;`). 0x10 is the RESPONSE
 * client_id -- decoding an IND with it silently answered hasClientId = 0 on every report, which
 * is exactly what made the S3-1 device round unable to tell a registry handshake from silence. */
void test_indClientIdTlv()
{
    const UINT8 body[4] = {0xAA, 0xBB, 0xCC, 0xDD};
    UINT8 buf[64];
    UINTN pos = 0u;
    UINTN lenPos;
    QcomQmiSnsInd ind;

    CHECK(QCOM_SEE_QMI_TLV_IND_CLIENT_ID == 0x01u);
    CHECK(QCOM_SEE_QMI_TLV_IND_PAYLOAD == 0x02u);
    CHECK(QCOM_SEE_QMI_TLV_CLIENT_ID == 0x10u); /* the RESPONSE spelling is unchanged */

    buf[pos++] = QCOM_SEE_QMI_CTRL_IND;
    qcom_see_put_le16(buf + pos, 0x0007u); pos += 2u;
    qcom_see_put_le16(buf + pos, QCOM_SEE_QMI_MSG_SNS_CLIENT_REPORT_IND); pos += 2u;
    lenPos = pos;
    pos += 2u;
    {
        UINT8 v[8];
        qcom_see_put_le64(v, 0x1122334455667788ULL);
        pos = appendTlv(buf, pos, QCOM_SEE_QMI_TLV_IND_CLIENT_ID, v, 8u);
    }
    {
        UINT8 v[2 + sizeof body];
        qcom_see_put_le16(v, (UINT16)sizeof body);
        for (UINTN b = 0u; b < sizeof body; ++b) v[2u + b] = body[b];
        pos = appendTlv(buf, pos, QCOM_SEE_QMI_TLV_IND_PAYLOAD, v, (UINT16)(2u + sizeof body));
    }
    qcom_see_put_le16(buf + lenPos, (UINT16)(pos - QCOM_SEE_QMI_HDR_BYTES));

    CHECK(qcom_qmi_decode_sns_ind(buf, pos, &ind) == QcomSeeOk);
    CHECK(ind.hasClientId == 1);
    CHECK(ind.clientId == 0x1122334455667788ULL);
    CHECK(ind.payloadLen == (UINT32)sizeof body);
    CHECK(std::memcmp(ind.payload, body, sizeof body) == 0);

    /* The same frame with the old 0x10 TLV: it is *not* a client_id here, it is unknown and
     * skipped (forward compatibility), so the report still decodes with hasClientId = 0. */
    {
        UINT8 old[64];
        UINTN p = 0u;
        UINTN lp;
        old[p++] = QCOM_SEE_QMI_CTRL_IND;
        qcom_see_put_le16(old + p, 0x0008u); p += 2u;
        qcom_see_put_le16(old + p, QCOM_SEE_QMI_MSG_SNS_CLIENT_REPORT_IND); p += 2u;
        lp = p;
        p += 2u;
        {
            UINT8 v[8];
            qcom_see_put_le64(v, 0x1122334455667788ULL);
            p = appendTlv(old, p, QCOM_SEE_QMI_TLV_CLIENT_ID, v, 8u);
        }
        {
            UINT8 v[2 + sizeof body];
            qcom_see_put_le16(v, (UINT16)sizeof body);
            for (UINTN b = 0u; b < sizeof body; ++b) v[2u + b] = body[b];
            p = appendTlv(old, p, QCOM_SEE_QMI_TLV_IND_PAYLOAD, v, (UINT16)(2u + sizeof body));
        }
        qcom_see_put_le16(old + lp, (UINT16)(p - QCOM_SEE_QMI_HDR_BYTES));

        CHECK(qcom_qmi_decode_sns_ind(old, p, &ind) == QcomSeeOk);
        CHECK(ind.hasClientId == 0);
        CHECK(ind.clientId == 0u);
    }
}

void test_qmiIndication()
{
    const UINT8 body[6] = {0xDE, 0xAD, 0xBE, 0xEF, 0x01, 0x02};
    UINT8 buf[128];
    QcomQmiSnsInd ind;

    for (UINT32 i = 0; i < 2u; ++i) {
        UINTN pos = 0u;
        UINTN lenPos;
        const UINT16 msgId = i == 0u ? QCOM_SEE_QMI_MSG_SNS_CLIENT_REPORT_IND
                                     : QCOM_SEE_QMI_MSG_SNS_CLIENT_JUMBO_REPORT_IND;
        buf[pos++] = QCOM_SEE_QMI_CTRL_IND;
        qcom_see_put_le16(buf + pos, 0x0042u); pos += 2u;
        qcom_see_put_le16(buf + pos, msgId); pos += 2u;
        lenPos = pos;
        pos += 2u;
        {
            UINT8 v[8];
            qcom_see_put_le64(v, 0x0102030405060708ULL);
            pos = appendTlv(buf, pos, QCOM_SEE_QMI_TLV_IND_CLIENT_ID, v, 8u);
        }
        {
            UINT8 v[2 + sizeof body];
            qcom_see_put_le16(v, (UINT16)sizeof body);
            for (UINTN b = 0u; b < sizeof body; ++b) v[2u + b] = body[b];
            pos = appendTlv(buf, pos, QCOM_SEE_QMI_TLV_IND_PAYLOAD, v,
                            (UINT16)(2u + sizeof body));
        }
        qcom_see_put_le16(buf + lenPos, (UINT16)(pos - QCOM_SEE_QMI_HDR_BYTES));

        const INT32 rc = qcom_qmi_decode_sns_ind(buf, pos, &ind);
        CHECK(rc == QcomSeeOk);
        CHECK(ind.ctrlFlag == QCOM_SEE_QMI_CTRL_IND);
        CHECK(ind.txnId == 0x0042u);
        CHECK(ind.msgId == msgId);
        CHECK(ind.hasClientId == 1);
        CHECK(ind.clientId == 0x0102030405060708ULL);
        CHECK(ind.payloadLen == 6u);
        CHECK(ind.copied == 6u);
        CHECK(ind.truncated == 0);
        CHECK(std::memcmp(ind.payload, body, sizeof body) == 0);

        /* Wrong direction and a msg_id this message does not own. */
        buf[0] = QCOM_SEE_QMI_CTRL_RESP;
        CHECK(qcom_qmi_decode_sns_ind(buf, pos, &ind) == QcomSeeType);
        buf[0] = QCOM_SEE_QMI_CTRL_IND;
        qcom_see_put_le16(buf + 3, 0x0023u);
        CHECK(qcom_qmi_decode_sns_ind(buf, pos, &ind) == QcomSeeType);
        qcom_see_put_le16(buf + 3, msgId);
    }

    /* Payload length that does not fit inside its own TLV. */
    {
        UINT8 bad[32];
        UINTN p = 0u;
        bad[p++] = QCOM_SEE_QMI_CTRL_IND;
        qcom_see_put_le16(bad + p, 1u); p += 2u;
        qcom_see_put_le16(bad + p, 0x0021u); p += 2u;
        const UINTN lp = p;
        p += 2u;
        {
            UINT8 v[4] = {0x10, 0x00, 0xAA, 0xBB};   /* claims 16 bytes, TLV has 4 */
            p = appendTlv(bad, p, QCOM_SEE_QMI_TLV_IND_PAYLOAD, v, 4u);
        }
        qcom_see_put_le16(bad + lp, (UINT16)(p - 7u));
        CHECK(qcom_qmi_decode_sns_ind(bad, p, &ind) == QcomSeeLength);
    }

    /* A payload TLV too short to hold the u16 prefix. */
    {
        UINT8 bad[16];
        UINTN p = 0u;
        bad[p++] = QCOM_SEE_QMI_CTRL_IND;
        qcom_see_put_le16(bad + p, 1u); p += 2u;
        qcom_see_put_le16(bad + p, 0x0021u); p += 2u;
        const UINTN lp = p;
        p += 2u;
        {
            const UINT8 one[1] = {0x00};
            p = appendTlv(bad, p, QCOM_SEE_QMI_TLV_IND_PAYLOAD, one, 1u);
        }
        qcom_see_put_le16(bad + lp, (UINT16)(p - 7u));
        CHECK(qcom_qmi_decode_sns_ind(bad, p, &ind) == QcomSeeLength);
    }
    CHECK(qcom_qmi_decode_sns_ind(0, 16, &ind) == QcomSeeArgument);
}

/* A report larger than the decoder's buffer is truncated, not rejected. */
void test_indicationTruncation()
{
    UINT8 buf[400];
    QcomQmiSnsInd ind;
    UINTN pos = 0u;
    UINTN lenPos;
    const UINT16 payloadLen = 300u;

    buf[pos++] = QCOM_SEE_QMI_CTRL_IND;
    qcom_see_put_le16(buf + pos, 9u); pos += 2u;
    qcom_see_put_le16(buf + pos, QCOM_SEE_QMI_MSG_SNS_CLIENT_JUMBO_REPORT_IND); pos += 2u;
    lenPos = pos;
    pos += 2u;
    {
        UINT8 v[2 + 300];
        qcom_see_put_le16(v, payloadLen);
        for (UINT16 i = 0; i < payloadLen; ++i) v[2u + i] = (UINT8)(i & 0xFFu);
        pos = appendTlv(buf, pos, QCOM_SEE_QMI_TLV_IND_PAYLOAD, v, (UINT16)(2u + payloadLen));
    }
    qcom_see_put_le16(buf + lenPos, (UINT16)(pos - QCOM_SEE_QMI_HDR_BYTES));

    CHECK(qcom_qmi_decode_sns_ind(buf, pos, &ind) == QcomSeeOk);
    CHECK(ind.payloadLen == payloadLen);
    CHECK(ind.copied == QCOM_SEE_IND_PAYLOAD_MAX);
    CHECK(ind.truncated == 1);
    CHECK(ind.payload[0] == 0u && ind.payload[255] == 255u);
}

/* ---------------------------------------------------------------------------------------------
 * 6. Protobuf decoders
 * ------------------------------------------------------------------------------------------- */

/* Builds one events entry: fixed32 msg_id, fixed64 timestamp, bytes payload, optional
 * unknown field. */
UINTN buildEvent(UINT8 *dst, UINT32 msgId, UINT64 timestamp, const UINT8 *payload,
                 UINTN payloadLen, bool withUnknown)
{
    UINTN p = 0u;
    INT32 vn;

    dst[p++] = 0x0Du;
    qcom_see_put_le32(dst + p, msgId);
    p += 4u;
    dst[p++] = 0x11u;
    qcom_see_put_le64(dst + p, timestamp);
    p += 8u;
    if (payloadLen > 0u) {
        dst[p++] = 0x1Au;
        vn = qcom_see_put_varint(dst + p, 128u, (UINT64)payloadLen);
        if (vn < 0) return 0u;
        p += (UINTN)vn;
        for (UINTN i = 0u; i < payloadLen; ++i) dst[p++] = payload[i];
    }
    if (withUnknown) {
        dst[p++] = 0x28u;   /* field 5, varint */
        dst[p++] = 0x7Fu;
    }
    return p;
}

void test_eventMessage()
{
    UINT8 pb[256];
    UINTN p = 0u;
    const UINT8 sensorPayload[4] = {0x08, 0x01, 0x10, 0x02};
    QcomSeeSuid suid;
    QcomSeeEvent events[2];
    UINTN count = 0u;

    /* suid message: 0A 12 09 <low> 11 <high> */
    pb[p++] = 0x0Au;
    pb[p++] = 0x12u;
    pb[p++] = 0x09u;
    qcom_see_put_le64(pb + p, 0x0011223344556677ULL); p += 8u;
    pb[p++] = 0x11u;
    qcom_see_put_le64(pb + p, 0x8899AABBCCDDEEFFULL); p += 8u;
    pb[p++] = 0x28u;  /* unknown top-level field 5 */
    pb[p++] = 0x2Au;

    {
        UINT8 nested[64];
        UINTN nn = buildEvent(nested, QCOM_SEE_MSG_SENSOR_EVENT, 0x0123456789ABCDEFULL,
                              sensorPayload, sizeof sensorPayload, true);
        pb[p++] = 0x12u;
        const INT32 vn = qcom_see_put_varint(pb + p, sizeof pb - p, (UINT64)nn);
        CHECK(vn == 1);
        p += (UINTN)vn;
        for (UINTN i = 0u; i < nn; ++i) pb[p++] = nested[i];
    }
    {
        UINT8 nested[64];
        UINTN nn = buildEvent(nested, QCOM_SEE_MSG_SUID_DONE, 0x10ULL, 0, 0u, false);
        pb[p++] = 0x12u;
        const INT32 vn = qcom_see_put_varint(pb + p, sizeof pb - p, (UINT64)nn);
        CHECK(vn == 1);
        p += (UINTN)vn;
        for (UINTN i = 0u; i < nn; ++i) pb[p++] = nested[i];
    }

    INT32 rc = qcom_see_decode_event_msg(pb, p, &suid, events, 2u, &count);
    CHECK(rc == QcomSeeOk);
    CHECK(count == 2u);
    CHECK(suid.low == 0x0011223344556677ULL);
    CHECK(suid.high == 0x8899AABBCCDDEEFFULL);
    CHECK(events[0].msgId == QCOM_SEE_MSG_SENSOR_EVENT);
    CHECK(events[0].timestamp == 0x0123456789ABCDEFULL);
    CHECK(events[0].payloadLen == sizeof sensorPayload);
    CHECK(std::memcmp(events[0].payload, sensorPayload, sizeof sensorPayload) == 0);
    CHECK(events[1].msgId == QCOM_SEE_MSG_SUID_DONE);
    CHECK(events[1].timestamp == 0x10ULL);
    CHECK(events[1].payloadLen == 0u);

    /* maxEvents smaller than the message: the first N are decoded and Range is reported. */
    count = 99u;
    rc = qcom_see_decode_event_msg(pb, p, 0, events, 1u, &count);
    CHECK(rc == QcomSeeRange);
    CHECK(count == 1u);
    CHECK(events[0].msgId == QCOM_SEE_MSG_SENSOR_EVENT);

    /* maxEvents 0 with a null array still parses the frame. */
    count = 99u;
    rc = qcom_see_decode_event_msg(pb, p, 0, 0, 0u, &count);
    CHECK(rc == QcomSeeRange);
    CHECK(count == 0u);

    CHECK(qcom_see_decode_event_msg(0, p, &suid, events, 2u, &count) == QcomSeeArgument);
    CHECK(qcom_see_decode_event_msg(pb, p, &suid, 0, 1u, &count) == QcomSeeArgument);
    CHECK(qcom_see_decode_event_msg(pb, p, &suid, events, 2u, 0) == QcomSeeArgument);

    /* A frame cut anywhere in the middle is a length error, never a read past the end. */
    CHECK(qcom_see_decode_event_msg(pb, 6u, &suid, events, 2u, &count) == QcomSeeLength);
    CHECK(qcom_see_decode_event_msg(pb, p - 2u, &suid, events, 2u, &count) == QcomSeeLength);
}

void test_suidEvent()
{
    QcomSeeSuidList list;
    UINT8 pb[512];
    UINTN p = 0u;

    pb[p++] = 0x0Au;
    pb[p++] = 0x05u;
    for (UINTN i = 0u; i < sizeof kAccel; ++i) pb[p++] = kAccel[i];

    for (UINT32 i = 0u; i < 2u; ++i) {
        pb[p++] = 0x12u;
        pb[p++] = 0x12u;
        pb[p++] = 0x09u;
        qcom_see_put_le64(pb + p, 0x1111111111111111ULL * (UINT64)(i + 1u)); p += 8u;
        pb[p++] = 0x11u;
        qcom_see_put_le64(pb + p, 0x2222222222222222ULL * (UINT64)(i + 1u)); p += 8u;
    }
    pb[p++] = 0x28u;   /* unknown field, skipped */
    pb[p++] = 0x01u;

    INT32 rc = qcom_see_decode_suid_event(pb, p, &list);
    CHECK(rc == QcomSeeOk);
    CHECK(list.count == 2u);
    CHECK(std::strcmp(list.dataType, "accel") == 0);
    CHECK(list.suid[0].low == 0x1111111111111111ULL);
    CHECK(list.suid[0].high == 0x2222222222222222ULL);
    CHECK(list.suid[1].low == 0x2222222222222222ULL);
    CHECK(list.suid[1].high == 0x4444444444444444ULL);

    /* Nine SUIDs: the first eight are kept and Range says more arrived. */
    {
        UINT8 many[512];
        UINTN q = 0u;
        many[q++] = 0x0Au;
        many[q++] = 0x05u;
        for (UINTN i = 0u; i < sizeof kAccel; ++i) many[q++] = kAccel[i];
        for (UINT32 i = 0u; i < 9u; ++i) {
            many[q++] = 0x12u;
            many[q++] = 0x12u;
            many[q++] = 0x09u;
            qcom_see_put_le64(many + q, (UINT64)(i + 1u)); q += 8u;
            many[q++] = 0x11u;
            qcom_see_put_le64(many + q, (UINT64)(0x10u + i)); q += 8u;
        }
        CHECK(qcom_see_decode_suid_event(many, q, &list) == QcomSeeRange);
        CHECK(list.count == QCOM_SEE_SUID_MAX);
        CHECK(list.suid[7].low == 8u);
    }

    /* A long data type is truncated to DATATYPE_MAX-1 bytes plus NUL. */
    {
        UINT8 longName[64];
        UINTN q = 0u;
        longName[q++] = 0x0Au;
        longName[q++] = 40u;
        for (UINTN i = 0u; i < 40u; ++i) longName[q++] = (UINT8)('a' + (i % 26u));
        CHECK(qcom_see_decode_suid_event(longName, q, &list) == QcomSeeOk);
        CHECK(std::strlen(list.dataType) == QCOM_SEE_DATATYPE_MAX - 1u);
    }

    /* Truncated / null. */
    CHECK(qcom_see_decode_suid_event(pb, 3u, &list) == QcomSeeLength);
    CHECK(qcom_see_decode_suid_event(0, p, &list) == QcomSeeArgument);
    CHECK(qcom_see_decode_suid_event(pb, p, 0) == QcomSeeArgument);
}

void test_sensorEvent()
{
    QcomSeeSensorSample sample;

    /* Unpacked: three fixed32 words plus a status varint. */
    {
        UINT8 pb[32];
        UINTN p = 0u;
        pb[p++] = 0x0Du; qcom_see_put_le32(pb + p, 0x411CE80Au); p += 4u;   /*  9.80665 */
        pb[p++] = 0x0Du; qcom_see_put_le32(pb + p, 0xBF800000u); p += 4u;   /* -1.0     */
        pb[p++] = 0x0Du; qcom_see_put_le32(pb + p, 0x00000000u); p += 4u;   /*  0.0     */
        pb[p++] = 0x10u; pb[p++] = 0x03u;
        CHECK(qcom_see_decode_sensor_event(pb, p, &sample) == QcomSeeOk);
        CHECK(sample.count == 3u);
        CHECK(sample.status == 3u);
        CHECK(sample.rawF32[0] == 0x411CE80Au);
        CHECK(sample.milli[0] == 9807);
        CHECK(sample.milli[1] == -1000);
        CHECK(sample.milli[2] == 0);
    }

    /* Packed: tag 0x0A, byte length, then the same three little-endian words. */
    {
        UINT8 pb[32];
        UINTN p = 0u;
        pb[p++] = 0x0Au;
        pb[p++] = 0x0Cu;
        qcom_see_put_le32(pb + p, 0x411CE80Au); p += 4u;
        qcom_see_put_le32(pb + p, 0xBF800000u); p += 4u;
        qcom_see_put_le32(pb + p, 0x00000000u); p += 4u;
        pb[p++] = 0x10u; pb[p++] = 0x05u;
        CHECK(qcom_see_decode_sensor_event(pb, p, &sample) == QcomSeeOk);
        CHECK(sample.count == 3u);
        CHECK(sample.status == 5u);
        CHECK(sample.milli[0] == 9807);
        CHECK(sample.milli[1] == -1000);
        CHECK(sample.milli[2] == 0);
    }

    /* Mixed encodings are legal protobuf and must accumulate, not replace. */
    {
        UINT8 pb[32];
        UINTN p = 0u;
        pb[p++] = 0x0Du; qcom_see_put_le32(pb + p, 0x43960000u); p += 4u;   /* 300.0 */
        pb[p++] = 0x0Au; pb[p++] = 0x04u;
        qcom_see_put_le32(pb + p, 0xC3960000u); p += 4u;                    /* -300.0 */
        CHECK(qcom_see_decode_sensor_event(pb, p, &sample) == QcomSeeOk);
        CHECK(sample.count == 2u);
        CHECK(sample.milli[0] == 300000);
        CHECK(sample.milli[1] == -300000);
    }

    /* Packed length that is not a whole number of floats. */
    {
        const UINT8 bad[5] = {0x0Au, 0x03u, 0xAA, 0xBB, 0xCC};
        CHECK(qcom_see_decode_sensor_event(bad, sizeof bad, &sample) == QcomSeeLength);
    }

    /* Unknown field between samples, then a fresh decode resets nothing stale. */
    {
        UINT8 pb[40];
        UINTN p = 0u;
        pb[p++] = 0x0Du; qcom_see_put_le32(pb + p, 0x3F800000u); p += 4u;
        pb[p++] = 0x20u; pb[p++] = 0x7Fu;      /* field 4 varint */
        pb[p++] = 0x10u; pb[p++] = 0x81u; pb[p++] = 0x00u;   /* status 1 as a 2-byte varint */
        CHECK(qcom_see_decode_sensor_event(pb, p, &sample) == QcomSeeOk);
        CHECK(sample.count == 1u);
        CHECK(sample.status == 1u);
        CHECK(sample.milli[0] == 1000);
        CHECK(sample.milli[1] == 0);
    }

    CHECK(qcom_see_decode_sensor_event(0, 4, &sample) == QcomSeeArgument);
    CHECK(qcom_see_decode_sensor_event((const UINT8 *)"\x0D\x00", 2, &sample) == QcomSeeLength);
}

/* ---------------------------------------------------------------------------------------------
 * 7. Hostile inputs shared by the protobuf layer
 * ------------------------------------------------------------------------------------------- */
void test_hostileInputs()
{
    QcomSeeEvent events[1];
    QcomSeeSuid suid;
    UINTN count = 0u;

    /* Ten continuation bytes: the 64-bit varint would overflow, so decoding stops. */
    {
        const UINT8 bomb[12] = {0x0Au, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
                                0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x01};
        CHECK(qcom_see_decode_event_msg(bomb, sizeof bomb, &suid, events, 1u, &count) ==
              QcomSeeLength);
    }
    /* Group wire types are not part of SEE and are refused. */
    {
        const UINT8 group[2] = {0x0Bu, 0x00};   /* field 1, wire type 3 */
        CHECK(qcom_see_decode_event_msg(group, sizeof group, &suid, events, 1u, &count) ==
              QcomSeeLength);
    }
    /* Field number 0 is illegal. */
    {
        const UINT8 zero[2] = {0x00, 0x00};
        CHECK(qcom_see_decode_event_msg(zero, sizeof zero, &suid, events, 1u, &count) ==
              QcomSeeLength);
    }
    /* A length prefix that claims more than the buffer holds. */
    {
        const UINT8 longField[4] = {0x0Au, 0x7Fu, 0xAA, 0xBB};
        CHECK(qcom_see_decode_event_msg(longField, sizeof longField, &suid, events, 1u, &count) ==
              QcomSeeLength);
    }
    /* A fixed32 with only two bytes left. */
    {
        UINT8 shortEvent[8];
        shortEvent[0] = 0x12u;
        shortEvent[1] = 0x05u;
        shortEvent[2] = 0x0Du;
        shortEvent[3] = 0x01u;
        CHECK(qcom_see_decode_event_msg(shortEvent, 4u, 0, events, 1u, &count) ==
              QcomSeeLength);
    }
}

} /* namespace */

int main()
{
    test_constants();
    test_goldenFrame();
    test_suidReqEncodings();
    test_sensorConfig();
    test_clientReqForms();
    test_wrappers();
    test_qmiEncoder();
    test_f32ToMilli();
    test_qmiResponse();
    test_indClientIdTlv();
    test_qmiIndication();
    test_indicationTruncation();
    test_eventMessage();
    test_suidEvent();
    test_sensorEvent();
    test_hostileInputs();

    if (gFail != 0) {
        std::printf("sensors_see_test: %d failure(s), %d check(s) passed\n", gFail, gPass);
        return 1;
    }
    std::printf("sensors_see_test: PASS (%d checks)\n", gPass);
    return 0;
}

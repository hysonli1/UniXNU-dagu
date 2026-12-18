/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host test of the FastRPC wire format (package/soc/Qcom/ipc/QcomFastRpc.h).
 *
 * No hardware, no IOKit, no allocation: this is the byte-level agreement between the header
 * and the DSP sink that the S3-FastRPC bring-up depends on. Every section pins something a
 * wrong answer would silently break:
 *
 *   1. Constants -- the channel name/intent geometry fdt.dts:7117-7121 declares, the static
 *      handle numbering, the domain/PD numbers, and the fact that one 100-byte intent really
 *      does hold one 40-byte message plus a 24-byte reply;
 *   2. smq_msg -- two 40-byte golden frames written out byte for byte (the
 *      INIT_ATTACH_SNS one at handle 1, sc 0x00010000, pd 2 in the ctx), then a decode
 *      round-trip and every rejected length;
 *   3. smq_invoke_rsp / rspv2 -- the 12-byte reply, a padded 16-byte one, the 24-byte v2
 *      reply, and the 24-byte reply whose version word is *not* 2 (it must fall back to v1
 *      instead of inventing flags), plus the too-short rejections;
 *   4. metadata -- the three consecutive arrays byte for byte: remote_arg, invoke_buf (a
 *      zero-length argument gets num=0/pgidx=0 and no phy_page entry), phy_page with a
 *      cross-page span, the untouched tail past the returned used count, the aligned page
 *      size, and the [0x80000000, 0xF8000000) pool helper;
 *   5. the packed sc word -- the four frozen values against their exact hex, field round-trips
 *      across the whole field range, and the generic invocation spec that checks its own
 *      nargs against SC_TOTAL_BUFS.
 *
 * Built with -Wall -Wextra -Werror and ASan/UBSan; C++20 here, the header itself is C11. */
#include "QcomFastRpc.h"
#include "QcomGlink.h"

#include <cstdio>
#include <cstring>

static int g_checks;
static int g_failures;

#define CHECK(cond)                                                            \
    do {                                                                       \
        ++g_checks;                                                            \
        if (!(cond)) {                                                         \
            ++g_failures;                                                      \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);        \
        }                                                                      \
    } while (0)

#define CHECK_U32(got, want)                                                   \
    do {                                                                       \
        ++g_checks;                                                            \
        if ((UINT32)(got) != (UINT32)(want)) {                                 \
            ++g_failures;                                                      \
            std::printf("FAIL %s:%d: %s = 0x%x, want 0x%x\n", __FILE__,        \
                        __LINE__, #got, (unsigned)(got), (unsigned)(want));    \
        }                                                                      \
    } while (0)

#define CHECK_U64(got, want)                                                   \
    do {                                                                       \
        ++g_checks;                                                            \
        if ((UINT64)(got) != (UINT64)(want)) {                                 \
            ++g_failures;                                                      \
            std::printf("FAIL %s:%d: %s = 0x%llx, want 0x%llx\n", __FILE__,    \
                        __LINE__, #got, (unsigned long long)(got),             \
                        (unsigned long long)(want));                           \
        }                                                                      \
    } while (0)

#define SECTION(name) std::printf("== %s\n", name)

/* ---- Compile-time gates: the frozen numbers, asserted before anything runs ---- */
static_assert(QCOM_FASTRPC_MSG_BYTES == 40u, "smq_msg must be 40 bytes");
static_assert(QCOM_FASTRPC_RSP_V1_BYTES == 12u, "smq_invoke_rsp must be 12 bytes");
static_assert(QCOM_FASTRPC_RSP_V2_BYTES == 24u, "rspv2 must be 24 bytes");
static_assert(QCOM_FASTRPC_PAGE_BYTES == 4096u, "metadata pages are 4 KiB");
static_assert(QCOM_FASTRPC_INTENT_BYTES == 0x64u, "qcom,intents = <0x64 0x40>: 100 bytes");
static_assert(QCOM_FASTRPC_INTENT_COUNT == 0x40u, "qcom,intents = <0x64 0x40>: 64 intents");
static_assert(QCOM_FASTRPC_SC_INIT_ATTACH_SNS == 0x00010000u, "INIT_ATTACH_SNS sc");
static_assert(QCOM_FASTRPC_SC_REMOTECTL_OPEN == 0x00020100u, "REMOTECTL_OPEN sc");
static_assert(QCOM_FASTRPC_SC_LISTENER_INIT2 == 0x03000000u, "LISTENER_INIT2 sc");
static_assert(QCOM_FASTRPC_SC_LISTENER_NEXT2 == 0x04020200u, "LISTENER_NEXT2 sc");
static_assert(QCOM_FASTRPC_SC_TOTAL_BUFS(QCOM_FASTRPC_SC_LISTENER_NEXT2) == 4u,
              "LISTENER_NEXT2 walks two in and two out buffers");
static_assert(QCOM_FASTRPC_SC_MAKEX(7u, 0x1Fu, 0xFFu, 0xFFu, 0xFu, 0xFu) == 0xFFFFFFFFu,
              "every sc field saturates without touching a neighbour");
static_assert(QCOM_FASTRPC_CTX(3u, 2u) == 0x32u, "ctx = index << 4 | pd");
static_assert(QCOM_FASTRPC_CTX(0xFFu, 0xFu) == 0xFFFu, "ctx is 12 significant bits");

/* Helpers mirroring the header's little-endian layout, deliberately independent of it. */
static UINT32 rd32(const UINT8 *p)
{
    return (UINT32)p[0] | ((UINT32)p[1] << 8) | ((UINT32)p[2] << 16) | ((UINT32)p[3] << 24);
}

static UINT64 rd64(const UINT8 *p)
{
    return (UINT64)rd32(p) | ((UINT64)rd32(p + 4) << 32);
}

/* ============================================================================================
 * 1. Constants & channel geometry
 * ============================================================================================ */
static void TestConstants()
{
    SECTION("FastRPC: channel, handle and geometry constants");

    CHECK(std::strcmp(QCOM_FASTRPC_GLINK_CHANNEL, "fastrpcglink-apps-dsp") == 0);
    CHECK(QCOM_FASTRPC_GLINK_CHANNEL[0] != '\0');
    CHECK_U32(QCOM_FASTRPC_INTENT_BYTES, 100u);
    CHECK_U32(QCOM_FASTRPC_INTENT_COUNT, 64u);

    /* One message and one worst-case (24-byte) reply must both fit a single intent; this is
     * the reason a message never carries its metadata inline. */
    CHECK(QCOM_FASTRPC_MSG_BYTES <= QCOM_FASTRPC_INTENT_BYTES);
    CHECK(QCOM_FASTRPC_RSP_V2_BYTES <= QCOM_FASTRPC_INTENT_BYTES);
    CHECK(QCOM_FASTRPC_MSG_BYTES + QCOM_FASTRPC_RSP_V2_BYTES <= QCOM_FASTRPC_INTENT_BYTES);

    /* The GLINK local intent ceiling must cover the channel's DT declaration, or the engine
     * would refuse intent requests 25..64 and stall the sensor PD attach. */
    CHECK(QCOM_FASTRPC_INTENT_COUNT <= (UINT32)QCOM_GLINK_MAX_LOCAL_INTENTS);
    CHECK(QCOM_GLINK_MAX_LOCAL_INTENTS == 72u);

    /* Statically assigned local handles are the four FastRPC creates before the DSP answers. */
    CHECK_U32(QCOM_FASTRPC_HANDLE_REMOTECTL, 0u);
    CHECK_U32(QCOM_FASTRPC_HANDLE_PROCESS_GROUP, 1u);
    CHECK_U32(QCOM_FASTRPC_HANDLE_DSP_UTILS, 2u);
    CHECK_U32(QCOM_FASTRPC_HANDLE_LISTENER, 3u);
    CHECK_U32(QCOM_FASTRPC_REV_REMOTECTL, 0u);
    CHECK_U32(QCOM_FASTRPC_REV_APPS_STD, 1u);
    CHECK_U32(QCOM_FASTRPC_REV_APPS_MEM, 2u);

    /* SLPI is SDSP (domain 2) and its Sensors PD is 2. */
    CHECK_U32(QCOM_FASTRPC_DOMAIN_ADSP, 0u);
    CHECK_U32(QCOM_FASTRPC_DOMAIN_SDSP, 2u);
    CHECK_U32(QCOM_FASTRPC_DOMAIN_CDSP, 3u);
    CHECK_U32(QCOM_FASTRPC_PD_SENSORS, 2u);

    /* The ctx packs the pd in the low nibble and survives a full 8-bit index. */
    CHECK_U64(QCOM_FASTRPC_CTX(0u, 0u), 0ULL);
    CHECK_U64(QCOM_FASTRPC_CTX(1u, QCOM_FASTRPC_PD_SENSORS), 0x12ULL);
    CHECK_U64(QCOM_FASTRPC_CTX(0xFFu, 0xFu), 0xFFFULL);
    /* Out-of-range inputs are masked, not shifted into the neighbouring field. */
    CHECK_U64(QCOM_FASTRPC_CTX(0x1FFu, 0x1Fu), 0xFFFULL);

    /* Field offsets are the wire layout, not struct offsets. */
    CHECK_U32(QCOM_FASTRPC_MSG_OFF_PID, 0u);
    CHECK_U32(QCOM_FASTRPC_MSG_OFF_TID, 4u);
    CHECK_U32(QCOM_FASTRPC_MSG_OFF_CTX, 8u);
    CHECK_U32(QCOM_FASTRPC_MSG_OFF_HANDLE, 16u);
    CHECK_U32(QCOM_FASTRPC_MSG_OFF_SC, 20u);
    CHECK_U32(QCOM_FASTRPC_MSG_OFF_ADDR, 24u);
    CHECK_U32(QCOM_FASTRPC_MSG_OFF_SIZE, 32u);
    CHECK_U32(QCOM_FASTRPC_RSP_OFF_CTX, 0u);
    CHECK_U32(QCOM_FASTRPC_RSP_OFF_RETVAL, 8u);
    CHECK_U32(QCOM_FASTRPC_RSP_OFF_FLAGS, 12u);
    CHECK_U32(QCOM_FASTRPC_RSP_OFF_EARLY_WAKE, 16u);
    CHECK_U32(QCOM_FASTRPC_RSP_OFF_VERSION, 20u);

    /* Metadata entry widths. */
    CHECK_U32(QCOM_FASTRPC_REMOTE_ARG_BYTES, 16u);
    CHECK_U32(QCOM_FASTRPC_INVOKE_BUF_BYTES, 8u);
    CHECK_U32(QCOM_FASTRPC_PHY_PAGE_BYTES, 16u);
    CHECK_U64(qcom_fastrpc_meta_bytes(0u), 0ULL);
    CHECK_U64(qcom_fastrpc_meta_bytes(1u), 40ULL);
    CHECK_U64(qcom_fastrpc_meta_bytes(3u), 120ULL);
    CHECK_U64(qcom_fastrpc_meta_bytes(QCOM_FASTRPC_MAX_ARGS), 480ULL);
}

/* ============================================================================================
 * 2. smq_msg: 40-byte golden frames
 * ============================================================================================ */
static void TestMsgGolden()
{
    SECTION("FastRPC: 40-byte smq_msg golden frames");

    /* The INIT_ATTACH_SNS invocation: handle 1 (PROCESS_GROUP), sc 0x00010000, ctx pd 2,
     * metadata at 0x80000000 / one page. Byte for byte as it goes on the wire. */
    const UINT8 kGoldenAttach[QCOM_FASTRPC_MSG_BYTES] = {
        0x1B, 0x0A, 0x00, 0x00,                         /* +0  pid = 0x00000A1B */
        0x2D, 0x0C, 0x00, 0x00,                         /* +4  tid = 0x00000C2D */
        0x32, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, /* +8  ctx = CTX(3,2)      */
        0x01, 0x00, 0x00, 0x00,                         /* +16 handle = 1          */
        0x00, 0x00, 0x01, 0x00,                         /* +20 sc = 0x00010000     */
        0x00, 0x00, 0x00, 0x80, 0x00, 0x00, 0x00, 0x00, /* +24 addr = 0x80000000   */
        0x00, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, /* +32 size = 0x1000       */
    };

    QcomFastRpcMsg msg;
    msg.pid = 0x00000A1Bu;
    msg.tid = 0x00000C2Du;
    msg.ctx = QCOM_FASTRPC_CTX(3u, QCOM_FASTRPC_PD_SENSORS);
    msg.handle = QCOM_FASTRPC_HANDLE_PROCESS_GROUP;
    msg.sc = QCOM_FASTRPC_SC_INIT_ATTACH_SNS;
    msg.addr = 0x80000000ULL;
    msg.size = 0x1000ULL;

    UINT8 frame[QCOM_FASTRPC_MSG_BYTES];
    std::memset(frame, 0xAA, sizeof(frame));
    CHECK_U32(qcom_fastrpc_encode_msg(frame, sizeof(frame), &msg), 40u);
    CHECK(std::memcmp(frame, kGoldenAttach, sizeof(kGoldenAttach)) == 0);

    /* Every field lands on its own offset when read back independently (a decoder that
     * grouped node/port style fields would disagree here). */
    CHECK_U32(rd32(frame + 0), 0x00000A1Bu);
    CHECK_U32(rd32(frame + 4), 0x00000C2Du);
    CHECK_U64(rd64(frame + 8), 0x32ULL);
    CHECK_U32(rd32(frame + 16), 1u);
    CHECK_U32(rd32(frame + 20), 0x00010000u);
    CHECK_U64(rd64(frame + 24), 0x80000000ULL);
    CHECK_U64(rd64(frame + 32), 0x1000ULL);

    /* Decode round-trip. */
    QcomFastRpcMsg back;
    std::memset(&back, 0, sizeof(back));
    CHECK_U32(qcom_fastrpc_decode_msg(frame, sizeof(frame), &back), 40u);
    CHECK_U32(back.pid, msg.pid);
    CHECK_U32(back.tid, msg.tid);
    CHECK_U64(back.ctx, msg.ctx);
    CHECK_U32(back.handle, msg.handle);
    CHECK_U32(back.sc, msg.sc);
    CHECK_U64(back.addr, msg.addr);
    CHECK_U64(back.size, msg.size);

    /* Second golden: the top of every field, which is where a byte-swap or a truncated
     * 32-bit store shows up. addr 0xF7FFFFFF (last byte inside the pool), size 0x00100000. */
    const UINT8 kGoldenTop[QCOM_FASTRPC_MSG_BYTES] = {
        0xFF, 0xFF, 0xFF, 0xFF,                         /* pid  = 0xFFFFFFFF */
        0x00, 0x00, 0x00, 0x00,                         /* tid  = 0          */
        0xFF, 0x0F, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, /* ctx  = 0xFFF      */
        0xFF, 0xFF, 0xFF, 0xFF,                         /* handle = 0xFFFFFFFF */
        0xFF, 0xFF, 0xFF, 0xFF,                         /* sc     = 0xFFFFFFFF */
        0xFF, 0xFF, 0xFF, 0xF7, 0x00, 0x00, 0x00, 0x00, /* addr = 0xF7FFFFFF */
        0x00, 0x00, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, /* size = 0x00100000 */
    };

    msg.pid = 0xFFFFFFFFu;
    msg.tid = 0u;
    msg.ctx = QCOM_FASTRPC_CTX(0xFFu, 0xFu);
    msg.handle = 0xFFFFFFFFu;
    msg.sc = 0xFFFFFFFFu;
    msg.addr = 0xF7FFFFFFULL;
    msg.size = 0x00100000ULL;
    CHECK_U32(qcom_fastrpc_encode_msg(frame, sizeof(frame), &msg), 40u);
    CHECK(std::memcmp(frame, kGoldenTop, sizeof(kGoldenTop)) == 0);
    CHECK_U32(qcom_fastrpc_decode_msg(frame, sizeof(frame), &back), 40u);
    CHECK_U64(back.addr, 0xF7FFFFFFULL);
    CHECK_U64(back.size, 0x00100000ULL);
    CHECK_U32(back.handle, 0xFFFFFFFFu);

    /* Rejections: a short buffer, a short frame, and null pointers. */
    CHECK_U32(qcom_fastrpc_encode_msg(frame, QCOM_FASTRPC_MSG_BYTES - 1u, &msg),
              (UINT32)QcomFastRpcNoSpace);
    CHECK_U32(qcom_fastrpc_encode_msg(nullptr, sizeof(frame), &msg),
              (UINT32)QcomFastRpcArgument);
    CHECK_U32(qcom_fastrpc_encode_msg(frame, sizeof(frame), nullptr),
              (UINT32)QcomFastRpcArgument);
    CHECK_U32(qcom_fastrpc_decode_msg(frame, QCOM_FASTRPC_MSG_BYTES - 1u, &back),
              (UINT32)QcomFastRpcBadFrame);
    CHECK_U32(qcom_fastrpc_decode_msg(nullptr, sizeof(frame), &back),
              (UINT32)QcomFastRpcArgument);
    CHECK_U32(qcom_fastrpc_decode_msg(frame, sizeof(frame), nullptr),
              (UINT32)QcomFastRpcArgument);
    /* An over-long frame is fine: the message length is fixed and the tail belongs to GLINK. */
    {
        UINT8 big[64];
        std::memcpy(big, kGoldenTop, sizeof(kGoldenTop));
        CHECK_U32(qcom_fastrpc_decode_msg(big, sizeof(big), &back), 40u);
        CHECK_U32(back.pid, 0xFFFFFFFFu);
    }
}

/* ============================================================================================
 * 3. smq_invoke_rsp / rspv2
 * ============================================================================================ */
static void TestRsp()
{
    SECTION("FastRPC: 12-byte v1 / 16-byte padded / 24-byte v2 replies");

    const UINT8 kV1[QCOM_FASTRPC_RSP_V1_BYTES] = {
        0x88, 0x77, 0x66, 0x55, 0x44, 0x33, 0x22, 0x11, /* ctx = 0x1122334455667788 */
        0xEA, 0xFF, 0xFF, 0xFF,                         /* retval = -22 */
    };

    QcomFastRpcRsp rsp;
    std::memset(&rsp, 0x5A, sizeof(rsp));
    CHECK_U32(qcom_fastrpc_decode_rsp(kV1, sizeof(kV1), &rsp), 12u);
    CHECK_U64(rsp.ctx, 0x1122334455667788ULL);
    CHECK(rsp.retval == -22);
    CHECK(rsp.isV2 == FALSE);
    CHECK_U32(rsp.flags, 0u);
    CHECK_U32(rsp.earlyWakeTime, 0u);
    CHECK_U32(rsp.version, 0u);

    /* The DSP pads the reply to 4/8 bytes: 16 bytes on the wire, still a v1 reply. The tail
     * is garbage on purpose -- the decoder must not read +12 as flags. */
    UINT8 padded[16];
    std::memcpy(padded, kV1, sizeof(kV1));
    std::memset(padded + sizeof(kV1), 0xEE, sizeof(padded) - sizeof(kV1));
    CHECK_U32(qcom_fastrpc_decode_rsp(padded, sizeof(padded), &rsp), 12u);
    CHECK_U64(rsp.ctx, 0x1122334455667788ULL);
    CHECK(rsp.retval == -22);
    CHECK(rsp.isV2 == FALSE);
    CHECK_U32(rsp.flags, 0u);

    /* A real rspv2: ctx, retval 0, flags 1, early_wake_time 0x10, version 2. */
    const UINT8 kV2[QCOM_FASTRPC_RSP_V2_BYTES] = {
        0x88, 0x77, 0x66, 0x55, 0x44, 0x33, 0x22, 0x11, /* ctx */
        0x00, 0x00, 0x00, 0x00,                         /* retval = 0 */
        0x01, 0x00, 0x00, 0x00,                         /* flags = 1 */
        0x10, 0x00, 0x00, 0x00,                         /* early_wake_time = 0x10 */
        0x02, 0x00, 0x00, 0x00,                         /* version = 2 */
    };
    CHECK_U32(qcom_fastrpc_decode_rsp(kV2, sizeof(kV2), &rsp), 12u);
    CHECK_U64(rsp.ctx, 0x1122334455667788ULL);
    CHECK(rsp.retval == 0);
    CHECK(rsp.isV2 == TRUE);
    CHECK_U32(rsp.flags, 1u);
    CHECK_U32(rsp.earlyWakeTime, 0x10u);
    CHECK_U32(rsp.version, 2u);

    /* 24 bytes whose version word is 3: NOT v2. A decoder that keyed off the length alone
     * would report flags 0xDEAD and a bogus wake time here. */
    UINT8 bogus[QCOM_FASTRPC_RSP_V2_BYTES];
    std::memcpy(bogus, kV2, sizeof(bogus));
    bogus[12] = 0xAD;
    bogus[13] = 0xDE;
    bogus[16] = 0xEF;
    bogus[17] = 0xBE;
    bogus[20] = 0x03;
    CHECK_U32(qcom_fastrpc_decode_rsp(bogus, sizeof(bogus), &rsp), 12u);
    CHECK(rsp.isV2 == FALSE);
    CHECK_U32(rsp.flags, 0u);
    CHECK_U32(rsp.earlyWakeTime, 0u);
    CHECK_U32(rsp.version, 0u);
    CHECK_U64(rsp.ctx, 0x1122334455667788ULL);
    CHECK(rsp.retval == 0);

    /* A 23-byte reply cannot hold the version word, so it is a v1 reply. */
    CHECK_U32(qcom_fastrpc_decode_rsp(kV2, 23u, &rsp), 12u);
    CHECK(rsp.isV2 == FALSE);
    /* 20 bytes: neither the version word nor its own +20..23 range. */
    CHECK_U32(qcom_fastrpc_decode_rsp(kV2, 20u, &rsp), 12u);
    CHECK(rsp.isV2 == FALSE);

    /* Too short for the two fields that are always there. */
    CHECK_U32(qcom_fastrpc_decode_rsp(kV1, QCOM_FASTRPC_RSP_V1_BYTES - 1u, &rsp),
              (UINT32)QcomFastRpcBadFrame);
    CHECK_U32(qcom_fastrpc_decode_rsp(kV1, 0u, &rsp), (UINT32)QcomFastRpcBadFrame);
    CHECK_U32(qcom_fastrpc_decode_rsp(nullptr, sizeof(kV1), &rsp),
              (UINT32)QcomFastRpcArgument);
    CHECK_U32(qcom_fastrpc_decode_rsp(kV1, sizeof(kV1), nullptr),
              (UINT32)QcomFastRpcArgument);

    /* Negative retvals survive as signed. */
    UINT8 neg[QCOM_FASTRPC_RSP_V1_BYTES];
    std::memcpy(neg, kV1, sizeof(neg));
    neg[8] = 0x01; /* 0x0000FF01 vs 0xFFFFFF01 */
    neg[9] = 0xFF;
    neg[10] = 0xFF;
    neg[11] = 0xFF;
    CHECK_U32(qcom_fastrpc_decode_rsp(neg, sizeof(neg), &rsp), 12u);
    CHECK(rsp.retval == -255);
}

/* ============================================================================================
 * 4. Metadata: remote_arg[] + invoke_buf[] + phy_page[]
 * ============================================================================================ */
static void TestMeta()
{
    SECTION("FastRPC: metadata block (remote_arg + invoke_buf + phy_page)");

    /* Two full buffers: arg0 crosses a page boundary (0x80000F00 + 0x300 = two pages),
     * arg1 is page aligned. Golden block, byte for byte. */
    const UINT8 kGolden[80] = {
        /* remote_arg[0] @0: pv 0x80000F00, len 0x300 */
        0x00, 0x0F, 0x00, 0x80, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        /* remote_arg[1] @16: pv 0x80002000, len 0x1000 */
        0x00, 0x20, 0x00, 0x80, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        /* invoke_buf[0] @32: num 1, pgidx 0;  invoke_buf[1] @40: num 1, pgidx 1 */
        0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x01, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00,
        /* phy_page[0] @48: addr 0x80000000, size 0x2000 (two pages) */
        0x00, 0x00, 0x00, 0x80, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x20, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        /* phy_page[1] @64: addr 0x80002000, size 0x1000 */
        0x00, 0x20, 0x00, 0x80, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    };

    QcomFastRpcArg args[3];
    args[0].pv = 0x80000F00ULL;
    args[0].len = 0x300ULL;
    args[1].pv = 0x80002000ULL;
    args[1].len = 0x1000ULL;

    UINT8 meta[QCOM_FASTRPC_MAX_ARGS * 40];
    UINT64 pageSize = 0ULL;
    std::memset(meta, 0xAA, sizeof(meta));
    CHECK_U32(qcom_fastrpc_build_meta(meta, sizeof(meta), args, 2u, &pageSize), 80u);
    CHECK(std::memcmp(meta, kGolden, sizeof(kGolden)) == 0);
    CHECK_U64(pageSize, 4096ULL);
    /* Nothing past the returned used count was touched. */
    CHECK(meta[80] == 0xAA);

    /* A zero-length argument keeps its remote_arg slot, gets num=0/pgidx=0, and consumes no
     * phy_page entry -- the pgidx of the argument after it is 1, not 2. */
    args[0].pv = 0x80000000ULL;
    args[0].len = 0x1000ULL;
    args[1].pv = 0x90000000ULL; /* an output slot the DSP may fill */
    args[1].len = 0ULL;
    args[2].pv = 0x80003000ULL;
    args[2].len = 0x10ULL;

    std::memset(meta, 0xAA, sizeof(meta));
    CHECK_U32(qcom_fastrpc_build_meta(meta, sizeof(meta), args, 3u, &pageSize), 104u);
    CHECK_U64(pageSize, 4096ULL);
    /* remote_arg[] is complete, including the empty slot's address and len. */
    CHECK_U64(rd64(meta + 0), 0x80000000ULL);
    CHECK_U64(rd64(meta + 8), 0x1000ULL);
    CHECK_U64(rd64(meta + 16), 0x90000000ULL);
    CHECK_U64(rd64(meta + 24), 0ULL);
    CHECK_U64(rd64(meta + 32), 0x80003000ULL);
    CHECK_U64(rd64(meta + 40), 0x10ULL);
    /* invoke_buf[]: 1/0, 0/0, 1/1. */
    CHECK_U32(rd32(meta + 48), 1u);
    CHECK_U32(rd32(meta + 52), 0u);
    CHECK_U32(rd32(meta + 56), 0u);
    CHECK_U32(rd32(meta + 60), 0u);
    CHECK_U32(rd32(meta + 64), 1u);
    CHECK_U32(rd32(meta + 68), 1u);
    /* phy_page[]: only two entries, at 72 and 88. */
    CHECK_U64(rd64(meta + 72), 0x80000000ULL);
    CHECK_U64(rd64(meta + 80), 0x1000ULL);
    CHECK_U64(rd64(meta + 88), 0x80003000ULL);
    CHECK_U64(rd64(meta + 96), 0x1000ULL);
    /* The unused fourth-and-beyond bytes are still the caller's (0xAA). */
    CHECK(meta[104] == 0xAA);
    CHECK(meta[119] == 0xAA);

    /* A one-byte buffer still occupies a whole page. */
    args[0].pv = 0x80000010ULL;
    args[0].len = 1ULL;
    std::memset(meta, 0, sizeof(meta));
    CHECK_U32(qcom_fastrpc_build_meta(meta, sizeof(meta), args, 1u, &pageSize), 40u);
    CHECK_U64(rd64(meta + 24), 0x80000000ULL);
    CHECK_U64(rd64(meta + 32), 0x1000ULL);

    /* Zero arguments: no bytes, but the DSP still needs one page. */
    args[0].pv = 0ULL;
    args[0].len = 0ULL;
    std::memset(meta, 0xAA, sizeof(meta));
    pageSize = 0xDEADULL;
    CHECK_U32(qcom_fastrpc_build_meta(meta, 0u, nullptr, 0u, &pageSize), 0u);
    CHECK_U64(pageSize, 4096ULL);
    CHECK(meta[0] == 0xAA); /* nothing written */

    /* A buffer at or above 4 GiB cannot be named by the DSP's 32-bit IOVA window: the whole
     * block fails and the caller's buffer is untouched. */
    args[0].pv = QCOM_FASTRPC_PV_LIMIT;
    args[0].len = 1ULL;
    std::memset(meta, 0xAA, sizeof(meta));
    pageSize = 0xDEADULL;
    CHECK_U32(qcom_fastrpc_build_meta(meta, sizeof(meta), args, 1u, &pageSize),
              (UINT32)QcomFastRpcArgument);
    CHECK_U64(pageSize, 0ULL);
    CHECK(meta[0] == 0xAA);
    CHECK(meta[39] == 0xAA);

    /* A rejected address in the *second* argument must not leave the first one written. */
    args[0].pv = 0x80000000ULL;
    args[0].len = 0x1000ULL;
    args[1].pv = 0x100000000ULL;
    args[1].len = 0x1000ULL;
    std::memset(meta, 0xAA, sizeof(meta));
    CHECK_U32(qcom_fastrpc_build_meta(meta, sizeof(meta), args, 2u, &pageSize),
              (UINT32)QcomFastRpcArgument);
    CHECK(meta[0] == 0xAA);
    CHECK(meta[63] == 0xAA);

    /* Buffer/argument rejections. */
    args[0].pv = 0x80000000ULL;
    args[0].len = 0x1000ULL;
    CHECK_U32(qcom_fastrpc_build_meta(meta, 39u, args, 1u, &pageSize),
              (UINT32)QcomFastRpcNoSpace);
    CHECK_U64(pageSize, 0ULL);
    CHECK_U32(qcom_fastrpc_build_meta(meta, sizeof(meta), nullptr, 1u, &pageSize),
              (UINT32)QcomFastRpcArgument);
    CHECK_U32(qcom_fastrpc_build_meta(meta, sizeof(meta), args, 1u, nullptr),
              (UINT32)QcomFastRpcArgument);
    CHECK_U32(qcom_fastrpc_build_meta(nullptr, sizeof(meta), args, 1u, &pageSize),
              (UINT32)QcomFastRpcArgument);

    /* The [0x80000000, 0xF8000000) pool helper. */
    CHECK(QCOM_FASTRPC_IOVA_POOL_BASE == 0x80000000ULL);
    CHECK(QCOM_FASTRPC_IOVA_POOL_SIZE == 0x78000000ULL);
    CHECK(QCOM_FASTRPC_IOVA_POOL_LIMIT == 0xF8000000ULL);
    CHECK(qcom_fastrpc_pa_in_iova_pool(0x80000000ULL, 0x1000ULL) != FALSE);
    CHECK(qcom_fastrpc_pa_in_iova_pool(0x80000000ULL, QCOM_FASTRPC_IOVA_POOL_SIZE) != FALSE);
    CHECK(qcom_fastrpc_pa_in_iova_pool(0xF7FFF000ULL, 0x1000ULL) != FALSE);
    CHECK(qcom_fastrpc_pa_in_iova_pool(0x7FFFFFFFULL, 0x1000ULL) == FALSE);
    CHECK(qcom_fastrpc_pa_in_iova_pool(0x00000000ULL, 0x1000ULL) == FALSE);
    CHECK(qcom_fastrpc_pa_in_iova_pool(0xF8000000ULL, 0x1000ULL) == FALSE);
    CHECK(qcom_fastrpc_pa_in_iova_pool(0xF7FFF000ULL, 0x2000ULL) == FALSE);
    /* A pool-sized request from the very first byte is exactly inside it. */
    CHECK(qcom_fastrpc_pa_in_iova_pool(0x80000000ULL, QCOM_FASTRPC_IOVA_POOL_SIZE + 1ULL) == FALSE);
}

/* ============================================================================================
 * 5. The packed sc word + the generic invocation spec
 * ============================================================================================ */
static void TestSc()
{
    SECTION("FastRPC: packed sc word encode/decode");

    /* Frozen values against their exact hex, not against a re-evaluation of the macro. */
    CHECK_U32(QCOM_FASTRPC_SC_INIT_ATTACH_SNS, 0x00010000u);
    CHECK_U32(QCOM_FASTRPC_SC_REMOTECTL_OPEN, 0x00020100u);
    CHECK_U32(QCOM_FASTRPC_SC_LISTENER_INIT2, 0x03000000u);
    CHECK_U32(QCOM_FASTRPC_SC_LISTENER_NEXT2, 0x04020200u);

    /* Field-by-field decode of the frozen scs. */
    CHECK_U32(QCOM_FASTRPC_SC_ATTR(QCOM_FASTRPC_SC_INIT_ATTACH_SNS), 0u);
    CHECK_U32(QCOM_FASTRPC_SC_METHOD(QCOM_FASTRPC_SC_INIT_ATTACH_SNS), 0u);
    CHECK_U32(QCOM_FASTRPC_SC_INBUFS(QCOM_FASTRPC_SC_INIT_ATTACH_SNS), 1u);
    CHECK_U32(QCOM_FASTRPC_SC_OUTBUFS(QCOM_FASTRPC_SC_INIT_ATTACH_SNS), 0u);
    CHECK_U32(QCOM_FASTRPC_SC_TOTAL_BUFS(QCOM_FASTRPC_SC_INIT_ATTACH_SNS), 1u);

    CHECK_U32(QCOM_FASTRPC_SC_METHOD(QCOM_FASTRPC_SC_REMOTECTL_OPEN), 0u);
    CHECK_U32(QCOM_FASTRPC_SC_INBUFS(QCOM_FASTRPC_SC_REMOTECTL_OPEN), 2u);
    CHECK_U32(QCOM_FASTRPC_SC_OUTBUFS(QCOM_FASTRPC_SC_REMOTECTL_OPEN), 1u);
    CHECK_U32(QCOM_FASTRPC_SC_TOTAL_BUFS(QCOM_FASTRPC_SC_REMOTECTL_OPEN), 3u);

    CHECK_U32(QCOM_FASTRPC_SC_METHOD(QCOM_FASTRPC_SC_LISTENER_INIT2), 3u);
    CHECK_U32(QCOM_FASTRPC_SC_TOTAL_BUFS(QCOM_FASTRPC_SC_LISTENER_INIT2), 0u);
    CHECK_U32(QCOM_FASTRPC_SC_METHOD(QCOM_FASTRPC_SC_LISTENER_NEXT2), 4u);
    CHECK_U32(QCOM_FASTRPC_SC_INBUFS(QCOM_FASTRPC_SC_LISTENER_NEXT2), 2u);
    CHECK_U32(QCOM_FASTRPC_SC_OUTBUFS(QCOM_FASTRPC_SC_LISTENER_NEXT2), 2u);
    CHECK_U32(QCOM_FASTRPC_SC_TOTAL_BUFS(QCOM_FASTRPC_SC_LISTENER_NEXT2), 4u);

    /* Round-trip across the whole field range, including the saturating corners. */
    const struct {
        UINT32 attr, method, in, out, oin, oout;
    } kCases[] = {
        { 0u, 0u, 0u, 0u, 0u, 0u },
        { 0u, 0u, 1u, 0u, 0u, 0u },
        { 0u, 0u, 2u, 1u, 0u, 0u },
        { 0u, 3u, 0u, 0u, 0u, 0u },
        { 0u, 4u, 2u, 2u, 0u, 0u },
        { 0u, 1u, 1u, 1u, 1u, 1u },
        { 0u, 2u, 0u, 0u, 0xFu, 0xFu },
        { 0u, 0x1Fu, 0xFFu, 0xFFu, 0xFu, 0xFu },
        { 7u, 0x1Fu, 0xFFu, 0xFFu, 0xFu, 0xFu },
    };
    for (UINT32 i = 0u; i < (UINT32)(sizeof(kCases) / sizeof(kCases[0])); ++i) {
        const UINT32 sc = QCOM_FASTRPC_SC_MAKEX(kCases[i].attr, kCases[i].method, kCases[i].in,
                                                kCases[i].out, kCases[i].oin, kCases[i].oout);
        CHECK_U32(QCOM_FASTRPC_SC_ATTR(sc), kCases[i].attr);
        CHECK_U32(QCOM_FASTRPC_SC_METHOD(sc), kCases[i].method);
        CHECK_U32(QCOM_FASTRPC_SC_INBUFS(sc), kCases[i].in);
        CHECK_U32(QCOM_FASTRPC_SC_OUTBUFS(sc), kCases[i].out);
        CHECK_U32(QCOM_FASTRPC_SC_INHANDLES(sc), kCases[i].oin);
        CHECK_U32(QCOM_FASTRPC_SC_OUTHANDLES(sc), kCases[i].oout);
        CHECK_U32(QCOM_FASTRPC_SC_TOTAL_BUFS(sc), (kCases[i].in + kCases[i].out) & 0x1FFu);
    }

    /* SC_MAKE is SC_MAKEX with attr and both handle counts zero. */
    CHECK_U32(QCOM_FASTRPC_SC_MAKE(5u, 6u, 7u), QCOM_FASTRPC_SC_MAKEX(0u, 5u, 6u, 7u, 0u, 0u));
    CHECK_U32(QCOM_FASTRPC_SC_MAKE(5u, 6u, 7u), 0x05060700u);
    /* attr alone lives in the top three bits and is decoded back, not masked away. */
    CHECK_U32(QCOM_FASTRPC_SC_MAKEX(7u, 0u, 0u, 0u, 0u, 0u), 0xE0000000u);

    SECTION("FastRPC: generic invocation spec");

    QcomFastRpcInvokeSpec spec;
    std::memset(&spec, 0, sizeof(spec));
    spec.pid = 0x2A1Bu;
    spec.tid = 0x2B1Cu;
    spec.ctx = QCOM_FASTRPC_CTX(0u, QCOM_FASTRPC_PD_SENSORS);
    spec.handle = QCOM_FASTRPC_HANDLE_REMOTECTL;
    spec.sc = QCOM_FASTRPC_SC_REMOTECTL_OPEN; /* 2 in + 1 out */
    spec.nargs = 3u;
    spec.args[0].pv = 0x80000000ULL;
    spec.args[0].len = 0x40ULL;
    spec.args[1].pv = 0x80001000ULL;
    spec.args[1].len = 0x80ULL;
    spec.args[2].pv = 0x80002000ULL;
    spec.args[2].len = 0x20ULL;

    CHECK(qcom_fastrpc_spec_valid(&spec) != FALSE);
    CHECK(qcom_fastrpc_spec_valid(nullptr) == FALSE);

    /* The metadata block for those three arguments is 3*24 + 3*16 = 120 bytes. */
    UINT8 meta[QCOM_FASTRPC_MAX_ARGS * 40];
    UINT64 pageSize = 0ULL;
    std::memset(meta, 0, sizeof(meta));
    CHECK_U32(qcom_fastrpc_build_meta(meta, sizeof(meta), spec.args, spec.nargs, &pageSize), 120u);
    CHECK_U64(pageSize, 4096ULL);
    CHECK_U64(rd64(meta + 16), 0x80001000ULL); /* remote_arg[1].pv */
    CHECK_U32(rd32(meta + 48 + 8), 1u);   /* invoke_buf[1] num */
    CHECK_U32(rd32(meta + 48 + 12), 1u);  /* invoke_buf[1] pgidx */
    CHECK_U64(rd64(meta + 72 + 16), 0x80001000ULL);

    QcomFastRpcMsg msg;
    std::memset(&msg, 0xAA, sizeof(msg));
    CHECK_U32(qcom_fastrpc_spec_msg(&spec, 0x80003000ULL, pageSize, &msg), (UINT32)QcomFastRpcOk);
    CHECK_U32(msg.handle, QCOM_FASTRPC_HANDLE_REMOTECTL);
    CHECK_U32(msg.sc, 0x00020100u);
    CHECK_U64(msg.ctx, 0x2ULL);
    CHECK_U64(msg.addr, 0x80003000ULL);
    CHECK_U64(msg.size, 4096ULL);

    /* And the assembled message survives the wire. */
    UINT8 frame[QCOM_FASTRPC_MSG_BYTES];
    QcomFastRpcMsg back;
    CHECK_U32(qcom_fastrpc_encode_msg(frame, sizeof(frame), &msg), 40u);
    CHECK_U32(qcom_fastrpc_decode_msg(frame, sizeof(frame), &back), 40u);
    CHECK_U32(back.pid, spec.pid);
    CHECK_U32(back.tid, spec.tid);
    CHECK_U64(back.ctx, spec.ctx);
    CHECK_U32(back.handle, spec.handle);
    CHECK_U32(back.sc, spec.sc);
    CHECK_U64(back.addr, 0x80003000ULL);
    CHECK_U64(back.size, 4096ULL);

    /* A spec whose count disagrees with sc is refused: the DSP would walk past the block. */
    for (UINT32 wrong = 0u; wrong <= 5u; ++wrong) {
        if (wrong == 3u) continue;
        spec.nargs = wrong;
        CHECK(qcom_fastrpc_spec_valid(&spec) == FALSE);
        CHECK_U32(qcom_fastrpc_spec_msg(&spec, 0x80003000ULL, 4096ULL, &msg),
                  (UINT32)QcomFastRpcArgument);
    }
    spec.nargs = 3u;
    CHECK(qcom_fastrpc_spec_valid(&spec) != FALSE);

    /* Out-of-range nargs (more than the array holds) is refused before it is dereferenced. */
    spec.nargs = QCOM_FASTRPC_MAX_ARGS + 1u;
    CHECK(qcom_fastrpc_spec_valid(&spec) == FALSE);
    spec.nargs = 3u;

    /* metaAddr must be a pool address and metaSize must be page aligned and non-zero. */
    CHECK_U32(qcom_fastrpc_spec_msg(&spec, 0xF8000000ULL, 4096ULL, &msg),
              (UINT32)QcomFastRpcArgument);
    CHECK_U32(qcom_fastrpc_spec_msg(&spec, 0x80003000ULL, 0ULL, &msg),
              (UINT32)QcomFastRpcArgument);
    CHECK_U32(qcom_fastrpc_spec_msg(&spec, 0x80003000ULL, 0x800ULL, &msg),
              (UINT32)QcomFastRpcArgument);
    CHECK_U32(qcom_fastrpc_spec_msg(&spec, 0x80003000ULL, 4096ULL, nullptr),
              (UINT32)QcomFastRpcArgument);
    CHECK_U32(qcom_fastrpc_spec_msg(nullptr, 0x80003000ULL, 4096ULL, &msg),
              (UINT32)QcomFastRpcArgument);

    /* The zero-buffer listener init: a spec with no arguments is valid and its message has a
     * page-sized size but an address the caller still supplies. */
    std::memset(&spec, 0, sizeof(spec));
    spec.handle = QCOM_FASTRPC_HANDLE_DSP_UTILS;
    spec.sc = QCOM_FASTRPC_SC_LISTENER_INIT2;
    spec.nargs = 0u;
    CHECK(qcom_fastrpc_spec_valid(&spec) != FALSE);
    CHECK_U32(qcom_fastrpc_spec_msg(&spec, 0x80004000ULL, 4096ULL, &msg), (UINT32)QcomFastRpcOk);
    CHECK_U32(msg.sc, 0x03000000u);
    CHECK_U32(msg.handle, 2u);
}

int main()
{
    TestConstants();
    TestMsgGolden();
    TestRsp();
    TestMeta();
    TestSc();

    std::printf("\n%d checks, %d failures\n", g_checks, g_failures);
    return (g_failures == 0) ? 0 : 1;
}

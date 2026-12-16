/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host unit tests for the dagu usbmux logic core (package/UsbDagu/DaguUsbMux.cpp).
 *
 * The two load-bearing vectors are the frames captured from macOS usbmuxd on the wire:
 *
 *   1. the 20-byte version negotiation frame (proto 0, length 20, version 2, features 8);
 *   2. the 36-byte SYN frame (proto 6, length 36, host magic 0xFEEDFACE, tx_seq 1,
 *      rx_seq 0xFFFF, then a real TCP SYN to port 62078 with window 0x0200).
 *
 * Everything else -- the 8-byte v1 header, the stream reassembler, the TCP state
 * machine, the session table, the checksum -- is pinned against those two plus the
 * normal SYN-ACK/ACK/FIN/RST paths.
 *
 * Build (macOS):
 *   clang++ -std=gnu++2b -Wall -Wextra -Werror -fsanitize=address,undefined \
 *       -I package/Common -I package/UsbDagu \
 *       package/UsbDagu/tests/usbmux_test.cpp package/UsbDagu/DaguUsbMux.cpp
 */
#include "DaguUsbMux.h"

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

/* Byte-for-byte comparison where each byte is its own check, so a wrong frame shows
 * exactly which offset drifted instead of one opaque "frames differ". */
static void check_bytes(const UINT8 *got, const UINT8 *want, UINTN n, const char *what, int line)
{
    UINTN i;

    for (i = 0; i < n; ++i) {
        ++g_checks;
        if (got[i] != want[i]) {
            ++g_failures;
            std::printf("FAIL %s:%d: %s[%u] got %02X want %02X\n", __FILE__, line, what,
                        (unsigned)i, (unsigned)got[i], (unsigned)want[i]);
        }
    }
}

#define CHECK_BYTES(got, want, n, what) check_bytes((got), (want), (n), (what), __LINE__)
#define CHECK_BYTES(got, want, n, what) check_bytes((got), (want), (n), (what), __LINE__)

/* The core describes a segment; the wire is what the host reads.  Build the described segment
 * and compare the four big-endian seq bytes and the four ack bytes, so a 16-bit counter shows up
 * as a zero high half -- exactly the bug these checks exist for. */
#define CHECK_WIRE_SEQ_ACK(seg_, wantSeq, wantAck, what)                                          \
    do {                                                                                           \
        UINT8 wire_[DAGU_TCP_HDR_LEN];                                                             \
        UINT8 want_[8];                                                                            \
        UINTN n_ = dagu_tcp_build(wire_, sizeof(wire_), (UINT16)DAGU_MUX_LOCAL_LOCKDOWN_PORT,      \
                                  (UINT16)0x0200, (seg_).seq, (seg_).ack, (seg_).flags,            \
                                  DAGU_MUX_TCP_WINDOW, 0, 0);                                      \
        CHECK(n_ == DAGU_TCP_HDR_LEN);                                                             \
        daguBe32Put(want_ + 0, (UINT32)(wantSeq));                                                 \
        daguBe32Put(want_ + 4, (UINT32)(wantAck));                                                 \
        CHECK_BYTES(wire_ + 4, want_, 8, what " (wire seq/ack)");                                 \
    } while (0)
/* ------------------------------------------------------------------------- */
/* captured vectors                                                          */
/* ------------------------------------------------------------------------- */

static const UINT8 kVersionFrame[DAGU_MUX_VERSION_FRAME_LEN] = {
    0x00, 0x00, 0x00, 0x00, /* proto 0 */
    0x00, 0x00, 0x00, 0x14, /* length 20 */
    0x00, 0x00, 0x00, 0x02, /* version 2 */
    0x00, 0x00, 0x00, 0x08, /* features 8 */
    0x00, 0x00, 0x00, 0x00, /* reserved */
};

static const UINT8 kSynFrame[36] = {
    0x00, 0x00, 0x00, 0x06, /* proto 6 */
    0x00, 0x00, 0x00, 0x24, /* length 36 */
    0xfe, 0xed, 0xfa, 0xce, /* magic */
    0x00, 0x01,             /* tx_seq 1 */
    0xff, 0xff,             /* rx_seq 0xFFFF */
    0x02, 0x00,             /* sport 0x0200 */
    0xf2, 0x7e,             /* dport 0xF27E = 62078 */
    0x00, 0x00, 0x00, 0x00, /* seq 0 */
    0x00, 0x00, 0x00, 0x00, /* ack 0 */
    0x5e,                   /* doff 5, reserved */
    0x02,                   /* SYN */
    0x02, 0x00,             /* window 0x0200 */
    0x2e, 0x30,             /* checksum 0x2E30 */
    0x22, 0x20,             /* urgent 0x2220 */
};

static const UINT8 kHello[5] = {'h', 'e', 'l', 'l', 'o'};
static const UINT8 kWorld[5] = {'w', 'o', 'r', 'l', 'd'};
static const UINT8 kDAgu[4] = {'D', 'A', 'g', 'u'};
static const UINT8 kAbc[3] = {'a', 'b', 'c'};
static const UINT8 kXyz[3] = {'x', 'y', 'z'};

/* ------------------------------------------------------------------------- */
/* small helpers                                                             */
/* ------------------------------------------------------------------------- */

static UINT32 raw_sum(const UINT8 *p, UINTN n)
{
    UINT32 sum = 0;
    UINTN i;

    for (i = 0; i < n; ++i) {
        if ((i & 1u) == 0u) {
            sum += (UINT32)p[i] << 8;
        } else {
            sum += (UINT32)p[i];
        }
    }
    while ((sum >> 16) != 0u) {
        sum = (sum & 0xFFFFu) + (sum >> 16);
    }
    return sum;
}

static DaguTcpSegment build_parse_cap(UINT8 *buf, UINTN cap, UINT16 sport, UINT16 dport, UINT32 seq,
                                      UINT32 ack, UINT8 flags, const UINT8 *payload, UINTN len)
{
    DaguTcpSegment seg{};
    UINTN n = dagu_tcp_build(buf, cap, sport, dport, seq, ack, flags, DAGU_MUX_TCP_WINDOW, payload,
                             len);

    CHECK(n > 0);
    CHECK(dagu_tcp_parse(buf, n, &seg) == DaguMuxOk);
    return seg;
}

/* The 64-byte staging buffer covers every control segment and every small payload here; the bulk
 * stream checks call build_parse_cap directly because they carry 1 KiB of payload. */
static DaguTcpSegment build_parse(UINT8 *buf, UINT16 sport, UINT16 dport, UINT32 seq, UINT32 ack,
                                  UINT8 flags, const UINT8 *payload, UINTN len)
{
    return build_parse_cap(buf, 64, sport, dport, seq, ack, flags, payload, len);
}

static DaguTcpSegment real_syn(void)
{
    DaguTcpSegment seg{};
    DaguMuxHeader hdr{};

    CHECK(dagu_mux_parse_header(kSynFrame, sizeof(kSynFrame), &hdr) == DaguMuxOk);
    CHECK(dagu_tcp_parse(kSynFrame + hdr.headerLen, (UINTN)(hdr.length - hdr.headerLen), &seg) ==
          DaguMuxOk);
    return seg;
}

static DaguMuxSession make_session(void)
{
    DaguMuxSession s{};

    s.state = DaguMuxClosed;
    s.hostPort = 0x0200;
    s.localPort = (UINT16)DAGU_MUX_LOCAL_LOCKDOWN_PORT;
    s.ourIsn = 0;
    s.ourSeq = 0;
    s.hostIsn = 0;
    s.hostSeq = 0;
    s.localReady = false;
    s.hostAcked = false;
    return s;
}

/* Drive a fresh session to ESTABLISHED with the real SYN and a normal third-handshake
 * ACK (local connect success is assumed to have happened). */
static void establish(DaguMuxSession *s)
{
    UINT8 buf[64];
    DaguMuxStep step{};
    DaguTcpSegment syn = real_syn();
    DaguTcpSegment ack;

    dagu_mux_tcp_input(s, &syn, &step);
    CHECK(s->state == DaguMuxSynRcvd);
    CHECK(dagu_mux_tcp_local_ready(s, &step) == false);
    ack = build_parse(buf, 0x0200, (UINT16)DAGU_MUX_LOCAL_LOCKDOWN_PORT, 1, 1, DAGU_TCP_ACK, 0, 0);
    dagu_mux_tcp_input(s, &ack, &step);
    CHECK(s->state == DaguMuxEstablished);
}

/* ------------------------------------------------------------------------- */
/* 1. big-endian helpers                                                     */
/* ------------------------------------------------------------------------- */

static void test_be_helpers(void)
{
    UINT8 b[4] = {0x01, 0x23, 0x45, 0x67};
    UINT8 out[4] = {0, 0, 0, 0};

    SECTION("big-endian 16/24/32 helpers (the only shifts in the core)");

    CHECK(daguBe16(b) == 0x0123);
    CHECK(daguBe24(b) == 0x012345);
    CHECK(daguBe32(b) == 0x01234567);

    daguBe16Put(out, 0xBEEF);
    CHECK(out[0] == 0xBE);
    CHECK(out[1] == 0xEF);
    CHECK(daguBe16(out) == 0xBEEF);
    daguBe16Put(out, 0);
    CHECK(daguBe16(out) == 0);
    daguBe16Put(out, 0xFFFF);
    CHECK(daguBe16(out) == 0xFFFF);

    daguBe24Put(out, 0x00ABCDEF);
    CHECK(out[0] == 0xAB);
    CHECK(out[1] == 0xCD);
    CHECK(out[2] == 0xEF);
    CHECK(daguBe24(out) == 0xABCDEF);
    daguBe24Put(out, 0);
    CHECK(daguBe24(out) == 0);
    daguBe24Put(out, 0xFFFFFF);
    CHECK(daguBe24(out) == 0xFFFFFF);

    daguBe32Put(out, 0x89ABCDEF);
    CHECK(out[0] == 0x89);
    CHECK(out[1] == 0xAB);
    CHECK(out[2] == 0xCD);
    CHECK(out[3] == 0xEF);
    CHECK(daguBe32(out) == 0x89ABCDEF);
    daguBe32Put(out, 0);
    CHECK(daguBe32(out) == 0);
    daguBe32Put(out, 0xFFFFFFFF);
    CHECK(daguBe32(out) == 0xFFFFFFFF);
}

/* ------------------------------------------------------------------------- */
/* 2. version negotiation                                                    */
/* ------------------------------------------------------------------------- */

static void test_version_frame(void)
{
    UINT8 out[DAGU_MUX_VERSION_FRAME_LEN];
    UINT8 bad[DAGU_MUX_VERSION_FRAME_LEN];
    DaguMuxVersion ver{};

    SECTION("version frame: byte-identical to the captured macOS frame");

    std::memset(out, 0xA5, sizeof(out));
    dagu_mux_build_version(2, out);
    CHECK_BYTES(out, kVersionFrame, sizeof(kVersionFrame), "version frame");

    CHECK(dagu_mux_parse_version(kVersionFrame, sizeof(kVersionFrame), &ver) == DaguMuxOk);
    CHECK(ver.proto == 0);
    CHECK(ver.length == 20);
    CHECK(ver.version == 2);
    CHECK(ver.features == DAGU_MUX_VERSION_FEATURES);
    CHECK(ver.reserved == 0);

    CHECK(dagu_mux_parse_version(kVersionFrame, 19, &ver) == DaguMuxNeedMore);
    CHECK(dagu_mux_parse_version(0, 20, &ver) == DaguMuxBadHeader);
    CHECK(dagu_mux_parse_version(kVersionFrame, 20, 0) == DaguMuxBadHeader);

    std::memcpy(bad, kVersionFrame, sizeof(bad));
    bad[3] = 2; /* proto 2 is not the version frame */
    CHECK(dagu_mux_parse_version(bad, sizeof(bad), &ver) == DaguMuxBadHeader);
    std::memcpy(bad, kVersionFrame, sizeof(bad));
    bad[7] = 21; /* length 21 */
    CHECK(dagu_mux_parse_version(bad, sizeof(bad), &ver) == DaguMuxBadHeader);

    /* The version frame is an 8-byte-header v1 frame around 12 payload bytes. */
    {
        DaguMuxHeader hdr{};
        CHECK(dagu_mux_parse_header(kVersionFrame, sizeof(kVersionFrame), &hdr) == DaguMuxOk);
        CHECK(hdr.proto == DAGU_MUX_PROTO_VERSION);
        CHECK(hdr.version == 1);
        CHECK(hdr.headerLen == DAGU_MUX_V1_HDR_LEN);
        CHECK(hdr.length == 20);
        CHECK(hdr.magic == 0);
        CHECK(hdr.txSeq == 0);
        CHECK(hdr.rxSeq == 0);
    }

    /* A different negotiated version is written verbatim, not clamped. */
    dagu_mux_build_version(3, out);
    CHECK(daguBe32(out + 8) == 3);
    CHECK(dagu_mux_parse_version(out, sizeof(out), &ver) == DaguMuxOk);
    CHECK(ver.version == 3);
}

/* ------------------------------------------------------------------------- */
/* 3. the captured 36-byte SYN frame                                         */
/* ------------------------------------------------------------------------- */

static void test_real_syn_vector(void)
{
    DaguMuxHeader hdr{};
    DaguTcpSegment seg{};

    SECTION("captured 36-byte SYN: mux header + TCP segment, field by field");

    CHECK(dagu_mux_parse_header(kSynFrame, sizeof(kSynFrame), &hdr) == DaguMuxOk);
    CHECK(hdr.proto == 6);
    CHECK(hdr.version == 2);
    CHECK(hdr.headerLen == 16);
    CHECK(hdr.length == 36);
    CHECK(hdr.magic == 0xFEEDFACEu);
    CHECK(hdr.txSeq == 1);
    CHECK(hdr.rxSeq == 0xFFFF);

    CHECK(dagu_tcp_parse(kSynFrame + hdr.headerLen, (UINTN)(hdr.length - hdr.headerLen), &seg) ==
          DaguMuxOk);
    CHECK(seg.sport == 0x0200);
    CHECK(seg.dport == 0xF27E);
    CHECK(seg.dport == DAGU_MUX_LOCAL_LOCKDOWN_PORT);
    CHECK(seg.seq == 0);
    CHECK(seg.ack == 0);
    CHECK(seg.dataOff == 5);
    CHECK(seg.flags == DAGU_TCP_SYN);
    CHECK(seg.window == 0x0200);
    CHECK(seg.checksum == 0x2E30);
    CHECK(seg.urgent == 0x2220);
    CHECK(seg.payloadLen == 0);
    CHECK(seg.payload == kSynFrame + 16 + DAGU_TCP_HDR_LEN);

    /* Half packets report NeedMore, at every truncation that matters. */
    CHECK(dagu_mux_parse_header(kSynFrame, 7, &hdr) == DaguMuxNeedMore);
    CHECK(dagu_mux_parse_header(kSynFrame, 8, &hdr) == DaguMuxNeedMore);
    CHECK(dagu_mux_parse_header(kSynFrame, 15, &hdr) == DaguMuxNeedMore);
    CHECK(dagu_mux_parse_header(kSynFrame, 16, &hdr) == DaguMuxNeedMore);
    CHECK(dagu_mux_parse_header(kSynFrame, 35, &hdr) == DaguMuxNeedMore);
    CHECK(dagu_tcp_parse(kSynFrame + 16, 19, &seg) == DaguMuxNeedMore);

    /* The checksum field of the captured SYN is not our zero; the parser still reads it. */
    CHECK(dagu_tcp_checksum(kSynFrame + 16, 20) != 0);
}

/* ------------------------------------------------------------------------- */
/* 4. header codec, both header sizes                                       */
/* ------------------------------------------------------------------------- */

static void test_header_codec(void)
{
    UINT8 full[36];
    UINT8 v1[8];
    UINTN n = 0;
    DaguMuxHeader hdr{};

    SECTION("header codec: 8-byte v1, 16-byte v2, error paths");

    std::memset(full, 0, sizeof(full));
    CHECK(dagu_mux_build_header(full, sizeof(full), 2, 6, 36, 1, 0xFFFF, &n) == DaguMuxOk);
    CHECK(n == 16);
    /* Byte-for-byte against the captured host frame, except the one field that must differ: the
     * magic, because Apple's device-side mux writes 0xFACEFACE where the host writes 0xFEEDFACE. */
    {
        UINT8 expect[16];

        std::memcpy(expect, kSynFrame, sizeof(expect));
        expect[8] = 0xFA;
        expect[9] = 0xCE;
        expect[10] = 0xFA;
        expect[11] = 0xCE;
        CHECK_BYTES(full, expect, 16, "v2 header");
    }
    CHECK(dagu_mux_parse_header(full, 36, &hdr) == DaguMuxOk);
    CHECK(hdr.headerLen == 16);
    CHECK(hdr.version == 2);
    CHECK(hdr.magic == DAGU_MUX_MAGIC_TX);
    CHECK(hdr.txSeq == 1);
    CHECK(hdr.rxSeq == 0xFFFF);
    CHECK(hdr.length == 36);

    std::memset(v1, 0, sizeof(v1));
    CHECK(dagu_mux_build_header(v1, sizeof(v1), 1, DAGU_MUX_PROTO_PLIST, 8, 0, 0, &n) ==
          DaguMuxOk);
    CHECK(n == 8);
    CHECK(v1[0] == 0);
    CHECK(v1[1] == 0);
    CHECK(v1[2] == 0);
    CHECK(v1[3] == 2);
    CHECK(v1[4] == 0);
    CHECK(v1[5] == 0);
    CHECK(v1[6] == 0);
    CHECK(v1[7] == 8);
    CHECK(dagu_mux_parse_header(v1, 8, &hdr) == DaguMuxOk);
    CHECK(hdr.version == 1);
    CHECK(hdr.headerLen == 8);
    CHECK(hdr.length == 8);
    CHECK(hdr.proto == DAGU_MUX_PROTO_PLIST);
    CHECK(hdr.magic == 0);

    /* The version frame is always v1 framed, even when asked for "v2". */
    CHECK(dagu_mux_build_header(v1, sizeof(v1), 2, DAGU_MUX_PROTO_VERSION, 20, 0, 0, &n) ==
          DaguMuxOk);
    CHECK(n == 8);
    CHECK(daguBe32(v1) == 0);
    CHECK(daguBe32(v1 + 4) == 20);

    CHECK(dagu_mux_build_header(v1, sizeof(v1), 3, 6, 8, 0, 0, &n) == DaguMuxBadHeader);
    CHECK(dagu_mux_build_header(v1, sizeof(v1), 1, 9, 8, 0, 0, &n) == DaguMuxBadProto);
    CHECK(dagu_mux_build_header(v1, sizeof(v1), 1, 6, 7, 0, 0, &n) == DaguMuxBadLength);
    CHECK(dagu_mux_build_header(v1, sizeof(v1), 1, 6, 65537, 0, 0, &n) == DaguMuxBadLength);
    CHECK(dagu_mux_build_header(v1, 7, 1, 6, 8, 0, 0, &n) == DaguMuxNoSpace);
    CHECK(dagu_mux_build_header(v1, 15, 2, 6, 36, 0, 0, &n) == DaguMuxNoSpace);
    CHECK(dagu_mux_build_header(0, 8, 1, 6, 8, 0, 0, &n) == DaguMuxBadHeader);
    CHECK(dagu_mux_build_header(v1, 8, 1, 6, 8, 0, 0, 0) == DaguMuxBadHeader);

    /* Unknown proto and impossible lengths never parse. */
    std::memset(v1, 0, sizeof(v1));
    daguBe32Put(v1, 9);
    daguBe32Put(v1 + 4, 8);
    CHECK(dagu_mux_parse_header(v1, 8, &hdr) == DaguMuxBadProto);
    daguBe32Put(v1, 6);
    daguBe32Put(v1 + 4, 7);
    CHECK(dagu_mux_parse_header(v1, 8, &hdr) == DaguMuxBadLength);
    daguBe32Put(v1 + 4, 0x00010001u);
    CHECK(dagu_mux_parse_header(v1, 8, &hdr) == DaguMuxBadLength);
    CHECK(dagu_mux_parse_header(v1, 8, 0) == DaguMuxBadHeader);

    /* A complete frame with bytes after it is still one frame; the caller consumes
     * header.length and re-parses. */
    std::memset(full, 0, sizeof(full));
    CHECK(dagu_mux_build_header(full, 8, 1, DAGU_MUX_PROTO_PLIST, 8, 0, 0, &n) == DaguMuxOk);
    CHECK(dagu_mux_parse_header(full, 36, &hdr) == DaguMuxOk);
    CHECK(hdr.length == 8);
}

/* ------------------------------------------------------------------------- */
/* 5. TCP codec + checksum                                                   */
/* ------------------------------------------------------------------------- */

static void test_tcp_codec(void)
{
    UINT8 buf[64];
    UINT8 chk[24];
    UINT8 raw[64];
    DaguTcpSegment seg{};
    UINTN n;

    SECTION("TCP segment: SYN-ACK round-trip, payload, rejects, checksum");

    n = dagu_tcp_build(buf, sizeof(buf), (UINT16)DAGU_MUX_LOCAL_LOCKDOWN_PORT, 0x0200, 0, 1,
                       (UINT8)(DAGU_TCP_SYN | DAGU_TCP_ACK), DAGU_MUX_TCP_WINDOW, 0, 0);
    CHECK(n == 20);
    CHECK(dagu_tcp_parse(buf, n, &seg) == DaguMuxOk);
    CHECK(seg.sport == DAGU_MUX_LOCAL_LOCKDOWN_PORT);
    CHECK(seg.dport == 0x0200);
    CHECK(seg.seq == 0);
    CHECK(seg.ack == 1);
    CHECK(seg.dataOff == 5);
    CHECK(seg.flags == (DAGU_TCP_SYN | DAGU_TCP_ACK));
    CHECK(seg.window == DAGU_MUX_TCP_WINDOW);
    CHECK(seg.checksum == 0); /* measured: the host does not validate */
    CHECK(seg.urgent == 0);
    CHECK(seg.payloadLen == 0);
    CHECK(buf[12] == 0x50);

    n = dagu_tcp_build(buf, sizeof(buf), 0x0200, (UINT16)DAGU_MUX_LOCAL_LOCKDOWN_PORT, 6, 9,
                       (UINT8)(DAGU_TCP_ACK | DAGU_TCP_PSH), 0x0200, kHello, 5);
    CHECK(n == 25);
    CHECK(dagu_tcp_parse(buf, n, &seg) == DaguMuxOk);
    CHECK(seg.payloadLen == 5);
    CHECK(seg.payload == buf + 20);
    CHECK(std::memcmp(seg.payload, kHello, 5) == 0);
    CHECK(seg.seq == 6);
    CHECK(seg.ack == 9);
    CHECK(seg.flags == (DAGU_TCP_ACK | DAGU_TCP_PSH));

    /* SYN must never carry data, and building 0 bytes must fail cleanly. */
    CHECK(dagu_tcp_build(buf, sizeof(buf), 1, 2, 0, 0, DAGU_TCP_SYN, 0x200, kHello, 5) == 0);
    CHECK(dagu_tcp_build(buf, sizeof(buf), 1, 2, 0, 0, DAGU_TCP_SYN | DAGU_TCP_ACK, 0x200, kHello,
                         5) == 0);
    CHECK(dagu_tcp_build(buf, sizeof(buf), 1, 2, 0, 0, DAGU_TCP_ACK, 0x200, 0, 1) == 0);
    CHECK(dagu_tcp_build(buf, 24, 1, 2, 0, 0, DAGU_TCP_ACK, 0x200, kHello, 5) == 0);
    CHECK(dagu_tcp_build(buf, 20, 1, 2, 0, 0, DAGU_TCP_ACK, 0x200, 0, 0) == 20);
    CHECK(dagu_tcp_build(buf, sizeof(buf), 1, 2, 0, 0, 0x40, 0x200, 0, 0) == 0);
    CHECK(dagu_tcp_build(0, 64, 1, 2, 0, 0, DAGU_TCP_ACK, 0x200, 0, 0) == 0);

    /* doff < 5 is malformed; doff > 5 would break "20 + payload == len". */
    std::memset(raw, 0, sizeof(raw));
    raw[12] = 0x40;
    CHECK(dagu_tcp_parse(raw, 20, &seg) == DaguMuxBadHeader);
    raw[12] = 0x60;
    CHECK(dagu_tcp_parse(raw, 20, &seg) == DaguMuxBadLength);
    raw[12] = 0x50;
    CHECK(dagu_tcp_parse(raw, 20, &seg) == DaguMuxOk);
    CHECK(dagu_tcp_parse(raw, 19, &seg) == DaguMuxNeedMore);
    /* A SYN carrying data is rejected by the parser as well as by the builder. */
    std::memset(raw, 0, sizeof(raw));
    raw[12] = 0x50;
    raw[13] = DAGU_TCP_SYN;
    CHECK(dagu_tcp_parse(raw, 21, &seg) == DaguMuxBadLength);
    raw[13] = (UINT8)(DAGU_TCP_SYN | DAGU_TCP_ACK);
    CHECK(dagu_tcp_parse(raw, 21, &seg) == DaguMuxBadLength);
    raw[13] = DAGU_TCP_ACK;
    CHECK(dagu_tcp_parse(raw, 21, &seg) == DaguMuxOk);
    CHECK(dagu_tcp_parse(0, 20, &seg) == DaguMuxBadHeader);

    /* Checksum against independently computed values (Python struct + one's complement). */
    n = dagu_tcp_build(raw, sizeof(raw), 0x0200, 0xF27E, 0, 0, DAGU_TCP_SYN, 0x0200, 0, 0);
    CHECK(n == 20);
    CHECK(dagu_tcp_checksum(raw, 20) == 0xB97E);
    CHECK(dagu_tcp_checksum_pseudo(0x0A000001u, 0x0A000002u, raw, 20) == 0xA561);

    std::memset(chk, 0, sizeof(chk));
    n = dagu_tcp_build(chk, sizeof(chk), 0xF27E, 0x0200, 0, 1, DAGU_TCP_ACK, 0x0200, kDAgu, 4);
    CHECK(n == 24);
    chk[13] = (UINT8)(DAGU_TCP_SYN | DAGU_TCP_ACK); /* same bytes the vector used */
    CHECK(dagu_tcp_checksum(chk, 24) == 0x0DB7);
    CHECK(dagu_tcp_checksum_pseudo(0x0A000001u, 0x0A000002u, chk, 24) == 0xF995);

    std::memset(raw, 0, sizeof(raw));
    n = dagu_tcp_build(raw, sizeof(raw), 0x0200, 0xF27E, 0x1234, 0x5678,
                       (UINT8)(DAGU_TCP_ACK | DAGU_TCP_PSH), 0x0200, kAbc, 3);
    CHECK(n == 23);
    CHECK(dagu_tcp_checksum(raw, n) == 0x8C59);

    std::memset(raw, 0, sizeof(raw));
    n = dagu_tcp_build(raw, sizeof(raw), 0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF,
                       (UINT8)(DAGU_TCP_FLAG_MASK & (UINT8)~DAGU_TCP_SYN), 0xFFFF, kXyz, 3);
    CHECK(n == 23);
    raw[13] = DAGU_TCP_FLAG_MASK; /* all six flags, including the SYN the builder refuses */
    daguBe32Put(raw + 4, 0xFFFFFFFFu);
    daguBe32Put(raw + 8, 0xFFFFFFFFu);
    daguBe16Put(raw + 18, 0xFFFF);
    CHECK(dagu_tcp_checksum(raw, n) == 0xBD46);

    std::memset(raw, 0, sizeof(raw));
    n = dagu_tcp_build(raw, sizeof(raw), 0, 0, 0, 0, 0, 0, 0, 0);
    CHECK(n == 20);
    CHECK(dagu_tcp_checksum(raw, n) == 0xAFFF);

    /* Verification rule on a segment we built: with the checksum stored, the folded sum
     * over the whole segment is 0xFFFF.  (The captured SYN's 0x2E30 was not computed over
     * this synthetic header, so it is not reproducible; the parser only carries it.) */
    {
        UINT8 copySeg[20];
        UINT16 c;
        n = dagu_tcp_build(copySeg, sizeof(copySeg), 0x0200, 0xF27E, 0, 0, DAGU_TCP_SYN, 0x0200,
                           0, 0);
        CHECK(n == 20);
        c = dagu_tcp_checksum(copySeg, 20);
        CHECK(c == 0xB97E);
        daguBe16Put(copySeg + 16, c);
        CHECK(raw_sum(copySeg, 20) == 0xFFFF);
    }
    CHECK(dagu_tcp_checksum(0, 20) == 0);
    CHECK(dagu_tcp_checksum_pseudo(0, 0, 0, 20) == 0);
}

/* ------------------------------------------------------------------------- */
/* 6. state machine: handshake + data                                        */
/* ------------------------------------------------------------------------- */

static void test_sm_handshake_data(void)
{
    DaguMuxSession s = make_session();
    DaguTcpSegment syn = real_syn();
    DaguTcpSegment seg;
    DaguMuxStep step{};
    UINT8 buf[64];
    UINT8 buf2[64];

    SECTION("state machine: SYN/SYN-ACK/ACK, data, duplicates, out-of-order");

    dagu_mux_tcp_input(&s, &syn, &step);
    CHECK(step.nextState == DaguMuxSynRcvd);
    CHECK(s.state == DaguMuxSynRcvd);
    CHECK(step.outCount == 1);
    CHECK(step.out[0].flags == (DAGU_TCP_SYN | DAGU_TCP_ACK));
    CHECK(step.out[0].seq == 0);
    CHECK(step.out[0].ack == 1);
    CHECK(step.out[0].payloadLen == 0);
    CHECK(step.local.kind == DaguMuxActConnect);
    CHECK(step.local.port == DAGU_MUX_LOCAL_LOCKDOWN_PORT);
    CHECK(s.ourSeq == 1);
    CHECK(s.hostSeq == 1);

    /* Retransmitted SYN: answer again, never a second CONNECT. */
    dagu_mux_tcp_input(&s, &syn, &step);
    CHECK(step.nextState == DaguMuxSynRcvd);
    CHECK(step.outCount == 1);
    CHECK(step.out[0].flags == (DAGU_TCP_SYN | DAGU_TCP_ACK));
    CHECK(step.local.kind == DaguMuxActNone);
    CHECK(s.ourSeq == 1);

    CHECK(dagu_mux_tcp_local_ready(&s, &step) == false);
    CHECK(s.state == DaguMuxSynRcvd);
    CHECK(step.outCount == 0);

    seg = build_parse(buf, 0x0200, (UINT16)DAGU_MUX_LOCAL_LOCKDOWN_PORT, 1, 1, DAGU_TCP_ACK, 0, 0);
    dagu_mux_tcp_input(&s, &seg, &step);
    CHECK(step.nextState == DaguMuxEstablished);
    CHECK(s.state == DaguMuxEstablished);
    CHECK(step.outCount == 0);
    CHECK(step.local.kind == DaguMuxActNone);

    seg = build_parse(buf, 0x0200, (UINT16)DAGU_MUX_LOCAL_LOCKDOWN_PORT, 1, 1,
                      (UINT8)(DAGU_TCP_ACK | DAGU_TCP_PSH), kHello, 5);
    dagu_mux_tcp_input(&s, &seg, &step);
    CHECK(s.state == DaguMuxEstablished);
    CHECK(step.local.kind == DaguMuxActSend);
    CHECK(step.local.data == seg.payload);
    CHECK(step.local.len == 5);
    CHECK(step.outCount == 1);
    CHECK(step.out[0].flags == DAGU_TCP_ACK);
    CHECK(step.out[0].seq == 1);
    CHECK(step.out[0].ack == 6);
    CHECK(s.hostSeq == 6);

    /* Duplicate data: dropped, repeated ACK, host sequence unchanged. */
    dagu_mux_tcp_input(&s, &seg, &step);
    CHECK(step.outCount == 1);
    CHECK(step.out[0].flags == DAGU_TCP_ACK);
    CHECK(step.out[0].ack == 6);
    CHECK(step.local.kind == DaguMuxActNone);
    CHECK(s.hostSeq == 6);

    /* Out-of-order data: dropped, repeated ACK. */
    seg = build_parse(buf2, 0x0200, (UINT16)DAGU_MUX_LOCAL_LOCKDOWN_PORT, 9, 1,
                      (UINT8)(DAGU_TCP_ACK | DAGU_TCP_PSH), kHello, 5);
    dagu_mux_tcp_input(&s, &seg, &step);
    CHECK(step.outCount == 1);
    CHECK(step.out[0].ack == 6);
    CHECK(step.local.kind == DaguMuxActNone);
    CHECK(s.hostSeq == 6);

    /* Local -> host data: our sequence advances by the payload length. */
    CHECK(dagu_mux_tcp_local_data(&s, kWorld, 5, &step) == true);
    CHECK(step.outCount == 1);
    CHECK(step.out[0].flags == DAGU_TCP_ACK);   /* device side sends data on a plain ACK, no PSH */
    CHECK(step.out[0].seq == 1);
    CHECK(step.out[0].ack == 6);
    CHECK(step.out[0].payload == kWorld);
    CHECK(step.out[0].payloadLen == 5);
    CHECK(step.local.kind == DaguMuxActNone);
    CHECK(s.ourSeq == 6);

    /* The host's ACK of our data produces nothing. */
    seg = build_parse(buf, 0x0200, (UINT16)DAGU_MUX_LOCAL_LOCKDOWN_PORT, 6, 6, DAGU_TCP_ACK, 0, 0);
    dagu_mux_tcp_input(&s, &seg, &step);
    CHECK(step.outCount == 0);
    CHECK(s.state == DaguMuxEstablished);

    /* Zero-length local read produces no segment. */
    CHECK(dagu_mux_tcp_local_data(&s, kWorld, 0, &step) == false);
    CHECK(step.outCount == 0);
    CHECK(dagu_mux_tcp_local_data(&s, 0, 5, &step) == false);

    /* Host FIN: answer FIN|ACK, close the local socket, enter LAST_ACK. */
    seg = build_parse(buf2, 0x0200, (UINT16)DAGU_MUX_LOCAL_LOCKDOWN_PORT, 6, 6,
                      (UINT8)(DAGU_TCP_FIN | DAGU_TCP_ACK), 0, 0);
    dagu_mux_tcp_input(&s, &seg, &step);
    CHECK(s.state == DaguMuxLastAck);
    CHECK(step.nextState == DaguMuxLastAck);
    CHECK(step.local.kind == DaguMuxActClose);
    CHECK(step.outCount == 1);
    CHECK(step.out[0].flags == (DAGU_TCP_FIN | DAGU_TCP_ACK));
    CHECK(step.out[0].seq == 6);
    CHECK(step.out[0].ack == 7);
    CHECK(s.ourSeq == 7);
    CHECK(s.hostSeq == 7);

    /* Retransmitted FIN in LAST_ACK: acknowledge again. */
    dagu_mux_tcp_input(&s, &seg, &step);
    CHECK(s.state == DaguMuxLastAck);
    CHECK(step.outCount == 1);
    CHECK(step.out[0].flags == DAGU_TCP_ACK);
    CHECK(step.out[0].ack == 7);

    /* Final ACK: the session reaches CLOSED. */
    seg = build_parse(buf, 0x0200, (UINT16)DAGU_MUX_LOCAL_LOCKDOWN_PORT, 7, 7, DAGU_TCP_ACK, 0, 0);
    dagu_mux_tcp_input(&s, &seg, &step);
    CHECK(s.state == DaguMuxClosed);
    CHECK(step.nextState == DaguMuxClosed);
    CHECK(step.outCount == 0);

    /* A stray segment in CLOSED is dropped silently. */
    dagu_mux_tcp_input(&s, &syn, &step);
    CHECK(s.state == DaguMuxSynRcvd); /* a brand-new SYN is legitimate on a freed slot */
}

/* ------------------------------------------------------------------------- */
/* 7. state machine: close paths, reset, races                               */
/* ------------------------------------------------------------------------- */

static void test_sm_close_reset(void)
{
    DaguMuxSession s = make_session();
    DaguTcpSegment syn = real_syn();
    DaguTcpSegment seg;
    DaguMuxStep step{};
    UINT8 buf[64];

    SECTION("state machine: local close/FIN_WAIT, RST, failed connect, ACK races");

    /* Local socket closes first: FIN, then the host's ACK/FIN. */
    establish(&s);
    CHECK(dagu_mux_tcp_local_close(&s, &step) == true);
    CHECK(s.state == DaguMuxFinWait);
    CHECK(step.outCount == 1);
    CHECK(step.out[0].flags == (DAGU_TCP_FIN | DAGU_TCP_ACK));
    CHECK(step.out[0].seq == 1);
    CHECK(step.out[0].ack == 1);
    CHECK(s.ourSeq == 2);

    seg = build_parse(buf, 0x0200, (UINT16)DAGU_MUX_LOCAL_LOCKDOWN_PORT, 1, 2, DAGU_TCP_ACK, 0, 0);
    dagu_mux_tcp_input(&s, &seg, &step);
    CHECK(s.state == DaguMuxFinWait);
    CHECK(step.outCount == 0);

    /* Data after our FIN is acknowledged but not delivered (socket is closed). */
    seg = build_parse(buf, 0x0200, (UINT16)DAGU_MUX_LOCAL_LOCKDOWN_PORT, 1, 2,
                      (UINT8)(DAGU_TCP_ACK | DAGU_TCP_PSH), kHello, 5);
    dagu_mux_tcp_input(&s, &seg, &step);
    CHECK(s.state == DaguMuxFinWait);
    CHECK(step.local.kind == DaguMuxActNone);
    CHECK(step.outCount == 1);
    CHECK(step.out[0].ack == 6);
    CHECK(s.hostSeq == 6);

    seg = build_parse(buf, 0x0200, (UINT16)DAGU_MUX_LOCAL_LOCKDOWN_PORT, 6, 2,
                      (UINT8)(DAGU_TCP_FIN | DAGU_TCP_ACK), 0, 0);
    dagu_mux_tcp_input(&s, &seg, &step);
    CHECK(s.state == DaguMuxLastAck);
    CHECK(step.local.kind == DaguMuxActClose);
    CHECK(step.out[0].flags == (DAGU_TCP_FIN | DAGU_TCP_ACK));
    CHECK(step.out[0].ack == 7);
    CHECK(s.ourSeq == 3);

    seg = build_parse(buf, 0x0200, (UINT16)DAGU_MUX_LOCAL_LOCKDOWN_PORT, 7, 3, DAGU_TCP_ACK, 0, 0);
    dagu_mux_tcp_input(&s, &seg, &step);
    CHECK(s.state == DaguMuxClosed);

    /* RST during SYN_RCVD closes the local connect and lands in RESET. */
    s = make_session();
    dagu_mux_tcp_input(&s, &syn, &step);
    CHECK(s.state == DaguMuxSynRcvd);
    seg = build_parse(buf, 0x0200, (UINT16)DAGU_MUX_LOCAL_LOCKDOWN_PORT, 1, 1,
                      (UINT8)(DAGU_TCP_RST | DAGU_TCP_ACK), 0, 0);
    dagu_mux_tcp_input(&s, &seg, &step);
    CHECK(s.state == DaguMuxReset);
    CHECK(step.nextState == DaguMuxReset);
    CHECK(step.local.kind == DaguMuxActClose);
    CHECK(step.outCount == 0);

    /* RESET is terminal: nothing is answered. */
    dagu_mux_tcp_input(&s, &syn, &step);
    CHECK(s.state == DaguMuxReset);
    CHECK(step.outCount == 0);
    CHECK(step.local.kind == DaguMuxActNone);
    CHECK(dagu_mux_tcp_local_data(&s, kWorld, 5, &step) == false);
    CHECK(dagu_mux_tcp_local_close(&s, &step) == false);
    CHECK(dagu_mux_tcp_local_failed(&s, &step) == false);

    /* Bogus ACK in SYN_RCVD: repeat the SYN-ACK instead of establishing. */
    s = make_session();
    dagu_mux_tcp_input(&s, &syn, &step);
    seg = build_parse(buf, 0x0200, (UINT16)DAGU_MUX_LOCAL_LOCKDOWN_PORT, 1, 77, DAGU_TCP_ACK, 0,
                      0);
    dagu_mux_tcp_input(&s, &seg, &step);
    CHECK(s.state == DaguMuxSynRcvd);
    CHECK(step.outCount == 1);
    CHECK(step.out[0].flags == (DAGU_TCP_SYN | DAGU_TCP_ACK));
    CHECK(step.local.kind == DaguMuxActNone);

    /* Host ACK before connect(2) completes: the wire side is ESTABLISHED at once (RFC 793);
     * the local connect only decides when bytes can be written, never whether we answer. */
    s = make_session();
    dagu_mux_tcp_input(&s, &syn, &step);
    seg = build_parse(buf, 0x0200, (UINT16)DAGU_MUX_LOCAL_LOCKDOWN_PORT, 1, 1, DAGU_TCP_ACK, 0, 0);
    dagu_mux_tcp_input(&s, &seg, &step);
    CHECK(s.state == DaguMuxEstablished);
    CHECK(s.hostAcked == true);
    CHECK(step.nextState == DaguMuxEstablished);
    CHECK(step.outCount == 0); /* pure ACK in, no payload: nothing owed back */
    CHECK(dagu_mux_tcp_local_ready(&s, &step) == false); /* already ESTABLISHED */
    CHECK(s.state == DaguMuxEstablished);
    CHECK(s.localReady == true);
    CHECK(step.outCount == 0);

    /* The first data segment rides on the host's ACK, i.e. it arrives while connect(2) is
     * still in progress.  It must be acknowledged right here -- ack == seq + plen -- and
     * delivered; waiting for local_ready is what made the host retransmit forever. */
    s = make_session();
    dagu_mux_tcp_input(&s, &syn, &step);
    CHECK(s.state == DaguMuxSynRcvd);
    CHECK(s.localReady == false);
    seg = build_parse(buf, 0x0200, (UINT16)DAGU_MUX_LOCAL_LOCKDOWN_PORT, 1, 1,
                      (UINT8)(DAGU_TCP_ACK | DAGU_TCP_PSH), kHello, 5);
    dagu_mux_tcp_input(&s, &seg, &step);
    CHECK(s.state == DaguMuxEstablished);
    CHECK(step.nextState == DaguMuxEstablished);
    CHECK(step.outCount >= 1);
    CHECK((step.out[0].flags & DAGU_TCP_ACK) != 0u);
    CHECK(step.out[0].flags == DAGU_TCP_ACK);
    CHECK(step.out[0].seq == 1);
    CHECK(step.out[0].ack == (UINT32)(seg.seq + seg.payloadLen));
    CHECK(step.out[0].ack == 6);
    CHECK(step.out[0].payloadLen == 0);
    CHECK(step.local.kind == DaguMuxActSend);
    CHECK(step.local.len == 5);
    CHECK(s.hostSeq == 6);
    /* The late local_ready must not undo or advance anything. */
    CHECK(dagu_mux_tcp_local_ready(&s, &step) == false);
    CHECK(s.state == DaguMuxEstablished);
    CHECK(step.outCount == 0);
    /* A retransmission of the same bytes is a duplicate now: repeat the ACK, no second send. */
    dagu_mux_tcp_input(&s, &seg, &step);
    CHECK(step.outCount == 1);
    CHECK(step.out[0].flags == DAGU_TCP_ACK);
    CHECK(step.out[0].ack == 6);
    CHECK(step.local.kind == DaguMuxActNone);
    CHECK(s.hostSeq == 6);

    /* connect(2) failed: RST|ACK and RESET. */
    s = make_session();
    dagu_mux_tcp_input(&s, &syn, &step);
    CHECK(dagu_mux_tcp_local_failed(&s, &step) == true);
    CHECK(s.state == DaguMuxReset);
    CHECK(step.outCount == 1);
    CHECK(step.out[0].flags == (DAGU_TCP_RST | DAGU_TCP_ACK));
    CHECK(step.out[0].seq == 1);
    CHECK(step.out[0].ack == 1);

    /* CLOSED: stray segments are dropped, local helpers refuse. */
    s = make_session();
    seg = build_parse(buf, 0x0200, (UINT16)DAGU_MUX_LOCAL_LOCKDOWN_PORT, 0, 0, DAGU_TCP_ACK, 0, 0);
    dagu_mux_tcp_input(&s, &seg, &step);
    CHECK(s.state == DaguMuxClosed);
    CHECK(step.outCount == 0);
    seg = build_parse(buf, 0x0200, (UINT16)DAGU_MUX_LOCAL_LOCKDOWN_PORT, 0, 0,
                      (UINT8)(DAGU_TCP_RST | DAGU_TCP_ACK), 0, 0);
    dagu_mux_tcp_input(&s, &seg, &step);
    CHECK(s.state == DaguMuxClosed);
    CHECK(step.local.kind == DaguMuxActNone);
    CHECK(dagu_mux_tcp_local_close(&s, &step) == false);
    CHECK(dagu_mux_tcp_local_data(&s, kWorld, 5, &step) == false);
    CHECK(dagu_mux_tcp_local_ready(&s, &step) == false);
}

/* ------------------------------------------------------------------------- */
/* 8. delayed SYN-ACK (CONNECTING): the lockdownd start-up race                */
/* ------------------------------------------------------------------------- */

/* The host's usbmuxd sends its SYN as soon as the vendor interface appears, which on this board is
 * before lockdownd listens on 62078.  The session is admitted *without* an answer (CONNECTING), the
 * glue retries connect(2) and only a successful one releases the SYN-ACK through local_ready; a
 * retransmitted SYN meanwhile only moves the sequence the answer has to acknowledge.  These checks
 * pin that contract, because the alternative -- answering the first SYN with a RST -- is exactly
 * what killed the link on hardware (usbmuxd never retries a refused connection). */
static void test_sm_connect_defer(void)
{
    DaguMuxSession s = make_session();
    DaguTcpSegment syn = real_syn();
    DaguTcpSegment seg;
    DaguMuxStep step{};
    DaguMuxStep out{};
    UINT8 buf[64];

    SECTION("delayed SYN-ACK: a fresh SYN is admitted, not answered");

    CHECK(dagu_mux_tcp_connect_defer(&s, &syn, &step) == true);
    CHECK(s.state == DaguMuxConnecting);
    CHECK(step.nextState == DaguMuxConnecting);
    CHECK(step.outCount == 0); /* nothing on the wire yet */
    CHECK(step.local.kind == DaguMuxActConnect);
    CHECK(step.local.port == DAGU_MUX_LOCAL_LOCKDOWN_PORT);
    CHECK(s.hostPort == 0x0200);
    CHECK(s.hostSeq == 1);
    CHECK(s.ourSeq == 1);
    CHECK(s.localReady == false);
    CHECK(s.hostAcked == false);

    /* Only a bare SYN into CLOSED is admitted: every other shape/state is somebody else's job. */
    CHECK(dagu_mux_tcp_connect_defer(&s, &syn, &out) == false);
    CHECK(out.outCount == 0);
    seg = build_parse(buf, 0x0200, (UINT16)DAGU_MUX_LOCAL_LOCKDOWN_PORT, 0, 0, DAGU_TCP_ACK, 0, 0);
    CHECK(dagu_mux_tcp_connect_defer(&s, &seg, &out) == false);
    seg = build_parse(buf, 0x0200, (UINT16)DAGU_MUX_LOCAL_LOCKDOWN_PORT, 0, 1,
                      (UINT8)(DAGU_TCP_SYN | DAGU_TCP_ACK), 0, 0);
    CHECK(dagu_mux_tcp_connect_defer(&s, &seg, &out) == false);
    s = make_session();
    CHECK(dagu_mux_tcp_connect_defer(&s, &syn, &out) == true);
    s.state = DaguMuxEstablished;
    CHECK(dagu_mux_tcp_connect_defer(&s, &syn, &out) == false);

    SECTION("delayed SYN-ACK: a retransmitted SYN only moves the sequence");

    s = make_session();
    CHECK(dagu_mux_tcp_connect_defer(&s, &syn, &step) == true);
    /* The host retries with a new ISN; no answer, no second CONNECT, no state change. */
    seg = build_parse(buf, 0x0200, (UINT16)DAGU_MUX_LOCAL_LOCKDOWN_PORT, 0x0300, 0, DAGU_TCP_SYN, 0, 0);
    dagu_mux_tcp_input(&s, &seg, &step);
    CHECK(s.state == DaguMuxConnecting);
    CHECK(step.outCount == 0);
    CHECK(step.local.kind == DaguMuxActNone);
    CHECK(s.hostIsn == 0x0300);
    CHECK(s.hostSeq == 0x0301);
    CHECK(s.ourSeq == 1);

    /* A stray ACK/data before our SYN-ACK exists is dropped, never answered and never delivered. */
    seg = build_parse(buf, 0x0200, (UINT16)DAGU_MUX_LOCAL_LOCKDOWN_PORT, 0x0301, 1,
                      (UINT8)(DAGU_TCP_ACK | DAGU_TCP_PSH), kHello, 5);
    dagu_mux_tcp_input(&s, &seg, &step);
    CHECK(s.state == DaguMuxConnecting);
    CHECK(step.outCount == 0);
    CHECK(step.local.kind == DaguMuxActNone);
    CHECK(s.hostSeq == 0x0301);

    SECTION("delayed SYN-ACK: local_ready releases it with the newest sequence");

    CHECK(dagu_mux_tcp_local_ready(&s, &step) == true);
    CHECK(s.state == DaguMuxSynRcvd);
    CHECK(step.nextState == DaguMuxSynRcvd);
    CHECK(step.outCount == 1);
    CHECK(step.out[0].flags == (DAGU_TCP_SYN | DAGU_TCP_ACK));
    CHECK(step.out[0].seq == 0);
    CHECK(step.out[0].ack == 0x0301); /* the newest SYN, not the first one */
    CHECK(s.localReady == true);

    /* The handshake then finishes exactly as the immediate path does. */
    seg = build_parse(buf, 0x0200, (UINT16)DAGU_MUX_LOCAL_LOCKDOWN_PORT, 0x0301, 1, DAGU_TCP_ACK, 0, 0);
    dagu_mux_tcp_input(&s, &seg, &step);
    CHECK(s.state == DaguMuxEstablished);
    CHECK(step.outCount == 0);

    SECTION("delayed SYN-ACK: an exhausted retry budget is the only thing that resets");

    s = make_session();
    CHECK(dagu_mux_tcp_connect_defer(&s, &syn, &step) == true);
    CHECK(dagu_mux_tcp_local_failed(&s, &step) == true);
    CHECK(s.state == DaguMuxReset);
    CHECK(step.nextState == DaguMuxReset);
    CHECK(step.outCount == 1);
    CHECK(step.out[0].flags == (DAGU_TCP_RST | DAGU_TCP_ACK));
    CHECK(step.out[0].seq == 1);
    CHECK(step.out[0].ack == 1);

    /* A RST from the host while CONNECTING tears the session down (and reports the close). */
    s = make_session();
    CHECK(dagu_mux_tcp_connect_defer(&s, &syn, &step) == true);
    seg = build_parse(buf, 0x0200, (UINT16)DAGU_MUX_LOCAL_LOCKDOWN_PORT, 1, 0, DAGU_TCP_RST, 0, 0);
    dagu_mux_tcp_input(&s, &seg, &step);
    CHECK(s.state == DaguMuxReset);
    CHECK(step.local.kind == DaguMuxActClose);
    CHECK(step.outCount == 0);
}


/* ------------------------------------------------------------------------- */
/* 9. TCP sequence numbers are 32 bits: 64 KiB and 2^32 crossings            */
/* ------------------------------------------------------------------------- */

/* 1 KiB of payload, so the 64 KiB boundary can be placed exactly on a chunk edge. */
static UINT8 gChunk1024[1024];

static void fill_chunk(UINT8 seed)
{
    UINTN i;

    for (i = 0; i < sizeof(gChunk1024); ++i) {
        gChunk1024[i] = (UINT8)(seed + (UINT8)i);
    }
}

/* Device -> host, 128 KiB.  With a 16-bit ourSeq the 64th 1024-byte chunk would be numbered
 * 0x0000 instead of 0x00010000, so the host would drop it and every segment after it as out of
 * window -- the link stalls for good at 64 KiB.  The on-wire fields are compared as bytes as
 * well as through the parsed descriptor, because a truncation shows up as a zero high half. */
static void test_seq32_device_to_host(void)
{
    DaguMuxSession s = make_session();
    DaguTcpSegment seg;
    DaguMuxStep step{};
    UINT8 buf[1100];
    UINT32 sent = 0;
    UINT32 i;

    SECTION("32-bit seq: device -> host, 128 x 1024 B crosses 64 KiB");

    establish(&s);
    /* After the handshake ourSeq is 1; moving it to 0 puts the 64th 1024-byte chunk exactly on
     * 0x00010000 -- the value a 16-bit counter stores as 0 -- without inventing a state. */
    s.ourSeq = 0;
    fill_chunk(0x40);

    for (i = 0; i < 128u; ++i) {
        CHECK(dagu_mux_tcp_local_data(&s, gChunk1024, sizeof(gChunk1024), &step) == true);
        CHECK(step.outCount == 1u);
        CHECK(step.out[0].flags == DAGU_TCP_ACK);
        CHECK(step.out[0].seq == sent);
        CHECK(step.out[0].ack == s.hostSeq); /* the host sent no bytes: ack stays 1 */
        if (i == 63u) {
            CHECK(step.out[0].seq == 0x0000FC00u); /* last chunk wholly below the boundary */
        }
        if (i == 64u) {
            CHECK(step.out[0].seq == 0x00010000u);
            /* 00 01 00 00 on the wire.  A 16-bit seq would produce 00 00 00 00 here. */
            CHECK_WIRE_SEQ_ACK(step.out[0], 0x00010000u, 1u, "seq crossing 64 KiB");
        }
        sent += (UINT32)sizeof(gChunk1024);
    }
    CHECK(sent == 0x00020000u); /* 128 KiB */
    CHECK(s.ourSeq == 0x00020000u);
    CHECK(s.state == DaguMuxEstablished);

    /* Close after the bulk stream: FIN|ACK carries our 32-bit sequence and the exact 32-bit ack
     * the host waits for, and LAST_ACK only accepts that ack. */
    seg = build_parse(buf, 0x0200, (UINT16)DAGU_MUX_LOCAL_LOCKDOWN_PORT, s.hostSeq, s.ourSeq,
                      (UINT8)(DAGU_TCP_FIN | DAGU_TCP_ACK), 0, 0);
    dagu_mux_tcp_input(&s, &seg, &step);
    CHECK(s.state == DaguMuxLastAck);
    CHECK(step.local.kind == DaguMuxActClose);
    CHECK(step.outCount == 1u);
    CHECK(step.out[0].flags == (DAGU_TCP_FIN | DAGU_TCP_ACK));
    CHECK(step.out[0].seq == 0x00020000u);
    CHECK(step.out[0].ack == 2u);
    CHECK_WIRE_SEQ_ACK(step.out[0], 0x00020000u, 2u, "FIN|ACK after 128 KiB");
    CHECK(s.ourSeq == 0x00020001u); /* the FIN consumed one sequence number */
    CHECK(s.hostSeq == 2u);

    /* The low 16 bits of our FIN (0x0001) must not be mistaken for the acknowledgment. */
    seg = build_parse(buf, 0x0200, (UINT16)DAGU_MUX_LOCAL_LOCKDOWN_PORT, 2u, 1u, DAGU_TCP_ACK, 0,
                      0);
    dagu_mux_tcp_input(&s, &seg, &step);
    CHECK(s.state == DaguMuxLastAck);
    CHECK(step.outCount == 0u);

    seg = build_parse(buf, 0x0200, (UINT16)DAGU_MUX_LOCAL_LOCKDOWN_PORT, 2u, 0x00020001u,
                      DAGU_TCP_ACK, 0, 0);
    dagu_mux_tcp_input(&s, &seg, &step);
    CHECK(s.state == DaguMuxClosed);
    CHECK(step.nextState == DaguMuxClosed);
}

/* Host -> device, more than 64 KiB.  hostSeq is the ack we owe the host, so a 16-bit counter here
 * makes every acknowledgment look like a duplicate and the host retransmits its payload forever. */
static void test_seq32_host_to_device(void)
{
    DaguMuxSession s = make_session();
    DaguTcpSegment seg;
    DaguMuxStep step{};
    UINT8 buf[1100];
    UINT32 i;

    SECTION("32-bit seq: host -> device, > 64 KiB crosses into hostSeq 0x00010000");

    establish(&s); /* hostSeq == 1, ourSeq == 1 */
    fill_chunk(0x80);

    /* 63 x 1024 B moves hostSeq to 0x0000FC01; the 1023-byte segment after it makes the very
     * next expected host sequence exactly 0x00010000, in one acknowledged step. */
    for (i = 0; i < 63u; ++i) {
        seg = build_parse_cap(buf, sizeof(buf), 0x0200, (UINT16)DAGU_MUX_LOCAL_LOCKDOWN_PORT,
                              s.hostSeq, s.ourSeq, (UINT8)(DAGU_TCP_ACK | DAGU_TCP_PSH), gChunk1024,
                              sizeof(gChunk1024));
        dagu_mux_tcp_input(&s, &seg, &step);
        CHECK(s.state == DaguMuxEstablished);
        CHECK(step.local.kind == DaguMuxActSend);
        CHECK(step.local.len == sizeof(gChunk1024));
        CHECK(step.outCount == 1u);
        CHECK(step.out[0].flags == DAGU_TCP_ACK);
        CHECK(step.out[0].ack == s.hostSeq);
    }
    CHECK(s.hostSeq == 0x0000FC01u); /* 1 + 63 * 1024 */

    seg = build_parse_cap(buf, sizeof(buf), 0x0200, (UINT16)DAGU_MUX_LOCAL_LOCKDOWN_PORT, s.hostSeq,
                          s.ourSeq, (UINT8)(DAGU_TCP_ACK | DAGU_TCP_PSH), gChunk1024, 1023u);
    dagu_mux_tcp_input(&s, &seg, &step);
    CHECK(s.hostSeq == 0x00010000u);
    CHECK(step.local.len == 1023u);
    CHECK(step.outCount == 1u);
    CHECK(step.out[0].ack == 0x00010000u);
    CHECK_WIRE_SEQ_ACK(step.out[0], s.ourSeq, 0x00010000u, "ack crossing 64 KiB");

    /* Keep going to a full 128 KiB of host bytes: every ack stays 32 bits. */
    for (i = 0; i < 64u; ++i) {
        seg = build_parse_cap(buf, sizeof(buf), 0x0200, (UINT16)DAGU_MUX_LOCAL_LOCKDOWN_PORT,
                              s.hostSeq, s.ourSeq, (UINT8)(DAGU_TCP_ACK | DAGU_TCP_PSH), gChunk1024,
                              sizeof(gChunk1024));
        dagu_mux_tcp_input(&s, &seg, &step);
        CHECK(step.local.kind == DaguMuxActSend);
        CHECK(step.outCount == 1u);
        CHECK(step.out[0].ack == s.hostSeq);
    }
    CHECK(s.hostSeq == 0x00020000u); /* 128 KiB */

    /* FIN at 0x00020000: the answer acknowledges 0x00020001, which no 16-bit field holds. */
    seg = build_parse(buf, 0x0200, (UINT16)DAGU_MUX_LOCAL_LOCKDOWN_PORT, 0x00020000u, s.ourSeq,
                      (UINT8)(DAGU_TCP_FIN | DAGU_TCP_ACK), 0, 0);
    dagu_mux_tcp_input(&s, &seg, &step);
    CHECK(s.state == DaguMuxLastAck);
    CHECK(s.hostSeq == 0x00020001u);
    CHECK(step.outCount == 1u);
    CHECK(step.out[0].seq == 1u); /* our FIN, ourSeq had not advanced */
    CHECK(step.out[0].ack == 0x00020001u);
    CHECK_WIRE_SEQ_ACK(step.out[0], 1u, 0x00020001u, "FIN|ACK at hostSeq 0x00020000");

    seg = build_parse(buf, 0x0200, (UINT16)DAGU_MUX_LOCAL_LOCKDOWN_PORT, 0x00020001u, 2u,
                      DAGU_TCP_ACK, 0, 0);
    dagu_mux_tcp_input(&s, &seg, &step);
    CHECK(s.state == DaguMuxClosed);
}

/* A host ISN with the high half set, and both directions wrapping 2^32 naturally: a truncation
 * anywhere in the handshake, the data or the close shows up as a different byte quad. */
static void test_seq32_wrap(void)
{
    DaguMuxSession s = make_session();
    DaguTcpSegment seg;
    DaguMuxStep step{};
    UINT8 buf[1100];

    SECTION("32-bit seq: host ISN 0xFFFFFF80 and the 2^32 wrap");

    fill_chunk(0xC0);

    /* Truncating this ISN makes the SYN-ACK acknowledge 0x0081 and the host rejects the
     * handshake outright, so the SYN-ACK bytes are the load-bearing check here. */
    seg = build_parse(buf, 0x0200, (UINT16)DAGU_MUX_LOCAL_LOCKDOWN_PORT, 0xFFFFFF80u, 0u, DAGU_TCP_SYN,
                      0, 0);
    dagu_mux_tcp_input(&s, &seg, &step);
    CHECK(s.state == DaguMuxSynRcvd);
    CHECK(s.hostIsn == 0xFFFFFF80u);
    CHECK(s.hostSeq == 0xFFFFFF81u);
    CHECK(step.outCount == 1u);
    CHECK(step.out[0].flags == (DAGU_TCP_SYN | DAGU_TCP_ACK));
    CHECK(step.out[0].ack == 0xFFFFFF81u);
    CHECK_WIRE_SEQ_ACK(step.out[0], 0u, 0xFFFFFF81u, "SYN-ACK for ISN 0xFFFFFF80");

    /* A retransmitted SYN repeats the same 32-bit acknowledgment. */
    dagu_mux_tcp_input(&s, &seg, &step);
    CHECK(s.hostIsn == 0xFFFFFF80u);
    CHECK(step.outCount == 1u);
    CHECK(step.out[0].ack == 0xFFFFFF81u);

    /* Third handshake ACK, then 128 host bytes that carry hostSeq across the 2^32 boundary. */
    seg = build_parse(buf, 0x0200, (UINT16)DAGU_MUX_LOCAL_LOCKDOWN_PORT, 0xFFFFFF81u, 1u,
                      DAGU_TCP_ACK, 0, 0);
    dagu_mux_tcp_input(&s, &seg, &step);
    CHECK(s.state == DaguMuxEstablished);
    CHECK(s.hostAcked == true);

    seg = build_parse_cap(buf, sizeof(buf), 0x0200, (UINT16)DAGU_MUX_LOCAL_LOCKDOWN_PORT,
                          0xFFFFFF81u, s.ourSeq, (UINT8)(DAGU_TCP_ACK | DAGU_TCP_PSH), gChunk1024,
                          128u);
    dagu_mux_tcp_input(&s, &seg, &step);
    CHECK(s.hostSeq == 0x00000001u); /* 0xFFFFFF81 + 0x80, naturally wrapped */
    CHECK(step.local.kind == DaguMuxActSend);
    CHECK(step.local.len == 128u);
    CHECK(step.outCount == 1u);
    CHECK(step.out[0].ack == 0x00000001u);
    CHECK_WIRE_SEQ_ACK(step.out[0], s.ourSeq, 0x00000001u, "ack after the 2^32 wrap");

    seg = build_parse(buf, 0x0200, (UINT16)DAGU_MUX_LOCAL_LOCKDOWN_PORT, 1u, s.ourSeq,
                      (UINT8)(DAGU_TCP_FIN | DAGU_TCP_ACK), 0, 0);
    dagu_mux_tcp_input(&s, &seg, &step);
    CHECK(s.state == DaguMuxLastAck);
    CHECK(s.hostSeq == 2u);
    CHECK(step.outCount == 1u);
    CHECK(step.out[0].seq == 1u);
    CHECK(step.out[0].ack == 2u);
    CHECK_WIRE_SEQ_ACK(step.out[0], 1u, 2u, "FIN|ACK after the 2^32 wrap");

    seg = build_parse(buf, 0x0200, (UINT16)DAGU_MUX_LOCAL_LOCKDOWN_PORT, 2u, 2u, DAGU_TCP_ACK, 0, 0);
    dagu_mux_tcp_input(&s, &seg, &step);
    CHECK(s.state == DaguMuxClosed);

    /* The other direction's wrap: our own sequence crossing 0xFFFFFFFF in two ordinary writes. */
    s = make_session();
    establish(&s); /* ourSeq == 1, hostSeq == 1 */
    s.ourSeq = 0xFFFFFFF0u;

    CHECK(dagu_mux_tcp_local_data(&s, gChunk1024, 32u, &step) == true);
    CHECK(step.out[0].seq == 0xFFFFFFF0u);
    CHECK_WIRE_SEQ_ACK(step.out[0], 0xFFFFFFF0u, s.hostSeq, "seq just below 2^32");
    CHECK(s.ourSeq == 0x00000010u); /* 32-bit natural wrap, not 0 */

    CHECK(dagu_mux_tcp_local_data(&s, gChunk1024, 16u, &step) == true);
    CHECK(step.out[0].seq == 0x00000010u);
    CHECK_WIRE_SEQ_ACK(step.out[0], 0x00000010u, s.hostSeq, "seq after the 2^32 wrap");
    CHECK(s.ourSeq == 0x00000020u);
}

/* 10. session table                                                          */
/* ------------------------------------------------------------------------- */

static void test_sessions(void)
{
    DaguMuxSessionTable t;
    DaguMuxSession *a;
    DaguMuxSession *b;
    DaguMuxSession *c;
    DaguMuxSession *d;
    DaguMuxSession *e;
    UINT32 i;
    UINT8 used;

    SECTION("session table: 4 slots, find by host port, reuse");

    dagu_mux_table_init(&t);
    CHECK(t.sessions[0].state == DaguMuxClosed);
    CHECK(t.sessions[1].state == DaguMuxClosed);
    CHECK(t.sessions[2].state == DaguMuxClosed);
    CHECK(t.sessions[3].state == DaguMuxClosed);
    CHECK(t.used[0] == 0);
    CHECK(t.used[1] == 0);
    CHECK(t.used[2] == 0);
    CHECK(t.used[3] == 0);

    a = dagu_mux_session_alloc(&t, 0x0200, (UINT16)DAGU_MUX_LOCAL_LOCKDOWN_PORT);
    b = dagu_mux_session_alloc(&t, 0x0201, (UINT16)DAGU_MUX_LOCAL_LOCKDOWN_PORT);
    c = dagu_mux_session_alloc(&t, 0x0202, (UINT16)DAGU_MUX_LOCAL_LOCKDOWN_PORT);
    d = dagu_mux_session_alloc(&t, 0x0203, (UINT16)DAGU_MUX_LOCAL_LOCKDOWN_PORT);
    CHECK(a != 0);
    CHECK(b != 0);
    CHECK(c != 0);
    CHECK(d != 0);
    CHECK(a->state == DaguMuxClosed);
    CHECK(b->state == DaguMuxClosed);
    CHECK(a->hostPort == 0x0200);
    CHECK(a->localPort == DAGU_MUX_LOCAL_LOCKDOWN_PORT);
    CHECK(d->hostPort == 0x0203);
    e = dagu_mux_session_alloc(&t, 0x0204, (UINT16)DAGU_MUX_LOCAL_LOCKDOWN_PORT);
    CHECK(e == 0);

    CHECK(dagu_mux_session_find_by_port(&t, 0x0200) == a);
    CHECK(dagu_mux_session_find_by_port(&t, 0x0202) == c);
    CHECK(dagu_mux_session_find_by_port(&t, 0x0203) == d);
    CHECK(dagu_mux_session_find_by_port(&t, 0x0999) == 0);

    dagu_mux_session_free(&t, b);
    CHECK(t.used[1] == 0);
    CHECK(b->state == DaguMuxClosed);
    CHECK(dagu_mux_session_find_by_port(&t, 0x0201) == 0);
    e = dagu_mux_session_alloc(&t, 0x0205, (UINT16)DAGU_MUX_LOCAL_LOCKDOWN_PORT);
    CHECK(e == b); /* the freed slot is reused */
    CHECK(e != 0);
    CHECK(dagu_mux_session_find_by_port(&t, 0x0205) == e);
    CHECK(dagu_mux_session_find_by_port(&t, 0x0201) == 0);

    /* Freeing is idempotent and NULL-safe. */
    dagu_mux_session_free(&t, 0);
    dagu_mux_session_free(&t, e);
    used = 0;
    for (i = 0; i < DAGU_MUX_MAX_SESSIONS; ++i) {
        used = (UINT8)(used + t.used[i]);
    }
    CHECK(used == 3);
    dagu_mux_session_free(&t, e);
    CHECK(t.used[1] == 0);

    CHECK(dagu_mux_session_alloc(0, 0, 0) == 0);
    CHECK(dagu_mux_session_find_by_port(0, 0) == 0);
    dagu_mux_table_init(0);
    CHECK(1); /* NULL-safe table init is a no-op */
}

/* ------------------------------------------------------------------------- */
/* 11. stream reassembly                                                     */
/* ------------------------------------------------------------------------- */

static DaguMuxStream gStream;
static UINT8 gJunk[DAGU_MUX_STREAM_CAP];

static void test_stream(void)
{
    DaguMuxFrame frames[4];
    DaguMuxFrame one;
    UINTN count;
    UINT8 pair[40];
    UINT8 hdr[8];
    UINTN n;
    DaguMuxStatus status;

    SECTION("stream: one packet many frames, one frame two packets, overflow");

    dagu_mux_stream_init(&gStream);
    CHECK(gStream.used == 0);
    CHECK(gStream.frames == 0);
    CHECK(gStream.errors == 0);
    CHECK(gStream.overflows == 0);

    /* Two version frames in one bulk packet. */
    std::memcpy(pair, kVersionFrame, 20);
    std::memcpy(pair + 20, kVersionFrame, 20);
    std::memset(frames, 0, sizeof(frames));
    status = dagu_mux_stream_push(&gStream, pair, sizeof(pair), frames, 4, &count);
    CHECK(status == DaguMuxOk);
    CHECK(count == 2);
    CHECK(gStream.used == 0);
    CHECK(gStream.frames == 2);
    CHECK(frames[0].header.proto == 0);
    CHECK(frames[0].header.length == 20);
    CHECK(frames[0].payloadLen == 12);
    CHECK(daguBe32(frames[0].payload) == 2);
    CHECK(daguBe32(frames[0].payload + 4) == 8);
    CHECK(daguBe32(frames[0].payload + 8) == 0);
    CHECK(frames[1].payloadLen == 12);
    CHECK(daguBe32(frames[1].payload) == 2);

    /* One SYN frame split across two bulk packets: half waits, then completes. */
    dagu_mux_stream_init(&gStream);
    status = dagu_mux_stream_push(&gStream, kSynFrame, 16, frames, 4, &count);
    CHECK(status == DaguMuxOk);
    CHECK(count == 0);
    CHECK(gStream.used == 16);
    status = dagu_mux_stream_push(&gStream, kSynFrame + 16, 20, frames, 4, &count);
    CHECK(status == DaguMuxOk);
    CHECK(count == 1);
    CHECK(frames[0].header.proto == 6);
    CHECK(frames[0].header.length == 36);
    CHECK(frames[0].header.magic == DAGU_MUX_MAGIC);
    CHECK(frames[0].payloadLen == 20);
    CHECK(daguBe16(frames[0].payload) == 0x0200);
    CHECK(gStream.used == 0);

    /* An 8-byte v1 frame has no payload and still comes out whole. */
    dagu_mux_stream_init(&gStream);
    n = 0;
    CHECK(dagu_mux_build_header(hdr, sizeof(hdr), 1, DAGU_MUX_PROTO_PLIST, 8, 0, 0, &n) ==
          DaguMuxOk);
    status = dagu_mux_stream_push(&gStream, hdr, n, frames, 4, &count);
    CHECK(status == DaguMuxOk);
    CHECK(count == 1);
    CHECK(frames[0].header.headerLen == 8);
    CHECK(frames[0].payloadLen == 0);
    CHECK(frames[0].payload == 0);

    /* A chunk that cannot fit is rejected and leaves the pending bytes intact. */
    dagu_mux_stream_init(&gStream);
    daguBe32Put(hdr, DAGU_MUX_PROTO_PLIST);
    daguBe32Put(hdr + 4, 100);
    status = dagu_mux_stream_push(&gStream, hdr, 8, frames, 4, &count);
    CHECK(status == DaguMuxOk);
    CHECK(count == 0);
    CHECK(gStream.used == 8);
    status = dagu_mux_stream_push(&gStream, gJunk, DAGU_MUX_STREAM_CAP - 8 + 1, frames, 4, &count);
    CHECK(status == DaguMuxOverflow);
    CHECK(count == 0);
    CHECK(gStream.used == 8);
    CHECK(gStream.overflows == 1);

    /* Malformed streams are dropped whole and counted. */
    dagu_mux_stream_init(&gStream);
    daguBe32Put(hdr, 9);
    daguBe32Put(hdr + 4, 8);
    status = dagu_mux_stream_push(&gStream, hdr, 8, frames, 4, &count);
    CHECK(status == DaguMuxBadProto);
    CHECK(count == 0);
    CHECK(gStream.used == 0);
    CHECK(gStream.errors == 1);

    dagu_mux_stream_init(&gStream);
    daguBe32Put(hdr, DAGU_MUX_PROTO_TCP);
    daguBe32Put(hdr + 4, 7);
    CHECK(dagu_mux_stream_push(&gStream, hdr, 8, frames, 4, &count) == DaguMuxBadLength);

    /* Too few output slots: consume nothing, then drain with a bigger array. */
    dagu_mux_stream_init(&gStream);
    std::memcpy(pair, kVersionFrame, 20);
    std::memcpy(pair + 20, kVersionFrame, 20);
    CHECK(dagu_mux_stream_push(&gStream, pair, 40, &one, 1, &count) == DaguMuxNoSpace);
    CHECK(count == 0);
    CHECK(gStream.used == 40);
    CHECK(dagu_mux_stream_push(&gStream, 0, 0, frames, 4, &count) == DaguMuxOk);
    CHECK(count == 2);
    CHECK(gStream.used == 0);

    /* No complete frame and a zero-sized output array is fine. */
    dagu_mux_stream_init(&gStream);
    CHECK(dagu_mux_stream_push(&gStream, kSynFrame, 8, 0, 0, &count) == DaguMuxOk);
    CHECK(count == 0);
    CHECK(gStream.used == 8);

    /* NULL guards. */
    CHECK(dagu_mux_stream_push(0, kSynFrame, 8, frames, 4, &count) == DaguMuxBadHeader);
    CHECK(dagu_mux_stream_push(&gStream, 0, 8, frames, 4, &count) == DaguMuxBadHeader);
    CHECK(dagu_mux_stream_push(&gStream, kSynFrame, 8, frames, 4, 0) == DaguMuxBadHeader);

    SECTION("stream: a frame split exactly at the v2/v1 classification boundary");
    /* 12 bytes contain the magic but not the declared length's bytes: wait. */
    dagu_mux_stream_init(&gStream);
    CHECK(dagu_mux_stream_push(&gStream, kSynFrame, 12, frames, 4, &count) == DaguMuxOk);
    CHECK(count == 0);
    CHECK(gStream.used == 12);
    CHECK(dagu_mux_stream_push(&gStream, kSynFrame + 12, 24, frames, 4, &count) == DaguMuxOk);
    CHECK(count == 1);
    CHECK(frames[0].header.version == 2);
    CHECK(frames[0].header.headerLen == 16);
    CHECK(gStream.frames == 1);
}

/* ------------------------------------------------------------------------- */
/* main                                                                      */
/* ------------------------------------------------------------------------- */
/* 12. the proto=2 frame is not TCP                                          */
/* ------------------------------------------------------------------------- */

/* The third frame macOS usbmuxd sends, byte for byte from the wire capture: 17 bytes, proto 2,
 * a 16-byte v2 header and one payload byte.  It is the host-log-level announcement, and the kernel
 * side dispatches it by proto before anything can treat its bytes as a TCP segment.  These checks
 * pin the two facts that dispatch depends on: how the header classifies, and that the payload is
 * not a segment. */
static const UINT8 kLogLevelFrame[17] = {
    0x00, 0x00, 0x00, 0x02, /* proto 2, not TCP */
    0x00, 0x00, 0x00, 0x11, /* length 17 */
    0xfe, 0xed, 0xfa, 0xce, /* magic */
    0x00, 0x00,             /* tx_seq 0 */
    0xff, 0xff,             /* rx_seq 0xFFFF */
    0xff,                   /* payload: the level the host asked for */
};

static void test_log_level_frame(void)
{
    DaguMuxHeader hdr{};
    DaguTcpSegment seg{};
    DaguMuxFrame frames[4];
    UINT8 both[sizeof(kLogLevelFrame) + sizeof(kSynFrame)];
    UINTN count = 0;

    SECTION("proto=2: classified as a v2 frame with one payload byte");
    CHECK(dagu_mux_parse_header(kLogLevelFrame, sizeof(kLogLevelFrame), &hdr) == DaguMuxOk);
    CHECK(hdr.proto == DAGU_MUX_PROTO_PLIST);
    CHECK(hdr.proto != DAGU_MUX_PROTO_TCP);
    CHECK(hdr.version == 2);
    CHECK(hdr.headerLen == DAGU_MUX_V2_HDR_LEN);
    CHECK(hdr.length == 17);
    CHECK(hdr.magic == DAGU_MUX_MAGIC);
    CHECK(hdr.txSeq == 0);
    CHECK(hdr.rxSeq == 0xFFFF);
    CHECK(hdr.length - hdr.headerLen == 1);
    CHECK(kLogLevelFrame[hdr.headerLen] == 0xFF);

    /* Its payload is one byte, so it can never be a TCP segment: a caller that skipped the proto
     * check would get NeedMore here instead of a bogus flow. */
    SECTION("proto=2 payload is not a TCP segment");
    CHECK(dagu_tcp_parse(kLogLevelFrame + hdr.headerLen, hdr.length - hdr.headerLen, &seg) ==
          DaguMuxNeedMore);

    /* One bulk transfer can carry the proto=2 frame and the TCP SYN back to back; the stream
     * reassembler must hand them out as two frames, in order, with their protos intact -- that is
     * exactly what the kernel dispatch loop walks. */
    SECTION("proto=2 and proto=6 in one transfer stay two frames");
    dagu_mux_stream_init(&gStream);
    std::memcpy(both, kLogLevelFrame, sizeof(kLogLevelFrame));
    std::memcpy(both + sizeof(kLogLevelFrame), kSynFrame, sizeof(kSynFrame));
    CHECK(dagu_mux_stream_push(&gStream, both, sizeof(both), frames, 4, &count) == DaguMuxOk);
    CHECK(count == 2);
    CHECK(frames[0].header.proto == DAGU_MUX_PROTO_PLIST);
    CHECK(frames[0].payloadLen == 1);
    CHECK(frames[0].payload[0] == 0xFF); /* the payload points into the stream buffer, not `both` */
    CHECK(frames[1].header.proto == DAGU_MUX_PROTO_TCP);
    CHECK(frames[1].header.headerLen == DAGU_MUX_V2_HDR_LEN);
    CHECK(frames[1].payloadLen == sizeof(kSynFrame) - DAGU_MUX_V2_HDR_LEN);
    CHECK(dagu_tcp_parse(frames[1].payload, frames[1].payloadLen, &seg) == DaguMuxOk);
    CHECK((seg.flags & DAGU_TCP_SYN) != 0u);
    CHECK(seg.sport == 0x0200);
    CHECK(seg.dport == DAGU_MUX_LOCAL_LOCKDOWN_PORT);
    CHECK(gStream.used == 0);
}

/* ------------------------------------------------------------------------- */
/* main                                                                      */
/* ------------------------------------------------------------------------- */

int main(void)
{
    std::printf("dagu usbmux host tests (package/UsbDagu/DaguUsbMux)\n");

    test_be_helpers();
    test_version_frame();
    test_log_level_frame();
    test_real_syn_vector();
    test_header_codec();
    test_tcp_codec();
    test_sm_handshake_data();
    test_sm_close_reset();
    test_sm_connect_defer();
    test_seq32_device_to_host();
    test_seq32_host_to_device();
    test_seq32_wrap();
    test_sessions();
    test_stream();

    if (g_failures != 0) {
        std::printf("FAILED: %d of %d checks failed\n", g_failures, g_checks);
        return 1;
    }
    std::printf("PASS: %d checks\n", g_checks);
    return 0;
}

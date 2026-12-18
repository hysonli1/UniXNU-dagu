/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host test for DaguSlpiIoBuf.h: the reverse-RPC listener's `iobuffer` codec.
 *
 * This is the byte format that made the first device round answer AEE_EBADPARM on
 * `remotectl_open`: the nested inbufs blob is not a flat concatenation of the buffers, it is a
 * length-prefixed stream with an 8-byte alignment rule that applies *before* a payload and never
 * after a zero-length one. hexagonrpcd's iobuffer.c is the reference; every offset below was
 * written out by hand from its `inbuf_decode()` / `outbufs_encode()` so a change to the codec
 * fails here instead of on a phone.
 *
 * What is pinned:
 *   1. decode offsets for lengths 0, 4, 8, 22 and 256, including the "no padding after a zero
 *      length" rule (a zero-length slice is exactly its 4-byte word);
 *   2. encode offsets for the same set, with the padding zero-filled before the payload;
 *   3. the fread shape: out[0] = 8 bytes then out[1] = 4096 bytes, and the decoder reading the
 *      same blob back as two slices;
 *   4. round trips: whatever encode writes, decode reads back with identical pointers/lengths;
 *   5. the bounds: a truncated length word, a length that overruns the blob, more slices than
 *      the ceiling, and an output window too small to hold a slice (which must mark `over` and
 *      not write past the end).
 *
 * Build/run (as suite 10 of run-host-tests.sh):
 *   clang++ -std=c++17 -Wall -Wextra -Werror -I package/core/Common \
 *       -I package/drivers/Sensors/qcom/slpi/fastrpc \
 *       package/drivers/Sensors/tests/sensors_iobuf_test.cpp -o /tmp/sensors_iobuf_test
 */
#include <cstdio>
#include <cstring>

#include "DaguSlpiIoBuf.h"

static int gChecks;
static int gFailures;

static void Check(bool ok, const char *what, int line)
{
    ++gChecks;
    if (!ok) {
        ++gFailures;
        std::printf("FAIL line %d: %s\n", line, what);
    }
}

#define CHECK(c) Check((c), #c, __LINE__)
#define CHECK_EQ(want, got)                                                                    \
    do {                                                                                       \
        const unsigned long long w = (unsigned long long)(want);                               \
        const unsigned long long g = (unsigned long long)(got);                                \
        ++gChecks;                                                                             \
        if (w != g) {                                                                          \
            ++gFailures;                                                                       \
            std::printf("FAIL line %d: want 0x%llx got 0x%llx (%s)\n", __LINE__, w, g, #got);   \
        }                                                                                      \
    } while (0)

static void PutLe32(unsigned char *p, unsigned v)
{
    p[0] = (unsigned char)(v & 0xffu);
    p[1] = (unsigned char)((v >> 8) & 0xffu);
    p[2] = (unsigned char)((v >> 16) & 0xffu);
    p[3] = (unsigned char)((v >> 24) & 0xffu);
}

static unsigned GetLe32(const unsigned char *p)
{
    return (unsigned)p[0] | ((unsigned)p[1] << 8) | ((unsigned)p[2] << 16) | ((unsigned)p[3] << 24);
}

/* ---- 1. the decode offsets --------------------------------------------------------------- */
static void TestDecodeOffsets()
{
    unsigned char buf[1024];
    DaguIoBufSlice s[DAGU_IOBUF_MAX_SLICES];

    /* A zero-length slice is only its word: the next word starts at offset 4, with no padding. */
    std::memset(buf, 0, sizeof(buf));
    PutLe32(buf + 0, 0);
    PutLe32(buf + 4, 4);
    std::memset(buf + 8, 0xAA, 4);
    CHECK(dagu_iobuf_decode(buf, 12u, 2u, s) == TRUE);
    CHECK(s[0].p == nullptr && s[0].s == 0u);
    CHECK_EQ(4u, s[1].s);
    CHECK_EQ(0xAAAAAAAAu, (unsigned)s[1].p[0] | ((unsigned)s[1].p[1] << 8) |
                              ((unsigned)s[1].p[2] << 16) | ((unsigned)s[1].p[3] << 24));

    /* len = 4 is followed by 4 bytes of padding, so the payload really starts at 8. */
    std::memset(buf, 0, sizeof(buf));
    PutLe32(buf + 0, 4);
    std::memset(buf + 4, 0x55, 4);   /* padding: must be skipped, not read */
    std::memset(buf + 8, 0x11, 4);
    CHECK(dagu_iobuf_decode(buf, 12u, 1u, s) == TRUE);
    CHECK_EQ(4u, s[0].s);
    CHECK_EQ(0x11u, s[0].p[0]);
    CHECK_EQ((unsigned long)(buf + 8), (unsigned long)s[0].p);

    /* len = 8 starts its payload at 8 with no padding (8 is already aligned). */
    std::memset(buf, 0, sizeof(buf));
    PutLe32(buf + 0, 8);
    std::memset(buf + 8, 0x22, 8);
    CHECK(dagu_iobuf_decode(buf, 16u, 1u, s) == TRUE);
    CHECK_EQ(8u, s[0].s);
    CHECK_EQ(0x22u, s[0].p[0]);

    /* len = 22: word at 0, payload 8..29, next word at 30, its pad 34..39, payload 40..43. */
    std::memset(buf, 0, sizeof(buf));
    PutLe32(buf + 0, 22);
    std::memset(buf + 8, 'a', 22);
    PutLe32(buf + 30, 4);
    std::memset(buf + 40, 0x33, 4);
    CHECK(dagu_iobuf_decode(buf, 44u, 2u, s) == TRUE);
    CHECK_EQ(22u, s[0].s);
    CHECK_EQ((unsigned long)(buf + 8), (unsigned long)s[0].p);
    CHECK_EQ(4u, s[1].s);
    CHECK_EQ((unsigned long)(buf + 40), (unsigned long)s[1].p);

    /* len = 256: word at 0, payload at 8, the next word at 264 (8 + 256, already aligned). */
    std::memset(buf, 0, sizeof(buf));
    PutLe32(buf + 0, 256);
    std::memset(buf + 8, 0x44, 256);
    PutLe32(buf + 264, 22);
    std::memset(buf + 272, 'b', 22);
    CHECK(dagu_iobuf_decode(buf, 294u, 2u, s) == TRUE);
    CHECK_EQ(256u, s[0].s);
    CHECK_EQ((unsigned long)(buf + 8), (unsigned long)s[0].p);
    CHECK_EQ(22u, s[1].s);
    CHECK_EQ((unsigned long)(buf + 272), (unsigned long)s[1].p);
}

/* ---- 2. the encode offsets --------------------------------------------------------------- */
static void TestEncodeOffsets()
{
    unsigned char out[1024];
    DaguIoBufOut o;
    unsigned char a4[4] = {1, 2, 3, 4};
    unsigned char a22[22];
    unsigned char a256[256];

    std::memset(a22, 0x5A, sizeof(a22));
    std::memset(a256, 0x6B, sizeof(a256));

    /* [0] -> four bytes, nothing else. */
    std::memset(out, 0xEE, sizeof(out));
    dagu_iobuf_out_init(&o, out, sizeof(out));
    CHECK(dagu_iobuf_out_put(&o, nullptr, 0u) == TRUE);
    CHECK(o.over == FALSE);
    CHECK_EQ(4u, o.pos);
    CHECK_EQ(0u, GetLe32(out + 0));

    /* [4] -> word at 0, padding at 4, payload at 8, pos 12. */
    std::memset(out, 0xEE, sizeof(out));
    dagu_iobuf_out_init(&o, out, sizeof(out));
    CHECK(dagu_iobuf_out_put(&o, a4, 4u) == TRUE);
    CHECK_EQ(12u, o.pos);
    CHECK_EQ(4u, GetLe32(out + 0));
    CHECK_EQ(0u, GetLe32(out + 4));   /* the pad is zeroed, so a decoder that wrongly read it as
                                       * data would see zeros rather than the previous round's
                                       * bytes */
    CHECK(std::memcmp(out + 8, a4, 4) == 0);

    /* [8] -> word at 0, payload at 8, pos 16 (no padding). */
    std::memset(out, 0, sizeof(out));
    dagu_iobuf_out_init(&o, out, sizeof(out));
    CHECK(dagu_iobuf_out_put(&o, a256, 8u) == TRUE);
    CHECK_EQ(16u, o.pos);
    CHECK_EQ(8u, GetLe32(out + 0));
    CHECK(std::memcmp(out + 8, a256, 8) == 0);

    /* [22, 4] -> 22 at 0, payload 8..29, 4 at 30, pad 34..39, payload 40..43. */
    std::memset(out, 0, sizeof(out));
    dagu_iobuf_out_init(&o, out, sizeof(out));
    CHECK(dagu_iobuf_out_put(&o, a22, 22u) == TRUE);
    CHECK(dagu_iobuf_out_put(&o, a4, 4u) == TRUE);
    CHECK_EQ(44u, o.pos);
    CHECK_EQ(22u, GetLe32(out + 0));
    CHECK(std::memcmp(out + 8, a22, 22) == 0);
    CHECK_EQ(4u, GetLe32(out + 30));
    CHECK(std::memcmp(out + 40, a4, 4) == 0);

    /* [256, 22] -> 256 at 0, payload 8..263, 22 at 264, payload 272..293. */
    std::memset(out, 0, sizeof(out));
    dagu_iobuf_out_init(&o, out, sizeof(out));
    CHECK(dagu_iobuf_out_put(&o, a256, 256u) == TRUE);
    CHECK(dagu_iobuf_out_put(&o, a22, 22u) == TRUE);
    CHECK_EQ(294u, o.pos);
    CHECK_EQ(256u, GetLe32(out + 0));
    CHECK_EQ(22u, GetLe32(out + 264));
    CHECK(std::memcmp(out + 272, a22, 22) == 0);
}

/* ---- 3. the fread shape: { written, is_eof } + a full 4096-byte payload ------------------- */
static void TestFreadShape()
{
    static unsigned char out[8192];
    unsigned char *hdr;
    unsigned char *data;
    DaguIoBufOut o;
    DaguIoBufSlice s[DAGU_IOBUF_MAX_SLICES];
    unsigned i;

    dagu_iobuf_out_init(&o, out, sizeof(out));
    hdr = dagu_iobuf_out_reserve(&o, 8u);
    data = dagu_iobuf_out_reserve(&o, 4096u);
    CHECK(hdr != nullptr && data != nullptr);
    CHECK_EQ(0u, hdr[0] | (hdr[1] << 8) | (hdr[2] << 16) | (hdr[3] << 24));
    PutLe32(hdr + 0, 1234u);
    PutLe32(hdr + 4, 0u);
    for (i = 0; i < 4096u; ++i) data[i] = (unsigned char)(i * 7u);

    /* out[0]: word 0..3, pad 4..7, payload 8..15. out[1]: word 16..19, pad 20..23, payload
     * 24..4119 -> 4120 bytes in total. */
    CHECK_EQ(4120u, o.pos);
    CHECK(dagu_iobuf_decode(out, o.pos, 2u, s) == TRUE);
    CHECK_EQ(8u, s[0].s);
    CHECK_EQ(1234u, GetLe32(s[0].p));
    CHECK_EQ(0u, GetLe32(s[0].p + 4));
    CHECK_EQ(4096u, s[1].s);
    CHECK(s[1].p[0] == 0u && s[1].p[1] == 7u && s[1].p[4095] == (unsigned char)((4095u * 7u) & 0xffu));
}

/* ---- 4. round trips -------------------------------------------------------------------- */
static void TestRoundTrip()
{
    unsigned char out[2048];
    DaguIoBufOut o;
    DaguIoBufSlice s[DAGU_IOBUF_MAX_SLICES];
    static const unsigned lens[5] = {0u, 4u, 8u, 22u, 256u};
    static unsigned char payload[256];
    unsigned i;

    for (i = 0; i < sizeof(payload); ++i) payload[i] = (unsigned char)(i ^ 0x5Au);
    dagu_iobuf_out_init(&o, out, sizeof(out));
    for (i = 0; i < 5u; ++i) {
        CHECK(dagu_iobuf_out_put(&o, (lens[i] != 0u) ? payload : nullptr, lens[i]) == TRUE);
    }
    CHECK(o.over == FALSE);
    CHECK(dagu_iobuf_decode(out, o.pos, 5u, s) == TRUE);
    for (i = 0; i < 5u; ++i) {
        CHECK_EQ(lens[i], s[i].s);
        if (lens[i] == 0u) {
            CHECK(s[i].p == nullptr);
        } else {
            CHECK(std::memcmp(s[i].p, payload, lens[i]) == 0);
        }
    }
}

/* ---- 5. bounds ------------------------------------------------------------------------ */
static void TestBounds()
{
    unsigned char buf[64];
    unsigned char out[16];
    DaguIoBufSlice s[DAGU_IOBUF_MAX_SLICES];
    DaguIoBufOut o;

    /* Fewer bytes than a length word. */
    std::memset(buf, 0, sizeof(buf));
    PutLe32(buf, 8u);
    CHECK(dagu_iobuf_decode(buf, 3u, 1u, s) == FALSE);
    /* A payload that runs past the end. */
    CHECK(dagu_iobuf_decode(buf, 12u, 1u, s) == FALSE);
    /* The next word would start past the end. */
    PutLe32(buf + 16, 4u);
    CHECK(dagu_iobuf_decode(buf, 16u, 2u, s) == FALSE);
    /* More slices than the ceiling. */
    CHECK(dagu_iobuf_decode(buf, sizeof(buf), DAGU_IOBUF_MAX_SLICES + 1u, s) == FALSE);
    /* Null slice array / null base with a non-zero length. */
    CHECK(dagu_iobuf_decode(buf, 8u, 1u, nullptr) == FALSE);
    CHECK(dagu_iobuf_decode(nullptr, 8u, 1u, s) == FALSE);
    /* Zero slices is trivially fine. */
    CHECK(dagu_iobuf_decode(buf, 0u, 0u, s) == TRUE);

    /* An output window that cannot hold the second slice: `over`, and pos stops where it last
     * succeeded (never past cap). */
    dagu_iobuf_out_init(&o, out, sizeof(out));
    CHECK(dagu_iobuf_out_put(&o, buf, 8u) == TRUE);       /* word + payload = exactly 16      */
    CHECK_EQ(16u, o.pos);
    CHECK(dagu_iobuf_out_put(&o, buf, 4u) == FALSE);      /* nothing left for even a word     */
    CHECK(o.over == TRUE);
    CHECK(o.pos <= sizeof(out));

    dagu_iobuf_out_init(&o, out, 7u);
    CHECK(dagu_iobuf_out_put(&o, buf, 4u) == FALSE);      /* 4 + 4 pad + 4 = 12 > 7 */
    CHECK(o.over == TRUE);
    CHECK(o.pos <= 7u);

    /* A zero-length slice always fits while there is room for its word. */
    dagu_iobuf_out_init(&o, out, 4u);
    CHECK(dagu_iobuf_out_put(&o, nullptr, 0u) == TRUE);
    CHECK_EQ(4u, o.pos);
}

int main()
{
    TestDecodeOffsets();
    TestEncodeOffsets();
    TestFreadShape();
    TestRoundTrip();
    TestBounds();

    std::printf("sensors_iobuf_test: %d passed, %d failed\n", gChecks, gFailures);
    if (gFailures != 0) {
        std::printf("sensors_iobuf_test: FAILED\n");
        return 1;
    }
    std::printf("sensors_iobuf_test: PASS\n");
    return 0;
}

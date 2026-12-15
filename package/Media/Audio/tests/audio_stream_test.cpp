/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host test of the dagu Phase D/E continuous output + capture stream. This links the pure half
 * of package/Audio/dsp/DaguAudioStream.cpp directly (no IOKit, no DAGU_AUDIO_KERNEL): the four
 * helpers are what the engine calls once per 10 ms period, so they are pinned here.
 *
 * Covered:
 *   1. expand_stereo_to_tdm4: [L,R] -> [slot0=BR=R, slot1=BL=L, slot2=TL=L, slot3=TR=R], the
 *      calibration the four CS35L41 were brought up with.
 *   2. consume_ring_to_tdm4: normal drain, ring-tail wrap, 64-bit monotonic frame counter,
 *      non-power-of-two ring sizes, partial and full underrun (digital-silence padding), and
 *      that every output byte is written (no stale data leaks into a period).
 *   3. produce_mono_to_ring: contiguous capture write, ring-tail wrap, a cursor far past 2^32,
 *      a whole-ring lap, more frames than the ring holds, the real 65536-frame geometry, and
 *      that null / zero arguments and the untouched tail are respected.
 *   4. ticks_per_frame_q32: (host_hz << 32) / 48000 for the 19.2 MHz / 24 MHz host clocks, the
 *      identity rate, 0-Hz / 0-rate guards and a non-integer 44.1 kHz case.
 *   5. The published geometry (including the Phase E 32 KiB DMA fence) and the DaguAudioControl /
 *      DaguAudioStreamStats offsets the kernel and hal/DaguAudioPlugIn.c both rely on.
 *
 * Build (macOS):
 *   clang++ -std=c++17 -Wall -Wextra -Werror -fsanitize=address,undefined \
 *       -I package/Common -I package/Audio/board -I package/Audio/dsp \
 *       package/Audio/tests/audio_stream_test.cpp package/Audio/dsp/DaguAudioStream.cpp */
#include "DaguAudioStream.h"
#include "DaguAudioAbi.h"

#include <cstddef>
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

static void expect_i16(const INT16 *at, INT16 want, const char *what)
{
    ++g_checks;
    if (*at != want) {
        ++g_failures;
        std::printf("FAIL %s: got %d want %d\n", what, (int)*at, (int)want);
    }
}

/* ---- 1. stereo -> four calibrated slots ----------------------------------------------------- */
static void test_expand(VOID)
{
    SECTION("expand_stereo_to_tdm4 ([L,R] -> BR=R, BL=L, TL=L, TR=R)");

    INT16 stereo[8] = {-1234, 5678, 0, 0, 32767, -32768, -1, 1};
    INT16 out[16];
    for (UINT32 i = 0u; i < 16u; ++i) out[i] = 0x5a5a;

    dagu_audio_stream_expand_stereo_to_tdm4(stereo, out, 4u);

    expect_i16(&out[0], 5678, "frame0 slot0 BR");
    expect_i16(&out[1], -1234, "frame0 slot1 BL");
    expect_i16(&out[2], -1234, "frame0 slot2 TL");
    expect_i16(&out[3], 5678, "frame0 slot3 TR");

    expect_i16(&out[4], 0, "frame1 slot0");
    expect_i16(&out[5], 0, "frame1 slot1");
    expect_i16(&out[6], 0, "frame1 slot2");
    expect_i16(&out[7], 0, "frame1 slot3");

    expect_i16(&out[8], -32768, "frame2 slot0 BR");
    expect_i16(&out[9], 32767, "frame2 slot1 BL");
    expect_i16(&out[10], 32767, "frame2 slot2 TL");
    expect_i16(&out[11], -32768, "frame2 slot3 TR");

    expect_i16(&out[12], 1, "frame3 slot0");
    expect_i16(&out[13], -1, "frame3 slot1");
    expect_i16(&out[14], -1, "frame3 slot2");
    expect_i16(&out[15], 1, "frame3 slot3");

    /* One frame is exactly 8 bytes: a 480-frame period is 3840 bytes. */
    CHECK(sizeof(INT16) * 4u == 8u);

    /* frames == 0 must not touch the destination. */
    INT16 untouched[4] = {11, 22, 33, 44};
    dagu_audio_stream_expand_stereo_to_tdm4(stereo, untouched, 0u);
    CHECK(untouched[0] == 11 && untouched[1] == 22 && untouched[2] == 33 && untouched[3] == 44);

    /* Null arguments are a no-op, not a fault. */
    dagu_audio_stream_expand_stereo_to_tdm4(nullptr, out, 4u);
    dagu_audio_stream_expand_stereo_to_tdm4(stereo, nullptr, 4u);
    CHECK(out[0] == 5678 && out[15] == 1);
}

/* Fills ring[f] with the marker pair (L = f*2, R = f*2+1) so every index is identifiable. */
static void fill_ring(INT16 *ring, UINT32 frames)
{
    for (UINT32 f = 0u; f < frames; ++f) {
        ring[2u * f] = (INT16)(f * 2u);
        ring[2u * f + 1u] = (INT16)(f * 2u + 1u);
    }
}

static void expect_frame(const INT16 *tdm, INT16 left, INT16 right, const char *what)
{
    expect_i16(&tdm[0], right, what);
    if (tdm[1] != left || tdm[2] != left || tdm[3] != right) {
        ++g_failures;
        std::printf("FAIL %s: frame [%d,%d,%d,%d], want [%d,%d,%d,%d]\n", what, (int)tdm[0],
                    (int)tdm[1], (int)tdm[2], (int)tdm[3], (int)right, (int)left, (int)left,
                    (int)right);
    }
    ++g_checks;
}

/* ---- 2. ring consumer ----------------------------------------------------------------------- */
static void test_consume(VOID)
{
    SECTION("consume_ring_to_tdm4 (normal, wrap, underrun, 64-bit frame counter)");

    INT16 ring[16];
    INT16 tdm[4u * 8u];
    fill_ring(ring, 8u);

    /* Normal drain: read frames 0..3, all present. */
    std::memset(tdm, 0x5a, sizeof tdm);
    UINT32 taken = dagu_audio_stream_consume_ring_to_tdm4(ring, 8u, 0u, 8u, tdm, 4u);
    CHECK(taken == 4u);
    expect_frame(&tdm[0], 0, 1, "normal frame0");
    expect_frame(&tdm[4], 2, 3, "normal frame1");
    expect_frame(&tdm[8], 4, 5, "normal frame2");
    expect_frame(&tdm[12], 6, 7, "normal frame3");

    /* Partial underrun: only frames 3 and 4 are written, the tail is silence. */
    std::memset(tdm, 0x5a, sizeof tdm);
    taken = dagu_audio_stream_consume_ring_to_tdm4(ring, 8u, 3u, 5u, tdm, 4u);
    CHECK(taken == 2u);
    expect_frame(&tdm[0], 6, 7, "partial frame0");
    expect_frame(&tdm[4], 8, 9, "partial frame1");
    for (UINT32 i = 8u; i < 16u; ++i) expect_i16(&tdm[i], 0, "partial tail silence");

    /* Full underrun: the HAL has not written the period at all. */
    std::memset(tdm, 0x5a, sizeof tdm);
    taken = dagu_audio_stream_consume_ring_to_tdm4(ring, 8u, 8u, 8u, tdm, 4u);
    CHECK(taken == 0u);
    for (UINT32 i = 0u; i < 16u; ++i) expect_i16(&tdm[i], 0, "full underrun silence");

    /* written < read (a restarted producer): everything is silence, never a wrapped read. */
    std::memset(tdm, 0x5a, sizeof tdm);
    taken = dagu_audio_stream_consume_ring_to_tdm4(ring, 8u, 10u, 5u, tdm, 4u);
    CHECK(taken == 0u);
    for (UINT32 i = 0u; i < 16u; ++i) expect_i16(&tdm[i], 0, "stale producer silence");

    /* Ring-tail wrap: read 6..9 over an 8-frame ring -> indices 6,7,0,1. */
    std::memset(tdm, 0x5a, sizeof tdm);
    taken = dagu_audio_stream_consume_ring_to_tdm4(ring, 8u, 6u, 10u, tdm, 4u);
    CHECK(taken == 4u);
    expect_frame(&tdm[0], 12, 13, "wrap frame0");
    expect_frame(&tdm[4], 14, 15, "wrap frame1");
    expect_frame(&tdm[8], 0, 1, "wrap frame2");
    expect_frame(&tdm[12], 2, 3, "wrap frame3");

    /* The same wrap 2^32 frames later: only the low bits may reach the ring index. */
    const UINT64 far = (1ULL << 32) + 6u;
    std::memset(tdm, 0x5a, sizeof tdm);
    taken = dagu_audio_stream_consume_ring_to_tdm4(ring, 8u, far, far + 4u, tdm, 4u);
    CHECK(taken == 4u);
    expect_frame(&tdm[0], 12, 13, "64-bit frame0");
    expect_frame(&tdm[8], 0, 1, "64-bit wrap");

    /* A non-power-of-two ring must modulo correctly (1000-frame ring, read 998). */
    INT16 odd[1000 * 2];
    fill_ring(odd, 1000u);
    std::memset(tdm, 0x5a, sizeof tdm);
    taken = dagu_audio_stream_consume_ring_to_tdm4(odd, 1000u, 998u, 1004u, tdm, 4u);
    CHECK(taken == 4u);
    expect_frame(&tdm[0], 1996, 1997, "odd ring frame0");
    expect_frame(&tdm[4], 1998, 1999, "odd ring frame1");
    expect_frame(&tdm[8], 0, 1, "odd ring frame2");
    expect_frame(&tdm[12], 2, 3, "odd ring frame3");

    /* ring_frames == 0 is refused safely. */
    std::memset(tdm, 0x5a, sizeof tdm);
    taken = dagu_audio_stream_consume_ring_to_tdm4(ring, 0u, 0u, 4u, tdm, 4u);
    CHECK(taken == 0u);
    for (UINT32 i = 0u; i < 16u; ++i) expect_i16(&tdm[i], 0, "zero-ring silence");

    /* period_frames == 0 writes nothing and consumes nothing. */
    std::memset(tdm, 0x5a, sizeof tdm);
    taken = dagu_audio_stream_consume_ring_to_tdm4(ring, 8u, 0u, 8u, tdm, 0u);
    CHECK(taken == 0u);
    CHECK(tdm[0] == 0x5a5a);

    /* A real 65536-frame ring wraps exactly once per 136 periods + 256 frames. */
    static INT16 big[65536 * 2];
    static INT16 big_tdm[480u * 4u];
    fill_ring(big, 65536u);
    UINT64 read = 65536ULL - 100u;
    UINT32 total = 0u;
    for (UINT32 p = 0u; p < 10u; ++p) {
        std::memset(big_tdm, 0x5a, sizeof big_tdm);
        const UINT32 got = dagu_audio_stream_consume_ring_to_tdm4(big, 65536u, read, read + 480u,
                                                                 big_tdm, 480u);
        CHECK(got == 480u);
        total += got;
        /* Every frame of this period must come from ring index (read + i) % 65536. */
        for (UINT32 i = 0u; i < 480u; i += 97u) {
            const UINT32 idx = (UINT32)((read + i) % 65536ULL);
            expect_frame(&big_tdm[4u * i], (INT16)(idx * 2u), (INT16)(idx * 2u + 1u),
                         "big ring frame");
        }
        read += 480u;
    }
    CHECK(total == 4800u);
    CHECK(read == 65536ULL - 100u + 4800u);

    /* Null destinations: silence is still produced for a valid buffer, and null is safe. */
    taken = dagu_audio_stream_consume_ring_to_tdm4(nullptr, 8u, 0u, 8u, tdm, 4u);
    CHECK(taken == 0u);
    for (UINT32 i = 0u; i < 16u; ++i) expect_i16(&tdm[i], 0, "null ring silence");
    taken = dagu_audio_stream_consume_ring_to_tdm4(ring, 8u, 0u, 8u, nullptr, 4u);
    CHECK(taken == 0u);
}

/* ---- 3. mono capture ring producer --------------------------------------------------------- */
static void fill_sentinel(INT16 *ring, UINT32 frames)
{
    for (UINT32 i = 0u; i < frames; ++i) ring[i] = (INT16)0x5a5a;
}

static void test_produce(VOID)
{
    SECTION("produce_mono_to_ring (contiguous, wrap, 64-bit cursor, guards)");

    static INT16 ring[1024];
    INT16 pcm[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};

    /* Contiguous write from frame 0: only indices 0..3 move. */
    fill_sentinel(ring, 1024u);
    dagu_audio_stream_produce_mono_to_ring(ring, 1024u, 0u, pcm, 4u);
    expect_i16(&ring[0], 1, "contiguous[0]");
    expect_i16(&ring[1], 2, "contiguous[1]");
    expect_i16(&ring[2], 3, "contiguous[2]");
    expect_i16(&ring[3], 4, "contiguous[3]");
    expect_i16(&ring[4], (INT16)0x5a5a, "contiguous tail untouched");

    /* A later period lands where the monotonic cursor says, leaving the gap alone. */
    dagu_audio_stream_produce_mono_to_ring(ring, 1024u, 8u, pcm, 2u);
    expect_i16(&ring[8], 1, "later[0]");
    expect_i16(&ring[9], 2, "later[1]");
    expect_i16(&ring[7], (INT16)0x5a5a, "later gap untouched");

    /* Wrap across the end of a power-of-two ring: frames 1022,1023,0,1. */
    fill_sentinel(ring, 1024u);
    dagu_audio_stream_produce_mono_to_ring(ring, 1024u, 1022u, pcm, 4u);
    expect_i16(&ring[1022], 1, "wrap[1022]");
    expect_i16(&ring[1023], 2, "wrap[1023]");
    expect_i16(&ring[0], 3, "wrap[0]");
    expect_i16(&ring[1], 4, "wrap[1]");
    expect_i16(&ring[2], (INT16)0x5a5a, "wrap tail untouched");

    /* The same wrap on a non-power-of-two ring (1000 frames, cursor 998). */
    static INT16 odd[1000];
    fill_sentinel(odd, 1000u);
    dagu_audio_stream_produce_mono_to_ring(odd, 1000u, 998u, pcm, 4u);
    expect_i16(&odd[998], 1, "odd[998]");
    expect_i16(&odd[999], 2, "odd[999]");
    expect_i16(&odd[0], 3, "odd[0]");
    expect_i16(&odd[1], 4, "odd[1]");
    expect_i16(&odd[2], (INT16)0x5a5a, "odd tail untouched");

    /* A cursor far past 2^32: only the low bits may pick a ring index. */
    const UINT64 far = (1ULL << 40) + 1022u;
    fill_sentinel(ring, 1024u);
    dagu_audio_stream_produce_mono_to_ring(ring, 1024u, far, pcm, 4u);
    expect_i16(&ring[1022], 1, "far[1022]");
    expect_i16(&ring[1023], 2, "far[1023]");
    expect_i16(&ring[0], 3, "far[0]");
    expect_i16(&ring[1], 4, "far[1]");

    /* A whole ring is written exactly once, and the next lap reuses the same indices. */
    static INT16 lap[1024];
    for (UINT32 i = 0u; i < 1024u; ++i) lap[i] = (INT16)i;
    fill_sentinel(ring, 1024u);
    dagu_audio_stream_produce_mono_to_ring(ring, 1024u, 0u, lap, 1024u);
    CHECK(ring[0] == 0 && ring[512] == 512 && ring[1023] == 1023);
    dagu_audio_stream_produce_mono_to_ring(ring, 1024u, 1024u, lap, 1024u);
    CHECK(ring[0] == 0 && ring[512] == 512 && ring[1023] == 1023);

    /* More frames than the ring holds: the cursor laps twice (10 frames into 8), so the last
     * eight samples -- pcm[2..9] -- own the whole ring and the first two are overwritten. */
    static INT16 tiny[8];
    INT16 ten[10] = {10, 11, 12, 13, 14, 15, 16, 17, 18, 19};
    fill_sentinel(tiny, 8u);
    dagu_audio_stream_produce_mono_to_ring(tiny, 8u, 6u, ten, 10u);
    expect_i16(&tiny[0], 12, "double lap[0]");
    expect_i16(&tiny[1], 13, "double lap[1]");
    expect_i16(&tiny[5], 17, "double lap[5]");
    expect_i16(&tiny[6], 18, "double lap[6]");
    expect_i16(&tiny[7], 19, "double lap[7]");

    /* Null / zero guards: nothing is written at all. */
    INT16 guard[6] = {11, 22, 33, 44, 55, 66};
    dagu_audio_stream_produce_mono_to_ring(nullptr, 8u, 0u, pcm, 4u);
    dagu_audio_stream_produce_mono_to_ring(guard, 0u, 0u, pcm, 3u);
    dagu_audio_stream_produce_mono_to_ring(guard, 3u, 0u, nullptr, 3u);
    dagu_audio_stream_produce_mono_to_ring(guard, 3u, 0u, pcm, 0u);
    CHECK(guard[0] == 11 && guard[1] == 22 && guard[2] == 33);
    CHECK(guard[3] == 44 && guard[4] == 55 && guard[5] == 66);

    /* The real capture geometry: 65536-frame ring, one 480-frame period 100 frames from the end. */
    static INT16 real[65536];
    static INT16 period[480];
    fill_sentinel(real, 65536u);
    for (UINT32 i = 0u; i < 480u; ++i) period[i] = (INT16)(i + 1u);
    const UINT64 at = 65536ULL - 100u;
    dagu_audio_stream_produce_mono_to_ring(real, 65536u, at, period, 480u);
    expect_i16(&real[65536u - 100u], 1, "real ring first frame");
    expect_i16(&real[65535u], 100, "real ring last frame");
    expect_i16(&real[0], 101, "real ring wrapped frame");
    expect_i16(&real[379], 480, "real ring final frame");
    expect_i16(&real[380], (INT16)0x5a5a, "real ring tail untouched");
    /* Every written frame is exactly period[i]: sample the middle of both runs. */
    expect_i16(&real[65536u - 50u], 51, "real ring middle A");
    expect_i16(&real[179], 280, "real ring middle B");
}

/* ---- 4. Q32.32 host ticks per frame --------------------------------------------------------- */
static void test_ticks(VOID)
{
    SECTION("ticks_per_frame_q32");

    CHECK(dagu_audio_stream_ticks_per_frame_q32(19200000ULL, 48000u) == (400ULL << 32));
    CHECK(dagu_audio_stream_ticks_per_frame_q32(24000000ULL, 48000u) == (500ULL << 32));
    CHECK(dagu_audio_stream_ticks_per_frame_q32(38400000ULL, 48000u) == (800ULL << 32));
    CHECK(dagu_audio_stream_ticks_per_frame_q32(48000ULL, 48000u) == (1ULL << 32));

    /* The exact values, spelled out: 19.2 MHz / 48 kHz = 400 ticks = 400 * 2^32. */
    CHECK((400ULL << 32) == 1717986918400ULL);
    CHECK(dagu_audio_stream_ticks_per_frame_q32(19200000ULL, 48000u) ==
          (19200000ULL << 32) / 48000ULL);
    CHECK(dagu_audio_stream_ticks_per_frame_q32(24000000ULL, 48000u) ==
          (24000000ULL << 32) / 48000ULL);

    /* A non-integer rate keeps floor semantics (44.1 kHz from a 24 MHz host clock). */
    CHECK(dagu_audio_stream_ticks_per_frame_q32(24000000ULL, 44100u) ==
          (24000000ULL << 32) / 44100ULL);
    CHECK(dagu_audio_stream_ticks_per_frame_q32(24000000ULL, 44100u) > 0u);

    /* 10 ms is 480 frames: the period in host ticks is 480 x ticks-per-frame. */
    CHECK(dagu_audio_stream_ticks_per_frame_q32(19200000ULL, 48000u) * 480u ==
          (192000ULL << 32));

    CHECK(dagu_audio_stream_ticks_per_frame_q32(0ULL, 48000u) == 0u);
    CHECK(dagu_audio_stream_ticks_per_frame_q32(19200000ULL, 0u) == 0u);
}

/* ---- 4b. capture-ring distance (`audio.cap` self-test) ------------------------------------- */
static void test_ring_distance(VOID)
{
    SECTION("ring_distance (capture cursor gap the self-test prints)");

    UINT32 out = 0xFFFFu;
    CHECK(DAGU_AUDIO_STREAM_IN_RING_FRAMES == DAGU_AUDIO_RING_FRAMES);

    /* Nothing captured yet, one period, a period straddling the ring's end, the whole ring. */
    CHECK(dagu_audio_stream_ring_distance(65536u, 0u, 0u, &out));
    CHECK(out == 0u);
    CHECK(dagu_audio_stream_ring_distance(65536u, 12345u, 12345u + 480u, &out));
    CHECK(out == 480u);
    CHECK(dagu_audio_stream_ring_distance(65536u, 65536u - 240u, 65536u + 240u, &out));
    CHECK(out == 480u);
    CHECK(dagu_audio_stream_ring_distance(65536u, 0u, 65535u, &out));
    CHECK(out == 65535u);

    /* A 64-bit cursor far past 2^32 still measures the same gap. */
    const UINT64 far = (1ULL << 40) + 960ULL;
    CHECK(dagu_audio_stream_ring_distance(65536u, far, far + 960u, &out));
    CHECK(out == 960u);

    /* Not a distance in this ring: a producer a whole ring (or more) ahead, and a writer behind
     * the reader. Both clear *out so a caller cannot print a stale value as if it were real. */
    out = 0xFFFFu;
    CHECK(!dagu_audio_stream_ring_distance(65536u, 0u, 65536u, &out));
    CHECK(out == 0u);
    CHECK(!dagu_audio_stream_ring_distance(65536u, 1000u, 900u, &out));
    CHECK(out == 0u);
    CHECK(!dagu_audio_stream_ring_distance(65536u, 0u, 0x100000u, &out));
    CHECK(out == 0u);

    /* A zero-length ring is not measurable, and a null out is refused. */
    CHECK(!dagu_audio_stream_ring_distance(0u, 0u, 0u, &out));
    CHECK(out == 0u);
    CHECK(!dagu_audio_stream_ring_distance(65536u, 0u, 10u, nullptr));
}

/* ---- 4. published geometry and control-page contract ---------------------------------------- */
static void test_geometry(VOID)
{
    SECTION("Phase D geometry and DaguAudioControl offsets");

    CHECK(DAGU_AUDIO_SAMPLE_RATE == 48000u);
    CHECK(DAGU_AUDIO_OUT_CHANNELS == 2u);
    CHECK(DAGU_AUDIO_IN_CHANNELS == 1u);
    CHECK(DAGU_AUDIO_RING_FRAMES == 65536u);
    CHECK(DAGU_AUDIO_PERIOD_FRAMES == 480u);

    /* One stereo frame is 4 B; one 4-slot TDM frame is 8 B. */
    CHECK(DAGU_AUDIO_OUT_CHANNELS * 2u == 4u);
    CHECK(4u * 2u == 8u);

    /* 480 frames: 1920 B of stereo in, 3840 B of TDM4 out, 10 ms at 48 kHz. */
    CHECK(DAGU_AUDIO_PERIOD_FRAMES * 4u == 1920u);
    CHECK(DAGU_AUDIO_PERIOD_FRAMES * 8u == 3840u);
    CHECK((DAGU_AUDIO_PERIOD_FRAMES * 1000u) / DAGU_AUDIO_SAMPLE_RATE == 10u);

    /* Phase E fences the 64 KiB window into two 32 KiB halves. Playback: 8 x 4 KiB slots, one
     * 3840 B period each, 4 in flight = 40 ms; the capture half starts at +32 KiB. */
    CHECK((0x10000u / 2u) == 0x8000u);
    CHECK((0x8000u / 0x1000u) == 8u);
    CHECK(4u * 3840u <= 4u * 0x1000u);
    CHECK(4u * 0x1000u <= 0x8000u);
    /* Capture: 480 frames x 1 ch x 2 B = 960 B per READ_V2, 8 slots in the 32 KiB half, 4 in
     * flight = 40 ms. 8 x 960 B fits well inside one 0x8000 B mapping. */
    CHECK(DAGU_AUDIO_PERIOD_FRAMES * DAGU_AUDIO_IN_CHANNELS * 2u == 960u);
    CHECK(8u * 960u <= 0x8000u);
    CHECK(4u * 960u <= 8u * 960u);
    /* The mono input ring is the same 65536 frames at 1 channel: 128 KiB, 1.365 s. */
    CHECK(DAGU_AUDIO_RING_FRAMES * DAGU_AUDIO_IN_CHANNELS * 2u == 128u * 1024u);
    CHECK((4u * DAGU_AUDIO_PERIOD_FRAMES * 1000u) / DAGU_AUDIO_SAMPLE_RATE == 40u);
    CHECK((6u * DAGU_AUDIO_PERIOD_FRAMES * 1000u) / DAGU_AUDIO_SAMPLE_RATE == 60u);

    /* The ring is 1.365 s: 136 whole periods plus 256 frames. */
    CHECK(DAGU_AUDIO_RING_FRAMES / DAGU_AUDIO_PERIOD_FRAMES == 136u);
    CHECK(DAGU_AUDIO_RING_FRAMES % DAGU_AUDIO_PERIOD_FRAMES == 256u);

    /* State bits and the fields the kernel and hal/DaguAudioPlugIn.c exchange. */
    CHECK(DAGU_AUDIO_STATE_OUT_RUNNING == 1u);
    CHECK(DAGU_AUDIO_STATE_IN_RUNNING == 2u);
    CHECK(DAGU_AUDIO_STATE_OUT_READY == 4u);
    CHECK(offsetof(DaguAudioControl, rate) == 8u);
    CHECK(offsetof(DaguAudioControl, out_channels) == 12u);
    CHECK(offsetof(DaguAudioControl, in_channels) == 16u);
    CHECK(offsetof(DaguAudioControl, period_frames) == 20u);
    CHECK(offsetof(DaguAudioControl, ring_frames) == 24u);
    CHECK(offsetof(DaguAudioControl, lead_frames) == 28u);
    CHECK(offsetof(DaguAudioControl, state) == 32u);
    CHECK(offsetof(DaguAudioControl, ticks_per_frame_q32) == 40u);
    CHECK(offsetof(DaguAudioControl, out_anchor_host) == 48u);
    CHECK(offsetof(DaguAudioControl, out_frames) == 64u);
    CHECK(offsetof(DaguAudioControl, out_late) == 80u);
    CHECK(offsetof(DaguAudioControl, out_seq) == 88u);
    CHECK(offsetof(DaguAudioControl, out_written) == 96u);
    CHECK(offsetof(DaguAudioControl, out_written_host) == 112u);
    CHECK(offsetof(DaguAudioControl, out_holes) == 120u);
    CHECK(sizeof(DaguAudioControl) == 128u);
    CHECK(DAGU_AUDIO_ABI_MAGIC == 0x55414744u);
    CHECK(DAGU_AUDIO_ABI_VERSION == 1u);

    /* The stats snapshot the USB `audio.hal` command reads. */
    CHECK(offsetof(DaguAudioStreamStats, initialized) == 0u);
    CHECK(offsetof(DaguAudioStreamStats, out_active) == 1u);
    CHECK(offsetof(DaguAudioStreamStats, out_written) == 8u);
    CHECK(offsetof(DaguAudioStreamStats, out_consumed) == 16u);
    CHECK(offsetof(DaguAudioStreamStats, start_count) == 24u);
    CHECK(offsetof(DaguAudioStreamStats, last_rc) == 48u);
    CHECK(offsetof(DaguAudioStreamStats, host_clock_hz) == 56u);
    CHECK(offsetof(DaguAudioStreamStats, ticks_per_frame_q32) == 64u);
    /* Phase E capture half appended after the Phase D block. */
    CHECK(offsetof(DaguAudioStreamStats, in_active) == 72u);
    CHECK(offsetof(DaguAudioStreamStats, in_start_count) == 76u);
    CHECK(offsetof(DaguAudioStreamStats, in_stop_count) == 80u);
    CHECK(offsetof(DaguAudioStreamStats, in_periods_done) == 84u);
    CHECK(offsetof(DaguAudioStreamStats, in_resyncs) == 88u);
    CHECK(offsetof(DaguAudioStreamStats, in_peak) == 92u);
    CHECK(offsetof(DaguAudioStreamStats, in_last_rc) == 96u);
    CHECK(offsetof(DaguAudioStreamStats, in_last_stage) == 100u);
    CHECK(sizeof(DaguAudioStreamStats) == 104u);
}

int main(void)
{
    std::printf("-- dagu audio: Phase D/E output + capture stream helpers\n");
    test_expand();
    test_consume();
    test_produce();
    test_ticks();
    test_ring_distance();
    test_geometry();
    if (g_failures == 0) {
        std::printf("PASS: %d checks\n", g_checks);
        return 0;
    }
    std::printf("FAILED: %d of %d checks\n", g_failures, g_checks);
    return 1;
}

/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host test for package/Audio/board/DaguAudioAbi.h -- the one contract between the kernel
 * "DaguAudio" user client and hal/DaguAudioPlugIn.c. It pins what both sides must agree on:
 * structure sizes, field offsets, alignment, the three control-page regions not overlapping,
 * the 'DGAU' magic byte order and every constant the HAL and the kernel duplicate.
 *
 * Build/run:
 *   clang++ -std=c++17 -Wall -Wextra -Werror \
 *       -Ipackage/Common -Ipackage/Audio/board \
 *       package/Audio/tests/audio_abi_test.cpp -o /tmp/audio_abi_test && /tmp/audio_abi_test */
#include <cstddef>
#include <cstdio>
#include <cstring>

#include "DaguAudioAbi.h"

namespace {

unsigned gChecks;
unsigned gFailures;

void check(bool ok, const char *what, int line) {
    ++gChecks;
    if (!ok) {
        ++gFailures;
        std::printf("FAIL %s:%d: %s\n", __FILE__, line, what);
    }
}

#define CHECK(cond) check((cond), #cond, __LINE__)

/* ---- compile-time layout: a mismatch here must not even produce a binary ---- */
static_assert(sizeof(DaguAudioControl) == 128u, "control size");
static_assert(sizeof(DaguAudioDiag) == 440u, "diag size");
static_assert(sizeof(DaguAudioTrace) == 1028u, "trace size");
static_assert(alignof(DaguAudioControl) == 8u, "control align");
static_assert(alignof(DaguAudioDiag) == 8u, "diag align");
static_assert(alignof(DaguAudioTrace) == 4u, "trace align");

static_assert(offsetof(DaguAudioControl, magic) == 0u, "control.magic");
static_assert(offsetof(DaguAudioControl, version) == 4u, "control.version");
static_assert(offsetof(DaguAudioControl, rate) == 8u, "control.rate");
static_assert(offsetof(DaguAudioControl, out_channels) == 12u, "control.out_channels");
static_assert(offsetof(DaguAudioControl, in_channels) == 16u, "control.in_channels");
static_assert(offsetof(DaguAudioControl, period_frames) == 20u, "control.period_frames");
static_assert(offsetof(DaguAudioControl, ring_frames) == 24u, "control.ring_frames");
static_assert(offsetof(DaguAudioControl, lead_frames) == 28u, "control.lead_frames");
static_assert(offsetof(DaguAudioControl, state) == 32u, "control.state");
static_assert(offsetof(DaguAudioControl, ticks_per_frame_q32) == 40u, "control.ticks");
static_assert(offsetof(DaguAudioControl, out_anchor_host) == 48u, "control.out_anchor_host");
static_assert(offsetof(DaguAudioControl, out_seq) == 88u, "control.out_seq");
static_assert(offsetof(DaguAudioControl, out_written) == 96u, "control.out_written");
static_assert(offsetof(DaguAudioControl, out_written_host) == 112u, "control.out_written_host");
static_assert(offsetof(DaguAudioControl, out_holes) == 120u, "control.out_holes");

static_assert(offsetof(DaguAudioDiag, selector) == 8u, "diag.selector");
static_assert(offsetof(DaguAudioDiag, where) == 136u, "diag.where");
static_assert(offsetof(DaguAudioDiag, volume_milli) == 264u, "diag.volume_milli");
static_assert(offsetof(DaguAudioDiag, volume_sets) == 268u, "diag.volume_sets");
static_assert(offsetof(DaguAudioDiag, volume_scalar_milli) == 272u, "diag.volume_scalar_milli");
static_assert(offsetof(DaguAudioDiag, volume_db_milli) == 276u, "diag.volume_db_milli");
static_assert(offsetof(DaguAudioDiag, last_end) == 360u, "diag.last_end");
static_assert(offsetof(DaguAudioDiag, host_clock) == 416u, "diag.host_clock");
static_assert(offsetof(DaguAudioDiag, host_clock_result) == 420u, "diag.host_clock_result");
static_assert(offsetof(DaguAudioDiag, out_starts) == 424u, "diag.out_starts");
static_assert(offsetof(DaguAudioDiag, out_stops) == 428u, "diag.out_stops");
static_assert(offsetof(DaguAudioDiag, in_starts) == 432u, "diag.in_starts");
static_assert(offsetof(DaguAudioDiag, in_stops) == 436u, "diag.in_stops");

static_assert(DAGU_AUDIO_DIAG_OFFSET == 2048u, "diag offset");
static_assert(DAGU_AUDIO_TRACE_OFFSET == 2560u, "trace offset");
static_assert(DAGU_AUDIO_CONTROL_BYTES == 4096u, "control page size");

} // namespace

int main() {
    /* ---- magic / identity ---- */
    const char class_name[] = DAGU_AUDIO_CLASS;
    CHECK(std::strcmp(class_name, "DaguAudio") == 0);
    CHECK(DAGU_AUDIO_ABI_VERSION == 2u);
    CHECK(DAGU_AUDIO_CONTROL_BYTES == 4096u);

    /* 0x55414744u must be the little-endian read of the four bytes 'D','G','A','U'. */
    const UINT8 magic_bytes[4] = {'D', 'G', 'A', 'U'};
    UINT32 magic = 0;
    std::memcpy(&magic, magic_bytes, sizeof(magic));
    CHECK(magic == DAGU_AUDIO_ABI_MAGIC);
    CHECK(DAGU_AUDIO_ABI_MAGIC == 0x55414744u);
    CHECK(static_cast<UINT8>(DAGU_AUDIO_ABI_MAGIC >> 0) == 'D');
    CHECK(static_cast<UINT8>(DAGU_AUDIO_ABI_MAGIC >> 8) == 'G');
    CHECK(static_cast<UINT8>(DAGU_AUDIO_ABI_MAGIC >> 16) == 'A');
    CHECK(static_cast<UINT8>(DAGU_AUDIO_ABI_MAGIC >> 24) == 'U');

    /* ---- format constants ---- */
    CHECK(DAGU_AUDIO_SAMPLE_RATE == 48000u);
    CHECK(DAGU_AUDIO_OUT_CHANNELS == 4u);
    CHECK(DAGU_AUDIO_IN_CHANNELS == 2u);
    CHECK(DAGU_AUDIO_RING_FRAMES == 65536u);
    CHECK(DAGU_AUDIO_PERIOD_FRAMES == 480u);
    CHECK(DAGU_AUDIO_PERIOD_FRAMES * 1000u / DAGU_AUDIO_SAMPLE_RATE == 10u); /* 10 ms */
    CHECK(DAGU_AUDIO_RING_FRAMES > 2u * DAGU_AUDIO_PERIOD_FRAMES);          /* > 2 periods */
    CHECK(DAGU_AUDIO_RING_FRAMES * 1000u / DAGU_AUDIO_SAMPLE_RATE == 1365u); /* 1.365 s */
    CHECK(DAGU_AUDIO_RING_FRAMES * DAGU_AUDIO_OUT_CHANNELS * 2u == 512u * 1024u);
    CHECK(DAGU_AUDIO_RING_FRAMES * DAGU_AUDIO_IN_CHANNELS * 2u == 256u * 1024u);
    CHECK(DAGU_AUDIO_PERIOD_FRAMES * DAGU_AUDIO_OUT_CHANNELS * 2u == 3840u);
    CHECK(DAGU_AUDIO_PERIOD_FRAMES * DAGU_AUDIO_IN_CHANNELS * 2u == 1920u);

    /* ---- memory types and selectors are dense and distinct ---- */
    CHECK(DAGU_AUDIO_MEM_CONTROL == 0u);
    CHECK(DAGU_AUDIO_MEM_OUT_RING == 1u);
    CHECK(DAGU_AUDIO_MEM_IN_RING == 2u);
    CHECK(DAGU_AUDIO_SEL_START_OUT == 0u);
    CHECK(DAGU_AUDIO_SEL_STOP_OUT == 1u);
    CHECK(DAGU_AUDIO_SEL_START_IN == 2u);
    CHECK(DAGU_AUDIO_SEL_STOP_IN == 3u);
    CHECK(DAGU_AUDIO_SEL_SET_HOST_CLOCK == 4u);

    /* ---- state bits ---- */
    CHECK(DAGU_AUDIO_STATE_OUT_RUNNING == (1u << 0));
    CHECK(DAGU_AUDIO_STATE_IN_RUNNING == (1u << 1));
    CHECK(DAGU_AUDIO_STATE_OUT_READY == (1u << 2));
    CHECK(DAGU_AUDIO_STATE_IN_READY == (1u << 3));
    CHECK((DAGU_AUDIO_STATE_OUT_RUNNING | DAGU_AUDIO_STATE_IN_RUNNING | DAGU_AUDIO_STATE_OUT_READY |
           DAGU_AUDIO_STATE_IN_READY) == 15u);

    /* ---- the three control-page regions: aligned, disjoint, inside one page ---- */
    CHECK(DAGU_AUDIO_DIAG_OFFSET % alignof(DaguAudioDiag) == 0u);
    CHECK(DAGU_AUDIO_TRACE_OFFSET % alignof(DaguAudioTrace) == 0u);
    CHECK(DAGU_AUDIO_DIAG_OFFSET >= sizeof(DaguAudioControl));
    CHECK(DAGU_AUDIO_TRACE_OFFSET >= DAGU_AUDIO_DIAG_OFFSET + sizeof(DaguAudioDiag));
    CHECK(DAGU_AUDIO_TRACE_OFFSET + sizeof(DaguAudioTrace) <= DAGU_AUDIO_CONTROL_BYTES);
    CHECK(sizeof(DaguAudioTrace) == 4u + DAGU_AUDIO_TRACE_SLOTS * 2u * sizeof(UINT32));
    CHECK(sizeof(DaguAudioDiag) ==
          4u + 4u + 2u * DAGU_AUDIO_DIAG_SLOTS * sizeof(UINT32) + 4u * 4u + 8u + 4u * 4u + 7u * 4u +
              6u * 4u + 4u + 2u * 8u + 5u * 4u + 3u * 4u + 4u * 4u + 4u * 4u);

    /* ---- write/read through a real 4 KiB page at the documented offsets ---- */
    alignas(8) UINT8 page[DAGU_AUDIO_CONTROL_BYTES];
    std::memset(page, 0, sizeof(page));

    DaguAudioControl *control = reinterpret_cast<DaguAudioControl *>(page);
    control->magic = DAGU_AUDIO_ABI_MAGIC;
    control->version = DAGU_AUDIO_ABI_VERSION;
    control->rate = DAGU_AUDIO_SAMPLE_RATE;
    control->out_channels = DAGU_AUDIO_OUT_CHANNELS;
    control->in_channels = DAGU_AUDIO_IN_CHANNELS; /* ABI v2 publishes the 2ch capture ring */
    control->period_frames = DAGU_AUDIO_PERIOD_FRAMES;
    control->ring_frames = DAGU_AUDIO_RING_FRAMES;
    control->out_written = 0x1122334455667788ull;

    CHECK(page[offsetof(DaguAudioControl, magic) + 0] == 'D');
    CHECK(page[offsetof(DaguAudioControl, magic) + 1] == 'G');
    CHECK(page[offsetof(DaguAudioControl, magic) + 2] == 'A');
    CHECK(page[offsetof(DaguAudioControl, magic) + 3] == 'U');
    CHECK(control->out_written == 0x1122334455667788ull);

    DaguAudioDiag *diag = reinterpret_cast<DaguAudioDiag *>(page + DAGU_AUDIO_DIAG_OFFSET);
    DaguAudioTrace *trace = reinterpret_cast<DaguAudioTrace *>(page + DAGU_AUDIO_TRACE_OFFSET);
    diag->volume_sets = 7u;
    diag->volume_db_milli = -6000;
    diag->host_clock = 19200000u;
    diag->host_clock_result = 0;
    diag->out_starts = 3u;
    diag->out_stops = 2u;
    trace->count = 1u;
    trace->entry[0][0] = 'taps';
    trace->entry[0][1] = 0xA5A5A5A5u;

    UINT32 raw = 0;
    std::memcpy(&raw, page + DAGU_AUDIO_DIAG_OFFSET + offsetof(DaguAudioDiag, host_clock), sizeof(raw));
    CHECK(raw == 19200000u);
    std::memcpy(&raw, page + DAGU_AUDIO_TRACE_OFFSET + offsetof(DaguAudioTrace, entry), sizeof(raw));
    CHECK(raw == static_cast<UINT32>('taps'));
    CHECK(diag->volume_sets == 7u);
    CHECK(diag->volume_db_milli == -6000);
    CHECK(diag->host_clock_result == 0);
    CHECK(diag->out_starts == 3u);
    CHECK(diag->out_stops == 2u);
    CHECK(trace->entry[0][1] == 0xA5A5A5A5u);

    /* The non-volatile header fields the kernel zeroes/initialises keep their byte values. */
    CHECK(control->rate == DAGU_AUDIO_SAMPLE_RATE);
    CHECK(control->in_channels == DAGU_AUDIO_IN_CHANNELS);
    CHECK(control->out_channels == DAGU_AUDIO_OUT_CHANNELS);
    CHECK(control->period_frames == DAGU_AUDIO_PERIOD_FRAMES);
    CHECK(control->ring_frames == DAGU_AUDIO_RING_FRAMES);

    if (gFailures) {
        std::printf("audio_abi_test: FAIL (%u of %u checks)\n", gFailures, gChecks);
        return 1;
    }
    std::printf("audio_abi_test: PASS (%u checks)\n", gChecks);
    return 0;
}

/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Kernel-side CoreAudio streaming engine interface for dagu (M2 Audio Phase D playback +
 * Phase E full-duplex DMIC capture).
 *
 * Bridges the shared control page + stereo S16LE output ring + mono S16LE input ring
 * (DaguAudioAbi.h) owned by DaguAudioService/DaguAudioUserClient to the verified 4-channel
 * 6.144 MHz Tertiary TDM Q6AFE/Q6ADM/Q6ASM playback path with 4x CS35L41 amplifiers
 * (BR=slot0=R, BL=slot1=L, TL=slot2=L, TR=slot3=R) and, on ASM session 2, to the mono
 * 48 kHz Bolero DMIC capture path (TX_CODEC_DMA_TX_3 -> LIVE_REC COPP). */
#ifndef DAGU_AUDIO_STREAM_H
#define DAGU_AUDIO_STREAM_H

#include "types.h"
#include "DaguAudioAbi.h"

/* Frames the capture ring holds: the mono 128 KiB input ring (kInRingBytes in DaguAudioStream.cpp
 * is RING_FRAMES x 1 channel x 2 B). Exposed so read-only reports can express in_written as a
 * ring distance without reaching for the engine's private geometry. */
#define DAGU_AUDIO_STREAM_IN_RING_FRAMES DAGU_AUDIO_RING_FRAMES

#ifdef __cplusplus
class IOMemoryDescriptor;
extern "C" {
#endif

typedef struct DaguAudioStreamStats {
    BOOL initialized;
    BOOL out_active;
    UINT64 out_written;
    UINT64 out_consumed;
    UINT32 start_count;
    UINT32 stop_count;
    UINT32 periods_sent;
    UINT32 periods_done;
    UINT32 underruns;
    UINT32 silence_periods;
    INT32 last_rc;
    INT32 last_stage;
    UINT64 host_clock_hz;
    UINT64 ticks_per_frame_q32;
    /* Phase E capture half: the mono DMIC ring fed by ASM session 2 / READ_DONE_V2. */
    BOOL in_active;
    UINT32 in_start_count;
    UINT32 in_stop_count;
    UINT32 in_periods_done;
    UINT32 in_resyncs;
    INT32 in_peak;
    INT32 in_last_rc;
    INT32 in_last_stage;
} DaguAudioStreamStats;

/* Pure helper (Phase E self-test): monotonic distance from ring `from` to ring `to` on a
 * `ring_frames` ring, i.e. how many frames a reader at `from` may consume before it reaches the
 * writer's `to`. TRUE when the two are within one ring and *out gets the value; FALSE (and *out
 * 0) for a null out, a zero-length ring or a producer more than a full ring ahead of the consumer
 * -- the "the two cursors are not comparable" case a diagnostic must not paper over. */
BOOL dagu_audio_stream_ring_distance(UINT64 ring_frames, UINT64 from, UINT64 to, UINT32 *out);

/* Pure helper: expand stereo S16LE frames [L, R] into 4-channel Tertiary TDM S16LE frames
 * [slot0=BR=R, slot1=BL=L, slot2=TL=L, slot3=TR=R] for dagu's calibrated 4-corner speakers. */
VOID dagu_audio_stream_expand_stereo_to_tdm4(const INT16 *stereo_in, INT16 *tdm4_out,
                                             UINT32 frames);

/* Pure helper: read `frames` stereo S16LE frames from a circular ring of `ring_frames`
 * starting at monotonic `read_frame` up to `written_frame`, zero-padding any underrun tail,
 * and expand directly into 4-channel TDM S16LE [R, L, L, R]. Returns the number of real
 * (non-silence) frames consumed. */
UINT32 dagu_audio_stream_consume_ring_to_tdm4(const INT16 *ring_stereo, UINT32 ring_frames,
                                              UINT64 read_frame, UINT64 written_frame,
                                              INT16 *tdm4_out, UINT32 period_frames);

/* Pure helper: compute Q32.32 host-clock ticks per audio frame: (host_hz << 32) / sample_rate. */
UINT64 dagu_audio_stream_ticks_per_frame_q32(UINT64 host_hz, UINT32 sample_rate);

/* Pure helper: write `frames` mono S16LE samples into a circular ring of `ring_frames` products
 * starting at monotonic `write_frame`, wrapping once at the end of the ring. The capture side's
 * ASM READ_DONE_V2 periods land here; a null ring, null source or zero count is a no-op. */
VOID dagu_audio_stream_produce_mono_to_ring(INT16 *ring_mono, UINT32 ring_frames,
                                            UINT64 write_frame, const INT16 *pcm_in,
                                            UINT32 frames);

#if defined(KERNEL) || defined(DAGU_AUDIO_KERNEL)
/* Allocate shared control page (4 KiB), stereo output ring (256 KiB) and mono input ring
 * (128 KiB), initialize DaguAudioControl/Diag fields (out_channels=2, in_channels=1) and compute
 * ticks_per_frame_q32 from clock_timebase_info(). Idempotent. */
INT32 dagu_audio_stream_init(VOID);

/* Handle IOUserClient selectors 0..3 (START_OUT / STOP_OUT / START_IN / STOP_IN). */
INT32 dagu_audio_stream_request(UINT32 selector);

/* Called when DaguAudioUserClient closes: never blocks; only clears the request and wakes
 * the service thread, which keeps the path alive for the 5 s keep-alive before teardown. */
VOID dagu_audio_stream_client_closed(VOID);

/* Record result of selector 4 (19.2 MHz host clock patch) into DaguAudioDiag. */
VOID dagu_audio_stream_set_host_clock_diag(INT32 kr, UINT64 hz);

/* TRUE while ASM session 2 is capturing into the input ring (what DaguAudioMic refuses on). */
BOOL dagu_audio_stream_in_active(VOID);

/* Snapshot streaming telemetry for `audio.hal` USB command (output and capture halves). */
VOID dagu_audio_stream_get_stats(DaguAudioStreamStats *out);

/* Read-only access to the shared Diag struct (nullptr if not yet initialized). */
const DaguAudioDiag *dagu_audio_stream_diag(VOID);

/* Read-only access to the shared control page (nullptr if not yet initialized). The caller may
 * only read the kernel-published cursors (in_written, in_frames); the HAL owns the rest. */
const DaguAudioControl *dagu_audio_stream_control(VOID);
#endif

#ifdef __cplusplus
}
#if defined(KERNEL) || defined(DAGU_AUDIO_KERNEL)
/* Return shared IOBufferMemoryDescriptor for clientMemoryForType (0=control, 1=out_ring,
 * 2=in_ring). Caller does not release (owned by DaguAudioStream). */
IOMemoryDescriptor *dagu_audio_stream_memory(UINT32 mem_type);
#endif
#endif

#endif /* DAGU_AUDIO_STREAM_H */

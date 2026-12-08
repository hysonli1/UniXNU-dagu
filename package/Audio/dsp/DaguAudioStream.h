/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Kernel-side CoreAudio streaming engine interface for dagu (M2 Audio Phase D).
 *
 * Bridges the shared control page + stereo S16LE output ring (DaguAudioAbi.h) owned by
 * DaguAudioService/DaguAudioUserClient to the verified 4-channel 6.144 MHz Tertiary TDM
 * Q6AFE/Q6ADM/Q6ASM playback path and 4x CS35L41 amplifiers (BR=slot0=R, BL=slot1=L,
 * TL=slot2=L, TR=slot3=R). */
#ifndef DAGU_AUDIO_STREAM_H
#define DAGU_AUDIO_STREAM_H

#include "types.h"
#include "DaguAudioAbi.h"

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
} DaguAudioStreamStats;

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

#if defined(KERNEL) || defined(DAGU_AUDIO_KERNEL)
/* Allocate shared control page (4 KiB) and stereo output ring (256 KiB), initialize
 * DaguAudioControl/Diag fields (out_channels=2, in_channels=0 for Phase D), and compute
 * ticks_per_frame_q32 from clock_timebase_info(). Idempotent. */
INT32 dagu_audio_stream_init(VOID);

/* Handle IOUserClient selectors 0..3 (START_OUT / STOP_OUT / START_IN / STOP_IN). */
INT32 dagu_audio_stream_request(UINT32 selector);

/* Called when DaguAudioUserClient closes: never blocks; only clears the request and wakes
 * the service thread, which keeps the path alive for the 5 s keep-alive before teardown. */
VOID dagu_audio_stream_client_closed(VOID);

/* Record result of selector 4 (19.2 MHz host clock patch) into DaguAudioDiag. */
VOID dagu_audio_stream_set_host_clock_diag(INT32 kr, UINT64 hz);

/* Snapshot streaming telemetry for `audio.hal` USB command. */
VOID dagu_audio_stream_get_stats(DaguAudioStreamStats *out);

/* Read-only access to the shared Diag struct (nullptr if not yet initialized). */
const DaguAudioDiag *dagu_audio_stream_diag(VOID);
#endif

#ifdef __cplusplus
}
#if defined(KERNEL) || defined(DAGU_AUDIO_KERNEL)
/* Return shared IOBufferMemoryDescriptor for clientMemoryForType (0=control, 1=out_ring,
 * 2=nullptr in Phase D). Caller does not release (owned by DaguAudioStream). */
IOMemoryDescriptor *dagu_audio_stream_memory(UINT32 mem_type);
#endif
#endif

#endif /* DAGU_AUDIO_STREAM_H */

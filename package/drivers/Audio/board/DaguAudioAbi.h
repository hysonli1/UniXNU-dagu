/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Shared kernel <-> CoreAudio AudioServerPlugIn ABI for dagu (Xiaomi Pad 6 / SM8250-AC,
 * IOKit class "DaguAudio" in package/Audio/kernel, HAL plug-in hal/DaguAudioPlugIn.c).
 *
 * Memory types exposed by the kernel user client (clientMemoryForType):
 *   0 DAGU_AUDIO_MEM_CONTROL  : one 4 KiB control page, three disjoint regions:
 *                               DaguAudioControl @ +0    (128 B, 8-byte aligned)
 *                               DaguAudioDiag    @ +2048 (440 B, 8-byte aligned)
 *                               DaguAudioTrace   @ +2560 (1028 B, 4-byte aligned)
 *   1 DAGU_AUDIO_MEM_OUT_RING : 4-ch   S16LE output ring, 65536 frames * 4 ch * 2 B = 512 KiB
 *                               (J120 native AURotationShading order: ch0=BL, ch1=BR, ch2=TL, ch3=TR)
 *   2 DAGU_AUDIO_MEM_IN_RING  : 2-ch   S16LE input  ring, 65536 frames * 2 ch * 2 B = 256 KiB
 *                               (J120 native dual-mic: ch0=Top/AMIC5, ch1=Main/AMIC1)
 *                               (Phase E; Phase D kernels may leave this type unmapped and
 *                               set in_channels = 0 -- the HAL then exposes output only).
 *
 * Sample time t lives at frame (t % ring_frames); sample time 0 corresponds to host time
 * out_anchor_host and one frame spans ticks_per_frame_q32 / 2^32 host ticks. The plug-in
 * mixes into the output ring and the kernel zeroes each period as it drains it to the audio
 * DSP, so overlapping CoreAudio IO contexts mix cleanly.
 *
 * D-019: this header includes "types.h" (package/Common) so both the kernel C++ service and
 * the userland HAL use the UINT32/INT32/BOOL spellings and never a bare uint32_t. The layout is
 * asserted below so the two sides cannot drift apart silently. */
#ifndef DAGU_AUDIO_ABI_H
#define DAGU_AUDIO_ABI_H

#include "types.h"

#if defined(__cplusplus)
#define DAGU_AUDIO_ASSERT(cond, msg) static_assert((cond), msg)
#else
#define DAGU_AUDIO_ASSERT(cond, msg) _Static_assert((cond), msg)
#endif

/* ---- identity ---- */
#define DAGU_AUDIO_CLASS        "DaguAudio"
#define DAGU_AUDIO_ABI_MAGIC    0x55414744u /* 'DGAU' in little-endian byte order */
#define DAGU_AUDIO_ABI_VERSION  2u

/* ---- format ---- */
#define DAGU_AUDIO_SAMPLE_RATE  48000u
#define DAGU_AUDIO_OUT_CHANNELS 4u
#define DAGU_AUDIO_IN_CHANNELS  2u
#define DAGU_AUDIO_RING_FRAMES  65536u /* 65536 / 48000 = 1.365 s */
#define DAGU_AUDIO_PERIOD_FRAMES 480u  /* 10 ms @ 48 kHz: 3840 B (4ch out) / 1920 B (2ch in) */

/* ---- control page memory types (IOConnectMapMemory64) ---- */
enum {
    DAGU_AUDIO_MEM_CONTROL = 0,
    DAGU_AUDIO_MEM_OUT_RING = 1,
    DAGU_AUDIO_MEM_IN_RING = 2,
};

/* ---- scalar selectors (IOConnectCallScalarMethod) ---- */
enum {
    DAGU_AUDIO_SEL_START_OUT = 0,
    DAGU_AUDIO_SEL_STOP_OUT = 1,
    DAGU_AUDIO_SEL_START_IN = 2,
    DAGU_AUDIO_SEL_STOP_IN = 3,
    /* Scalar input[0]: virtual address of CoreAudio's 24 MHz host-clock constant in the
     * caller's dyld shared cache; the kernel patches that shared page to 19.2 MHz. */
    DAGU_AUDIO_SEL_SET_HOST_CLOCK = 4,
};

/* ---- control->state bits ---- */
#define DAGU_AUDIO_STATE_OUT_RUNNING (1u << 0)
#define DAGU_AUDIO_STATE_IN_RUNNING  (1u << 1)
#define DAGU_AUDIO_STATE_OUT_READY   (1u << 2)
#define DAGU_AUDIO_STATE_IN_READY    (1u << 3)

/* ---- control page geometry ---- */
#define DAGU_AUDIO_CONTROL_BYTES 4096u
#define DAGU_AUDIO_DIAG_OFFSET   2048u
#define DAGU_AUDIO_TRACE_OFFSET  2560u

/* +0: the page the kernel owns and the HAL maps read/write. */
typedef struct {
    UINT32 magic;              /* DAGU_AUDIO_ABI_MAGIC */
    UINT32 version;            /* DAGU_AUDIO_ABI_VERSION */
    UINT32 rate;               /* DAGU_AUDIO_SAMPLE_RATE */
    UINT32 out_channels;       /* 0 while the output ring is not published */
    UINT32 in_channels;        /* 0 in Phase D: the input ring is not published yet */
    UINT32 period_frames;      /* DAGU_AUDIO_PERIOD_FRAMES */
    UINT32 ring_frames;        /* DAGU_AUDIO_RING_FRAMES */
    UINT32 lead_frames;        /* HAL latency, frames */
    volatile UINT32 state;     /* DAGU_AUDIO_STATE_* */
    UINT32 reserved0;
    UINT64 ticks_per_frame_q32; /* host ticks per frame, q32 */
    volatile UINT64 out_anchor_host; /* host time of sample time 0 */
    volatile UINT64 in_anchor_host;
    volatile UINT64 out_frames; /* frames drained to the DSP */
    volatile UINT64 in_frames;  /* frames captured from the DSP */
    volatile UINT32 out_late;
    volatile UINT32 in_late;
    volatile UINT32 out_seq;    /* odd while out_anchor_host is being updated */
    volatile UINT32 in_seq;
    volatile UINT64 out_written; /* frames the HAL has mixed in */
    volatile UINT64 in_written;  /* frames the HAL may read */
    volatile UINT64 out_written_host;
    volatile UINT32 out_holes;
    UINT32 reserved1;
} DaguAudioControl;

/* +2048: telemetry. Kernel writes the drain-side counters, the HAL adds its own. */
#define DAGU_AUDIO_DIAG_SLOTS 32u

typedef struct {
    volatile UINT32 count;   /* entries used in selector[] / where[] */
    volatile UINT32 loads;   /* HAL Initialize calls */
    volatile UINT32 selector[DAGU_AUDIO_DIAG_SLOTS]; /* unsupported selectors seen */
    volatile UINT32 where[DAGU_AUDIO_DIAG_SLOTS];
    volatile UINT32 volume_milli;        /* software gain, 0..1000 */
    volatile UINT32 volume_sets;         /* SetPropertyData calls accepted */
    volatile UINT32 volume_scalar_milli; /* current scalar, 0..1000 */
    volatile INT32 volume_db_milli;      /* current dB, milli-decibel (-36000..0) */
    volatile UINT32 mix_peak;            /* peak of the last mixed period */
    volatile UINT32 in_misses;
    volatile INT32 ahead_min;            /* output time - now, frames */
    volatile INT32 ahead_max;
    volatile INT32 behind_min;           /* now - input time, frames */
    volatile INT32 behind_max;
    volatile UINT32 io_frames;           /* frames in the last WriteMix */
    volatile UINT32 io_writes;           /* WriteMix callbacks */
    volatile UINT32 io_reads;            /* ReadInput callbacks */
    volatile UINT32 overlaps;
    volatile UINT32 overlap_max;
    volatile UINT32 frames_total;
    volatile UINT32 gaps;
    volatile UINT32 gap_frames;
    volatile UINT32 interval[6];         /* WriteMix spacing histogram, <15/25/40/80/160 ms+ */
    volatile UINT64 last_end;            /* last output sample time + frames */
    volatile UINT64 last_host;
    volatile INT32 skew_min;             /* current time - now, frames */
    volatile INT32 skew_max;
    volatile INT32 io_pri;
    volatile INT32 io_base;
    volatile INT32 io_policy;
    volatile INT32 io_tc;
    volatile INT32 io_pri_min;
    volatile UINT32 io_period;
    volatile UINT32 io_computation;
    volatile UINT32 io_constraint;
    volatile UINT32 host_clock;          /* value AudioGetHostClockFrequency() returns */
    volatile INT32 host_clock_result;    /* kern_return_t of the patch, -1/-2 on failure */
    volatile UINT32 out_starts;
    volatile UINT32 out_stops;
    volatile UINT32 in_starts;
    volatile UINT32 in_stops;
} DaguAudioDiag;

/* +2560: the first 128 unsupported properties, in arrival order. */
#define DAGU_AUDIO_TRACE_SLOTS 128u

typedef struct {
    volatile UINT32 count;
    volatile UINT32 entry[DAGU_AUDIO_TRACE_SLOTS][2]; /* {selector, object/scope/kind} */
} DaguAudioTrace;

/* ---- layout: the kernel zeroes one page, the HAL maps it, neither may guess ---- */
DAGU_AUDIO_ASSERT(sizeof(DaguAudioControl) == 128u, "DaguAudioControl must stay 128 bytes");
DAGU_AUDIO_ASSERT(offsetof(DaguAudioControl, state) == 32u, "control.state offset");
DAGU_AUDIO_ASSERT(offsetof(DaguAudioControl, ticks_per_frame_q32) == 40u, "control.ticks offset");
DAGU_AUDIO_ASSERT(offsetof(DaguAudioControl, out_anchor_host) == 48u, "control.out_anchor offset");
DAGU_AUDIO_ASSERT(offsetof(DaguAudioControl, out_written) == 96u, "control.out_written offset");
DAGU_AUDIO_ASSERT(offsetof(DaguAudioControl, out_holes) == 120u, "control.out_holes offset");
DAGU_AUDIO_ASSERT(sizeof(DaguAudioDiag) == 440u, "DaguAudioDiag must stay 440 bytes");
DAGU_AUDIO_ASSERT(offsetof(DaguAudioDiag, selector) == 8u, "diag.selector offset");
DAGU_AUDIO_ASSERT(offsetof(DaguAudioDiag, volume_milli) == 264u, "diag.volume_milli offset");
DAGU_AUDIO_ASSERT(offsetof(DaguAudioDiag, volume_db_milli) == 276u, "diag.volume_db offset");
DAGU_AUDIO_ASSERT(offsetof(DaguAudioDiag, last_end) == 360u, "diag.last_end offset");
DAGU_AUDIO_ASSERT(offsetof(DaguAudioDiag, host_clock) == 416u, "diag.host_clock offset");
DAGU_AUDIO_ASSERT(offsetof(DaguAudioDiag, in_stops) == 436u, "diag.in_stops offset");
DAGU_AUDIO_ASSERT(sizeof(DaguAudioTrace) == 1028u, "DaguAudioTrace must stay 1028 bytes");
DAGU_AUDIO_ASSERT((DAGU_AUDIO_DIAG_OFFSET % 8u) == 0u, "diag must be 8-byte aligned");
DAGU_AUDIO_ASSERT((DAGU_AUDIO_TRACE_OFFSET % 8u) == 0u, "trace must be 8-byte aligned");
DAGU_AUDIO_ASSERT(DAGU_AUDIO_DIAG_OFFSET >= sizeof(DaguAudioControl), "control overlaps diag");
DAGU_AUDIO_ASSERT(DAGU_AUDIO_TRACE_OFFSET >= DAGU_AUDIO_DIAG_OFFSET + sizeof(DaguAudioDiag),
                  "diag overlaps trace");
DAGU_AUDIO_ASSERT(DAGU_AUDIO_TRACE_OFFSET + sizeof(DaguAudioTrace) <= DAGU_AUDIO_CONTROL_BYTES,
                  "trace runs past the control page");

#undef DAGU_AUDIO_ASSERT

#endif /* DAGU_AUDIO_ABI_H */

/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Phase D on dagu (Xiaomi Pad 6, SM8250-AC): the continuous CoreAudio output stream.
 *
 * DaguAudioStream.h is the contract, DaguAudioAbi.h the shared page, DaguAudioTone.cpp the
 * verified 4x32-bit / 6.144 MHz Tertiary TDM path this file keeps running. The engine is a
 * ring consumer paced by the ADSP's own WRITE_DONE_V2 events:
 *
 *   CoreAudio HAL (user) mixes native 4ch S16LE [ch0=BL, ch1=BR, ch2=TL, ch3=TR] (J120 native
 *   AURotationShading 4-channel order) into out_ring @ frame (t % 65536)
 *     -> this kernel thread reads out_ring @ (monotonic frame, % 65536) and permutes each frame
 *        1:1 into the hardware TDM slots [slot0=BR, slot1=BL, slot2=TL, slot3=TR]
 *        (tdm[0]=ring[1], tdm[1]=ring[0], tdm[2]=ring[2], tdm[3]=ring[3])
 *       -> one 480-frame (3840 B) period per 4096 B DMA slot, 4 in flight in a 64 KiB
 *          physically-contiguous <4 GiB buffer mapped into Q6ASM as `pa | (stream << 32)`
 *         -> Q6ADM COPP -> Q6AFE port 0x9020 -> LPASS 0x204 @ 6.144 MHz -> 4x CS35L41.
 *
 * Two invariants keep it glitch free:
 *   1. The host-time epoch (out_anchor_host) is set ONCE, in dagu_audio_stream_init(), and never
 *      moved. hal/DaguAudioPlugIn.c caches gZeroOrigin = frames-since-anchor at StartIO and
 *      derives every ring offset from the sample times that follow it; resetting the anchor on a
 *      later START would shift the HAL's `t % 65536` away from our read position and replay the
 *      wrong ring window. Frames-since-anchor is therefore the single clock both sides share.
 *      (GetZeroTimeStamp reads out_seq + out_anchor_host; DoIOOperation reads out_written and
 *      writes out_written_host; StartIO reads out_anchor_host and lead_frames.)
 *   2. lead_frames is published as 8 periods (80 ms) so CoreAudio always mixes further ahead
 *      than the 4 in-flight periods (40 ms) plus jitter; the ring then never runs dry and the
 *      ADSP never sees a hole. A bounded drift resync (3 periods) covers the LPASS audio clock
 *      vs. mach_absolute_time crystal difference; it is rare and never touches the DSP state.
 *
 * D-019: "types.h" spellings only, DebugUtil v2 only, no static constructor (every file-scope
 * object is a zero-initialised POD), no OSMetaClass.
 *
 * Phase E adds the input half: ASM session 2 (stream 1) opens a LIVE_REC COPP on Q6AFE port
 * 0xB037 (TX_CODEC_DMA_TX_3), maps the upper 32 KiB of the same persistent DMA window and keeps
 * four READ_V2 commands in flight. HAL START_IN always enables the native 2ch pair (ch0=Top/
 * AMIC5, ch1=Main/AMIC1, codec DEC0+DEC1, mask 0x03) independently of any console mic selection;
 * every READ_DONE_V2 lands one 1920-byte 2ch 10 ms period in the shared 256 KiB input ring,
 * published through control->in_written; the write cursor is re-aligned by a bounded three-period
 * drift check exactly like playback. The ring is cleared on every START_IN so stale audio from a
 * previous session cannot surface at the head of a new recording.
 *
 * The four pure helpers below sit OUTSIDE the kernel guard on purpose: the host test links this
 * translation unit directly with no IOKit at all. */
#include "types.h"
#include "DaguAudioStream.h"
#include "mmio/DaguMmio.h"   /* package/core/Common/mmio: the one register/cache primitive */
#include "time/DaguTime.h"   /* package/core/Common/time: the shared millisecond clock */

namespace {

/* 128/64 division without a bare __int128 spelling: returns (hi:lo) / d. `hi` is only ever 32
 * bits wide in the two callers below, but the loop is correct for any 128-bit dividend. */
UINT64 divide128(UINT64 hi, UINT64 lo, UINT64 d)
{
    if (d == 0u) return 0u;
    UINT64 quotient = 0u;
    UINT64 remainder = hi % d;
    for (INT32 bit = 63; bit >= 0; --bit) {
        const UINT64 next = (lo >> (UINT32)bit) & 1u;
        const BOOL carry = (remainder >> 63) != 0u;
        remainder = (remainder << 1) | next;
        if (carry || remainder >= d) {
            remainder -= d;
            quotient |= (1ULL << (UINT32)bit);
        }
    }
    return quotient;
}

} /* namespace */

/* ---------------------------------------------------------------------------------------------
 * Pure helpers (host-testable)
 * ------------------------------------------------------------------------------------------- */

/* Hardware TDM slot -> native 4ch ring channel. The four CS35L41 sit on slot0=BR, slot1=BL,
 * slot2=TL, slot3=TR while the J120 native AURotationShading output order is ch0=BL, ch1=BR,
 * ch2=TL, ch3=TR, so the 1:1 physical permutation is tdm = {ch1, ch0, ch2, ch3}. Keeping the
 * pairs in that order is load-bearing: swapping the two pairs leaves portrait playback intact
 * (both legs of a side are the same channel) but reverses left/right in both landscape states. */
static const UINT8 kQuadToTdmSlot[4] = {1u, 0u, 2u, 3u};

VOID dagu_audio_stream_map_quad_to_tdm4(const INT16 *quad_in, INT16 *tdm4_out, UINT32 frames)
{
    if (!quad_in || !tdm4_out) return;
    for (UINT32 i = 0u; i < frames; ++i) {
        const INT16 *src = quad_in + 4u * i;
        INT16 *dst = tdm4_out + 4u * i;
        for (UINT32 slot = 0u; slot < 4u; ++slot) {
            dst[slot] = src[kQuadToTdmSlot[slot]];
        }
    }
}

UINT32 dagu_audio_stream_consume_ring_to_tdm4(const INT16 *ring_quad, UINT32 ring_frames,
                                              UINT64 read_frame, UINT64 written_frame,
                                              INT16 *tdm4_out, UINT32 period_frames)
{
    if (!ring_quad || !tdm4_out || ring_frames == 0u) {
        if (tdm4_out && period_frames != 0u) {
            for (UINT32 i = 0u; i < period_frames * 4u; ++i) tdm4_out[i] = 0;
        }
        return 0u;
    }

    UINT32 taken = 0u;
    for (UINT32 i = 0u; i < period_frames; ++i) {
        INT16 *dst = tdm4_out + 4u * i;
        const UINT64 frame = read_frame + (UINT64)i;
        if (frame < written_frame) {
            const INT16 *src = ring_quad + (UINTN)(UINT32)(frame % (UINT64)ring_frames) * 4u;
            for (UINT32 slot = 0u; slot < 4u; ++slot) {
                dst[slot] = src[kQuadToTdmSlot[slot]];
            }
            taken += 1u;
        } else {
            /* The HAL has not mixed this frame yet: pad with digital silence, never stale
             * samples from the previous lap of the ring. */
            dst[0] = 0;
            dst[1] = 0;
            dst[2] = 0;
            dst[3] = 0;
        }
    }
    return taken;
}

UINT64 dagu_audio_stream_ticks_per_frame_q32(UINT64 host_hz, UINT32 sample_rate)
{
    if (sample_rate == 0u || host_hz == 0u) return 0u;
    /* (host_hz << 32) / sample_rate as a 128/64 divide, so a >4 GHz host clock cannot wrap. */
    return divide128(host_hz >> 32, host_hz << 32, (UINT64)sample_rate);
}

VOID dagu_audio_stream_produce_stereo_to_ring(INT16 *ring_stereo, UINT32 ring_frames,
                                              UINT64 write_frame, const INT16 *pcm_in,
                                              UINT32 frames)
{
    if (!ring_stereo || !pcm_in || ring_frames == 0u || frames == 0u) return;

    /* One modulo for the whole period: a 480-frame period can wrap the 65536-frame ring at most
     * once, so the tail is copied from index 0 with a second iteration. Samples stay interleaved:
     * frame f owns ring[2f] (ch0 Top) and ring[2f+1] (ch1 Main). */
    UINT32 at = (UINT32)(write_frame % (UINT64)ring_frames);
    UINT32 left = frames;
    UINT32 done = 0u;
    while (left != 0u) {
        UINT32 chunk = ring_frames - at;
        if (chunk > left) chunk = left;
        for (UINT32 i = 0u; i < chunk; ++i) {
            ring_stereo[2u * (at + i)] = pcm_in[2u * (done + i)];
            ring_stereo[2u * (at + i) + 1u] = pcm_in[2u * (done + i) + 1u];
        }
        at = 0u;
        done += chunk;
        left -= chunk;
    }
}

/* Capture-ring distance for the `audio.cap` self-test: how many frames a reader sitting at `from`
 * still has to consume before it reaches the producer's `to`. The comparison is done on the
 * difference, not on the two cursors, so it stays correct after the 64-bit frame counter has
 * lapped the ring many times. A producer more than a whole ring ahead (or a stopped engine whose
 * cursors were re-based) is not a distance in this ring, so it is reported as FALSE instead of a
 * wrapped-around number the caller could misread as "the ring is full". */
BOOL dagu_audio_stream_ring_distance(UINT64 ring_frames, UINT64 from, UINT64 to, UINT32 *out)
{
    if (out) *out = 0u;
    if (!out || ring_frames == 0u) return false;
    if (to < from) return false;
    const UINT64 distance = to - from;
    if (distance >= ring_frames) return false;
    *out = (UINT32)distance;
    return true;
}


#if defined(KERNEL) || defined(DAGU_AUDIO_KERNEL)

#include "DaguAudioLink.h"
#include "DaguAudioTone.h"
#include "DaguAudioMic.h"
#include "DaguAcdb.h"
#include "../amp/DaguAudioAmpProbe.h"
#include "../board/DaguAudioBoard.h"
#include "../ipc/DaguQ6Apr.h"
#include "debug/DebugUtil.h"
#include "soc/Qcom/pinctrl/QcomTlmm.h"

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/clock.h>
#include <kern/task.h>
#include <kern/thread.h>
#include <mach/mach_time.h>
#include <string.h>

namespace {

/* ---- geometry ------------------------------------------------------------------------------ */
constexpr UINT32 kSampleRate = DAGU_AUDIO_SAMPLE_RATE;        /* 48000 */
constexpr UINT32 kOutChannels = DAGU_AUDIO_OUT_RING_CHANNELS;  /* 4: native J120 4ch ring */
constexpr UINT32 kRingFrames = DAGU_AUDIO_RING_FRAMES;        /* 65536 frames = 1.365 s */
constexpr UINT32 kPeriodFrames = DAGU_AUDIO_PERIOD_FRAMES;    /* 480 = 10 ms */
/* 65536 * 4 ch * 2 B = 512 KiB; derived, never a hard-coded stereo byte count. */
constexpr UINT32 kRingBytes = kRingFrames * kOutChannels * 2u;
constexpr UINT32 kTdmChannels = DAGU_AUDIO_TDM_SLOTS;         /* 4 CS35L41 hardware slots */
constexpr UINT32 kTdmFrameBytes = kTdmChannels * 2u;          /* 8 B per 4-slot TDM frame */
constexpr UINT32 kPeriodBytes = kPeriodFrames * kTdmFrameBytes; /* 3840 B per period */
constexpr UINT32 kDmaBytes = 0x10000u;                        /* 64 KiB, 4 GiB window */
constexpr UINT32 kSlotBytes = 0x1000u;                        /* one period per 4 KiB slot */
/* Phase E fences the one 64 KiB <4 GiB window into two halves: [0, 32 KiB) belongs to ASM
 * session 1 (playback) and [32 KiB, 64 KiB) to ASM session 2 (capture). Neither side's memset,
 * MEM_MAP or DMA slot may cross kCapDmaOff, so playback can stop and clear its half while the
 * capture half is still being DMA'd into. */
constexpr UINT32 kOutDmaBytes = 0x8000u;                      /* 32 KiB playback half */
constexpr UINT32 kSlots = kOutDmaBytes / kSlotBytes;          /* 8 slots, 4 in flight */
constexpr UINT32 kInFlight = 4u;
constexpr UINT32 kInChannels = DAGU_AUDIO_CAP_CHANNELS;        /* 2: native dual-mic input ring */
constexpr UINT32 kInRingBytes = kRingFrames * kInChannels * 2u; /* 256 KiB */
/* Codec DEC0 + DEC1 feed the two channels (Q6AFE CODEC_DMA active_channels_mask). */
constexpr UINT32 kCapActiveChannelMask = (1u << kInChannels) - 1u; /* 0x03 */
constexpr UINT32 kCapDmaOff = 0x8000u;                        /* 32 KiB capture half */
constexpr UINT32 kCapDmaBytes = 0x8000u;
constexpr UINT32 kCapPeriodBytes = kPeriodFrames * kInChannels * 2u; /* 1920 B per READ_V2 */
constexpr UINT32 kCapSlots = 8u;
constexpr UINT32 kCapInFlight = 4u;
constexpr UINT32 kCapPrimeDones = 2u * kCapInFlight;          /* before capture drift bookkeeping */
constexpr UINT32 kCapErrorLimit = 4u;                         /* consecutive bad READ_DONE_V2 */
constexpr UINT32 kLeadFrames = 8u * kPeriodFrames;            /* 3840 = 80 ms of HAL lead */
constexpr UINT32 kDriftLimitFrames = 3u * kPeriodFrames;      /* resync threshold */
constexpr UINT32 kPrimeDones = 2u * kInFlight;                /* before drift bookkeeping */
constexpr UINT32 kCommandTimeoutMs = 1000u;
constexpr UINT32 kWriteTimeoutMs = 200u;
/* ---- timing policy ------------------------------------------------------------------------
 * The service thread never blocks a caller: START_OUT/STOP_OUT only flip gWantOut and wake it.
 * A stop keeps the whole AFE/ADM/ASM/amp/DMA path alive for kSvcKeepMs so a plug-in restart
 * (or a pause shorter than that) resumes without a click -- j716f's kSvcKeepMs. */
constexpr UINT32 kSvcKeepMs = 5000u;
constexpr UINT32 kServiceSleepMs = 2u;                         /* period tick while streaming */
constexpr UINT32 kIdleSleepMs = 100u;                          /* tick while no path is open */
/* Cold boot: the ADSP answers the first AFE SET_PARAM with APR status 22 (ADSP_ENOTREADY)
 * until its AFE scheduler is up, so CLOCK_SET is retried for 2.5 s instead of failing the
 * whole start (confirmed on v16b). */
constexpr UINT32 kClockRetryMs = 100u;
constexpr UINT32 kClockRetries = 25u;
/* Capture keeps the same status-22 retry but with a much shorter budget: playback's CLOCK_SET has
 * already brought the AFE up, and this thread also services the running playback path, so it must
 * not sit for 2.5 s in a capture-only retry. */
constexpr UINT32 kCapClockRetries = 5u;
constexpr UINT32 kAdspEnotReady = 22u;                         /* ADSP_ENOTREADY */
constexpr UINT32 kDrainMs = 200u;                              /* graceful stop drain */
constexpr UINT32 kForceDrainMs = 60u;                          /* hard stop: let ASM retire */
constexpr UINT32 kStallMs = 2000u;                            /* no WRITE_DONE / READ_DONE */
constexpr UINT32 kHalActiveNs = 100000000ULL;                 /* out_written_host freshness */
constexpr UINT32 kPins = 4u;
constexpr UINT32 kPinWindowBytes = 5u * 0x1000u;              /* GPIO 133..137 */
constexpr UINT32 kDriveEightMa = 3u;                          /* kona TLMM: mA / 2 - 1 */
constexpr UINT32 kTokenBase = 0x30000u; /* above Phase C's 0x20000 range and Phase B's */
constexpr UINT32 kStageControl = 1;
constexpr UINT32 kStagePins = 2;
constexpr UINT32 kStageClock = 3;
constexpr UINT32 kStageTdm = 4;
constexpr UINT32 kStageSlots = 5;
constexpr UINT32 kStageStart = 6;
constexpr UINT32 kStageAmp = 7;
constexpr UINT32 kStageAdmOpen = 8;
constexpr UINT32 kStageAsmOpen = 9;
constexpr UINT32 kStageMemMap = 10;
constexpr UINT32 kStageFormat = 11;
constexpr UINT32 kStageMap = 12;
constexpr UINT32 kStageRun = 13;
constexpr UINT32 kStageStream = 14;
constexpr UINT32 kStageTeardown = 15;
/* Capture stages continue above the playback range, so one in_last_stage value says which of
 * the two paths (and which step) failed. */
constexpr UINT32 kStageInControl = 20;
constexpr UINT32 kStageInDmic = 21; /* WCD938x dual-mic (DEC0+DEC1) setup */
constexpr UINT32 kStageInDma = 22;
constexpr UINT32 kStageInCdcCfg = 23;
constexpr UINT32 kStageInStart = 24;
constexpr UINT32 kStageInAdmOpen = 25;
constexpr UINT32 kStageInAsmOpen = 26;
constexpr UINT32 kStageInMemMap = 27;
constexpr UINT32 kStageInFormat = 28;
constexpr UINT32 kStageInMatrix = 29;
constexpr UINT32 kStageInRun = 30;
constexpr UINT32 kStageInStream = 31;
constexpr UINT32 kStageInTeardown = 32;
/* Internal return codes. The header's INT32 API has no enum of its own, so these are private and
 * surface through DaguAudioStreamStats::last_rc. */
enum {
    kStreamOk = 0,
    kStreamNoMemory = -1,
    kStreamPins = -2,
    kStreamLinkError = -3,
    kStreamAdspError = -4,
    kStreamAmpFailed = -5,
    kStreamNoDma = -6,
    kStreamBusy = -7,
    kStreamStalled = -8,
    kStreamCancelled = -9,   /* STOP_OUT arrived while openPath() was still running */
};

/* ---- one opened TDM path ------------------------------------------------------------------- */
struct StreamPin {
    UINT32 gpio;
    UINT32 func;
    UINT32 pull;
    UINT32 drive;
};

constexpr StreamPin kPinTable[kPins] = {
    {133u, 1u, QCOM_TLMM_PULL_NONE, kDriveEightMa}, /* mi2s2_sck */
    {134u, 1u, QCOM_TLMM_PULL_NONE, kDriveEightMa}, /* mi2s2_data0 */
    {135u, 1u, QCOM_TLMM_PULL_NONE, kDriveEightMa}, /* mi2s2_ws */
    {137u, 3u, QCOM_TLMM_PULL_NONE, kDriveEightMa}, /* mi2s2_data1: func 3, not 1 */
};

struct TlmmWindow {
    IOMemoryMap *map;
    volatile UINT8 *va;
};

/* One opened TDM path. Only streamThread touches it: dagu_audio_stream_request() never opens,
 * closes or services anything, so the whole open/close state has a single owner. The DMA buffer
 * is NOT part of it: that is allocated once and kept for the life of the kernel (see gDmaMem
 * below), because the ADSP must never be left holding an address that has been freed. */
struct StreamPath {
    UINT32 memHandle;
    UINT32 coppId;
    BOOL up;
    BOOL afeStarted;
    BOOL admOpened;
    BOOL asmOpened;
    BOOL memMapped;
    BOOL ampUp;
    BOOL primed;
    UINT32 baseline;   /* link WRITE_DONE count at stream start */
    UINT32 done;       /* WRITE_DONE events seen this session */
    UINT32 inflight;
    UINT64 nextFrame;  /* next monotonic frame to submit */
    INT64 baseLead;    /* nextFrame - framesNow() once primed */
    UINT64 sentFrames; /* frames handed to the DSP this session */
    UINT32 lastDoneMs;
    INT32 error;
};

/* One opened ASM session 2 capture path. Like StreamPath it is owned by streamThread alone; the
 * only field read from outside is `up` (dagu_audio_stream_in_active(), which DaguAudioMic checks
 * before it borrows the microphone path). The capture half of the DMA window is part of the same persistent
 * buffer (kCapDmaOff), so it is never freed either. */
struct CapturePath {
    UINT32 memHandle;
    UINT32 coppId;
    BOOL up;
    BOOL afeStarted;
    BOOL admOpened;
    BOOL asmOpened;
    BOOL memMapped;
    BOOL primed;
    UINT32 done;      /* READ_DONE_V2 events seen this session */
    UINT32 inflight;
    UINT32 errors;    /* consecutive READ_DONE_V2 with a non-zero status */
    UINT32 nextSlot;  /* next READ_V2 period index; seq_id is nextSlot + 1 */
    UINT32 lastDoneMs;
    UINT64 pos;       /* next monotonic frame to publish into the 2ch input ring */
    INT64 baseGap;    /* framesNow() - pos once primed */
    INT32 error;
};

/* ---- module state: all zero-initialised PODs (no static constructor) ------------------------ */
IOBufferMemoryDescriptor *gControlMem = nullptr;
IOBufferMemoryDescriptor *gRingMem = nullptr;
IOBufferMemoryDescriptor *gInRingMem = nullptr;
DaguAudioControl *gControl = nullptr;
DaguAudioDiag *gDiag = nullptr;
INT16 *gRing = nullptr;
INT16 *gInRing = nullptr;
TlmmWindow gTlmm = {};

volatile UINT32 gInitialized = 0u;
volatile UINT32 gInitBusy = 0u;
volatile UINT32 gWantOut = 0u;
volatile UINT32 gActiveOut = 0u;
volatile UINT32 gWantIn = 0u;
volatile UINT32 gActiveIn = 0u;
volatile UINT32 gThreadState = 0u; /* 0 none, 1 launching, 2 running */
volatile UINT32 gStartCount = 0u;
volatile UINT32 gStopCount = 0u;
volatile UINT32 gInStartCount = 0u;
volatile UINT32 gInStopCount = 0u;
volatile UINT32 gTokenSeq = 0u;
UINT64 gHostHz = 0u;
UINT64 gTicksPerFrame = 0u;
StreamPath gPath = {};
CapturePath gCap = {};

/* ACDB custom topologies are sent once per ADSP boot, not once per stream open. */
BOOL gAcdbToposSent = false;

/* Persistent 32 KiB <4 GiB DMA buffer for out-of-band commands (AVCS topology table 148 B on
 * Q6CORE, SET_PP_PARAMS_V6 <= 3.2 KiB on the ADM COPP). Allocated and prepared once like
 * gDmaMem and never released, with the SM8250 SMMU stream tag (`SID 1 << 32`) applied to every
 * ADSP address. */
constexpr UINT32 kAdmOobBytes = 32768u;
IOBufferMemoryDescriptor *gAdmOobMem = nullptr;
BOOL gAdmOobPrepared = false;
UINT8 *gAdmOobVa = nullptr;
UINT64 gAdmOobPa = 0u;
UINT64 gAdmOobDspAddr = 0u;

/* ---- the persistent 64 KiB <4 GiB DMA buffer ------------------------------------------------
 *
 * Allocated and prepared ONCE (IOBufferMemoryDescriptor::inTaskWithPhysicalMask with
 * 0xFFFFF000, i.e. strictly below 4 GiB so `pa | (stream << 32)` stays a 36-bit stream
 * address), and never completed/released on close: Q6ASM keeps its own mapping handle and the
 * ADSP must not be handed a stale physical address just because the user stopped playing
 * (j716f keeps svcDmaVa the same way). Only the contents are reset per session. */
IOBufferMemoryDescriptor *gDmaMem = nullptr;
BOOL gDmaPrepared = false;
UINT8 *gDmaVa = nullptr;
UINT64 gDmaPa = 0u;
UINT64 gDspAddr = 0u;

/* ---- the service thread's wake channel ------------------------------------------------------
 * One IOLock allocated lazily (never freed) plus a dummy word whose address is the sleep event,
 * so START_OUT/STOP_OUT/clientClose wake the thread immediately instead of it discovering the
 * request on its next timer tick. gWakePending closes the lost-wakeup window: the request side
 * sets it before ringing, the thread clears it once it has re-checked gWantOut. */
IOLock *gWakeLock = nullptr;
volatile UINT32 gWakeLockState = 0u; /* 0 = not yet, 1 = allocating, 2 = ready, 3 = failed */
volatile UINT32 gWakePending = 0u;
UINT32 gWakeVar = 0u;

/* When gWantOut last went to 0 with the path still up (keep-alive window, thread-owned). */
volatile UINT32 gStopAskedMs = 0u;

volatile UINT64 gStatSent = 0u;
volatile UINT64 gStatConsumed = 0u;
volatile UINT32 gStatPeriodsSent = 0u;
volatile UINT32 gStatPeriodsDone = 0u;
volatile UINT32 gStatUnderruns = 0u;
volatile UINT32 gStatSilence = 0u;
volatile INT32 gStatLastRc = 0;
volatile INT32 gStatLastStage = 0;

/* Capture telemetry. The peak is a running maximum since the last init (never reset per period),
 * because the HAL's level meter needs the loudest sample of the whole recording. */
volatile UINT32 gStatInPeriodsDone = 0u;
volatile UINT32 gStatInResyncs = 0u;
volatile INT32 gStatInPeak = 0;
volatile INT32 gStatInLastRc = 0;
volatile INT32 gStatInLastStage = 0;
/* ---- small platform helpers ----------------------------------------------------------------- */
UINT32 nowMs(VOID)
{
    return daguMs();
}

/* The DMA buffer is a cacheable allocation the ADSP both reads (playback) and writes (capture),
 * so three data-cache operations are needed. `op`: 0 CVAC (clean before the DSP reads), 1 CIVAC
 * (clean+invalidate before the DSP overwrites a buffer, so no stale dirty line is written back
 * after the DMA), 2 IVAC (invalidate before the CPU reads what the DMA wrote). */
constexpr UINT32 kCacheClean = 0u;
constexpr UINT32 kCacheCleanInvalidate = 1u;
constexpr UINT32 kCacheInvalidate = 2u;

VOID cacheOp(const VOID *p, UINTN len, UINT32 op)
{
    if (!p || !len) return;
    /* Clean+invalidate is exactly the shared "hand this buffer to a remote processor" primitive
     * (dc civac + dsb sy). The clean-only and invalidate-only arms are different instructions
     * (dc cvac / dc ivac) with different semantics and stay here. */
    if (op == kCacheCleanInvalidate) {
        daguMmioCleanToPoc(p, len);
        return;
    }
    UINT64 ctr = 0u;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const UINTN line = (UINTN)4u << ((ctr >> 16) & 15u);
    UINTPTR at = reinterpret_cast<UINTPTR>(p) & ~(line - 1u);
    const UINTPTR end = reinterpret_cast<UINTPTR>(p) + len;
    __asm__ volatile("dsb sy" ::: "memory");
    for (; at < end; at += line) {
        if (op == kCacheInvalidate) {
            __asm__ volatile("dc ivac, %0" ::"r"(at) : "memory");
        } else {
            __asm__ volatile("dc cvac, %0" ::"r"(at) : "memory");
        }
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

VOID cacheClean(const VOID *p, UINTN len)
{
    cacheOp(p, len, kCacheClean);
}

/* Capture slots: clean+invalidate before handing a slot to the ADSP's DMA, invalidate before the
 * CPU reads a completed period (the DSP's writes are not visible through a dirty line). */
VOID cacheCleanInvalidate(const VOID *p, UINTN len)
{
    cacheOp(p, len, kCacheCleanInvalidate);
}

VOID cacheInvalidate(const VOID *p, UINTN len)
{
    cacheOp(p, len, kCacheInvalidate);
}

/* Allocates the wake lock exactly once. Called from the service thread and from START_OUT /
 * STOP_OUT / clientClose (all kernel threads), so the losing racer only waits for one
 * IOLockAlloc() and a failed allocation is sticky (see gWakeLockState). */
BOOL ensureWakeLock(VOID)
{
    const UINT32 state = __atomic_load_n(&gWakeLockState, __ATOMIC_ACQUIRE);
    if (state == 2u) return true;
    if (state == 3u) return false;

    UINT32 expected = 0u;
    if (__atomic_compare_exchange_n(&gWakeLockState, &expected, 1u, false, __ATOMIC_ACQ_REL,
                                    __ATOMIC_ACQUIRE)) {
        IOLock *fresh = IOLockAlloc();
        gWakeLock = fresh;
        __atomic_store_n(&gWakeLockState, fresh ? 2u : 3u, __ATOMIC_RELEASE);
        if (!fresh) LOG_ERROR(TAG_AUDIO, AUDIO_HAL, "stream: IOLockAlloc(wake) failed\n");
        return fresh != nullptr;
    }
    /* Another thread is inside IOLockAlloc(): report "not yet" and let the caller come back
     * on its next pass instead of sleeping here. */
    return false;
}

/* Wakes the service thread. This runs inside audiomxd's externalMethod, so it never sleeps
 * and never waits: the lock is only held for the few instructions of the check/wakeup
 * handshake, because IOLockSleepDeadline() releases it while the thread is parked. */
VOID wakeService(VOID)
{
    if (!ensureWakeLock()) {
        /* Very first call racing the thread (or a failed allocation): ring the channel without
         * the pending flag. At worst the wakeup is lost and the thread notices gWantOut on its
         * next tick, which is 2 ms while a path is open and 100 ms while idle. */
        if (gWakeLock) IOLockWakeup(gWakeLock, &gWakeVar, false);
        return;
    }
    IOLockLock(gWakeLock);
    __atomic_store_n(&gWakePending, 1u, __ATOMIC_RELEASE);
    IOLockWakeup(gWakeLock, &gWakeVar, false);
    IOLockUnlock(gWakeLock);
}

/* Sleeps for `ms` or until wakeService() rings. The pending flag is checked under the lock and
 * IOLockSleepDeadline() atomically drops it while sleeping, so a wakeup can never be lost. */
VOID sleepService(UINT32 ms)
{
    if (!ensureWakeLock()) {
        IOSleep(ms);
        return;
    }
    AbsoluteTime deadline = 0u;
    clock_interval_to_deadline(ms, kMillisecondScale, &deadline);
    IOLockLock(gWakeLock);
    if (__atomic_load_n(&gWakePending, __ATOMIC_ACQUIRE) == 0u) {
        (VOID)IOLockSleepDeadline(gWakeLock, &gWakeVar, deadline, THREAD_UNINT);
    }
    __atomic_store_n(&gWakePending, 0u, __ATOMIC_RELEASE);
    IOLockUnlock(gWakeLock);
}

BOOL mapWindow(TlmmWindow *window, UINT64 base, UINT64 bytes)
{
    if (!window) return false;
    if (window->map) {
        window->map->release();
        window->map = nullptr;
    }
    window->va = nullptr;
    /* IOKit signature: IOPhysicalAddress / IOByteCount are IOKit's own types. */
    IOMemoryDescriptor *memory = IOMemoryDescriptor::withPhysicalAddress(
        (IOPhysicalAddress)base, (IOByteCount)bytes, kIODirectionNone);
    if (!memory) return false;
    window->map = memory->map(kIOMapAnywhere | kIOMapInhibitCache);
    memory->release();
    window->va = window->map
                     ? reinterpret_cast<volatile UINT8 *>(window->map->getVirtualAddress())
                     : nullptr;
    return window->va != nullptr;
}

VOID unmapWindow(TlmmWindow *window)
{
    if (!window) return;
    if (window->map) {
        window->map->release();
        window->map = nullptr;
    }
    window->va = nullptr;
}

/* The shared raw-VA accessor is the one store/load; the barrier after every write is this
 * block's ordering contract (a posted register write must land before the next access) and is
 * kept here so the call sites do not each have to remember it. */
UINT32 rd32(volatile UINT8 *base, UINT32 offset)
{
    return daguMmioVaRd32(base, offset);
}

VOID wr32(volatile UINT8 *base, UINT32 offset, UINT32 value)
{
    daguMmioVaWr32(base, offset, value);
    daguMmioBarrierFull();
}

/* Frames since the one-time host-time epoch, i.e. the same timeline GetZeroTimeStamp/WriteMix
 * use. dt is a 64-bit tick count, so the dividend is dt << 32 in 128-bit form. */
UINT64 framesNow(VOID)
{
    if (!gControl || gTicksPerFrame == 0u) return 0u;
    const UINT64 now = mach_absolute_time();
    const UINT64 anchor = __atomic_load_n(&gControl->out_anchor_host, __ATOMIC_ACQUIRE);
    if (now <= anchor) return 0u;
    const UINT64 delta = now - anchor;
    return divide128(delta >> 32, delta << 32, gTicksPerFrame);
}

UINT64 roundUpFrames(UINT64 frame)
{
    return ((frame + (UINT64)kPeriodFrames - 1u) / (UINT64)kPeriodFrames) *
           (UINT64)kPeriodFrames;
}

/* TRUE while the HAL has mixed recently. Before the first WriteMix (and when the app is
 * paused) out_written_host is stale, and a dry ring is not this engine's underrun. */
BOOL halMixing(VOID)
{
    if (!gControl) return false;
    const UINT64 host = __atomic_load_n(&gControl->out_written_host, __ATOMIC_RELAXED);
    if (host == 0u) return false;
    const UINT64 now = mach_absolute_time();
    if (now <= host) return true;
    UINT64 elapsed = 0u;
    absolutetime_to_nanoseconds(now - host, &elapsed);
    return elapsed < (UINT64)kHalActiveNs;
}

/* ---- APR helpers (one command, one answer; the deferred WRITE_DONE events are polled) ------ */
UINT32 nextToken(VOID)
{
    return kTokenBase + __atomic_add_fetch(&gTokenSeq, 1u, __ATOMIC_RELAXED);
}

INT32 command(UINT32 token, const UINT8 *packet, UINT32 length, UINT32 expectedOpcode,
              UINT32 *stageStatus, UINT8 *rsp, UINTN rspCap, UINTN *rspLen)
{
    UINT32 opcode = 0u;
    UINT32 status = 0u;
    UINTN copied = 0u;
    const INT32 rc = dagu_audio_link_send_apr(packet, length, token, kCommandTimeoutMs, &opcode,
                                              &status, rsp, rspCap, &copied);
    if (rc != DaguAudioLinkOk) {
        if (stageStatus) *stageStatus = 0xFFFFFFFFu;
        LOG_WARN(TAG_AUDIO, AUDIO_HAL, "stream: token=%u len=%u rc=%d (link)\n", (unsigned)token,
                 (unsigned)length, (int)rc);
        return kStreamLinkError;
    }
    if (rspLen) *rspLen = copied;
    if (opcode == DAGU_APR_BASIC_RSP_RESULT) {
        if (stageStatus) *stageStatus = status;
        if (status != 0u) {
            LOG_WARN(TAG_AUDIO, AUDIO_HAL, "stream: token=%u rejected status=%d\n",
                     (unsigned)token, (int)status);
            return kStreamAdspError;
        }
        return kStreamOk;
    }
    if (expectedOpcode != 0u && opcode != expectedOpcode) {
        if (stageStatus) *stageStatus = 0xFFFFFFFEu;
        LOG_WARN(TAG_AUDIO, AUDIO_HAL, "stream: token=%u answered 0x%x, wanted 0x%x\n",
                 (unsigned)token, (unsigned)opcode, (unsigned)expectedOpcode);
        return kStreamLinkError;
    }
    if (stageStatus) *stageStatus = 0u;
    return kStreamOk;
}

INT32 commandBasic(UINT32 token, const UINT8 *packet, UINT32 length, UINT32 *stageStatus)
{
    return command(token, packet, length, 0u, stageStatus, nullptr, 0u, nullptr);
}

VOID replyView(UINT32 opcode, const UINT8 *payload, UINTN length, DaguAprMsg *msg)
{
    if (!msg) return;
    *msg = {};
    msg->opcode = opcode;
    msg->payload = payload;
    msg->payload_size = (UINT32)length;
}

BOOL waitDrain(UINT32 want, UINT32 timeoutMs)
{
    const UINT32 start = nowMs();
    for (;;) {
        const UINT32 done = dagu_audio_link_write_done_count() - gPath.baseline;
        if (done >= want) return true;
        if ((UINT32)(nowMs() - start) >= timeoutMs) return false;
        (VOID)dagu_audio_link_pump();
        IOSleep(2u);
    }
}

/* ---- ACDB COPP calibration (DaguAcdb) ------------------------------------------------------ */
BOOL ensureAdmOobDma(VOID)
{
    if (!gAdmOobMem) {
        gAdmOobMem = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
            kernel_task,
            (IOOptionBits)(kIODirectionInOut) | (IOOptionBits)kIOMemoryPhysicallyContiguous,
            (IOByteCount)kAdmOobBytes, 0x00000000FFFFF000ULL);
    }
    if (!gAdmOobMem) {
        LOG_WARN(TAG_AUDIO, AUDIO_HAL, "stream: ADM OOB %u-byte DMA buffer unavailable\n",
                 (unsigned)kAdmOobBytes);
        return FALSE;
    }
    if (!gAdmOobPrepared) {
        if (gAdmOobMem->prepare() != kIOReturnSuccess) {
            LOG_WARN(TAG_AUDIO, AUDIO_HAL, "stream: ADM OOB DMA prepare failed\n");
            return FALSE;
        }
        gAdmOobPrepared = true;
    }
    IOByteCount segment = 0u;
    gAdmOobPa = (UINT64)gAdmOobMem->getPhysicalSegment(0, &segment);
    gAdmOobVa = static_cast<UINT8 *>(gAdmOobMem->getBytesNoCopy());
    if (!gAdmOobVa || gAdmOobPa == 0u || segment < (IOByteCount)kAdmOobBytes ||
        (gAdmOobPa + (UINT64)kAdmOobBytes) > 0x100000000ULL ||
        (gAdmOobPa & ~0xFFFFF000ULL) != 0u) {
        LOG_WARN(TAG_AUDIO, AUDIO_HAL, "stream: ADM OOB DMA unusable pa=0x%llx seg=%llu\n",
                 (unsigned long long)gAdmOobPa, (unsigned long long)segment);
        gAdmOobVa = nullptr;
        return FALSE;
    }
    gAdmOobDspAddr =
        gAdmOobPa | ((UINT64)DAGU_AUDIO_TONE_DSP_STREAM << DAGU_AUDIO_TONE_DSP_SID_SHIFT);
    return TRUE;
}

/* Sends one out-of-band command through the persistent 32 KiB <4 GiB buffer with SM8250 SMMU
 * stream tag `SID 1 << 32`. addTopologies == TRUE registers the ACDB AVCS topology table on
 * Q6CORE (0x03): AVCS map/unmap (0x12924/0x12926) + AVCS_CMD_REGISTER_TOPOLOGIES (0x12923).
 * addTopologies == FALSE keeps the ADM path for SET_PP_PARAMS_V6 (0x1035D) on the COPP. */
INT32 sendAdmOobCommand(BOOL addTopologies, UINT16 coppId, const UINT8 *payload, UINT32 bytes,
                        UINT32 *stageStatus)
{
    if (stageStatus) *stageStatus = 0u;
    if (!payload || bytes == 0u || bytes > kAdmOobBytes) return kStreamAdspError;

    const UINT32 pageAlignedLen = (bytes + 0xFFFu) & ~0xFFFu;
    if (pageAlignedLen > kAdmOobBytes || !ensureAdmOobDma()) {
        return kStreamNoMemory;
    }

    memset(gAdmOobVa, 0, pageAlignedLen);
    memcpy(gAdmOobVa, payload, bytes);
    cacheCleanInvalidate(gAdmOobVa, pageAlignedLen);

    UINT8 pkt[128];
    UINT8 rsp[128];
    INT32 rc = kStreamOk;
    UINT32 handle = 0u;
    BOOL mapped = FALSE;

    do {
        const UINT32 mapToken = nextToken();
        const UINT32 mapLen =
            addTopologies ? dagu_q6core_build_mem_map(pkt, (UINT32)sizeof pkt, mapToken,
                                                      gAdmOobDspAddr, pageAlignedLen)
                          : dagu_q6adm_build_mem_map(pkt, (UINT32)sizeof pkt, mapToken,
                                                     gAdmOobDspAddr, pageAlignedLen);
        if (mapLen == 0u) {
            rc = kStreamAdspError;
            break;
        }
        UINTN rspLen = 0u;
        UINT32 status = 0u;
        const UINT32 mapRspOpcode = addTopologies ? DAGU_AVCS_CMDRSP_SHARED_MEM_MAP_REGIONS
                                                  : DAGU_ADM_CMDRSP_SHARED_MEM_MAP_REGIONS;
        rc = command(mapToken, pkt, mapLen, mapRspOpcode, &status, rsp, (UINTN)sizeof rsp,
                     &rspLen);
        if (stageStatus) *stageStatus = status;
        if (rc != kStreamOk) break;
        if (dagu_q6adm_parse_mem_map_rsp(rsp, (UINT32)rspLen, &handle) != 0 || handle == 0u) {
            rc = kStreamAdspError;
            break;
        }
        mapped = TRUE;

        const UINT32 cmdToken = nextToken();
        UINT32 cmdLen;
        if (addTopologies) {
            cmdLen = dagu_q6core_build_register_topologies(pkt, (UINT32)sizeof pkt, cmdToken,
                                                           gAdmOobDspAddr, handle, bytes);
        } else {
            cmdLen = dagu_q6adm_build_set_pp_params_v6_oob(
                pkt, (UINT32)sizeof pkt, cmdToken, coppId, gAdmOobDspAddr, handle, bytes);
        }
        if (cmdLen == 0u) {
            rc = kStreamAdspError;
            break;
        }
        UINT32 cmdStatus = 0u;
        rc = commandBasic(cmdToken, pkt, cmdLen, &cmdStatus);
        if (stageStatus) *stageStatus = cmdStatus;
    } while (0);

    if (mapped) {
        const UINT32 unmapToken = nextToken();
        const UINT32 unmapLen =
            addTopologies ? dagu_q6core_build_mem_unmap(pkt, (UINT32)sizeof pkt, unmapToken,
                                                        handle)
                          : dagu_q6adm_build_mem_unmap(pkt, (UINT32)sizeof pkt, unmapToken,
                                                       handle);
        if (unmapLen != 0u) (VOID)commandBasic(unmapToken, pkt, unmapLen, nullptr);
    }
    return rc;
}

/* Sends the extracted AVCS topology table (global 0x132ac, Speaker + Mic entries) once per
 * ADSP boot through Q6CORE's AVCS_CMD_REGISTER_TOPOLOGIES. */
VOID ensureAcdbCustomTopologiesLocked(VOID)
{
    if (gAcdbToposSent) return;
    const UINT8 *topos = nullptr;
    UINT32 bytes = 0u;
    if (!dagu_acdb_get_custom_topologies(&topos, &bytes) || !topos || bytes == 0u) return;

    gAcdbToposSent = true;
    UINT32 status = 0u;
    const INT32 rc = sendAdmOobCommand(TRUE, 0u, topos, bytes, &status);
    INT32 resultRc = rc;
    if (rc == kStreamAdspError && status != 0u && status < 0xFFFFFF00u) {
        resultRc = (INT32)status;
    }
    if (rc == kStreamOk) {
        LOG_INFO(TAG_AUDIO, AUDIO_HAL, "acdb: custom topologies %u bytes registered\n",
                 (unsigned)bytes);
    } else {
        LOG_WARN(TAG_AUDIO, AUDIO_HAL,
                 "acdb: custom topologies %u bytes failed rc=%d status=%u\n",
                 (unsigned)bytes, (int)rc, (unsigned)status);
    }
    dagu_acdb_note_custom_topos_result(rc == kStreamOk, resultRc);
}

INT32 admErrorRc(INT32 rc, UINT32 status)
{
    if (rc == kStreamAdspError && status != 0u && status < 0xFFFFFF00u) {
        return (INT32)status;
    }
    return rc;
}

/* Opens the playback/capture COPP.  When ACDB policy and profile are valid, tries the ACDB
 * topology + SET_PP_PARAMS_V6 first; any failure closes the ACDB COPP, records one fallback and
 * opens the standard NULL COPP topology 0x10312 instead. */
INT32 openAdmCoppWithAcdbLocked(UINT16 portId, UINT16 mode, UINT16 channels, UINT16 bits,
                                UINT32 rate, BOOL isCapture, UINT32 *outCoppId)
{
    UINT8 pkt[128];
    UINT8 rsp[128];
    DaguAcdbProfileView prof;
    if (dagu_acdb_get_profile(isCapture, &prof) && prof.cal_buf && prof.cal_bytes != 0u &&
        prof.topology_id != 0u) {
        ensureAcdbCustomTopologiesLocked();

        INT32 openRc = kStreamAdspError;
        UINT32 openStatus = 0u;
        UINT16 coppId = 0u;
        BOOL opened = FALSE;
        {
            const UINT32 token = nextToken();
            const UINT32 length = dagu_q6adm_build_open_v5_topo(
                pkt, (UINT32)sizeof pkt, token, portId, mode, channels, bits, rate,
                prof.topology_id);
            if (length == 0u) {
                openRc = kStreamAdspError;
            } else {
                UINTN rspLen = 0u;
                openRc = command(token, pkt, length, DAGU_ADM_CMDRSP_DEVICE_OPEN_V5, &openStatus,
                                 rsp, (UINTN)sizeof rsp, &rspLen);
                if (openRc == kStreamOk) {
                    DaguAprMsg msg = {};
                    DaguAprAdmOpenRsp openRsp = {};
                    replyView(DAGU_ADM_CMDRSP_DEVICE_OPEN_V5, rsp, rspLen, &msg);
                    if (dagu_apr_decode_adm_open_rsp(&msg, &openRsp) != 0 ||
                        openRsp.status != 0u) {
                        openRc = kStreamAdspError;
                        if (openRsp.status != 0u) openStatus = openRsp.status;
                    } else {
                        coppId = openRsp.copp_id;
                        opened = TRUE;
                    }
                }
            }
        }

        if (opened) {
            UINT32 ppStatus = 0u;
            const INT32 ppRc = sendAdmOobCommand(FALSE, coppId, prof.cal_buf, prof.cal_bytes,
                                                 &ppStatus);
            if (ppRc == kStreamOk) {
                LOG_INFO(TAG_AUDIO, AUDIO_HAL,
                         "acdb: %s topo=0x%x params=%u bytes=%u applied\n",
                         isCapture ? "mic" : "speaker", (unsigned)prof.topology_id,
                         (unsigned)prof.param_count, (unsigned)prof.cal_bytes);
                dagu_acdb_note_apply_result(isCapture, TRUE, 0, FALSE);
                if (outCoppId) *outCoppId = coppId;
                return kStreamOk;
            }
            /* SET_PP_PARAMS failed: close the ACDB COPP before falling back. */
            const UINT32 closeToken = nextToken();
            const UINT32 closeLen = dagu_q6adm_build_close_v5(
                pkt, (UINT32)sizeof pkt, closeToken, portId, coppId);
            if (closeLen != 0u) (VOID)commandBasic(closeToken, pkt, closeLen, nullptr);
            openRc = ppRc;
            openStatus = ppStatus;
        }

        const INT32 errRc = admErrorRc(openRc, openStatus);
        LOG_WARN(TAG_AUDIO, AUDIO_HAL,
                 "acdb: %s topo=0x%x apply failed rc=%d status=%u; falling back to null COPP\n",
                 isCapture ? "mic" : "speaker", (unsigned)prof.topology_id, (int)errRc,
                 (unsigned)openStatus);
        dagu_acdb_note_apply_result(isCapture, FALSE, errRc, FALSE);
        /* Fall through to the standard NULL COPP open below. */
    }

    const UINT32 token = nextToken();
    const UINT32 length = dagu_q6adm_build_open_v5(pkt, (UINT32)sizeof pkt, token, portId, mode,
                                                   channels, bits, rate);
    if (length == 0u) return kStreamAdspError;
    UINTN rspLen = 0u;
    INT32 rc = command(token, pkt, length, DAGU_ADM_CMDRSP_DEVICE_OPEN_V5, nullptr, rsp,
                       (UINTN)sizeof rsp, &rspLen);
    if (rc != kStreamOk) return rc;
    DaguAprMsg msg = {};
    DaguAprAdmOpenRsp openRsp = {};
    replyView(DAGU_ADM_CMDRSP_DEVICE_OPEN_V5, rsp, rspLen, &msg);
    if (dagu_apr_decode_adm_open_rsp(&msg, &openRsp) != 0 || openRsp.status != 0u) {
        return kStreamAdspError;
    }
    if (outCoppId) *outCoppId = openRsp.copp_id;
    return kStreamOk;
}

/* ---- TLMM: the four tertiary TDM pads ------------------------------------------------------ */
INT32 setupPins(VOID)
{
    const UINT32 first = kPinTable[0].gpio;
    if (!mapWindow(&gTlmm, qcomTlmmPinBase(QCOM_TLMM_WEST, first), kPinWindowBytes)) {
        LOG_ERROR(TAG_AUDIO, AUDIO_HAL, "stream: TLMM WEST window 0x%llx map failed\n",
                  (unsigned long long)qcomTlmmPinBase(QCOM_TLMM_WEST, first));
        return kStreamPins;
    }
    for (UINT32 i = 0u; i < kPins; ++i) {
        const UINT32 offset = (kPinTable[i].gpio - first) * QCOM_TLMM_STRIDE;
        const UINT32 ctl = qcomTlmmEncodeCtl(kPinTable[i].func, kPinTable[i].pull,
                                             kPinTable[i].drive, true);
        wr32(gTlmm.va, offset, ctl);
        const UINT32 got = rd32(gTlmm.va, offset);
        if (((got ^ ctl) & (QCOM_TLMM_CFG_FUNC_MASK | QCOM_TLMM_CFG_DRV_MASK |
                            QCOM_TLMM_CFG_PULL_MASK)) != 0u) {
            LOG_ERROR(TAG_AUDIO, AUDIO_HAL, "stream: gpio %u readback 0x%x != 0x%x\n",
                      (unsigned)kPinTable[i].gpio, (unsigned)got, (unsigned)ctl);
            return kStreamPins;
        }
    }
    return kStreamOk;
}

/* ---- ring drain ----------------------------------------------------------------------------- */
VOID zeroRingFrames(UINT64 from, UINT32 frames)
{
    if (!gRing || frames == 0u) return;
    UINT32 at = (UINT32)(from % (UINT64)kRingFrames);
    UINT32 left = frames;
    while (left != 0u) {
        UINT32 chunk = kRingFrames - at;
        if (chunk > left) chunk = left;
        memset(gRing + (UINTN)at * kOutChannels, 0, (UINTN)chunk * kOutChannels * 2u);
        at = 0u;
        left -= chunk;
    }
}

/* Copy the next 4ch period out of the ring, permute it into the 4-slot DMA period and queue one
 * WRITE_V2. Returns FALSE only when the packet could not be sent (a fatal transport error). */
BOOL submitPeriod(VOID)
{
    if (!gDmaVa || !gRing || !gControl) return false;

    const UINT32 slot = (UINT32)((gPath.sentFrames / kPeriodFrames) % (UINT64)kSlots);
    UINT8 *dst = gDmaVa + (UINTN)slot * kSlotBytes;
    const UINT64 written = __atomic_load_n(&gControl->out_written, __ATOMIC_ACQUIRE);
    const UINT64 read = gPath.nextFrame;
    const UINT32 taken = dagu_audio_stream_consume_ring_to_tdm4(
        gRing, kRingFrames, read, written, reinterpret_cast<INT16 *>(dst), kPeriodFrames);

    if (taken != 0u) {
        zeroRingFrames(read, taken); /* the next IO context mixes into a clean slot */
        gStatConsumed = __atomic_load_n(&gStatConsumed, __ATOMIC_RELAXED) + (UINT64)taken;
    }
    if (taken < kPeriodFrames) {
        if (halMixing()) {
            __atomic_add_fetch(&gStatUnderruns, 1u, __ATOMIC_RELAXED);
            if (taken == 0u) __atomic_add_fetch(&gStatSilence, 1u, __ATOMIC_RELAXED);
            if (written < read + (UINT64)kPeriodFrames) {
                gControl->out_late = gControl->out_late + 1u;
            }
        }
    }
    cacheClean(dst, (UINTN)kPeriodBytes);

    UINT8 pkt[128];
    const UINT32 token = nextToken();
    const UINT32 length = dagu_q6asm_build_write_v2(
        pkt, (UINT32)sizeof pkt, token, 1u, 1u, gDspAddr + (UINT64)slot * kSlotBytes,
        gPath.memHandle, kPeriodBytes, (UINT32)(gPath.sentFrames / kPeriodFrames) + 1u);
    if (length == 0u) return false;
    if (dagu_audio_link_send_raw(pkt, length, kWriteTimeoutMs) != DaguAudioLinkOk) {
        LOG_ERROR(TAG_AUDIO, AUDIO_HAL, "stream: WRITE_V2 seq=%u not queued\n",
                  (unsigned)(gPath.sentFrames / kPeriodFrames + 1u));
        return false;
    }

    gPath.sentFrames += kPeriodFrames;
    gPath.inflight += 1u;
    gPath.nextFrame = read + (UINT64)kPeriodFrames;
    gStatSent = gStatSent + (UINT64)kPeriodFrames;
    __atomic_add_fetch(&gStatPeriodsSent, 1u, __ATOMIC_RELAXED);
    gControl->out_frames = gPath.sentFrames;
    return true;
}

/* Bounded drift correction: the LPASS audio clock and mach_absolute_time are different crystals,
 * so the in-flight depth slowly walks. Once primed, a walk of more than three periods re-aligns
 * nextFrame to now + the in-flight depth. This is the only place that can repeat/skip a few ms of
 * audio, and it is expected to be a once-in-minutes event. */
VOID syncPlayback(UINT32 doneSession)
{
    if (doneSession < kPrimeDones) return;
    const INT64 lead = (INT64)gPath.nextFrame - (INT64)framesNow();
    if (!gPath.primed) {
        gPath.baseLead = lead;
        gPath.primed = true;
        return;
    }
    const INT64 drift = lead - gPath.baseLead;
    if (drift > (INT64)kDriftLimitFrames || drift < -(INT64)kDriftLimitFrames) {
        const UINT64 target = roundUpFrames(framesNow()) + (UINT64)(kInFlight * kPeriodFrames);
        gPath.nextFrame = target;
        gPath.baseLead = (INT64)target - (INT64)framesNow();
        LOG_WARN(TAG_AUDIO, AUDIO_HAL, "stream: drift %d frames, resync at %llu\n", (int)drift,
                 (unsigned long long)target);
    }
}

VOID servicePath(VOID)
{
    if (!gPath.up) return;
    if (!dagu_audio_link_open()) {
        gPath.error = kStreamLinkError;
        return;
    }
    const UINT32 count = dagu_audio_link_write_done_count();
    const UINT32 freshDone = count - gPath.done;
    if (freshDone != 0u) {
        gPath.done = count;
        const UINT32 retired = (freshDone > gPath.inflight) ? gPath.inflight : freshDone;
        gPath.inflight -= retired;
        __atomic_add_fetch(&gStatPeriodsDone, retired, __ATOMIC_RELAXED);
        gPath.lastDoneMs = nowMs();
        syncPlayback(count - gPath.baseline);
    }

    while (gPath.inflight < kInFlight) {
        if (!submitPeriod()) {
            gPath.error = kStreamLinkError;
            return;
        }
    }

    /* A WRITE_DONE stream that stops for two seconds means the ADSP side is gone; tear the path
     * down rather than spin on a dead session. A later START_OUT brings it back. */
    if (gPath.inflight != 0u && (UINT32)(nowMs() - gPath.lastDoneMs) > kStallMs) {
        LOG_ERROR(TAG_AUDIO, AUDIO_HAL, "stream: no WRITE_DONE for %u ms, stopping\n",
                  (unsigned)kStallMs);
        gPath.error = kStreamStalled;
    }
}

/* ---- open ----------------------------------------------------------------------------------- */
/* Allocates and prepares the persistent DMA buffer once. Called from the service thread only,
 * so it needs no lock; the buffer is never released, only its contents are reset per open. */
BOOL ensureDma(VOID)
{
    if (!gDmaMem) {
        /* Strictly below 4 GiB: `pa | (stream << 32)` is a 36-bit stream address, so the mask
         * must stop at bit 31 or the stream tag would collide with the physical address. */
        gDmaMem = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
            kernel_task,
            (IOOptionBits)(kIODirectionInOut) | (IOOptionBits)kIOMemoryPhysicallyContiguous,
            (IOByteCount)kDmaBytes, 0xFFFFF000ULL);
    }
    if (!gDmaMem) {
        LOG_ERROR(TAG_AUDIO, AUDIO_HAL, "stream: %u-byte DMA buffer unavailable\n",
                  (unsigned)kDmaBytes);
        return false;
    }
    if (!gDmaPrepared) {
        if (gDmaMem->prepare() != kIOReturnSuccess) {
            LOG_ERROR(TAG_AUDIO, AUDIO_HAL, "stream: DMA buffer prepare failed\n");
            return false;
        }
        gDmaPrepared = true;
    }
    IOByteCount segment = 0u;
    gDmaPa = gDmaMem->getPhysicalSegment(0, &segment);
    gDmaVa = static_cast<UINT8 *>(gDmaMem->getBytesNoCopy());
    if (!gDmaVa || gDmaPa == 0u || (gDmaPa + kDmaBytes) > 0x100000000ULL) {
        LOG_ERROR(TAG_AUDIO, AUDIO_HAL, "stream: DMA buffer not usable pa=0x%llx va=%p\n",
                  (unsigned long long)gDmaPa, static_cast<VOID *>(gDmaVa));
        gDmaVa = nullptr;
        return false;
    }
    gDspAddr = gDmaPa | ((UINT64)DAGU_AUDIO_TONE_DSP_STREAM << DAGU_AUDIO_TONE_DSP_SID_SHIFT);
    return true;
}

/* AFE clock 0x204 = 6.144 MHz (48 kHz x 4 slots x 32-bit). On a cold boot the ADSP answers the
 * first SET_PARAM with APR status 22 (ADSP_ENOTREADY) while its AFE scheduler is still coming
 * up, which is what made v16b's very first start fail; retry the command for up to 2.5 s and
 * keep watching gWantOut, so a STOP_OUT during the wait aborts cleanly. */
INT32 setClock(VOID)
{
    UINT8 pkt[128];
    for (UINT32 attempt = 0u; attempt < kClockRetries; ++attempt) {
        if (__atomic_load_n(&gWantOut, __ATOMIC_ACQUIRE) == 0u) return kStreamCancelled;
        if (dagu_audio_link_fatal()) return kStreamLinkError;

        UINT32 status = 0xFFFFFFFFu;
        const UINT32 token = nextToken();
        const UINT32 length = dagu_q6afe_build_clock_set(
            pkt, (UINT32)sizeof pkt, token, DAGU_AUDIO_TONE_CLK_ID, DAGU_AUDIO_TONE_BCLK_HZ, 1u);
        if (length == 0u) return kStreamAdspError;

        const INT32 rc = commandBasic(token, pkt, length, &status);
        if (rc == kStreamOk) {
            if (attempt != 0u) {
                LOG_INFO(TAG_AUDIO, AUDIO_HAL,
                         "stream: CLOCK_SET ready after %u retries (%u ms)\n", (unsigned)attempt,
                         (unsigned)(attempt * kClockRetryMs));
            }
            return kStreamOk;
        }
        /* Only ADSP_ENOTREADY means "ask again": any other status is a real error. */
        if (rc != kStreamAdspError || status != kAdspEnotReady) {
            LOG_WARN(TAG_AUDIO, AUDIO_HAL, "stream: CLOCK_SET rc=%d status=%d\n", (int)rc,
                     (int)status);
            return rc;
        }
        LOG_DEBUG(TAG_AUDIO, AUDIO_HAL, "stream: CLOCK_SET not ready (%u/%u)\n",
                  (unsigned)(attempt + 1u), (unsigned)kClockRetries);
        IOSleep(kClockRetryMs);
    }
    LOG_ERROR(TAG_AUDIO, AUDIO_HAL, "stream: CLOCK_SET still ADSP_ENOTREADY after %u ms\n",
              (unsigned)(kClockRetries * kClockRetryMs));
    return kStreamAdspError;
}

INT32 openPath(VOID)
{
    INT32 rc = kStreamOk;
    UINT8 pkt[128];
    UINT8 rsp[128];

    memset(&gPath, 0, sizeof gPath);
    /* A fresh session owns the ring: the service thread clears it right before calling here.
     * The stop bookkeeping must not survive into the new session. */
    __atomic_store_n(&gStopAskedMs, 0u, __ATOMIC_RELEASE);
    gStatLastStage = kStageControl;

    if (!dagu_audio_link_open()) {
        /* A freshly booted/rebuilt ADSP has not received the custom topologies yet. */
        gAcdbToposSent = false;
        for (UINT32 attempt = 0u; attempt < 3u && !dagu_audio_link_open(); ++attempt) {
            const INT32 bootRc = dagu_audio_boot_and_ping(nullptr);
            if (dagu_audio_link_open()) break;
            if (bootRc == 0) break;
            IOSleep(50u);
        }
        if (!dagu_audio_link_open()) {
            LOG_WARN(TAG_AUDIO, AUDIO_HAL, "stream: APR link is not open\n");
            return kStreamLinkError;
        }
    }

    /* The DMA window is allocated once and kept (see gDmaMem): reuse the same physical pages
     * and only reset their contents for the new session. */
    if (!ensureDma()) {
        rc = kStreamNoMemory;
        goto fail;
    }
    /* Only the playback half is reset: the capture half may belong to a running ASM session 2
     * (CoreAudio can stop the output while the input is still recording), so it must not be
     * touched here. */
    memset(gDmaVa, 0, kOutDmaBytes);
    cacheClean(gDmaVa, kOutDmaBytes);
    gStatLastStage = kStagePins;
    rc = setupPins();
    if (rc != kStreamOk) goto fail;

    gStatLastStage = kStageClock;
    rc = setClock();
    if (rc != kStreamOk) goto fail;

    /* 4 channels, 4 slots, 32-bit slots, 16-bit samples, inverted sync (the stock DT frame). */
    gStatLastStage = kStageTdm;
    {
        DaguAfeTdmCfg tdm;
        dagu_afe_tdm_default(kTdmChannels, DAGU_AFE_TDM_SLOT_MASK_ALL, &tdm);
        tdm.slot_width = DAGU_AUDIO_TONE_SLOT_WIDTH;
        tdm.bit_width = DAGU_AUDIO_TONE_BITS;
        tdm.ctrl_invert_sync_pulse = (UINT16)DAGU_AFE_TDM_SYNC_INVERT;
        const UINT32 token = nextToken();
        const UINT32 length = dagu_q6afe_build_tdm_config(
            pkt, (UINT32)sizeof pkt, token, (UINT16)DAGU_AUDIO_TONE_PORT, &tdm);
        if (length == 0u) {
            rc = kStreamAdspError;
            goto fail;
        }
        rc = commandBasic(token, pkt, length, nullptr);
        if (rc != kStreamOk) goto fail;
    }

    /* Slot mapping byte offsets {0,4,8,12}: 16-bit samples, MSB aligned in each 32-bit slot. */
    gStatLastStage = kStageSlots;
    {
        const UINT16 offsets[kTdmChannels] = {
            0u, (UINT16)DAGU_AFE_TDM_SLOT_BYTES, (UINT16)(2u * DAGU_AFE_TDM_SLOT_BYTES),
            (UINT16)(3u * DAGU_AFE_TDM_SLOT_BYTES)};
        DaguAfeSlotMap map;
        dagu_afe_slot_map_default((UINT16)kTdmChannels, (UINT16)DAGU_AUDIO_TONE_BITS, offsets,
                                  &map);
        const UINT32 token = nextToken();
        const UINT32 length = dagu_q6afe_build_slot_mapping(
            pkt, (UINT32)sizeof pkt, token, (UINT16)DAGU_AUDIO_TONE_PORT, &map);
        if (length == 0u) {
            rc = kStreamAdspError;
            goto fail;
        }
        rc = commandBasic(token, pkt, length, nullptr);
        if (rc != kStreamOk) goto fail;
    }

    /* DEVICE_START: BCLK/WS are live from here, so the amplifiers may lock their PLL. */
    gStatLastStage = kStageStart;
    {
        const UINT32 token = nextToken();
        const UINT32 length = dagu_q6afe_build_device_start(
            pkt, (UINT32)sizeof pkt, token, (UINT16)DAGU_AUDIO_TONE_PORT, 1u);
        if (length == 0u) {
            rc = kStreamAdspError;
            goto fail;
        }
        rc = commandBasic(token, pkt, length, nullptr);
        if (rc != kStreamOk) goto fail;
        gPath.afeStarted = true;
    }

    /* 4 x CS35L41: slots BR=0, BL=1, TL=2, TR=3; the hardware stays at the safe fixed -6 dB and
     * the CoreAudio HAL's -36..0 dB slider does the fine gain in software. */
    gStatLastStage = kStageAmp;
    {
        const UINT8 slots[kTdmChannels] = {0u, 1u, 2u, 3u};
        const INT32 ampRc = dagu_audio_amp_power_up(0xFu, slots, -6, true, nullptr);
        if (ampRc != 0) {
            LOG_ERROR(TAG_AUDIO, AUDIO_HAL, "stream: amplifier power-up rc=%d\n", (int)ampRc);
            /* Some chips may have reached GLOBAL_EN before the failure: silence them all. */
            (VOID)dagu_audio_amp_power_down(0xFu);
            rc = kStreamAmpFailed;
            goto fail;
        }
        gPath.ampUp = true;
    }

    /* ADM: playback COPP on the TDM endpoint (ACDB topology when valid, NULL COPP fallback). */
    gStatLastStage = kStageAdmOpen;
    {
        UINT32 coppId = 0u;
        rc = openAdmCoppWithAcdbLocked(
            (UINT16)DAGU_AUDIO_TONE_PORT, (UINT16)DAGU_ADM_COPP_OPEN_RX,
            (UINT16)kTdmChannels, (UINT16)DAGU_AUDIO_TONE_BITS, DAGU_AUDIO_TONE_SAMPLE_RATE,
            FALSE, &coppId);
        if (rc != kStreamOk) goto fail;
        gPath.coppId = coppId;
        gPath.admOpened = true;
    }

    /* ASM session 1 / stream 1, 16-bit. */
    gStatLastStage = kStageAsmOpen;
    {
        const UINT32 token = nextToken();
        const UINT32 length = dagu_q6asm_build_open_write_v3(
            pkt, (UINT32)sizeof pkt, token, 1u, 1u, (UINT16)DAGU_AUDIO_TONE_BITS);
        if (length == 0u) {
            rc = kStreamAdspError;
            goto fail;
        }
        rc = commandBasic(token, pkt, length, nullptr);
        if (rc != kStreamOk) goto fail;
        gPath.asmOpened = true;
    }

    gStatLastStage = kStageMemMap;
    {
        const UINT32 token = nextToken();
        const UINT32 length = dagu_q6asm_build_mem_map(pkt, (UINT32)sizeof pkt, token,
                                                       gDspAddr, kOutDmaBytes);
        if (length == 0u) {
            rc = kStreamAdspError;
            goto fail;
        }
        UINTN rspLen = 0u;
        rc = command(token, pkt, length, DAGU_ASM_CMDRSP_SHARED_MEM_MAP, nullptr, rsp,
                     (UINTN)sizeof rsp, &rspLen);
        if (rc != kStreamOk) goto fail;
        DaguAprMsg msg = {};
        DaguAprAsmMapRsp mapRsp = {};
        replyView(DAGU_ASM_CMDRSP_SHARED_MEM_MAP, rsp, rspLen, &msg);
        if (dagu_apr_decode_asm_map_rsp(&msg, &mapRsp) != 0 || mapRsp.mem_map_handle == 0u) {
            rc = kStreamNoDma;
            goto fail;
        }
        gPath.memHandle = mapRsp.mem_map_handle;
        gPath.memMapped = true;
    }

    gStatLastStage = kStageFormat;
    {
        const UINT32 token = nextToken();
        const UINT32 length = dagu_q6asm_build_media_fmt_pcm_v2(
            pkt, (UINT32)sizeof pkt, token, 1u, 1u, (UINT16)kTdmChannels,
            (UINT16)DAGU_AUDIO_TONE_BITS, DAGU_AUDIO_TONE_SAMPLE_RATE);
        if (length == 0u) {
            rc = kStreamAdspError;
            goto fail;
        }
        rc = commandBasic(token, pkt, length, nullptr);
        if (rc != kStreamOk) goto fail;
    }

    gStatLastStage = kStageMap;
    {
        const UINT32 token = nextToken();
        const UINT32 length = dagu_q6adm_build_matrix_map_v5(
            pkt, (UINT32)sizeof pkt, token, DAGU_ADM_MATRIX_AUDIO_RX, 1u, (UINT16)gPath.coppId);
        if (length == 0u) {
            rc = kStreamAdspError;
            goto fail;
        }
        rc = commandBasic(token, pkt, length, nullptr);
        if (rc != kStreamOk) goto fail;
    }

    gStatLastStage = kStageRun;
    {
        const UINT32 token = nextToken();
        const UINT32 length = dagu_q6asm_build_run_v2(pkt, (UINT32)sizeof pkt, token, 1u, 1u);
        if (length == 0u) {
            rc = kStreamAdspError;
            goto fail;
        }
        rc = commandBasic(token, pkt, length, nullptr);
        if (rc != kStreamOk) goto fail;
    }

    /* Stream state. The read position is the shared frames-since-anchor clock, rounded up to a
     * period boundary, so the ring offset matches the HAL's `t % 65536` exactly. */
    gPath.baseline = dagu_audio_link_write_done_count();
    gPath.done = gPath.baseline; /* absolute, wrap-safe with the link counter */
    gPath.inflight = 0u;
    gPath.sentFrames = 0u;
    gPath.nextFrame = roundUpFrames(framesNow());
    gPath.baseLead = 0;
    gPath.primed = false;
    gPath.lastDoneMs = nowMs();
    gPath.error = kStreamOk;
    gPath.up = true;
    gStatLastStage = kStageStream;

    __atomic_or_fetch(&gControl->state, DAGU_AUDIO_STATE_OUT_RUNNING, __ATOMIC_ACQ_REL);
    __atomic_store_n(&gActiveOut, 1u, __ATOMIC_RELEASE);

    for (UINT32 i = 0u; i < kInFlight; ++i) {
        if (!submitPeriod()) {
            gPath.error = kStreamLinkError;
            break;
        }
    }
    if (gPath.error != kStreamOk) goto fail;

    gStatLastRc = kStreamOk;
    LOG_INFO(TAG_AUDIO, AUDIO_HAL, "stream: playing 2ch->4ch pa=0x%llx copp=0x%x mem=0x%x\n",
             (unsigned long long)gDspAddr, (unsigned)gPath.coppId,
             (unsigned)gPath.memHandle);
    return kStreamOk;

fail:
    gStatLastRc = rc;
    return rc;
}

/* ---- close ---------------------------------------------------------------------------------- */
VOID closePath(BOOL graceful)
{
    /* Never unmap buffers Q6ASM still owns: a graceful stop waits for the whole session (so
     * the last period is not truncated into a click), and even a hard stop gives the in-flight
     * periods 60 ms to retire before ASM CLOSE / MEM_UNMAP go out. A FATAL ADSP will not
     * acknowledge anything anyway, so there is nothing to wait for then. */
    if (gPath.up && gPath.sentFrames != 0u) {
        const UINT32 queued = (UINT32)(gPath.sentFrames / kPeriodFrames);
        if (graceful) {
            (VOID)waitDrain(queued, kDrainMs);
        } else if (gPath.asmOpened && gPath.inflight != 0u && !dagu_audio_link_fatal()) {
            (VOID)waitDrain(queued, kForceDrainMs);
        }
    }

    __atomic_store_n(&gActiveOut, 0u, __ATOMIC_RELEASE);
    if (gControl) {
        __atomic_and_fetch(&gControl->state, ~DAGU_AUDIO_STATE_OUT_RUNNING, __ATOMIC_ACQ_REL);
    }
    gStatLastStage = kStageTeardown;

    /* Reverse of setup: amplifier first (silent), then ASM/MEM/ADM, then the port and clock. */
    if (gPath.ampUp) {
        (VOID)dagu_audio_amp_power_down(0xFu);
        gPath.ampUp = false;
    }
    const BOOL dspOpen =
        gPath.asmOpened || gPath.memMapped || gPath.admOpened || gPath.afeStarted;
    if (dspOpen) {
        UINT8 pkt[128];
        if (gPath.asmOpened) {
            const UINT32 token = nextToken();
            const UINT32 length =
                dagu_q6asm_build_close(pkt, (UINT32)sizeof pkt, token, 1u, 1u);
            if (length != 0u) (VOID)commandBasic(token, pkt, length, nullptr);
            gPath.asmOpened = false;
        }
        if (gPath.memMapped) {
            const UINT32 token = nextToken();
            const UINT32 length =
                dagu_q6asm_build_mem_unmap(pkt, (UINT32)sizeof pkt, token, gPath.memHandle);
            if (length != 0u) (VOID)commandBasic(token, pkt, length, nullptr);
            gPath.memMapped = false;
        }
        if (gPath.admOpened) {
            const UINT32 token = nextToken();
            const UINT32 length = dagu_q6adm_build_close_v5(
                pkt, (UINT32)sizeof pkt, token, (UINT16)DAGU_AUDIO_TONE_PORT,
                (UINT16)gPath.coppId);
            if (length != 0u) (VOID)commandBasic(token, pkt, length, nullptr);
            gPath.admOpened = false;
        }
        if (gPath.afeStarted) {
            const UINT32 stopToken = nextToken();
            const UINT32 stopLength = dagu_q6afe_build_device_start(
                pkt, (UINT32)sizeof pkt, stopToken, (UINT16)DAGU_AUDIO_TONE_PORT, 0u);
            if (stopLength != 0u) (VOID)commandBasic(stopToken, pkt, stopLength, nullptr);

            const UINT32 clkToken = nextToken();
            const UINT32 clkLength = dagu_q6afe_build_clock_set(
                pkt, (UINT32)sizeof pkt, clkToken, DAGU_AUDIO_TONE_CLK_ID, 0u, 0u);
            if (clkLength != 0u) (VOID)commandBasic(clkToken, pkt, clkLength, nullptr);
            gPath.afeStarted = false;
        }
    } else {
        gPath.asmOpened = false;
        gPath.memMapped = false;
        gPath.admOpened = false;
        gPath.afeStarted = false;
    }

    unmapWindow(&gTlmm);
    /* The DMA buffer and the dspAddr stay allocated on purpose (see gDmaMem): the next
     * openPath() reuses the same pages, so the ADSP never holds a freed address. */
    gPath.memHandle = 0u;
    gPath.coppId = 0u;
    gPath.up = false;
    gPath.inflight = 0u;
    gPath.sentFrames = 0u;
    gPath.primed = false;
    gPath.afeStarted = false;
    gPath.admOpened = false;
    gPath.asmOpened = false;
    gPath.memMapped = false;
    gPath.ampUp = false;
    __atomic_store_n(&gStopAskedMs, 0u, __ATOMIC_RELEASE);
}

/* ---- capture ring and ASM session 2 --------------------------------------------------------- */

/* Bounded capture drift correction, the input twin of syncPlayback(): the LPASS capture clock and
 * mach_absolute_time are different crystals, so the distance between the frame being written and
 * "now" slowly walks. Once the first 2 x in-flight periods have established the baseline, a walk
 * of more than three periods moves the write cursor by exactly that drift, so a long recording can
 * never slide a whole ring behind the HAL's read position. */
VOID syncCapture(VOID)
{
    const INT64 gap = (INT64)framesNow() - (INT64)gCap.pos;
    if (gCap.done < kCapPrimeDones) return;
    if (!gCap.primed) {
        gCap.baseGap = gap;
        gCap.primed = true;
        return;
    }
    const INT64 drift = gap - gCap.baseGap;
    if (drift > (INT64)kDriftLimitFrames || drift < -(INT64)kDriftLimitFrames) {
        const INT64 next = (INT64)gCap.pos + drift;
        gCap.pos = (next > 0) ? (UINT64)next : 0u;
        __atomic_add_fetch(&gStatInResyncs, 1u, __ATOMIC_RELAXED);
        LOG_WARN(TAG_AUDIO, AUDIO_HAL, "stream: capture drift %d frames, resync at %llu\n",
                 (int)drift, (unsigned long long)gCap.pos);
    }
}

/* Running capture peak: the HAL's level meter wants the loudest sample of the whole recording, so
 * the counter only ever moves up. abs(-32768) is evaluated in INT32, so it cannot overflow. */
VOID noteCapturePeak(const INT16 *pcm, UINT32 count)
{
    INT32 peak = 0;
    for (UINT32 i = 0u; i < count; ++i) {
        const INT32 v = (pcm[i] < 0) ? -(INT32)pcm[i] : (INT32)pcm[i];
        if (v > peak) peak = v;
    }
    if (peak > 0x7FFF) peak = 0x7FFF;
    if (peak > __atomic_load_n(&gStatInPeak, __ATOMIC_RELAXED)) {
        __atomic_store_n(&gStatInPeak, peak, __ATOMIC_RELAXED);
    }
}

/* Queue one READ_V2 for the next 1920-byte (480 frames x 2 ch x 2 B) slot of the capture half. The slot is cleaned+invalidated
 * first: the ADSP is about to DMA into it, so any line the CPU still owns dirty must reach memory
 * now, or the DSP's writes would be lost to a later write-back. */
BOOL submitCapturePeriod(VOID)
{
    if (!gCap.up || !gDmaVa || !gInRing || !gControl || gCap.memHandle == 0u) return false;

    const UINT32 slot = gCap.nextSlot % kCapSlots;
    const UINT32 offset = slot * kCapPeriodBytes;
    cacheCleanInvalidate(gDmaVa + kCapDmaOff + offset, kCapPeriodBytes);

    UINT8 pkt[128];
    const UINT32 token = nextToken();
    const UINT32 length = dagu_q6asm_build_read_v2(
        pkt, (UINT32)sizeof pkt, token, (UINT8)DAGU_AUDIO_MIC_SESSION,
        (UINT8)DAGU_AUDIO_MIC_STREAM, gDspAddr + kCapDmaOff + (UINT64)offset, gCap.memHandle,
        kCapPeriodBytes, gCap.nextSlot + 1u);
    if (length == 0u) return false;
    if (dagu_audio_link_send_raw(pkt, length, kWriteTimeoutMs) != DaguAudioLinkOk) {
        LOG_WARN(TAG_AUDIO, AUDIO_HAL, "stream: capture READ_V2 seq=%u not queued\n",
                 (unsigned)(gCap.nextSlot + 1u));
        return false;
    }
    gCap.inflight += 1u;
    gCap.nextSlot += 1u;
    return true;
}

/* Drains every READ_DONE_V2 event, publishes each completed 2ch period into the input ring and
 * refills the in-flight depth. Runs from streamThread only, next to servicePath(), with the same
 * single owner rule for the capture state. */
VOID serviceCapturePath(VOID)
{
    if (!gCap.up) return;
    if (!gControl || !gInRing) {
        gCap.error = kStreamNoMemory;
        return;
    }
    if (!dagu_audio_link_open()) {
        gCap.error = kStreamLinkError;
        return;
    }

    DaguAudioReadDoneEvent ev = {};
    while (dagu_audio_link_pop_read_done(&ev)) {
        if (gCap.inflight != 0u) gCap.inflight -= 1u;
        gCap.done += 1u;
        __atomic_add_fetch(&gStatInPeriodsDone, 1u, __ATOMIC_RELAXED);
        gCap.lastDoneMs = nowMs();

        if (ev.status != 0u) {
            gCap.errors += 1u;
            LOG_WARN(TAG_AUDIO, AUDIO_HAL, "stream: capture READ_DONE seq=%u status=%u\n",
                     (unsigned)ev.seq_id, (unsigned)ev.status);
            /* A periodic read that keeps failing is a dead capture session: stop feeding it, so
             * the next START_IN reopens instead of spinning on error events. */
            if (gCap.errors >= kCapErrorLimit) {
                gCap.error = kStreamStalled;
                return;
            }
            continue;
        }
        gCap.errors = 0u;

        /* The event names the buffer the DSP filled: it must be inside the capture half, and the
         * period plus its offset must still fit. Anything else is a stale event from an earlier
         * session (or from `audio.mic`), and is dropped rather than read out of bounds. */
        const UINT64 evAddr = ((UINT64)ev.buf_addr_msw << 32) | (UINT64)ev.buf_addr_lsw;
        const UINT64 base = gDspAddr + kCapDmaOff;
        const UINT64 delta = (evAddr >= base) ? (evAddr - base) : ~(UINT64)0;
        /* total_size is bytes of interleaved 2ch PCM: 1920 B = 480 frames, so divide by the
         * frame size (2 ch x 2 B), not by 2. */
        UINT32 frames = kPeriodFrames;
        if (ev.total_size >= 2u && ev.total_size <= kCapPeriodBytes) {
            frames = (UINT32)ev.total_size / (2u * kInChannels);
            if (frames == 0u) frames = kPeriodFrames;
        }
        const UINT32 copyBytes = frames * kInChannels * 2u;
        const UINT64 offset = (delta <= (UINT64)kCapDmaBytes) ? delta + (UINT64)ev.offset
                                                              : ~(UINT64)0;
        if (offset > (UINT64)kCapDmaBytes ||
            (offset + (UINT64)copyBytes) > (UINT64)kCapDmaBytes) {
            LOG_WARN(TAG_AUDIO, AUDIO_HAL,
                     "stream: capture READ_DONE addr=0x%llx off=%u out of range\n",
                     (unsigned long long)evAddr, (unsigned)ev.offset);
            continue;
        }

        const UINT32 off = (UINT32)offset;
        cacheInvalidate(gDmaVa + kCapDmaOff + off, copyBytes);
        const INT16 *pcm = reinterpret_cast<const INT16 *>(gDmaVa + kCapDmaOff + off);

        /* Align the cursor with the shared clock first, exactly like the reference board: a
         * resync between periods then never leaves the cursor and the just-written frame out of
         * step. */
        syncCapture();
        dagu_audio_stream_produce_stereo_to_ring(gInRing, kRingFrames, gCap.pos, pcm, frames);
        noteCapturePeak(pcm, frames * kInChannels);
        gCap.pos += (UINT64)frames;
        __atomic_store_n(&gControl->in_written, gCap.pos, __ATOMIC_RELEASE);
        gControl->in_frames = (UINT64)gCap.done * (UINT64)kPeriodFrames;
    }

    while (gCap.inflight < kCapInFlight) {
        if (!submitCapturePeriod()) {
            gCap.error = kStreamLinkError;
            return;
        }
    }

    /* A read stream that stops answering for two seconds means the ADSP side is gone: stop the
     * capture and let a later START_IN reopen it. */
    if (gCap.inflight != 0u && (UINT32)(nowMs() - gCap.lastDoneMs) > kStallMs) {
        LOG_ERROR(TAG_AUDIO, AUDIO_HAL, "stream: no READ_DONE for %u ms, stopping capture\n",
                  (unsigned)kStallMs);
        gCap.error = kStreamStalled;
    }
}

/* Closes ASM session 2 in reverse order and hands the microphones back. Deliberately immediate: unlike
 * playback there is no 5 s keep-alive, because `audio.mic` owns the same TX macro and must be able
 * to run the moment CoreAudio stops recording. Only the in-flight reads get a bounded 60 ms retire
 * window (the same hard-stop window playback uses), so ASM never closes with a live read. */
VOID closeCapturePath(VOID)
{
    const BOOL wasUp = gCap.up;

    if (wasUp && gCap.inflight != 0u && !dagu_audio_link_fatal()) {
        const UINT32 start = nowMs();
        while (gCap.inflight != 0u && (UINT32)(nowMs() - start) < kForceDrainMs) {
            DaguAudioReadDoneEvent ev = {};
            while (dagu_audio_link_pop_read_done(&ev)) {
                if (gCap.inflight != 0u) gCap.inflight -= 1u;
            }
            if (gCap.inflight == 0u) break;
            (VOID)dagu_audio_link_pump();
            IOSleep(1u);
        }
    }

    if (wasUp) gStatInLastStage = kStageInTeardown;

    /* Reverse of setup: ASM first (stops the reads), then the mapping, the COPP and the port. The
     * Bolero/WCD mic state stays configured: it belongs to DaguAudioMic and is idempotent there. */
    if (gCap.asmOpened || gCap.memMapped || gCap.admOpened || gCap.afeStarted) {
        UINT8 pkt[128];
        if (gCap.asmOpened) {
            const UINT32 token = nextToken();
            const UINT32 length =
                dagu_q6asm_build_close(pkt, (UINT32)sizeof pkt, token, 2u, 1u);
            if (length != 0u) (VOID)commandBasic(token, pkt, length, nullptr);
            gCap.asmOpened = false;
        }
        if (gCap.memMapped) {
            const UINT32 token = nextToken();
            const UINT32 length =
                dagu_q6asm_build_mem_unmap(pkt, (UINT32)sizeof pkt, token, gCap.memHandle);
            if (length != 0u) (VOID)commandBasic(token, pkt, length, nullptr);
            gCap.memMapped = false;
        }
        if (gCap.admOpened) {
            const UINT32 token = nextToken();
            const UINT32 length = dagu_q6adm_build_close_v5(
                pkt, (UINT32)sizeof pkt, token, (UINT16)DAGU_AUDIO_MIC_PORT,
                (UINT16)gCap.coppId);
            if (length != 0u) (VOID)commandBasic(token, pkt, length, nullptr);
            gCap.admOpened = false;
        }
        if (gCap.afeStarted) {
            const UINT32 token = nextToken();
            const UINT32 length = dagu_q6afe_build_device_start(
                pkt, (UINT32)sizeof pkt, token, (UINT16)DAGU_AUDIO_MIC_PORT, 0u);
            if (length != 0u) (VOID)commandBasic(token, pkt, length, nullptr);
            gCap.afeStarted = false;
        }
    }
    (VOID)dagu_audio_link_drain_read_done();

    /* Publish "not capturing" only after ASM/COPP/port are down: DaguAudioMic uses this to decide
     * whether it may borrow the microphones, and it must not start while the ADSP is still tearing the
     * session down. */
    __atomic_store_n(&gActiveIn, 0u, __ATOMIC_RELEASE);
    if (gControl) {
        __atomic_and_fetch(&gControl->state, ~DAGU_AUDIO_STATE_IN_RUNNING, __ATOMIC_ACQ_REL);
    }

    gCap.memHandle = 0u;
    gCap.coppId = 0u;
    gCap.inflight = 0u;
    gCap.errors = 0u;
    gCap.nextSlot = 0u;
    gCap.done = 0u;
    gCap.pos = 0u;
    gCap.baseGap = 0;
    gCap.primed = false;
    gCap.up = false;
    gCap.afeStarted = false;
    gCap.admOpened = false;
    gCap.asmOpened = false;
    gCap.memMapped = false;
    gCap.error = kStreamOk;
}

/* Opens ASM session 2 for the native 2ch dual-mic pair: Q6AFE CODEC_DMA_CONFIG + DEVICE_START
 * on TX_CODEC_DMA_TX_3 -> ADM LIVE_REC COPP -> ASM session 2 (open read, map the upper 32 KiB
 * half, PCM encoder config, matrix map, run) -> four READ_V2 in flight. The capture half of the
 * DMA window is cleared and cleaned as one block before the ADSP is told where it is; the shared
 * input ring is cleared too, so a new START_IN never exposes stale audio from a previous session. */
INT32 openCapturePath(VOID)
{
    INT32 rc = kStreamOk;
    UINT8 pkt[128];
    UINT8 rsp[128];

    memset(&gCap, 0, sizeof gCap);
    gStatInLastStage = kStageInControl;

    /* 1. HAL capture is always the native dual-mic pair, independent of any `audio.mic` /
     * `audio.cap` console selection: ch0 = Top/AMIC5 (WCD ADC4, DEC0), ch1 = Main/AMIC1
     * (WCD ADC1, DEC1), +18.0 dB analog (default code 12, tunable 0..20) + 0 dB digital. Never
     * inherit hw.dmic_idx. */
    gStatInLastStage = kStageInDmic;
    {
        const INT32 micRc = dagu_audio_mic_hw_setup_dual();
        if (micRc != 0) {
            LOG_WARN(TAG_AUDIO, AUDIO_HAL, "stream: dual mic setup rc=%d\n", (int)micRc);
            rc = kStreamAdspError;
            goto fail;
        }
    }

    /* 2. The persistent buffer already exists for playback; only the capture half is reset. */
    gStatInLastStage = kStageInDma;
    if (!ensureDma()) {
        rc = kStreamNoMemory;
        goto fail;
    }
    memset(gDmaVa + kCapDmaOff, 0, kCapDmaBytes);
    cacheCleanInvalidate(gDmaVa + kCapDmaOff, kCapDmaBytes);

    /* 3. CODEC_DMA_CONFIG: 48 kHz / 16 bit / 2 channels, DEC0+DEC1 selected (mask 0x03).
     * Playback's CLOCK_SET has normally warmed the AFE already, but a cold ADSP can still answer
     * the first capture command with ADSP_ENOTREADY, so the status-22 retry is kept (shorter than
     * the playback one, because stalling this thread also stalls playback). */
    gStatInLastStage = kStageInCdcCfg;
    {
        INT32 cfgRc = kStreamOk;
        for (UINT32 attempt = 0u; attempt < kCapClockRetries; ++attempt) {
            if (__atomic_load_n(&gWantIn, __ATOMIC_ACQUIRE) == 0u) {
                cfgRc = kStreamCancelled;
                break;
            }
            UINT32 status = 0xFFFFFFFFu;
            const UINT32 token = nextToken();
            const UINT32 length = dagu_q6afe_build_cdc_dma_cfg(
                pkt, (UINT32)sizeof pkt, token, (UINT16)DAGU_AUDIO_MIC_PORT, kSampleRate,
                (UINT16)DAGU_AUDIO_MIC_BITS, (UINT16)kInChannels,
                (UINT16)kCapActiveChannelMask);
            if (length == 0u) {
                cfgRc = kStreamAdspError;
                break;
            }
            cfgRc = commandBasic(token, pkt, length, &status);
            if (cfgRc == kStreamOk) break;
            if (cfgRc != kStreamAdspError || status != kAdspEnotReady) break;
            IOSleep(kClockRetryMs);
        }
        if (cfgRc != kStreamOk) {
            rc = cfgRc;
            goto fail;
        }
    }

    /* 4. DEVICE_START: the codec-DMA port starts moving frames into the COPP. */
    gStatInLastStage = kStageInStart;
    {
        const UINT32 token = nextToken();
        const UINT32 length = dagu_q6afe_build_device_start(
            pkt, (UINT32)sizeof pkt, token, (UINT16)DAGU_AUDIO_MIC_PORT, 1u);
        if (length == 0u) {
            rc = kStreamAdspError;
            goto fail;
        }
        rc = commandBasic(token, pkt, length, nullptr);
        if (rc != kStreamOk) goto fail;
        gCap.afeStarted = true;
    }

    /* 5. ADM: LIVE_REC COPP on the capture port, 2ch 16-bit at 48 kHz (channel map FL/FR).
     * ACDB mic calibration is used when valid; any failure falls back to NULL COPP 0x10312. */
    gStatInLastStage = kStageInAdmOpen;
    {
        UINT32 coppId = 0u;
        rc = openAdmCoppWithAcdbLocked(
            (UINT16)DAGU_AUDIO_MIC_PORT, (UINT16)DAGU_ADM_COPP_OPEN_TX_LIVE,
            (UINT16)kInChannels, (UINT16)DAGU_AUDIO_MIC_BITS, kSampleRate, TRUE, &coppId);
        if (rc != kStreamOk) goto fail;
        gCap.coppId = coppId;
        gCap.admOpened = true;
    }

    /* 6. ASM session 2 / stream 1, 16-bit read (the capture session). */
    gStatInLastStage = kStageInAsmOpen;
    {
        const UINT32 token = nextToken();
        const UINT32 length = dagu_q6asm_build_open_read_v3(
            pkt, (UINT32)sizeof pkt, token, (UINT8)DAGU_AUDIO_MIC_SESSION,
            (UINT8)DAGU_AUDIO_MIC_STREAM, (UINT16)DAGU_AUDIO_MIC_BITS);
        if (length == 0u) {
            rc = kStreamAdspError;
            goto fail;
        }
        rc = commandBasic(token, pkt, length, nullptr);
        if (rc != kStreamOk) goto fail;
        gCap.asmOpened = true;
    }

    /* 7. MEM_MAP the capture half only: `gDspAddr + kCapDmaOff`, 32 KiB. */
    gStatInLastStage = kStageInMemMap;
    {
        const UINT32 token = nextToken();
        const UINT32 length = dagu_q6asm_build_mem_map(pkt, (UINT32)sizeof pkt, token,
                                                       gDspAddr + kCapDmaOff, kCapDmaBytes);
        if (length == 0u) {
            rc = kStreamAdspError;
            goto fail;
        }
        UINTN rspLen = 0u;
        rc = command(token, pkt, length, DAGU_ASM_CMDRSP_SHARED_MEM_MAP, nullptr, rsp,
                     (UINTN)sizeof rsp, &rspLen);
        if (rc != kStreamOk) goto fail;
        DaguAprMsg msg = {};
        DaguAprAsmMapRsp mapRsp = {};
        replyView(DAGU_ASM_CMDRSP_SHARED_MEM_MAP, rsp, rspLen, &msg);
        if (dagu_apr_decode_asm_map_rsp(&msg, &mapRsp) != 0 || mapRsp.mem_map_handle == 0u) {
            rc = kStreamNoDma;
            goto fail;
        }
        gCap.memHandle = mapRsp.mem_map_handle;
        gCap.memMapped = true;
    }

    /* 8. ENC_CFG_PCM_V2: the 2ch / 16-bit / 48 kHz format the compressor side of ASM expects
     * (480 frames x 2 ch x 2 B = 1920 B per period). */
    gStatInLastStage = kStageInFormat;
    {
        const UINT32 token = nextToken();
        const UINT32 length = dagu_q6asm_build_enc_cfg_pcm_v2(
            pkt, (UINT32)sizeof pkt, token, (UINT8)DAGU_AUDIO_MIC_SESSION,
            (UINT8)DAGU_AUDIO_MIC_STREAM, (UINT16)kInChannels, (UINT16)DAGU_AUDIO_MIC_BITS,
            kSampleRate);
        if (length == 0u) {
            rc = kStreamAdspError;
            goto fail;
        }
        rc = commandBasic(token, pkt, length, nullptr);
        if (rc != kStreamOk) goto fail;
    }

    /* 9. MATRIX_MAP_V5: session 2 -> the capture COPP on the TX matrix. */
    gStatInLastStage = kStageInMatrix;
    {
        const UINT32 token = nextToken();
        const UINT32 length = dagu_q6adm_build_matrix_map_v5(
            pkt, (UINT32)sizeof pkt, token, DAGU_ADM_MATRIX_AUDIO_TX,
            (UINT16)DAGU_AUDIO_MIC_SESSION, (UINT16)gCap.coppId);
        if (length == 0u) {
            rc = kStreamAdspError;
            goto fail;
        }
        rc = commandBasic(token, pkt, length, nullptr);
        if (rc != kStreamOk) goto fail;
    }

    /* 10. RUN_V2: from here the ADSP starts filling the mapped slots after each READ_V2. */
    gStatInLastStage = kStageInRun;
    {
        const UINT32 token = nextToken();
        const UINT32 length = dagu_q6asm_build_run_v2(
            pkt, (UINT32)sizeof pkt, token, (UINT8)DAGU_AUDIO_MIC_SESSION,
            (UINT8)DAGU_AUDIO_MIC_STREAM);
        if (length == 0u) {
            rc = kStreamAdspError;
            goto fail;
        }
        rc = commandBasic(token, pkt, length, nullptr);
        if (rc != kStreamOk) goto fail;
    }

    /* 11. Publish the cursor on the same frames-since-anchor clock playback uses, then prime the
     * first four reads. Events left over from a previous session (or from `audio.mic`) are
     * dropped first, so an old READ_DONE can never be mistaken for this session's first period.
     * The shared 2ch input ring is zeroed here too: without it the HAL's first ~100 ms of a new
     * recording would read the previous session's samples at the just-published cursor. First
     * retract the published cursor to 0 with a release store, clear the ring, then publish the
     * new gCap.pos: a HAL reader can never pair a fresh cursor with the old ring contents. */
    dagu_audio_link_drain_read_done();
    __atomic_store_n(&gControl->in_written, 0u, __ATOMIC_RELEASE);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    if (gInRing) memset(gInRing, 0, kInRingBytes);
    gCap.pos = framesNow();
    __atomic_store_n(&gControl->in_written, gCap.pos, __ATOMIC_RELEASE);
    gControl->in_frames = 0u;
    gCap.done = 0u;
    gCap.inflight = 0u;
    gCap.errors = 0u;
    gCap.nextSlot = 0u;
    gCap.primed = false;
    gCap.lastDoneMs = nowMs();
    gCap.up = true;
    gCap.error = kStreamOk;
    __atomic_or_fetch(&gControl->state, DAGU_AUDIO_STATE_IN_RUNNING, __ATOMIC_ACQ_REL);
    __atomic_store_n(&gActiveIn, 1u, __ATOMIC_RELEASE);
    gStatInLastStage = kStageInStream;
    for (UINT32 i = 0u; i < kCapInFlight; ++i) {
        if (!submitCapturePeriod()) {
            rc = kStreamLinkError;
            goto fail;
        }
    }

    gStatInLastRc = kStreamOk;
    LOG_INFO(TAG_AUDIO, AUDIO_HAL,
             "stream: capturing 2ch dual mic (ch0=Top/AMIC5 ch1=Main/AMIC1) pa=0x%llx "
             "copp=0x%x mem=0x%x period=%uB\n",
             (unsigned long long)(gDspAddr + kCapDmaOff), (unsigned)gCap.coppId,
             (unsigned)gCap.memHandle, (unsigned)kCapPeriodBytes);
    return kStreamOk;

fail:
    gStatInLastRc = rc;
    closeCapturePath();
    return rc;
}

/* ---- background thread ---------------------------------------------------------------------- */
VOID streamThread(VOID *context, wait_result_t waitResult)
{
    (VOID)context;
    (VOID)waitResult;
    for (;;) {
        const UINT32 want = __atomic_load_n(&gWantOut, __ATOMIC_ACQUIRE);
        const UINT32 wantIn = __atomic_load_n(&gWantIn, __ATOMIC_ACQUIRE);
        if (want != 0u) {
            /* A live request cancels any keep-alive window: the path is still up, so the new
             * session continues on the same AFE/ADM/ASM/amp/DMA state without a reopen. */
            __atomic_store_n(&gStopAskedMs, 0u, __ATOMIC_RELEASE);
            if (!gPath.up) {
                /* Clear the ring here, not in dagu_audio_stream_request(): at 500 Hz the ring
                 * still belongs to the period loop during a keep-alive, and a memset from the
                 * externalMethod thread would race it. */
                if (gRing) memset(gRing, 0, kRingBytes);

                const INT32 rc = openPath();
                /* No caller waits for this open any more (START_OUT returned to audiomxd
                 * immediately), so a failure is recorded here and the request is cleared. */
                if (rc != kStreamOk) {
                    if (rc == kStreamCancelled) {
                        LOG_DEBUG(TAG_AUDIO, AUDIO_HAL,
                                  "stream: start cancelled by STOP_OUT at stage=%d\n",
                                  (int)gStatLastStage);
                    } else {
                        LOG_WARN(TAG_AUDIO, AUDIO_HAL, "stream: start failed rc=%d stage=%d\n",
                                 (int)rc, (int)gStatLastStage);
                    }
                    /* Clear the request first so a retry during the teardown is not mistaken
                     * for this failed attempt, and so this loop does not spin on a broken path:
                     * the next START_OUT is what tries again. */
                    __atomic_store_n(&gWantOut, 0u, __ATOMIC_RELEASE);
                    closePath(false);
                    __atomic_store_n(&gActiveOut, 0u, __ATOMIC_RELEASE);
                    sleepService(kIdleSleepMs);
                    continue;
                }
            }
        } else if (gPath.up) {
            /* Keep-alive (j716f's kSvcKeepMs): the HAL stopping output does not tear anything
             * down for 5 s. A short pause keeps playing silence into the same open path, so a
             * quick restart resumes seamlessly instead of rebuilding amps/AFE/ADM/ASM. */
            const UINT32 asked = __atomic_load_n(&gStopAskedMs, __ATOMIC_ACQUIRE);
            if (asked == 0u) {
                __atomic_store_n(&gStopAskedMs, nowMs(), __ATOMIC_RELEASE);
                LOG_DEBUG(TAG_AUDIO, AUDIO_HAL, "stream: output stopped, keeping path for %u ms\n",
                          (unsigned)kSvcKeepMs);
            } else if ((UINT32)(nowMs() - asked) >= kSvcKeepMs) {
                closePath(true);
                __atomic_store_n(&gActiveOut, 0u, __ATOMIC_RELEASE);
            }
        }

        if (gPath.up) {
            servicePath();
            if (gPath.error != kStreamOk) {
                gStatLastRc = gPath.error;
                __atomic_store_n(&gWantOut, 0u, __ATOMIC_RELEASE);
                closePath(false);
                __atomic_store_n(&gActiveOut, 0u, __ATOMIC_RELEASE);
            }
        }

        /* ---- Phase E capture: ASM session 2 on TX_CODEC_DMA_TX_3 ------------------------------ */
        if (wantIn != 0u && !gCap.up) {
            const INT32 capRc = openCapturePath();
            if (capRc != kStreamOk) {
                /* Like START_OUT, nobody waits for this open: the failure is recorded in the
                 * telemetry and the request is cleared so the loop does not spin on a dead
                 * capture; the HAL's next StartIO is what tries again. */
                if (capRc == kStreamCancelled) {
                    LOG_DEBUG(TAG_AUDIO, AUDIO_HAL,
                              "stream: capture start cancelled by STOP_IN at stage=%d\n",
                              (int)gStatInLastStage);
                } else {
                    LOG_WARN(TAG_AUDIO, AUDIO_HAL,
                             "stream: capture start failed rc=%d stage=%d\n", (int)capRc,
                             (int)gStatInLastStage);
                }
                __atomic_store_n(&gWantIn, 0u, __ATOMIC_RELEASE);
                closeCapturePath();
                gStatInLastRc = capRc;
            }
        } else if (wantIn == 0u && gCap.up) {
            /* No keep-alive on the capture side: the mic path is shared with `audio.mic`, so a
             * stop hands the hardware back immediately instead of after kSvcKeepMs. */
            closeCapturePath();
        }

        if (gCap.up) {
            serviceCapturePath();
            if (gCap.error != kStreamOk) {
                gStatInLastRc = gCap.error;
                __atomic_store_n(&gWantIn, 0u, __ATOMIC_RELEASE);
                closeCapturePath();
            }
        }

        /* 2 ms while either path is open (one period), 100 ms while idle; START_OUT/STOP_OUT/
         * START_IN/STOP_IN wake the thread immediately, so the idle tick never delays a start. */
        sleepService((gPath.up || gCap.up) ? kServiceSleepMs : kIdleSleepMs);
    }
}

INT32 ensureThread(VOID)
{
    UINT32 expected = 0u;
    if (__atomic_load_n(&gThreadState, __ATOMIC_ACQUIRE) == 2u) return kStreamOk;
    if (!__atomic_compare_exchange_n(&gThreadState, &expected, 1u, false, __ATOMIC_ACQ_REL,
                                     __ATOMIC_ACQUIRE)) {
        const UINT32 start = nowMs();
        while (__atomic_load_n(&gThreadState, __ATOMIC_ACQUIRE) == 1u &&
               (UINT32)(nowMs() - start) < 1000u) {
            IOSleep(1u);
        }
        return (__atomic_load_n(&gThreadState, __ATOMIC_ACQUIRE) == 2u) ? kStreamOk
                                                                        : kStreamBusy;
    }

    thread_t worker = THREAD_NULL;
    if (kernel_thread_start(streamThread, nullptr, &worker) != KERN_SUCCESS) {
        __atomic_store_n(&gThreadState, 0u, __ATOMIC_RELEASE);
        LOG_ERROR(TAG_AUDIO, AUDIO_HAL, "stream: kernel_thread_start failed\n");
        return kStreamNoMemory;
    }
    thread_deallocate(worker);
    __atomic_store_n(&gThreadState, 2u, __ATOMIC_RELEASE);
    return kStreamOk;
}

} /* namespace */

/* ---------------------------------------------------------------------------------------------
 * Public entry points
 * ------------------------------------------------------------------------------------------- */

INT32 dagu_audio_stream_init(VOID)
{
    if (__atomic_load_n(&gInitialized, __ATOMIC_ACQUIRE) != 0u) return 0;
    if (__atomic_exchange_n(&gInitBusy, 1u, __ATOMIC_ACQ_REL) != 0u) {
        const UINT32 start = nowMs();
        while (__atomic_load_n(&gInitialized, __ATOMIC_ACQUIRE) == 0u &&
               (UINT32)(nowMs() - start) < 1000u) {
            IOSleep(1u);
        }
        return (__atomic_load_n(&gInitialized, __ATOMIC_ACQUIRE) != 0u) ? 0 : kStreamBusy;
    }

    INT32 rc = kStreamOk;
    const IOOptionBits shared = (IOOptionBits)(kIODirectionInOut) |
                                 (IOOptionBits)kIOMemoryKernelUserShared;

    do {
        if (!gControlMem) {
            gControlMem = IOBufferMemoryDescriptor::inTaskWithOptions(
                kernel_task, shared, (IOByteCount)DAGU_AUDIO_CONTROL_BYTES,
                (IOByteCount)DAGU_AUDIO_CONTROL_BYTES);
        }
        if (!gRingMem) {
            gRingMem = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, shared,
                                                                  (IOByteCount)kRingBytes, 4096u);
        }
        if (!gInRingMem) {
            /* Phase E: the 2ch capture ring is the same 65536 frames, 2 channels (256 KiB). */
            gInRingMem = IOBufferMemoryDescriptor::inTaskWithOptions(
                kernel_task, shared, (IOByteCount)kInRingBytes, 4096u);
        }
        if (!gControlMem || !gRingMem || !gInRingMem) {
            rc = kStreamNoMemory;
            break;
        }
        gControl = static_cast<DaguAudioControl *>(gControlMem->getBytesNoCopy());
        gRing = static_cast<INT16 *>(gRingMem->getBytesNoCopy());
        gInRing = static_cast<INT16 *>(gInRingMem->getBytesNoCopy());
        if (!gControl || !gRing || !gInRing) {
            rc = kStreamNoMemory;
            break;
        }
        gDiag = reinterpret_cast<DaguAudioDiag *>(reinterpret_cast<UINT8 *>(gControl) +
                                                  DAGU_AUDIO_DIAG_OFFSET);

        memset(gControl, 0, DAGU_AUDIO_CONTROL_BYTES);
        memset(gRing, 0, kRingBytes);
        memset(gInRing, 0, kInRingBytes);
        mach_timebase_info_data_t timebase = {};
        clock_timebase_info(&timebase);
        const UINT64 numer = timebase.numer ? (UINT64)timebase.numer : 1u;
        const UINT64 denom = timebase.denom ? (UINT64)timebase.denom : 1u;
        gHostHz = (1000000000ULL * denom) / numer;
        gTicksPerFrame = dagu_audio_stream_ticks_per_frame_q32(gHostHz, kSampleRate);
        if (gHostHz == 0u || gTicksPerFrame == 0u) {
            /* No timebase: 24 MHz is the value mach_absolute_time runs at on Apple silicon. */
            gHostHz = 24000000ULL;
            gTicksPerFrame = dagu_audio_stream_ticks_per_frame_q32(gHostHz, kSampleRate);
        }

        const UINT64 anchor = mach_absolute_time();
        gControl->version = DAGU_AUDIO_ABI_VERSION;
        gControl->rate = kSampleRate;
        gControl->out_channels = kOutChannels;
        gControl->in_channels = kInChannels; /* ABI v2 native 2ch dual-mic capture ring */
        gControl->period_frames = kPeriodFrames;
        gControl->ring_frames = kRingFrames;
        gControl->lead_frames = kLeadFrames;
        gControl->ticks_per_frame_q32 = gTicksPerFrame;
        gControl->out_anchor_host = anchor;
        gControl->in_anchor_host = anchor;
        gControl->out_seq = 0u;
        gControl->in_seq = 0u;
        gControl->out_written = 0u;
        gControl->in_written = 0u;
        gControl->out_frames = 0u;
        gControl->in_frames = 0u;
        /* Both rings are published from the first init on: the HAL maps the input ring when
         * in_channels != 0, and START_IN/STOP_IN drive the capture state bits later. */
        gControl->state = DAGU_AUDIO_STATE_OUT_READY | DAGU_AUDIO_STATE_IN_READY;
        /* Magic last: a mapping made while this runs must never see a half-built page. */
        __atomic_store_n(&gControl->magic, DAGU_AUDIO_ABI_MAGIC, __ATOMIC_RELEASE);

        /* The wake lock is allocated before the service thread can be started. */
        (VOID)ensureWakeLock();
        gStatLastStage = kStageControl;
        __atomic_store_n(&gInitialized, 1u, __ATOMIC_RELEASE);
        LOG_INFO(TAG_AUDIO, AUDIO_HAL, "stream: control page ready host=%llu Hz tpf_q32=0x%llx\n",
                 (unsigned long long)gHostHz, (unsigned long long)gTicksPerFrame);
    } while (0);

    __atomic_store_n(&gInitBusy, 0u, __ATOMIC_RELEASE);
    return rc;
}

INT32 dagu_audio_stream_request(UINT32 selector)
{
    if (selector == DAGU_AUDIO_SEL_START_IN || selector == DAGU_AUDIO_SEL_STOP_IN) {
        const INT32 capInitRc = dagu_audio_stream_init();
        if (capInitRc != 0) return capInitRc;

        /* Same contract as START_OUT/STOP_OUT: record the request, return immediately, and let
         * the service thread open or close ASM session 2 on its own. */
        if (selector == DAGU_AUDIO_SEL_START_IN) {
            __atomic_add_fetch(&gInStartCount, 1u, __ATOMIC_RELAXED);
            const INT32 threadRc = ensureThread();
            if (threadRc != 0) {
                __atomic_store_n(&gWantIn, 0u, __ATOMIC_RELEASE);
                LOG_ERROR(TAG_AUDIO, AUDIO_HAL, "stream: no service thread (capture rc=%d)\n",
                          (int)threadRc);
                return threadRc;
            }
            __atomic_store_n(&gWantIn, 1u, __ATOMIC_RELEASE);
            wakeService();
            return 0;
        }

        /* STOP_IN: the capture path has no keep-alive window, so the thread tears it down on its
         * next pass -- that is what lets `audio.mic` run right after a recording stops. */
        __atomic_add_fetch(&gInStopCount, 1u, __ATOMIC_RELAXED);
        __atomic_store_n(&gWantIn, 0u, __ATOMIC_RELEASE);
        wakeService();
        return 0;
    }
    if (selector != DAGU_AUDIO_SEL_START_OUT && selector != DAGU_AUDIO_SEL_STOP_OUT) return -1;

    const INT32 initRc = dagu_audio_stream_init();
    if (initRc != 0) return initRc;

    /* 100% non-blocking, exactly like j716f_audio_request() (J716fAdspProbe.cpp:2957): the
     * audiomxd externalMethod only records the request and wakes the service thread. No
     * IOSleep, no waiting for the ADSP, no ring memset from this thread. */
    if (selector == DAGU_AUDIO_SEL_START_OUT) {
        __atomic_add_fetch(&gStartCount, 1u, __ATOMIC_RELAXED);
        const INT32 threadRc = ensureThread();
        if (threadRc != 0) {
            __atomic_store_n(&gWantOut, 0u, __ATOMIC_RELEASE);
            LOG_ERROR(TAG_AUDIO, AUDIO_HAL, "stream: no service thread (rc=%d)\n", (int)threadRc);
            return threadRc;
        }
        __atomic_store_n(&gWantOut, 1u, __ATOMIC_RELEASE);
        wakeService();
        return 0;
    }

    /* STOP_OUT: clear the request and let the thread run its 5 s keep-alive (it keeps playing
     * silence and tears the path down itself once the window expires). */
    __atomic_add_fetch(&gStopCount, 1u, __ATOMIC_RELAXED);
    __atomic_store_n(&gWantOut, 0u, __ATOMIC_RELEASE);
    wakeService();
    return 0;
}

VOID dagu_audio_stream_client_closed(VOID)
{
    if (__atomic_load_n(&gInitialized, __ATOMIC_ACQUIRE) == 0u) return;
    /* Same as STOP_OUT/STOP_IN: never block clientClose() for seconds waiting for a teardown.
     * The service thread stops feeding both paths, keeps playback alive for the 5 s keep-alive
     * window and then closes it cleanly, and tears the capture path down on its next pass (no
     * keep-alive there), so a plug-in that reopens resumes seamlessly. */
    __atomic_store_n(&gWantOut, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gWantIn, 0u, __ATOMIC_RELEASE);
    wakeService();
}

VOID dagu_audio_stream_set_host_clock_diag(INT32 kr, UINT64 hz)
{
    if (!gDiag) return;
    gDiag->host_clock_result = kr;
    gDiag->host_clock = (UINT32)hz;
}

VOID dagu_audio_stream_get_stats(DaguAudioStreamStats *out)
{
    if (!out) return;
    out->initialized = (__atomic_load_n(&gInitialized, __ATOMIC_ACQUIRE) != 0u);
    out->out_active = (__atomic_load_n(&gActiveOut, __ATOMIC_ACQUIRE) != 0u);
    out->out_written = __atomic_load_n(&gStatSent, __ATOMIC_RELAXED);
    out->out_consumed = __atomic_load_n(&gStatConsumed, __ATOMIC_RELAXED);
    out->start_count = __atomic_load_n(&gStartCount, __ATOMIC_RELAXED);
    out->stop_count = __atomic_load_n(&gStopCount, __ATOMIC_RELAXED);
    out->periods_sent = __atomic_load_n(&gStatPeriodsSent, __ATOMIC_RELAXED);
    out->periods_done = __atomic_load_n(&gStatPeriodsDone, __ATOMIC_RELAXED);
    out->underruns = __atomic_load_n(&gStatUnderruns, __ATOMIC_RELAXED);
    out->silence_periods = __atomic_load_n(&gStatSilence, __ATOMIC_RELAXED);
    out->last_rc = __atomic_load_n(&gStatLastRc, __ATOMIC_RELAXED);
    out->last_stage = __atomic_load_n(&gStatLastStage, __ATOMIC_RELAXED);
    out->host_clock_hz = gHostHz;
    out->ticks_per_frame_q32 = gTicksPerFrame;
    out->in_active = (__atomic_load_n(&gActiveIn, __ATOMIC_ACQUIRE) != 0u);
    out->in_start_count = __atomic_load_n(&gInStartCount, __ATOMIC_RELAXED);
    out->in_stop_count = __atomic_load_n(&gInStopCount, __ATOMIC_RELAXED);
    out->in_periods_done = __atomic_load_n(&gStatInPeriodsDone, __ATOMIC_RELAXED);
    out->in_resyncs = __atomic_load_n(&gStatInResyncs, __ATOMIC_RELAXED);
    out->in_peak = __atomic_load_n(&gStatInPeak, __ATOMIC_RELAXED);
    out->in_last_rc = __atomic_load_n(&gStatInLastRc, __ATOMIC_RELAXED);
    out->in_last_stage = __atomic_load_n(&gStatInLastStage, __ATOMIC_RELAXED);
}

BOOL dagu_audio_stream_in_active(VOID)
{
    return __atomic_load_n(&gActiveIn, __ATOMIC_ACQUIRE) != 0u;
}

const DaguAudioDiag *dagu_audio_stream_diag(VOID)
{
    return gDiag;
}

/* Read-only view of the shared control page for the console's `audio.cap` self-test, which reports
 * control->in_written (the capture cursor the HAL reads at) next to the engine's own counters.
 * Null before dagu_audio_stream_init() has published the page. The returned pointer is the engine's
 * own mapping: the caller must only read fields the kernel publishes (in_written, in_frames), never
 * write one -- the HAL owns the rest of it. */
const DaguAudioControl *dagu_audio_stream_control(VOID)
{
    if (__atomic_load_n(&gInitialized, __ATOMIC_ACQUIRE) == 0u) return nullptr;
    return gControl;
}

IOMemoryDescriptor *dagu_audio_stream_memory(UINT32 mem_type)
{
    if (mem_type == DAGU_AUDIO_MEM_CONTROL) return gControlMem;
    if (mem_type == DAGU_AUDIO_MEM_OUT_RING) return gRingMem;
    if (mem_type == DAGU_AUDIO_MEM_IN_RING) return gInRingMem;
    return nullptr;
}

#endif /* KERNEL || DAGU_AUDIO_KERNEL */

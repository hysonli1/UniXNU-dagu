/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Phase D on dagu (Xiaomi Pad 6, SM8250-AC): the continuous CoreAudio output stream.
 *
 * DaguAudioStream.h is the contract, DaguAudioAbi.h the shared page, DaguAudioTone.cpp the
 * verified 4x32-bit / 6.144 MHz Tertiary TDM path this file keeps running. The engine is a
 * ring consumer paced by the ADSP's own WRITE_DONE_V2 events:
 *
 *   CoreAudio HAL (user) mixes stereo S16LE [L,R] into out_ring @ frame (t % 65536)
 *     -> this kernel thread reads out_ring @ (monotonic frame, % 65536), expands each frame
 *        to the calibrated four slots [slot0=BR=R, slot1=BL=L, slot2=TL=L, slot3=TR=R]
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
 * The three pure helpers below sit OUTSIDE the kernel guard on purpose: the host test links this
 * translation unit directly with no IOKit at all. */
#include "types.h"
#include "DaguAudioStream.h"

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

VOID dagu_audio_stream_expand_stereo_to_tdm4(const INT16 *stereo_in, INT16 *tdm4_out,
                                             UINT32 frames)
{
    if (!stereo_in || !tdm4_out) return;
    for (UINT32 i = 0u; i < frames; ++i) {
        const INT16 left = stereo_in[2u * i];
        const INT16 right = stereo_in[2u * i + 1u];
        /* dagu's calibrated corners: BR = right, BL = left, TL = left, TR = right. */
        tdm4_out[4u * i] = right;
        tdm4_out[4u * i + 1u] = left;
        tdm4_out[4u * i + 2u] = left;
        tdm4_out[4u * i + 3u] = right;
    }
}

UINT32 dagu_audio_stream_consume_ring_to_tdm4(const INT16 *ring_stereo, UINT32 ring_frames,
                                              UINT64 read_frame, UINT64 written_frame,
                                              INT16 *tdm4_out, UINT32 period_frames)
{
    if (!ring_stereo || !tdm4_out || ring_frames == 0u) {
        if (tdm4_out && period_frames != 0u) {
            for (UINT32 i = 0u; i < period_frames * 4u; ++i) tdm4_out[i] = 0;
        }
        return 0u;
    }

    UINT32 taken = 0u;
    for (UINT32 i = 0u; i < period_frames; ++i) {
        const UINT64 frame = read_frame + (UINT64)i;
        if (frame < written_frame) {
            const INT16 *src = ring_stereo + (UINTN)(UINT32)(frame % (UINT64)ring_frames) * 2u;
            const INT16 left = src[0];
            const INT16 right = src[1];
            tdm4_out[4u * i] = right;
            tdm4_out[4u * i + 1u] = left;
            tdm4_out[4u * i + 2u] = left;
            tdm4_out[4u * i + 3u] = right;
            taken += 1u;
        } else {
            /* The HAL has not mixed this frame yet: pad with digital silence, never stale
             * samples from the previous lap of the ring. */
            tdm4_out[4u * i] = 0;
            tdm4_out[4u * i + 1u] = 0;
            tdm4_out[4u * i + 2u] = 0;
            tdm4_out[4u * i + 3u] = 0;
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

#if defined(KERNEL) || defined(DAGU_AUDIO_KERNEL)

#include "DaguAudioLink.h"
#include "DaguAudioTone.h"
#include "../amp/DaguAudioAmpProbe.h"
#include "../board/DaguAudioBoard.h"
#include "../ipc/DaguQ6Apr.h"
#include "DebugUtil/DebugUtil.h"
#include "qcom/Sm8250Qcom.h"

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
constexpr UINT32 kOutChannels = DAGU_AUDIO_OUT_CHANNELS;      /* 2: the HAL's stereo ring */
constexpr UINT32 kRingFrames = DAGU_AUDIO_RING_FRAMES;        /* 65536 frames = 1.365 s */
constexpr UINT32 kPeriodFrames = DAGU_AUDIO_PERIOD_FRAMES;    /* 480 = 10 ms */
constexpr UINT32 kRingBytes = kRingFrames * kOutChannels * 2u;
constexpr UINT32 kTdmChannels = 4u;                           /* 4 CS35L41 slots */
constexpr UINT32 kTdmFrameBytes = kTdmChannels * 2u;          /* 8 B per stereo frame */
constexpr UINT32 kPeriodBytes = kPeriodFrames * kTdmFrameBytes; /* 3840 B per period */
constexpr UINT32 kDmaBytes = 0x10000u;                        /* 64 KiB, 4 GiB window */
constexpr UINT32 kSlotBytes = 0x1000u;                        /* one period per 4 KiB slot */
constexpr UINT32 kSlots = kDmaBytes / kSlotBytes;             /* 16 slots, 4 in flight */
constexpr UINT32 kInFlight = 4u;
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
constexpr UINT32 kAdspEnotReady = 22u;                         /* ADSP_ENOTREADY */
constexpr UINT32 kDrainMs = 200u;                              /* graceful stop drain */
constexpr UINT32 kForceDrainMs = 60u;                          /* hard stop: let ASM retire */
constexpr UINT32 kStallMs = 2000u;                            /* no WRITE_DONE -> path is dead */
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
    {133u, 1u, DAGU_TLMM_PULL_NONE, kDriveEightMa}, /* mi2s2_sck */
    {134u, 1u, DAGU_TLMM_PULL_NONE, kDriveEightMa}, /* mi2s2_data0 */
    {135u, 1u, DAGU_TLMM_PULL_NONE, kDriveEightMa}, /* mi2s2_ws */
    {137u, 3u, DAGU_TLMM_PULL_NONE, kDriveEightMa}, /* mi2s2_data1: func 3, not 1 */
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

/* ---- module state: all zero-initialised PODs (no static constructor) ------------------------ */
IOBufferMemoryDescriptor *gControlMem = nullptr;
IOBufferMemoryDescriptor *gRingMem = nullptr;
DaguAudioControl *gControl = nullptr;
DaguAudioDiag *gDiag = nullptr;
INT16 *gRing = nullptr;
TlmmWindow gTlmm = {};

volatile UINT32 gInitialized = 0u;
volatile UINT32 gInitBusy = 0u;
volatile UINT32 gWantOut = 0u;
volatile UINT32 gActiveOut = 0u;
volatile UINT32 gThreadState = 0u; /* 0 none, 1 launching, 2 running */
volatile UINT32 gStartCount = 0u;
volatile UINT32 gStopCount = 0u;
volatile UINT32 gTokenSeq = 0u;
UINT64 gHostHz = 0u;
UINT64 gTicksPerFrame = 0u;
StreamPath gPath = {};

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

/* ---- small platform helpers ----------------------------------------------------------------- */
UINT32 nowMs(VOID)
{
    UINT64 nanoseconds = 0u;
    absolutetime_to_nanoseconds(mach_absolute_time(), &nanoseconds);
    return (UINT32)(nanoseconds / 1000000ULL);
}

/* The DMA buffer is a cacheable allocation the ADSP reads: clean to the point of coherency
 * before the WRITE_V2 that points at it goes out (same as the Phase C tone engine). */
VOID cacheClean(const VOID *p, UINTN len)
{
    if (!p || !len) return;
    UINT64 ctr = 0u;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const UINTN line = (UINTN)4u << ((ctr >> 16) & 15u);
    UINTPTR at = reinterpret_cast<UINTPTR>(p) & ~(line - 1u);
    const UINTPTR end = reinterpret_cast<UINTPTR>(p) + len;
    __asm__ volatile("dsb sy" ::: "memory");
    for (; at < end; at += line) {
        __asm__ volatile("dc cvac, %0" ::"r"(at) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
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

UINT32 rd32(volatile UINT8 *base, UINT32 offset)
{
    return *reinterpret_cast<volatile UINT32 *>(base + offset);
}

VOID wr32(volatile UINT8 *base, UINT32 offset, UINT32 value)
{
    *reinterpret_cast<volatile UINT32 *>(base + offset) = value;
    __asm__ volatile("dsb sy" ::: "memory");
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

/* ---- TLMM: the four tertiary TDM pads ------------------------------------------------------ */
INT32 setupPins(VOID)
{
    const UINT32 first = kPinTable[0].gpio;
    if (!mapWindow(&gTlmm, dagu_tlmm_pin_base(DAGU_TLMM_WEST, first), kPinWindowBytes)) {
        LOG_ERROR(TAG_AUDIO, AUDIO_HAL, "stream: TLMM WEST window 0x%llx map failed\n",
                  (unsigned long long)dagu_tlmm_pin_base(DAGU_TLMM_WEST, first));
        return kStreamPins;
    }
    for (UINT32 i = 0u; i < kPins; ++i) {
        const UINT32 offset = (kPinTable[i].gpio - first) * DAGU_TLMM_GPIO_STRIDE;
        const UINT32 ctl = dagu_tlmm_pin_cfg(kPinTable[i].func, kPinTable[i].pull,
                                             kPinTable[i].drive, 1);
        wr32(gTlmm.va, offset, ctl);
        const UINT32 got = rd32(gTlmm.va, offset);
        if (((got ^ ctl) & (DAGU_TLMM_CFG_FUNC_MASK | DAGU_TLMM_CFG_DRIVE_MASK |
                            DAGU_TLMM_CFG_PULL_MASK)) != 0u) {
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

/* Copy the next period out of the ring, expand it into the DMA slot and queue one WRITE_V2.
 * Returns FALSE only when the packet could not be sent (a fatal transport error). */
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
    memset(gDmaVa, 0, kDmaBytes);
    cacheClean(gDmaVa, kDmaBytes);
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

    /* ADM: playback COPP on the TDM endpoint. */
    gStatLastStage = kStageAdmOpen;
    {
        const UINT32 token = nextToken();
        const UINT32 length = dagu_q6adm_build_open_v5(
            pkt, (UINT32)sizeof pkt, token, (UINT16)DAGU_AUDIO_TONE_PORT,
            (UINT16)DAGU_ADM_COPP_OPEN_RX, (UINT16)kTdmChannels, (UINT16)DAGU_AUDIO_TONE_BITS,
            DAGU_AUDIO_TONE_SAMPLE_RATE);
        if (length == 0u) {
            rc = kStreamAdspError;
            goto fail;
        }
        UINTN rspLen = 0u;
        rc = command(token, pkt, length, DAGU_ADM_CMDRSP_DEVICE_OPEN_V5, nullptr, rsp,
                     (UINTN)sizeof rsp, &rspLen);
        if (rc != kStreamOk) goto fail;
        DaguAprMsg msg = {};
        DaguAprAdmOpenRsp openRsp = {};
        replyView(DAGU_ADM_CMDRSP_DEVICE_OPEN_V5, rsp, rspLen, &msg);
        if (dagu_apr_decode_adm_open_rsp(&msg, &openRsp) != 0 || openRsp.status != 0u) {
            rc = kStreamAdspError;
            goto fail;
        }
        gPath.coppId = openRsp.copp_id;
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
                                                       gDspAddr, kDmaBytes);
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

/* ---- background thread ---------------------------------------------------------------------- */
VOID streamThread(VOID *context, wait_result_t waitResult)
{
    (VOID)context;
    (VOID)waitResult;
    for (;;) {
        const UINT32 want = __atomic_load_n(&gWantOut, __ATOMIC_ACQUIRE);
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

        /* 2 ms while a path is open (one period), 100 ms while idle; START_OUT/STOP_OUT wake
         * the thread immediately, so the idle tick never delays a start. */
        sleepService(gPath.up ? kServiceSleepMs : kIdleSleepMs);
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
        if (!gControlMem || !gRingMem) {
            rc = kStreamNoMemory;
            break;
        }
        gControl = static_cast<DaguAudioControl *>(gControlMem->getBytesNoCopy());
        gRing = static_cast<INT16 *>(gRingMem->getBytesNoCopy());
        if (!gControl || !gRing) {
            rc = kStreamNoMemory;
            break;
        }
        gDiag = reinterpret_cast<DaguAudioDiag *>(reinterpret_cast<UINT8 *>(gControl) +
                                                  DAGU_AUDIO_DIAG_OFFSET);

        memset(gControl, 0, DAGU_AUDIO_CONTROL_BYTES);
        memset(gRing, 0, kRingBytes);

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
        gControl->in_channels = 0u; /* Phase D publishes output only */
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
        gControl->state = DAGU_AUDIO_STATE_OUT_READY;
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
        return -1; /* Phase D has no capture path (kIOReturnUnsupported) */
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
    /* Same as STOP_OUT: never block clientClose() for seconds waiting for a teardown. The
     * service thread stops feeding the path, keeps it alive for the 5 s keep-alive window and
     * then closes it cleanly; a plug-in that reopens within that window resumes seamlessly. */
    __atomic_store_n(&gWantOut, 0u, __ATOMIC_RELEASE);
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
}

const DaguAudioDiag *dagu_audio_stream_diag(VOID)
{
    return gDiag;
}

IOMemoryDescriptor *dagu_audio_stream_memory(UINT32 mem_type)
{
    if (mem_type == DAGU_AUDIO_MEM_CONTROL) return gControlMem;
    if (mem_type == DAGU_AUDIO_MEM_OUT_RING) return gRingMem;
    return nullptr; /* DAGU_AUDIO_MEM_IN_RING: not published in Phase D */
}

#endif /* KERNEL || DAGU_AUDIO_KERNEL */

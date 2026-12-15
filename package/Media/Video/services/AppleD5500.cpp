/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * AppleD5500.cpp - the IOKit service ("AppleD5500") and its user client
 * ("AppleD5500UserClient") that back the M2 Wave 3 VideoToolbox-style decoder ABI
 * (Xiaomi Pad 6, SM8250-AC).
 *
 * WHY THIS TU EXISTS AND WHY IT IS ITS OWN ARCHIVE
 * ------------------------------------------------
 * Apple's 21H461 kext `AppleD5500` is an IOService whose only child is a user client that takes
 * eight external methods (include/AppleD5500Abi.h is the byte-exact contract read out of that
 * kext). Both of its parents -- IOService and IOUserClient -- are built into __kernel__, so the
 * metaclasses can only be registered during XNU's single-threaded early boot; that is what the
 * one __DATA,__mod_init_func slot in this object (8 bytes, __GLOBAL__sub_I_AppleD5500.cpp) does.
 * It is exactly the shape package/Media/Audio/hal/DaguAudioService.cpp proved on this XNU, and
 * scripts/dagu/ gates it the same way: one 8-byte slot, that initializer symbol, no
 * preModLoad/postModLoad anywhere (that is the v11 AB-BA deadlock against OSKext::load()), and the
 * archive is force-loaded so the slot actually runs.
 *
 * WHAT EACH OBJECT DOES, AND NOTHING ELSE
 * ---------------------------------------
 *   AppleD5500            a plain IOService named "AppleD5500" with
 *                         IOUserClientClass = "AppleD5500UserClient" and HEVCSupported = true.
 *                         It carries no Apple DT `compatible` string on purpose: userland matches
 *                         it by name, and an inherited platform property would make the object look
 *                         like the real Apple node to anything else walking the registry.
 *                         newUserClient accepts only type 1 and only a task holding
 *                         d5500::kEntitlementName, then builds the user client.
 *
 *   AppleD5500UserClient  the transport half of services/AppleD5500Core.h. It owns
 *                           - a dagu_video::SurfaceBridge over MakeKernelSurfaceOps()
 *                             (IOSurface lookup/lock/map/geometry/cache-clean),
 *                           - a dagu_video::Iris2SessionRunner over the module's Iris2Device,
 *                           - the D5500BackendOps table that wires the two into the pure state
 *                             machine in AppleD5500Session,
 *                         and it forwards all eight selectors of the ABI to
 *                         AppleD5500Session::Dispatch(). Nothing in this file re-implements a
 *                         check the core already makes: the core owns the ring geometry, the
 *                         AVCC/HVCC->Annex-B conversion, the NV12 copy and the per-selector
 *                         error codes (that is why tests/test_apple_d5500.cpp can cover the whole
 *                         state machine on the host with no IOKit at all).
 *
 * CONCURRENCY
 * -----------
 * Two locks, deliberately different in scope:
 *   - per-client IOLock (lock_): serialises externalMethod() against clientClose()/stop(), so a
 *     teardown can never unmap a surface under a selector that is copying pixels into it.
 *   - one global IOLock (g_hw_lock): serialises every Iris2Device hardware operation across ALL
 *     user clients (open/decode/release/flush/close). Iris2Device owns a single firmware session
 *     and one HFI queue pair -- it is not reentrant -- so the lock is taken around the whole
 *     hardware call, never around the IOSurface work, which is per-client.
 * Order is always lock_ then g_hw_lock (externalMethod takes lock_, the backend thunks called from
 * inside it take g_hw_lock); nothing takes them in the other order, so there is no cycle.
 * v154: the lock is held for SHORTER than the whole thunk.  Anything that is per-surface or
 * per-session and does not touch Iris2Smmu, the HFI queues or the DMA slot table - page
 * allocation, zero-fill, PA extraction, `dc civac`, pmap probes - runs before it is taken
 * (MapSurfaceIovaThunk, OpenSessionThunk), because on hardware those steps are the hundreds of
 * milliseconds that used to stall every other session.
 *
 * FAIL-CLOSED SURFACES
 * --------------------
 * MakeKernelSurfaceOps() resolves IOSurfaceRoot and validates thirteen 8-byte prologues; if
 * IOSurfaceRoot is not up yet when the first client starts, it fails. start() therefore never
 * fails because of it: it records surface_ready_ = FALSE and externalMethod() retries the binding
 * once per call before dispatch. The ABI answered in that window is kIOReturnNotReady, which is
 * exactly what an Apple client expects from a decoder that is not ready -- never a crash and never
 * a call into an unvalidated address.
 *
 * D-019: the body uses only the types.h spellings (UINT/INT families, UINTN, BOOL, VOID, CHAR8).
 * The only foreign spellings are the IOKit virtual-override signatures themselves (`bool`,
 * `task_t`, `UInt32`, `OSDictionary`, `IOReturn`, `uint32_t`, `IOExternalMethodArguments`,
 * `io_user_reference_t`) which cannot be respelled without changing the vtable -- the same
 * exception package/Media/Audio/hal/DaguAudioService.cpp carries.
 *
 * Logging goes through the Video module's own sink, dagu_video::Device()->Log(), which is the one
 * documented sink in this package (it prefixes "DAGU-VIDEO: " and applies the module's masks).
 * There is no kprintf and no IOLog here.
 */
#if defined(DAGU_VIDEO_HOST_TEST)

/* Host syntax check only: the service-archive builder under scripts/dagu/ compiles this TU for the
 * kernel, while the host gate only wants to know that the file parses with
 * -Wall -Wextra -Werror. The IOKit half does not exist on the host, so the three entry points are
 * inert there (and FALSE/TRUE come from the SDK, not from types.h, so this branch uses 0/1). */
#include "types.h"
#include "AppleD5500.h"

extern "C" VOID dagu_video_service_publish(VOID)
{
}

extern "C" BOOL dagu_video_service_published(VOID)
{
    return 0;
}

extern "C" VOID dagu_video_service_stats(UINT32 *out_published, UINT32 *out_opens,
                                         UINT32 *out_active, UINT32 *out_frames,
                                         UINT32 *out_errors)
{
    if (out_published != nullptr) *out_published = 0u;
    if (out_opens != nullptr) *out_opens = 0u;
    if (out_active != nullptr) *out_active = 0u;
    if (out_frames != nullptr) *out_frames = 0u;
    if (out_errors != nullptr) *out_errors = 0u;
}

/* Host syntax check only: the lock is an IOKit object, so the two entry points are inert. */
extern "C" VOID dagu_video_hw_lock(VOID)
{
}

extern "C" VOID dagu_video_hw_unlock(VOID)
{
}

extern "C" VOID dagu_video_service_perf(DaguVideoPerfStats *out)
{
    if (out == nullptr) {
        return;
    }
    out->frames = 0u;
    out->annexb_avg_us = 0u;
    out->annexb_max_us = 0u;
    out->decode_avg_us = 0u;
    out->decode_max_us = 0u;
    out->copy_avg_us = 0u;
    out->copy_max_us = 0u;
    out->dirty_avg_us = 0u;
    out->dirty_max_us = 0u;
    out->total_avg_us = 0u;
    out->total_max_us = 0u;
    out->map_count = 0u;
    out->map_avg_us = 0u;
    out->map_max_us = 0u;
}

#else /* !DAGU_VIDEO_HOST_TEST */

/* The IOKit/SDK headers first, exactly as the sibling audio service does: they own IOService,
 * IOUserClient, IOExternalMethodArguments, OSAsyncReference64, IOLock and PE_parse_boot_argn.
 * types.h comes after so the BOOL/UINT spellings it defines cannot fight a SDK typedef. */
#include <IOKit/IOService.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSString.h>
#include <pexpert/pexpert.h>

#include "types.h"
#include "AppleD5500.h"
#include "AppleD5500Abi.h"
#include "AppleD5500Core.h"
#include "DaguVideoSurface.h"
#include "Iris2SessionRunner.h"
#include "Iris2BufferCalc.h"
#include "DaguVideoEntry.h"
#include "Iris2HfiTypes.h"

/* ------------------------------------------------------------------------------------------- */
/* file-scope state                                                                             */
/* ------------------------------------------------------------------------------------------- */
namespace {

/* ---- publish state machine: 0 not tried, 1 in flight, 2 published, 3 failed (final) ---- */
constexpr UINT32 kStateNotTried = 0u;
constexpr UINT32 kStateInFlight = 1u;
constexpr UINT32 kStatePublished = 2u;
constexpr UINT32 kStateFailed = 3u;

/* v141: the ABI's decoder-ready budget per submitted access unit. 1500 ms, not the runner's
 * 5000 ms default: on a real iPad a firmware that consumed the ETB but is buffering for B-frame
 * reorder shows up as an FBD arriving 1-2 s late, and the old 5 s budget turned every such frame
 * into a 5 s stall (and hid the "did the ETB get consumed at all" answer while it waited). The
 * timeout path now also logs ebd_delta so the two cases are distinguishable from one log line. */
constexpr UINT32 kDecodeTimeoutMs = 1500u;

/* The optional staging buffer the core asks for when an access unit wraps around the ring. */
/* v148: 10 MiB, no longer the v140 4 MiB.  A wrapped access unit is copied into this buffer at up
 * to one input ETB, and v148 raises a 4K input ETB to dagu_video::ComputeDecodeInputSize():
 * 7,077,888 B for 4K H.264 and 8,847,360 B (8.44 MiB) for 4K HEVC.  4 MiB therefore refused
 * exactly the 80-100 Mbps 4K IDR that wrapped the ring -- the case this buffer exists for.
 * 10 MiB clears 8.44 MiB with headroom, and OpenSessionThunk clamps the 4K input floor to this
 * same constant, so the two can never disagree.  Above the cap the request is still REFUSED:
 * returning a smaller block would hand AppleD5500Session a buffer smaller than the size it
 * recorded, i.e. a heap overflow. */
constexpr UINT32 kScratchCapBytes = 10u * 1024u * 1024u;

/* The ABI's selector count -- the kext's dispatch table is 8 entries (AppleD5500Abi.h). */
constexpr UINT32 kSelectorCount = 8u;

/* The kext sends 6 async words ({frame, status, recordSlot, 0, 0, 0}, kext 0x6365350..368). */
constexpr UINT32 kAsyncArgCount = 6u;
constexpr UINT32 kAsyncLogLimit = 3u;

/* v139 live telemetry budget (one real-device run, one device): sel0 is the create-device
 * handshake and is sent once per decoder, so it always logs; sel3 (pixel-buffer registration)
 * and sel2 (frames) are steady-state and would flood the console, so only the first few per
 * client are logged and every failure is always logged. */
constexpr UINT32 kSel3LogLimit = 4u;
constexpr UINT32 kSel2LogLimit = 5u;
/* DecodeFrameThunk runs on the frame path: log the first few successful submissions with the
 * geometry the runner reports, and every failure with its exact rc. */
constexpr UINT32 kDecodeLogLimit = 5u;
/* v143 per-stage trace budget: the first kPerfLogLimit completed frames per client always log
 * (that is the one clean 5-line breakdown a bring-up reader wants), then only frames slower than
 * kPerfSlowUs log, and at most kPerfSlowLogLimit of those -- a stalled frame is exactly the case
 * this trace exists to explain, and it must not turn into one line per frame at 60 fps. */
constexpr UINT32 kPerfLogLimit = 5u;
/* v153: lowered from 50 ms to 30 ms so 33..49 ms 4K30 frame-drop spikes are captured too. */
constexpr UINT32 kPerfSlowUs = 30000u;
constexpr UINT32 kPerfSlowLogLimit = 10u;

/* v152 zero-copy bring-up telemetry: the first few map/plan diagnostics per client, and the hard
 * ceiling on a surface's page count. 16384 pages = 64 MiB: anything larger is not a decoder target
 * surface, and refusing keeps the two IOMalloc()ed PA tables bounded (8 bytes/page, so < 128 KiB
 * each) instead of letting a bogus geometry ask for tens of MiB on the frame path. */
constexpr UINT32 kZcLogLimit = 4u;
constexpr UINT32 kZcMaxSurfPages = 16384u;

/* Stats are read by `video.status` while they are written by decode paths on other threads, so
 * every update is an atomic add on a plain UINT32 (no lock: a torn read of a counter would only
 * print a stale number, while taking a lock here would put IOLock traffic on the frame path). */
UINT32 g_publish_state = kStateNotTried;
UINT32 g_published = 0u;      /* 1 once registerService() returned */
UINT32 g_opens = 0u;          /* user clients that completed initWithTask() */
UINT32 g_active = 0u;         /* of those, still between start() and stop()/clientClose() */
UINT32 g_frames = 0u;         /* kSelDecodeFrame calls that returned kD5500Ok */
UINT32 g_errors = 0u;         /* kSelDecodeFrame calls that returned anything else */
UINT32 g_next_session_id = 0u;
/* v152: how many zero-copy diagnostics were printed (plan skips and successful maps separately),
 * so a 4K stream logs its first frames and then stays quiet. */
UINT32 g_zc_skip_logs = 0u;
UINT32 g_zc_map_logs = 0u;
/* v153: one-shot pmap cache-attribute diagnostic gates for pool and ring IOSurfaces. */
UINT32 g_zc_pool_attr_logged = 0u;
UINT32 g_ring_attr_logged = 0u;
/* v154: the v153 `invskip=33/72` trace proved 39 of 72 surface maps still ran the full
 * `dc civac`, but only the FIRST map ever printed its `sample_attr` - and only when the
 * gate used it.  This gate records the first few maps that actually take the civac branch
 * (`gate=0`, or `gate=1` with a cacheable page), which is the case the bring-up log could
 * not explain. */
UINT32 g_zc_pool_miss_logged = 0u;
constexpr UINT32 kZcPoolMissLogLimit = 3u;

/* v143 per-stage microsecond trace, accumulated across every user client / session and read by
 * `video.perf` / `video.status`. `g_perf_frames` is the divisor for the averages, and it is only
 * bumped by OnFramePerfThunk -- i.e. only while a clock is injected. A build whose backend has no
 * now_us therefore reports frames=0 instead of "measured 0 us". */
UINT32 g_perf_frames = 0u;
UINT64 g_perf_annexb_sum = 0ull;
UINT32 g_perf_annexb_max = 0u;
UINT64 g_perf_decode_sum = 0ull;
UINT32 g_perf_decode_max = 0u;
UINT64 g_perf_copy_sum = 0ull;
UINT32 g_perf_copy_max = 0u;
UINT64 g_perf_dirty_sum = 0ull;
UINT32 g_perf_dirty_max = 0u;
UINT64 g_perf_total_sum = 0ull;
UINT32 g_perf_total_max = 0u;
/* v153: lazy SMMU surface-map timing split out of decode_us so dec= stays pure hardware decode. */
UINT32 g_perf_map_count = 0u;
UINT64 g_perf_map_sum = 0ull;
UINT32 g_perf_map_max = 0u;

/* Serialises Iris2Device across every user client (multi-session HFI queue pair & SMMU).
 * Allocated by dagu_video_service_publish(), i.e. before any client can exist -- and lazily by
 * dagu_video_hw_lock() as well, because since M5.1 the VideoToolbox paravirtualization user
 * client (services/VtParavirtService.cpp) takes it too and may be the first to need it on a boot
 * where `video.encpublish` ran before `video.publish`. */
IOLock *g_hw_lock = nullptr;

/* Publish `g_hw_lock` once. Called on the boot thread, on the console thread and on whatever
 * thread opens a user client, so the publication is an atomic CAS: a loser of the race frees the
 * lock it allocated instead of leaking it or double-publishing. Failure (no memory) leaves the
 * pointer NULL, which every user below tolerates by running unlocked. */
VOID EnsureHwLock(VOID)
{
    if (__atomic_load_n(&g_hw_lock, __ATOMIC_ACQUIRE) != nullptr) {
        return;
    }
    IOLock *const fresh = IOLockAlloc();
    if (fresh == nullptr) {
        return;
    }
    IOLock *expected = nullptr;
    if (!__atomic_compare_exchange_n(&g_hw_lock, &expected, fresh, false, __ATOMIC_ACQ_REL,
                                     __ATOMIC_ACQUIRE)) {
        /* Another thread published first: the winner's lock is the one everybody uses. */
        IOLockFree(fresh);
    }
}

VOID ZeroBytes(VOID *address, UINTN bytes)
{
    UINT8 *const p = static_cast<UINT8 *>(address);
    for (UINTN i = 0u; i < bytes; ++i) {
        p[i] = 0u;
    }
}

/* v143: lock-free max for a UINT32 counter that several decode paths may update at once. Plain
 * CAS loop: max never decreases, and a lost race only retries with the fresh value. */
VOID AtomicMaxU32(UINT32 *target, UINT32 value)
{
    UINT32 seen = __atomic_load_n(target, __ATOMIC_RELAXED);
    while (value > seen) {
        if (__atomic_compare_exchange_n(target, &seen, value, false, __ATOMIC_RELAXED,
                                        __ATOMIC_RELAXED)) {
            return;
        }
    }
}

/* v143: the frame path's clock. CNTPCT_EL0 is the architected 64-bit counter and CNTFRQ_EL0 its
 * frequency in Hz (24 MHz on SM8250). The conversion keeps two 64-bit intermediates instead of
 * multiplying first: ticks * 1000000 would overflow after ~48 days of uptime, and the split form
 * (ticks / freq) * 1000000 + ((ticks % freq) * 1000000) / freq is exact for every tick value.
 * The host branch has no such register and no user: it reports 0, which is also what the
 * "no clock" contract says the core must treat as "no samples". */
#if defined(DAGU_VIDEO_HOST_TEST)
UINT64 ReadCounterTicks(VOID)
{
    return 0ull;
}

UINT64 ReadCounterFrequency(VOID)
{
    return 0ull;
}
#else
UINT64 ReadCounterTicks(VOID)
{
    UINT64 ticks = 0ull;
    __asm__ __volatile__("mrs %0, cntpct_el0" : "=r"(ticks));
    return ticks;
}

UINT64 ReadCounterFrequency(VOID)
{
    UINT64 frequency = 0ull;
    __asm__ __volatile__("mrs %0, cntfrq_el0" : "=r"(frequency));
    return frequency;
}
#endif

UINT64 CounterToMicroseconds(UINT64 ticks, UINT64 frequency)
{
    if (frequency == 0ull) {
        return 0ull;
    }
    return (ticks / frequency) * 1000000ull + ((ticks % frequency) * 1000000ull) / frequency;
}

/* The module's one log sink (prefixes "DAGU-VIDEO: " and applies dagu-video's level masks). */
VOID SvcLog(const char *line)
{
    dagu_video::Device()->Log("%s", line);
}

/* dagu_video::SurfaceLogFn: one already-formatted line from the IOSurface bridge. */
VOID KernelSurfaceLog(const CHAR8 *line)
{
    SvcLog(line);
}

/* g_hw_lock may be absent when publish() failed before allocating it; the thunks then run
 * unlocked rather than crashing, and the session itself is not usable in that state anyway. */
VOID HwLockAcquire(VOID)
{
    EnsureHwLock();
    if (g_hw_lock != nullptr) {
        IOLockLock(g_hw_lock);
    }
}

VOID HwLockRelease(VOID)
{
    if (g_hw_lock != nullptr) {
        IOLockUnlock(g_hw_lock);
    }
}

/* `dagu-video-no-entitle=1` lets a test tool open the client without Apple's kernel entitlement.
 * It has to be opted into on the command line; absent (the normal boot) the entitlement is
 * mandatory. */
BOOL NoEntitlementBootArg(VOID)
{
    UINT32 value = 0u;
    if (!PE_parse_boot_argn("dagu-video-no-entitle", &value, sizeof(value))) {
        return FALSE;
    }
    return (value != 0u) ? TRUE : FALSE;
}

/* d5500::kEntitlementName is the *kernel* entitlement
 * "com.apple.videotoolbox.hardwarevideodecoder" Apple's kext checks in initWithTask -- not a
 * sandbox extension. copyClientEntitlement() returns +1, so it is released here in every path. */
BOOL EntitlementAllowed(task_t task)
{
    if (task == nullptr) {
        return FALSE;
    }
    if (NoEntitlementBootArg() != FALSE) {
        SvcLog("[vid] AppleD5500 entitlement check bypassed by dagu-video-no-entitle");
        return TRUE;
    }
    OSObject *const ent = IOUserClient::copyClientEntitlement(task, d5500::kEntitlementName);
    const BOOL granted =
        (ent != nullptr && OSDynamicCast(OSBoolean, ent) == kOSBooleanTrue) ? TRUE : FALSE;
    if (ent != nullptr) {
        ent->release();
    }
    return granted;
}

/* D5500Return -> IOReturn. The negative values in AppleD5500Core.h are already the 32-bit
 * two's-complement spellings of the kIOReturn* codes (that is why the enum carries them), so the
 * mapping is a switch rather than arithmetic. The positive ABI codes (0x134/0x136/0x138) are NOT
 * IOReturn values: Apple's kext returns them verbatim in the IOReturn slot and userland compares
 * against them, so they are passed through unchanged. The bridge/core diagnostics (0x139.. and the
 * negative kSurfaceErr*) collapse onto kIOReturnError: userland has no name for them either. */
IOReturn MapSessionReturn(INT32 rc)
{
    switch (rc) {
        case dagu_video::kD5500Ok: return kIOReturnSuccess;
        case dagu_video::kD5500ErrInvalidArg: return kIOReturnBadArgument;
        case dagu_video::kD5500ErrError: return kIOReturnError;
        case dagu_video::kD5500ErrNoMemory: return kIOReturnNoMemory;
        case dagu_video::kD5500ErrNoSpace: return kIOReturnNoSpace;
        case dagu_video::kD5500ErrNotReady: return kIOReturnNotReady;
        case dagu_video::kD5500AbiInvalidSlot: return static_cast<IOReturn>(d5500::kErrInvalidSlot);
        case dagu_video::kD5500AbiUnsupportedDrm:
            return static_cast<IOReturn>(d5500::kErrUnsupportedDrm);
        case dagu_video::kD5500AbiNoDecoder: return static_cast<IOReturn>(d5500::kErrNoDecoder);
        default: break;
    }
    if (rc > 0) {
        /* A positive code outside the switch is still an ABI/diagnostic code, not IOReturn. */
        return static_cast<IOReturn>(rc);
    }
    return kIOReturnError;
}

} /* namespace */

/* ------------------------------------------------------------------------------------------- */
/* AppleD5500                                                                                 */
/* ------------------------------------------------------------------------------------------- */

class AppleD5500UserClient;   /* defined below; newUserClient only needs the declaration */

class AppleD5500 final : public IOService {
    OSDeclareDefaultStructors(AppleD5500)
public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type,
                           OSDictionary *properties, IOUserClient **handler) override;
};

OSDefineMetaClassAndStructors(AppleD5500, IOService)

bool AppleD5500::start(IOService *provider)
{
    if (!IOService::start(provider)) {
        return false;
    }
    dagu_video::Device()->Log("[vid] %s started, user client class AppleD5500UserClient",
                              d5500::kServiceName);
    return true;
}

void AppleD5500::stop(IOService *provider)
{
    IOService::stop(provider);
}

/* ------------------------------------------------------------------------------------------- */
/* AppleD5500UserClient                                                                        */
/* ------------------------------------------------------------------------------------------- */

class AppleD5500UserClient final : public IOUserClient {
    OSDeclareDefaultStructors(AppleD5500UserClient)
public:
    /* IOKit virtual-override signature exception (D-019): these are the vtable's own types. */
    bool initWithTask(task_t owningTask, void *securityID, UInt32 type,
                      OSDictionary *properties) override;
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    IOReturn clientClose() override;
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *arguments,
                            IOExternalMethodDispatch *dispatch, OSObject *target,
                            void *reference) override;
    void free() override;

private:
    /* Bind the surface bridge + session once; safe to call repeatedly (the second call is a no-op
     * once session_inited_ is set). FALSE means "not usable yet" -- fail closed, never crash. */
    BOOL EnsureSession();

    /* Fill the D5500BackendOps table this client hands to AppleD5500Session::Init(). */
    VOID BuildBackendOps(dagu_video::D5500BackendOps *ops);

    /* v139 bring-up telemetry (see the kSelNLogLimit comment): one already-formatted line per
     * interesting call. Every struct field read is gated on the caller-supplied buffer sizes, so
     * a short/garbage method buffer is logged as zeros instead of being dereferenced. */
    VOID LogSel0Telemetry(const IOExternalMethodArguments *arguments, INT32 rc);
    VOID LogSel3Telemetry(const IOExternalMethodArguments *arguments, INT32 rc);
    VOID LogSel2Telemetry(const IOExternalMethodArguments *arguments, INT32 rc);

    /* D5500BackendOps thunks. ctx is the AppleD5500UserClient* passed as ops->ctx. */
    static INT32 OpenSessionThunk(VOID *ctx, UINT32 codec_type, UINT32 width, UINT32 height,
                                  UINT32 *out_session_id);
    static INT32 DecodeFrameThunk(VOID *ctx, const UINT8 *annexb, UINT32 annexb_len,
                                  UINT32 frame_index, dagu_video::DecodedNv12View *out_frame);
    /* v152 zero-copy NV12: the three optional D5500BackendOps hooks. Installed only while
     * `dagu-video-zc` is on (BuildBackendOps), so a `dagu-video-zc=0` boot leaves all three null
     * and the core takes the classic copy path unchanged. */
    static INT32 MapSurfaceIovaThunk(VOID *ctx, const dagu_video::MappedSurface *s,
                                     UINT32 coded_w, UINT32 coded_h, UINT32 *out_iova,
                                     UINT32 *out_pages, UINT32 *out_bytes);
    static VOID UnmapSurfaceIovaThunk(VOID *ctx, UINT32 iova, UINT32 pages);
    static INT32 DecodeFrameExternalThunk(VOID *ctx, const UINT8 *annexb, UINT32 annexb_len,
                                          UINT32 frame_index, UINT32 ext_iova, UINT32 ext_size,
                                          UINT32 *out_w, UINT32 *out_h);
    static VOID ReleaseFrameThunk(VOID *ctx, UINT32 cookie);
    static INT32 FlushThunk(VOID *ctx);
    static VOID CloseSessionThunk(VOID *ctx);
    static VOID NotifyAsyncThunk(VOID *ctx, UINT64 frame_number, UINT64 status, UINT64 slot);
    static VOID CacheCleanThunk(VOID *ctx, VOID *va, UINT32 len);
    static UINT8 *AllocScratchThunk(VOID *ctx, UINT32 bytes);
    static VOID FreeScratchThunk(VOID *ctx, UINT8 *ptr, UINT32 bytes);
    static VOID LogThunk(VOID *ctx, const CHAR8 *msg);
    /* v143: D5500BackendOps::now_us / on_frame_perf (see AppleD5500Core.h). now_us is the frame
     * path's only clock; on_frame_perf folds one completed frame into the global per-stage stats
     * and decides whether that frame is worth a console line. */
    static UINT64 NowUsThunk(VOID *ctx);
    static VOID OnFramePerfThunk(VOID *ctx, UINT32 frame_index, UINT32 annexb_us, UINT32 decode_us,
                                 UINT32 copy_us, UINT32 dirty_us, UINT32 total_us);

    AppleD5500 *owner_;                   /* borrowed: the service outlives its clients */
    task_t task_;                         /* borrowed for this client's lifetime (no retain) */
    IOLock *lock_;                        /* per-client: externalMethod vs close/stop */
    dagu_video::SurfaceBridge surface_bridge_;
    dagu_video::SurfaceOps surface_ops_;
    dagu_video::Iris2SessionRunner runner_;
    /* AppleD5500Session is ~19 KiB (a 0x81-slot MappedSurface pool plus a 4 KiB parameter-set
     * cache). OSDefineMetaClassAndStructors() imposes kalloc's KALLOC_SAFE_ALLOC_SIZE check
     * (kern/kalloc.h: _Static_assert(size <= 16 KiB)) on the class it defines operator new() for,
     * so the session cannot be an inline member: it is IOMalloc()ed in start() and freed in
     * free(). Its address is stable for the client's whole lifetime, which is all the core needs. */
    dagu_video::AppleD5500Session *session_;
    OSAsyncReference64 async_ref_;        /* kSelSetCallback's wake port + callback + refcon */
    BOOL has_async_ref_;
    BOOL surface_ready_;
    BOOL session_inited_;
    BOOL hw_session_open_;
    BOOL counted_active_;                 /* TRUE between the g_active++ and its one decrement */
    UINT32 session_id_;
    /* v152: the input to the kona OPP estimate. `last_fps_` comes from the sel2 DecodeFrameIn the
     * userland already sends (externalMethod() records it before Dispatch), and the geometry is
     * the one the HFI session opened with, used when a frame does not report its own. */
    UINT32 last_fps_;
    UINT32 open_width_;
    UINT32 open_height_;
    UINT32 sel3_logs_;                    /* sel3 calls seen (telemetry budget only) */
    UINT32 sel2_logs_;                    /* sel2 calls seen (telemetry budget only) */
    UINT32 decode_logs_;                  /* backend decode calls seen (telemetry budget only) */
    UINT32 async_logs_;                   /* v145: async sends logged (first few + errors) */
    UINT32 perf_frames_;                  /* v143: completed frames this client measured */
    UINT32 perf_slow_logs_;               /* v143: slow-frame perf lines already printed */
};

OSDefineMetaClassAndStructors(AppleD5500UserClient, IOUserClient)

bool AppleD5500UserClient::initWithTask(task_t owningTask, void *securityID, UInt32 type,
                                        OSDictionary *properties)
{
    if (!IOUserClient::initWithTask(owningTask, securityID, type, properties)) {
        return false;
    }
    /* A fresh object still holds the member default-initialisations of SurfaceBridge; the POD
     * members below are explicitly established so a zeroed/partially built client is always safe. */
    owner_ = nullptr;
    task_ = owningTask;
    lock_ = nullptr;
    ZeroBytes(&surface_ops_, sizeof(surface_ops_));
    ZeroBytes(static_cast<VOID *>(&runner_), sizeof(runner_));
    session_ = nullptr;
    ZeroBytes(static_cast<VOID *>(async_ref_), sizeof(async_ref_));
    has_async_ref_ = FALSE;
    surface_ready_ = FALSE;
    session_inited_ = FALSE;
    hw_session_open_ = FALSE;
    counted_active_ = FALSE;
    session_id_ = 0u;
    last_fps_ = 30u;
    open_width_ = 0u;
    open_height_ = 0u;
    sel3_logs_ = 0u;
    sel2_logs_ = 0u;
    decode_logs_ = 0u;
    async_logs_ = 0u;
    perf_frames_ = 0u;
    perf_slow_logs_ = 0u;

    lock_ = IOLockAlloc();
    if (lock_ == nullptr) {
        return false;
    }
    (void)__atomic_add_fetch(&g_opens, 1u, __ATOMIC_RELAXED);
    return true;
}

bool AppleD5500UserClient::start(IOService *provider)
{
    if (!IOUserClient::start(provider)) {
        return false;
    }
    owner_ = OSDynamicCast(AppleD5500, provider);
    if (owner_ == nullptr) {
        dagu_video::Device()->Log("[vid] AppleD5500UserClient started without an AppleD5500 owner");
    }

    /* The session object lives on the heap (see the member comment); a failed allocation leaves
     * the client inert rather than half-built. */
    session_ = static_cast<dagu_video::AppleD5500Session *>(
        IOMalloc(static_cast<vm_size_t>(sizeof(dagu_video::AppleD5500Session))));
    if (session_ == nullptr) {
        dagu_video::Device()->Log("[vid] AppleD5500UserClient: no memory for the session object");
        return false;
    }
    ZeroBytes(static_cast<VOID *>(session_), sizeof(dagu_video::AppleD5500Session));

    /* The runner drives the module's one Iris2Device; Init() only binds the handle. */
    runner_.Init(dagu_video::Device());
    dagu_video::SetKernelSurfaceLog(&KernelSurfaceLog);

    /* IOSurfaceRoot may not be published yet on an early open. EnsureSession() records the miss
     * and externalMethod() retries -- start() must never fail (and certainly never crash) for it. */
    if (EnsureSession() != FALSE) {
        dagu_video::Device()->Log("[vid] AppleD5500UserClient started (surfaces bound)");
    } else {
        dagu_video::Device()->Log(
            "[vid] AppleD5500UserClient started (IOSurfaceRoot not ready; will retry per call)");
    }
    counted_active_ = TRUE;
    (void)__atomic_add_fetch(&g_active, 1u, __ATOMIC_RELAXED);
    return true;
}

BOOL AppleD5500UserClient::EnsureSession()
{
    if (session_inited_ != FALSE) {
        return TRUE;
    }
    if (session_ == nullptr) {
        return FALSE;
    }
    if (surface_ready_ == FALSE) {
        if (!dagu_video::MakeKernelSurfaceOps(&surface_ops_)) {
            return FALSE;
        }
        if (surface_bridge_.Init(&surface_ops_) != dagu_video::kSurfaceOk ||
            surface_bridge_.IsReady() == FALSE) {
            return FALSE;
        }
        surface_ready_ = TRUE;
    }
    dagu_video::D5500BackendOps ops;
    ZeroBytes(&ops, sizeof(ops));
    BuildBackendOps(&ops);
    /* The core refuses a bridge that is not ready and a table with a missing mandatory callback;
     * both would be a bug here, so the failure is logged rather than retried differently. */
    const INT32 rc = session_->Init(&surface_bridge_, ops, nullptr, 0u);
    if (rc != dagu_video::kD5500Ok) {
        dagu_video::Device()->Log("[vid] AppleD5500 session Init failed rc=%d", static_cast<int>(rc));
        return FALSE;
    }
    session_inited_ = TRUE;
    return TRUE;
}

VOID AppleD5500UserClient::BuildBackendOps(dagu_video::D5500BackendOps *ops)
{
    if (ops == nullptr) {
        return;
    }
    ops->ctx = static_cast<VOID *>(this);
    ops->open_session = &AppleD5500UserClient::OpenSessionThunk;
    ops->decode_frame = &AppleD5500UserClient::DecodeFrameThunk;
    ops->release_frame = &AppleD5500UserClient::ReleaseFrameThunk;
    ops->flush = &AppleD5500UserClient::FlushThunk;
    ops->close_session = &AppleD5500UserClient::CloseSessionThunk;
    ops->notify_async = &AppleD5500UserClient::NotifyAsyncThunk;
    ops->cache_clean = &AppleD5500UserClient::CacheCleanThunk;
    ops->alloc_scratch = &AppleD5500UserClient::AllocScratchThunk;
    ops->free_scratch = &AppleD5500UserClient::FreeScratchThunk;
    ops->log = &AppleD5500UserClient::LogThunk;
    ops->now_us = &AppleD5500UserClient::NowUsThunk;
    ops->on_frame_perf = &AppleD5500UserClient::OnFramePerfThunk;
    /* v152: zero-copy is a boot choice, not a per-session one. With `dagu-video-zc=0` these stay
     * null, the core's zc_capable check fails, and every frame takes the classic internal-OPB +
     * CopyIris2Nv12ToSurface path exactly as in v151. */
    if (dagu_video::ZeroCopyEnabled() != FALSE) {
        ops->map_surface_iova = &AppleD5500UserClient::MapSurfaceIovaThunk;
        ops->unmap_surface_iova = &AppleD5500UserClient::UnmapSurfaceIovaThunk;
        ops->decode_frame_external = &AppleD5500UserClient::DecodeFrameExternalThunk;
    }
}

/* ------------------------------------------------------------------------------------------- */
/* v139 bring-up telemetry                                                                     */
/* ------------------------------------------------------------------------------------------- */
/* These helpers answer the three questions a real-device log has to answer for videocodecd:
 * what did sel0 ask for (codec/geometry/ring surface), which slots did sel3 register, and what do
 * the first sel2 frames look like. Every field is read only after the matching structure-size
 * check, so a client that sends a short buffer is logged as zeros rather than dereferenced. */
void AppleD5500UserClient::LogSel0Telemetry(const IOExternalMethodArguments *arguments, INT32 rc)
{
    UINT32 codec = 0u;
    UINT32 width = 0u;
    UINT32 height = 0u;
    UINT32 ring_id = 0u;
    UINT32 init_bytes = 0u;
    UINT32 nal = 0u;
    UINT32 sid = 0u;
    UINT32 ring_surf = 0u;
    /* v144：把 `CreateDecodeDeviceOut +0x30/+0x3C/+0x40`（chroma_format_idc、px_w、px_h）
     * 读回来打出去。这三个数是 iPhone/iPad 端会不会拿到 `'L008'` 的直接判据：
     * H.264/H.265 的 4:2:0 8-bit 流在这里必须看到 `+0x30 == 1`。全零 = 位置没填
     * （v143 的黑屏 bug），非零但不是 1 = 流本身不是 4:2:0。 */
    UINT32 chroma = 0u;
    UINT32 px_w = 0u;
    UINT32 px_h = 0u;
    BOOL short_buffers = FALSE;

    if (arguments->structureInput != nullptr &&
        arguments->structureInputSize >= sizeof(d5500::CreateDecodeDeviceIn)) {
        const d5500::CreateDecodeDeviceIn *in =
            static_cast<const d5500::CreateDecodeDeviceIn *>(arguments->structureInput);
        codec = static_cast<UINT32>(in->codecType);
        width = in->width;
        height = in->heightAligned16;
        ring_id = in->ringSurfaceId;
        init_bytes = in->streamInitBytesAndNalLen & 0x00FFFFFFu; /* 低 24 位 = ring 有效字节 */
        nal = in->nalLengthSize;
    } else {
        short_buffers = TRUE;
    }
    if (arguments->structureOutput != nullptr &&
        arguments->structureOutputSize >= sizeof(d5500::CreateDecodeDeviceOut)) {
        const d5500::CreateDecodeDeviceOut *out =
            static_cast<const d5500::CreateDecodeDeviceOut *>(arguments->structureOutput);
        sid = out->sessionId;
        /* 逐字节小端读 +0x30/+0x3C/+0x40：block_010 是 UINT8[0x30]，按 UINT32* 取会
         * 违反 strict aliasing（也依赖 4 字节对齐），这里三个字节拼一个数。 */
        chroma = static_cast<UINT32>(out->block_010[0x20]) |
                 (static_cast<UINT32>(out->block_010[0x21]) << 8) |
                 (static_cast<UINT32>(out->block_010[0x22]) << 16) |
                 (static_cast<UINT32>(out->block_010[0x23]) << 24);
        px_w = static_cast<UINT32>(out->block_010[0x2C]) |
               (static_cast<UINT32>(out->block_010[0x2D]) << 8) |
               (static_cast<UINT32>(out->block_010[0x2E]) << 16) |
               (static_cast<UINT32>(out->block_010[0x2F]) << 24);
        px_h = out->field_040;
    } else {
        short_buffers = TRUE;
    }
    if (session_ != nullptr) {
        ring_surf = session_->ring_surface_size();
    }

    if (short_buffers == FALSE) {
        dagu_video::Device()->Log(
            "[vid] d5500 sel0 codec=%u %ux%u ring_id=%u ring_surf=%u init=%u nal=%u"
            " -> rc=%d sid=%u chroma=%u px=%ux%u",
            codec, width, height, ring_id, ring_surf, init_bytes, nal, static_cast<int>(rc), sid,
            chroma, px_w, px_h);
        return;
    }
    dagu_video::Device()->Log(
        "[vid] d5500 sel0 codec=%u %ux%u ring_id=%u ring_surf=%u init=%u nal=%u -> rc=%d sid=%u"
        " chroma=%u px=%ux%u (buffers short: in=%u/%u out=%u/%u)",
        codec, width, height, ring_id, ring_surf, init_bytes, nal, static_cast<int>(rc), sid,
        chroma, px_w, px_h,
        static_cast<unsigned>(arguments->structureInputSize),
        static_cast<unsigned>(sizeof(d5500::CreateDecodeDeviceIn)),
        static_cast<unsigned>(arguments->structureOutputSize),
        static_cast<unsigned>(sizeof(d5500::CreateDecodeDeviceOut)));
}

void AppleD5500UserClient::LogSel3Telemetry(const IOExternalMethodArguments *arguments, INT32 rc)
{
    /* fetched before the value is compared so the count saturates naturally on a UINT32 wrap */
    const UINT32 seen = (UINT32)__atomic_fetch_add(&sel3_logs_, 1u, __ATOMIC_RELAXED);
    if (seen >= kSel3LogLimit && rc == dagu_video::kD5500Ok) {
        return;
    }
    UINT32 slot = 0u;
    UINT32 id = 0u;
    if (arguments->structureInput != nullptr &&
        arguments->structureInputSize >= sizeof(d5500::MapPixelBufferIn)) {
        const d5500::MapPixelBufferIn *in =
            static_cast<const d5500::MapPixelBufferIn *>(arguments->structureInput);
        slot = in->slot;
        id = in->ioSurfaceId;
    }
    dagu_video::Device()->Log("[vid] d5500 sel3 slot=%u id=%u -> rc=%d", slot, id,
                              static_cast<int>(rc));
    if (rc != dagu_video::kD5500Ok || session_ == nullptr) {
        return;
    }
    /* v142：注册成功时把该槽**真实的** IOSurface 几何打出来。iPadOS 1080p 的 `rc=-9`
     * 就是"目标几何从日志里看不出来"才拖了一版，以后一眼就能判断 surface 是不是
     * compressed/tiled（fmt）或 plane alloc 有没有越过 size。
     * 仍然受 first-4-per-client 预算约束（上面的 seen >= kSel3LogLimit 已经 return 过）。 */
    const dagu_video::MappedSurface *ms = session_->pool_slot(slot);
    if (ms == nullptr) {
        return;
    }
    dagu_video::Device()->Log(
        "[vid] d5500 sel3 slot=%u id=%u -> rc=0 sz=%u fmt=0x%08x pl=%u"
        " p0=(%ux%u bpr=%u off=%u alloc=%u) p1=(%ux%u bpr=%u off=%u alloc=%u)",
        static_cast<unsigned>(slot), static_cast<unsigned>(id), static_cast<unsigned>(ms->size),
        static_cast<unsigned>(ms->pixel_format), static_cast<unsigned>(ms->plane_count),
        static_cast<unsigned>(ms->planes[0].width), static_cast<unsigned>(ms->planes[0].height),
        static_cast<unsigned>(ms->planes[0].bytes_per_row),
        static_cast<unsigned>(ms->planes[0].offset),
        static_cast<unsigned>(ms->planes[0].alloc_size),
        static_cast<unsigned>(ms->planes[1].width), static_cast<unsigned>(ms->planes[1].height),
        static_cast<unsigned>(ms->planes[1].bytes_per_row),
        static_cast<unsigned>(ms->planes[1].offset),
        static_cast<unsigned>(ms->planes[1].alloc_size));
}

void AppleD5500UserClient::LogSel2Telemetry(const IOExternalMethodArguments *arguments, INT32 rc)
{
    const UINT32 seen = (UINT32)__atomic_fetch_add(&sel2_logs_, 1u, __ATOMIC_RELAXED);

    UINT32 frame = 0u;
    UINT32 slot = 0u;
    UINT32 off = 0u;
    UINT32 len = 0u;
    UINT32 rsz = 0u;
    UINT32 fps = 0u;
    UINT32 drm = 0u;
    UINT32 fence = 0u;
    UINT32 err = 0u;
    if (arguments->structureInput != nullptr &&
        arguments->structureInputSize >= sizeof(d5500::DecodeFrameIn)) {
        const d5500::DecodeFrameIn *in =
            static_cast<const d5500::DecodeFrameIn *>(arguments->structureInput);
        frame = in->frameIndex;
        slot = in->pixelBufferId;
        off = in->ringOffset;
        len = in->bitstreamSize;
        rsz = in->ringSize;
        fps = in->fps;
        drm = in->drmFlags;
        fence = in->enableIOFenceMode;
    }
    if (arguments->structureOutput != nullptr &&
        arguments->structureOutputSize >= sizeof(d5500::DecodeFrameOut)) {
        const d5500::DecodeFrameOut *out =
            static_cast<const d5500::DecodeFrameOut *>(arguments->structureOutput);
        err = out->error;
    }
    if (seen >= kSel2LogLimit && rc == dagu_video::kD5500Ok && err == 0u) {
        return;
    }
    dagu_video::Device()->Log(
        "[vid] d5500 sel2 frame=%u slot=%u off=%u len=%u rsz=%u fps=%u drm=%u fence=%u"
        " -> rc=%d err=0x%x",
        frame, slot, off, len, rsz, fps, drm, fence, static_cast<int>(rc), err);
}

IOReturn AppleD5500UserClient::externalMethod(uint32_t selector,
                                              IOExternalMethodArguments *arguments,
                                              IOExternalMethodDispatch *dispatch,
                                              OSObject *target, void *reference)
{
    (VOID)dispatch;
    (VOID)target;
    (VOID)reference;

    if (arguments == nullptr) {
        return kIOReturnBadArgument;
    }
    if (static_cast<UINT32>(selector) >= kSelectorCount) {
        dagu_video::Device()->Log("[vid] AppleD5500 selector %u out of range",
                                  static_cast<unsigned>(selector));
        return kIOReturnUnsupported;
    }
    if (lock_ == nullptr) {
        return kIOReturnNotReady;
    }

    IOLockLock(lock_);

    const UINT32 sel = static_cast<UINT32>(selector);
    UINT64 sel7_cb = 0ull;
    UINT64 sel7_refcon = 0ull;
    UINT32 sel7_has_wake = 0u;

    /* kSelSetCallback is the one selector Apple's client sends before any device exists, and its
     * output buffer is mandatory in the kext (structureOutput == NULL -> kIOReturnError). */
    if (sel == d5500::kSelSetCallback) {
        if (arguments->structureOutput == nullptr ||
            arguments->structureOutputSize < sizeof(d5500::SetCallbackOut)) {
            if (arguments->asyncWakePort != MACH_PORT_NULL) {
                (VOID)IOUserClient::releaseNotificationPort(arguments->asyncWakePort);
            }
            IOLockUnlock(lock_);
            dagu_video::Device()->Log("[vid] AppleD5500 sel7: output buffer missing/short");
            return kIOReturnError;
        }
    }

    if (session_inited_ == FALSE && EnsureSession() == FALSE) {
        if (sel == d5500::kSelSetCallback && arguments->asyncWakePort != MACH_PORT_NULL) {
            (VOID)IOUserClient::releaseNotificationPort(arguments->asyncWakePort);
        }
        IOLockUnlock(lock_);
        return kIOReturnNotReady;
    }

    /* kext 0x63635a0/5c0: sel7 requires asyncReference + asyncWakePort when called asynchronously.
     * Userspace (H264H8.videodecoder _AddIODispatcherToRunLoop) passes an all-zero reference[8]
     * and puts {FrameDone, receiver} in SetCallbackIn, so we MUST install them via
     * IOUserClient::setAsyncReference64() (kext 0x63635d4) or CFMachPort jumps to 0x0! */
    if (sel == d5500::kSelSetCallback &&
        arguments->structureInput != nullptr &&
        arguments->structureInputSize >= sizeof(d5500::SetCallbackIn)) {
        const d5500::SetCallbackIn *const cb_in =
            static_cast<const d5500::SetCallbackIn *>(arguments->structureInput);
        sel7_cb = cb_in->callback;
        sel7_refcon = cb_in->refCon;
    }

    /* v152: remember the stream's frame rate for the kona OPP estimate. Userland sends it in every
     * sel2; a zero (unset) keeps the last known value. Read under lock_ so the thunk below (which
     * runs on this same thread, under g_hw_lock) always sees a consistent value. */
    if (sel == d5500::kSelDecodeFrame && arguments->structureInput != nullptr &&
        arguments->structureInputSize >= sizeof(d5500::DecodeFrameIn)) {
        const d5500::DecodeFrameIn *const in =
            static_cast<const d5500::DecodeFrameIn *>(arguments->structureInput);
        if (in->fps != 0u) {
            last_fps_ = in->fps;
        }
    }

    const INT32 rc = session_->Dispatch(sel, arguments->structureInput,
                                       static_cast<UINT32>(arguments->structureInputSize),
                                       arguments->structureOutput,
                                       static_cast<UINT32>(arguments->structureOutputSize),
                                       static_cast<VOID *>(task_));

    if (sel == d5500::kSelSetCallback) {
        if (rc == dagu_video::kD5500Ok &&
            arguments->asyncReference != nullptr &&
            arguments->asyncReferenceCount > 0u &&
            arguments->asyncWakePort != MACH_PORT_NULL) {
            ZeroBytes(static_cast<VOID *>(async_ref_), sizeof(async_ref_));
            const UINT32 copy_cnt = (arguments->asyncReferenceCount < kOSAsyncRef64Count)
                                        ? arguments->asyncReferenceCount
                                        : static_cast<UINT32>(kOSAsyncRef64Count);
            for (UINT32 i = 0u; i < copy_cnt; ++i) {
                async_ref_[i] = arguments->asyncReference[i];
            }
            IOUserClient::setAsyncReference64(
                async_ref_, arguments->asyncWakePort,
                static_cast<mach_vm_address_t>(sel7_cb),
                static_cast<io_user_reference_t>(sel7_refcon));
            has_async_ref_ = TRUE;
            sel7_has_wake = 1u;
        } else if (arguments->asyncWakePort != MACH_PORT_NULL) {
            /* Balance the send right XNU handed to externalMethod on rejected/unregistered sel7. */
            (VOID)IOUserClient::releaseNotificationPort(arguments->asyncWakePort);
        }
    }

    if (sel == d5500::kSelDecodeFrame) {
        /* v151: a frame is only a success when the selector returned kD5500Ok AND the ABI's own
         * DecodeFrameOut::error is 0. The core can accept a submission and still report a decode
         * error there (e.g. the firmware's FBD carries an error), and counting that as a good frame
         * made `video.status` err= understate real failures. A short/missing output buffer leaves
         * error at 0 -- the core refuses that shape earlier with a non-Ok rc anyway. */
        BOOL frame_ok = (rc == dagu_video::kD5500Ok) ? TRUE : FALSE;
        UINT32 frame_error = 0u;
        if (frame_ok != FALSE && arguments->structureOutput != nullptr &&
            arguments->structureOutputSize >= sizeof(d5500::DecodeFrameOut)) {
            const d5500::DecodeFrameOut *const out =
                static_cast<const d5500::DecodeFrameOut *>(arguments->structureOutput);
            frame_error = out->error;
        }
        if (frame_ok != FALSE && frame_error == 0u) {
            (void)__atomic_add_fetch(&g_frames, 1u, __ATOMIC_RELAXED);
        } else {
            (void)__atomic_add_fetch(&g_errors, 1u, __ATOMIC_RELAXED);
        }
    }

    IOLockUnlock(lock_);

    /* v139 bring-up read-out (never under lock_ : the log sink has its own serialisation). */
    if (sel == d5500::kSelSetCallback) {
        dagu_video::Device()->Log("[vid] d5500 sel7 cb=0x%llx refcon=0x%llx wake=%u -> rc=%d",
                                  static_cast<unsigned long long>(sel7_cb),
                                  static_cast<unsigned long long>(sel7_refcon),
                                  static_cast<unsigned>(sel7_has_wake), static_cast<int>(rc));
    } else if (sel == d5500::kSelCreateDecodeDevice) {
        LogSel0Telemetry(arguments, rc);
    } else if (sel == d5500::kSelMapPixelBuffer) {
        LogSel3Telemetry(arguments, rc);
    } else if (sel == d5500::kSelDecodeFrame) {
        LogSel2Telemetry(arguments, rc);
    }

    const IOReturn result = MapSessionReturn(rc);
    if (result != kIOReturnSuccess) {
        /* One line per failure: the console's `video.status` shows the counters, this shows which
         * selector and which code, which is what a bring-up reader needs. */
        dagu_video::Device()->Log("[vid] AppleD5500 sel%u rc=%d -> 0x%08x", static_cast<unsigned>(sel),
                                  static_cast<int>(rc), static_cast<unsigned>(result));
    }
    return result;
}

IOReturn AppleD5500UserClient::clientClose()
{
    if (lock_ != nullptr) {
        IOLockLock(lock_);
        if (session_ != nullptr) {
            session_->Teardown();
        }
        if (has_async_ref_ != FALSE) {
            /* Balance the wake-port reference the async method call took (IOUserClient.h:371). */
            (VOID)IOUserClient::releaseAsyncReference64(async_ref_);
            has_async_ref_ = FALSE;
        }
        IOLockUnlock(lock_);
    }
    dagu_video::Device()->Log("[vid] AppleD5500 client close (session %u)", (unsigned)session_id_);
    terminate();
    return kIOReturnSuccess;
}

void AppleD5500UserClient::stop(IOService *provider)
{
    if (lock_ != nullptr) {
        IOLockLock(lock_);
        if (session_ != nullptr) {
            session_->Teardown();
        }
        if (has_async_ref_ != FALSE) {
            (VOID)IOUserClient::releaseAsyncReference64(async_ref_);
            has_async_ref_ = FALSE;
        }
        IOLockUnlock(lock_);
    }
    if (counted_active_ != FALSE) {
        counted_active_ = FALSE;
        (void)__atomic_sub_fetch(&g_active, 1u, __ATOMIC_RELAXED);
    }
    IOUserClient::stop(provider);
}

void AppleD5500UserClient::free()
{
    if (session_ != nullptr) {
        /* Teardown already ran in clientClose()/stop(); this only returns the block. */
        IOFree(static_cast<void *>(session_),
               static_cast<vm_size_t>(sizeof(dagu_video::AppleD5500Session)));
        session_ = nullptr;
    }
    if (lock_ != nullptr) {
        IOLockFree(lock_);
        lock_ = nullptr;
    }
    IOUserClient::free();
}

/* ---- D5500BackendOps: the only place this file touches hardware --------------------------- */

INT32 AppleD5500UserClient::OpenSessionThunk(VOID *ctx, UINT32 codec_type, UINT32 width,
                                             UINT32 height, UINT32 *out_session_id)
{
    AppleD5500UserClient *const self = static_cast<AppleD5500UserClient *>(ctx);
    if (self == nullptr || out_session_id == nullptr) {
        return dagu_video::kD5500ErrInvalidArg;
    }
    /* v140：ABI codec 是 Apple 的 FourCC 枚举（2 = 'avc1' H.264，3 = 'hvc1' HEVC；
     * 0='h264' / 1='mp4v' 被 kext 拒绝）。固件要的是 HFI id，逐值显式映射，
     * 不再用 bit0 猜。 */
    UINT32 hfi_codec = 0u;
    if (d5500::CodecIsH264(codec_type) != FALSE) {
        hfi_codec = iris2::codec::kH264;
    } else if (d5500::CodecIsHevc(codec_type) != FALSE) {
        hfi_codec = iris2::codec::kHevc;
    } else {
        dagu_video::Device()->Log(
            "[vid] d5500: open rejected codec=%u (expected avc1=2 or hvc1=3)",
            (unsigned)codec_type);
        return dagu_video::kD5500AbiUnsupportedDrm;
    }

    /* v148：按分辨率决定 ETB 输入 floor，不再一律钉死 1 MiB。
     *
     * ≤1080p：v140 的结论不变 —— 真实 H.264 IDR access unit 只有 100-400 KiB，
     * kRunnerDefaultInputFloor = 1 MiB（Iris2Device::PrepareBuffers() 再以 64 KiB 为下限、
     * 按 4 KiB 对齐分配 in_count=2 个 ETB）足够，这里显式钉住，避免将来默认值被调小后
     * 超长 IDR 静默变成 kRunnerErrInputTooLarge。**不**给 720p/1080p 抬 floor：那会让每次
     * open 多占约 15 MiB DMA（in_count=2 × 7-8 MiB），而 1080p 用不到。
     *
     * >1080p（含 4K / 4K DCI，按 >1920 或 >1088 判定）：4K 输入 access unit 可达 8.44 MiB
     * （80-100 Mbps HEVC IDR），1 MiB 必然 kRunnerErrInputTooLarge。改用 Host 侧与固件同源的
     * dagu_video::ComputeDecodeInputSize()（core/Iris2BufferCalc.h，逐字对照
     * msm_vidc_calculate_dec_input_frame_size()）：4K H.264 = 7,077,888 B，
     * 4K HEVC = 8,847,360 B（HEVC/Vp9 再加 25% 10bit 上限）。与默认 floor 取 max（公式本身
     * 已按 4K MB 数取 safe floor，max 只是防御），再以 kScratchCapBytes（10 MiB，回绕暂存
     * 缓冲的硬上界）封顶，防止异常分辨率把 floor 抬到暂存上限之上、让 wrap 路径必失败。 */
    UINT32 input_floor = dagu_video::kRunnerDefaultInputFloor;
    if (width > 1920u || height > 1088u) {
        const BOOL hevc = (hfi_codec == iris2::codec::kHevc);
        input_floor = dagu_video::ComputeDecodeInputSize(width, height, hevc);
        if (input_floor < dagu_video::kRunnerDefaultInputFloor) {
            input_floor = dagu_video::kRunnerDefaultInputFloor;
        }
        if (input_floor > kScratchCapBytes) {
            input_floor = kScratchCapBytes;
        }
    }
    self->runner_.SetInputFloor(input_floor);

    /* v152: the OPB strategy is chosen with the session, because Iris2Device::ConfigureDecode()
     * decides the internal slot count from it. Zero-copy on: declare the usual OPB count to the
     * firmware but allocate ONE internal fallback slot, and present the caller's IOVA per frame.
     * `dagu-video-zc=0`: the proven internal pool, byte-for-byte the v151 behaviour. */
    const BOOL zc_opb = dagu_video::ZeroCopyEnabled();

    /* v154: the slow half of a 4K open - the DPB/OPB/SCRATCH pageable allocations, the
     * zero-fill, the cache clean and the per-page PA extraction, 680-1038 ms measured on
     * hardware - happens HERE, before the global hardware lock is taken.  It touches neither
     * Iris2Smmu nor the HFI queues, so a session being opened no longer stalls a stream that
     * is already decoding (`map=66023/1038630` in the v153 trace was exactly that queueing).
     * OpenFinish() below then only maps the prepared pages and talks to the firmware. */
    const INT32 prc = self->runner_.OpenBegin(hfi_codec, width, height, zc_opb);
    if (prc != dagu_video::kRunnerOk) {
        dagu_video::Device()->Log("[vid] d5500: open begin codec=0x%x %ux%u failed rc=%d",
                                  (unsigned)hfi_codec, (unsigned)width, (unsigned)height,
                                  static_cast<int>(prc));
        return dagu_video::kD5500ErrError;
    }

    /* v154: `lock_us` is the whole time the global hardware lock is held for this open.  It
     * must be milliseconds now (SESSION_INIT + SET_PROPERTY + MapScatter + LOAD/START), not the
     * 620-1051 ms a v153 open blocked its siblings for. */
    const UINT64 lock_t0 = NowUsThunk(ctx);
    HwLockAcquire();
    UINT32 hfi_sid = 0u;
    UINT32 active_hw = 0u;
    const INT32 rc = self->runner_.OpenFinish();
    const UINT64 lock_t1 = NowUsThunk(ctx);
    if (rc == dagu_video::kRunnerOk) {
        self->hw_session_open_ = TRUE;
        self->open_width_ = width;
        self->open_height_ = height;
        self->session_id_ = __atomic_add_fetch(&g_next_session_id, 1u, __ATOMIC_RELAXED);
        *out_session_id = self->session_id_;
        hfi_sid = (self->runner_.session() != nullptr) ? self->runner_.session()->sid : 0u;
        active_hw = dagu_video::Device()->ActiveSessionCount();
        /* v151..v153: the corner follows the kona estimate; Iris2Device::ActiveSessionCount()
         * under g_hw_lock is the single source of truth for concurrent open sessions. The
         * call cannot fail the session: a refused vote only logs. 30 fps is the header-only
         * estimate; the per-frame calls refine it as soon as real access units arrive. */
        dagu_video::AutoOppOnSessionOpen(width, height, 30u);
    }
    HwLockRelease();

    if (rc != dagu_video::kRunnerOk) {
        dagu_video::Device()->Log("[vid] d5500: open codec=0x%x %ux%u failed rc=%d",
                                  (unsigned)hfi_codec, (unsigned)width, (unsigned)height,
                                  static_cast<int>(rc));
        return dagu_video::kD5500ErrError;
    }
    dagu_video::Device()->Log("[vid] d5500: session %u open sid=%u active=%u codec=0x%x %ux%u in=%u "
                              "lock_us=%u",
                              (unsigned)self->session_id_, (unsigned)hfi_sid, (unsigned)active_hw,
                              (unsigned)hfi_codec, (unsigned)width, (unsigned)height,
                              (unsigned)self->runner_.input_capacity(),
                              (unsigned)((lock_t1 >= lock_t0)
                                             ? static_cast<UINT32>(lock_t1 - lock_t0)
                                             : 0u));

    /* v153: one-shot pmap cache-attribute probe of ring_surface_ so bring-up logs record the
     * exact hardware WIMG attribute of the bitstream ring without touching the frame hot path. */
    if (self->session_ != nullptr && self->session_->ring_surface().valid &&
        __atomic_exchange_n(&g_ring_attr_logged, 1u, __ATOMIC_RELAXED) == 0u) {
        const dagu_video::MappedSurface &rs = self->session_->ring_surface();
        const UINT32 ring_cap = (rs.size + 4095u) / 4096u;
        if (ring_cap > 0u && ring_cap <= kZcMaxSurfPages) {
            const vm_size_t bytes = static_cast<vm_size_t>(ring_cap) * sizeof(UINT64);
            UINT64 *ring_pas = static_cast<UINT64 *>(IOMalloc(bytes));
            if (ring_pas != nullptr) {
                UINT32 ring_cnt = 0u;
                if (self->surface_bridge_.ExtractPhysPages(&rs, ring_pas, ring_cap, &ring_cnt) ==
                    dagu_video::kSurfaceOk) {
                    UINT32 ring_attr = 0u;
                    const BOOL ring_nc =
                        self->surface_bridge_.PagesAreUncached(ring_pas, ring_cnt, &ring_attr);
                    dagu_video::Device()->Log("[vid] ring attr=0x%x pages=%u uncached=%u",
                                              (unsigned)ring_attr, (unsigned)ring_cnt,
                                              (unsigned)(ring_nc ? 1u : 0u));
                }
                IOFree(ring_pas, bytes);
            }
        }
    }
    return dagu_video::kD5500Ok;
}

INT32 AppleD5500UserClient::DecodeFrameThunk(VOID *ctx, const UINT8 *annexb, UINT32 annexb_len,
                                             UINT32 frame_index,
                                             dagu_video::DecodedNv12View *out_frame)
{
    AppleD5500UserClient *const self = static_cast<AppleD5500UserClient *>(ctx);
    if (self == nullptr || out_frame == nullptr || annexb == nullptr || annexb_len == 0u) {
        return dagu_video::kD5500ErrInvalidArg;
    }
    /* The runner hands out an OPB slot and KEEPS it until ReleaseFrame(opb_slot); the slot number
     * is what the core stores as the cookie, so release is a straight pass-through. */
    dagu_video::RunnerDecodedFrame view = {};
    HwLockAcquire();
    const INT32 rc =
        self->runner_.DecodeFrame(annexb, annexb_len, frame_index, kDecodeTimeoutMs, &view);
    if (rc == dagu_video::kRunnerOk) {
        /* v152: per-frame kona OPP refinement, still under g_hw_lock (the same lock Open/Close
         * use). The estimate only ever raises the corner and the steady state is two compares, so
         * a stream that already sits on the right corner pays nothing here. Geometry prefers the
         * decoded frame (post-SPS) and falls back to the geometry the session opened with. */
        dagu_video::AutoOppOnDecodeFrame(
            (view.width != 0u) ? view.width : self->open_width_,
            (view.height != 0u) ? view.height : self->open_height_, self->last_fps_,
            annexb_len);
    }
    HwLockRelease();

    /* Budgeted success logging + unconditional failure logging. The rc alone used to be logged
     * ("failed rc=%d"), which cannot tell a firmware timeout apart from an ETB that was never
     * consumed; the geometry the runner reports is what the copy path needs to be checked against. */
    const UINT32 seen = (UINT32)__atomic_fetch_add(&self->decode_logs_, 1u, __ATOMIC_RELAXED);
    if (rc != dagu_video::kRunnerOk) {
        dagu_video::Device()->Log(
            "[vid] d5500: decode frame=%u len=%u -> rc=%d (%ux%u)",
            (unsigned)frame_index, (unsigned)annexb_len, static_cast<int>(rc),
            (unsigned)view.width, (unsigned)view.height);
        return dagu_video::kD5500ErrError;
    }
    if (seen < kDecodeLogLimit) {
        dagu_video::Device()->Log(
            "[vid] d5500: decode frame=%u len=%u -> rc=%d (%ux%u)",
            (unsigned)frame_index, (unsigned)annexb_len, static_cast<int>(rc),
            (unsigned)view.width, (unsigned)view.height);
    }
    /* v152: a completed frame through the internal OPB + CopyIris2Nv12ToSurface path. That is the
     * `dagu-video-zc=0` boot and also every surface the zero-copy planner refused (portrait bpr,
     * 'L008', 10-bit ...), which is exactly what `video.status`' fallbacks counter is for. */
    dagu_video::RecordZeroCopyStat(FALSE);
    out_frame->va = view.va;
    out_frame->size = view.size;
    out_frame->y_stride = view.y_stride;
    out_frame->y_scanlines = view.y_scanlines;
    out_frame->width = view.width;
    out_frame->height = view.height;
    out_frame->cookie = view.opb_slot;
    return dagu_video::kD5500Ok;
}

/* ---- v152 zero-copy NV12: foreign-surface SMMU mapping + direct decode ----------------------- */

/* Map one IOSurface's 4 KiB pages into the SMMU in NV12_128 layout and hand the core the IOVA.
 *
 * Everything that can refuse without touching hardware refuses first (PlanZeroCopyNv12_128 and the
 * page-count ceiling), so an incompatible surface never allocates, never maps, and never leaves
 * anything behind for the unmap path to clean up. The two PA tables live only inside this call:
 * Iris2Device::MapExternalPages() copies the PA list into its own SMMU tables, so IOFree()ing them
 * right after is the documented contract (same shape as the SG session buffers).
 *
 * The first dc civac over the surface is mandatory, not an optimisation: the surface's cache lines
 * are dirty from the zero-fill that allocated it, and an eviction after IRIS2 has DMA'd into those
 * pages would write the zeros back over the decoded frame. */
INT32 AppleD5500UserClient::MapSurfaceIovaThunk(VOID *ctx, const dagu_video::MappedSurface *s,
                                                UINT32 coded_w, UINT32 coded_h, UINT32 *out_iova,
                                                UINT32 *out_pages, UINT32 *out_bytes)
{
    AppleD5500UserClient *const self = static_cast<AppleD5500UserClient *>(ctx);
    if (self == nullptr || s == nullptr || out_iova == nullptr || out_pages == nullptr ||
        out_bytes == nullptr) {
        return dagu_video::kD5500ErrInvalidArg;
    }

    dagu_video::ZeroCopyPlan plan;
    if (!dagu_video::PlanZeroCopyNv12_128(*s, coded_w, coded_h, &plan)) {
        const UINT32 seen = (UINT32)__atomic_fetch_add(&g_zc_skip_logs, 1u, __ATOMIC_RELAXED);
        if (seen < kZcLogLimit) {
            dagu_video::Device()->Log(
                "[vid] zc skip %ux%u fmt=0x%08x bpr=%u p0=%u p1=%u sz=%u", (unsigned)coded_w,
                (unsigned)coded_h, (unsigned)s->pixel_format,
                (unsigned)s->planes[0].bytes_per_row, (unsigned)s->planes[0].offset,
                (unsigned)s->planes[1].offset, (unsigned)s->size);
        }
        return dagu_video::kD5500ErrUnsupported;
    }

    /* One extra page covers a surface whose length is not a whole number of pages. The ceiling is
     * a defence against a bogus geometry, not a hardware limit (see kZcMaxSurfPages). */
    const UINT32 surf_cap = (s->size + 4095u) / 4096u + 1u;
    if (surf_cap > kZcMaxSurfPages || plan.total_pages > kZcMaxSurfPages) {
        dagu_video::Device()->Log("[vid] zc skip %ux%u: %u pages over the %u ceiling",
                                  (unsigned)coded_w, (unsigned)coded_h,
                                  (unsigned)((surf_cap > plan.total_pages) ? surf_cap
                                                                           : plan.total_pages),
                                  (unsigned)kZcMaxSurfPages);
        return dagu_video::kD5500ErrUnsupported;
    }

    dagu_video::Iris2Device *const dev = dagu_video::Device();
    if (dev == nullptr) {
        return dagu_video::kD5500ErrNotReady;
    }

    const UINT64 map_t0 = NowUsThunk(ctx);
    const vm_size_t surf_bytes = static_cast<vm_size_t>(surf_cap) * sizeof(UINT64);
    const vm_size_t out_bytes_alloc = static_cast<vm_size_t>(plan.total_pages) * sizeof(UINT64);
    UINT64 *surf_pas = nullptr;
    UINT64 *out_pas = nullptr;
    UINT32 out_cnt = 0u;
    UINT32 iova = 0u;
    INT32 rc = dagu_video::kD5500Ok;
    BOOL skip_invclean = false;
    /* v154: `smmu_us` is the MapExternalPages() call alone (the page-table writes), `lock_us`
     * is everything spent inside g_hw_lock - including any wait for another session's open -
     * so the two can never be confused in a `video.perf` post-mortem. */
    UINT32 smmu_us = 0u;
    UINT32 lock_us = 0u;

    /* v154: SPLIT THE LOCK.  Everything that only reads THIS surface's own pages - the two
     * IOMalloc()ed PA tables, ExtractPhysPages(), BuildZeroCopyPaTable(), the pmap
     * cache-attribute probe and the mandatory `dc civac` - runs with g_hw_lock RELEASED.
     * None of it touches Iris2Smmu or the HFI queues; the v153 trace (map=66023/1038630 us)
     * is exactly what holding the lock across it cost a new session's open.  Only
     * Iris2Device::MapExternalPages() (the SMMU page-table writes) takes the lock, and that
     * is micro- to low-milliseconds.  Lock order stays lock_ -> g_hw_lock.
     *
     * DummyPagePa() is written once during bring-up and never cleared, but reading it under a
     * microsecond-long lock keeps that invariant obvious instead of incidental. */
    HwLockAcquire();
    const UINT64 dummy_pa = dev->DummyPagePa();
    HwLockRelease();
    if (dummy_pa == 0u) {
        dagu_video::Device()->Log("[vid] zc skip %ux%u: no dummy page (SMMU transport not ready)",
                                  (unsigned)coded_w, (unsigned)coded_h);
        return dagu_video::kD5500ErrNotReady;
    }
    surf_pas = static_cast<UINT64 *>(IOMalloc(surf_bytes));
    out_pas = static_cast<UINT64 *>(IOMalloc(out_bytes_alloc));
    if (surf_pas == nullptr || out_pas == nullptr) {
        rc = dagu_video::kD5500ErrNoMemory;
    } else {
        UINT32 surf_cnt = 0u;
        rc = self->surface_bridge_.ExtractPhysPages(s, surf_pas, surf_cap, &surf_cnt);
        if (rc == dagu_video::kSurfaceOk) {
            rc = dagu_video::BuildZeroCopyPaTable(plan, surf_pas, surf_cnt, dummy_pa, out_pas,
                                                  plan.total_pages, &out_cnt);
        }
        if (rc == dagu_video::kSurfaceOk) {
            /* v153: fail-closed `dc civac` skip when pmap confirms every kernel-managed DRAM page
             * of this IOSurface is VM_MEM_NOT_CACHEABLE (saves ~4.5-5.5 ms/slot on 4K). Setting
             * `dagu-video-invclean-gate=0` forces the unconditional v152 `dc civac`. */
            UINT32 sample_attr = 0u;
            const BOOL inv_gate = dagu_video::ZeroCopyInvCleanGateEnabled();
            if (inv_gate) {
                skip_invclean =
                    self->surface_bridge_.PagesAreUncached(surf_pas, surf_cnt, &sample_attr);
            }
            if (!skip_invclean) {
                self->surface_bridge_.InvalidateCleanRange(s->va, s->size);
                /* v154: the v153 trace showed `invskip=33/72` - 39 maps still ran the full
                 * civac - while only the FIRST map ever printed its attribute, and only when
                 * the gate had been consulted (so `gate=0` printed nothing useful).  Log the
                 * first few maps that actually take the civac branch with the attribute the
                 * probe returned: one boot is then enough to tell "gate disabled" from "this
                 * pool really is cacheable". */
                const UINT32 miss =
                    (UINT32)__atomic_fetch_add(&g_zc_pool_miss_logged, 1u, __ATOMIC_RELAXED);
                if (miss < kZcPoolMissLogLimit) {
                    dagu_video::Device()->Log(
                        "[vid] zc pool miss attr=0x%x pages=%u gate=%u", (unsigned)sample_attr,
                        (unsigned)surf_cnt, (unsigned)(inv_gate ? 1u : 0u));
                }
            }
            dagu_video::RecordZeroCopyInvCleanStat(skip_invclean);
            if (__atomic_exchange_n(&g_zc_pool_attr_logged, 1u, __ATOMIC_RELAXED) == 0u) {
                dagu_video::Device()->Log(
                    "[vid] zc pool attr=0x%x pages=%u gate=%u skip_civac=%u",
                    (unsigned)sample_attr, (unsigned)surf_cnt,
                    (unsigned)(inv_gate ? 1u : 0u), (unsigned)(skip_invclean ? 1u : 0u));
            }
            /* The only part that must be serialised: the SMMU page tables. */
            const UINT64 lock_t0 = NowUsThunk(ctx);
            HwLockAcquire();
            const UINT64 smmu_t0 = NowUsThunk(ctx);
            rc = dev->MapExternalPages(out_pas, out_cnt, &iova);
            const UINT64 smmu_t1 = NowUsThunk(ctx);
            HwLockRelease();
            const UINT64 lock_t1 = NowUsThunk(ctx);
            if (smmu_t1 >= smmu_t0) {
                smmu_us = static_cast<UINT32>(smmu_t1 - smmu_t0);
            }
            if (lock_t1 >= lock_t0) {
                lock_us = static_cast<UINT32>(lock_t1 - lock_t0);
            }
            if (rc == dagu_video::kDevOk && iova == 0u) {
                rc = dagu_video::kD5500ErrError;
            }
        }
    }
    if (surf_pas != nullptr) {
        IOFree(surf_pas, surf_bytes);
    }
    if (out_pas != nullptr) {
        IOFree(out_pas, out_bytes_alloc);
    }

    if (rc != dagu_video::kD5500Ok) {
        dagu_video::Device()->Log("[vid] zc map failed %ux%u rc=%d", (unsigned)coded_w,
                                  (unsigned)coded_h, static_cast<int>(rc));
        return (rc == dagu_video::kDevOk) ? dagu_video::kD5500ErrError : rc;
    }

    const UINT64 map_t1 = NowUsThunk(ctx);
    const UINT32 map_us = (map_t1 >= map_t0) ? static_cast<UINT32>(map_t1 - map_t0) : 0u;
    /* `map=` stays the CALLER-VISIBLE latency of one surface map (plan + PA build + civac +
     * SMMU writes).  Since v154 only `smmu_us` part of it runs under g_hw_lock, so the counter
     * must not be read as "SMMU time"; the split is in the per-map line below and in `lock_us`
     * (which is the only part that can be inflated by another session's open). */
    (VOID)__atomic_add_fetch(&g_perf_map_count, 1u, __ATOMIC_RELAXED);
    (VOID)__atomic_add_fetch(&g_perf_map_sum, map_us, __ATOMIC_RELAXED);
    AtomicMaxU32(&g_perf_map_max, map_us);

    dagu_video::RecordZeroCopyMapDelta(1);
    const UINT32 seen = (UINT32)__atomic_fetch_add(&g_zc_map_logs, 1u, __ATOMIC_RELAXED);
    if (seen < kZcLogLimit) {
        dagu_video::Device()->Log(
            "[vid] zc map %ux%u -> iova=0x%08x pages=%u (y=%u+%u uv=%u+%u) us=%u smmu_us=%u "
            "lock_us=%u skip_civac=%u",
            (unsigned)coded_w, (unsigned)coded_h, (unsigned)iova, (unsigned)out_cnt,
            (unsigned)plan.y_real_pages, (unsigned)plan.y_dummy_pages,
            (unsigned)plan.uv_real_pages, (unsigned)plan.uv_dummy_pages,
            (unsigned)map_us, (unsigned)smmu_us, (unsigned)lock_us,
            (unsigned)(skip_invclean ? 1u : 0u));
    }
    *out_iova = iova;
    *out_pages = out_cnt;
    *out_bytes = out_cnt * 4096u;
    return dagu_video::kD5500Ok;
}

VOID AppleD5500UserClient::UnmapSurfaceIovaThunk(VOID *ctx, UINT32 iova, UINT32 pages)
{
    if (ctx == nullptr || iova == 0u || pages == 0u) {
        return;
    }
    dagu_video::Iris2Device *const dev = dagu_video::Device();
    if (dev == nullptr) {
        return;
    }
    HwLockAcquire();
    dev->UnmapExternalPages(iova, pages);
    HwLockRelease();
    dagu_video::RecordZeroCopyMapDelta(-1);
}

/* Decode straight into the caller's IOVA. No cache maintenance and no internal OPB slot: the
 * firmware writes the surface's pages and the bridge only bumps the IOSurface seed afterwards. */
INT32 AppleD5500UserClient::DecodeFrameExternalThunk(VOID *ctx, const UINT8 *annexb,
                                                     UINT32 annexb_len, UINT32 frame_index,
                                                     UINT32 ext_iova, UINT32 ext_size,
                                                     UINT32 *out_w, UINT32 *out_h)
{
    AppleD5500UserClient *const self = static_cast<AppleD5500UserClient *>(ctx);
    if (self == nullptr || annexb == nullptr || annexb_len == 0u || ext_iova == 0u) {
        return dagu_video::kD5500ErrInvalidArg;
    }
    UINT32 w = 0u;
    UINT32 h = 0u;
    HwLockAcquire();
    const INT32 rc = self->runner_.DecodeFrameIntoExternal(annexb, annexb_len, frame_index,
                                                           ext_iova, ext_size, &w, &h);
    if (rc == dagu_video::kRunnerOk) {
        /* Same per-frame kona OPP refinement as DecodeFrameThunk, so the zero-copy hot path still
         * drives the dynamic four-corner schedule (4K -> NOM, idle -> LOW_SVS on close). */
        dagu_video::AutoOppOnDecodeFrame((w != 0u) ? w : self->open_width_,
                                        (h != 0u) ? h : self->open_height_, self->last_fps_,
                                        annexb_len);
    }
    HwLockRelease();

    if (rc == dagu_video::kRunnerOk) {
        dagu_video::RecordZeroCopyStat(TRUE);
        if (out_w != nullptr) *out_w = w;
        if (out_h != nullptr) *out_h = h;
        return dagu_video::kD5500Ok;
    }
    if (rc == dagu_video::kRunnerErrSizeMismatch) {
        /* The surface is too small for the geometry the firmware now wants: the core unmaps this
         * surface's SMMU window and decodes the frame through the internal OPB + copy path. */
        dagu_video::Device()->Log(
            "[vid] d5500: zc frame=%u size mismatch -> copy fallback", (unsigned)frame_index);
        return dagu_video::kD5500ErrSizeMismatch;
    }
    dagu_video::Device()->Log("[vid] d5500: zc decode frame=%u len=%u -> rc=%d",
                              (unsigned)frame_index, (unsigned)annexb_len, static_cast<int>(rc));
    return rc;
}

VOID AppleD5500UserClient::ReleaseFrameThunk(VOID *ctx, UINT32 cookie)
{
    AppleD5500UserClient *const self = static_cast<AppleD5500UserClient *>(ctx);
    if (self == nullptr) {
        return;
    }
    /* Re-presents the OPB slot as an FTB. A double release is refused inside the runner. */
    HwLockAcquire();
    self->runner_.ReleaseFrame(cookie);
    HwLockRelease();
}

INT32 AppleD5500UserClient::FlushThunk(VOID *ctx)
{
    AppleD5500UserClient *const self = static_cast<AppleD5500UserClient *>(ctx);
    if (self == nullptr) {
        return dagu_video::kD5500ErrInvalidArg;
    }
    HwLockAcquire();
    const INT32 rc = self->runner_.Flush();
    HwLockRelease();
    return (rc == dagu_video::kRunnerOk) ? dagu_video::kD5500Ok : dagu_video::kD5500ErrError;
}

VOID AppleD5500UserClient::CloseSessionThunk(VOID *ctx)
{
    AppleD5500UserClient *const self = static_cast<AppleD5500UserClient *>(ctx);
    if (self == nullptr) {
        return;
    }
    HwLockAcquire();
    if (self->hw_session_open_ != FALSE) {
        self->runner_.Close();
        self->hw_session_open_ = FALSE;
        /* v153: exact remaining count comes straight from Iris2Device::ActiveSessionCount()
         * under g_hw_lock. AutoOppOnSessionClose(0) resets high-res count and votes LOW_SVS. */
        const UINT32 remaining = dagu_video::Device()->ActiveSessionCount();
        dagu_video::AutoOppOnSessionClose(remaining);
    }
    HwLockRelease();
}

VOID AppleD5500UserClient::NotifyAsyncThunk(VOID *ctx, UINT64 frame_number, UINT64 status,
                                            UINT64 slot)
{
    AppleD5500UserClient *const self = static_cast<AppleD5500UserClient *>(ctx);
    if (self == nullptr || self->has_async_ref_ == FALSE) {
        return;
    }
    /* kext 0x6365350..36c: sendAsyncResult64(ref, kIOReturnSuccess, {frame, status, rec_slot,
     * 0, 0, 0}, 6). status is 0 for plaintext frames; slot is (frameIndex & 0xF), the 0x410
     * completion record index in the ring surface tail. */
    io_user_reference_t async_args[kAsyncArgCount];
    async_args[0] = static_cast<io_user_reference_t>(frame_number);
    async_args[1] = static_cast<io_user_reference_t>(status);
    async_args[2] = static_cast<io_user_reference_t>(slot);
    async_args[3] = 0u;
    async_args[4] = 0u;
    async_args[5] = 0u;
    const IOReturn arc = IOUserClient::sendAsyncResult64(
        self->async_ref_, kIOReturnSuccess, async_args, kAsyncArgCount);
    const UINT32 seen = (UINT32)__atomic_fetch_add(&self->async_logs_, 1u, __ATOMIC_RELAXED);
    if (seen < kAsyncLogLimit || arc != kIOReturnSuccess) {
        dagu_video::Device()->Log(
            "[vid] d5500 async frame=%llu status=%llu slot=%llu -> 0x%08x",
            static_cast<unsigned long long>(frame_number),
            static_cast<unsigned long long>(status),
            static_cast<unsigned long long>(slot), static_cast<unsigned>(arc));
    }
}

VOID AppleD5500UserClient::CacheCleanThunk(VOID *ctx, VOID *va, UINT32 len)
{
    AppleD5500UserClient *const self = static_cast<AppleD5500UserClient *>(ctx);
    if (self == nullptr || self->surface_ops_.cache_clean == nullptr || va == nullptr ||
        len == 0u) {
        return;
    }
    /* dc civac over the written range + dsb sy, straight from the bridge (surface_ops_.ctx is the
     * IOSurfaceRoot the trampoline needs, NOT this client). */
    self->surface_ops_.cache_clean(self->surface_ops_.ctx, va, len);
}

UINT8 *AppleD5500UserClient::AllocScratchThunk(VOID *ctx, UINT32 bytes)
{
    (VOID)ctx;
    if (bytes == 0u) {
        return nullptr;
    }
    if (bytes > kScratchCapBytes) {
        /* Allocating less than asked would overflow the core's scratch_cap_; refuse instead, which
         * makes EnsureScratch() answer kD5500ErrNoMemory and the frame fail closed. */
        dagu_video::Device()->Log("[vid] d5500: scratch request %u > cap %u refused",
                                  (unsigned)bytes, (unsigned)kScratchCapBytes);
        return nullptr;
    }
    return static_cast<UINT8 *>(IOMalloc(static_cast<vm_size_t>(bytes)));
}

VOID AppleD5500UserClient::FreeScratchThunk(VOID *ctx, UINT8 *ptr, UINT32 bytes)
{
    (VOID)ctx;
    if (ptr == nullptr || bytes == 0u) {
        return;
    }
    /* bytes is the exact size the core recorded from this allocator, so the IOMalloc/IOFree pair
     * always matches -- including a refusal path, which never reaches here. */
    IOFree(static_cast<void *>(ptr), static_cast<vm_size_t>(bytes));
}

VOID AppleD5500UserClient::LogThunk(VOID *ctx, const CHAR8 *msg)
{
    (VOID)ctx;
    if (msg == nullptr) {
        return;
    }
    dagu_video::Device()->Log("d5500: %s", msg);
}

/* v143: the frame path's clock, in microseconds since boot. CNTPCT_EL0 is free-running, so two
 * consecutive reads are the whole measurement -- no lock, no allocation, and no state on this
 * client (the core owns the t0..t4 locals). */
UINT64 AppleD5500UserClient::NowUsThunk(VOID *ctx)
{
    (VOID)ctx;
    return CounterToMicroseconds(ReadCounterTicks(), ReadCounterFrequency());
}

/* v143: one completed frame. Two jobs, in this order:
 *   1. fold it into the global per-stage accumulators (add for the sums, CAS for the maxima), so
 *      `video.perf` reports the whole boot rather than the last session;
 *   2. print a line for the first kPerfLogLimit frames of this client and for at most
 *      kPerfSlowLogLimit frames slower than kPerfSlowUs -- the one-off breakdown plus every stall,
 *      never one line per frame. */
VOID AppleD5500UserClient::OnFramePerfThunk(VOID *ctx, UINT32 frame_index, UINT32 annexb_us,
                                            UINT32 decode_us, UINT32 copy_us, UINT32 dirty_us,
                                            UINT32 total_us)
{
    (VOID)__atomic_add_fetch(&g_perf_frames, 1u, __ATOMIC_RELAXED);
    (VOID)__atomic_add_fetch(&g_perf_annexb_sum, annexb_us, __ATOMIC_RELAXED);
    (VOID)__atomic_add_fetch(&g_perf_decode_sum, decode_us, __ATOMIC_RELAXED);
    (VOID)__atomic_add_fetch(&g_perf_copy_sum, copy_us, __ATOMIC_RELAXED);
    (VOID)__atomic_add_fetch(&g_perf_dirty_sum, dirty_us, __ATOMIC_RELAXED);
    (VOID)__atomic_add_fetch(&g_perf_total_sum, total_us, __ATOMIC_RELAXED);
    AtomicMaxU32(&g_perf_annexb_max, annexb_us);
    AtomicMaxU32(&g_perf_decode_max, decode_us);
    AtomicMaxU32(&g_perf_copy_max, copy_us);
    AtomicMaxU32(&g_perf_dirty_max, dirty_us);
    AtomicMaxU32(&g_perf_total_max, total_us);

    AppleD5500UserClient *const self = static_cast<AppleD5500UserClient *>(ctx);
    if (self == nullptr) {
        return;
    }
    const UINT32 seen = (UINT32)__atomic_fetch_add(&self->perf_frames_, 1u, __ATOMIC_RELAXED);
    BOOL log_line = (seen < kPerfLogLimit) ? TRUE : FALSE;
    if (log_line == FALSE && total_us > kPerfSlowUs) {
        const UINT32 slow =
            (UINT32)__atomic_fetch_add(&self->perf_slow_logs_, 1u, __ATOMIC_RELAXED);
        log_line = (slow < kPerfSlowLogLimit) ? TRUE : FALSE;
    }
    if (log_line != FALSE) {
        dagu_video::Device()->Log(
            "[vid] d5500 perf f=%u tot=%uus (annexb=%u dec=%u copy=%u dirty=%u)",
            static_cast<unsigned>(frame_index), static_cast<unsigned>(total_us),
            static_cast<unsigned>(annexb_us), static_cast<unsigned>(decode_us),
            static_cast<unsigned>(copy_us), static_cast<unsigned>(dirty_us));
    }
}

/* ------------------------------------------------------------------------------------------- */
/* AppleD5500::newUserClient (the user client type is complete by now)                         */
/* ------------------------------------------------------------------------------------------- */

IOReturn AppleD5500::newUserClient(task_t owningTask, void *securityID, UInt32 type,
                                   OSDictionary *properties, IOUserClient **handler)
{
    if (handler == nullptr) {
        return kIOReturnBadArgument;
    }
    *handler = nullptr;

    /* IOServiceOpen(..., 1, &conn): Apple's client only ever asks for type 1. */
    if (static_cast<UINT32>(type) != d5500::kUserClientType) {
        dagu_video::Device()->Log("[vid] AppleD5500 newUserClient: type 0x%x unsupported",
                                  static_cast<unsigned>(type));
        return kIOReturnUnsupported;
    }
    if (EntitlementAllowed(owningTask) == FALSE) {
        dagu_video::Device()->Log(
            "[vid] AppleD5500 entitlement check failed! (%s missing -> IOServiceOpen denied)",
            d5500::kEntitlementName);
        return kIOReturnNotPrivileged;
    }

    AppleD5500UserClient *const client = OSTypeAlloc(AppleD5500UserClient);
    if (client == nullptr) {
        return kIOReturnNoMemory;
    }
    if (!client->initWithTask(owningTask, securityID, type, properties)) {
        client->release();
        return kIOReturnError;
    }
    if (!client->attach(this)) {
        client->release();
        return kIOReturnError;
    }
    if (!client->start(this)) {
        client->detach(this);
        client->release();
        return kIOReturnError;
    }
    /* Ownership passes to the caller of IOServiceOpen, which releases it on close. */
    *handler = client;
    return kIOReturnSuccess;
}

/* ------------------------------------------------------------------------------------------- */
/* publish / status                                                                            */
/* ------------------------------------------------------------------------------------------- */

extern "C" VOID dagu_video_service_publish(VOID)
{
    /* Idempotent: only the first caller moves the state off kStateNotTried. Both entry points
     * (`dagu_video_module_init()` at boot and `video.publish` from the console) run on normal
     * kernel threads, so an atomic exchange is enough. A failure is final: a missing metaclass or
     * a missing platform does not appear later in the boot. */
    if (__atomic_exchange_n(&g_publish_state, kStateInFlight, __ATOMIC_ACQ_REL) != kStateNotTried) {
        return;
    }

    /* Allocated here, i.e. before any user client can exist, so the backend thunks never have to
     * allocate on a decode path. */
    EnsureHwLock();
    if (__atomic_load_n(&g_hw_lock, __ATOMIC_ACQUIRE) == nullptr) {
        g_publish_state = kStateFailed;
        dagu_video::Device()->Log("[vid] AppleD5500 publish failed: IOLockAlloc returned NULL");
        return;
    }

    IOService *const platform = IOService::getPlatform();
    if (platform == nullptr) {
        g_publish_state = kStateFailed;
        dagu_video::Device()->Log("[vid] AppleD5500 publish failed: no platform expert");
        return;
    }

    AppleD5500 *const service = OSTypeAlloc(AppleD5500);
    if (service == nullptr) {
        g_publish_state = kStateFailed;
        dagu_video::Device()->Log("[vid] AppleD5500 publish failed: OSTypeAlloc");
        return;
    }
    if (!service->init()) {
        service->release();
        g_publish_state = kStateFailed;
        dagu_video::Device()->Log("[vid] AppleD5500 publish failed: init()");
        return;
    }

    /* The properties must exist before registerService(): userland reads IOUserClientClass when it
     * calls IOServiceOpen, and _AppleD5500CheckPlatform reads HEVCSupported right after matching.
     * No Apple DT `compatible` string is set on purpose -- the match is by name only. */
    service->setName(d5500::kServiceName);
    service->setProperty("IOUserClientClass", "AppleD5500UserClient");
    service->setProperty(d5500::kPropertyHevcSupported, kOSBooleanTrue);

    if (!service->attach(platform)) {
        service->release();
        g_publish_state = kStateFailed;
        dagu_video::Device()->Log("[vid] AppleD5500 publish failed: attach(getPlatform())");
        return;
    }
    if (!service->start(platform)) {
        service->detach(platform);
        service->release();
        g_publish_state = kStateFailed;
        dagu_video::Device()->Log("[vid] AppleD5500 publish failed: start(getPlatform())");
        return;
    }
    service->registerService();

    g_publish_state = kStatePublished;
    (VOID)__atomic_store_n(&g_published, 1u, __ATOMIC_RELEASE);
    /* The platform attachment holds the reference from here on; this one is the alloc. */
    service->release();

    dagu_video::Device()->Log("[vid] AppleD5500 IOService published (HEVCSupported=true)");
}

extern "C" BOOL dagu_video_service_published(VOID)
{
    return (__atomic_load_n(&g_published, __ATOMIC_ACQUIRE) != 0u) ? TRUE : FALSE;
}

/* v155 (M5.1): the shared hardware lock, for services/VtParavirtService.cpp's encode sessions.
 * Both are no-ops when IOLockAlloc() failed (the same "run unlocked rather than crash" contract
 * the internal helpers above have always had). Order is always the caller's own IOLock first. */
extern "C" VOID dagu_video_hw_lock(VOID)
{
    HwLockAcquire();
}

extern "C" VOID dagu_video_hw_unlock(VOID)
{
    HwLockRelease();
}

extern "C" VOID dagu_video_service_stats(UINT32 *out_published, UINT32 *out_opens,
                                         UINT32 *out_active, UINT32 *out_frames,
                                         UINT32 *out_errors)
{
    if (out_published != nullptr) {
        *out_published = (__atomic_load_n(&g_publish_state, __ATOMIC_ACQUIRE) == kStatePublished)
                             ? 1u
                             : 0u;
    }
    if (out_opens != nullptr) *out_opens = __atomic_load_n(&g_opens, __ATOMIC_RELAXED);
    if (out_active != nullptr) *out_active = __atomic_load_n(&g_active, __ATOMIC_RELAXED);
    if (out_frames != nullptr) *out_frames = __atomic_load_n(&g_frames, __ATOMIC_RELAXED);
    if (out_errors != nullptr) *out_errors = __atomic_load_n(&g_errors, __ATOMIC_RELAXED);
}

extern "C" VOID dagu_video_service_perf(DaguVideoPerfStats *out)
{
    if (out == nullptr) {
        return;
    }
    /* One atomic load of the divisor, then the sums: a frame landing between them can only make
     * an average slightly conservative, never divide by zero. Every register is read with the
     * plain load (nothing here needs the ordering of a fence -- these are diagnostics). */
    const UINT32 frames = __atomic_load_n(&g_perf_frames, __ATOMIC_RELAXED);
    const UINT64 annexb_sum = __atomic_load_n(&g_perf_annexb_sum, __ATOMIC_RELAXED);
    const UINT64 decode_sum = __atomic_load_n(&g_perf_decode_sum, __ATOMIC_RELAXED);
    const UINT64 copy_sum = __atomic_load_n(&g_perf_copy_sum, __ATOMIC_RELAXED);
    const UINT64 dirty_sum = __atomic_load_n(&g_perf_dirty_sum, __ATOMIC_RELAXED);
    const UINT64 total_sum = __atomic_load_n(&g_perf_total_sum, __ATOMIC_RELAXED);
    const UINT32 map_count = __atomic_load_n(&g_perf_map_count, __ATOMIC_RELAXED);
    const UINT64 map_sum = __atomic_load_n(&g_perf_map_sum, __ATOMIC_RELAXED);

    out->frames = frames;
    out->annexb_avg_us = (frames != 0u) ? static_cast<UINT32>(annexb_sum / frames) : 0u;
    out->annexb_max_us = __atomic_load_n(&g_perf_annexb_max, __ATOMIC_RELAXED);
    out->decode_avg_us = (frames != 0u) ? static_cast<UINT32>(decode_sum / frames) : 0u;
    out->decode_max_us = __atomic_load_n(&g_perf_decode_max, __ATOMIC_RELAXED);
    out->copy_avg_us = (frames != 0u) ? static_cast<UINT32>(copy_sum / frames) : 0u;
    out->copy_max_us = __atomic_load_n(&g_perf_copy_max, __ATOMIC_RELAXED);
    out->dirty_avg_us = (frames != 0u) ? static_cast<UINT32>(dirty_sum / frames) : 0u;
    out->dirty_max_us = __atomic_load_n(&g_perf_dirty_max, __ATOMIC_RELAXED);
    out->total_avg_us = (frames != 0u) ? static_cast<UINT32>(total_sum / frames) : 0u;
    out->total_max_us = __atomic_load_n(&g_perf_total_max, __ATOMIC_RELAXED);
    out->map_count = map_count;
    out->map_avg_us = (map_count != 0u) ? static_cast<UINT32>(map_sum / map_count) : 0u;
    out->map_max_us = __atomic_load_n(&g_perf_map_max, __ATOMIC_RELAXED);
}

#endif /* DAGU_VIDEO_HOST_TEST */

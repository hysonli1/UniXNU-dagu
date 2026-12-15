/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * VtParavirtService.cpp - the thin IOKit shell of M5.1 (VideoToolbox paravirtualized H.264/HEVC
 * hardware encoding, ,ver=3 on iPadOS 21H461).
 *
 * WHAT THIS TU IS
 * ---------------
 * Two OSMetaClasses under Apple's own names, because the guest's framework opens them by name:
 *
 *   AppleVideoToolboxParavirtualizationDriver       a plain IOService; its only child is a user
 *                                                   client of type 0 (IOServiceOpen(...,0,...))
 *   AppleVideoToolboxParavirtualizationUserClient   the transport: selector 0 hands the guest a
 *                                                   send buffer + the IOSharedDataQueue mapping,
 *                                                   1/2 register/deregister a guest UUID (a
 *                                                   session id), 3 delivers one 48-byte-`vtpv`
 *                                                   message, 4 says the queue was drained.
 *
 * Everything protocol-shaped is services/VtParavirtCore.h (host tested, zero IOKit); everything
 * hardware-shaped is core/Iris2Device.h reached through the module's one `dagu_video_hw_lock()`.
 * This file only owns the four things those two cannot: IOSurfaceID -> NV12 CPU view, the
 * IOSharedDataQueue, the OPP corner, and the ioctl surface itself.
 *
 * ARCHIVE SHAPE (scripts/dagu/dagu-media-video-service.py, spec §10.3 option B)
 * ---------------------------------------------------------------------------
 * This is the SECOND translation unit of libDaguVideoService.a, next to AppleD5500.cpp. Each TU
 * carries exactly one __DATA,__mod_init_func slot (its own __GLOBAL__sub_I_<file>.cpp, 8 bytes)
 * because OSMetaClass can only record a class during XNU's single-threaded early boot, so the
 * archive totals 16 bytes / 2 slots and the gate asserts exactly that. Nothing here references
 * OSMetaClass::preModLoad()/postModLoad() -- that API from a runtime thread is the v11 AB-BA
 * deadlock against OSKext::load().
 *
 * TRANSPORT DETAILS THAT ARE EASY TO GET WRONG (spec §2, all read off 21H461 + verified on the
 * sheng/iPadOS-27 transport, which is byte-identical apart from `,ver`)
 * ------------------------------------------------------------------------------
 *  - registerNotificationPort() runs BEFORE selector 0. The queue therefore has to be created
 *    here (IOSharedDataQueue::withCapacity(256 KiB), the size sheng proved), and only then does
 *    setNotificationPort() have a queue to notify on.
 *  - selector 0 returns {capacity, sendVA, queueVA}; the framework writes messages into sendVA,
 *    and re-calls selector 0 with a larger `size` when a message does not fit. A new send buffer
 *    (and a new mapping of it) is legal then; the QUEUE mapping address must not move, which is
 *    why the queue is created once and never re-created.
 *  - selector 3 is `{length, surf0..surf4}`: SIX scalars always (unused slots are 0), one reply
 *    scalar (`status = 0`). `length < 48` or `length > capacity` is kIOReturnBadArgument.
 *  - selector 4 must always succeed: the guest's drain loop stops if it does not.
 *
 * CONCURRENCY AND LOCK ORDER
 * --------------------------
 *   per-client IOLock (lock_)  ->  dagu_video_hw_lock()  (AppleD5500.cpp's global g_hw_lock)
 * Never the other way round, and nothing here takes lock_ while holding the hardware lock.
 * lock_ covers externalMethod() against clientClose()/stop()/free() -- a teardown must not unmap
 * a surface or free the core under a selector that is using it. The hardware lock covers every
 * Iris2Device transition, shared with AppleD5500's decode sessions (one HFI queue pair, one SMMU
 * bank, one OPP domain: Iris2Device is not reentrant).
 *
 * XNU'S 16 KiB CLASS LIMIT
 * ------------------------
 * OSDefineMetaClassAndStructors() imposes kalloc's KALLOC_SAFE_ALLOC_SIZE check on the class it
 * defines operator new() for, so the two big things are heap blocks, never inline members:
 *   core_           sizeof(VtParavirtCore) ~ 25 KiB (v157: 4 param-set slots per type),
 *                   IOMalloc() in start(), IOFree() in free()
 *   scratch_arena_  one contiguous IOMalloc() (annexb 1 MiB + avcc 1 MiB + sbuf 1 MiB +
 *                   tx_msg 20 KiB + rx_copy 64 KiB ~ 3.19 MiB), split into scratch_ by
 *                   EnsureScratch(), IOFree()d in free(). Never on the kernel stack either: the
 *                   client's frame path runs on whatever thread the guest called us from.
 *
 * OPP (spec §9)
 * -------------
 * v155 measured the encoder locked at 240 MHz (~11.7 fps) without an OPP vote, so enc_open votes
 * AutoOppOnSessionOpen(w,h,fps) BEFORE the hardware session exists, each frame refines it with
 * AutoOppOnDecodeFrame(w,h,fps,real_bitstream_bytes), and enc_close drops the vote with
 * AutoOppOnSessionClose(ActiveSessionCount()). All three run under the hardware lock, exactly as
 * AppleD5500's decode path does, so the corner and the session count can never disagree.
 *
 * D-019: the body uses only the types.h spellings (UINT/INT families, UINTN, BOOL, VOID, CHAR8).
 * The only foreign spellings are the IOKit virtual-override signatures themselves (`bool`,
 * `task_t`, `UInt32`, `OSDictionary`, `IOReturn`, `uint32_t`, `IOExternalMethodArguments`,
 * `io_user_reference_t`, `mach_port_t`, `vm_size_t`, `IOOptionBits`) which cannot be respelled
 * without changing the vtable -- the same exception services/AppleD5500.cpp carries.
 *
 * Logging goes through the Video module's own sink, dagu_video::Device()->Log(), which prefixes
 * "DAGU-VIDEO: " and applies the module's masks. There is no kprintf and no IOLog here.
 */
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOPlatformExpert.h>   /* :1223 needs the complete IOPlatformExpert, as AppleD5500.cpp:143 */
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-W#warnings"
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
/* IOSharedDataQueue.h inherits the deprecated IODataQueue and that header carries an unconditional
 * #warning; this TU is the repo's only user of the shared queue and -Werror would otherwise turn
 * both XNU-side notices into build failures. The suppression is scoped to the include. */
#include <IOKit/IOSharedDataQueue.h>
#pragma clang diagnostic pop
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <libkern/c++/OSMetaClass.h>

#include <stdarg.h>
#include <string.h>

#include "types.h"

#include "AppleD5500.h"        /* dagu_video_hw_lock()/unlock(): the module's Iris2 serialisation */
#include "DaguVideoEntry.h"    /* dagu_video::Device(), AutoOpp*, the module's boot-arg state     */
#include "DaguVideoSurface.h"  /* SurfaceBridge over MakeKernelSurfaceOps(): IOSurface -> NV12 VA */
#include "Iris2Device.h"       /* the encode session transitions (Open/Configure/.../Close)       */
#include "VtParavirtCore.h"    /* the ,ver=3 protocol state machine                               */
#include "VtParavirtService.h" /* the four entry points this TU defines                           */

/* libkern's vsnprintf (DaguVideoEntry.cpp declares it the same way): the module formats every
 * log line locally and hands Device()->Log() one finished string, so there is no printf in the
 * kernel and no dependency on a libkern header that this TU does not otherwise need. */
extern "C" {
int vsnprintf(char *out, UINTN size, const char *format, va_list ap);
}

namespace {

/* ------------------------------------------------------------------------------------------- */
/* constants                                                                                    */
/* ------------------------------------------------------------------------------------------- */

/* selector 0's first request is 0x4000 (the framework's own immediate, spec §2.2) and every
 * later one is page rounded; anything below 16 KiB is clamped up so a host->guest Efds/Eemt
 * never has to grow the buffer mid-session. 4 MiB is the ceiling: one 4K IDR plus its atom
 * overhead fits comfortably, and a bogus `size` cannot ask for a quarter of the kernel map. */
constexpr UINT64 kFirstSendBytes = 0x4000ull;
constexpr UINT64 kMaxSendBytes = 4ull * 1024ull * 1024ull;

/* 256 KiB: sheng's queue capacity on the byte-identical transport. A single host->guest message
 * is at most one 16 KiB queue entry (the guest dequeues in 0x4000 chunks), so this holds ~16
 * undelivered messages -- more than one 4K frame's fragment burst. */
constexpr UINT32 kQueueBytes = 256u * 1024u;

/* Five scalar surface slots in selector 3 (`mov w2,#1` for one surface per `efrm`, but the ABI
 * always carries five). */
constexpr UINT32 kMaxSurfaces = 5u;

/* Scratch arena (one IOMalloc, split here). annexb/avcc/sbuf are the core's VtParavirtScratch
 * minimums with headroom for a 4K IDR (a 4K IDR at 12 Mbit/s is well under 1 MiB); tx_msg is
 * what one host->guest message is built in (>= 16 KiB so it never splits); rx_copy detaches the
 * guest's message from the shared send buffer before the core parses it. */
constexpr UINT32 kAnnexbBytes = 1u * 1024u * 1024u;
constexpr UINT32 kAvccBytes = 1u * 1024u * 1024u;
constexpr UINT32 kSbufBytes = 1u * 1024u * 1024u;
constexpr UINT32 kTxMsgBytes = 20u * 1024u;
constexpr UINT32 kRxCopyBytes = 64u * 1024u;
constexpr UINT32 kScratchArenaBytes =
    kAnnexbBytes + kAvccBytes + kSbufBytes + kTxMsgBytes + kRxCopyBytes;

/* The one encode frame timeout. EncodeFrameOn() waits for its FBD; the firmware answers a 4K
 * frame in single-digit milliseconds, so 1.5 s is "the hardware stopped answering", not a
 * normal latency. It bounds how long one efrm can hold the hardware lock. */
constexpr UINT32 kEncodeTimeoutMs = 1500u;

/* VT's negative codes (spec §2.4). The core already speaks these; the shell only needs the two
 * it raises itself. */
constexpr INT32 kVtErrAllocationFailed = -12904; /* kVTAllocationFailedErr      (no free slot) */
constexpr INT32 kVtErrDeviceFailed = -12911;     /* kVTDeviceFailedErr          (hardware)     */
constexpr INT32 kVtErrNoEncoder = -12908;        /* kVTCouldNotFindVideoEncoderErr             */

/* Publish state machine, same shape as AppleD5500's: 0 not tried, 1 in flight, 2 published,
 * 3 failed (final -- a missing metaclass does not appear later in the boot). */
constexpr UINT32 kStateNotTried = 0u;
constexpr UINT32 kStateInFlight = 1u;
constexpr UINT32 kStatePublished = 2u;
constexpr UINT32 kStateFailed = 3u;

/* `encs`/`decs`/`+enc` all carry `,ver=3` on 21H461 and the reply must echo 3 (the guest stores
 * it and later feeds it to the sample-buffer deserializer). The core owns the on-wire value. */

/* ------------------------------------------------------------------------------------------- */
/* file-scope state                                                                             */
/* ------------------------------------------------------------------------------------------- */

/* The boot-argument driven configuration. Written once by dagu_video_enc_service_config() before
 * publish and snapshotted by every user client in start(); atomics so a console command that
 * re-configures later cannot tear a half-written pair. */
BOOL g_cfg_enable_hevc = true;
UINT32 g_cfg_max_sessions = dagu_video::vtpv::kDefaultMaxSessions;

UINT32 g_publish_state = kStateNotTried;
UINT32 g_published = 0u;    /* 1 once registerService() returned                            */
UINT32 g_opens = 0u;        /* user clients that completed initWithTask()                   */
UINT32 g_active = 0u;       /* of those, still between start() and stop()/clientClose()     */
UINT32 g_frames = 0u;       /* efrm frames that produced a bitstream                        */
UINT32 g_errors = 0u;       /* efrm frames that did not, plus transport-side failures       */

VOID ZeroBytes(VOID *address, UINTN bytes)
{
    UINT8 *const p = static_cast<UINT8 *>(address);
    for (UINTN i = 0u; i < bytes; ++i) {
        p[i] = 0u;
    }
}

/* The module's one log sink. Device() is a static aggregate (never null), and Log() is safe to
 * call before bring-up -- AppleD5500.cpp relies on the same property. */
VOID SvcLog(const CHAR8 *format, ...)
{
    CHAR8 line[192];
    va_list args;
    va_start(args, format);
    (VOID)vsnprintf(line, sizeof(line), format, args);
    va_end(args);
    dagu_video::Device()->Log("%s", line);
}

/* The core's VtParavirtHostOps::log callback (printf-shaped, core-owned prefix). */
VOID CoreLogThunk(VOID *ctx, const CHAR8 *format, ...);

} /* namespace */

/* ------------------------------------------------------------------------------------------- */
/* AppleVideoToolboxParavirtualizationDriver                                                    */
/* ------------------------------------------------------------------------------------------- */

class AppleVideoToolboxParavirtualizationUserClient;  /* newUserClient only needs the name */

class AppleVideoToolboxParavirtualizationDriver final : public IOService {
    OSDeclareDefaultStructors(AppleVideoToolboxParavirtualizationDriver)
public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type,
                           OSDictionary *properties, IOUserClient **handler) override;
};

OSDefineMetaClassAndStructors(AppleVideoToolboxParavirtualizationDriver, IOService)

bool AppleVideoToolboxParavirtualizationDriver::start(IOService *provider)
{
    if (!IOService::start(provider)) {
        return false;
    }
    /* Also set by publish() before attach(); repeated here because start() is the last moment
     * before the service becomes visible and a property set cannot fail in a way that matters. */
    setProperty("IOUserClientClass", "AppleVideoToolboxParavirtualizationUserClient");
    SvcLog("[vid] VtParavirt driver started (IOUserClientClass=AppleVideoToolboxParavirtualization"
           "UserClient)");
    return true;
}

void AppleVideoToolboxParavirtualizationDriver::stop(IOService *provider)
{
    IOService::stop(provider);
}

/* ------------------------------------------------------------------------------------------- */
/* AppleVideoToolboxParavirtualizationUserClient                                                */
/* ------------------------------------------------------------------------------------------- */

class AppleVideoToolboxParavirtualizationUserClient final : public IOUserClient {
    OSDeclareDefaultStructors(AppleVideoToolboxParavirtualizationUserClient)
public:
    /* IOKit virtual-override signature exception (D-019): these are the vtable's own types. */
    bool initWithTask(task_t owningTask, void *securityID, UInt32 type,
                      OSDictionary *properties) override;
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    IOReturn clientClose() override;
    IOReturn registerNotificationPort(mach_port_t port, UInt32 type,
                                      io_user_reference_t refCon) override;
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *arguments,
                            IOExternalMethodDispatch *dispatch, OSObject *target,
                            void *reference) override;
    void free() override;

private:
    /* selector 0 and the notification-port path share this: queue (once) + send buffer (grows).
     * Called with lock_ held; returns kIOReturnSuccess and writes {capacity, sendVA, queueVA}. */
    IOReturn EnsureBuffers(UINT64 requested, UINT64 *out_three);

    /* The core + its scratch arena. Idempotent; FALSE means "no memory / not configured yet",
     * and externalMethod() answers kIOReturnNoMemory instead of dispatching. */
    BOOL EnsureCore();

    /* One guest message: validate, copy out of the shared buffer, hand to the core. */
    IOReturn DeliverMessage(UINT64 length, const UINT64 *surfaces, unsigned count, UINT64 *status);

    /* Core Reset (which closes every hardware session through the OPP-aware enc_close thunk).
     * Called with lock_ held; idempotent. */
    VOID ResetCoreLocked();

    /* VtParavirtHostOps thunks. ctx is the AppleVideoToolboxParavirtualizationUserClient*. */
    static BOOL SendToGuestThunk(VOID *ctx, const UINT8 *msg, UINT32 len);
    static INT32 EncOpenThunk(VOID *ctx, UINT32 codec_fourcc, UINT32 width, UINT32 height,
                              UINT32 fps, UINT32 bitrate, UINT32 idr_period, UINT32 pframes,
                              UINT32 h264_profile, UINT32 *out_hw_slot);
    static INT32 EncEncodeThunk(VOID *ctx, UINT32 hw_slot,
                                const dagu_video::vtpv::VtSurfaceView *surf, UINT32 ts_lo,
                                BOOL force_keyframe, UINT8 *out_annexb, UINT32 out_cap,
                                dagu_video::vtpv::VtEncodeFrameOut *out_info);
    static INT32 EncFlushThunk(VOID *ctx, UINT32 hw_slot);
    static VOID EncCloseThunk(VOID *ctx, UINT32 hw_slot);
    static BOOL MapSurfaceThunk(VOID *ctx, UINT32 surface_id, UINT32 expected_w, UINT32 expected_h,
                                dagu_video::vtpv::VtSurfaceView *out_view);
    static VOID UnmapSurfaceThunk(VOID *ctx, dagu_video::vtpv::VtSurfaceView *view);

    /* Per-hardware-slot geometry, so the per-frame OPP refinement and enc_encode know the
     * session's own dimensions even though the ops callback only carries a slot number.
     * kDevMaxSessions entries of POD, ~120 bytes total. */
    struct EncSlotState {
        BOOL   used;
        UINT32 width;
        UINT32 height;
        UINT32 fps;
        UINT32 bitrate;
    };
    EncSlotState slots_[dagu_video::kDevMaxSessions];

    task_t owning_task_;                  /* borrowed for this client's lifetime (no retain)   */
    IOLock *lock_;                        /* externalMethod vs close/stop/free                  */
    IOSharedDataQueue *queue_;            /* host->guest messages; created once, never rebuilt  */
    IOMemoryMap *queue_map_;              /* its mapping into owning_task_                      */
    IOBufferMemoryDescriptor *send_buf_;  /* guest->host messages; grows, never shrinks         */
    IOMemoryMap *send_map_;               /* send_buf_ mapped into owning_task_                 */
    UINT32 send_capacity_;                /* bytes; what selector 0 reports as out[0]           */
    dagu_video::vtpv::VtParavirtCore *core_;   /* IOMalloc: ~25 KiB, keeps the class small      */
    BOOL core_inited_;
    UINT8 *scratch_arena_;                /* one IOMalloc, split into scratch_ below            */
    dagu_video::vtpv::VtParavirtScratch scratch_;
    UINT8 *rx_copy_;                      /* kRxCopyBytes; detaches a message from guest memory */
    dagu_video::SurfaceBridge surface_bridge_;
    dagu_video::SurfaceOps surface_ops_;
    dagu_video::MappedSurface mapped_;    /* the one surface currently handed to the core       */
    BOOL surface_ready_;                  /* MakeKernelSurfaceOps() + Init() succeeded          */
    BOOL surface_mapped_;                 /* mapped_.valid is the bridge's, this is ours        */
    BOOL counted_active_;
    UINT32 map_fail_logs_;
    UINT32 send_drop_logs_;
    UINT32 flush_logs_;
};

OSDefineMetaClassAndStructors(AppleVideoToolboxParavirtualizationUserClient, IOUserClient)

bool AppleVideoToolboxParavirtualizationUserClient::initWithTask(task_t owningTask,
                                                                 void *securityID, UInt32 type,
                                                                 OSDictionary *properties)
{
    /* IOServiceOpen(service, task, 0, &conn): Apple's framework only ever asks for type 0. */
    if (static_cast<UINT32>(type) != 0u) {
        return false;
    }
    if (!IOUserClient::initWithTask(owningTask, securityID, type, properties)) {
        return false;
    }
    owning_task_ = owningTask;
    lock_ = nullptr;
    queue_ = nullptr;
    queue_map_ = nullptr;
    send_buf_ = nullptr;
    send_map_ = nullptr;
    send_capacity_ = 0u;
    core_ = nullptr;
    core_inited_ = false;
    scratch_arena_ = nullptr;
    ZeroBytes(static_cast<VOID *>(&scratch_), sizeof(scratch_));
    rx_copy_ = nullptr;
    ZeroBytes(static_cast<VOID *>(&surface_ops_), sizeof(surface_ops_));
    dagu_video::ZeroMappedSurface(&mapped_);
    surface_ready_ = false;
    surface_mapped_ = false;
    counted_active_ = false;
    map_fail_logs_ = 0u;
    send_drop_logs_ = 0u;
    flush_logs_ = 0u;
    ZeroBytes(static_cast<VOID *>(slots_), sizeof(slots_));

    lock_ = IOLockAlloc();
    if (lock_ == nullptr) {
        return false;
    }
    (void)__atomic_add_fetch(&g_opens, 1u, __ATOMIC_RELAXED);
    return true;
}

bool AppleVideoToolboxParavirtualizationUserClient::start(IOService *provider)
{
    if (!IOUserClient::start(provider)) {
        return false;
    }
    /* The core is a heap block (see the class comment): a failed allocation leaves the client
     * inert rather than half-built, and EnsureCore() retries on the next call. */
    if (EnsureCore() == false) {
        SvcLog("[vid] VtParavirt client: no memory for the protocol core (will retry per call)");
    }
    /* IOSurfaceRoot may not be published yet on an early open; MapSurfaceThunk() retries the
     * binding once per frame instead, so start() never fails for it. */
    SvcLog("[vid] VtParavirt client started (hevc=%u max_sessions=%u)",
           (unsigned)(__atomic_load_n(&g_cfg_enable_hevc, __ATOMIC_RELAXED) ? 1u : 0u),
           (unsigned)__atomic_load_n(&g_cfg_max_sessions, __ATOMIC_RELAXED));
    counted_active_ = true;
    (void)__atomic_add_fetch(&g_active, 1u, __ATOMIC_RELAXED);
    return true;
}

BOOL AppleVideoToolboxParavirtualizationUserClient::EnsureCore()
{
    if (core_inited_ != false) {
        return true;
    }
    if (core_ == nullptr) {
        core_ = static_cast<dagu_video::vtpv::VtParavirtCore *>(
            IOMalloc(static_cast<vm_size_t>(sizeof(dagu_video::vtpv::VtParavirtCore))));
        if (core_ == nullptr) {
            return false;
        }
        ZeroBytes(static_cast<VOID *>(core_), sizeof(dagu_video::vtpv::VtParavirtCore));
    }
    if (scratch_arena_ == nullptr) {
        scratch_arena_ = static_cast<UINT8 *>(IOMalloc(static_cast<vm_size_t>(kScratchArenaBytes)));
        if (scratch_arena_ == nullptr) {
            return false;
        }
        /* Offsets, not separate allocations: one IOMalloc of ~3.19 MiB is a single kalloc_large
         * block (kmem_alloc backed), and one IOFree() in free() can never half-release it. */
        UINT8 *const base = scratch_arena_;
        scratch_.annexb = base;
        scratch_.annexb_cap = kAnnexbBytes;
        scratch_.avcc = base + kAnnexbBytes;
        scratch_.avcc_cap = kAvccBytes;
        scratch_.sbuf = base + kAnnexbBytes + kAvccBytes;
        scratch_.sbuf_cap = kSbufBytes;
        scratch_.tx_msg = base + kAnnexbBytes + kAvccBytes + kSbufBytes;
        scratch_.tx_msg_cap = kTxMsgBytes;
        rx_copy_ = base + kAnnexbBytes + kAvccBytes + kSbufBytes + kTxMsgBytes;
    }

    dagu_video::vtpv::VtParavirtConfig cfg;
    cfg.enable_hevc = __atomic_load_n(&g_cfg_enable_hevc, __ATOMIC_RELAXED);
    cfg.max_sessions = __atomic_load_n(&g_cfg_max_sessions, __ATOMIC_RELAXED);

    dagu_video::vtpv::VtParavirtHostOps ops;
    ZeroBytes(static_cast<VOID *>(&ops), sizeof(ops));
    ops.send_to_guest = &AppleVideoToolboxParavirtualizationUserClient::SendToGuestThunk;
    ops.enc_open = &AppleVideoToolboxParavirtualizationUserClient::EncOpenThunk;
    ops.enc_encode = &AppleVideoToolboxParavirtualizationUserClient::EncEncodeThunk;
    ops.enc_flush = &AppleVideoToolboxParavirtualizationUserClient::EncFlushThunk;
    ops.enc_close = &AppleVideoToolboxParavirtualizationUserClient::EncCloseThunk;
    ops.map_surface_nv12 = &AppleVideoToolboxParavirtualizationUserClient::MapSurfaceThunk;
    ops.unmap_surface_nv12 = &AppleVideoToolboxParavirtualizationUserClient::UnmapSurfaceThunk;
    ops.log = &CoreLogThunk;

    core_->Init(cfg, ops, static_cast<VOID *>(this), scratch_);
    core_inited_ = true;
    SvcLog("[vid] VtParavirt core ready (hevc=%u max_sessions=%u annexb=%u avcc=%u sbuf=%u)",
           (unsigned)(cfg.enable_hevc ? 1u : 0u), (unsigned)cfg.max_sessions,
           (unsigned)scratch_.annexb_cap, (unsigned)scratch_.avcc_cap,
           (unsigned)scratch_.sbuf_cap);
    return true;
}

void AppleVideoToolboxParavirtualizationUserClient::ResetCoreLocked()
{
    if (core_ != nullptr && core_inited_ != false) {
        /* Closes every hardware session through EncCloseThunk (OPP-aware), then clears the
         * session table. Idempotent; the second call sees no open sessions. */
        core_->Reset();
    }
}

IOReturn AppleVideoToolboxParavirtualizationUserClient::clientClose()
{
    if (lock_ != nullptr) {
        IOLockLock(lock_);
        ResetCoreLocked();
        IOLockUnlock(lock_);
    }
    SvcLog("[vid] VtParavirt client close");
    terminate();
    return kIOReturnSuccess;
}

void AppleVideoToolboxParavirtualizationUserClient::stop(IOService *provider)
{
    if (lock_ != nullptr) {
        IOLockLock(lock_);
        ResetCoreLocked();
        IOLockUnlock(lock_);
    }
    if (counted_active_ != false) {
        counted_active_ = false;
        (void)__atomic_sub_fetch(&g_active, 1u, __ATOMIC_RELAXED);
    }
    IOUserClient::stop(provider);
}

void AppleVideoToolboxParavirtualizationUserClient::free()
{
    /* clientClose()/stop() already reset the core; this repeat is a no-op there and the only
     * teardown if neither ran. It must happen while the core still exists and while the hardware
     * lock is reachable, i.e. before anything is released. */
    if (lock_ != nullptr) {
        IOLockLock(lock_);
        ResetCoreLocked();
        IOLockUnlock(lock_);
    }
    OSSafeReleaseNULL(send_map_);
    OSSafeReleaseNULL(send_buf_);
    OSSafeReleaseNULL(queue_map_);
    OSSafeReleaseNULL(queue_);
    if (core_ != nullptr) {
        IOFree(static_cast<VOID *>(core_),
               static_cast<vm_size_t>(sizeof(dagu_video::vtpv::VtParavirtCore)));
        core_ = nullptr;
    }
    if (scratch_arena_ != nullptr) {
        IOFree(static_cast<VOID *>(scratch_arena_), static_cast<vm_size_t>(kScratchArenaBytes));
        scratch_arena_ = nullptr;
        rx_copy_ = nullptr;
        ZeroBytes(static_cast<VOID *>(&scratch_), sizeof(scratch_));
    }
    if (lock_ != nullptr) {
        IOLockFree(lock_);
        lock_ = nullptr;
    }
    IOUserClient::free();
}

/* ------------------------------------------------------------------------------------------- */
/* selector 0: {capacity, sendVA, queueVA}                                                      */
/* ------------------------------------------------------------------------------------------- */

IOReturn AppleVideoToolboxParavirtualizationUserClient::EnsureBuffers(UINT64 requested,
                                                                      UINT64 *out_three)
{
    if (out_three == nullptr) {
        return kIOReturnBadArgument;
    }
    UINT64 size = (requested < kFirstSendBytes) ? kFirstSendBytes : requested;
    size = (size + static_cast<UINT64>(page_size) - 1ull) & ~(static_cast<UINT64>(page_size) - 1ull);
    if (size > kMaxSendBytes) {
        return kIOReturnNoMemory;
    }

    /* The queue FIRST (the framework calls registerNotificationPort() before selector 0), and
     * exactly once: its mapping address is what out[2] reports forever. */
    if (queue_ == nullptr) {
        queue_ = IOSharedDataQueue::withCapacity(kQueueBytes);
        if (queue_ == nullptr) {
            SvcLog("[vid] VtParavirt: IOSharedDataQueue::withCapacity(%u) failed",
                   (unsigned)kQueueBytes);
            return kIOReturnNoMemory;
        }
        IOMemoryDescriptor *const memory = queue_->getMemoryDescriptor();
        if (memory == nullptr) {
            return kIOReturnNoMemory;
        }
        queue_map_ = memory->createMappingInTask(owning_task_, 0, kIOMapAnywhere);
        memory->release();   /* getMemoryDescriptor() returns +1 (IODataQueue.cpp) */
        if (queue_map_ == nullptr) {
            SvcLog("[vid] VtParavirt: queue mapping into the caller failed");
            return kIOReturnNoMemory;
        }
    }

    if (send_buf_ == nullptr || size > static_cast<UINT64>(send_capacity_)) {
        IOBufferMemoryDescriptor *const buffer = IOBufferMemoryDescriptor::inTaskWithOptions(
            kernel_task,
            IOOptionBits(static_cast<UINT32>(kIODirectionInOut)) | IOOptionBits(kIOMemoryKernelUserShared),
            static_cast<vm_size_t>(size), static_cast<vm_size_t>(page_size));
        IOMemoryMap *const map =
            (buffer != nullptr) ? buffer->createMappingInTask(owning_task_, 0, kIOMapAnywhere)
                                : nullptr;
        if (buffer == nullptr || map == nullptr) {
            if (map != nullptr) {
                map->release();
            }
            if (buffer != nullptr) {
                buffer->release();
            }
            SvcLog("[vid] VtParavirt: send buffer %u bytes failed", (unsigned)size);
            return kIOReturnNoMemory;
        }
        /* Swap only once the new pair is complete: the old buffer stays valid (and mapped) until
         * this point, so a failed growth never leaves the guest without a send buffer. */
        OSSafeReleaseNULL(send_map_);
        OSSafeReleaseNULL(send_buf_);
        send_buf_ = buffer;
        send_map_ = map;
        send_capacity_ = static_cast<UINT32>(size);
        SvcLog("[vid] VtParavirt send buffer %u bytes", (unsigned)send_capacity_);
    }

    out_three[0] = static_cast<UINT64>(send_capacity_);
    out_three[1] = static_cast<UINT64>(send_map_->getAddress());
    out_three[2] = static_cast<UINT64>(queue_map_->getAddress());
    return kIOReturnSuccess;
}

IOReturn AppleVideoToolboxParavirtualizationUserClient::registerNotificationPort(
    mach_port_t port, UInt32 type, io_user_reference_t refCon)
{
    (void)refCon;
    /* Type 0 is the IODataQueue notification the framework creates with
     * IODataQueueAllocateNotificationPort(); anything else is a different ABI. */
    if (static_cast<UINT32>(type) != 0u) {
        return kIOReturnBadArgument;
    }
    if (lock_ == nullptr) {
        return kIOReturnNotReady;
    }
    IOLockLock(lock_);
    IOReturn result = kIOReturnSuccess;
    if (queue_ == nullptr) {
        /* THE 21H461 RULE (spec §2.3): this arrives before selector 0, so the queue (and the send
         * buffer, in the same pass) has to be created here or setNotificationPort() has nothing
         * to arm. sheng does exactly this in its type==0 branch. */
        UINT64 out[3] = {0ull, 0ull, 0ull};
        result = EnsureBuffers(kFirstSendBytes, out);
    }
    if (queue_ != nullptr) {
        queue_->setNotificationPort(port);
        result = kIOReturnSuccess;
    } else if (result == kIOReturnSuccess) {
        result = kIOReturnNoMemory;
    }
    IOLockUnlock(lock_);
    return result;
}

/* ------------------------------------------------------------------------------------------- */
/* selector 3: one guest message                                                               */
/* ------------------------------------------------------------------------------------------- */

IOReturn AppleVideoToolboxParavirtualizationUserClient::DeliverMessage(UINT64 length,
                                                                      const UINT64 *surfaces,
                                                                      unsigned count,
                                                                      UINT64 *status)
{
    if (status == nullptr) {
        return kIOReturnBadArgument;
    }
    if (send_buf_ == nullptr || length < dagu_video::vtpv::kVtpvHeaderSize ||
        length > static_cast<UINT64>(send_capacity_)) {
        (void)__atomic_add_fetch(&g_errors, 1u, __ATOMIC_RELAXED);
        return kIOReturnBadArgument;
    }
    const UINT8 *const bytes = static_cast<const UINT8 *>(send_buf_->getBytesNoCopy());
    if (bytes == nullptr) {
        return kIOReturnNotReady;
    }
    if (EnsureCore() == false) {
        (void)__atomic_add_fetch(&g_errors, 1u, __ATOMIC_RELAXED);
        return kIOReturnNoMemory;
    }

    /* Unused surface slots are 0 by the ABI; stop at the first one. */
    UINT32 ids[kMaxSurfaces];
    UINT32 id_count = 0u;
    if (surfaces != nullptr) {
        for (unsigned i = 0u; i < count && i < kMaxSurfaces; ++i) {
            if (surfaces[i] == 0ull) {
                break;
            }
            ids[i] = static_cast<UINT32>(surfaces[i]);
            id_count = i + 1u;
        }
    }

    /* The send buffer is guest-writable memory. Everything the core parses is copied out first
     * when it fits (64 KiB covers every guest->host request: `enctest` sized sample buffers are
     * the only large ones and they are truncated by the 16 KiB queue entry anyway); a longer
     * message is dispatched straight from the shared buffer, which is safe because the framework
     * does not reuse it until selector 3 has returned. */
    const UINT8 *payload = bytes;
    if (rx_copy_ != nullptr && length <= static_cast<UINT64>(kRxCopyBytes)) {
        memcpy(rx_copy_, bytes, static_cast<UINTN>(length));
        payload = rx_copy_;
    }
    core_->HandleGuestMessage(payload, static_cast<UINT32>(length), ids, id_count);
    *status = 0ull;
    return kIOReturnSuccess;
}

/* ------------------------------------------------------------------------------------------- */
/* externalMethod: the five selectors (spec §2.2)                                              */
/* ------------------------------------------------------------------------------------------- */

IOReturn AppleVideoToolboxParavirtualizationUserClient::externalMethod(
    uint32_t selector, IOExternalMethodArguments *arguments, IOExternalMethodDispatch *dispatch,
    OSObject *target, void *reference)
{
    (void)dispatch;
    (void)target;
    (void)reference;
    if (arguments == nullptr) {
        return kIOReturnBadArgument;
    }
    if (lock_ == nullptr) {
        return kIOReturnNotReady;
    }

    IOReturn result = kIOReturnUnsupported;
    IOLockLock(lock_);
    switch (selector) {
        case 0: {
            /* buffers(size) -> {capacity, sendVA, queueVA}: exactly one scalar in, >= 3 out. */
            if (arguments->scalarInputCount != 1u || arguments->scalarInput == nullptr ||
                arguments->scalarOutputCount < 3u || arguments->scalarOutput == nullptr) {
                result = kIOReturnBadArgument;
                break;
            }
            result = EnsureBuffers(arguments->scalarInput[0], arguments->scalarOutput);
            if (result == kIOReturnSuccess) {
                (void)EnsureCore();
                arguments->scalarOutputCount = 3u;
            }
            break;
        }
        case 1:
        case 2: {
            /* register/deregister one guest UUID (16 bytes). The core owns the UUID table; the
             * ABI only fixes the length, so nothing is stored here. */
            if (arguments->structureInputSize != 16u || arguments->structureInput == nullptr) {
                result = kIOReturnBadArgument;
                break;
            }
            result = kIOReturnSuccess;
            break;
        }
        case 3: {
            /* message: {length, surf0..surf4} -- six scalars, >= 1 out. sheng accepts 1..1+5;
             * the guest always sends 6 (`mov w3,#6`), so both spellings land here. */
            if (arguments->scalarInputCount < 1u ||
                arguments->scalarInputCount > 1u + kMaxSurfaces ||
                arguments->scalarInput == nullptr || arguments->scalarOutputCount < 1u ||
                arguments->scalarOutput == nullptr) {
                result = kIOReturnBadArgument;
                break;
            }
            result = DeliverMessage(arguments->scalarInput[0], arguments->scalarInput + 1,
                                    arguments->scalarInputCount - 1u, arguments->scalarOutput);
            if (result == kIOReturnSuccess) {
                arguments->scalarOutputCount = 1u;
            }
            break;
        }
        case 4:
            /* "the queue is drained". The guest's dequeue loop stops on any error here, so this
             * one is unconditional. The arguments are all zero and are ignored. */
            result = kIOReturnSuccess;
            break;
        default:
            result = kIOReturnUnsupported;
            break;
    }
    IOLockUnlock(lock_);
    return result;
}

/* ------------------------------------------------------------------------------------------- */
/* VtParavirtHostOps: send_to_guest                                                            */
/* ------------------------------------------------------------------------------------------- */

namespace {

/* DebugUtil v2 levels for the core's protocol tracing (ARCHITECTURE.md §4.3: INFO 极简 / DEBUG
 * 细节 / VERBOSE 高频). The core owns the strings and the rate limits; this thunk owns the one
 * decision the core cannot make without IOKit -- whether a line is the deliverable's INFO output
 * or a debugging detail. INFO is reserved for what a human reads once per session or per failure:
 *
 *   enc_open / enc_close results, `-enc` / `ecfr` / `einv` session summaries, drops
 *   (efrm drop, eemt fragment/send failed) and unknown message types.
 *
 * Everything the core emits *per property*, *per frame* or *per guest reply* (eset/ecop, `efrm #n`,
 * `epfr`, `guest-reply`) is DEBUG: it exists to explain a run that is already failing, so it prints
 * only when `dagu-video=<mask>` sets bit 2 (Iris2Device::LogDebug's gate). M5.1's real-device
 * acceptance needed those lines; a boot that just encodes must not print them.
 *
 * The strings themselves stay in VtParavirtCore.cpp untouched: tests/test_vtparavirt_core.cpp
 * asserts on what the core hands its `ops_.log` (e.g. "guest-reply", "epfr st=0"), not on where the
 * service routes it. */
BOOL CoreLogIsDebug(const CHAR8 *line)
{
    static const CHAR8 *const kDebugPrefixes[] = {
        "eset ",         /* one per guest property set   */
        "ecop ",         /* one per guest property query */
        "efrm #",        /* per frame (rate limited)     */
        "epfr ",         /* per session, before frame 0  */
        "guest-reply ",  /* per reply the guest sends us */
    };
    if (line == nullptr) {
        return FALSE;
    }
    for (UINTN i = 0u; i < sizeof(kDebugPrefixes) / sizeof(kDebugPrefixes[0]); ++i) {
        const CHAR8 *const prefix = kDebugPrefixes[i];
        UINTN n = 0u;
        while (prefix[n] != 0) {
            if (line[n] != prefix[n]) {
                break;
            }
            ++n;
        }
        if (prefix[n] == 0) {
            return TRUE;
        }
    }
    return FALSE;
}

VOID CoreLogThunk(VOID *ctx, const CHAR8 *format, ...)
{
    (void)ctx;
    if (format == nullptr) {
        return;
    }
    CHAR8 line[192];
    va_list args;
    va_start(args, format);
    (VOID)vsnprintf(line, sizeof(line), format, args);
    va_end(args);
    if (CoreLogIsDebug(line) != FALSE) {
        dagu_video::Device()->LogDebug("vtpv: %s", line);
    } else {
        dagu_video::Device()->Log("vtpv: %s", line);
    }
}

} /* namespace */

BOOL AppleVideoToolboxParavirtualizationUserClient::SendToGuestThunk(VOID *ctx, const UINT8 *msg,
                                                                     UINT32 len)
{
    AppleVideoToolboxParavirtualizationUserClient *const self =
        static_cast<AppleVideoToolboxParavirtualizationUserClient *>(ctx);
    if (self == nullptr) {
        return false;
    }
    if (self->queue_ == nullptr || msg == nullptr || len == 0u || len > kQueueBytes) {
        (void)__atomic_add_fetch(&g_errors, 1u, __ATOMIC_RELAXED);
        return false;
    }
    /* The queue is 256 KiB and one message is <= 16 KiB, so a full queue means the guest's drain
     * thread has not run yet -- it happens in the guest's own process (it reads the shared
     * mapping directly), so it makes progress without our lock_. A short backoff is therefore
     * enough for a burst of Eemt fragments, and giving up after ~50 ms keeps a wedged guest from
     * holding the hardware lock forever. Drops are counted, never fatal (sheng drops too). */
    for (UINT32 attempt = 0u; attempt < 50u; ++attempt) {
        if (self->queue_->enqueue(const_cast<UINT8 *>(msg), len) != 0) {
            return true;
        }
        IOSleep(1u);
    }
    (void)__atomic_add_fetch(&g_errors, 1u, __ATOMIC_RELAXED);
    if (__atomic_fetch_add(&self->send_drop_logs_, 1u, __ATOMIC_RELAXED) < 4u) {
        SvcLog("[vid] VtParavirt: guest queue full, dropped %u bytes", (unsigned)len);
    }
    return false;
}

/* ------------------------------------------------------------------------------------------- */
/* VtParavirtHostOps: IOSurface -> NV12                                                        */
/* ------------------------------------------------------------------------------------------- */

BOOL AppleVideoToolboxParavirtualizationUserClient::MapSurfaceThunk(
    VOID *ctx, UINT32 surface_id, UINT32 expected_w, UINT32 expected_h,
    dagu_video::vtpv::VtSurfaceView *out_view)
{
    AppleVideoToolboxParavirtualizationUserClient *const self =
        static_cast<AppleVideoToolboxParavirtualizationUserClient *>(ctx);
    if (self == nullptr || out_view == nullptr) {
        return false;
    }
    ZeroBytes(static_cast<VOID *>(out_view), sizeof(*out_view));

    if (self->surface_ready_ == false) {
        /* Just like AppleD5500: IOSurfaceRoot can be absent on an early open, so this is retried
         * per frame instead of failing start(). */
        if (!dagu_video::MakeKernelSurfaceOps(&self->surface_ops_)) {
            return false;
        }
        if (self->surface_bridge_.Init(&self->surface_ops_) != dagu_video::kSurfaceOk ||
            self->surface_bridge_.IsReady() == false) {
            return false;
        }
        self->surface_ready_ = true;
    }
    if (self->surface_mapped_ != false) {
        /* The core maps one frame at a time; a live map here means the previous unmap was
         * skipped, so drop it rather than leaking a second mapping. */
        self->surface_bridge_.Unmap(&self->mapped_);
        self->surface_mapped_ = false;
    }

    dagu_video::ZeroMappedSurface(&self->mapped_);
    const INT32 rc = self->surface_bridge_.MapById(surface_id, static_cast<VOID *>(self->owning_task_),
                                                   &self->mapped_);
    if (rc != dagu_video::kSurfaceOk || self->mapped_.valid == false ||
        self->mapped_.va == nullptr) {
        if (__atomic_fetch_add(&self->map_fail_logs_, 1u, __ATOMIC_RELAXED) < 4u) {
            SvcLog("[vid] VtParavirt: surface %u map failed rc=%d", (unsigned)surface_id,
                   (int)rc);
        }
        dagu_video::ZeroMappedSurface(&self->mapped_);
        return false;
    }

    /* Geometry comes from the surface itself (never from a guess): plane 0 is Y, plane 1 is the
     * interleaved CbCr plane of `420v`/`420f`. iOSurfaces are CPU-writable memory we read through
     * a normal cacheable kernel mapping of the same pages the guest wrote, so no invalidate is
     * needed -- this is exactly the read direction AppleD5500's zero-copy path already relies on. */
    const UINT32 y_stride = self->mapped_.planes[0].bytes_per_row;
    const UINT32 y_offset = self->mapped_.planes[0].offset;
    if (self->mapped_.plane_count >= 2u) {
        const UINT32 uv_stride = self->mapped_.planes[1].bytes_per_row;
        const UINT32 uv_offset = self->mapped_.planes[1].offset;
        const UINT32 rows = (expected_h != 0u) ? expected_h : self->mapped_.height;
        if (y_stride < expected_w || uv_stride < expected_w || rows == 0u) {
            SvcLog("[vid] VtParavirt: surface %u geometry %ux%u stride=%u/%u unusable",
                   (unsigned)surface_id, (unsigned)expected_w, (unsigned)expected_h,
                   (unsigned)y_stride, (unsigned)uv_stride);
            self->surface_bridge_.Unmap(&self->mapped_);
            dagu_video::ZeroMappedSurface(&self->mapped_);
            return false;
        }
        /* Bounds: the last byte the encoder will read must be inside the mapping. */
        const UINT64 y_end = static_cast<UINT64>(y_offset) +
                             static_cast<UINT64>(rows - 1u) * y_stride + expected_w;
        const UINT64 uv_end = static_cast<UINT64>(uv_offset) +
                               static_cast<UINT64>(rows / 2u) * uv_stride + expected_w;
        if (y_end > self->mapped_.size || uv_end > self->mapped_.size) {
            SvcLog("[vid] VtParavirt: surface %u out of bounds (y=%llu uv=%llu size=%u)",
                   (unsigned)surface_id, (unsigned long long)y_end, (unsigned long long)uv_end,
                   (unsigned)self->mapped_.size);
            self->surface_bridge_.Unmap(&self->mapped_);
            dagu_video::ZeroMappedSurface(&self->mapped_);
            return false;
        }
        out_view->y_plane = self->mapped_.va + y_offset;
        out_view->y_stride = y_stride;
        out_view->uv_plane = self->mapped_.va + uv_offset;
        out_view->uv_stride = uv_stride;
    } else {
        /* Packed NV12 (one plane, UV right after the last Y row). iOSurface reports this shape
         * for a single-plane `420v` allocation; the rows are contiguous with y_stride. */
        const UINT32 rows = (expected_h != 0u) ? expected_h : self->mapped_.height;
        if (y_stride < expected_w || rows == 0u ||
            static_cast<UINT64>(y_offset) + static_cast<UINT64>(y_stride) * rows >
                self->mapped_.size) {
            SvcLog("[vid] VtParavirt: surface %u packed geometry unusable (stride=%u rows=%u)",
                   (unsigned)surface_id, (unsigned)y_stride, (unsigned)rows);
            self->surface_bridge_.Unmap(&self->mapped_);
            dagu_video::ZeroMappedSurface(&self->mapped_);
            return false;
        }
        out_view->y_plane = self->mapped_.va + y_offset;
        out_view->y_stride = y_stride;
        out_view->uv_plane = out_view->y_plane + static_cast<UINT64>(y_stride) * rows;
        out_view->uv_stride = y_stride;
    }
    out_view->width = expected_w;
    out_view->height = expected_h;
    out_view->handle = static_cast<VOID *>(&self->mapped_);
    self->surface_mapped_ = true;
    return true;
}

VOID AppleVideoToolboxParavirtualizationUserClient::UnmapSurfaceThunk(
    VOID *ctx, dagu_video::vtpv::VtSurfaceView *view)
{
    AppleVideoToolboxParavirtualizationUserClient *const self =
        static_cast<AppleVideoToolboxParavirtualizationUserClient *>(ctx);
    if (self == nullptr) {
        return;
    }
    if (self->surface_mapped_ != false) {
        self->surface_bridge_.Unmap(&self->mapped_);
        self->surface_mapped_ = false;
    }
    dagu_video::ZeroMappedSurface(&self->mapped_);
    if (view != nullptr) {
        ZeroBytes(static_cast<VOID *>(view), sizeof(*view));
    }
}

/* ------------------------------------------------------------------------------------------- */
/* VtParavirtHostOps: the hardware encode session                                              */
/* ------------------------------------------------------------------------------------------- */

INT32 AppleVideoToolboxParavirtualizationUserClient::EncOpenThunk(
    VOID *ctx, UINT32 codec_fourcc, UINT32 width, UINT32 height, UINT32 fps, UINT32 bitrate,
    UINT32 idr_period, UINT32 pframes, UINT32 h264_profile, UINT32 *out_hw_slot)
{
    AppleVideoToolboxParavirtualizationUserClient *const self =
        static_cast<AppleVideoToolboxParavirtualizationUserClient *>(ctx);
    if (self == nullptr || out_hw_slot == nullptr) {
        return kVtErrDeviceFailed;
    }
    if (width == 0u || height == 0u || width > dagu_video::vtpv::kMaxFrameDimension ||
        height > dagu_video::vtpv::kMaxFrameDimension) {
        return dagu_video::vtpv::kVTParameterErr;
    }
    UINT32 codec = 0u;
    if (codec_fourcc == dagu_video::vtpv::kCCAvc1) {
        codec = iris2::codec::kH264;
    } else if (codec_fourcc == dagu_video::vtpv::kCCHvc1) {
        codec = iris2::codec::kHevc;
        if (__atomic_load_n(&g_cfg_enable_hevc, __ATOMIC_RELAXED) == false) {
            return kVtErrNoEncoder;
        }
    } else {
        return kVtErrNoEncoder;
    }

    dagu_video::Iris2Device *const dev = dagu_video::Device();
    if (dev == nullptr || dev->booted() == false) {
        /* `dagu-video=0` (or a failed bring-up): VideoToolbox should keep its own encoder. */
        SvcLog("[vid] VtParavirt: enc_open without a booted device (dagu-video=0?)");
        return kVtErrDeviceFailed;
    }

    INT32 result = kVtErrDeviceFailed;
    dagu_video_hw_lock();
    /* Re-pick the slot under the lock: another client may have taken the free one between the
     * cheap pre-check and here. Encoding shares the 6-slot table with decoding. */
    const UINT32 slot = dev->FindFreeSessionSlot();
    if (slot >= dagu_video::kDevMaxSessions) {
        dagu_video_hw_unlock();
        return kVtErrAllocationFailed;
    }
    if (self->slots_[slot].used != false) {
        /* Only possible after a leaked close; treat as taken and let the caller retry. */
        dagu_video_hw_unlock();
        return kVtErrAllocationFailed;
    }
    /* OPP BEFORE the hardware exists (spec §9.2, v155 measured 240 MHz / ~11.7 fps without it);
     * same critical section as AppleD5500's decode open, so the corner and the session count
     * always agree with the hardware lock's owner. */
    dagu_video::AutoOppOnSessionOpen(width, height, (fps != 0u) ? fps : dagu_video::vtpv::kDefaultFps);

    dagu_video::EncodeConfig cfg;
    ZeroBytes(static_cast<VOID *>(&cfg), sizeof(cfg));
    dagu_video::DefaultEncodeConfig(codec, width, height, &cfg);
    cfg.fps = (fps != 0u) ? fps : dagu_video::vtpv::kDefaultFps;
    cfg.bitrate = (bitrate != 0u) ? bitrate : dagu_video::DefaultEncodeBitrate(width, height);
    cfg.idr_period = (idr_period != 0u) ? idr_period : dagu_video::vtpv::kDefaultIdrPeriod;
    cfg.pframes = (pframes != 0u) ? pframes : dagu_video::vtpv::kDefaultPframes;
    /* v157: guest 的 eset ProfileLevel 透传到 HFI 的 profile（0 = 默认 kMain；
     * 1/2/4 = Baseline/Main/High，由 Iris2Device::ConfigureEncodeOn 校验后再发）。 */
    cfg.h264_profile = h264_profile;
    /* v155 on real hardware: the 512-byte / 512-scanline kona geometry is the one that produces
     * frames; the NV12_128 alternative is left at 0 on purpose. */
    cfg.use_stride_128 = 0u;

    INT32 rc = dev->OpenEncodeSessionOn(slot, codec);
    if (rc == dagu_video::kDevOk) {
        rc = dev->ConfigureEncodeOn(slot, cfg);
    }
    if (rc == dagu_video::kDevOk) {
        rc = dev->PrepareEncodeBuffersOn(slot);
    }
    if (rc == dagu_video::kDevOk) {
        rc = dev->LoadResourcesOn(slot);
    }
    if (rc == dagu_video::kDevOk) {
        rc = dev->StartOn(slot);
    }
    if (rc == dagu_video::kDevOk) {
        rc = dev->SubmitAllEncodeOutputsOn(slot);
    }
    if (rc != dagu_video::kDevOk) {
        /* Any partial state is torn down immediately: a slot left half-open would poison the
         * next session (and v155's enctest showed the firmware keeps the buffers until
         * SESSION_END). */
        dev->StopOn(slot);
        dev->ReleaseResourcesOn(slot);
        dev->CloseSessionOn(slot);
        dagu_video::AutoOppOnSessionClose(dev->ActiveSessionCount());
        SvcLog("[vid] VtParavirt: enc_open %ux%u %s failed rc=%d", (unsigned)width,
               (unsigned)height, (codec == iris2::codec::kHevc) ? "hevc" : "h264",
               (int)rc);
    } else {
        self->slots_[slot].used = true;
        self->slots_[slot].width = width;
        self->slots_[slot].height = height;
        self->slots_[slot].fps = cfg.fps;
        self->slots_[slot].bitrate = cfg.bitrate;
        *out_hw_slot = slot;
        result = 0;
        SvcLog("[vid] VtParavirt: enc_open slot=%u %ux%u@%u %s %ukbps idr=%u pframes=%u",
               (unsigned)slot, (unsigned)width, (unsigned)height, (unsigned)cfg.fps,
               (codec == iris2::codec::kHevc) ? "hevc" : "h264",
               (unsigned)(cfg.bitrate / 1000u), (unsigned)cfg.idr_period,
               (unsigned)cfg.pframes);
    }
    dagu_video_hw_unlock();
    return result;
}

INT32 AppleVideoToolboxParavirtualizationUserClient::EncEncodeThunk(
    VOID *ctx, UINT32 hw_slot, const dagu_video::vtpv::VtSurfaceView *surf, UINT32 ts_lo,
    BOOL force_keyframe, UINT8 *out_annexb, UINT32 out_cap,
    dagu_video::vtpv::VtEncodeFrameOut *out_info)
{
    AppleVideoToolboxParavirtualizationUserClient *const self =
        static_cast<AppleVideoToolboxParavirtualizationUserClient *>(ctx);
    if (self == nullptr || surf == nullptr || out_info == nullptr || out_annexb == nullptr ||
        out_cap == 0u) {
        return kVtErrDeviceFailed;
    }
    ZeroBytes(static_cast<VOID *>(out_info), sizeof(*out_info));
    if (hw_slot >= dagu_video::kDevMaxSessions || self->slots_[hw_slot].used == false) {
        return dagu_video::vtpv::kVTInvalidSessionErr;
    }
    dagu_video::Iris2Device *const dev = dagu_video::Device();
    if (dev == nullptr || dev->booted() == false) {
        return kVtErrDeviceFailed;
    }

    INT32 result = kVtErrDeviceFailed;
    dagu_video_hw_lock();
    if (force_keyframe != false) {
        (VOID)dev->RequestSyncFrameOn(hw_slot);
    }
    dagu_video::EncodedFrameInfo info;
    ZeroBytes(static_cast<VOID *>(&info), sizeof(info));
    /* Synchronous: EncodeFrameOn() copies the NV12 rows into the session's own 512-byte-stride
     * input buffer, submits the ETB, waits for that frame's FBD, assembles a split CODECCONFIG
     * when the firmware sends one, copies the Annex-B bitstream out and re-presents the FTB. So
     * there is never an in-flight frame for enc_flush to drain. */
    const INT32 rc = dev->EncodeFrameOn(hw_slot, surf->y_plane, surf->y_stride, surf->uv_plane,
                                        surf->uv_stride, ts_lo, 0u, out_annexb, out_cap, &info,
                                        kEncodeTimeoutMs);
    if (rc == dagu_video::kDevOk && info.filled_len != 0u) {
        out_info->filled_len = info.filled_len;
        out_info->is_idr =
            ((info.picture_type & iris2::picture::kIdr) != 0u) ? true : false;
        out_info->picture_type = info.picture_type;
        /* Per-frame OPP refinement on the REAL compressed size: the corner only ever goes up, so
         * a steady stream costs a compare. Under the same lock as the vote itself. */
        dagu_video::AutoOppOnDecodeFrame(self->slots_[hw_slot].width, self->slots_[hw_slot].height,
                                        self->slots_[hw_slot].fps, info.filled_len);
        (void)__atomic_add_fetch(&g_frames, 1u, __ATOMIC_RELAXED);
        result = 0;
    } else {
        (void)__atomic_add_fetch(&g_errors, 1u, __ATOMIC_RELAXED);
        SvcLog("[vid] VtParavirt: encode slot=%u failed rc=%d", (unsigned)hw_slot, (int)rc);
        result = kVtErrDeviceFailed;
    }
    dagu_video_hw_unlock();
    return result;
}

INT32 AppleVideoToolboxParavirtualizationUserClient::EncFlushThunk(VOID *ctx, UINT32 hw_slot)
{
    AppleVideoToolboxParavirtualizationUserClient *const self =
        static_cast<AppleVideoToolboxParavirtualizationUserClient *>(ctx);
    if (self == nullptr) {
        return dagu_video::vtpv::kVTInvalidSessionErr;
    }
    /* Nothing to drain: EncodeFrameOn() is synchronous and already consumed its own FBD, so an
     * HFI FLUSH here would only wait ~2 s for a FLUSH_DONE that no in-flight frame will draw.
     * `ecfr` therefore succeeds immediately, which is exactly what VT uses it for ("emit what is
     * pending, then answer"). */
    if (__atomic_fetch_add(&self->flush_logs_, 1u, __ATOMIC_RELAXED) < 2u) {
        SvcLog("[vid] VtParavirt: flush slot=%u (nothing in flight, synchronous path)",
               (unsigned)hw_slot);
    }
    return 0;
}

VOID AppleVideoToolboxParavirtualizationUserClient::EncCloseThunk(VOID *ctx, UINT32 hw_slot)
{
    AppleVideoToolboxParavirtualizationUserClient *const self =
        static_cast<AppleVideoToolboxParavirtualizationUserClient *>(ctx);
    if (self == nullptr || hw_slot >= dagu_video::kDevMaxSessions ||
        self->slots_[hw_slot].used == false) {
        return;
    }
    dagu_video::Iris2Device *const dev = dagu_video::Device();
    dagu_video_hw_lock();
    if (dev != nullptr) {
        /* Stop/Release/Close are state-checked inside Iris2Device and return kDevErrState when a
         * step was already taken, so a half-torn session is still driven to SESSION_END. */
        (VOID)dev->StopOn(hw_slot);
        (VOID)dev->ReleaseResourcesOn(hw_slot);
        (VOID)dev->CloseSessionOn(hw_slot);
        dagu_video::AutoOppOnSessionClose(dev->ActiveSessionCount());
    }
    self->slots_[hw_slot].used = false;
    self->slots_[hw_slot].width = 0u;
    self->slots_[hw_slot].height = 0u;
    self->slots_[hw_slot].fps = 0u;
    self->slots_[hw_slot].bitrate = 0u;
    self->slots_[hw_slot].used = false;
    dagu_video_hw_unlock();
    SvcLog("[vid] VtParavirt: enc_close slot=%u", (unsigned)hw_slot);
}

/* ------------------------------------------------------------------------------------------- */
/* AppleVideoToolboxParavirtualizationDriver::newUserClient                                     */
/* ------------------------------------------------------------------------------------------- */

IOReturn AppleVideoToolboxParavirtualizationDriver::newUserClient(task_t owningTask,
                                                                 void *securityID, UInt32 type,
                                                                 OSDictionary *properties,
                                                                 IOUserClient **handler)
{
    if (handler == nullptr) {
        return kIOReturnBadArgument;
    }
    *handler = nullptr;
    /* IOServiceOpen(service, task, 0, &conn): the framework's only user-client type. No
     * entitlement check, unlike AppleD5500: the caller is videocodecd itself and the guest's
     * sandbox is what decides whether it may open this class, so a kernel-side check here could
     * only lock out the one process the service exists for. */
    if (static_cast<UINT32>(type) != 0u) {
        SvcLog("[vid] VtParavirt newUserClient: type 0x%x unsupported", (unsigned)type);
        return kIOReturnUnsupported;
    }
    /* No publish-state gate here: this method is only reachable once publish() attached and
     * started the driver, and publish() itself refuses to run on a device that never booted. */

    AppleVideoToolboxParavirtualizationUserClient *const client =
        OSTypeAlloc(AppleVideoToolboxParavirtualizationUserClient);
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
    *handler = client;
    return kIOReturnSuccess;
}

/* ------------------------------------------------------------------------------------------- */
/* publish / config / status                                                                   */
/* ------------------------------------------------------------------------------------------- */

extern "C" VOID dagu_video_enc_service_config(BOOL enable_hevc, UINT32 max_sessions)
{
    /* Clamp here (not in the core) so `video.status` and the boot log can report what the service
     * will actually do: 0 -> the core's default, then 1..kMaxEncSessions. */
    UINT32 max = max_sessions;
    if (max == 0u) {
        max = dagu_video::vtpv::kDefaultMaxSessions;
    }
    if (max > dagu_video::vtpv::kMaxEncSessions) {
        max = dagu_video::vtpv::kMaxEncSessions;
    }
    __atomic_store_n(&g_cfg_enable_hevc, enable_hevc, __ATOMIC_RELEASE);
    __atomic_store_n(&g_cfg_max_sessions, max, __ATOMIC_RELEASE);
}

extern "C" VOID dagu_video_enc_service_publish(VOID)
{
    /* Refuse -- without consuming the one-shot state -- on a device that never booted: advertising
     * an encoder we cannot drive would make every VT session fail with -12911 instead of quietly
     * falling back to the built-in codecs. `video.bringup` followed by `video.encpublish` still
     * works, which is the on-demand path the console exists for. */
    if (dagu_video::Device()->booted() == false) {
        SvcLog("[vid] VtParavirt publish skipped: device not booted (dagu-video=0? run "
               "`video.bringup` first)");
        return;
    }

    /* Idempotent: only the first caller moves the state off kStateNotTried. Both call sites
     * (`dagu_video_module_init()` at boot and `video.encpublish` from the console) run on normal
     * kernel threads, so an atomic exchange is enough. A failure is final. */
    if (__atomic_exchange_n(&g_publish_state, kStateInFlight, __ATOMIC_ACQ_REL) != kStateNotTried) {
        return;
    }

    /* Mounted on the platform expert, like AppleD5500. sheng mounts its own copy on
     * IOResources (getResourceService()); the guest matches by CLASS NAME
     * (IOServiceGetMatchingService on kIOServicePlane), so either parent works -- this repo
     * already has one proven attach point and one publish pattern, and reusing them keeps the two
     * services diagnosable with the same `ioreg`/registry reasoning. */
    IOService *const platform = IOService::getPlatform();
    if (platform == nullptr) {
        g_publish_state = kStateFailed;
        SvcLog("[vid] VtParavirt publish failed: no platform expert");
        return;
    }

    AppleVideoToolboxParavirtualizationDriver *const service =
        OSTypeAlloc(AppleVideoToolboxParavirtualizationDriver);
    if (service == nullptr) {
        g_publish_state = kStateFailed;
        SvcLog("[vid] VtParavirt publish failed: OSTypeAlloc");
        return;
    }
    if (!service->init()) {
        service->release();
        g_publish_state = kStateFailed;
        SvcLog("[vid] VtParavirt publish failed: init()");
        return;
    }

    /* The properties must exist before registerService(): the framework reads IOUserClientClass
     * when it calls IOServiceOpen, immediately after matching the class name. */
    service->setName("AppleVideoToolboxParavirtualizationDriver");
    service->setProperty("IOUserClientClass",
                         "AppleVideoToolboxParavirtualizationUserClient");

    if (!service->attach(platform)) {
        service->release();
        g_publish_state = kStateFailed;
        SvcLog("[vid] VtParavirt publish failed: attach(getPlatform())");
        return;
    }
    if (!service->start(platform)) {
        service->detach(platform);
        service->release();
        g_publish_state = kStateFailed;
        SvcLog("[vid] VtParavirt publish failed: start(getPlatform())");
        return;
    }
    /* Synchronous so that a console `video.encpublish`, or the boot itself, has the service
     * visible the moment this returns (the guest's dispatch_once cannot be retried). */
    service->registerService(kIOServiceSynchronous);

    g_publish_state = kStatePublished;
    (VOID)__atomic_store_n(&g_published, 1u, __ATOMIC_RELEASE);
    service->release();   /* the platform attachment holds the reference from here on */

    SvcLog("[vid] VtParavirt IOService published (hevc=%u max_sessions=%u)",
           (unsigned)(__atomic_load_n(&g_cfg_enable_hevc, __ATOMIC_RELAXED) ? 1u : 0u),
           (unsigned)__atomic_load_n(&g_cfg_max_sessions, __ATOMIC_RELAXED));
}

extern "C" BOOL dagu_video_enc_service_published(VOID)
{
    return (__atomic_load_n(&g_published, __ATOMIC_ACQUIRE) != 0u) ? true : false;
}

extern "C" VOID dagu_video_enc_service_stats(UINT32 *out_published, UINT32 *out_opens,
                                             UINT32 *out_active, UINT32 *out_frames,
                                             UINT32 *out_errors)
{
    if (out_published != nullptr) {
        *out_published =
            (__atomic_load_n(&g_publish_state, __ATOMIC_ACQUIRE) == kStatePublished) ? 1u : 0u;
    }
    if (out_opens != nullptr) *out_opens = __atomic_load_n(&g_opens, __ATOMIC_RELAXED);
    if (out_active != nullptr) *out_active = __atomic_load_n(&g_active, __ATOMIC_RELAXED);
    if (out_frames != nullptr) *out_frames = __atomic_load_n(&g_frames, __ATOMIC_RELAXED);
    if (out_errors != nullptr) *out_errors = __atomic_load_n(&g_errors, __ATOMIC_RELAXED);
}

/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Implemented in DaguRpmh.h (why DRV-2 has two Active TCS, why a slot is leased instead of
 * owned, and which register sequence this kernel uses). This file is the code:
 *
 *   ParseCmdDbEntry()      pure: one AOP database entry out of a caller's byte buffer
 *   LookupLevelIndex()     pure: the RPMh index of an ARC level request, never clamped
 *   Init()                 map DRV-2 (+ cmd-db) once, keep the raw maps in .bss
 *   SendActive()           one Active-mode TCS transaction: software claim, hardware second
 *                          opinion, program, trigger, poll, reclaim, release
 *   VoteArcLevel()         one client, one rail: max(all clients) -> one transaction
 *   VoteArcBatch()         one client, several rails: all-or-nothing, one transaction
 *   ClearClientVotes()     drop a client's votes, other clients keep their level
 *   QueryResource()        read-only cmd-db lookup for the console commands
 *   CmdDbImage()           the one cmd-db mapping, handed out instead of re-mapped per call
 *   GetStats()             counters + the tracked rails and their aggregates
 *
 * Concurrency. One byte-sized TAS lock (__atomic_test_and_set) serialises the tracked table
 * AND the TCS transaction that follows from it. That is not an optimisation decision: the
 * aggregate and the write derived from it must be one critical section, or two clients can
 * interleave "compute max" with "write max" and leave the hardware on the lower of the two.
 * No IOLockAlloc(), no static constructor, no boot-order dependency -- the lock is a .bss
 * byte and the module therefore also works from UsbDagu's earliest probe thread.
 *
 * Slot ownership lives in a software bitmap (g_tcsOwned[], rpmh-rsc.c's tcs_in_use) and not in
 * the hardware read-back. The order is: claim a free slot in the bitmap, then confirm with
 * CONTROL.TRIGGER/CMD_ENABLE that no foreign request is still in flight, then write the first
 * register. Reading the hardware first is what the old code did, and it is racy in exactly one
 * way that matters: the reclaim writes of a previous transaction may not have reached the bus
 * yet, so a slot this module had just released can read "free" while its command enable bit is
 * still on its way out. The bitmap has no such lag -- it is cleared by the same thread that
 * issued those writes -- so a slot is only ever re-programmed by the thread that owns it.
 *
 * There is no logging here on purpose: this unit is the shared hardware layer, its callers
 * own the log lines (they know which rail and which stream), and it stays free of DebugUtil
 * so the host test can compile it with nothing but clang. Diagnostics travel through
 * GetStats()/QueryResource(), which is what the console commands print.
 *
 * Zero static constructors: every object at file scope below is a zero-initialised POD. */
#include "DaguRpmh.h"

#if defined(DAGU_RPMH_KERNEL)
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#endif

namespace dagu_qcom {

namespace {

/* ============================================================================================
 * Small freestanding helpers (no <string.h>: this TU stays free of libc so the kernel and the
 * host test compile it identically).
 * ============================================================================================ */

void zeroMem(void* dst, UINTN bytes)
{
    UINT8* p = static_cast<UINT8*>(dst);
    for (UINTN i = 0; i < bytes; ++i) p[i] = 0u;
}

UINTN strLen(const char* s)
{
    UINTN n = 0u;
    while (s != nullptr && s[n] != 0) ++n;
    return n;
}

UINT16 rd16(const UINT8* p)
{
    return static_cast<UINT16>(static_cast<UINT16>(p[0]) |
                               static_cast<UINT16>(static_cast<UINT16>(p[1]) << 8));
}

UINT32 rd32(const UINT8* p)
{
    return static_cast<UINT32>(rd16(p)) | (static_cast<UINT32>(rd16(p + 2)) << 16);
}

/* [at, at + length) inside size, without wrapping. */
BOOL fits(UINTN at, UINTN length, UINTN size)
{
    return (at <= size) && (length <= size - at);
}

/* Copies a resource name into the 9-byte form used everywhere here: at most 8 significant
 * bytes and a NUL. A shorter name is NUL padded, so comparisons are byte-wise on 9 bytes. */
void copyName(char* dst, const char* src)
{
    UINT32 i = 0u;
    for (; i + 1u < kResourceNameBytes && src != nullptr && src[i] != 0; ++i) dst[i] = src[i];
    for (; i < kResourceNameBytes; ++i) dst[i] = 0;
}

/* Compares the 9-byte name form against a caller's C string. The walk stops at the first NUL
 * on both sides: a caller string is only as long as its terminator plus one, so comparing all
 * nine bytes unconditionally would read past it (and "cx.lvl" would then never match itself). */
BOOL nameEquals(const char* a, const char* b)
{
    for (UINT32 i = 0; i < kResourceNameBytes; ++i) {
        if (a[i] != b[i]) return FALSE;
        if (a[i] == 0) return TRUE;
    }
    return TRUE;
}

/* An entry id is an 8-byte NUL-padded field: equal to `name` when every byte matches up to
 * the name's NUL and the rest of the field is NUL. ("lcx.lvl" is 7 bytes, so byte 7 must be
 * 0; a "lcx.lvlX" entry is a different resource and must not be adopted.) */
BOOL idEquals(const UINT8* id, const char* name)
{
    UINTN i = 0u;
    for (; i < kCmdDbNameBytes && name[i] != 0; ++i) {
        if (id[i] != static_cast<UINT8>(name[i])) return FALSE;
    }
    if (name[i] != 0) return FALSE; /* longer than the field: cannot match anything */
    for (; i < kCmdDbNameBytes; ++i) {
        if (id[i] != 0u) return FALSE;
    }
    return TRUE;
}

BOOL clientIndex(RpmhClient client, UINT32* out)
{
    const UINT32 index = static_cast<UINT32>(client);
    if (index >= kMaxClients) return FALSE;
    *out = index;
    return TRUE;
}

/* ============================================================================================
 * Module state. All POD, all zero-initialised, no static constructor.
 * ============================================================================================ */

/* The one-byte TAS lock. __atomic_test_and_set works on a byte-sized object and is lock-free
 * on both arm64 and the host, which is what makes this usable from a bare probe thread. */
UINT8 g_lockWord;

RpmhBackend g_backend;
BOOL g_initialized;
BOOL g_backendInjected;

struct TrackState {
    RpmhTrackInfo info;
    RpmhResource res;
    BOOL sent; /* the hardware has been told at least once for this rail */
};

TrackState g_tracks[kMaxArcResources];
UINT32 g_rrNext; /* round-robin hint: the slot to try first */

/* The software ownership bitmap, rpmh-rsc.c's `tcs_in_use` (find_next_zero_bit / set_bit /
 * clear_bit at :552-583 and :661). One byte per Active TCS: a slot is "owned" from the moment a
 * transaction claims it until the same transaction releases it, and the claim is recorded before
 * any register of that transaction is written. Never read outside the module lock. */
UINT8 g_tcsOwned[kActiveTcsCount];

UINT32 g_sends;
UINT32 g_failures;
UINT32 g_timeouts;
UINT32 g_busy;
UINT32 g_lockTimeouts;
UINT32 g_tcsUsed[kActiveTcsCount];
UINT32 g_rscDrvId; /* DRV-2 + 0x00, read once when the window is armed */

void delayUs(UINT32 microseconds)
{
    if (g_backend.udelay != nullptr) g_backend.udelay(g_backend.context, microseconds);
}

BOOL lockAcquire()
{
    for (UINT32 i = 0; i < kLockTries; ++i) {
        if (__atomic_test_and_set(&g_lockWord, __ATOMIC_ACQUIRE) == 0) return TRUE;
        delayUs(kLockSpinUs);
    }
    return FALSE;
}

void lockRelease()
{
    __atomic_clear(&g_lockWord, __ATOMIC_RELEASE);
}

/* ============================================================================================
 * Kernel backend: the only IOKit in this file.
 *
 * The mapping rule is a hard one: the IOMemoryMap lives in .bss and is never released, because
 * a map that dies with a local means the very next vote touches freed kernel virtual memory.
 * The descriptor is released right after map(): the map retains it.
 * ============================================================================================ */
#if defined(DAGU_RPMH_KERNEL)
IOMemoryMap* g_rscMap;
volatile UINT8* g_rscVa;
IOMemoryMap* g_cmdDbMap;
volatile UINT8* g_cmdDbVa;

BOOL mapWindow(UINT64 physical, UINT32 bytes, IOMemoryMap** outMap, volatile UINT8** outVa)
{
    /* IODeviceMemory::withRange is IOPhysicalAddress/IOPhysicalLength/OSPtr in IOKit's own
     * spelling; with this tree's default (IOKIT_ENABLE_SHARED_PTR off) it is a raw pointer. */
    IODeviceMemory* memory = IODeviceMemory::withRange(static_cast<IOPhysicalAddress>(physical),
                                                      static_cast<IOPhysicalLength>(bytes));
    if (memory == nullptr) return FALSE;
    IOMemoryMap* map = memory->map(kIOMapAnywhere | kIOMapInhibitCache);
    memory->release();
    if (map == nullptr) return FALSE;
    *outMap = map;
    *outVa = reinterpret_cast<volatile UINT8*>(map->getVirtualAddress());
    return (*outVa != nullptr) ? TRUE : FALSE;
}

void barrier()
{
    __asm__ volatile("dsb sy" ::: "memory");
}

UINT32 kernelRead32(void* context, UINT32 offset)
{
    (void)context;
    if (g_rscVa == nullptr || offset >= kAppsRscSize) return 0u;
    return *reinterpret_cast<volatile UINT32*>(g_rscVa + offset);
}

void kernelWrite32(void* context, UINT32 offset, UINT32 value)
{
    (void)context;
    if (g_rscVa == nullptr || offset >= kAppsRscSize) return;
    *reinterpret_cast<volatile UINT32*>(g_rscVa + offset) = value;
    /* One fence per register write. A vote is a handful of writes on an event boundary
     * (stream start/stop, rail bring-up), so the cost is irrelevant next to the certainty
     * that the TCS sequence's groups cannot be reordered or merged. */
    barrier();
}

void kernelDelay(void* context, UINT32 microseconds)
{
    (void)context;
    IODelay(microseconds);
}

const UINT8* kernelCmdDb(void* context, UINTN* bytes)
{
    (void)context;
    if (bytes != nullptr) *bytes = 0u;
    if (g_cmdDbVa == nullptr) {
        if (mapWindow(kCmdDbPhys, kCmdDbSize, &g_cmdDbMap, &g_cmdDbVa) == FALSE) return nullptr;
    }
    if (bytes != nullptr) *bytes = static_cast<UINTN>(kCmdDbSize);
    return const_cast<const UINT8*>(g_cmdDbVa);
}
#endif /* DAGU_RPMH_KERNEL */

BOOL backendReady()
{
    return (g_backend.read32 != nullptr) && (g_backend.write32 != nullptr);
}

/* One-time arm. Callers hold the lock. */
INT32 initLocked()
{
    if (g_initialized) return kRpmhOk;

    if (!g_backendInjected) {
#if defined(DAGU_RPMH_KERNEL)
        if (g_rscVa == nullptr) {
            if (mapWindow(kAppsRscDrv2Phys, kAppsRscSize, &g_rscMap, &g_rscVa) == FALSE) {
                return kRpmhNoWindow;
            }
        }
        g_backend.context = nullptr;
        g_backend.read32 = &kernelRead32;
        g_backend.write32 = &kernelWrite32;
        g_backend.udelay = &kernelDelay;
        g_backend.cmd_db = &kernelCmdDb;
#else
        /* No platform backend in a host build: the test must inject one. */
        return kRpmhArgument;
#endif
    }
    if (!backendReady()) return kRpmhArgument;

    /* DRV-2 + 0x00: the firmware's own description of this DRV. Only one consumer reads it --
     * Bluetooth's layout sanity check, which used to read the register out of its private map --
     * and it is cached here so that check no longer needs a window of its own. Read-only. */
    g_rscDrvId = g_backend.read32(g_backend.context, 0u);

    g_initialized = TRUE;
    return kRpmhOk;
}

INT32 ensureInitLocked()
{
    return g_initialized ? kRpmhOk : initLocked();
}

/* ============================================================================================
 * Command database access (through the backend's cmd_db callback)
 * ============================================================================================ */

const UINT8* cmdDbBytesLocked(UINTN* bytes)
{
    if (bytes != nullptr) *bytes = 0u;
    if (g_backend.cmd_db == nullptr) return nullptr;
    UINTN length = 0u;
    const UINT8* db = g_backend.cmd_db(g_backend.context, &length);
    if (db == nullptr || length == 0u) return nullptr;
    if (bytes != nullptr) *bytes = length;
    return db;
}

BOOL cmdDbReadyLocked()
{
    UINTN bytes = 0u;
    const UINT8* db = cmdDbBytesLocked(&bytes);
    if (db == nullptr || bytes < static_cast<UINTN>(kCmdDbHeaderBytes)) return FALSE;
    return (rd32(db + 4u) == kCmdDbMagic) ? TRUE : FALSE;
}

/* ============================================================================================
 * Active TCS transactions
 * ============================================================================================ */

UINT32 tcsBase(UINT32 tcs)
{
    return kTcsOffset + (kTcsStride * tcs);
}

/* Read-only: a TCS still owns its commands when CONTROL.TRIGGER is up or CMD_ENABLE is
 * non-zero. Both are the fields the kernel's rpmh_rsc_send_data clears before reusing a TCS,
 * so they are exactly "someone else's request is in flight". */
BOOL tcsBusy(UINT32 tcs)
{
    const UINT32 base = tcsBase(tcs);
    const UINT32 control = g_backend.read32(g_backend.context, base + kTcsControl);
    const UINT32 enable = g_backend.read32(g_backend.context, base + kTcsCmdEnable);
    if ((control & kTcsAmcModeTrigger) != 0u) return TRUE;
    if (enable != 0u) return TRUE;
    return FALSE;
}

/* Claims a free Active TCS in the software bitmap, touching no register but the read-only busy
 * probe. Two checks, in this order:
 *
 *   1. `g_tcsOwned[slot]` must be clear. This is authoritative: the bitmap is only ever set by
 *      the transaction that is about to write that slot and cleared by the same transaction, so
 *      a set bit cannot be a stale hardware artefact.
 *   2. the hardware second opinion: CONTROL.TRIGGER must be clear and CMD_ENABLE zero. That is
 *      what catches a request the *kernel's own* rpmh driver (or the firmware) still has in
 *      flight on this DRV; our bitmap knows nothing about it.
 *
 * A slot that fails (2) is left unclaimed rather than marked: it is not ours to own, and the
 * next attempt must be able to claim it once the foreign request completes.
 *
 * kInvalidTcs means no slot passed both checks for the whole budget; the caller must then write
 * NOTHING at all. */
UINT32 claimTcs()
{
    for (UINT32 attempt = 0; attempt < kBusyRetries; ++attempt) {
        for (UINT32 step = 0; step < kActiveTcsCount; ++step) {
            const UINT32 tcs = (g_rrNext + step) % kActiveTcsCount;
            if (g_tcsOwned[tcs] != 0u) continue; /* (1) software ownership first */
            if (tcsBusy(tcs)) continue;          /* (2) hardware second opinion */
            g_tcsOwned[tcs] = 1u;
            return tcs;
        }
        delayUs(kBusyRetryUs);
    }
    return kInvalidTcs;
}

void releaseTcs(UINT32 tcs)
{
    if (tcs < kActiveTcsCount) g_tcsOwned[tcs] = 0u;
}

/* The kernel's __tcs_buffer_write + rpmh_rsc_send_data order, with the reclaim the reference
 * board's phase-B console needed (CMD_ENABLE/WAIT_FOR_CMPL cleared whether or not the request
 * completed -- leaving them set makes the kernel's next request on this TCS report
 * "incomplete"). Callers hold the lock. */
INT32 sendActiveLocked(const RpmhCmd* cmds, UINT32 count)
{
    if (cmds == nullptr || count == 0u) return kRpmhArgument;
    if (count > kMaxCmdsPerTcs) return kRpmhTooMany;
    if (!backendReady()) return kRpmhArgument;
    for (UINT32 c = 0; c < count; ++c) {
        if (cmds[c].addr == 0u) return kRpmhArgument; /* a resource with no address is unusable */
    }

    const UINT32 tcs = claimTcs();
    if (tcs == kInvalidTcs) {
        g_busy++;
        g_failures++;
        return kRpmhBusy;
    }

    const UINT32 base = tcsBase(tcs);
    const UINT32 mask = 1u << tcs;

    /* 1. Arm this TCS's completion latch with a read-modify-write: the kernel owns the other
     *    bit(s) and its interrupt state must survive our vote. */
    g_backend.write32(g_backend.context, kTcsOffset + kDrvIrqEnable,
                      g_backend.read32(g_backend.context, kTcsOffset + kDrvIrqEnable) | mask);

    /* 2. Drop CONTROL (a stale AMC/TRIGGER would confuse the poll) and clear the completion
     *    latch before programming. */
    g_backend.write32(g_backend.context, base + kTcsControl, 0u);
    g_backend.write32(g_backend.context, kTcsOffset + kDrvIrqClear, mask);

    /* 3. Program the commands, then their wait mask and enable. */
    UINT32 enableMask = 0u;
    UINT32 waitMask = 0u;
    const UINT32 msgId = kCmdMsgIdLen | kCmdMsgIdRespReq | kCmdMsgIdWrite;
    for (UINT32 c = 0; c < count; ++c) {
        const UINT32 cmd = base + (kCmdStride * c);
        g_backend.write32(g_backend.context, cmd + kTcsCmdMsgId, msgId);
        g_backend.write32(g_backend.context, cmd + kTcsCmdAddr, cmds[c].addr);
        g_backend.write32(g_backend.context, cmd + kTcsCmdData, cmds[c].data);
        enableMask |= 1u << c;
        if (cmds[c].wait_cmpl) waitMask |= 1u << c;
    }
    g_backend.write32(g_backend.context, base + kTcsCmdWaitForCmpl, waitMask);
    g_backend.write32(g_backend.context, base + kTcsCmdEnable, enableMask);

    /* 4. AMC mode enable, then enable + trigger: the two writes must not be merged. */
    g_backend.write32(g_backend.context, base + kTcsControl, kTcsAmcModeEnable);
    g_backend.write32(g_backend.context, base + kTcsControl, kTcsAmcModeEnable | kTcsAmcModeTrigger);

    /* 5. Poll the latch at DRV-2 + 0x0D04 (NOT DRV-2 + 0x04, which is a different register
     *    and reads a constant 0). A request with no waiting command has nothing to poll. */
    BOOL done = (waitMask == 0u) ? TRUE : FALSE;
    if (!done) {
        for (UINT32 i = 0; i < kPollTries; ++i) {
            if ((g_backend.read32(g_backend.context, kTcsOffset + kDrvIrqStatus) & mask) != 0u) {
                done = TRUE;
                break;
            }
            delayUs(kPollDelayUs);
        }
    }

    /* 6. Reclaim the TCS either way. */
    g_backend.write32(g_backend.context, kTcsOffset + kDrvIrqClear, mask);
    g_backend.write32(g_backend.context, base + kTcsControl, 0u);
    g_backend.write32(g_backend.context, base + kTcsCmdEnable, 0u);
    g_backend.write32(g_backend.context, base + kTcsCmdWaitForCmpl, 0u);

    /* 7. Release the software claim. No return statement sits between step 1 and this line, so
     *    the success path and the timeout path both pass through it: a leaked slot is impossible
     *    without an exception, and this TU is built with exceptions off. */
    releaseTcs(tcs);

    if (done) {
        g_sends++;
        g_tcsUsed[tcs]++;
        g_rrNext = (tcs + 1u) % kActiveTcsCount;
        return kRpmhOk;
    }
    g_failures++;
    g_timeouts++;
    return kRpmhTimeout;
}

/* ============================================================================================
 * The tracked-rail table and the max-of-clients aggregation
 * ============================================================================================ */

TrackState* findTrackLocked(const char* name)
{
    for (UINT32 i = 0; i < kMaxArcResources; ++i) {
        if (g_tracks[i].info.used && nameEquals(g_tracks[i].info.name, name)) return &g_tracks[i];
    }
    return nullptr;
}

/* Finds a rail, or claims a slot for it and parses the resource out of the cmd-db. A track is
 * memory only: claiming one records no client vote and writes no register, so a failed batch
 * that created tracks left nothing inconsistent behind. */
INT32 resolveTrackLocked(const char* name, TrackState** out)
{
    *out = nullptr;
    TrackState* track = findTrackLocked(name);
    if (track != nullptr) {
        *out = track;
        return kRpmhOk;
    }

    if (!cmdDbReadyLocked()) return kRpmhNoWindow;
    UINTN bytes = 0u;
    const UINT8* db = cmdDbBytesLocked(&bytes);
    if (db == nullptr) return kRpmhNoWindow;

    RpmhResource res;
    zeroMem(&res, sizeof(res));
    const INT32 rc = ParseCmdDbEntry(db, bytes, name, &res);
    if (rc != kRpmhOk) return rc;

    for (UINT32 i = 0; i < kMaxArcResources; ++i) {
        if (g_tracks[i].info.used) continue;
        TrackState* claimed = &g_tracks[i];
        zeroMem(claimed, sizeof(*claimed));
        claimed->info.used = TRUE;
        for (UINT32 n = 0; n < kResourceNameBytes; ++n) claimed->info.name[n] = res.name[n];
        claimed->info.addr = res.addr;
        claimed->info.level_count = res.level_count;
        claimed->res = res;
        *out = claimed;
        return kRpmhOk;
    }
    return kRpmhTooMany;
}

/* max(this request, every other client's request). */
UINT32 aggregateLocked(const TrackState* track, UINT32 client, UINT32 vlvl)
{
    UINT32 highest = vlvl;
    for (UINT32 c = 0; c < kMaxClients; ++c) {
        if (c != client && track->info.client_vlvl[c] > highest) {
            highest = track->info.client_vlvl[c];
        }
    }
    return highest;
}

BOOL needTransactionLocked(const TrackState* track, UINT32 aggregate, UINT32 index)
{
    if (!track->sent) return TRUE;
    if (track->info.applied_vlvl != aggregate) return TRUE;
    if (track->info.applied_idx != index) return TRUE;
    return FALSE;
}

void commitLocked(TrackState* track, UINT32 index, UINT32 aggregate)
{
    track->info.applied_vlvl = aggregate;
    track->info.applied_idx = index;
    track->sent = TRUE;
}

/* One batch, lock held. Every vote is resolved and indexed before anything is written, so an
 * invalid entry (an unknown rail, a level above the table, a duplicate name) rejects the whole
 * batch and leaves every client record and every register untouched. */
INT32 voteBatchLocked(RpmhClient client, const RpmhArcVote* votes, UINT32 count)
{
    if (votes == nullptr || count == 0u) return kRpmhArgument;
    if (count > kMaxCmdsPerTcs) return kRpmhTooMany;
    UINT32 index = 0u;
    if (!clientIndex(client, &index)) return kRpmhArgument;

    TrackState* tracks[kMaxCmdsPerTcs];
    UINT32 aggregates[kMaxCmdsPerTcs];
    UINT32 indices[kMaxCmdsPerTcs];

    for (UINT32 i = 0; i < count; ++i) {
        if (votes[i].name == nullptr || votes[i].name[0] == 0) return kRpmhArgument;
        for (UINT32 j = 0; j < i; ++j) {
            if (nameEquals(votes[j].name, votes[i].name)) return kRpmhArgument;
        }
        TrackState* track = nullptr;
        INT32 rc = resolveTrackLocked(votes[i].name, &track);
        if (rc != kRpmhOk) return rc;
        const UINT32 aggregate = aggregateLocked(track, index, votes[i].vlvl);
        UINT32 levelIndex = 0u;
        rc = LookupLevelIndex(track->res, aggregate, &levelIndex, nullptr);
        if (rc != kRpmhOk) return rc; /* above the whole table: refuse, never clamp */
        tracks[i] = track;
        aggregates[i] = aggregate;
        indices[i] = levelIndex;
    }

    BOOL needed = FALSE;
    for (UINT32 i = 0; i < count; ++i) {
        if (needTransactionLocked(tracks[i], aggregates[i], indices[i])) needed = TRUE;
    }

    if (needed) {
        RpmhCmd cmds[kMaxCmdsPerTcs];
        for (UINT32 i = 0; i < count; ++i) {
            cmds[i].addr = tracks[i]->res.addr;
            cmds[i].data = indices[i];
            cmds[i].wait_cmpl = TRUE;
        }
        const INT32 rc = sendActiveLocked(cmds, count);
        if (rc != kRpmhOk) return rc; /* nothing committed: the aggregate table stays truthful */
        for (UINT32 i = 0; i < count; ++i) {
            commitLocked(tracks[i], indices[i], aggregates[i]);
        }
    }

    /* Only now does the client's own request become part of the aggregate. */
    for (UINT32 i = 0; i < count; ++i) tracks[i]->info.client_vlvl[index] = votes[i].vlvl;
    return kRpmhOk;
}

} /* namespace */

/* ============================================================================================
 * A. Pure cmd-db half
 * ============================================================================================ */

INT32 ParseCmdDbEntry(const UINT8* db, UINTN db_size, const char* res_name, RpmhResource* out)
{
    if (db == nullptr || res_name == nullptr || out == nullptr) return kRpmhArgument;
    zeroMem(out, sizeof(*out));
    copyName(out->name, res_name);

    /* A name longer than the 8-byte field cannot be represented: 8 characters plus a NUL is
     * the longest legal request. */
    if (strLen(res_name) > static_cast<UINTN>(kCmdDbNameBytes)) return kRpmhArgument;
    if (db_size < static_cast<UINTN>(kCmdDbHeaderBytes)) return kRpmhNoMagic;
    if (rd32(db + 4u) != kCmdDbMagic) return kRpmhNoMagic;

    for (UINT32 s = 0; s < kCmdDbSlaveCount; ++s) {
        const UINT8* slave = db + 8u + (static_cast<UINTN>(kCmdDbSlaveBytes) * s);
        if (rd16(slave) == 0u) break; /* a zero id ends the slave list */

        const UINTN heads = static_cast<UINTN>(kCmdDbHeaderBytes) + rd16(slave + 2u);
        const UINTN data = static_cast<UINTN>(kCmdDbHeaderBytes) + rd16(slave + 4u);
        const UINTN entries = rd16(slave + 6u);
        if (!fits(heads, entries * static_cast<UINTN>(kCmdDbEntryBytes), db_size)) {
            return kRpmhCorrupt;
        }

        for (UINTN e = 0; e < entries; ++e) {
            const UINT8* entry = db + heads + (static_cast<UINTN>(kCmdDbEntryBytes) * e);
            if (!idEquals(entry, res_name)) continue;

            const UINT32 address = rd32(entry + 16u);
            const UINTN auxLength = rd16(entry + 20u);
            const UINTN auxAt = data + rd16(entry + 22u);
            if (address == 0u) return kRpmhCorrupt;
            if (!fits(auxAt, auxLength, db_size)) return kRpmhCorrupt;

            out->addr = address;
            out->level_count = 0u;
            for (UINTN l = 0; (l + 1u) < auxLength && out->level_count < kMaxLevels; l += 2u) {
                const UINT16 level = rd16(db + auxAt + l);
                /* The table is zero padded, so a zero behind the first entry ends it. The
                 * first entry may legitimately be 0 (the RET corner), which is why only a
                 * later zero stops the walk. */
                if (out->level_count != 0u && level == 0u) break;
                out->levels[out->level_count] = level;
                out->level_count++;
            }
            out->valid = TRUE;
            return kRpmhOk;
        }
    }
    return kRpmhNotFound;
}

INT32 LookupLevelIndex(const RpmhResource& resource, UINT32 vlvl, UINT32* out_idx, BOOL* out_exact)
{
    if (out_idx == nullptr) return kRpmhArgument;
    if (!resource.valid) return kRpmhArgument;
    if (resource.level_count == 0u) return kRpmhNoLevels;
    if (resource.level_count > kMaxLevels) return kRpmhCorrupt;

    if (vlvl == 0u) {
        /* Index 0 is the off vote for every ARC resource, and it is exact by construction:
         * a zero request means "withdraw", not "the table's level 0". */
        *out_idx = 0u;
        if (out_exact != nullptr) *out_exact = TRUE;
        return kRpmhOk;
    }
    for (UINT32 i = 0; i < resource.level_count; ++i) {
        if (static_cast<UINT32>(resource.levels[i]) >= vlvl) {
            *out_idx = i;
            if (out_exact != nullptr) {
                *out_exact = (static_cast<UINT32>(resource.levels[i]) == vlvl) ? TRUE : FALSE;
            }
            return kRpmhOk;
        }
    }
    /* Above the whole table. Clamping to the top corner here would hand a driver a rail it
     * did not ask for and report success, so it is an error. *out_idx is left alone. */
    return kRpmhLevelUnsupported;
}

/* ============================================================================================
 * B. Transactions
 * ============================================================================================ */

INT32 Init()
{
    if (!lockAcquire()) {
        g_lockTimeouts++;
        return kRpmhBusy;
    }
    const INT32 rc = initLocked();
    lockRelease();
    return rc;
}

void SetBackendForTest(const RpmhBackend& backend)
{
    if (!lockAcquire()) {
        g_lockTimeouts++;
        return;
    }
    g_backend = backend;
    g_backendInjected = TRUE;
    zeroMem(g_tracks, sizeof(g_tracks));
    g_rrNext = 0u;
    g_sends = 0u;
    g_failures = 0u;
    g_timeouts = 0u;
    g_busy = 0u;
    g_lockTimeouts = 0u;
    zeroMem(g_tcsUsed, sizeof(g_tcsUsed));
    zeroMem(g_tcsOwned, sizeof(g_tcsOwned));
    g_rscDrvId = 0u;
    g_initialized = FALSE;
    lockRelease();
}

void ResetForTest()
{
    if (!lockAcquire()) {
        g_lockTimeouts++;
        return;
    }
    zeroMem(&g_backend, sizeof(g_backend));
    g_backendInjected = FALSE;
    zeroMem(g_tracks, sizeof(g_tracks));
    g_rrNext = 0u;
    g_sends = 0u;
    g_failures = 0u;
    g_timeouts = 0u;
    g_busy = 0u;
    g_lockTimeouts = 0u;
    zeroMem(g_tcsUsed, sizeof(g_tcsUsed));
    zeroMem(g_tcsOwned, sizeof(g_tcsOwned));
    g_rscDrvId = 0u;
    g_initialized = FALSE;
    /* The kernel's window mappings deliberately survive: re-mapping would leak a map, and the
     * only caller of this is a host test. */
    lockRelease();
}

void SetTcsOwnerForTest(UINT32 tcs, BOOL owned)
{
    if (tcs >= kActiveTcsCount) return;
    if (!lockAcquire()) {
        g_lockTimeouts++;
        return;
    }
    g_tcsOwned[tcs] = (owned != FALSE) ? 1u : 0u;
    lockRelease();
}

INT32 SendActive(const RpmhCmd* cmds, UINT32 count)
{
    if (!lockAcquire()) {
        g_lockTimeouts++;
        return kRpmhBusy;
    }
    INT32 rc = ensureInitLocked();
    if (rc == kRpmhOk) rc = sendActiveLocked(cmds, count);
    lockRelease();
    return rc;
}

/* ============================================================================================
 * C. Aggregation
 * ============================================================================================ */

INT32 VoteArcLevel(RpmhClient client, const char* res_name, UINT32 vlvl,
                   UINT32* out_applied_vlvl, UINT32* out_applied_idx)
{
    if (out_applied_vlvl != nullptr) *out_applied_vlvl = 0u;
    if (out_applied_idx != nullptr) *out_applied_idx = 0u;
    if (res_name == nullptr || res_name[0] == 0) return kRpmhArgument;

    RpmhArcVote vote;
    vote.name = res_name;
    vote.vlvl = vlvl;

    if (!lockAcquire()) {
        g_lockTimeouts++;
        return kRpmhBusy;
    }
    INT32 rc = ensureInitLocked();
    if (rc == kRpmhOk) rc = voteBatchLocked(client, &vote, 1u);
    if (rc == kRpmhOk) {
        TrackState* track = findTrackLocked(res_name);
        if (track != nullptr) {
            if (out_applied_vlvl != nullptr) *out_applied_vlvl = track->info.applied_vlvl;
            if (out_applied_idx != nullptr) *out_applied_idx = track->info.applied_idx;
        }
    }
    lockRelease();
    return rc;
}

INT32 VoteArcBatch(RpmhClient client, const RpmhArcVote* votes, UINT32 count)
{
    if (!lockAcquire()) {
        g_lockTimeouts++;
        return kRpmhBusy;
    }
    INT32 rc = ensureInitLocked();
    if (rc == kRpmhOk) rc = voteBatchLocked(client, votes, count);
    lockRelease();
    return rc;
}

INT32 ClearClientVotes(RpmhClient client)
{
    UINT32 index = 0u;
    if (!clientIndex(client, &index)) return kRpmhArgument;

    if (!lockAcquire()) {
        g_lockTimeouts++;
        return kRpmhBusy;
    }
    INT32 rc = ensureInitLocked();

    /* Each pass clears up to kMaxCmdsPerTcs rails, and a cleared rail stops being selected,
     * so the loop is bounded by kMaxArcResources. */
    while (rc == kRpmhOk) {
        RpmhArcVote votes[kMaxCmdsPerTcs];
        UINT32 count = 0u;
        for (UINT32 i = 0; i < kMaxArcResources && count < kMaxCmdsPerTcs; ++i) {
            if (!g_tracks[i].info.used) continue;
            if (g_tracks[i].info.client_vlvl[index] == 0u) continue;
            votes[count].name = g_tracks[i].info.name;
            votes[count].vlvl = 0u;
            count++;
        }
        if (count == 0u) break;
        rc = voteBatchLocked(client, votes, count);
    }
    lockRelease();
    return rc;
}

/* ============================================================================================
 * D. Diagnostics
 * ============================================================================================ */

INT32 QueryResource(const char* res_name, RpmhResource* out)
{
    if (res_name == nullptr || res_name[0] == 0 || out == nullptr) return kRpmhArgument;
    if (!lockAcquire()) {
        g_lockTimeouts++;
        return kRpmhBusy;
    }
    INT32 rc = ensureInitLocked();
    if (rc == kRpmhOk) {
        UINTN bytes = 0u;
        const UINT8* db = cmdDbBytesLocked(&bytes);
        if (db == nullptr) {
            rc = kRpmhNoWindow;
        } else {
            rc = ParseCmdDbEntry(db, bytes, res_name, out);
        }
    }
    lockRelease();
    return rc;
}

/* The cmd-db image, shared instead of re-mapped per call. A caller that wants the whole database
 * (Media/Audio's console survey reports its version, checksum, slave ids, priorities and aux
 * geometry) walks this one mapping; there is exactly one 0x80860000 in the tree and it is the
 * kernel backend's. Read-only: the caller must not write through the returned pointer. */
INT32 CmdDbImage(const UINT8** out_db, UINTN* out_bytes)
{
    if (out_db == nullptr || out_bytes == nullptr) return kRpmhArgument;
    *out_db = nullptr;
    *out_bytes = 0u;

    if (!lockAcquire()) {
        g_lockTimeouts++;
        return kRpmhBusy;
    }
    INT32 rc = ensureInitLocked();
    if (rc == kRpmhOk) {
        UINTN bytes = 0u;
        const UINT8* db = cmdDbBytesLocked(&bytes);
        if (db == nullptr || bytes == 0u) {
            rc = kRpmhNoWindow;
        } else {
            *out_db = db;
            *out_bytes = bytes;
        }
    }
    lockRelease();
    return rc;
}

void GetStats(RpmhStats* out)
{
    if (out == nullptr) return;
    zeroMem(out, sizeof(*out));

    if (!lockAcquire()) {
        /* Counters-only snapshot: a caller printing diagnostics must never block a vote, and
         * a torn copy of the track table would be worse than no copy at all. */
        g_lockTimeouts++;
        out->initialized = g_initialized;
        out->rscDrvId = g_rscDrvId;
        out->sends = g_sends;
        out->failures = g_failures;
        out->timeouts = g_timeouts;
        out->busy = g_busy;
        out->lockTimeouts = g_lockTimeouts;
        return;
    }

    out->initialized = g_initialized;
    out->backendInjected = g_backendInjected;
    out->rscReady = backendReady();
    out->cmdDbReady = g_initialized ? cmdDbReadyLocked() : FALSE;
    out->rscDrvId = g_rscDrvId;
    out->sends = g_sends;
    out->failures = g_failures;
    out->timeouts = g_timeouts;
    out->busy = g_busy;
    out->lockTimeouts = g_lockTimeouts;
    for (UINT32 t = 0; t < kActiveTcsCount; ++t) {
        out->tcs_used[t] = g_tcsUsed[t];
        out->tcs_owned[t] = (g_tcsOwned[t] != 0u) ? TRUE : FALSE;
    }

    UINT32 tracked = 0u;
    for (UINT32 i = 0; i < kMaxArcResources; ++i) {
        if (!g_tracks[i].info.used) continue;
        out->arcs[tracked] = g_tracks[i].info;
        tracked++;
    }
    out->tracked = tracked;
    lockRelease();
}

} /* namespace dagu_qcom */

/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* M2 Audio Phase B on dagu (Xiaomi Pad 6, SM8250-AC): bring the ADSP up, open the GLINK
 * "apr_audio_svc" transport on SMEM items 478/479/480 and prove APR v2 is alive with one
 * read-only Q6AFE query. DaguAudioLink.h is the map of the steps and of every field below.
 *
 * Two details are taken from the board that already runs this exact LPASS block, not invented:
 *
 *   - the APPS allocates 478 and 479 *before* the ADSP has an opinion about them
 *     (refs/other/SM8150_UniXNU-j716f-Denis0x00/package/audio/J716fAdspProbe.cpp:951-964), and
 *     item 480 only ever appears later: the ADSP creates it while its firmware initialises, so
 *     the poll loop watches the item table for it and binds it with qcom_glink_set_rx();
 *   - the descriptor's four words are (tx_tail, tx_head, rx_tail, rx_head) and our FIFO is the
 *     TX one, so the link is initialised with tx = {&d[1], &d[0]} and rx = {&d[3], &d[2]}.
 *
 * The IPC transport is the one doorbell the boot already armed: LPASS/GLINK_QMP on GIC SPI 229
 * (DaguAdspLoad.cpp step 4). After the channel opens one kernel thread polls the link every
 * 5 ms; that thread is what serves `audio.ping` minutes after `audio.boot` returned, so the
 * console never has to poll GLINK itself. Link state is guarded by one blocking IOLock because
 * the poll thread, the Phase D stream thread, the console thread and the boot thread all enter
 * the state machine; no caller ever runs in interrupt context, and the open state readers
 * (dagu_audio_link_open) are lock-free via one cached atomic.
 *
 * D-019: "types.h" spellings only, DebugUtil v2 only, no static constructor (every file-scope
 * object below is a zero-initialised POD). */
#include "types.h"
#include "DaguAudioLink.h"
#include "../board/DaguAudioBoard.h"
#include "DaguQ6Apr.h"                 /* ipc/: APR v2 framing + the "apr_audio_svc" channel */
#include "soc/Qcom/ipc/QcomGlink.h"        /* package/soc/Qcom/ipc: the shared GLINK engine */
#include "soc/Qcom/scm/QcomScm.h"          /* package/soc/Qcom/scm: SMC ids, IPCC doorbells */
#include "soc/Qcom/ipc/QcomSmem.h"
#include "soc/Qcom/ipc/QcomSmp2p.h"
#include "debug/DebugUtil.h"

#if defined(DAGU_AUDIO_KERNEL)

#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <mach/mach_time.h>
#include <string.h>

namespace {

/* ---------------------------------------------------------------------------------------------
 * Windows and little helpers
 * ------------------------------------------------------------------------------------------- */
struct Window {
    IOMemoryMap *map;
    volatile UINT8 *va;
};

/* The TCSR block is the only window Phase B has to map itself: the SMEM and IPCC windows stay
 * mapped by the boot and are reached through dagu_audio_adsp_{smem,ipcc}_window(). */
Window gTcsr = {};

BOOL mapWindow(Window *window, UINT64 base, UINT64 bytes)
{
    if (!window) return false;
    if (window->map) {
        window->map->release();
        window->map = nullptr;
    }
    window->va = nullptr;
    /* IOKit signature: IOPhysicalAddress / IOByteCount / IOOptionBits are IOKit's own types. */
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

UINT32 rd32(volatile UINT8 *base, UINT32 offset)
{
    return *reinterpret_cast<volatile UINT32 *>(base + offset);
}

VOID wr32(volatile UINT8 *base, UINT32 offset, UINT32 value)
{
    *reinterpret_cast<volatile UINT32 *>(base + offset) = value;
}

/* Wire fields are little-endian regardless of what the host happens to be: every payload this
 * unit decodes byte by byte (DaguQ6Apr does the same) so an arm64 host is never assumed. */
UINT32 le32(const UINT8 *base, UINT32 offset)
{
    return (UINT32)base[offset] | ((UINT32)base[offset + 1u] << 8) |
           ((UINT32)base[offset + 2u] << 16) | ((UINT32)base[offset + 3u] << 24);
}

UINT32 nowMs(VOID)
{
    UINT64 nanoseconds = 0u;
    absolutetime_to_nanoseconds(mach_absolute_time(), &nanoseconds);
    return (UINT32)(nanoseconds / 1000000ull);
}

/* ---------------------------------------------------------------------------------------------
 * State (all zero-initialised BSS: no static constructor)
 * ------------------------------------------------------------------------------------------- */
DaguAudioPhaseBState gPhaseB = {};
QcomGlink gLink = {};
QcomGlinkApr gApr = {};
QcomGlinkChannel *gAprChannel = nullptr;
QcomSmem gSmemView = {};
QcomSmemPartition gPart = {};
volatile UINT8 *gSmemBase = nullptr;
volatile UINT8 *gIpccBase = nullptr;

/* One blocking lock around the GLINK state machine -- j716f's g.glinkLock.
 *
 * Callers are all kernel threads: linkThread (the 5 ms poll), streamThread (the Phase D period
 * loop), the Phase C tone thread, the USB console thread and the boot thread. None of them,
 * and none of the three GLINK callbacks (which run *inside* the lock), is ever in interrupt
 * context, and every critical section is a bounded FIFO walk: no I/O, no sleeping while held.
 * A mutex is therefore the right primitive.
 *
 * The v16b code busy-waited 200 ms on a hand-rolled flag and then entered the state machine
 * *without* the lock, which is how linkThread came to race a rebuild. This lock is allocated
 * once (see ensureLinkLock), never freed, and valid for the life of the kernel. */
IOLock *gLinkLock = nullptr;
volatile UINT32 gLinkLockState = 0u; /* 0 = not yet, 1 = allocating, 2 = ready, 3 = failed */
volatile UINT32 gLinkLockWarned = 0u;
/* Cached "open on both sides" and ADSP FATAL state. Both are written only under gLinkLock and
 * read lock-free by dagu_audio_link_open(), which the Phase D engine calls before every
 * period: taking gLinkLock at 500 Hz starved linkThread on v16b. */
volatile UINT32 gLinkOpen = 0u;
volatile UINT32 gLinkFatal = 0u;
volatile UINT32 gBusy = 0u;
volatile UINT32 gPollerStarted = 0u;
volatile UINT32 gPollerRunning = 0u;

/* The probe reply handshake: the receive callback fills the payload, then publishes `done`. */
volatile UINT32 gPingToken = 0u;
volatile UINT32 gPingDone = 0u;
volatile UINT32 gPingAlive = 0u;
volatile UINT32 gPingOpcode = 0u;
volatile UINT32 gPingStatus = 0u;

/* ---- generic APR traffic (dagu_audio_link_send_apr / send_raw / pump) ----
 *
 * One synchronous transaction at a time, so the token-matched reply needs exactly one slot.
 * Tokens start above 0x10000 so they can never collide with the small pingCount sequence the
 * probe path uses. `gSyncToken == 0` means idle. The reply payload is copied here, out of the
 * GLINK receive callback, because the FIFO buffer is only valid during that call. */
constexpr UINT32 kSyncTokenBase = 0x10000u;
constexpr UINT32 kEventPayloadBytes = 64u;
constexpr UINT32 kSendRetryMs = 500u;
volatile UINT32 gSyncToken = 0u;
volatile UINT32 gSyncDone = 0u;
volatile UINT32 gSyncBusy = 0u;
volatile UINT32 gSyncSeq = 0u;
volatile UINT32 gWriteDone = 0u;
UINT32 gSyncOpcode = 0u;
UINT32 gSyncStatus = 0u;
UINT32 gSyncBytes = 0u;
UINT8 gSyncPayload[DAGU_AUDIO_APR_REPLY_BYTES] = {};

/* Unsolicited-packet snapshot for the deferred handler. Written under gLinkLock by the receive
 * callback, consumed by serviceLink() after the lock is dropped, so a handler may send again. */
DaguAudioLinkEventFn gEventFn = nullptr;
VOID *gEventCtx = nullptr;
volatile UINT32 gEventPending = 0u;
UINT32 gEventOpcode = 0u;
UINT32 gEventBytes = 0u;
UINT8 gEventPayload[kEventPayloadBytes] = {};

/* ---- ASM_DATA_EVENT_READ_DONE_V2 capture queue (Phase E capture side) ----
 *
 * The receive callback runs *inside* gLinkLock, so head/tail here need no lock of their own:
 * linkReceive() is the only writer and every reader (pop/drain) takes gLinkLock. Count is a
 * separate relaxed atomic because callers poll it on their own period without the lock.
 *
 * 16 entries, mask 15: the reference board's ring (J716fAdspProbe.cpp:194-197,602-608) but with
 * one deliberate difference -- when the ring is full we drop the *oldest* entry and keep
 * advancing, so the producer can never wedge and the consumer always sees the freshest events.
 * The payload is the vendor's asm_data_event_read_done_v2 (apr_audio-v2.h:7409): the first six
 * little-endian words (status, buf_addr_lsw/msw, mem_map_handle, total_size, offset) are always
 * there, timestamp_lsw/msw and flags follow, and only the newer 44-byte form carries num_frames
 * (+36) and seq_id (+40). Decoding follows J716fQ6Apr.c:91-106 exactly, so a short payload still
 * bumps the counter (the event happened) but is not queued. */
constexpr UINT32 kReadDoneQueueSize = 16u;
constexpr UINT32 kReadDoneQueueMask = kReadDoneQueueSize - 1u; /* 15u */
constexpr UINT32 kOpcodeAsmReadDoneV2 = 0x00010D9Au; /* ASM_DATA_EVENT_READ_DONE_V2 */
constexpr UINT32 kReadDoneMinBytes = 24u;            /* status .. offset */
constexpr UINT32 kReadDoneNumFramesBytes = 40u;      /* payload_size gate for +36 */
constexpr UINT32 kReadDoneNumFramesOffset = 36u;
constexpr UINT32 kReadDoneSeqIdBytes = 44u;          /* payload_size gate for +40 */
constexpr UINT32 kReadDoneSeqIdOffset = 40u;
DaguAudioReadDoneEvent gReadDoneQ[kReadDoneQueueSize] = {};
UINT32 gReadDoneHead = 0u;
UINT32 gReadDoneTail = 0u;
volatile UINT32 gReadDoneCount = 0u;

constexpr UINT32 kMutexBit = 1u;
constexpr UINT32 kMutexTries = 1000u;
constexpr UINT32 kMutexDelayUs = 20u;
constexpr UINT64 kTcsrWindow = 0x4000ull;

/* Allocates gLinkLock exactly once. The losing racer waits for the winner's IOLockAlloc()
 * (microseconds) and never proceeds half-initialised: either the lock exists or the sticky
 * failure state makes unlockLink() a no-op, so a thread can never unlock a lock it does not
 * own. Runs on kernel threads only, never from a callback. */
BOOL ensureLinkLock(VOID)
{
    for (;;) {
        const UINT32 state = __atomic_load_n(&gLinkLockState, __ATOMIC_ACQUIRE);
        if (state == 2u) return true;
        if (state == 3u) return false;

        if (state == 0u) {
            UINT32 expected = 0u;
            if (__atomic_compare_exchange_n(&gLinkLockState, &expected, 1u, false,
                                            __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                IOLock *fresh = IOLockAlloc();
                gLinkLock = fresh;
                __atomic_store_n(&gLinkLockState, fresh ? 2u : 3u, __ATOMIC_RELEASE);
                return fresh != nullptr;
            }
            continue; /* lost the race: re-read the state */
        }

        /* state == 1: another thread is inside IOLockAlloc(). Waiting (rather than giving up on
         * a timer) is what makes lockLink()/unlockLink() a matched pair in every interleaving. */
        IOSleep(1u);
    }
}

VOID lockLink(VOID)
{
    if (!ensureLinkLock()) {
        /* Only reachable when IOLockAlloc() itself failed. Say it once and keep going without
         * the serialisation instead of pretending to hold a lock (the v16b spin loop returned
         * as if it had one after 200 ms). The state is sticky, so unlockLink() knows the
         * difference and never unlocks a lock this thread does not own. */
        if (__atomic_exchange_n(&gLinkLockWarned, 1u, __ATOMIC_ACQ_REL) == 0u) {
            LOG_ERROR(TAG_AUDIO, AUDIO_ADSP, "glink: IOLockAlloc failed, state machine unguarded\n");
        }
        return;
    }
    IOLockLock(gLinkLock);
}

VOID unlockLink(VOID)
{
    if (gLinkLock) IOLockUnlock(gLinkLock);
}

/* The ADSP published its SMP2P FATAL bit: no packet we send can be answered any more, so the
 * cached open state goes false (every APR entry point then fails fast) and the transition is
 * logged once -- not once per 5 ms poll round. */
VOID markFatal(UINT32 bits)
{
    __atomic_store_n(&gLinkOpen, 0u, __ATOMIC_RELEASE);
    if (__atomic_exchange_n(&gLinkFatal, 1u, __ATOMIC_ACQ_REL) == 0u) {
        LOG_ERROR(TAG_AUDIO, AUDIO_ADSP, "glink: adsp FATAL bits=0x%x, apr traffic stopped\n",
                  (unsigned)bits);
    }
}

/* ---------------------------------------------------------------------------------------------
 * SMEM: the APPS <-> ADSP partition, the item table and the allocation of 478/479
 * ------------------------------------------------------------------------------------------- */
BOOL lockSmem(VOID)
{
    if (!gTcsr.va) return false;
    volatile UINT32 *registerValue = reinterpret_cast<volatile UINT32 *>(
        gTcsr.va + DAGU_TCSR_MUTEX_STRIDE * DAGU_TCSR_MUTEX_SMEM_INDEX);
    for (UINT32 spin = 0; spin < kMutexTries; ++spin) {
        if ((*registerValue & kMutexBit) == 0u) {
            *registerValue = *registerValue | kMutexBit;
            __asm__ volatile("dsb sy" ::: "memory");
            if ((*registerValue & kMutexBit) != 0u) return true;
        }
        IODelay(kMutexDelayUs);
    }
    return false;
}

VOID unlockSmem(VOID)
{
    if (!gTcsr.va) return;
    volatile UINT32 *registerValue = reinterpret_cast<volatile UINT32 *>(
        gTcsr.va + DAGU_TCSR_MUTEX_STRIDE * DAGU_TCSR_MUTEX_SMEM_INDEX);
    *registerValue = *registerValue & ~kMutexBit;
    __asm__ volatile("dsb sy" ::: "memory");
}

INT32 smemItem(UINT16 item, UINT32 *offset, UINT32 *size)
{
    if (!gSmemBase) return QcomSmemMissing;
    return qcom_smem_find(&gSmemView, &gPart, item, offset, size);
}

/* An item that already exists is fine: a previous boot (or the boot loader) may have made it,
 * and qcom_smem_alloc reports QcomSmemExists for exactly that case. */
INT32 allocItem(UINT16 item, UINT32 bytes)
{
    if (!lockSmem()) return -16;
    const INT32 rc = qcom_smem_alloc(&gSmemView, &gPart, item, bytes);
    unlockSmem();
    return rc == QcomSmemExists ? QcomSmemOk : rc;
}

/* ---------------------------------------------------------------------------------------------
 * IPCC + SMP2P + the crash item: the three things every wait round refreshes
 * ------------------------------------------------------------------------------------------- */
UINT32 drainIpcc(VOID)
{
    UINT32 events = 0u;
    if (!gIpccBase) return 0u;
    for (UINT32 guard = 0; guard < 32u; ++guard) {
        const UINT32 id = rd32(gIpccBase, QCOM_IPCC_RECV_ID);
        if (id == QCOM_IPCC_NONE) break;
        wr32(gIpccBase, QCOM_IPCC_RECV_CLEAR, id);
        if (id == QcomIpccId(QCOM_IPCC_CLIENT_LPASS, QCOM_IPCC_SIGNAL_GLINK_QMP)) {
            events |= 1u << 0;
        } else if (id == QcomIpccId(QCOM_IPCC_CLIENT_LPASS, QCOM_IPCC_SIGNAL_SMP2P)) {
            events |= 1u << 1;
        } else if (id == QcomIpccId(QCOM_IPCC_CLIENT_AOP, QCOM_IPCC_SIGNAL_GLINK_QMP)) {
            events |= 1u << 2;
        }
    }
    return events;
}

/* "slave-kernel" bits of item 443, as the boot reads them. FALSE while the ADSP has not
 * published a valid item yet, which is normal during the first milliseconds. */
BOOL slaveBits(UINT32 *bits)
{
    UINT32 offset = 0u;
    UINT32 size = 0u;
    if (!bits || smemItem((UINT16)DAGU_SMP2P_ITEM_IN, &offset, &size) != QcomSmemOk) return false;
    if (size < QCOM_SMP2P_ITEM_BYTES) return false;
    const volatile UINT32 *in = reinterpret_cast<const volatile UINT32 *>(gSmemBase + offset);
    if (qcom_smp2p_check_in(in, (UINT16)DAGU_SMEM_HOST_APPS, (UINT16)DAGU_SMEM_HOST_ADSP) !=
        QcomSmp2pOk) {
        return false;
    }
    QcomSmp2p view = {};
    view.in = const_cast<volatile UINT32 *>(in);
    view.local_pid = (UINT16)DAGU_SMEM_HOST_APPS;
    view.remote_pid = (UINT16)DAGU_SMEM_HOST_ADSP;
    return qcom_smp2p_in_bits(&view, DAGU_SMP2P_ENTRY_IN, 0xffffffffu, bits) == QcomSmp2pOk;
}

/* Item 423 in the global partition: 48 printable bytes, NUL terminated. Only read. */
BOOL readCrash(VOID)
{
    QcomSmemPartition global = {};
    if (!gSmemBase) return false;
    if (qcom_smem_partition(&gSmemView, QCOM_SMEM_HOST_GLOBAL, QCOM_SMEM_HOST_GLOBAL, &global) !=
        QcomSmemOk) {
        return false;
    }
    UINT32 offset = 0u;
    UINT32 size = 0u;
    if (qcom_smem_find(&gSmemView, &global, (UINT16)DAGU_SMEM_ITEM_ADSP_CRASH, &offset, &size) !=
            QcomSmemOk ||
        size == 0u) {
        return false;
    }
    gPhaseB.crashPresent = true;
    UINT32 used = 0u;
    for (; used < DAGU_ADSP_CRASH_TEXT && used < size; ++used) {
        const UINT8 value = gSmemBase[offset + used];
        if (value == 0u) break;
        gPhaseB.crashReason[used] = (value >= 0x20u && value <= 0x7eu) ? (CHAR8)value : '.';
    }
    gPhaseB.crashReason[used] = 0;
    return used != 0u;
}

/* ---------------------------------------------------------------------------------------------
 * GLINK: kick, callbacks, one service round
 * ------------------------------------------------------------------------------------------- */
VOID linkKick(VOID *context)
{
    (VOID)context;
    dagu_audio_ipcc_ring(QCOM_IPCC_CLIENT_LPASS, QCOM_IPCC_SIGNAL_GLINK_QMP);
}

VOID linkState(VOID *context, QcomGlinkChannel *channel, UINT8 up)
{
    (VOID)context;
    if (!channel) return;
    LOG_DEBUG(TAG_AUDIO, AUDIO_ADSP, "glink channel '%s' %s\n", channel->name, up ? "up" : "down");
}

/* Every complete APR message the ADSP sends lands here. Four kinds matter:
 *   - the probe reply, matched by its own token and decoded for the caller (Phase B);
 *   - the reply to the one generic transaction in flight, matched by gSyncToken;
 *   - ASM_DATA_EVENT_READ_DONE_V2, which carries no client token and is queued for the capture
 *     side (see gReadDoneQ) -- returned from here so it never overwrites the sync slot;
 *   - everything else (ASM DATA_EVENT_WRITE_DONE_V2 and friends), which carries no client
 *     token: the write-done counter goes up and the packet is snapshotted for the handler.
 * The FIFO buffer is only valid for the duration of this call, so nothing here keeps a pointer. */
VOID linkReceive(VOID *context, QcomGlinkChannel *channel, const UINT8 *data, UINT32 length)
{
    (VOID)context;
    if (!channel || !data || length < DAGU_APR_HDR_BYTES) return;
    DaguAprMsg message = {};
    if (dagu_apr_parse(data, length, &message) != 0) return;

    if (message.opcode == kOpcodeAsmReadDoneV2) {
        /* QcomGlink calls this with gLinkLock already held, so head/tail need no extra lock.
         * The counter goes up even for a short payload: the ADSP did raise the event, and a
         * caller using the count as a "capture is moving" heartbeat must see it. */
        __atomic_add_fetch(&gReadDoneCount, 1u, __ATOMIC_RELAXED);
        if (message.payload_size >= kReadDoneMinBytes) {
            /* Same field map as j716f_apr_decode_asm_read_done() (J716fQ6Apr.c:91-106): the
             * struct is 44 bytes on this firmware, so num_frames is *not* word 6. A 24..39-byte
             * payload has no frame count at all and a 40..43-byte one has no seq_id; those
             * fields stay 0 (ev is zero-initialised) rather than reading a timestamp. */
            DaguAudioReadDoneEvent ev = {};
            ev.status = le32(message.payload, 0u);
            ev.buf_addr_lsw = le32(message.payload, 4u);
            ev.buf_addr_msw = le32(message.payload, 8u);
            ev.mem_map_handle = le32(message.payload, 12u);
            ev.total_size = le32(message.payload, 16u);
            ev.offset = le32(message.payload, 20u);
            if (message.payload_size >= kReadDoneNumFramesBytes) {
                ev.num_frames = le32(message.payload, kReadDoneNumFramesOffset);
            }
            if (message.payload_size >= kReadDoneSeqIdBytes) {
                ev.seq_id = le32(message.payload, kReadDoneSeqIdOffset);
            }
            gReadDoneQ[gReadDoneHead] = ev;
            const UINT32 nextHead = (gReadDoneHead + 1u) & kReadDoneQueueMask;
            /* Full: sacrifice the oldest entry rather than the newest, and never leave head
             * pointing at a slot the consumer would read as empty. */
            if (nextHead == gReadDoneTail) {
                gReadDoneTail = (gReadDoneTail + 1u) & kReadDoneQueueMask;
            }
            gReadDoneHead = nextHead;
        }
        return;
    }

    if (message.opcode == DAGU_ASM_DATA_EVENT_WRITE_DONE_V2) {
        __atomic_add_fetch(&gWriteDone, 1u, __ATOMIC_RELAXED);
    }

    const UINT32 syncToken = __atomic_load_n(&gSyncToken, __ATOMIC_ACQUIRE);
    if (syncToken != 0u && message.token == syncToken) {
        UINT32 bytes = message.payload_size;
        if (bytes > (UINT32)sizeof(gSyncPayload)) bytes = (UINT32)sizeof(gSyncPayload);
        for (UINT32 i = 0; i < bytes; ++i) gSyncPayload[i] = message.payload[i];
        gSyncBytes = bytes;
        gSyncOpcode = message.opcode;
        gSyncStatus = 0u;
        /* APR_BASIC_RSP_RESULT is { u32 command_opcode, u32 status }, so the status is the
         * second word (apr.h: struct apr_basic_rsp_result); the command opcode stays in the
         * payload for a caller that wants to check which command it refers to. */
        if (message.opcode == DAGU_APR_BASIC_RSP_RESULT && message.payload_size >= 8u) {
            gSyncStatus = (UINT32)message.payload[4] | ((UINT32)message.payload[5] << 8) |
                          ((UINT32)message.payload[6] << 16) | ((UINT32)message.payload[7] << 24);
        }
        __atomic_store_n(&gSyncDone, 1u, __ATOMIC_RELEASE);
        return;
    }

    const UINT32 token = __atomic_load_n(&gPingToken, __ATOMIC_ACQUIRE);
    if (token != 0u && message.token == token) {
        DaguAprProbeRsp response = {};
        if (dagu_apr_decode_probe_rsp(&message, &response) != 0) return;
        __atomic_store_n(&gPingAlive, (UINT32)response.alive, __ATOMIC_RELAXED);
        __atomic_store_n(&gPingOpcode, response.opcode, __ATOMIC_RELAXED);
        __atomic_store_n(&gPingStatus, response.status, __ATOMIC_RELAXED);
        __atomic_store_n(&gPingDone, 1u, __ATOMIC_RELEASE);
        return;
    }

    /* Unsolicited: keep the last one for the deferred handler. serviceLink() delivers it
     * outside the link lock, so a handler is allowed to send the next command. */
    UINT32 bytes = message.payload_size;
    if (bytes > (UINT32)sizeof(gEventPayload)) bytes = (UINT32)sizeof(gEventPayload);
    for (UINT32 i = 0; i < bytes; ++i) gEventPayload[i] = message.payload[i];
    gEventOpcode = message.opcode;
    gEventBytes = bytes;
    __atomic_store_n(&gEventPending, 1u, __ATOMIC_RELEASE);
}

/* Binds the ADSP's RX FIFO (item 480) the first time it exists, then runs one poll round and
 * copies the link/channel counters into the cached state. Caller holds gLinkLock. */
INT32 serviceLinkLocked(VOID)
{
    /* Mid-rebuild: dagu_audio_boot_and_ping() dropped gAprChannel and qcom_glink_init() /
     * qcom_glink_open_apr() have not run yet, or the link was never built. No-op so linkThread
     * can never walk a half-built link. QcomGlink has no NotReady spelling (that header is not
     * ours to extend); QcomGlinkAgain is exactly "not now, look again next round". */
    if (!gAprChannel || !gLink.tx.data) return QcomGlinkAgain;
    if (!gLink.rx.data) {
        UINT32 offset = 0u;
        UINT32 size = 0u;
        if (smemItem((UINT16)DAGU_GLINK_ITEM_RX, &offset, &size) == QcomSmemOk &&
            size >= DAGU_AUDIO_GLINK_RX_MIN) {
            qcom_glink_set_rx(&gLink, gSmemBase + offset, size);
            gPhaseB.rxFifoSize = size;
            LOG_DEBUG(TAG_AUDIO, AUDIO_ADSP, "glink rx fifo item %u: off=0x%x size=0x%x\n",
                      (unsigned)DAGU_GLINK_ITEM_RX, (unsigned)offset, (unsigned)size);
        }
    }
    const INT32 rc = qcom_glink_poll(&gLink);
    QcomGlinkStats stats = {};
    qcom_glink_stats(&gLink, gAprChannel, &stats);
    gPhaseB.versionAcked = stats.version_acked != 0u;
    gPhaseB.aprLocalOpen = stats.local_open != 0u;
    gPhaseB.aprRemoteOpen = stats.remote_open != 0u;
    gPhaseB.txPackets = stats.tx_packets;
    gPhaseB.rxPackets = stats.rx_packets;
    /* The remote intent count is what "the ADSP is ready for our first packet" means: the
     * channel can be open on both sides while the intent grant is still in flight. */
    gPhaseB.remoteIntents = stats.remote_intents;
    gPhaseB.linkRc = rc;
    /* Publish the cached open state for the lock-free readers. Cleared when the poll found the
     * link broken, and never true while the ADSP is in FATAL: the stream engine must not keep
     * queueing WRITE_V2 into a DSP that will not acknowledge them. */
    const BOOL openNow = rc >= 0 && stats.local_open != 0u && stats.remote_open != 0u &&
                         __atomic_load_n(&gLinkFatal, __ATOMIC_ACQUIRE) == 0u;
    __atomic_store_n(&gLinkOpen, openNow ? 1u : 0u, __ATOMIC_RELEASE);
    return rc;
}

INT32 serviceLink(VOID)
{
    lockLink();
    const INT32 rc = serviceLinkLocked();
    unlockLink();

    /* Deferred event delivery: the handler runs without gLinkLock, so it may send. One packet
     * per round is enough for the periodic writer (the snapshot is overwritten otherwise). */
    if (__atomic_load_n(&gEventPending, __ATOMIC_ACQUIRE) != 0u && gEventFn) {
        const UINT32 opcode = gEventOpcode;
        const UINT32 bytes = gEventBytes;
        __atomic_store_n(&gEventPending, 0u, __ATOMIC_RELEASE);
        gEventFn(gEventCtx, opcode, gEventPayload, bytes);
    }
    return rc;
}

/* ---------------------------------------------------------------------------------------------
 * The background poll: keeps the link (and with it audio.ping) alive after the boot returned
 * ------------------------------------------------------------------------------------------- */
VOID linkThread(VOID *arg, wait_result_t waitResult)
{
    (VOID)arg;
    (VOID)waitResult;
    while (__atomic_load_n(&gPollerRunning, __ATOMIC_ACQUIRE) != 0u) {
        (VOID)drainIpcc();
        UINT32 bits = 0u;
        if (slaveBits(&bits)) {
            gPhaseB.smp2pBits = bits;
            /* Latch the ADSP's FATAL bit here as well as in the boot loop: a crash minutes
             * after the boot must stop the Phase D writer instead of it hammering a dead DSP. */
            if ((bits & DAGU_SMP2P_BIT_FATAL) != 0u) markFatal(bits);
        }
        (VOID)serviceLink();
        IOSleep(DAGU_AUDIO_LINK_POLL_MS);
    }
}

BOOL startPoller(VOID)
{
    if (__atomic_exchange_n(&gPollerStarted, 1u, __ATOMIC_ACQ_REL) != 0u) return true;
    __atomic_store_n(&gPollerRunning, 1u, __ATOMIC_RELEASE);
    thread_t worker = THREAD_NULL;
    if (kernel_thread_start(linkThread, nullptr, &worker) != KERN_SUCCESS) {
        __atomic_store_n(&gPollerRunning, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&gPollerStarted, 0u, __ATOMIC_RELEASE);
        LOG_WARN(TAG_AUDIO, AUDIO_ADSP, "glink poll thread did not start; polling inline\n");
        return false;
    }
    thread_deallocate(worker);
    return true;
}

/* ---------------------------------------------------------------------------------------------
 * The probe: one AFE_PORT_CMD_GET_PARAM_V2 on "apr_audio_svc"
 * ------------------------------------------------------------------------------------------- */
INT32 sendProbe(UINT32 token)
{
    UINT8 packet[128];
    const UINT32 bytes = dagu_q6afe_build_probe_get_param_v2(
        packet, sizeof(packet), token, (UINT16)DAGU_AFE_PORT_TERT_TDM_RX0,
        DAGU_AFE_MODULE_AUDIO_DEV_INTERFACE, DAGU_AFE_PARAM_ID_TDM_CONFIG,
        (UINT16)DAGU_AUDIO_APR_PROBE_PARAM);
    if (bytes == 0u) return DaguAudioLinkSendFailed;

    const UINT32 start = nowMs();
    INT32 rc = QcomGlinkAgain;
    while ((UINT32)(nowMs() - start) < DAGU_AUDIO_APR_PING_MS) {
        lockLink();
        rc = qcom_glink_send(&gLink, gAprChannel, packet, bytes);
        unlockLink();
        if (rc != QcomGlinkAgain) break;
        /* QcomGlinkAgain here means "no remote intent yet" (or no FIFO room): keep the link
         * turning on this thread as well, so the probe does not depend on the 5 ms poll thread
         * having been scheduled. serviceLink() takes the same lock, so this is safe next to it. */
        (VOID)serviceLink();
        IOSleep(DAGU_AUDIO_LINK_POLL_MS);
    }
    if (rc != QcomGlinkOk) return rc == QcomGlinkAgain ? DaguAudioLinkTimeout : rc;
    return 0;
}

BOOL waitReply(UINT32 start, UINT32 *milliseconds)
{
    for (;;) {
        if (__atomic_load_n(&gPingDone, __ATOMIC_ACQUIRE) != 0u) {
            if (milliseconds) *milliseconds = nowMs() - start;
            return true;
        }
        if ((UINT32)(nowMs() - start) >= DAGU_AUDIO_APR_PING_MS) return false;
        if (__atomic_load_n(&gPollerRunning, __ATOMIC_ACQUIRE) == 0u) (VOID)serviceLink();
        IOSleep(DAGU_AUDIO_LINK_POLL_MS);
    }
}

/* One probe and its answer, on the caller's thread with gBusy held. */
INT32 pingLocked(DaguAudioPhaseBState *state)
{
    if (!gAprChannel || !gPhaseB.aprRemoteOpen) return DaguAudioLinkNotOpen;

    /* A probe sent before the ADSP granted its first RX intent cannot be queued at all
     * (QcomGlinkAgain from qcom_glink_send). Wait for the grant here too, so `audio.ping` right
     * after `audio.boot` is not the one call that has to race the grant. */
    if (gPhaseB.remoteIntents == 0u) {
        const UINT32 intentStart = nowMs();
        while (gPhaseB.remoteIntents == 0u &&
               (UINT32)(nowMs() - intentStart) < DAGU_AUDIO_INTENT_WAIT_MS) {
            (VOID)serviceLink();
            if (gPhaseB.remoteIntents == 0u) IOSleep(DAGU_AUDIO_LINK_POLL_MS);
        }
    }

    const UINT32 token = ++gPhaseB.pingCount;
    __atomic_store_n(&gPingDone, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gPingAlive, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gPingOpcode, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gPingStatus, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gPingToken, token, __ATOMIC_RELEASE);
    gPhaseB.pingToken = token;
    gPhaseB.pingSent = true;
    gPhaseB.pingAlive = false;
    gPhaseB.pingRspOpcode = 0u;
    gPhaseB.pingRspStatus = 0u;
    gPhaseB.pingMs = 0u;
    gPhaseB.stage = DaguAudioPhaseBPing;

    const UINT32 start = nowMs();
    const INT32 sent = sendProbe(token);
    if (sent != DaguAudioLinkOk) {
        gPhaseB.rc = sent;
        LOG_WARN(TAG_AUDIO, AUDIO_ADSP, "apr probe token=%u not sent rc=%d\n", (unsigned)token,
                 (int)sent);
        return sent;
    }

    UINT32 milliseconds = 0u;
    if (!waitReply(start, &milliseconds)) {
        gPhaseB.rc = DaguAudioLinkTimeout;
        gPhaseB.pingMs = nowMs() - start;
        LOG_WARN(TAG_AUDIO, AUDIO_ADSP, "apr probe token=%u: no reply in %u ms\n", (unsigned)token,
                 (unsigned)DAGU_AUDIO_APR_PING_MS);
        return DaguAudioLinkTimeout;
    }

    gPhaseB.pingMs = milliseconds;
    gPhaseB.pingAlive = __atomic_load_n(&gPingAlive, __ATOMIC_ACQUIRE) != 0u;
    gPhaseB.pingRspOpcode = __atomic_load_n(&gPingOpcode, __ATOMIC_ACQUIRE);
    gPhaseB.pingRspStatus = __atomic_load_n(&gPingStatus, __ATOMIC_ACQUIRE);
    gPhaseB.rc = gPhaseB.pingAlive ? 0 : DaguAudioLinkNoProbe;
    if (!gPhaseB.pingAlive) {
        LOG_WARN(TAG_AUDIO, AUDIO_ADSP, "apr probe token=%u: reply 0x%x is not a probe answer\n",
                 (unsigned)token, (unsigned)gPhaseB.pingRspOpcode);
        return DaguAudioLinkNoProbe;
    }
    gPhaseB.stage = DaguAudioPhaseBReady;
    LOG_INFO(TAG_AUDIO, AUDIO_ADSP, "apr probe token=%u alive=1 opcode=0x%x status=%d %u ms\n",
             (unsigned)token, (unsigned)gPhaseB.pingRspOpcode, (int)gPhaseB.pingRspStatus,
             (unsigned)milliseconds);
    if (state) *state = gPhaseB;
    return DaguAudioLinkOk;
}

/* ---------------------------------------------------------------------------------------------
 * Steps 1-3: boot, SMMU, SMEM items + GLINK init + channel open
 * ------------------------------------------------------------------------------------------- */
/* Caller holds gLinkLock (see prepareLink): the whole body rebinds gSmemBase, resets the
 * SMEM descriptor and re-registers the APR channel on a fresh gLink. */
INT32 prepareLinkLocked(DaguAudioPhaseBState *state)
{
    /* A rebuild throws the old FIFOs away, so the READ_DONE events that described them go too.
     * The counter stays: it is cumulative for the life of the kernel, like write-done. */
    gReadDoneHead = 0u;
    gReadDoneTail = 0u;

    gSmemBase = dagu_audio_adsp_smem_window();
    gIpccBase = dagu_audio_adsp_ipcc_window();
    if (!gSmemBase) {
        LOG_ERROR(TAG_AUDIO, AUDIO_ADSP, "phase B: boot left no SMEM window\n");
        return DaguAudioLinkNoSmem;
    }
    gSmemView.base = gSmemBase;
    gSmemView.size = (UINT32)DAGU_SMEM_SIZE;
    if (qcom_smem_partition(&gSmemView, (UINT16)DAGU_SMEM_HOST_APPS,
                            (UINT16)DAGU_SMEM_HOST_ADSP, &gPart) != QcomSmemOk) {
        LOG_ERROR(TAG_AUDIO, AUDIO_ADSP, "phase B: SMEM APPS<->ADSP partition missing\n");
        return DaguAudioLinkNoSmem;
    }
    if (!gTcsr.va && !mapWindow(&gTcsr, DAGU_TCSR_MUTEX_BASE, kTcsrWindow)) {
        LOG_ERROR(TAG_AUDIO, AUDIO_ADSP, "phase B: TCSR mutex window 0x%llx map failed\n",
                  (unsigned long long)DAGU_TCSR_MUTEX_BASE);
        return DaguAudioLinkNoSmem;
    }

    /* Items 478 (descriptor) and 479 (our TX FIFO). The ADSP makes 480 later. */
    INT32 rc = allocItem((UINT16)DAGU_GLINK_ITEM_DESC, DAGU_AUDIO_GLINK_DESC_BYTES);
    if (rc != QcomSmemOk) {
        LOG_ERROR(TAG_AUDIO, AUDIO_ADSP, "phase B: alloc item %u rc=%d\n",
                  (unsigned)DAGU_GLINK_ITEM_DESC, (int)rc);
        return DaguAudioLinkNoItem;
    }
    rc = allocItem((UINT16)DAGU_GLINK_ITEM_TX, DAGU_AUDIO_GLINK_FIFO_BYTES);
    if (rc != QcomSmemOk) {
        LOG_ERROR(TAG_AUDIO, AUDIO_ADSP, "phase B: alloc item %u rc=%d\n",
                  (unsigned)DAGU_GLINK_ITEM_TX, (int)rc);
        return DaguAudioLinkNoItem;
    }

    UINT32 descOffset = 0u;
    UINT32 descSize = 0u;
    UINT32 txOffset = 0u;
    UINT32 txSize = 0u;
    if (smemItem((UINT16)DAGU_GLINK_ITEM_DESC, &descOffset, &descSize) != QcomSmemOk ||
        descSize < QCOM_GLINK_DESC_BYTES ||
        smemItem((UINT16)DAGU_GLINK_ITEM_TX, &txOffset, &txSize) != QcomSmemOk ||
        txSize < DAGU_AUDIO_GLINK_RX_MIN) {
        LOG_ERROR(TAG_AUDIO, AUDIO_ADSP,
                  "phase B: items unusable desc=0x%x/%u tx=0x%x/%u\n", (unsigned)descOffset,
                  (unsigned)descSize, (unsigned)txOffset, (unsigned)txSize);
        return DaguAudioLinkNoItem;
    }
    state->txDescSize = descSize;
    state->txFifoSize = txSize;

    /* Fresh indices: a previous boot may have left its own in the same SMEM items. */
    volatile UINT32 *desc = reinterpret_cast<volatile UINT32 *>(gSmemBase + descOffset);
    desc[0] = 0u;
    desc[1] = 0u;
    desc[2] = 0u;
    desc[3] = 0u;
    __asm__ volatile("dsb sy" ::: "memory");

    const QcomGlinkFifo tx = {&desc[1], &desc[0], gSmemBase + txOffset, txSize};
    const QcomGlinkFifo rx = {&desc[3], &desc[2], nullptr, 0u};
    qcom_glink_init(&gLink, tx, rx, linkKick, nullptr);

    const QcomGlinkClient client = {linkState, linkReceive};
    gAprChannel = qcom_glink_open_apr(&gLink, &gApr, &client, nullptr, 1);
    if (!gAprChannel) {
        LOG_ERROR(TAG_AUDIO, AUDIO_ADSP, "phase B: no channel slot for %s\n",
                  QCOM_GLINK_APR_CHANNEL);
        return DaguAudioLinkNoChannel;
    }
    state->glinkReady = true;
    state->stage = DaguAudioPhaseBSmem;
    LOG_DEBUG(TAG_AUDIO, AUDIO_ADSP, "glink: desc=0x%x/%u tx=0x%x/%u intents=%u/%u\n",
              (unsigned)descOffset, (unsigned)descSize, (unsigned)txOffset, (unsigned)txSize,
              (unsigned)QCOM_GLINK_APR_INTENT_COUNT, (unsigned)QCOM_GLINK_APR_INTENT_BYTES);
    return DaguAudioLinkOk;
}

/* The rebuild is the one place that mutates gLink / gAprChannel wholesale (qcom_glink_init()
 * zeroes the link, qcom_glink_open_apr() registers a new channel), so it runs under gLinkLock:
 * linkThread's 5 ms service round can never walk that half-built state. */
INT32 prepareLink(DaguAudioPhaseBState *state)
{
    lockLink();
    const INT32 rc = prepareLinkLocked(state);
    unlockLink();
    return rc;
}

INT32 bootAndPingLocked(DaguAudioPhaseBState *state)
{
    const UINT32 start = nowMs();

    /* ---- 1. PAS boot (idempotent: an ADSP already up is reused) ---- */
    INT32 rc = dagu_audio_adsp_boot(&state->boot);
    if (rc != 0) {
        state->stage = -DaguAudioPhaseBBooted;
        state->rc = rc;
        state->elapsedMs = nowMs() - start;
        LOG_ERROR(TAG_AUDIO, AUDIO_ADSP, "phase B: adsp boot rc=%d stage=%d\n", (int)rc,
                  (int)state->boot.stage);
        return rc;
    }
    state->stage = DaguAudioPhaseBBooted;
    LOG_INFO(TAG_AUDIO, AUDIO_ADSP, "phase B: adsp up bootMs=%u pas=%d/%d smp2p=0x%x\n",
             (unsigned)state->boot.bootMs, (int)state->boot.pasInitRc,
             (int)state->boot.pasAuthRc, (unsigned)state->boot.smp2pBits);

    /* ---- 2. apps-SMMU bypass for the ADSP stream (the control path itself is SMEM, so a
     * failure is reported and Phase B continues: the APR probe is still the proof of life). ---- */
    rc = dagu_audio_smmu_bypass_adsp(&state->smmu);
    if (rc != 0) {
        LOG_WARN(TAG_AUDIO, AUDIO_ADSP, "phase B: smmu bypass sid=0x%x rc=%d (continuing)\n",
                 (unsigned)DAGU_ADSP_SMMU_SID, (int)rc);
    }
    state->stage = DaguAudioPhaseBSmmu;

    /* ---- 3. GLINK SMEM + channel ---- */
    rc = prepareLink(state);
    if (rc != DaguAudioLinkOk) {
        state->stage = -DaguAudioPhaseBSmem;
        state->rc = rc;
        state->elapsedMs = nowMs() - start;
        return rc;
    }

    const UINT32 linkStart = nowMs();
    BOOL opened = false;
    while ((UINT32)(nowMs() - linkStart) < DAGU_AUDIO_GLINK_OPEN_MS) {
        (VOID)drainIpcc();
        UINT32 bits = 0u;
        if (slaveBits(&bits)) {
            state->smp2pBits = bits;
            if ((bits & DAGU_SMP2P_BIT_FATAL) != 0u) {
                (VOID)readCrash();
                state->crashPresent = gPhaseB.crashPresent;
                memcpy(state->crashReason, gPhaseB.crashReason, sizeof(state->crashReason));
                markFatal(bits);
                break;
            }
        }
        (VOID)serviceLink();
        if (state->versionAcked && state->stage < DaguAudioPhaseBVersion) {
            state->stage = DaguAudioPhaseBVersion;
        }
        if (state->aprLocalOpen && state->aprRemoteOpen) {
            opened = true;
            break;
        }
        IOSleep(DAGU_AUDIO_LINK_POLL_MS);
    }
    state->openMs = nowMs() - linkStart;

    if (!opened) {
        (VOID)readCrash();
        state->crashPresent = gPhaseB.crashPresent;
        memcpy(state->crashReason, gPhaseB.crashReason, sizeof(state->crashReason));
        state->stage = -DaguAudioPhaseBOpen;
        state->rc = DaguAudioLinkTimeout;
        state->elapsedMs = nowMs() - start;
        LOG_ERROR(TAG_AUDIO, AUDIO_ADSP,
                  "phase B: '%s' not open in %u ms (ver=%u local=%u remote=%u rx=0x%x)\n",
                  QCOM_GLINK_APR_CHANNEL, (unsigned)DAGU_AUDIO_GLINK_OPEN_MS,
                  state->versionAcked ? 1u : 0u, state->aprLocalOpen ? 1u : 0u,
                  state->aprRemoteOpen ? 1u : 0u, (unsigned)state->rxFifoSize);
        return DaguAudioLinkTimeout;
    }
    state->stage = DaguAudioPhaseBOpen;
    LOG_INFO(TAG_AUDIO, AUDIO_ADSP,
             "phase B: '%s' open in %u ms tx=%u rx=%u fifo=0x%x/0x%x\n", QCOM_GLINK_APR_CHANNEL,
             (unsigned)state->openMs, (unsigned)state->txPackets, (unsigned)state->rxPackets,
             (unsigned)state->txFifoSize, (unsigned)state->rxFifoSize);

    /* ---- 3b. the first remote RX intent ----
     *
     * Phase B live run: OPEN completed after 6 ms and the probe that went out immediately got
     * QcomGlinkAgain (-2) because the ADSP grants the channel's RX intents a few ms later; the
     * next probe 6 ms after that succeeded. boot_and_ping() therefore waits for the grant before
     * it returns, so the first packet of a caller (audio.boot, the Phase C tone) goes straight
     * out. A link that never grants one still returns: the probe below then reports the truth. */
    const UINT32 intentStart = nowMs();
    while (state->remoteIntents == 0u &&
           (UINT32)(nowMs() - intentStart) < DAGU_AUDIO_INTENT_WAIT_MS) {
        (VOID)serviceLink();
        if (state->remoteIntents == 0u) IOSleep(DAGU_AUDIO_LINK_POLL_MS);
    }
    LOG_DEBUG(TAG_AUDIO, AUDIO_ADSP, "phase B: remote intents=%u after %u ms\n",
              (unsigned)state->remoteIntents, (unsigned)(nowMs() - intentStart));

    /* From here on the background poll thread owns the periodic work. */
    (VOID)startPoller();

    /* ---- 4. the read-only Q6AFE probe ---- */
    rc = pingLocked(state);
    state->elapsedMs = nowMs() - start;
    LOG_INFO(TAG_AUDIO, AUDIO_ADSP,
             "phase B: rc=%d stage=%d elapsed=%u ms ping=%u alive=%u opcode=0x%x status=%d\n",
             (int)state->rc, (int)state->stage, (unsigned)state->elapsedMs,
             (unsigned)state->pingCount, state->pingAlive ? 1u : 0u,
             (unsigned)state->pingRspOpcode, (int)state->pingRspStatus);
    return state->rc;
}

} /* namespace */

/* ---------------------------------------------------------------------------------------------
 * Public entry points
 * ------------------------------------------------------------------------------------------- */
INT32 dagu_audio_boot_and_ping(DaguAudioPhaseBState *out)
{
    if (__atomic_exchange_n(&gBusy, 1u, __ATOMIC_ACQ_REL) != 0u) {
        if (out) *out = gPhaseB;
        return DaguAudioLinkBusy;
    }

    /* A link that is already open is not rebuilt: the ADSP is up, the FIFOs are live, and all
     * the console asked for is another proof of life. A link whose channel still exists but
     * whose cached state says "down" is either corrupt (qcom_glink_poll latched it) or was
     * never fully opened: rebuild it, unless the ADSP itself is FATAL -- then only a PAS
     * reboot helps and the caller must see NotOpen rather than wait for a rebuild. */
    if (gAprChannel != nullptr && gPhaseB.aprRemoteOpen) {
        (VOID)serviceLink();
        (VOID)readCrash();
        UINT32 bits = 0u;
        if (slaveBits(&bits)) gPhaseB.smp2pBits = bits;

        const BOOL open = dagu_audio_link_open();
        const BOOL fatal = dagu_audio_link_fatal();
        if (open || fatal) {
            const INT32 rc = open ? pingLocked(&gPhaseB) : DaguAudioLinkNotOpen;
            __atomic_store_n(&gBusy, 0u, __ATOMIC_RELEASE);
            if (out) *out = gPhaseB;
            return rc;
        }
        /* Not open and not fatal: a rebuild is the only way back, so fall through. */
    }

    /* Fresh rebuild: clear the previous attempt's FATAL latch and the cached open state under
     * the link lock, then drop the channel pointer (it belongs to gLink; qcom_glink_init()
     * rebinds it). serviceLinkLocked() treats "no channel" as "not ready" and no-ops, so
     * linkThread can never walk the half-built link between here and prepareLink(). */
    lockLink();
    __atomic_store_n(&gLinkFatal, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gLinkOpen, 0u, __ATOMIC_RELEASE);
    memset(&gPhaseB, 0, sizeof(gPhaseB));
    gAprChannel = nullptr;
    unlockLink();

    const INT32 rc = bootAndPingLocked(&gPhaseB);
    __atomic_store_n(&gBusy, 0u, __ATOMIC_RELEASE);
    if (out) *out = gPhaseB;
    return rc;
}

INT32 dagu_audio_apr_ping(DaguAudioPhaseBState *out)
{
    if (__atomic_exchange_n(&gBusy, 1u, __ATOMIC_ACQ_REL) != 0u) {
        if (out) *out = gPhaseB;
        return DaguAudioLinkBusy;
    }
    const INT32 rc = pingLocked(&gPhaseB);
    __atomic_store_n(&gBusy, 0u, __ATOMIC_RELEASE);
    if (out) *out = gPhaseB;
    return rc;
}

const DaguAudioPhaseBState *dagu_audio_last_phaseb(VOID)
{
    return &gPhaseB;
}

VOID dagu_audio_phaseb_refresh(DaguAudioPhaseBState *out)
{
    if (!out) return;
    *out = gPhaseB;
    if (!gSmemBase) return;

    (VOID)drainIpcc();
    UINT32 bits = 0u;
    if (slaveBits(&bits)) out->smp2pBits = bits;
    (VOID)readCrash();
    out->crashPresent = gPhaseB.crashPresent;
    memcpy(out->crashReason, gPhaseB.crashReason, sizeof(out->crashReason));

    if (gAprChannel) {
        QcomGlinkStats stats = {};
        lockLink();
        qcom_glink_stats(&gLink, gAprChannel, &stats);
        unlockLink();
        out->versionAcked = stats.version_acked != 0u;
        out->aprLocalOpen = stats.local_open != 0u;
        out->aprRemoteOpen = stats.remote_open != 0u;
        out->txPackets = stats.tx_packets;
        out->rxPackets = stats.rx_packets;
        out->remoteIntents = stats.remote_intents;
    }
    out->rxFifoSize = gPhaseB.rxFifoSize;
}

/* Lock-free by design: the Phase D engine asks this before every 2 ms period, and the console
 * and USB paths ask it for a status. gLinkOpen is published by serviceLinkLocked() while it
 * holds gLinkLock; a TRUE that is one poll round stale is harmless because the send path itself
 * still serialises on the lock and reports a real error. */
BOOL dagu_audio_link_open(VOID)
{
    if (__atomic_load_n(&gLinkFatal, __ATOMIC_ACQUIRE) != 0u) return false;
    return __atomic_load_n(&gLinkOpen, __ATOMIC_ACQUIRE) != 0u;
}

BOOL dagu_audio_link_fatal(VOID)
{
    return __atomic_load_n(&gLinkFatal, __ATOMIC_ACQUIRE) != 0u;
}

/* ---------------------------------------------------------------------------------------------
 * Generic APR traffic (DaguAudioTone.cpp's command channel)
 * ------------------------------------------------------------------------------------------- */

/* Maps a QcomGlink* transport code to this unit's enum, so the two never mix and a dead link
 * reaches the caller as DaguAudioLinkNotOpen instead of a generic send failure. */
static INT32 linkCodeToDagu(INT32 rc)
{
    if (rc == QcomGlinkOk) return DaguAudioLinkOk;
    if (rc == QcomGlinkAgain) return DaguAudioLinkTimeout;
    if (rc == QcomGlinkNotOpen) return DaguAudioLinkNotOpen;
    return DaguAudioLinkSendFailed;
}

/* Queues one packet, retrying while GLINK says "not now". Returns QcomGlinkOk or a
 * QcomGlink* error; the caller maps it to a DaguAudioLink* code so the two enums never mix.
 * Fails fast on a dead link (no channel, ADSP FATAL) instead of spending the whole budget. */
static INT32 sendWithRetry(const UINT8 *packet, UINT32 length, UINT32 timeout_ms)
{
    if (dagu_audio_link_fatal()) return QcomGlinkNotOpen;

    const UINT32 start = nowMs();
    INT32 rc = QcomGlinkAgain;
    while ((UINT32)(nowMs() - start) < timeout_ms) {
        lockLink();
        if (!gAprChannel) {
            /* Rebuild in progress (dagu_audio_boot_and_ping dropped the channel): tell the
             * caller the link is not open rather than sending on a stale pointer. */
            unlockLink();
            return QcomGlinkNotOpen;
        }
        rc = qcom_glink_send(&gLink, gAprChannel, packet, length);
        unlockLink();
        if (rc != QcomGlinkAgain) break;
        if (dagu_audio_link_fatal()) return QcomGlinkNotOpen;
        (VOID)serviceLink();
        IOSleep(DAGU_AUDIO_LINK_POLL_MS);
    }
    return rc;
}

VOID dagu_audio_link_set_event_handler(DaguAudioLinkEventFn handler, VOID *context)
{
    gEventFn = handler;
    gEventCtx = context;
}

UINT32 dagu_audio_link_write_done_count(VOID)
{
    return __atomic_load_n(&gWriteDone, __ATOMIC_ACQUIRE);
}

UINT32 dagu_audio_link_read_done_count(VOID)
{
    return __atomic_load_n(&gReadDoneCount, __ATOMIC_ACQUIRE);
}

/* One captured READ_DONE event, FIFO order. The queue is filled by linkReceive() under
 * gLinkLock, so taking the lock here is what makes the copy consistent; `out` is required (the
 * console and the capture engine both pass a real buffer, and a null one is a caller bug, not a
 * reason to return a stale event). */
BOOL dagu_audio_link_pop_read_done(DaguAudioReadDoneEvent *out)
{
    if (!out) return false;
    BOOL got = false;
    lockLink();
    if (gReadDoneTail != gReadDoneHead) {
        *out = gReadDoneQ[gReadDoneTail];
        gReadDoneTail = (gReadDoneTail + 1u) & kReadDoneQueueMask;
        got = true;
    }
    unlockLink();
    return got;
}

/* Throws the backlog away. Used when a capture stops: the events still queued describe a stream
 * that is no longer running, and the next capture must not pop them. */
VOID dagu_audio_link_drain_read_done(VOID)
{
    lockLink();
    gReadDoneTail = gReadDoneHead;
    unlockLink();
}

INT32 dagu_audio_link_pump(VOID)
{
    if (dagu_audio_link_fatal()) return DaguAudioLinkNotOpen;
    (VOID)drainIpcc();
    const INT32 rc = serviceLink();
    if (rc == QcomGlinkOk) return DaguAudioLinkOk;
    return rc == QcomGlinkAgain ? DaguAudioLinkNotOpen : DaguAudioLinkSendFailed;
}

INT32 dagu_audio_link_send_raw(const UINT8 *packet, UINTN length, UINT32 timeout_ms)
{
    if (!packet || length < DAGU_APR_HDR_BYTES || length > 0xFFFFu) return DaguAudioLinkArgument;
    if (!dagu_audio_link_open()) return DaguAudioLinkNotOpen;

    const UINT32 budget = timeout_ms ? timeout_ms : kSendRetryMs;
    return linkCodeToDagu(sendWithRetry(packet, (UINT32)length, budget));
}

INT32 dagu_audio_link_send_apr(const UINT8 *packet, UINTN length, UINT32 token,
                               UINT32 timeout_ms, UINT32 *rsp_opcode, UINT32 *rsp_status,
                               UINT8 *rsp_buf, UINTN rsp_cap, UINTN *rsp_len)
{
    if (rsp_opcode) *rsp_opcode = 0u;
    if (rsp_status) *rsp_status = 0u;
    if (rsp_len) *rsp_len = 0u;
    if (!packet || length < DAGU_APR_HDR_BYTES || length > 0xFFFFu) return DaguAudioLinkArgument;
    if (!dagu_audio_link_open()) return DaguAudioLinkNotOpen;
    if (__atomic_exchange_n(&gSyncBusy, 1u, __ATOMIC_ACQ_REL) != 0u) return DaguAudioLinkBusy;

    /* The token to match: the caller's, else the one already in the APR header, else one of
     * ours from the high range so it can never collide with the probe's pingCount sequence. */
    UINT32 want = token;
    if (want == 0u) {
        want = (UINT32)packet[12] | ((UINT32)packet[13] << 8) | ((UINT32)packet[14] << 16) |
               ((UINT32)packet[15] << 24);
    }
    if (want == 0u) {
        /* Plain read + write: C++20 deprecates ++/+= on a volatile-qualified object, and the
         * increment is already serialised by gSyncBusy, so nothing is lost here. */
        gSyncSeq = gSyncSeq + 1u;
        want = kSyncTokenBase + gSyncSeq;
    }

    gSyncOpcode = 0u;
    gSyncStatus = 0u;
    gSyncBytes = 0u;
    __atomic_store_n(&gSyncDone, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gSyncToken, want, __ATOMIC_RELEASE);

    const UINT32 budget = timeout_ms ? timeout_ms : 1000u;
    const UINT32 sendBudget = (budget < kSendRetryMs) ? budget : kSendRetryMs;
    INT32 result = DaguAudioLinkOk;
    const INT32 sent = sendWithRetry(packet, (UINT32)length, sendBudget);
    if (sent != QcomGlinkOk) {
        result = linkCodeToDagu(sent);
    } else {
        const UINT32 start = nowMs();
        while (__atomic_load_n(&gSyncDone, __ATOMIC_ACQUIRE) == 0u &&
               (UINT32)(nowMs() - start) < budget) {
            (VOID)drainIpcc();
            (VOID)serviceLink();
            if (__atomic_load_n(&gSyncDone, __ATOMIC_ACQUIRE) != 0u) break;
            IOSleep(DAGU_AUDIO_LINK_POLL_MS);
        }
        if (__atomic_load_n(&gSyncDone, __ATOMIC_ACQUIRE) == 0u) {
            result = DaguAudioLinkTimeout;
        } else {
            if (rsp_opcode) *rsp_opcode = gSyncOpcode;
            if (rsp_status) *rsp_status = gSyncStatus;
            UINTN copied = gSyncBytes;
            if (copied > rsp_cap) copied = rsp_cap;
            if (rsp_buf && copied != 0u) {
                for (UINTN i = 0; i < copied; ++i) rsp_buf[i] = gSyncPayload[i];
            }
            if (rsp_len) *rsp_len = copied;
        }
    }

    __atomic_store_n(&gSyncToken, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gSyncBusy, 0u, __ATOMIC_RELEASE);
    return result;
}

#endif /* DAGU_AUDIO_KERNEL */

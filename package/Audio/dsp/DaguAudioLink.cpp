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
 * console never has to poll GLINK itself. Link state is guarded by one tiny spin lock because
 * both the poll thread and the console thread enter the state machine.
 *
 * D-019: "types.h" spellings only, DebugUtil v2 only, no static constructor (every file-scope
 * object below is a zero-initialised POD). */
#include "types.h"
#include "DaguAudioLink.h"
#include "../board/DaguAudioBoard.h"
#include "../ipc/DaguQ6Apr.h"
#include "../ipc/QcomGlink.h"
#include "../ipc/QcomScm.h"
#include "../ipc/QcomSmem.h"
#include "../ipc/QcomSmp2p.h"
#include "DebugUtil/DebugUtil.h"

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

/* One spin lock around the GLINK state machine: the poll thread and the console thread both
 * enter qcom_glink_poll()/qcom_glink_send(). Every critical section is a FIFO walk, no I/O. */
volatile UINT32 gLinkLock = 0u;
volatile UINT32 gBusy = 0u;
volatile UINT32 gPollerStarted = 0u;
volatile UINT32 gPollerRunning = 0u;

/* The probe reply handshake: the receive callback fills the payload, then publishes `done`. */
volatile UINT32 gPingToken = 0u;
volatile UINT32 gPingDone = 0u;
volatile UINT32 gPingAlive = 0u;
volatile UINT32 gPingOpcode = 0u;
volatile UINT32 gPingStatus = 0u;

constexpr UINT32 kMutexBit = 1u;
constexpr UINT32 kMutexTries = 1000u;
constexpr UINT32 kMutexDelayUs = 20u;
constexpr UINT32 kLinkLockTries = 20000u;
constexpr UINT32 kLinkLockDelayUs = 10u;
constexpr UINT64 kTcsrWindow = 0x4000ull;

VOID lockLink(VOID)
{
    for (UINT32 spin = 0; spin < kLinkLockTries; ++spin) {
        if (__atomic_exchange_n(&gLinkLock, 1u, __ATOMIC_ACQ_REL) == 0u) return;
        IODelay(kLinkLockDelayUs);
    }
}

VOID unlockLink(VOID)
{
    __atomic_store_n(&gLinkLock, 0u, __ATOMIC_RELEASE);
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

/* Every complete APR message the ADSP sends lands here. Only the probe reply is interesting:
 * it is matched by token, decoded, and published for the waiting caller. */
VOID linkReceive(VOID *context, QcomGlinkChannel *channel, const UINT8 *data, UINT32 length)
{
    (VOID)context;
    if (!channel || !data || length < DAGU_APR_HDR_BYTES) return;
    DaguAprMsg message = {};
    if (dagu_apr_parse(data, length, &message) != 0) return;
    const UINT32 token = __atomic_load_n(&gPingToken, __ATOMIC_ACQUIRE);
    if (message.token != token) return;
    DaguAprProbeRsp response = {};
    if (dagu_apr_decode_probe_rsp(&message, &response) != 0) return;
    __atomic_store_n(&gPingAlive, (UINT32)response.alive, __ATOMIC_RELAXED);
    __atomic_store_n(&gPingOpcode, response.opcode, __ATOMIC_RELAXED);
    __atomic_store_n(&gPingStatus, response.status, __ATOMIC_RELAXED);
    __atomic_store_n(&gPingDone, 1u, __ATOMIC_RELEASE);
}

/* Binds the ADSP's RX FIFO (item 480) the first time it exists, then runs one poll round and
 * copies the link/channel counters into the cached state. Caller holds gLinkLock. */
INT32 serviceLinkLocked(VOID)
{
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
    gPhaseB.linkRc = rc;
    return rc;
}

INT32 serviceLink(VOID)
{
    lockLink();
    const INT32 rc = serviceLinkLocked();
    unlockLink();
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
        if (slaveBits(&bits)) gPhaseB.smp2pBits = bits;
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
        if (__atomic_load_n(&gPollerRunning, __ATOMIC_ACQUIRE) == 0u) (VOID)serviceLink();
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
INT32 prepareLink(DaguAudioPhaseBState *state)
{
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
                LOG_ERROR(TAG_AUDIO, AUDIO_ADSP, "phase B: adsp FATAL bits=0x%x\n", (unsigned)bits);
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
     * the console asked for is another proof of life. */
    if (gAprChannel != nullptr && gPhaseB.aprRemoteOpen) {
        INT32 rc = DaguAudioLinkOk;
        (VOID)serviceLink();
        (VOID)readCrash();
        UINT32 bits = 0u;
        if (slaveBits(&bits)) gPhaseB.smp2pBits = bits;
        if (!dagu_audio_link_open()) {
            rc = DaguAudioLinkNotOpen;
        } else {
            rc = pingLocked(&gPhaseB);
        }
        __atomic_store_n(&gBusy, 0u, __ATOMIC_RELEASE);
        if (out) *out = gPhaseB;
        return rc;
    }

    memset(&gPhaseB, 0, sizeof(gPhaseB));
    /* The channel pointer belongs to gLink; qcom_glink_init() re-registers it, so drop it for
     * the duration of the rebuild. */
    gAprChannel = nullptr;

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
    }
    out->rxFifoSize = gPhaseB.rxFifoSize;
}

BOOL dagu_audio_link_open(VOID)
{
    if (!gAprChannel) return false;
    QcomGlinkStats stats = {};
    lockLink();
    qcom_glink_stats(&gLink, gAprChannel, &stats);
    unlockLink();
    return stats.local_open != 0u && stats.remote_open != 0u;
}

#endif /* DAGU_AUDIO_KERNEL */

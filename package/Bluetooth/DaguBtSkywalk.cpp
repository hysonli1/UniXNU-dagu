/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* M5 Bluetooth Phase C-1, third step: the kernel half of DaguBtSkCore.h -- the mouth stock
 * `bluetoothd` opens.
 *
 * Three registrations, in the one order that works, and every string/number below is an ABI
 * copied from `refs/other/SM8150_UniXNU-j716f-Denis0x00/package/wireless/J716fBtTransport.c`
 * (`:22`, `:25`, `:314-345`, `:356`, `:442-540`, `:618`) rather than chosen here:
 *
 *   1. `sysctl` `kern.qbt_boot`, `kern.qbt_firmware`, `kern.qbt_power_on` -- `bt/BlueTool.c:23`
 *      looks the first and third up *by name* with `sysctlbyname()`, so a rename is a silent
 *      "Bluetooth off". They are registered with `sysctl_register_oid()` from a function, never
 *      with a file-scope `SYSCTL_PROC`: this archive is force-loaded into the kernel and a linker
 *      set entry (or a `__DATA,__mod_init_func` slot) would run before early-boot memory exists.
 *   2. `kern_ctl` `com.apple.uart.sk.bluetooth` -- registered only once the controller answers,
 *      because `bluetoothd` connecting to a mouth that cannot move bytes is worse than a connect
 *      that never succeeds (the stack retries; it does not un-hang).
 *   3. the Skywalk kernel-pipe provider `com.apple.kpipe.uart.bluetooth` -- created on
 *      `SETCHANNELSPEC`, because the slot geometry is the client's argument, not ours.
 *
 * The hardware half stays where Phase A/B proved it: this file only ever calls
 * `dagu_bt_irq_send()` / `dagu_bt_irq_wait_frame()` (SE6 SPI 607 + native IBS), the two session
 * primitives `dagu_bt_irq_reset()` / `dagu_bt_irq_arm_rx()` (so a reconnect starts from an empty
 * parser and an armed read) and, through `dagu_bt_sk_backend_power()`, the probe's own bring-up
 * sequence. There is deliberately no second FIFO writer and no second rate switch.
 *
 * Every policy decision -- the option numbers, the termios predicate, the four-state machine, the
 * single client slot, the counters, the `bt.sk` line -- lives in DaguBtSkCore.h and is pinned by
 * package/Bluetooth/tests/. This file is the part that cannot be tested without a kernel, kept as
 * thin as the kernel APIs allow.
 *
 * Concurrency: one mutex, `gSk.lock`, held only around state copies. It is never taken in the ISR
 * (the ISR lives in DaguBtIrqTransport.cpp and never calls here), and never held across
 * `dagu_bt_irq_send()`, `dagu_bt_irq_wait_frame()` or the probe backend, all of which busy-wait on
 * MMIO and log.
 *
 * Three threads meet here: the stack's `sync_tx`/`sync_rx` callbacks, the `kern_ctl` callbacks, and
 * the one RX pump `dagu_bt_sk_start()` starts. They share nothing but `gSk.lock` and the two
 * staging FIFOs, and the ring-pointer lifetimes are protected by the `busy` counter the notify
 * path holds for as long as `kern_channel_notify()` runs (a disconnect spins on it before freeing
 * the rings). The pump is the only one that blocks -- 2 ms slices in
 * `dagu_bt_irq_wait_frame()` -- and it is the reason `sync_rx` no longer reads the controller:
 * the stack does not call back while it waits for a Command Complete. `sync_rx` does not send
 * either: only `sync_tx` drains the TX FIFO, so a received frame never waits for the UART to
 * finish a transmit first.
 *
 * Zero global constructors: every file-scope object below is a POD aggregate in .bss.
 */
#include "DaguBtSkCore.h"

#include "DaguBtTransportCore.h" /* dagu_bt_irq_send / wait_frame: the byte path this fronts */
/* The trace mouth: the frames this file's TX drain and RX pump move are recorded into the same
 * `bt.trace` ring the probe writes, so a pairing attempt that fails inside the stack is visible
 * frame by frame (DaguBtProbe.h `dagu_bt_trace_record`). It is one extern "C" symbol, not a
 * second ring: `bt.trace` must stay the single account of what crossed SE6. */
#include "DaguBtProbe.h"        /* dagu_bt_trace_record */
#include "DebugUtil/DebugUtil.h"

#include <libkern/libkern.h> /* memcpy / memset / strlcpy */
/* A second `kern/sched_prim.h` reason arrived with v84's close fix: the pre_disconnect wait is now
 * `assert_wait_timeout()` + `thread_block()` woken by `skNotifyEnd()`, never a bare spin (see
 * `skWaitBusy`). */
#include <kern/locks.h>      /* lck_grp_t / lck_mtx_t */
#include <kern/sched_prim.h> /* assert_wait_timeout / thread_block / thread_wakeup (skWaitBusy) */
#include <kern/thread.h>     /* kernel_thread_start / thread_deallocate / thread_t (the RX pump) */
#include <pexpert/pexpert.h> /* PE_parse_boot_argn (dagu-bt-sk) */
/* IOSkywalkSupport.h spells IOSK_CONSUMED as LIBKERN_CONSUMED, but that macro lives in
 * libkern/c++/OSMetaClass.h and the skywalk umbrella does not pull it in, so a plain C++ TU that
 * includes <skywalk/os_skywalk.h> hits `unknown type name 'LIBKERN_CONSUMED'` in the real kernel
 * build. Pin the no-op spelling OSMetaClass.h uses in its non-C++ branch before the umbrella is
 * parsed; anonymous attribute, so it cannot change the declaration it decorates. */
#ifndef LIBKERN_CONSUMED
#define LIBKERN_CONSUMED
#endif
#include <skywalk/os_skywalk.h>
#include <sys/errno.h>
#include <sys/kern_control.h>
#include <sys/mbuf.h>
#include <sys/proc.h>
#include <sys/sysctl.h>
#include <sys/types.h>
#include <uuid/uuid.h>

/* XNU services whose declared type is XNU's own; the extern "C" spelling is the ABI exception
 * D-019 allows for kernel exports (same shape as DaguBtIrqTransport.cpp). IODelay is the
 * microsecond spin the RX pump's exit wait uses -- there is no join on a kernel thread, so the
 * stop has to poll the pump's own "I am out" flag. */
extern "C" {
VOID IODelay(UINT32 microseconds);
}

SYSCTL_DECL(_kern); /* the `kern` node's own child list, which the three oids hang from */

namespace {

/* One HCI frame's ceiling, in two names because the two directions have different reasons to care,
 * and both are the *whole* H4 frame: type byte + header + payload, i.e.
 * 1 + DAGU_BT_H4_HEADER_MAX + DAGU_BT_H4_MAX_ACL_PAYLOAD = 1029 bytes.
 *
 *   kSkRxFrameMax  the staging copy out of the IRQ ring in `skRxPump()`. The reassembler in
 *                  DaguBtTransportCore.h always had 1029 bytes (DAGU_BT_H4_MAX_FRAME); this buffer
 *                  used to be 260, so every ACL packet the controller sent -- the MTU bluetoothd
 *                  negotiates for pairing and for a scan's advertising reports -- was handed to
 *                  daguBtIrqPopFrame() with a buffer too small for it, which cleared the whole ring
 *                  (see that function's capacity branch). That is the v82 pairing failure: the
 *                  controller answered, the answer was larger than 260 bytes, and it never reached
 *                  the stack.
 *   kSkTxFrameMax  the whole frame `skDrainTx()` hands the UART in one `dagu_bt_irq_send()` call.
 *                  Splitting a frame across two writes let the IBS 0xFD/0xFC control bytes land in
 *                  the middle of it -- not H4 at all, and not a frame boundary the controller can
 *                  resynchronise on.
 *
 * A longer frame cannot appear: the reassembler refuses anything above DAGU_BT_H4_MAX_FRAME and the
 * peek helper in `skDrainTx()` refuses a declared length above it, so neither buffer can truncate. */
constexpr UINT32 kSkRxFrameMax = 1u + DAGU_BT_H4_HEADER_MAX + DAGU_BT_H4_MAX_ACL_PAYLOAD;
constexpr UINT32 kSkTxFrameMax = kSkRxFrameMax;

/* How long the RX pump blocks in `dagu_bt_irq_wait_frame()` per pass. The wait returns the moment
 * the ISR wakes it (a real frame does not wait for this), so this is only the "nothing arrived"
 * re-check interval. 2 ms instead of 10: the slice is what the *settings toggle* and the *scan* feel
 * as lag -- after a command is written the answer sits in the ring until the pump next wakes, and a
 * 10 ms slice turned a dozen small exchanges into a visibly sticky toggle. It also bounds how long
 * `dagu_bt_sk_stop()` waits for the pump, and 2 ms of idle parking is still nothing on a CPU.
 */
constexpr UINT32 kSkRxPumpWaitMs = 2u;

/* The stop's own budget, in 1 ms polls (2 s). A pump that has not left by then is logged rather
 * than waited on forever: `bt.sk stop` runs on the console thread and must not hang it. */
constexpr UINT32 kSkRxPumpExitTries = 2000u;

/* The pause after a pass that produced no frame. It is not the idle cost of a healthy link -- that
 * is the 2 ms wait above, which returns early on a real frame -- it is the guard for the passes
 * `dagu_bt_irq_wait_frame()` answers *immediately*: an unattached line, and a line the storm guard
 * masked. Without it those two states turn the pump into a hot spin until somebody stops it. */
constexpr UINT32 kSkRxPumpIdleUs = 1000u;

/* How many frames one RX-pump pass stages before it notifies the ring once (v84). A controller
 * answering a command or flushing a batch of advertising reports delivers several H4 frames back to
 * back; the pump used to put exactly one into `rxFifo` and notify, so the stack was woken once per
 * frame and the Settings scan list refreshed a frame at a time. The batch is bounded because
 * `rxFifo` is 8 KiB and a 1029-byte ACL frame is not small: 16 frames is at most two FIFOs' worth and
 * is the reference's slot count (`spec[1] + spec[2]` = 32 packets), so one notify per pass still
 * hands the stack more than its ring can hold, i.e. the notify is never the new bottleneck. */
constexpr UINT32 kSkRxBatchFrames = 16u;

/* The pre_disconnect wait for in-flight notifies, in 1 ms slices (1 s). A notify is one
 * `kern_channel_notify()` call, so the healthy case returns on the first wakeup; the budget exists
 * so a ring that never comes back cannot turn the stack's teardown into an unkillable hang -- which
 * is the v83 "the toggle will not turn off" symptom. A timeout is logged, not retried: the rings are
 * the stack's and the session is being torn down either way. */
constexpr UINT32 kSkCloseBusyTries = 1000u;
constexpr UINT32 kSkCloseBusySliceUs = 1000u;

/* The whole transport's state. POD only: no C++ object may need a constructor here. */
struct SkState {
    lck_grp_t *grp;
    lck_mtx_t *lock;

    UINT32 state; /* DaguBtSkState */
    INT32  boot;  /* DAGU_BT_SK_BOOT_PENDING / READY / an errno -- `kern.qbt_boot` */
    UINT32 baud;

    CHAR8 firmware[DAGU_BT_SK_FIRMWARE_MAX];

    DaguBtSkClient  client;
    DaguBtSkStats   stats;
    DaguBtSkTermios termios;

    kern_ctl_ref ctl;
    BOOL         ctlUp;
    BOOL         sysctlUp;

    nexus_controller_t ncd;
    kern_pbufpool_t    pool;
    uuid_t             provider;
    uuid_t             instance;

    kern_channel_ring_t txRing;
    kern_channel_ring_t rxRing;

    /* Staging between the kernel-pipe rings and the HCI frame path. The FIFO is the reference's
     * 8192 bytes (`:22`); it only has to absorb one burst between two wake-ups at 3.2 Mbit/s. */
    UINT8  txFifo[DAGU_BT_SK_FIFO];
    UINT32 txHead;
    UINT32 txLen;
    UINT8  rxFifo[DAGU_BT_SK_FIFO];
    UINT32 rxHead;
    UINT32 rxLen;

    UINT32 powerToken; /* bumped by start and by stop: a cancelled sequence must not publish */
    BOOL txDraining;   /* one thread at a time in skDrainTx() */
    UINT32 busy;     /* reference's `busy`: a notify is in flight, a disconnect must wait */

    /* The Phase C-2 identity (DaguBtSkCore.h §9.1). Kept here as a copy rather than re-read
     * from the probe: `dagu_bt_sk_snapshot()` must not take a second lock (or a DT walk) on the
     * console path, and the value is write-once. `mac` is all zero until something is published,
     * which prints as `pub=0 mac=00:00:00:00:00:00` and never as a plausible address. */
    BOOL  identityPublished;
    UINT8 localMac[DAGU_BT_SK_MAC_BYTES];
};

SkState gSk;

/* The three oids, filled and registered by skSysctlRegister(). File scope because
 * sysctl_register_oid() keeps the pointer; POD, so still no initializer. */
struct sysctl_oid gOid[3];

/* ---------------------------------------------------------------------------------------------
 * Small helpers.
 * ------------------------------------------------------------------------------------------- */
VOID skLogBits(VOID)
{
    /* The probe's init already opened BT_CORE's I/W/E bits; doing it again is an OR of the same
     * bit and keeps this TU answerable when a console command reaches it first. */
    constexpr UINT64 kOwn = DEBUGUTIL_SUB_BIT(BT_CORE);
    constexpr UINT32 kLevels = MASK_I | MASK_W | MASK_E;
    for (UINT32 lvl = LVL_V; lvl < LVL_COUNT; lvl++) {
        if ((kLevels & (1u << lvl)) == 0u) {
            continue;
        }
        const LevelIdx level = static_cast<LevelIdx>(lvl);
        DebugUtil::SetMask(TAG_BLUETOOTH, level, DebugUtil::GetMask(TAG_BLUETOOTH, level) | kOwn);
    }
}

/* Allocate the group and the mutex on first use. FALSE only when a start is attempted with no
 * memory, which is a logged refusal rather than a panic: the console keeps its `bt.*` verbs. */
BOOL skEnsureLock(VOID)
{
    if (gSk.lock != nullptr) {
        return true;
    }
    if (gSk.grp == nullptr) {
        gSk.grp = lck_grp_alloc_init("dagu.bt.uart.sk", nullptr);
        if (gSk.grp == nullptr) {
            return false;
        }
    }
    gSk.lock = lck_mtx_alloc_init(gSk.grp, nullptr);
    return gSk.lock != nullptr;
}

BOOL skLockReady(VOID)
{
    return gSk.lock != nullptr;
}

/* Publish the identity userland looks up before it will show a controller (DaguBtSkCore.h §9.1,
 * implemented in DaguBtProbe.cpp besides the rest of the board glue). Two call sites, both
 * idempotent because the probe caches the derived address:
 *
 *   dagu_bt_sk_init()   before the power sequence, i.e. before `launchd` spawns `bluetoothd`;
 *   dagu_bt_sk_start()  the fallback for the console path (`bt.sk start` with `dagu-bt-sk=0`).
 *
 * The mirror into `gSk` is what makes `bt.sk` able to print it: the line is formatted by
 * DaguBtSkCore.h from a snapshot, and a snapshot may not walk the DT. Before the lock exists (the
 * boot init runs before the first `start`) the store is single-threaded -- the only caller is the
 * boot thread -- and afterwards every writer takes the lock like the rest of this file.
 */
VOID skPublishIdentity(VOID)
{
    UINT8 mac[DAGU_BT_SK_MAC_BYTES];
    for (UINT32 i = 0u; i < DAGU_BT_SK_MAC_BYTES; i++) {
        mac[i] = 0u;
    }
    const BOOL published = dagu_bt_publish_identity(mac);

    const BOOL locked = skLockReady();
    if (locked) {
        lck_mtx_lock(gSk.lock);
    }
    gSk.identityPublished = published;
    for (UINT32 i = 0u; i < DAGU_BT_SK_MAC_BYTES; i++) {
        gSk.localMac[i] = mac[i];
    }
    if (locked) {
        lck_mtx_unlock(gSk.lock);
    }
}

VOID skFifoPut(UINT8 *fifo, UINT32 head, UINT32 *len, const UINT8 *data, UINT32 count)
{
    const UINT32 at = (head + *len) % DAGU_BT_SK_FIFO;
    const UINT32 first = (count < DAGU_BT_SK_FIFO - at) ? count : DAGU_BT_SK_FIFO - at;
    memcpy(fifo + at, data, first);
    memcpy(fifo, data + first, count - first);
    *len += count;
}

VOID skFifoGet(const UINT8 *fifo, UINT32 *head, UINT32 *len, UINT8 *data, UINT32 count)
{
    const UINT32 first = (count < DAGU_BT_SK_FIFO - *head) ? count : DAGU_BT_SK_FIFO - *head;
    memcpy(data, fifo + *head, first);
    memcpy(data + first, fifo, count - first);
    *head = (*head + count) % DAGU_BT_SK_FIFO;
    *len -= count;
}

/* Look at the FIFO's first `count` bytes without consuming them.
 *
 * The TX drain needs this and not a plain get: it has to know whether a *whole* H4 frame is queued
 * before it takes anything, and a frame it decided not to send yet must stay exactly where it was
 * (dagu_bt_irq_send() failing later must not lose a byte either). Only the drainer consumes, and it
 * is the only caller, so a peek is safe: the producer appends at the tail and never moves the head. */
VOID skFifoPeek(const UINT8 *fifo, UINT32 head, UINT32 len, UINT8 *data, UINT32 count)
{
    const UINT32 take = (count < len) ? count : len;
    const UINT32 first = (take < DAGU_BT_SK_FIFO - head) ? take : DAGU_BT_SK_FIFO - head;
    memcpy(data, fifo + head, first);
    memcpy(data + first, fifo, take - first);
}

/* Throw one byte out of the TX FIFO -- the resync step for a stream whose head cannot start an H4
 * frame. Caller holds `gSk.lock` and has already established that the FIFO is not empty. Counted in
 * `drops`, because a byte the stack gave us that cannot be framed is a byte not delivered. */
VOID skFifoDropOneLocked(VOID)
{
    if (gSk.txLen == 0u) {
        return;
    }
    UINT8 discard[1] = {0};
    skFifoGet(gSk.txFifo, &gSk.txHead, &gSk.txLen, discard, 1u);
    daguBtSkStatsDrop(&gSk.stats, 1u);
}

/* Drop both staging queues. Caller holds `gSk.lock`.
 *
 * This is the teardown half of the session contract (`porting.toml:663`, "Controller shutdown and
 * faults clear the UART.SK queues"): the bytes in either FIFO belong to the reader/writer that owned
 * them, and a half H4 frame left behind frames every byte the *next* session puts after it. The
 * heads are reset with the lengths so a FIFO emptied here starts at offset 0 again. */
void skClearQueuesLocked(VOID)
{
    gSk.txHead = 0u;
    gSk.txLen = 0u;
    gSk.rxHead = 0u;
    gSk.rxLen = 0u;
}

/* What `bt_sk_io_status()` answers (`:110-114`): the client is refused before/after its lifetime,
 * and a bring-up still in flight is EAGAIN so the stack retries instead of giving up. */
errno_t skIoStatus(VOID)
{
    if (!gSk.client.occupied || gSk.client.closing) {
        return ENOTCONN;
    }
    if (gSk.boot < 0) {
        return EAGAIN;
    }
    return (errno_t)gSk.boot;
}

/* Reference `bt_sk_notify()`. `busy` is held for the whole notify so a teardown cannot free a ring a
 * notify is still walking; the two halves are separate because the RX pump and `sync_tx`/`sync_rx`
 * have to take the token *under* `gSk.lock` (that is what closes the window against the disconnect
 * callback, which decides "closing" under the same lock).
 *
 * `skNotifyEnd()` wakes `skWaitBusy()` when the count reaches zero. The reference does the same
 * (`J716fBtTransport.c:98-110`, `if (!--bt_sk.busy) wakeup(&bt_sk.busy)`); before that this side
 * was a bare spin in `skPreDisconnect()`, which turns a slow notify into a wedged close and, if a
 * notify never returns, into a teardown that can never finish -- the v83 "cannot turn Bluetooth off"
 * report. The decrement is ACQ_REL because it is the condition the waiter re-reads. */
VOID skNotifyBegin(VOID)
{
    __atomic_add_fetch(&gSk.busy, 1u, __ATOMIC_RELAXED);
}

VOID skNotifyEnd(VOID)
{
    if (__atomic_sub_fetch(&gSk.busy, 1u, __ATOMIC_ACQ_REL) == 0u) {
        thread_wakeup((event_t)&gSk.busy);
    }
}

/* Note that there is deliberately no bare `skNotify(ring)` helper: every notify in this file takes
 * its `busy` token *under* `gSk.lock` and calls `kern_channel_notify()` after releasing it
 * (`skRxPump`, `skSyncTx`, `skSyncRx`), because that is what makes the take atomic with respect to
 * `skPreDisconnect()`'s closing decision. A helper that took the token outside the lock left one
 * window for a teardown to free a ring mid-notify, and it had no callers left once those three call
 * sites were converted. */

/* Wait for the notifies already in flight, never spinning: arm a 1 ms timeout on the `busy` word and
 * let `skNotifyEnd()` (or the timeout) wake this thread, then re-check. Bounded, so a ring this side
 * no longer owns cannot hang the stack's teardown; the error line is what a `bt.sk` reader sees.
 *
 * No lock is held here on purpose: `busy` is an atomic counter and the callers (`skPreDisconnect`)
 * have already released `gSk.lock` -- taking it again around `thread_block()` would block a notify
 * that is trying to take the token under the same lock, i.e. deadlock the very wait this replaces. */
VOID skWaitBusy(const CHAR8 *where)
{
    for (UINT32 tries = 0u; __atomic_load_n(&gSk.busy, __ATOMIC_ACQUIRE) != 0u; tries++) {
        if (tries >= kSkCloseBusyTries) {
            LOG_ERROR(TAG_BLUETOOTH, BT_CORE,
                      "sk: %s: %u notify(ies) still in flight after %u ms; not waiting\n", where,
                      (unsigned)__atomic_load_n(&gSk.busy, __ATOMIC_ACQUIRE),
                      (unsigned)kSkCloseBusyTries);
            return;
        }
        assert_wait_timeout((event_t)&gSk.busy, THREAD_UNINT, kSkCloseBusySliceUs, NSEC_PER_USEC);
        thread_block(THREAD_CONTINUE_NULL);
    }
}

/* ---------------------------------------------------------------------------------------------
 * The RX pump. This is the piece v81 was missing.
 *
 * `bluetoothd` writes its first HCI_Reset and then waits for the Command Complete -- it does not
 * call back into `sync_rx` while it waits. v81 had the read half *inside* `sync_rx`, so the answer
 * sat in the ISR's ring for 21 s with nothing to drain it, and the daemon exited. The reference has
 * a kernel thread doing exactly this loop (`J716fBtTransport.c:260-303`), which is what makes the
 * read half independent of the stack's polling.
 *
 * v84 makes it a *batch*: the wait above is what parks the thread, and once it returns one frame the
 * loop drains whatever else the ISR has already framed with 0 ms waits (`dagu_bt_irq_wait_frame(0,
 * ...)`, which is "pop once, do not sleep"), staging up to `kSkRxBatchFrames` into `rxFifo` before a
 * **single** `kern_channel_notify()`. A controller answering a command, or a scan flushing a burst of
 * advertising reports, hands the ISR several frames back to back; the old loop staged one, notified,
 * and parked again -- one stack wake-up per frame, which is what the Settings list felt as a slow
 * refresh. Batching does not change the per-frame path (`skFifoPut` still takes whole frames), it
 * only amortises the wake-up.
 *
 * Lifecycle: started by `dagu_bt_sk_start()` (part of the bring-up gate -- a transport whose pump
 * cannot start is a failed transport, not a silently deaf one) and stopped by
 * `dagu_bt_sk_stop()` *before* the line is detached, because a pump left polling a detached engine
 * would spin on `dagu_bt_irq_wait_frame()`'s immediate false.
 *
 * `gRxPumpRun` is the stop flag; `gRxPumpActive` is cleared by the thread itself as its last act,
 * which is the only "the thread is out" evidence a kernel thread gives without a join.
 * ------------------------------------------------------------------------------------------- */
volatile UINT32 gRxPumpRun;
volatile UINT32 gRxPumpActive;

void skRxPump(void *, wait_result_t)
{
    /* A whole H4 frame, at the reassembler's own ceiling: 1029 bytes. This buffer used to be 260, and
     * every ACL packet above that was handed to daguBtIrqPopFrame() too small a landing zone -- which
     * both skipped the frame and (before this fix) cleared the ring behind it. See kSkRxFrameMax. */
    UINT8 frame[kSkRxFrameMax];
    while (__atomic_load_n(&gRxPumpRun, __ATOMIC_ACQUIRE) != 0u) {
        UINT32 got = 0u;
        if (!dagu_bt_irq_wait_frame(kSkRxPumpWaitMs, frame, sizeof(frame), &got) || got == 0u) {
            /* An empty slice: re-check the stop flag and go back to waiting. The pause is what
             * keeps a masked or detached line from becoming a busy loop (see kSkRxPumpIdleUs). */
            IODelay(kSkRxPumpIdleUs);
            continue;
        }

        /* Batch: `got` is the first frame (the one the blocking wait produced); every further frame
         * is taken with a 0 ms wait, i.e. only if the ISR has already framed it. The loop stops on an
         * empty ring, on a full `rxFifo` (that frame is then counted and dropped whole, as before),
         * or at kSkRxBatchFrames -- whichever comes first. */
        BOOL staged = false;
        for (UINT32 batch = 0u;; batch++) {
            /* The QCA controller interleaves its own firmware log on connection handle 0xEDC
             * (see daguBtIsQcaDebugAcl). That is not Bluetooth traffic: it is counted in the
             * transport's `drops` (bytes, so `bt.sk` shows how much of the wire is the controller's
             * own log), kept out of `rxFifo` -- bluetoothd's H4 parser would resync on it and lose
             * the frame behind it -- and kept out of `bt.trace` too, so the ring stays the stack's
             * exchange. The reference board's port drops it at exactly this point
             * (J716fWcnProbe.cpp:2286-2293). */
            if (daguBtIsQcaDebugAcl(frame, got)) {
                lck_mtx_lock(gSk.lock);
                daguBtSkStatsDrop(&gSk.stats, got);
                lck_mtx_unlock(gSk.lock);
            } else {
                /* Recorded before it is staged, so `bt.trace` holds the wire order even for a
                 * frame `rxFifo` has no room for (that one is dropped whole below; with the
                 * record it is at least readable instead of invisible). */
                dagu_bt_trace_record(false, frame, got);

                BOOL full = false;
                lck_mtx_lock(gSk.lock);
                if (got > DAGU_BT_SK_FIFO - gSk.rxLen) {
                    /* No staging room left. Counted and dropped whole, never truncated: half a
                     * frame in `rxFifo` would frame every byte after it wrongly. */
                    full = true;
                    daguBtSkStatsDrop(&gSk.stats, got);
                } else {
                    skFifoPut(gSk.rxFifo, gSk.rxHead, &gSk.rxLen, frame, got);
                    staged = true;
                }
                lck_mtx_unlock(gSk.lock);

                if (full) {
                    break;
                }
            }

            if ((batch + 1u) >= kSkRxBatchFrames) {
                break;
            }
            got = 0u;
            if (!dagu_bt_irq_wait_frame(0u, frame, sizeof(frame), &got) || got == 0u) {
                break; /* nothing else is framed yet: notify for what we have and park again */
            }
        }
        if (!staged) {
            continue; /* everything this pass produced was dropped: nothing to wake the stack for */
        }

        /* One notify per batch, and the busy token is taken under the lock so a pre_disconnect that
         * is about to free the ring either sees this notify or stops it from starting -- the same
         * rule `skSyncTx()` follows (see skPreDisconnect() and skWaitBusy()). */
        kern_channel_ring_t ring = nullptr;
        lck_mtx_lock(gSk.lock);
        if (gSk.rxRing != nullptr && !gSk.client.closing) {
            ring = gSk.rxRing;
            skNotifyBegin();
        }
        lck_mtx_unlock(gSk.lock);
        if (ring != nullptr) {
            (void)kern_channel_notify(ring, 0);
            skNotifyEnd();
        }
    }

    __atomic_store_n(&gRxPumpActive, 0u, __ATOMIC_RELEASE);
    LOG_DEBUG(TAG_BLUETOOTH, BT_CORE, "sk: rx pump exited\n");
}

BOOL skRxPumpStart(VOID)
{
    if (__atomic_load_n(&gRxPumpActive, __ATOMIC_ACQUIRE) != 0u) {
        return true;
    }
    __atomic_store_n(&gRxPumpRun, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&gRxPumpActive, 1u, __ATOMIC_RELEASE);

    thread_t worker = THREAD_NULL;
    const kern_return_t created = kernel_thread_start(skRxPump, nullptr, &worker);
    if (created != KERN_SUCCESS) {
        __atomic_store_n(&gRxPumpActive, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&gRxPumpRun, 0u, __ATOMIC_RELEASE);
        LOG_ERROR(TAG_BLUETOOTH, BT_CORE, "sk: rx pump thread refused rc=%d\n", (INT32)created);
        return false;
    }
    /* The starter's reference goes immediately: the stop path waits on gRxPumpActive, not on a
     * join this API does not offer. */
    thread_deallocate(worker);
    LOG_DEBUG(TAG_BLUETOOTH, BT_CORE, "sk: rx pump started (slice=%u ms)\n",
              (unsigned)kSkRxPumpWaitMs);
    return true;
}

VOID skRxPumpStop(VOID)
{
    __atomic_store_n(&gRxPumpRun, 0u, __ATOMIC_RELEASE);
    if (__atomic_load_n(&gRxPumpActive, __ATOMIC_ACQUIRE) == 0u) {
        return;
    }
    for (UINT32 i = 0u; i < kSkRxPumpExitTries; i++) {
        if (__atomic_load_n(&gRxPumpActive, __ATOMIC_ACQUIRE) == 0u) {
            LOG_DEBUG(TAG_BLUETOOTH, BT_CORE, "sk: rx pump stopped\n");
            return;
        }
        IODelay(1000u);
    }
    LOG_ERROR(TAG_BLUETOOTH, BT_CORE, "sk: rx pump did not exit within %u ms\n",
              (unsigned)kSkRxPumpExitTries);
}

/* ---------------------------------------------------------------------------------------------
 * The kernel-pipe provider. Every callback is the reference's, with the same return codes: the
 * connect is refused while the transport is closing, and `sync_tx`/`sync_rx` report the io status
 * so the stack sees ENOTCONN/EAGAIN/errno instead of a silent stall.
 *
 * v84's close fix lives here. Two separate v83 misbehaviours had the same root -- session state that
 * did not belong to a session:
 *
 *   1. `closing` was set from *any* `xpi_pre_disconnect`, including the teardown of a nexus the
 *      control socket had already replaced. The live session's sync callbacks then answered ENOTCONN
 *      for ever, i.e. Bluetooth switched itself off and the UI's toggle could not switch it back on.
 *      The reference compares the nexus (`J716fBtTransport.c:177-187`) and so does this file now.
 *   2. The wait for in-flight notifies was a bare `while (busy)` spin. A notify that was slow (or a
 *      ring that never came back) wedged the teardown -- the same "stuck" report, seen from the
 *      other side. `skWaitBusy()` is a bounded `assert_wait_timeout()` wait now, woken by
 *      `skNotifyEnd()`.
 *
 * Both sessions' staging is also dropped on the way out (`skClearQueuesLocked`): a half H4 frame left
 * in either FIFO is the next session's corrupt first byte.
 * ------------------------------------------------------------------------------------------- */
errno_t skPreConnect(kern_nexus_provider_t prov, proc_t process, kern_nexus_t nexus,
                     nexus_port_t port, kern_channel_t channel, void **ctx)
{
    (void)prov, (void)process, (void)nexus, (void)port, (void)channel, (void)ctx;
    return 0;
}

errno_t skConnected(kern_nexus_provider_t prov, kern_nexus_t nexus, kern_channel_t channel)
{
    (void)prov, (void)channel;
    lck_mtx_lock(gSk.lock);
    const BOOL valid = (gSk.client.occupied && !gSk.client.closing) ? true : false;
    if (valid) {
        /* Record *which* nexus owns this session, under the same lock and the same `valid` test that
         * lets the connect succeed: a pre_disconnect that arrives before this stores nothing and can
         * only match 0, which is why it cannot close the session it is not about. */
        (void)daguBtSkClientNexusAttached(&gSk.client, (UINTN)nexus);
    }
    lck_mtx_unlock(gSk.lock);
    return valid ? 0 : ENXIO;
}

VOID skPreDisconnect(kern_nexus_provider_t prov, kern_nexus_t nexus, kern_channel_t channel)
{
    (void)prov, (void)channel;

    kern_channel_ring_t tx = nullptr;
    kern_channel_ring_t rx = nullptr;
    BOOL mine = false;

    lck_mtx_lock(gSk.lock);
    /* Only the owning nexus may close this session. An old channel torn down after its control socket
     * closed arrives here too -- and on v83 that is exactly what left the *new* connection's sync
     * callbacks answering ENOTCONN. */
    if (daguBtSkClientOwnsNexus(&gSk.client, (UINTN)nexus)) {
        mine = true;
        gSk.client.closing = true;
        /* Nothing queued survives the session it was queued for: a half frame in `txFifo` would be
         * the next writer's first byte, and whatever `rxFifo` still holds belongs to a reader that is
         * gone. */
        skClearQueuesLocked();
        tx = gSk.txRing;
        rx = gSk.rxRing;
        if (tx != nullptr || rx != nullptr) {
            skNotifyBegin(); /* one token for both wakes; skWaitBusy() below waits it out */
        }
    }
    lck_mtx_unlock(gSk.lock);

    /* Wake both rings *after* the unlock, the same shape as the reference's power-result path: a
     * blocked sync callback then runs, sees `closing` through skIoStatus() and returns ENOTCONN, so
     * the takeover/teardown is not waiting on a callback that will never be scheduled. */
    if (tx != nullptr) {
        (void)kern_channel_notify(tx, 0);
    }
    if (rx != nullptr && rx != tx) {
        (void)kern_channel_notify(rx, 0);
    }
    if (tx != nullptr || rx != nullptr) {
        skNotifyEnd();
    }

    /* Wait out notifies that are already inside `kern_channel_notify()` before the rings go -- bounded,
     * never a spin (see skWaitBusy() -- and only for the owning nexus. A stale teardown must not wait: with
     * `closing` set by the live session this side can no longer stop a new notify from starting, so a
     * busy link would make the wait burn its whole budget. */
    if (mine) {
        skWaitBusy("pre_disconnect");
    }
}

VOID skDisconnected(kern_nexus_provider_t prov, kern_nexus_t nexus, kern_channel_t channel)
{
    (void)prov, (void)channel;
    lck_mtx_lock(gSk.lock);
    /* The session's nexus is gone, so no later pre_disconnect may claim this slot. Only the matching
     * handle is cleared: a stale teardown arriving after a reconnect must not wipe the live
     * session's ownership (that would make the live session un-closeable, the mirror of v83). */
    (void)daguBtSkClientNexusDetached(&gSk.client, (UINTN)nexus);
    /* Nothing that was queued for that nexus survives it. No ring wake here: by this point the rings
     * are the teardown's own and pre_disconnect already woke them once. */
    skClearQueuesLocked();
    lck_mtx_unlock(gSk.lock);
}

errno_t skRingInit(kern_nexus_provider_t prov, kern_nexus_t nexus, kern_channel_t channel,
                   kern_channel_ring_t ring, boolean_t isTx, void **ctx)
{
    (void)prov, (void)nexus, (void)channel, (void)ctx;
    lck_mtx_lock(gSk.lock);
    if (isTx) {
        gSk.txRing = ring;
    } else {
        gSk.rxRing = ring;
    }
    lck_mtx_unlock(gSk.lock);
    return 0;
}

VOID skRingFini(kern_nexus_provider_t prov, kern_nexus_t nexus, kern_channel_ring_t ring)
{
    (void)prov, (void)nexus;
    lck_mtx_lock(gSk.lock);
    if (gSk.txRing == ring) {
        gSk.txRing = nullptr;
    }
    if (gSk.rxRing == ring) {
        gSk.rxRing = nullptr;
    }
    lck_mtx_unlock(gSk.lock);
}

/* Writer half: ring slot -> staging FIFO -> `dagu_bt_irq_send()`, **one whole H4 frame per call**.
 *
 * Frame boundaries are not cosmetic on this wire: QCA IBS puts 0xFD/0xFC control bytes *between*
 * frames, and the controller's reassembler can only tell those from data at a frame boundary. The
 * previous version chopped the FIFO into whatever fit a 260-byte buffer, so a 1029-byte ACL packet
 * went out as 260 + 260 + 260 + 249 bytes with the wake handshake (and anything else queued) able to
 * slip in between. That is a corrupt packet by construction -- and an ACL packet is exactly what a
 * pairing exchange is made of.
 *
 * So the loop is: peek the type byte and the 1..4 header bytes, ask daguBtH4FrameLength() how long
 * the whole frame is, and only take it once the FIFO holds all of it. Anything less waits for the
 * next call, because a half frame is worse than a late one.
 *
 * The send itself runs *after* the unlock, because the probe's TX path busy-waits on the SE's FIFO
 * and a mutex held across it would block the sysctl thread for a whole frame time. The FIFO is only
 * consumed *after* the send succeeds, so a failed send leaves the frame exactly where it was and the
 * next call retries it -- two copies of a command are a protocol error, a dropped one is not
 * recoverable. `txDraining` is the one-claimer: a second caller finds the FIFO already being drained
 * and returns, which is also what makes the peek-then-consume pair race-free (the producer only
 * appends). */
VOID skDrainTx(VOID)
{
    if (!__atomic_exchange_n(&gSk.txDraining, true, __ATOMIC_ACQ_REL)) {
        UINT8 frame[kSkTxFrameMax];
        /* 1 type byte + the longest H4 header (ACL: handle + dlen) is enough to size any frame. */
        UINT8 head[1u + DAGU_BT_H4_HEADER_MAX];
        for (;;) {
            UINT32 needed = 0u;
            UINT32 frameLength = 0u;

            lck_mtx_lock(gSk.lock);
            const UINT32 queued = gSk.txLen;
            if (queued == 0u) {
                lck_mtx_unlock(gSk.lock);
                break;
            }
            const UINT32 peeked = (queued < (UINT32)sizeof(head)) ? queued : (UINT32)sizeof(head);
            skFifoPeek(gSk.txFifo, gSk.txHead, gSk.txLen, head, peeked);
            lck_mtx_unlock(gSk.lock);

            frameLength = daguBtH4FrameLength(head, peeked, &needed);
            if (frameLength == 0u && needed != 0u) {
                break; /* the header is still arriving: keep the bytes, try again next time */
            }
            if (frameLength == 0u || frameLength > sizeof(frame)) {
                /* Not an H4 type (or a declared length this engine refuses): the FIFO is not framed
                 * at all. Drop exactly one byte and re-peek so the next boundary can be found; one
                 * byte is the safe amount because the real frame may start on the very next one,
                 * and dumping the FIFO would throw away commands that are perfectly good. */
                lck_mtx_lock(gSk.lock);
                skFifoDropOneLocked();
                lck_mtx_unlock(gSk.lock);
                continue;
            }
            if (queued < frameLength) {
                break; /* the rest of the frame is still arriving: a half frame is worse than late */
            }

            /* The whole frame is queued: copy it out, send it, and only then take it out of the
             * FIFO. The peek and the consume are both framed by `txDraining` (one drainer) and the
             * producer only ever appends, so the bytes cannot change underneath this copy. */
            lck_mtx_lock(gSk.lock);
            skFifoPeek(gSk.txFifo, gSk.txHead, gSk.txLen, frame, frameLength);
            lck_mtx_unlock(gSk.lock);
            if (!dagu_bt_irq_send(frame, frameLength)) {
                /* The controller did not take it. Leave the FIFO alone and stop: the next drain
                 * retries the same frame. Retrying here would spin while the UART is wedged, and
                 * counting it as a drop would hide a frame that is still going to be sent. */
                break;
            }
            /* The controller took the whole frame. Record it now: the `skFifoGet()` below reuses
             * `frame` as scratch, and `bt.trace` has to hold the bytes that actually went out. */
            dagu_bt_trace_record(true, frame, frameLength);
            lck_mtx_lock(gSk.lock);
            /* Consume into `frame` itself: its contents have already been written to the UART, so
             * this is a scratch buffer and not a second 1 KiB stack frame. */
            skFifoGet(gSk.txFifo, &gSk.txHead, &gSk.txLen, frame, frameLength);
            lck_mtx_unlock(gSk.lock);
        }
        __atomic_store_n(&gSk.txDraining, false, __ATOMIC_RELEASE);
    }
}

errno_t skSyncTx(kern_nexus_provider_t prov, kern_nexus_t nexus, kern_channel_ring_t ring,
                 uint32_t flags)
{
    (void)prov, (void)nexus, (void)flags;

    kern_channel_slot_t prev = nullptr;
    kern_channel_ring_t advanced = nullptr;
    errno_t error = 0;

    lck_mtx_lock(gSk.lock);
    error = skIoStatus();
    if (error != 0) {
        /* The session is gone (ENOTCONN), its controller is not up (EAGAIN) or it failed: report that
         * before touching a slot. v83 relied on the loop's `!closing` test instead, which let an
         * EAGAIN session keep pulling packets into a FIFO nothing would ever send. */
        lck_mtx_unlock(gSk.lock);
        return error;
    }
    for (kern_channel_slot_t slot = kern_channel_get_next_slot(ring, nullptr, nullptr);
         slot != nullptr && !gSk.client.closing;
         slot = kern_channel_get_next_slot(ring, slot, nullptr)) {
        const kern_packet_t packet = kern_channel_slot_get_packet(ring, slot);
        if (packet != 0) {
            kern_buflet_t buflet = kern_packet_get_next_buflet(packet, nullptr);
            const uint32_t length = (uint32_t)kern_packet_get_data_length(packet);
            const uint32_t offset = (buflet != nullptr)
                                        ? (uint32_t)kern_buflet_get_data_offset(buflet) : 0u;
            const uint32_t limit = (buflet != nullptr)
                                       ? (uint32_t)kern_buflet_get_data_limit(buflet) : 0u;
            if (buflet == nullptr || length > gSk.client.spec[0] || offset > limit ||
                length > limit - offset) {
                error = EPROTO;
                break;
            }
            if (length > DAGU_BT_SK_FIFO - gSk.txLen) {
                break; /* no room: the slot stays for the next call rather than being half sent */
            }
            const UINT8 *data = (const UINT8 *)kern_buflet_get_data_address(buflet) + offset;
            skFifoPut(gSk.txFifo, gSk.txHead, &gSk.txLen, data, length);
            daguBtSkStatsTx(&gSk.stats, length);
        }
        prev = slot;
    }
    if (prev != nullptr) {
        kern_channel_advance_slot(ring, prev);
        (void)kern_channel_reclaim(ring);
        if (!gSk.client.closing) {
            /* Slots just came back. Tell the stack instead of waiting for its own timer to poll
             * again (`J716fBtTransport.c:151` notifies the TX ring the same way): the next frame
             * is handed over on this notify, not one timeout later. The busy token is taken here,
             * under the lock, so skPreDisconnect() cannot miss a notify that is about to start. */
            advanced = ring;
            skNotifyBegin();
        }
    }
    lck_mtx_unlock(gSk.lock);

    if (advanced != nullptr) {
        (void)kern_channel_notify(advanced, 0);
        skNotifyEnd();
    }
    skDrainTx();
    return error;
}

/* Reader half: staging FIFO -> freshly allocated ring slots, and nothing else.
 *
 * This used to call `skStageRx()` first, i.e. it did the reading too. That is the v81 bug: the
 * stack does not call `sync_rx` while it waits for a Command Complete, so the answer sat in the
 * ISR's ring until the daemon gave up. The read side now belongs to the pump above
 * (`skRxPump`), and this callback is a pure non-blocking copy: no polling, no waiting, no
 * MMIO -- exactly the shape the reference's `bt_sk_sync_rx()` has (`J716fBtTransport.c:260-303`).
 *
 * It used to call `skDrainTx()` at the end as well, and that is the other half of v82's sluggishness:
 * this is the *RX* callback, so every received frame synchronously waited for the UART to take a TX
 * frame first (up to a whole wake handshake at 3.2 Mbit/s). Receiving must never queue behind
 * sending -- `sync_tx` drains, and that is the only direction that may block on the wire.
 *
 * v84 also fills every free slot in one call instead of stopping after the first packet, and takes
 * the notify's `busy` token *under* `gSk.lock` (the same shape as `skSyncTx()`): that is what stops a
 * `pre_disconnect` from freeing the ring between this callback's last copy and its notify. A single
 * callback now hands over as many frames as `rxFifo` and the ring can trade, so one stack wake-up can
 * carry a whole Command Complete burst -- the visible half of v84's list-refresh fix.
 */
errno_t skSyncRx(kern_nexus_provider_t prov, kern_nexus_t nexus, kern_channel_ring_t ring,
                 uint32_t flags)
{
    (void)prov, (void)flags;

    kern_pbufpool_t pool = nullptr;
    if (kern_nexus_get_pbufpool(nexus, nullptr, &pool) != 0 || pool == nullptr) {
        return 0;
    }

    kern_channel_slot_t prev = nullptr;
    kern_channel_ring_t advanced = nullptr;
    lck_mtx_lock(gSk.lock);
    errno_t error = skIoStatus();
    if (error != 0) {
        /* ENOTCONN (no session / closing), EAGAIN (bring-up in flight) or the bring-up's errno: all
         * three are answered before any slot or packet is touched, exactly as `J716fBtTransport.c`'s
         * `bt_sk_io_status()` does at the top of its sync_rx. */
        lck_mtx_unlock(gSk.lock);
        return error;
    }
    (void)kern_channel_reclaim(ring);
    /* Fill every free slot: the loop ends on `rxFifo` empty (nothing left to deliver), on the ring's
     * last slot (`get_next_slot` returns null), on `closing`, or when the pbufpool has no packet. */
    for (kern_channel_slot_t slot = kern_channel_get_next_slot(ring, nullptr, nullptr);
         slot != nullptr && gSk.rxLen != 0u && !gSk.client.closing;
         slot = kern_channel_get_next_slot(ring, slot, nullptr)) {
        kern_packet_t packet = 0;
        if (kern_pbufpool_alloc_nosleep(pool, 1, &packet) != 0) {
            break;
        }
        kern_buflet_t buflet = kern_packet_get_next_buflet(packet, nullptr);
        UINT32 count = (gSk.rxLen < gSk.client.spec[0]) ? gSk.rxLen : gSk.client.spec[0];
        if (buflet == nullptr || kern_buflet_get_data_address(buflet) == nullptr ||
            count > kern_buflet_get_data_limit(buflet)) {
            kern_pbufpool_free(pool, packet);
            break;
        }
        kern_packet_clear_flow_uuid(packet);
        UINT32 head = gSk.rxHead;
        UINT32 length = gSk.rxLen;
        skFifoGet(gSk.rxFifo, &head, &length,
                  (UINT8 *)kern_buflet_get_data_address(buflet), count);
        if (kern_buflet_set_data_offset(buflet, 0) != 0 ||
            kern_buflet_set_data_length(buflet, count) != 0 ||
            kern_packet_finalize(packet) != 0 ||
            kern_channel_slot_attach_packet(ring, slot, packet) != 0) {
            kern_pbufpool_free(pool, packet);
            break;
        }
        gSk.rxHead = head;
        gSk.rxLen = length;
        daguBtSkStatsRx(&gSk.stats, count);
        prev = slot;
    }
    if (prev != nullptr) {
        kern_channel_advance_slot(ring, prev);
        if (!gSk.client.closing) {
            /* One notify for the whole batch. The token is taken here, under the lock, so a
             * `pre_disconnect` either sees this notify or prevents it from starting. */
            advanced = ring;
            skNotifyBegin();
        }
    }
    lck_mtx_unlock(gSk.lock);

    if (advanced != nullptr) {
        /* Frames are ready, so wake the stack -- once. No `skDrainTx()` here: this is the RX callback,
         * and a TX drain busy-waits on the UART (and may run an IBS wake handshake first). Leaving it
         * here meant every inbound frame paid for an outbound one -- the "slow" half of v82.
         * `skSyncTx()` drains, which is the callback that is allowed to wait for the wire. */
        (void)kern_channel_notify(advanced, 0);
        skNotifyEnd();
    }
    return error;
}

/* ---------------------------------------------------------------------------------------------
 * The provider's lifetime: created from the client's spec, destroyed in the reverse order.
 * ------------------------------------------------------------------------------------------- */
VOID skNexusDestroy(nexus_controller_t ncd, uuid_t provider, uuid_t instance,
                    kern_pbufpool_t pool)
{
    if (!uuid_is_null(instance)) {
        (void)kern_nexus_controller_free_provider_instance(ncd, instance);
    }
    if (pool != nullptr) {
        kern_pbufpool_destroy(pool);
    }
    if (!uuid_is_null(provider)) {
        (void)kern_nexus_controller_deregister_provider(ncd, provider);
    }
    if (ncd != nullptr) {
        kern_nexus_controller_destroy(ncd);
    }
}

/* Build controller + provider + pbufpool + bound instance for `spec`. Every failure unwinds what
 * it already built, so the caller has one thing to check: the return value. */
errno_t skNexusCreate(const UINT32 spec[3], pid_t pid, nexus_controller_t *ncdOut,
                      uuid_t provider, uuid_t instance, kern_pbufpool_t *poolOut)
{
    nexus_controller_t ncd = nullptr;
    nexus_attr_t attr = nullptr;
    kern_pbufpool_t pool = nullptr;
    uuid_t domain;

    uuid_clear(provider);
    uuid_clear(instance);

    errno_t error = kern_nexus_controller_create(&ncd);
    if (error == 0) {
        error = kern_nexus_get_default_domain_provider(NEXUS_TYPE_KERNEL_PIPE, &domain);
    }
    if (error == 0) {
        error = kern_nexus_attr_create(&attr);
    }
    if (error == 0) {
        error = kern_nexus_attr_set(attr, NEXUS_ATTR_SLOT_BUF_SIZE, spec[0]);
    }
    if (error == 0) {
        error = kern_nexus_attr_set(attr, NEXUS_ATTR_TX_SLOTS, spec[1]);
    }
    if (error == 0) {
        error = kern_nexus_attr_set(attr, NEXUS_ATTR_RX_SLOTS, spec[2]);
    }
    if (error == 0) {
        struct kern_nexus_provider_init init = {};
        init.nxpi_version = KERN_NEXUS_DOMAIN_PROVIDER_CURRENT_VERSION;
        init.nxpi_flags = NXPIF_VIRTUAL_DEVICE;
        init.nxpi_pre_connect = skPreConnect;
        init.nxpi_connected = skConnected;
        init.nxpi_pre_disconnect = skPreDisconnect;
        init.nxpi_disconnected = skDisconnected;
        init.nxpi_ring_init = skRingInit;
        init.nxpi_ring_fini = skRingFini;
        init.nxpi_sync_tx = skSyncTx;
        init.nxpi_sync_rx = skSyncRx;
        error = kern_nexus_controller_register_provider(
            ncd, domain, (const uint8_t *)DAGU_BT_SK_CTL_NAME, &init, sizeof(init), attr,
            (uuid_t *)provider);
    }
    if (attr != nullptr) {
        kern_nexus_attr_destroy(attr);
    }
    if (error == 0) {
        struct kern_pbufpool_init poolInit = {};
        poolInit.kbi_version = KERN_PBUFPOOL_CURRENT_VERSION;
        poolInit.kbi_flags = KBIF_VIRTUAL_DEVICE | KBIF_QUANTUM;
        poolInit.kbi_packets = (spec[1] + spec[2]) * 2u;
        poolInit.kbi_bufsize = spec[0];
        poolInit.kbi_max_frags = 1u;
        strlcpy((char *)poolInit.kbi_name, DAGU_BT_SK_KPIPE_NAME, sizeof(poolInit.kbi_name));
        error = kern_pbufpool_create(&poolInit, &pool, nullptr);
    }
    if (error == 0) {
        struct kern_nexus_init nexusInit = {};
        nexusInit.nxi_version = KERN_NEXUS_CURRENT_VERSION;
        nexusInit.nxi_tx_pbufpool = pool;
        error = kern_nexus_controller_alloc_provider_instance(ncd, provider, nullptr, nullptr,
                                                              (uuid_t *)instance, &nexusInit);
    }
    if (error == 0) {
        nexus_port_t port = NEXUS_PORT_KERNEL_PIPE_CLIENT;
        error = kern_nexus_controller_bind_provider_instance(ncd, instance, &port, pid, nullptr,
                                                             nullptr, 0, NEXUS_BIND_PID);
    }
    if (error != 0) {
        skNexusDestroy(ncd, provider, instance, pool);
        uuid_clear(provider);
        uuid_clear(instance);
        return error;
    }
    *ncdOut = ncd;
    *poolOut = pool;
    return 0;
}

/* The handles a teardown has to free, taken under the lock and destroyed outside it. Both the
 * disconnect callback and `dagu_bt_sk_stop()` need exactly this, and two copies of the shuffle is how
 * one of them ends up forgetting to clear a ring pointer.
 *
 * The two ring pointers travel with the handles because the teardown has one more step the reference
 * spells out (`porting.toml:663`: "Controller shutdown and faults clear the UART.SK queues, wake both
 * rings and return the controller error from sync callbacks before data movement"): a ring that is
 * about to be torn down is woken **before** the nexus is destroyed, so a sync callback the stack has
 * blocked is scheduled once more, sees `closing` via skIoStatus() and returns ENOTCONN instead of
 * staying asleep on a ring nothing owns. */
struct SkNexusHandle {
    nexus_controller_t  ncd;
    kern_pbufpool_t     pool;
    uuid_t              provider;
    uuid_t              instance;
    kern_channel_ring_t txRing;
    kern_channel_ring_t rxRing;
    BOOL                present;
};

SkNexusHandle skNexusTakeLocked(VOID)
{
    SkNexusHandle handle;

    handle.present = (gSk.client.nexus || gSk.ncd != nullptr) ? true : false;
    handle.ncd = gSk.ncd;
    handle.pool = gSk.pool;
    uuid_copy(handle.provider, gSk.provider);
    uuid_copy(handle.instance, gSk.instance);
    handle.txRing = gSk.txRing;
    handle.rxRing = gSk.rxRing;

    gSk.ncd = nullptr;
    gSk.pool = nullptr;
    uuid_clear(gSk.provider);
    uuid_clear(gSk.instance);
    gSk.txRing = nullptr;
    gSk.rxRing = nullptr;
    skClearQueuesLocked();
    return handle;
}

/* Wake a teardown's rings and wait out the notifies that are already inside
 * `kern_channel_notify()`. Call with `gSk.lock` released and *before* `skNexusDestroy()` -- the ring
 * pointers in the handle are only valid until the provider instance is freed. */
VOID skWakeNexusRings(const SkNexusHandle &handle)
{
    if (handle.txRing == nullptr && handle.rxRing == nullptr) {
        return;
    }
    skNotifyBegin();
    if (handle.txRing != nullptr) {
        (void)kern_channel_notify(handle.txRing, 0);
    }
    if (handle.rxRing != nullptr && handle.rxRing != handle.txRing) {
        (void)kern_channel_notify(handle.rxRing, 0);
    }
    skNotifyEnd();
    skWaitBusy("teardown");
}

/* ---------------------------------------------------------------------------------------------
 * `kern_ctl`: the five callbacks the stack depends on. The XNU-authored parameter types below
 * (`u_int32_t`, `size_t`, `mbuf_t`, `struct sockaddr_ctl *`) are the declared ABI of
 * `kern_ctl_reg`, not our vocabulary -- the D-019 exception, noted once here.
 * ------------------------------------------------------------------------------------------- */
errno_t skCtlConnect(kern_ctl_ref ref, struct sockaddr_ctl *sac, void **unitinfo)
{
    (void)ref;
    if (sac == nullptr || unitinfo == nullptr) {
        return EINVAL;
    }
    const INT32 pid = proc_pid(current_proc());

    lck_mtx_lock(gSk.lock);
    const BOOL taken = daguBtSkClientConnect(&gSk.client, sac->sc_unit, pid) ? true : false;
    if (taken) {
        daguBtSkStatsCtlConnect(&gSk.stats);
        daguBtSkTermiosDefault(&gSk.termios, DAGU_BT_SK_BAUD_DEFAULT);
        /* A new session starts with empty staging: whatever the previous client's half frame left
         * in either FIFO is not this session's traffic. */
        skClearQueuesLocked();
        *unitinfo = &gSk; /* the reference hands the slot itself back as the unit cookie */
    }
    lck_mtx_unlock(gSk.lock);

    if (!taken) {
        return EBUSY; /* one `bluetoothd`: a second reader would see half the HCI stream */
    }

    /* Re-arm the line for this session. Two things the v81 run needed and did not have:
     *
     *   - `dagu_bt_irq_reset()` drops whatever the *previous* session left in the handler -- a
     *     half-reassembled H4 frame (v81's `rx=8/176` with `tx=18/72` is exactly that reading) and
     *     the storm guard's `masked` latch, which would otherwise refuse every later `ok=1`. It
     *     also returns the IBS state to ASLEEP, so the first command of this session pays the
     *     clean 0xFD -> 0xFC handshake.
     *   - `dagu_bt_irq_arm_rx()` arms the read command again, because `reset()` clears `gArmRx`:
     *     without this the handler would never re-arm and only the first burst would be seen.
     *
     * Order matters and is the reverse of the intuition -- reset first, arm second. The reset does
     * not race the handler in a harmful way: `bluetoothd` has not sent a byte yet (this callback
     * has not returned), so the handler has nothing in flight to tear.
     *
     * A line the storm guard truly masked is not reopened here -- clearing the latch is not the
     * same as unmasking the GIC, and no unmask is exported. `bt.sk stop` + `bt.sk start` re-runs
     * the attach, which does reopen it; that is the documented recovery, and the warn below is the
     * hint that this is the state to check. */
    if (dagu_bt_irq_attached()) {
        dagu_bt_irq_reset();
        if (!dagu_bt_irq_arm_rx()) {
            /* Not fatal: the transport stays registered and the stack's own retry re-connects.
             * What must not happen is a silent `ok=1` for a line that never armed a read. */
            LOG_WARN(TAG_BLUETOOTH, BT_CORE, "sk: ctl connect: RX sequencer not re-armed\n");
        }
    }

    LOG_INFO(TAG_BLUETOOTH, BT_CORE, "sk: ctl connect unit=%u pid=%d\n", (unsigned)sac->sc_unit,
             (int)pid);
    return 0;
}

errno_t skCtlDisconnect(kern_ctl_ref ref, u_int32_t unit, void *unitinfo)
{
    (void)ref, (void)unitinfo;

    lck_mtx_lock(gSk.lock);
    if (!daguBtSkClientOwnedBy(&gSk.client, unit)) {
        lck_mtx_unlock(gSk.lock);
        return 0; /* not ours, or already gone: a disconnect must never fail loudly */
    }
    (void)daguBtSkClientBeginClose(&gSk.client, unit);
    SkNexusHandle handle = skNexusTakeLocked();
    (void)daguBtSkClientDisconnect(&gSk.client, unit);
    lck_mtx_unlock(gSk.lock);

    /* Wake the rings before the nexus goes: this is the teardown the UI's "switch Bluetooth off"
     * lands on, and a sync callback blocked in the stack has to come back (with ENOTCONN, because
     * `closing` is already set) instead of waiting on a ring that is about to be freed. The queues
     * were dropped by skNexusTakeLocked() under the lock. */
    skWakeNexusRings(handle);
    if (handle.present) {
        skNexusDestroy(handle.ncd, handle.provider, handle.instance, handle.pool);
    }
    LOG_INFO(TAG_BLUETOOTH, BT_CORE, "sk: ctl disconnect unit=%u\n", (unsigned)unit);
    return 0;
}

errno_t skCtlSend(kern_ctl_ref ref, u_int32_t unit, void *unitinfo, mbuf_t m, int flags)
{
    (void)ref, (void)unit, (void)unitinfo, (void)flags;
    /* `bluetoothd` writes through the kernel pipe, never through write(2) on the ctl socket. The
     * reference answers the same way, and freeing the mbuf is mandatory on every path. */
    if (m != nullptr) {
        mbuf_freem(m);
    }
    return EOPNOTSUPP;
}

errno_t skCtlSetOpt(kern_ctl_ref ref, u_int32_t unit, void *unitinfo, int opt, void *data,
                    size_t len)
{
    (void)ref, (void)unitinfo;

    const UINT32 option = (UINT32)opt;

    if (daguBtSkOptIsSetChannelSpec(option)) {
        lck_mtx_lock(gSk.lock);
        const UINT32 result = daguBtSkClientSetSpec(&gSk.client, unit, (const UINT32 *)data,
                                                    (UINTN)len);
        const UINT32 spec[3] = {gSk.client.spec[0], gSk.client.spec[1], gSk.client.spec[2]};
        const INT32 pid = gSk.client.pid;
        lck_mtx_unlock(gSk.lock);

        switch (result) {
        case DAGU_BT_SK_SPEC_ALREADY:
            return 0; /* a nexus exists: the reference answers 0 here (`:453`) */
        case DAGU_BT_SK_SPEC_NOT_CONNECTED:
            return ENXIO;
        case DAGU_BT_SK_SPEC_BUSY:
            return EBUSY;
        case DAGU_BT_SK_SPEC_INVALID:
            return EINVAL;
        case DAGU_BT_SK_SPEC_OK:
        default:
            break;
        }

        nexus_controller_t ncd = nullptr;
        kern_pbufpool_t pool = nullptr;
        uuid_t provider;
        uuid_t instance;
        const errno_t error = skNexusCreate(spec, pid, &ncd, provider, instance, &pool);

        lck_mtx_lock(gSk.lock);
        const BOOL stillOurs = daguBtSkClientNexusBuilt(&gSk.client, unit, error == 0) ? true : false;
        if (stillOurs && error == 0) {
            gSk.ncd = ncd;
            gSk.pool = pool;
            uuid_copy(gSk.provider, provider);
            uuid_copy(gSk.instance, instance);
        } else if (error == 0) {
            /* The slot changed hands while the nexus was being built: tear it down here, because
             * nobody else holds its handles. */
            gSk.ncd = nullptr;
            gSk.pool = nullptr;
        }
        lck_mtx_unlock(gSk.lock);

        if (error == 0 && !stillOurs) {
            skNexusDestroy(ncd, provider, instance, pool);
        }
        LOG_INFO(TAG_BLUETOOTH, BT_CORE, "sk: spec buf=%u slots=%u/%u pid=%d error=%d\n",
                 (unsigned)spec[0], (unsigned)spec[1], (unsigned)spec[2], (int)pid, (int)error);
        return error == 0 ? 0 : ENXIO;
    }

    if (option == DAGU_BT_SK_OPT_SET_TERMIOS) {
        if (len != DAGU_BT_SK_TERMIOS_BYTES || data == nullptr) {
            return EINVAL;
        }
        const DaguBtSkTermios *termios = (const DaguBtSkTermios *)data;
        if (!daguBtSkTermiosAccepted(termios, DAGU_BT_SK_BAUD_DEFAULT)) {
            /* 8N1 with RTS/CTS at exactly 3.2 Mbit/s is the only line the SE6 link survives; a
             * "close enough" termios is a FIFO overrun that reads as corrupt HCI. */
            return EINVAL;
        }
        lck_mtx_lock(gSk.lock);
        gSk.termios = *termios;
        lck_mtx_unlock(gSk.lock);
        return 0;
    }

    return ENOPROTOOPT;
}

errno_t skCtlGetOpt(kern_ctl_ref ref, u_int32_t unit, void *unitinfo, int opt, void *data,
                    size_t *len)
{
    (void)ref, (void)unit, (void)unitinfo;
    if (data == nullptr || len == nullptr) {
        return EINVAL;
    }
    const UINT32 option = (UINT32)opt;
    errno_t error = 0;

    lck_mtx_lock(gSk.lock);
    if (option == DAGU_BT_SK_OPT_GET_CHANNEL_SPEC) {
        if (*len < DAGU_BT_SK_SPEC_BYTES) {
            error = EINVAL;
        } else {
            memcpy(data, gSk.client.spec, DAGU_BT_SK_SPEC_BYTES);
            *len = DAGU_BT_SK_SPEC_BYTES;
        }
    } else if (option == DAGU_BT_SK_OPT_GET_NEXUS_UUID) {
        if (*len < DAGU_BT_SK_UUID_BYTES) {
            error = EINVAL;
        } else if (!gSk.client.nexus) {
            error = ENXIO;
        } else {
            memcpy(data, gSk.instance, DAGU_BT_SK_UUID_BYTES);
            *len = DAGU_BT_SK_UUID_BYTES;
        }
    } else if (option == DAGU_BT_SK_OPT_GET_TERMIOS) {
        if (*len < DAGU_BT_SK_TERMIOS_BYTES) {
            error = EINVAL;
        } else {
            memcpy(data, &gSk.termios, DAGU_BT_SK_TERMIOS_BYTES);
            *len = DAGU_BT_SK_TERMIOS_BYTES;
        }
    } else {
        error = ENOPROTOOPT;
    }
    lck_mtx_unlock(gSk.lock);
    return error;
}

BOOL skCtlRegister(VOID)
{
    if (gSk.ctlUp) {
        return true;
    }
    struct kern_ctl_reg reg;
    memset(&reg, 0, sizeof(reg));
    reg.ctl_flags = CTL_FLAG_REG_SOCK_STREAM;
    reg.ctl_connect = skCtlConnect;
    reg.ctl_disconnect = skCtlDisconnect;
    reg.ctl_send = skCtlSend;
    reg.ctl_setopt = skCtlSetOpt;
    reg.ctl_getopt = skCtlGetOpt;
    strlcpy(reg.ctl_name, DAGU_BT_SK_CTL_NAME, sizeof(reg.ctl_name));

    const errno_t error = ctl_register(&reg, &gSk.ctl);
    if (error != 0) {
        LOG_ERROR(TAG_BLUETOOTH, BT_CORE, "sk: ctl_register %s error=%d\n", DAGU_BT_SK_CTL_NAME,
                  (int)error);
        return false;
    }
    gSk.ctlUp = true;
    LOG_INFO(TAG_BLUETOOTH, BT_CORE, "sk: ctl %s registered\n", DAGU_BT_SK_CTL_NAME);
    return true;
}

VOID skCtlDeregister(VOID)
{
    if (!gSk.ctlUp || gSk.ctl == nullptr) {
        return;
    }
    const errno_t error = ctl_deregister(gSk.ctl);
    if (error != 0) {
        LOG_WARN(TAG_BLUETOOTH, BT_CORE, "sk: ctl_deregister error=%d\n", (int)error);
    }
    gSk.ctl = nullptr;
    gSk.ctlUp = false;
}

/* ---------------------------------------------------------------------------------------------
 * The three sysctls `BlueTool` finds by name. Registered from a function (never a file-scope
 * `SYSCTL_PROC`) because the archive is force-loaded: a linker-set oid would be laid down by the
 * static initializer this package must not have.
 * ------------------------------------------------------------------------------------------- */
int skBootSysctl(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
    (void)oidp, (void)arg1, (void)arg2;
    INT32 value = DAGU_BT_SK_BOOT_PENDING;
    if (skLockReady()) {
        lck_mtx_lock(gSk.lock);
        value = gSk.boot;
        lck_mtx_unlock(gSk.lock);
    }
    /* -1 while the bring-up is pending, 0 when the controller answers, an errno otherwise: the
     * three classes `bluetoothd` retries on, exactly as `bt_sk_io_status()` reports them. */
    return SYSCTL_OUT(req, &value, sizeof(value));
}

int skFirmwareSysctl(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
    (void)oidp, (void)arg1, (void)arg2;
    CHAR8 label[DAGU_BT_SK_FIRMWARE_MAX];
    for (UINT32 i = 0u; i < sizeof(label); i++) {
        label[i] = '\0';
    }
    if (skLockReady()) {
        lck_mtx_lock(gSk.lock);
        for (UINT32 i = 0u; i + 1u < DAGU_BT_SK_FIRMWARE_MAX; i++) {
            label[i] = gSk.firmware[i];
        }
        lck_mtx_unlock(gSk.lock);
    }
    return SYSCTL_OUT(req, label, strlen(label) + 1u);
}

int skPowerOnSysctl(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
    (void)oidp, (void)arg1, (void)arg2;
    INT32 result = 0;

    if (req->newptr != 0) {
        return EPERM; /* power-on is a request, not a knob */
    }
    if (req->oldptr == 0) {
        return SYSCTL_OUT(req, &result, sizeof(result));
    }
    if (!skLockReady()) {
        return ENXIO;
    }

    lck_mtx_lock(gSk.lock);
    const UINT32 state = gSk.state;
    const INT32 boot = gSk.boot;
    lck_mtx_unlock(gSk.lock);
    if (state == DAGU_BT_SK_STATE_RUNNING) {
        /* Already powered and running (e.g. dagu-bt-sk=1 brought it up before BlueTool ran):
         * report the cached boot status (0 = ok) so BlueTool's RunBuiltinScript("boot") succeeds
         * instead of spinning forever on EBUSY. */
        result = boot;
        return SYSCTL_OUT(req, &result, sizeof(result));
    }
    if (state != DAGU_BT_SK_STATE_IDLE) {
        /* A start/stop transition is genuinely in flight (`:585`). */
        return EBUSY;
    }

    /* Synchronous on purpose: the caller is `BlueTool`, which expects to block for the whole
     * bring-up (the reference waits 30 s on a wakeup). No extra thread, no second state. */
    dagu_bt_sk_start();

    lck_mtx_lock(gSk.lock);
    result = gSk.boot;
    lck_mtx_unlock(gSk.lock);
    return SYSCTL_OUT(req, &result, sizeof(result));
}

VOID skSysctlRegister(VOID)
{
    if (gSk.sysctlUp) {
        return;
    }
    memset(gOid, 0, sizeof(gOid));

    gOid[0].oid_parent = &sysctl__kern_children;
    gOid[0].oid_number = OID_AUTO;
    /* CTLFLAG_OID2 is not decoration: kern_newsysctl.c:263-285 panics unless the flag is set
     * *and* `oid_version` equals SYSCTL_OID_VERSION (1). CTLFLAG_PERMANENT must not be added --
     * it says the oid is linker-set, which would undo the dynamic registration this file exists for. */
    gOid[0].oid_kind = (int)(CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2);
    gOid[0].oid_version = SYSCTL_OID_VERSION;
    gOid[0].oid_name = DAGU_BT_SK_SYSCTL_BOOT_LEAF;
    gOid[0].oid_handler = skBootSysctl;
    gOid[0].oid_fmt = "I";
    gOid[0].oid_descr = "QCA6390 kernel bring-up result";

    gOid[1].oid_parent = &sysctl__kern_children;
    gOid[1].oid_number = OID_AUTO;
    gOid[1].oid_kind = (int)(CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2);
    gOid[1].oid_version = SYSCTL_OID_VERSION;
    gOid[1].oid_name = DAGU_BT_SK_SYSCTL_FIRMWARE_LEAF;
    gOid[1].oid_handler = skFirmwareSysctl;
    gOid[1].oid_fmt = "A";
    gOid[1].oid_descr = "QCA6390 firmware build label";

    gOid[2].oid_parent = &sysctl__kern_children;
    gOid[2].oid_number = OID_AUTO;
    gOid[2].oid_kind = (int)(CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2);
    gOid[2].oid_version = SYSCTL_OID_VERSION;
    gOid[2].oid_name = DAGU_BT_SK_SYSCTL_POWER_ON_LEAF;
    gOid[2].oid_handler = skPowerOnSysctl;
    gOid[2].oid_fmt = "I";
    gOid[2].oid_descr = "QCA6390 startup request";

    for (UINT32 i = 0u; i < 3u; i++) {
        /* This XNU's sysctl_register_oid() returns void (bsd/sys/sysctl.h:300), so there is no
         * error to branch on: registering is the only outcome the API can report. */
        sysctl_register_oid(&gOid[i]);
        LOG_INFO(TAG_BLUETOOTH, BT_CORE, "sk: sysctl %s.%s registered\n", DAGU_BT_SK_SYSCTL_NODE,
                 gOid[i].oid_name);
    }
    gSk.sysctlUp = true;
}

} // namespace

/* ---------------------------------------------------------------------------------------------
 * Exports (DaguBtSkCore.h §11).
 * ------------------------------------------------------------------------------------------- */
BOOL dagu_bt_sk_init(VOID)
{
    UINT32 enable = 0u;
    if (!PE_parse_boot_argn(DAGU_BT_SK_BOOTARG, &enable, sizeof(enable)) ||
        enable != 1u) {
        /* `dagu-bt-sk=0` (the default): no lock, no oid, no ctl, no rail. Phase B's `bt.phaseb`
         * and `bt.sk start` remain the only paths, which is C-1's documented rollback. */
        return false;
    }

    skLogBits();
    LOG_INFO(TAG_BLUETOOTH, BT_CORE, "sk: init (%s=1)\n", DAGU_BT_SK_BOOTARG);
    /* Before the power sequence, and therefore before `launchd` ever spawns `bluetoothd`: the
     * settings UI decides whether to show a controller from the three facts this publishes, and
     * v78 proved that a RUNNING transport with no identity shows no Bluetooth at all. The power
     * sequence is the slow half (probe + firmware + 3.2 Mbit/s); the identity is a few DT writes
     * and one service registration, so it goes first. */
    skPublishIdentity();
    dagu_bt_sk_start();
    return (gSk.state == DAGU_BT_SK_STATE_RUNNING) ? true : false;
}

VOID dagu_bt_sk_start(VOID)
{
    skLogBits();
    /* Idempotent fallback (DaguBtSkCore.h §9.1): the boot init already published it, and a
     * `bt.sk start` from the console -- the `dagu-bt-sk=0` boot, where init returned early -- is
     * the case this covers. It runs before the lock is taken so the boot path publishes without
     * depending on the mutex having been allocated yet; the probe caches, so the second call is
     * one branch. */
    skPublishIdentity();
    if (!skEnsureLock()) {
        LOG_ERROR(TAG_BLUETOOTH, BT_CORE, "sk: no lock; the transport stays off\n");
        return;
    }

    lck_mtx_lock(gSk.lock);
    UINT32 state = gSk.state;
    if (state == DAGU_BT_SK_STATE_RUNNING) {
        lck_mtx_unlock(gSk.lock);
        LOG_INFO(TAG_BLUETOOTH, BT_CORE, "sk: already running\n");
        return;
    }
    if (!daguBtSkTransit(&state, DAGU_BT_SK_EVENT_POWER_REQ)) {
        const CHAR8 *name = daguBtSkStateName(state);
        lck_mtx_unlock(gSk.lock);
        LOG_WARN(TAG_BLUETOOTH, BT_CORE, "sk: power request refused in state %s\n", name);
        return;
    }
    gSk.state = state; /* POWERING */
    gSk.boot = DAGU_BT_SK_BOOT_PENDING;
    const UINT32 token = ++gSk.powerToken;
    lck_mtx_unlock(gSk.lock);

    LOG_INFO(TAG_BLUETOOTH, BT_CORE, "sk: powering (probe + firmware + 3.2 Mbit/s + SPI 607)\n");

    CHAR8 firmware[DAGU_BT_SK_FIRMWARE_MAX];
    for (UINT32 i = 0u; i < sizeof(firmware); i++) {
        firmware[i] = '\0';
    }
    INT32 error = 0;
    const BOOL powered = dagu_bt_sk_backend_power(true, firmware, sizeof(firmware), &error);

    /* A `bt.sk stop` (or a detach) that landed while the backend was running has bumped the
     * token: publishing RUNNING for a cancelled sequence would leave a ctl nobody asked for. */
    lck_mtx_lock(gSk.lock);
    const BOOL cancelled = (gSk.powerToken != token) ? true : false;
    lck_mtx_unlock(gSk.lock);

    /* The sysctls and the ctl are registered before the state becomes RUNNING, so a `BlueTool`
     * that read `kern.qbt_boot == 0` cannot then fail to find the ctl by name. */
    BOOL ctlOk = false;
    if (powered && !cancelled) {
        skSysctlRegister();
        ctlOk = skCtlRegister();
    }

    /* The RX pump is part of the bring-up gate, not a follow-up: a ctl that accepts a client and
     * then delivers nothing is exactly the v81 silence, so a transport whose pump cannot start is
     * a failed transport and is unwound with the rest. */
    const BOOL pumpOk = (powered && ctlOk && !cancelled) ? skRxPumpStart() : false;

    lck_mtx_lock(gSk.lock);
    for (UINT32 i = 0u; i < sizeof(gSk.firmware); i++) {
        gSk.firmware[i] = '\0';
    }
    for (UINT32 i = 0u; i + 1u < DAGU_BT_SK_FIRMWARE_MAX && firmware[i] != '\0'; i++) {
        gSk.firmware[i] = firmware[i];
    }
    state = gSk.state;
    daguBtSkStatsPowerOp(&gSk.stats);
    if (powered && ctlOk && pumpOk && !cancelled) {
        gSk.baud = DAGU_BT_SK_BAUD_DEFAULT;
        daguBtSkTermiosDefault(&gSk.termios, DAGU_BT_SK_BAUD_DEFAULT);
        gSk.boot = DAGU_BT_SK_BOOT_READY;
        if (!daguBtSkTransit(&state, DAGU_BT_SK_EVENT_POWER_OK)) {
            state = DAGU_BT_SK_STATE_IDLE; /* cannot happen: POWERING + POWER_OK is legal */
        }
    } else {
        const INT32 failure = (error != 0) ? error : ENODEV;
        gSk.boot = failure;
        (void)daguBtSkTransit(&state, DAGU_BT_SK_EVENT_POWER_FAIL);
    }
    gSk.state = state;
    const UINT32 finalState = gSk.state;
    const INT32 finalBoot = gSk.boot;
    lck_mtx_unlock(gSk.lock);

    if (!powered || !ctlOk || !pumpOk || cancelled) {
        /* Leave the hardware where Phase A/B would have left it: line detached, sequencer
         * stopped, no ctl left behind. Every step is idempotent, so this runs on all three
         * failure kinds without a second branch. */
        skRxPumpStop();
        skCtlDeregister();
        dagu_bt_sk_backend_stop();
        LOG_ERROR(TAG_BLUETOOTH, BT_CORE,
                  "sk: bring-up failed boot=%d ctl=%u pump=%u state=%s\n", (int)finalBoot,
                  (unsigned)(ctlOk ? 1u : 0u), (unsigned)(pumpOk ? 1u : 0u),
                  daguBtSkStateName(finalState));
        return;
    }
    LOG_INFO(TAG_BLUETOOTH, BT_CORE, "sk: running boot=0 baud=%u fw=%s\n",
             (unsigned)gSk.baud, gSk.firmware);
}

VOID dagu_bt_sk_stop(VOID)
{
    if (!skLockReady()) {
        return; /* never started: nothing to unwind */
    }

    lck_mtx_lock(gSk.lock);
    UINT32 state = gSk.state;
    if (state == DAGU_BT_SK_STATE_IDLE) {
        lck_mtx_unlock(gSk.lock);
        return;
    }
    if (!daguBtSkTransit(&state, DAGU_BT_SK_EVENT_STOP_REQ)) {
        const CHAR8 *name = daguBtSkStateName(state);
        lck_mtx_unlock(gSk.lock);
        LOG_WARN(TAG_BLUETOOTH, BT_CORE, "sk: stop refused in state %s\n", name);
        return;
    }
    gSk.state = state; /* STOPPING */
    gSk.powerToken++;  /* a bring-up still in flight must not publish RUNNING after this */
    lck_mtx_unlock(gSk.lock);

    /* Order matters: no new client, then the nexus, then the line. A client that arrives after the
     * ctl is gone gets the stack's own "controller absent", not a half-torn transport. */
    skCtlDeregister();

    lck_mtx_lock(gSk.lock);
    SkNexusHandle handle = skNexusTakeLocked();
    daguBtSkClientReset(&gSk.client);
    lck_mtx_unlock(gSk.lock);
    /* The console `bt.sk stop` path takes the same teardown steps as a client disconnect: drop the
     * staging (done under the lock) and wake both rings before the nexus is freed. */
    skWakeNexusRings(handle);
    if (handle.present) {
        skNexusDestroy(handle.ncd, handle.provider, handle.instance, handle.pool);
    }
    /* The pump goes before the line does: a pump left blocking on a detached engine would find
     * `dagu_bt_irq_wait_frame()` returning false immediately and spin until the stop flag, and the
     * rings it notifies are already gone. */
    skRxPumpStop();
    dagu_bt_sk_backend_stop();

    lck_mtx_lock(gSk.lock);
    state = gSk.state;
    gSk.boot = ENETDOWN; /* idle is "down", not "pending": a reader must not wait on it */
    (void)daguBtSkTransit(&state, DAGU_BT_SK_EVENT_STOP_DONE);
    gSk.state = state;
    lck_mtx_unlock(gSk.lock);

    LOG_INFO(TAG_BLUETOOTH, BT_CORE, "sk: stopped\n");
}

VOID dagu_bt_sk_snapshot(DaguBtSkSnapshot *out)
{
    if (out == nullptr) {
        return;
    }
    /* Defaults first: a snapshot taken before any start (the `dagu-bt-sk=0` boot, which is the
     * default) must still print a coherent line. */
    daguBtSkSnapshotRead(out, DAGU_BT_SK_STATE_IDLE, DAGU_BT_SK_BAUD_DEFAULT,
                         DAGU_BT_SK_BOOT_PENDING, gSk.firmware, nullptr, nullptr);
    /* The ISR ring's two counters are read straight from DaguBtIrqTransport: they are not part of
     * the transport's state machine, and they are the one pair that separates "the stack asked and
     * the controller never answered" from "the answer never left the ISR". Read before the early
     * return, so a `bt.sk` on a not-yet-started transport still reports the live line. */
    DaguBtIrqSnapshot irq;
    dagu_bt_irq_snapshot(&irq);
    out->irqDrops = irq.rx_drops;
    out->irqMasked = irq.masked;
    if (!skLockReady()) {
        return;
    }

    /* Copy the block under the lock, format it outside: no reader ever holds a mutex while the
     * console writes a line, and no writer formats while holding one. */
    CHAR8 firmware[DAGU_BT_SK_FIRMWARE_MAX];
    DaguBtSkClient client;
    DaguBtSkStats stats;
    UINT32 state;
    UINT32 baud;
    INT32 boot;
    BOOL identityPublished;
    UINT8 localMac[DAGU_BT_SK_MAC_BYTES];

    lck_mtx_lock(gSk.lock);
    state = gSk.state;
    baud = (gSk.baud != 0u) ? gSk.baud : DAGU_BT_SK_BAUD_DEFAULT;
    boot = gSk.boot;
    client = gSk.client;
    stats = gSk.stats;
    identityPublished = gSk.identityPublished;
    for (UINT32 i = 0u; i < DAGU_BT_SK_MAC_BYTES; i++) {
        localMac[i] = gSk.localMac[i];
    }
    for (UINT32 i = 0u; i < sizeof(firmware); i++) {
        firmware[i] = gSk.firmware[i];
    }
    lck_mtx_unlock(gSk.lock);

    daguBtSkSnapshotRead(out, state, baud, boot, firmware, &client, &stats);
    /* Out-of-band rather than a `daguBtSkSnapshotRead()` argument: the identity and the IRQ
     * counters are not part of the transport's state machine, so they stay plain assignments here
     * and the pure helper's signature (and every caller pinned by the host test) stays as it was.
     * They have to be assigned *after* the second read: `daguBtSkSnapshotRead()` zeroes the block
     * it fills, which is what the early-return path above relies on. */
    out->identityPublished = identityPublished;
    for (UINT32 i = 0u; i < DAGU_BT_SK_MAC_BYTES; i++) {
        out->localMac[i] = localMac[i];
    }
    out->irqDrops = irq.rx_drops;
    out->irqMasked = irq.masked;
}

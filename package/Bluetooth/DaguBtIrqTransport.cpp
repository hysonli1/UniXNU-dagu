/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* M5 Bluetooth Phase C-1: SE6's GIC SPI 607 as a real interrupt, with the HCI frames reassembled
 * in the handler.
 *
 * This is the kernel half of DaguBtTransportCore.h: it owns the register-level interrupt
 * lifecycle (attach / enable / drain / acknowledge / re-arm / detach), the RX FIFO -> H4 parser ->
 * SPSC ring path, and the one blocking primitive `bt.irqtest` uses to prove that a reply arrived
 * *because the line fired*. Everything it can decide without hardware -- the INTID arithmetic,
 * the parser, the ring, the counters, the pass predicate -- lives in the pure header and is
 * driven by package/Bluetooth/tests/ on the host.
 *
 * Wiring follows `package/Adreno650/irq/A650Irq.cpp` (GPU M6, `v56b`, proven on this board) and
 * the six-step order of `_work/modules/bluetooth/phase-c-design.md` §5.1, which is not
 * interchangeable:
 *
 *   1. fill the ISR context (window pointer, `active = 0`) -- before anything can deliver;
 *   2. clear the stale M_IRQ / S_IRQ bits and close GENI's top-level gate (`SE_IRQ_EN = 0`);
 *   3. `active = 1` with a release store;
 *   4. `armcpu_spi_attach(639, edge = false, ...)`; a non-zero return is `irq-unavailable`, never a
 *      silent fallback to polling (the C-1 acceptance would then be measuring nothing);
 *   5. route the two GENI blocks (`SE_IRQ_EN` bits 2/3 -- a routing bitmap, *not* status bits),
 *      open the three sources (`M_IRQ_EN`, `S_IRQ_EN`) and set the coalescing RX watermark;
 *   6. in the ISR: read both status words, ack *before* decoding, drain the FIFO, re-arm the read
 *      command, then `thread_wakeup`.
 *
 * Why step 3 precedes step 4 (the GPU M6 red line): `armcpu_spi_attach()` unmasks the line in
 * ISENABLER before it returns, and the GENI status word may already hold a stale bit from the
 * polling path. A handler that entered with `active == 0` would return without acknowledging a
 * level-high source -- an immediate storm. With the GENI top-level gate still closed (step 2) and
 * `active` already 1 (step 3), the only possible early entry is one that acks.
 *
 * The handler itself obeys the primary-interrupt-context rules: no allocation, no logging, no
 * lock, no IOKit call. It reads MMIO, asks the pure parser what to do, bumps counters and
 * broadcasts. Two threads block on it in `thread_block()` slices the wakeup cuts short:
 * `bt.irqtest` (DaguBtProbe.cpp, 2 ms slices) and the Skywalk RX pump (DaguBtSkywalk.cpp, 2 ms
 * slices) that keeps the kern_ctl mouth fed while `bluetoothd` waits for a Command Complete.
 *
 * The one lock in this file is `gTxLock` (see below): it serializes the two thread-context writers
 * -- `dagu_bt_irq_send()` from the Skywalk drain and the WAKE_ACK the pump pays from inside
 * `dagu_bt_irq_wait_frame()`. The handler never takes it.
 */
#include "DaguBtTransportCore.h"

#include "DaguBtCore.h" /* GENI register offsets, GENI bit definitions (static_asserted below),
                         * and daguBtStartReadWord() for the read-command re-arm. */
#include "DebugUtil/DebugUtil.h"

#include <IOKit/IOReturn.h>  /* IOReturn / kIOReturn* (armcpu_spi_*'s return codes) */
#include <kern/sched_prim.h> /* thread_wakeup / assert_wait_timeout / thread_block / clear_wait */
#include <kern/thread.h>     /* event_t / thread_t / THREAD_* */
/* lck_mtx: the one TX writer lock below. The engine takes it only from thread context (the Skywalk
 * drain and the RX pump); the ISR never sends, so no spinlock is needed. */
#include <kern/locks.h>      /* lck_grp_t / lck_mtx_t */

/* XNU services whose declared type is XNU's own; the extern "C" spelling is the ABI exception
 * D-019 allows for kernel exports (same shape as DaguBtProbe.cpp). */
extern "C" {
VOID IODelay(UINT32 microseconds);
UINT64 mach_absolute_time(VOID);
VOID absolutetime_to_nanoseconds(UINT64 abstime, UINT64 *result);
}

/* armcpu's SPI wiring (tree/drivers/ArmCpu/ArmCpu.cpp:1319-1327). weak_import so a kernel built
 * without the helper resolves these to 0 and the attach is refused instead of panicking; the
 * signature is ArmCpu.cpp's own (`uint32_t`/`bool`/`void`, not UINT32/BOOL), because it is an
 * extern "C" XNU ABI. `edge = false` = level-high, which is what the QUPv3 GENI line is. */
extern "C" IOReturn armcpu_spi_attach(uint32_t intid, bool edge, void (*handler)(void *),
                                      void *context, uint32_t *readback, uint64_t *router)
    __attribute__((weak_import));
extern "C" IOReturn armcpu_spi_mask(uint32_t intid, bool masked) __attribute__((weak_import));

/* The pure header keeps its own copies of the three interrupt bits so it can stay types.h-only;
 * these assertions make a divergence from the register definitions a compile error instead of two
 * opinions about the same silicon. Same for the SPI -> INTID arithmetic. */
static_assert(DAGU_BT_IRQ_M_CMD_DONE == (UINT32)DAGU_BT_M_CMD_DONE,
              "M_CMD_DONE must be GENI_M_IRQ_STATUS bit 0");
static_assert(DAGU_BT_IRQ_S_RX_FIFO_WATERMARK == (UINT32)DAGU_BT_S_RX_FIFO_WATERMARK,
              "S_RX_FIFO_WATERMARK must be GENI_S_IRQ_STATUS bit 26");
static_assert(DAGU_BT_IRQ_S_RX_FIFO_LAST == (UINT32)DAGU_BT_S_RX_FIFO_LAST,
              "S_RX_FIFO_LAST must be GENI_S_IRQ_STATUS bit 27");
static_assert(DAGU_BT_IRQ_M_ERRORS == (UINT32)(DAGU_BT_M_CMD_OVERRUN | DAGU_BT_M_ILLEGAL_CMD |
                                               DAGU_BT_M_CMD_FAILURE | DAGU_BT_M_CMD_CANCEL |
                                               DAGU_BT_M_CMD_ABORT),
              "the ISR's error mask must be the GENI_M_IRQ_STATUS error bits");
static_assert(DAGU_BT_SE6_INTID == DAGU_BT_SPI_INTID(DAGU_BT_SE6_SPI),
              "INTID 639 is SPI 607 on a GIC that numbers SPIs from 32");
/* SE_IRQ_EN is the *routing* bitmap (M block = bit 2, S block = bit 3), not the status-bit set.
 * The two assertions below are the guard against the conflation that would route bit 26/27 --
 * i.e. leave the line unrouted -- and then blame the GIC for never firing. */
static_assert(DAGU_BT_IRQ_SE_ENABLE == (UINT32)(BIT(2) | BIT(3)),
              "SE_IRQ_EN routes the primary (bit 2) and secondary (bit 3) blocks");
static_assert((DAGU_BT_IRQ_SE_ENABLE & (DAGU_BT_IRQ_M_ENABLE | DAGU_BT_IRQ_S_ENABLE)) == 0u,
              "the routing word and the per-block source masks are different registers");

namespace {

/* A level source that keeps reporting the same status with no byte behind it is a storm: something
 * raised the line and nothing we do clears it. 100000 entries (the GPU M6 figure, measured on this
 * same board) is far beyond any legitimate answer and still short enough that a boot does not sit
 * in the handler. On tripping, close the GENI gate and mask the GIC line -- the waiter then fails
 * on its own timeout and `bt.status` says `masked=1` instead of the console hanging. */
constexpr UINT32 kIrqStormRepeat = 100000u;

/* How long `dagu_bt_irq_arm_rx()` waits for S_GENI_CMD_ACTIVE after writing S_CMD0 (1 us per try).
 * The bit is not visible the same bus cycle the command word lands, and the polled path never
 * gates on it (it only records it), so a zero here must not be read as "the arm failed" -- a
 * working link would be torn down by its own read-back. */
constexpr UINT32 kArmTries = 200u;

/* The engine's whole state, static for the life of the kernel for the reason A650IrqShared.h
 * spells out: armcpu's SPI registry has no detach, so a registered handler outlives everything
 * its owner might free. Nothing here is heap and nothing here is a C++ object with a constructor
 * -- the archive is force-loaded and a static initializer would run before this memory exists. */

/* 1 = the handler may touch `gPort.se6`; 0 after detach or after the storm guard fired. */
volatile UINT32 gActive;
/* 1 = armcpu accepted INTID 639 and the GENI sources are open. */
volatile UINT32 gAttached;
/* 1 = the ISR may re-arm the secondary sequencer's read command after RX_FIFO_LAST. Cleared
 * before the probe's cancel/abort so the handler cannot race it back on. */
volatile UINT32 gArmRx;
/* The event token: the *address* is what assert_wait_timeout() and thread_wakeup() share. */
volatile UINT32 gWakeToken;

DaguBtIrqPort gPort;
DaguBtIrqStats gStats;
DaguBtH4Parser gParser;
DaguBtRing gRing;
UINT8 gRingBytes[DAGU_BT_IRQ_RING_BYTES];
DaguBtIrqAttachInfo gInfo;

/* One TX writer at a time. Two threads reach `gPort.send`: the Skywalk `sync_tx` drain (through
 * dagu_bt_irq_send()) and the RX pump, which pays a pending IBS WAKE_ACK from
 * dagu_bt_irq_wait_frame() -> dagu_bt_irq_service_ibs(). The probe's writer programs and polls the
 * GENI TX sequencer, so two of them interleaved would put half of each frame on the wire and the
 * controller would see one corrupt HCI command. The ISR never sends (noteIbs() only latches the
 * debt), so a mutex -- not a spinlock -- is the right shape. dagu_bt_irq_attach() allocates it.
 *
 * A null lock is the pre-attach case only: no TX path exists before the line is up, because the
 * Skywalk ctl is registered after the backend returns. */
lck_grp_t *gTxGrp;
lck_mtx_t *gTxLock;

/* Storm bookkeeping: the last status pair and how many times it repeated with no byte drained. */
volatile UINT32 gLastM;
volatile UINT32 gLastS;
volatile UINT32 gRepeat;

/* QCA IBS state, shared between the handler and the thread that answers it (see
 * DaguBtTransportCore.h §3 and dagu_bt_irq_service_ibs()).
 *   1 = a 0xFD WAKE_IND is owed a 0xFC; the handler sets it, the thread clears it *before* the
 *       write so a WAKE_IND that lands during the write is not lost (it sets it again);
 *   1 = the controller's last IBS word was 0xFE SLEEP_IND, so the next frame needs a 0xFD first.
 *
 * gIbsAsleep is *advisory*, never a lock: it is set by the handler on 0xFE (and once at attach) and
 * cleared on 0xFD/0xFC -- and also cleared by wakeAsleepControllerLocked() when its bounded
 * handshake times out. That last writer is deliberate ("sent, treat it as awake"): a controller
 * that never answers 0xFC must cost one handshake, not one handshake per frame. */
volatile UINT32 gIbsAckPending;
volatile UINT32 gIbsAsleep;

UINT64 nowNs(VOID)
{
    UINT64 ns = 0u;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns;
}

/* MMIO accessors over the mapped SE6 window. `gPort.se6` is a kIOMapInhibitCache mapping, so the
 * dsb after every write is the device-ordering barrier the probe's rd()/wr() pair also uses. */
inline UINT32 readReg(UINT32 reg)
{
    volatile UINT32 *const se6 = gPort.se6;
    return (se6 == nullptr) ? 0xffffffffu : se6[reg / 4u];
}

inline VOID writeReg(UINT32 reg, UINT32 value)
{
    volatile UINT32 *const se6 = gPort.se6;
    if (se6 == nullptr) {
        return;
    }
    se6[reg / 4u] = value;
    __asm__ volatile("dsb sy" ::: "memory");
}

/* Tell the waiter that something happened. A broadcast is right here: the only waiter is the
 * console command that is inside `dagu_bt_irq_wait_frame()`, and a lost wakeup costs one 2 ms
 * slice, not correctness -- the frame stays in the ring either way. */
inline VOID wakeWaiter(VOID)
{
    daguBtIrqStatsBump(&gStats.wakes, 1u);
    thread_wakeup((event_t)(UINTPTR)&gWakeToken);
}

/* QCA IBS, handler half. The three control codes are classified by the pure half
 * (daguBtH4IntakeKind) and what is left here is bookkeeping: count the code and latch what the
 * thread has to do about it. Nothing in this function touches the TX path -- the probe's writer
 * busy-waits on FIFO status and logs its failures, neither of which belongs in primary interrupt
 * context before the EOI. A WAKE_IND therefore only sets `gIbsAckPending`; the waiting thread pays
 * it in dagu_bt_irq_service_ibs(). */
inline VOID noteIbs(UINT32 intake)
{
    switch (intake) {
    case (UINT32)DAGU_BT_H4_INTAKE_IBS_WAKE:
        daguBtIrqStatsBump(&gStats.ibs_wake, 1u);
        __atomic_store_n(&gIbsAsleep, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&gIbsAckPending, 1u, __ATOMIC_RELEASE);
        break;
    case (UINT32)DAGU_BT_H4_INTAKE_IBS_SLEEP:
        daguBtIrqStatsBump(&gStats.ibs_sleep, 1u);
        __atomic_store_n(&gIbsAsleep, 1u, __ATOMIC_RELEASE);
        break;
    case (UINT32)DAGU_BT_H4_INTAKE_IBS_ACK:
        daguBtIrqStatsBump(&gStats.ibs_ack_rx, 1u);
        __atomic_store_n(&gIbsAsleep, 0u, __ATOMIC_RELEASE);
        break;
    default:
        break;
    }
}

/* Take everything the RX FIFO holds right now into the parser/ring, and return how many bytes that
 * was. Called from the ISR, so the reassembly rules (1 x 8 packing, one byte per entry) live here and
 * nowhere else.
 *
 * Every entry it pops is data. A FIFO entry can never be an "empty tail": RX_FIFO_WC counts entries
 * that hold bytes, and RX_LAST_BYTE_VALID == 0 means a *full* entry (msm_geni_serial.c:1727-1730 and
 * :1101-1107 count a whole entry when the field is zero) -- see daguBtRxEntryBytes(). Treating it as
 * empty is what made v71 print `rx_bytes=0 rx_frames=0` with 50 entries already read, so there is no
 * entry this function may skip.
 *
 * This does not touch any interrupt status bit: the ISR acknowledges them before it calls this (a
 * level source has to be cleared before the work, not after). */
UINT32 drainRxBulk(VOID)
{
    volatile UINT32 *const se6 = gPort.se6;
    if (se6 == nullptr) {
        return 0u;
    }

    UINT32 total = 0u;
    /* Bounded twice: at 3.2 Mbit/s the sequencer can add entries while these are being read, so the
     * outer loop is what makes this a drain rather than a snapshot, and DAGU_BT_IRQ_DRAIN_ROUNDS is
     * what keeps a status word that never settles from becoming a hang. */
    for (UINT32 round = 0u; round < DAGU_BT_IRQ_DRAIN_ROUNDS; round++) {
        const UINT32 fifoStatus = se6[DAGU_BT_GENI_RX_FIFO_STATUS / 4u];
        const UINT32 words = fifoStatus & DAGU_BT_RX_FIFO_WC_MASK;
        if (words == 0u) {
            break;
        }
        /* The tail fields describe the last entry of this FIFO image; every entry before it is
         * whole. At 1 x 8 both yield one byte, so one extraction serves all of them. */
        const UINT32 tailBytes = daguBtRxEntryBytes(fifoStatus);
        for (UINT32 w = 0u; w < words; w++) {
            /* One entry is one 32-bit FIFO word, little endian: byte 0 is the first byte on the wire
             * (DaguBtProbe.cpp uartSendFrameTimed packs TX the same way). */
            const UINT32 word = se6[DAGU_BT_GENI_RX_FIFOn / 4u];
            const UINT32 bytes =
                (w + 1u == words) ? tailBytes : (UINT32)DAGU_BT_IRQ_RX_BYTES_PER_ENTRY;
            for (UINT32 b = 0u; b < bytes; b++) {
                const UINT8 byte = (UINT8)((word >> (8u * b)) & 0xffu);
                total++;
                daguBtIrqSampleRecord(&gStats, byte);
                const UINT32 fed = daguBtH4Feed(&gParser, byte);
                const UINT32 intake = daguBtH4IntakeKind(&gParser, fed);
                if (intake == (UINT32)DAGU_BT_H4_INTAKE_FRAME) {
                    /* The ring is a fixed 4 KiB with 8 KiB of headroom at any plausible burst; a
                     * frame that does not fit is counted and dropped whole, never truncated. */
                    if (daguBtIrqPushFrame(&gRing, gParser.frame, gParser.frameLen) == 0u) {
                        daguBtIrqStatsBump(&gStats.rx_drops, 1u);
                    } else {
                        daguBtIrqStatsBump(&gStats.rx_frames, 1u);
                    }
                } else if (intake == (UINT32)DAGU_BT_H4_INTAKE_DROPPED) {
                    daguBtIrqStatsBump(&gStats.rx_drops, 1u);
                } else if (intake != (UINT32)DAGU_BT_H4_INTAKE_NONE) {
                    /* An IBS control code: 0xFD owes a 0xFC, 0xFE/0xFC are absorbed. None of them
                     * is a drop, which is the whole difference between v72 (`rx_drops` climbing
                     * one per byte with `rx_frames=0`) and a link that reassembles frames. */
                    noteIbs(intake);
                }
            }
        }
    }
    return total;
}

/* The GIC SPI 607 handler. Primary interrupt context, before the EOI -- so: ack the source first,
 * then decode, and never log. */
void daguBtIrqIsr(void *)
{
    if (__atomic_load_n(&gActive, __ATOMIC_ACQUIRE) == 0u) {
        return; /* detached: the line is masked and GENI's gate is closed, nothing to ack */
    }
    volatile UINT32 *const se6 = gPort.se6;
    if (se6 == nullptr) {
        return;
    }

    UINT32 m = se6[DAGU_BT_GENI_M_IRQ_STATUS / 4u];
    UINT32 s = se6[DAGU_BT_GENI_S_IRQ_STATUS / 4u];
    const UINT32 mEntry = m;
    const UINT32 sEntry = s;
    daguBtIrqStatsBump(&gStats.irq_count, 1u);

    /* Acknowledge-then-drain, repeated until the status is quiet. GENI's line is level-high, so the
     * source is cleared before the work that follows it (an unacknowledged bit re-enters this
     * handler the moment the EOI lands), and the status is re-read *after* every drain so a byte
     * that landed in between keeps its interrupt. Clearing such a bit without draining what it
     * announced is what stranded a byte in the FIFO with no source left to report it -- v71's
     * `poll_fallback=1`. */
    UINT32 progress = 0u;
    UINT32 rxEnded = 0u;
    for (UINT32 round = 0u; round < DAGU_BT_IRQ_ACK_ROUNDS; round++) {
        if (m != 0u) {
            se6[DAGU_BT_GENI_M_IRQ_CLEAR / 4u] = m;
        }
        if (s != 0u) {
            se6[DAGU_BT_GENI_S_IRQ_CLEAR / 4u] = s;
        }
        __asm__ volatile("dsb sy" ::: "memory");

        if ((m & DAGU_BT_IRQ_M_ERRORS) != 0u) {
            daguBtIrqStatsBump(&gStats.errors, 1u);
        }
        rxEnded |= (s & DAGU_BT_IRQ_S_RX_FIFO_LAST);

        /* Drain. RX packing is 1 x 8 (DaguBtProbe.cpp configureUart), so each FIFO entry holds one
         * byte in its low 8 bits, and drainRxBulk() feeds every entry it pops: the RX_LAST tail
         * fields can never make an entry empty (daguBtRxEntryBytes). */
        progress += drainRxBulk();

        const UINT32 mNext = se6[DAGU_BT_GENI_M_IRQ_STATUS / 4u];
        const UINT32 sNext = se6[DAGU_BT_GENI_S_IRQ_STATUS / 4u];
        if (mNext == 0u && sNext == 0u) {
            break;
        }
        m = mNext;
        s = sNext;
    }

    __atomic_store_n(&gStats.last_m_irq, mEntry, __ATOMIC_RELAXED);
    __atomic_store_n(&gStats.last_s_irq, sEntry, __ATOMIC_RELAXED);
    if (progress != 0u) {
        daguBtIrqStatsBump(&gStats.rx_bytes, progress);
    }

    /* Re-arm. RX_FIFO_LAST means the secondary sequencer finished this read command -- the stale
     * counter ends it after 160 idle bit-times, which is exactly how a short answer (a 4-byte
     * Command Complete) reaches us at all: the watermark coalesces a handful of entries (set just
     * under the RFR level at attach, see daguBtIrqRxWatermark), so a lone short answer raises no
     * watermark and Linux drives UART RX the same way
     * (msm_geni_serial.c:2296-2300 sets rx_wm to half the FIFO depth and re-arms on the command's
     * completion). Without this write the next byte would sit in the FIFO with nothing armed to
     * receive it and the link would look dead from the first reply on.
     *
     * Gated on LAST *and* on the sequencer being idle: re-arming merely because GENI_STATUS looks
     * idle could catch the few cycles between writing S_CMD0 and the bit appearing, and arm two
     * read commands at once. LAST only ever arrives after a command ended, so this cannot race the
     * probe's own arm (which happens before any RX interrupt exists). */
    if (__atomic_load_n(&gArmRx, __ATOMIC_ACQUIRE) != 0u && rxEnded != 0u) {
        if ((se6[DAGU_BT_GENI_STATUS / 4u] & DAGU_BT_S_GENI_CMD_ACTIVE) == 0u) {
            se6[DAGU_BT_GENI_S_CMD0 / 4u] = daguBtStartReadWord();
            __asm__ volatile("dsb sy" ::: "memory");
            daguBtIrqStatsBump(&gStats.rearm, 1u);
        } else {
            /* The ordinary case on this board, and the reason v70 printed `rearm=0` while the line
             * fired 51 times: with RFR_OPEN the read command stays active across the whole run, so
             * RX_FIFO_LAST here is the per-entry tail latch, not a command end. Counting the skip
             * keeps `rearm=0` from reading as "the handler never re-armed anything". */
            daguBtIrqStatsBump(&gStats.rearm_blocked, 1u);
        }
    }

    /* Storm guard. A repeat of the same entry status pair with no byte behind it means the source
     * is not clearing; after kIrqStormRepeat of those, close the gate and mask. Nothing here logs
     * (interrupt context); `bt.status` reports `masked=1` and `last_m_irq`/`last_s_irq`. */
    if (progress == 0u) {
        if (mEntry == __atomic_load_n(&gLastM, __ATOMIC_RELAXED) &&
            sEntry == __atomic_load_n(&gLastS, __ATOMIC_RELAXED)) {
            const UINT32 repeat = __atomic_add_fetch(&gRepeat, 1u, __ATOMIC_RELAXED);
            if (repeat > kIrqStormRepeat) {
                __atomic_store_n(&gRepeat, 0u, __ATOMIC_RELAXED);
                se6[DAGU_BT_GENI_SE_IRQ_EN / 4u] = 0u;
                __asm__ volatile("dsb sy" ::: "memory");
                if (&armcpu_spi_mask) {
                    (void)armcpu_spi_mask(DAGU_BT_SE6_INTID, true);
                }
                __atomic_store_n(&gStats.masked, 1u, __ATOMIC_RELEASE);
                __atomic_store_n(&gArmRx, 0u, __ATOMIC_RELEASE);
                wakeWaiter(); /* let the waiter see the failure now instead of at its timeout */
                return;
            }
        } else {
            __atomic_store_n(&gRepeat, 0u, __ATOMIC_RELAXED);
        }
        if (mEntry == 0u && sEntry == 0u) {
            daguBtIrqStatsBump(&gStats.spurious, 1u);
        }
    } else {
        __atomic_store_n(&gRepeat, 0u, __ATOMIC_RELAXED);
    }
    __atomic_store_n(&gLastM, mEntry, __ATOMIC_RELAXED);
    __atomic_store_n(&gLastS, sEntry, __ATOMIC_RELAXED);

    if (progress != 0u) {
        wakeWaiter();
    }
}

} // namespace

/* ---------------------------------------------------------------------------------------------
 * The engine's entry points (declared in DaguBtTransportCore.h).
 * ------------------------------------------------------------------------------------------- */

BOOL dagu_bt_irq_attach(const DaguBtIrqPort &port, DaguBtIrqAttachInfo *info)
{
    if (info != nullptr) {
        info->status = 0xffffffffu;
        info->readback = 0u;
        info->routerLo = 0xffffffffu;
        info->routerHi = 0xffffffffu;
        info->rxWatermark = 0u;
    }
    if (__atomic_load_n(&gAttached, __ATOMIC_ACQUIRE) != 0u) {
        if (info != nullptr) {
            *info = gInfo;
        }
        return true;
    }
    if (port.se6 == nullptr || port.send == nullptr) {
        LOG_ERROR(TAG_BLUETOOTH, BT_CORE, "irq: no SE6 window or no TX backend; not attaching\n");
        return false;
    }
    if (!&armcpu_spi_attach || !&armcpu_spi_mask) {
        LOG_ERROR(TAG_BLUETOOTH, BT_CORE, "irq: armcpu spi helpers absent; not attaching\n");
        return false;
    }

    /* The one TX writer lock (see gTxLock). Allocated here, once, so a send can never run
     * unserialized while the line is live; a boot without the line never allocates it. */
    if (gTxLock == nullptr) {
        if (gTxGrp == nullptr) {
            gTxGrp = lck_grp_alloc_init("dagu.bt.uart.irq", nullptr);
        }
        if (gTxGrp != nullptr) {
            gTxLock = lck_mtx_alloc_init(gTxGrp, nullptr);
        }
        if (gTxLock == nullptr) {
            LOG_ERROR(TAG_BLUETOOTH, BT_CORE, "irq: no TX lock; not attaching\n");
            return false;
        }
    }

    /* Step 1: the context the handler will use, with `active` still 0. */
    dagu_bt_irq_reset();
    gPort.se6 = port.se6;
    gPort.baud = port.baud;
    gPort.send = port.send;
    gLastM = 0u;
    gLastS = 0u;
    gRepeat = 0u;

    /* Step 2: no stale bit and no GENI gate, so an early delivery cannot happen. */
    writeReg(DAGU_BT_GENI_SE_IRQ_EN, 0u);
    writeReg(DAGU_BT_GENI_M_IRQ_CLEAR, DAGU_BT_IRQ_CLEAR_ALL);
    writeReg(DAGU_BT_GENI_S_IRQ_CLEAR, DAGU_BT_IRQ_CLEAR_ALL);

    /* Step 3: release-store active before the line can reach this handler. */
    __atomic_store_n(&gActive, 1u, __ATOMIC_RELEASE);

    /* Step 4: level-high SPI 607 as INTID 639. */
    uint32_t readback = 0u;
    uint64_t router = ~0ull;
    const IOReturn status =
        armcpu_spi_attach(DAGU_BT_SE6_INTID, false, daguBtIrqIsr, nullptr, &readback, &router);
    gInfo.status = (UINT32)status;
    gInfo.readback = readback;
    gInfo.routerLo = (UINT32)(router & 0xffffffffu);
    gInfo.routerHi = (UINT32)(router >> 32);
    if (info != nullptr) {
        *info = gInfo;
    }
    if (status != kIOReturnSuccess) {
        /* kIOReturnNotReady = the GIC is not up yet; kIOReturnExclusiveAccess = the INTID is
         * already claimed; kIOReturnNoResources = armcpu's SPI slots are exhausted. All three are
         * "no interrupt", and the C-1 rule is to say so, not to fall back silently. */
        __atomic_store_n(&gActive, 0u, __ATOMIC_RELEASE);
        gPort.se6 = nullptr;
        gPort.send = nullptr;
        LOG_ERROR(TAG_BLUETOOTH, BT_CORE, "irq: armcpu_spi_attach(%u) failed 0x%x\n",
                  (unsigned)DAGU_BT_SE6_INTID, (unsigned)status);
        return false;
    }

    /* Step 5: the three sources, plus the RX watermark the FIFO can actually reach. The TX
     * watermark interrupt is left closed on purpose: the probe's TX path polls GENI_STATUS/FIFO
     * (Phase A/B's proven behaviour) and a watermark entry per FIFO word would only add noise.
     *
     * The RX watermark is derived from the RFR de-assert level the probe programmed, not from a
     * constant: the SE halts the controller at that level, so a watermark at or above it is a source
     * the hardware can never raise and the only interrupt left is the per-lull RX_FIFO_LAST tail
     * flush. See daguBtIrqRxWatermark(). */
    const UINT32 rxDepth = daguBtFifoDepth(readReg(DAGU_BT_GENI_HW_PARAM_1));
    gInfo.rxWatermark = daguBtIrqRxWatermark(daguBtRxRfrWatermark(rxDepth));
    writeReg(DAGU_BT_GENI_RX_WATERMARK_REG, gInfo.rxWatermark);
    writeReg(DAGU_BT_GENI_M_IRQ_EN, DAGU_BT_IRQ_M_ENABLE);
    writeReg(DAGU_BT_GENI_S_IRQ_EN, DAGU_BT_IRQ_S_ENABLE);
    writeReg(DAGU_BT_GENI_SE_IRQ_EN, DAGU_BT_IRQ_SE_ENABLE);
    /* Publish the watermark to the caller too: the copy above was taken before step 5 existed. */
    if (info != nullptr) {
        *info = gInfo;
    }
    __atomic_store_n(&gAttached, 1u, __ATOMIC_RELEASE);

    LOG_INFO(TAG_BLUETOOTH, BT_CORE,
             "irq: spi %u intid %u attached readback=0x%x router=0x%x%08x baud=%u rx_wm=%u\n",
             (unsigned)DAGU_BT_SE6_SPI, (unsigned)DAGU_BT_SE6_INTID, (unsigned)readback,
             (unsigned)gInfo.routerHi, (unsigned)gInfo.routerLo, (unsigned)gPort.baud,
             (unsigned)gInfo.rxWatermark);
    return true;
}

VOID dagu_bt_irq_detach(VOID)
{
    if (__atomic_load_n(&gAttached, __ATOMIC_ACQUIRE) == 0u) {
        return;
    }
    /* Stop the re-arm first: the probe is about to cancel/abort the secondary sequencer and the
     * handler must not race it back on between the cancel and the mask. */
    __atomic_store_n(&gArmRx, 0u, __ATOMIC_RELEASE);

    writeReg(DAGU_BT_GENI_SE_IRQ_EN, 0u);
    /* Put the source enables and the RX watermark back to the polling path's proven values
     * (DaguBtProbe.cpp selectFifoMode() / configureUart()), so `bt.irqtest` leaves the link
     * exactly as it found it and a later `bt.phaseb` is unaffected. */
    writeReg(DAGU_BT_GENI_M_IRQ_EN, DAGU_BT_M_CMD_DONE | DAGU_BT_M_TX_FIFO_WATERMARK);
    writeReg(DAGU_BT_GENI_S_IRQ_EN, DAGU_BT_IRQ_S_ENABLE);
    writeReg(DAGU_BT_GENI_RX_WATERMARK_REG, DAGU_BT_IRQ_RX_WATERMARK_POLLED);
    writeReg(DAGU_BT_GENI_M_IRQ_CLEAR, DAGU_BT_IRQ_CLEAR_ALL);
    writeReg(DAGU_BT_GENI_S_IRQ_CLEAR, DAGU_BT_IRQ_CLEAR_ALL);
    __asm__ volatile("dsb sy" ::: "memory");

    /* GCIs the line. There is no armcpu_spi_detach(): the handler stays registered for the life
     * of the platform and a later entry returns on `active == 0` before touching any register. */
    if (&armcpu_spi_mask) {
        (void)armcpu_spi_mask(DAGU_BT_SE6_INTID, true);
    }
    __atomic_store_n(&gActive, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gAttached, 0u, __ATOMIC_RELEASE);

    LOG_INFO(TAG_BLUETOOTH, BT_CORE, "irq: spi %u intid %u detached (masked)\n",
             (unsigned)DAGU_BT_SE6_SPI, (unsigned)DAGU_BT_SE6_INTID);
}

BOOL dagu_bt_irq_attached(VOID)
{
    return __atomic_load_n(&gAttached, __ATOMIC_ACQUIRE) != 0u;
}

VOID dagu_bt_irq_reset(VOID)
{
    daguBtIrqStatsClear(&gStats);
    daguBtH4Reset(&gParser);
    daguBtRingInit(&gRing, gRingBytes, DAGU_BT_IRQ_RING_BYTES);
    __atomic_store_n(&gLastM, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gLastS, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gRepeat, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gArmRx, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gIbsAckPending, 0u, __ATOMIC_RELEASE);
    /* ASLEEP, not awake: every reset is a session boundary (attach, and the `bluetoothd` connect
     * that re-arms the line), and the controller's IBS policy across that boundary is unknown --
     * a freshly patched ROM does not necessarily start awake. Starting asleep makes the first H4
     * frame pay a clean 0xFD -> 0xFC handshake instead of being written into a sleeping UART,
     * which is exactly how v81 lost its HCI_Reset (21 s of silence, exit(1)). The reference puts
     * it the same way at J716fWcnProbe.cpp:2207-2209. */
    __atomic_store_n(&gIbsAsleep, 1u, __ATOMIC_RELEASE);
}

BOOL dagu_bt_irq_arm_rx(VOID)
{
    if (__atomic_load_n(&gAttached, __ATOMIC_ACQUIRE) == 0u || gPort.se6 == nullptr) {
        return false;
    }
    __atomic_store_n(&gArmRx, 1u, __ATOMIC_RELEASE);
    writeReg(DAGU_BT_GENI_S_CMD0, daguBtStartReadWord());
    /* Read back: S_GENI_CMD_ACTIVE set is the proof the read was armed -- the same evidence
     * DaguBtProbe.cpp's uartStartRx() records for the polling path. Bounded poll, not a single
     * read, because the bit takes a few bus cycles to appear. */
    for (UINT32 i = 0u; i < kArmTries; i++) {
        const UINT32 status = readReg(DAGU_BT_GENI_STATUS);
        if ((status & DAGU_BT_S_GENI_CMD_ACTIVE) != 0u) {
            return true;
        }
        IODelay(1u);
    }
    LOG_WARN(TAG_BLUETOOTH, BT_CORE, "irq: read command not armed (geni_status=0x%08x)\n",
             (unsigned)readReg(DAGU_BT_GENI_STATUS));
    return false;
}

VOID dagu_bt_irq_stop_rx(VOID)
{
    __atomic_store_n(&gArmRx, 0u, __ATOMIC_RELEASE);
}

/* The thread half of QCA IBS. The handler cannot answer a WAKE_IND itself (see noteIbs), so it
 * latches the debt and `dagu_bt_irq_wait_frame()` pays it here, on the thread that is already
 * blocked on this link. One 0xFC is one FIFO entry, and hci_qca.c:659-663 answers every WAKE_IND
 * it accepts exactly the same way.
 *
 * Locked on gTxLock by every caller (dagu_bt_irq_send() already holds it, the pump takes it in
 * dagu_bt_irq_service_ibs()), so this body is "the answer, assuming nobody else is mid-frame". */
BOOL serviceIbsLocked(VOID)
{
    /* Clear-before-write: a WAKE_IND that arrives while the 0xFC is going out sets the flag again,
     * so the next pass answers it too instead of losing it. */
    if (__atomic_exchange_n(&gIbsAckPending, 0u, __ATOMIC_ACQ_REL) == 0u) {
        return false;
    }
    if (gPort.send == nullptr) {
        __atomic_store_n(&gIbsAckPending, 1u, __ATOMIC_RELEASE);
        return false;
    }
    const UINT8 ack[1] = {DAGU_BT_IBS_WAKE_ACK};
    if (!gPort.send(ack, 1u)) {
        /* A failed write is not a lost WAKE_IND: keep the debt so the next pass retries. */
        __atomic_store_n(&gIbsAckPending, 1u, __ATOMIC_RELEASE);
        return false;
    }
    daguBtIrqStatsBump(&gStats.ibs_ack, 1u);
    __atomic_store_n(&gIbsAsleep, 0u, __ATOMIC_RELEASE);
    LOG_VERBOSE(TAG_BLUETOOTH, BT_CORE, "irq: answered IBS WAKE_IND with 0xfc\n");
    return true;
}

/* The public spelling: take the TX lock and pay whatever debt is latched. Called from the RX
 * pump's dagu_bt_irq_wait_frame(); dagu_bt_irq_send() calls the locked body directly because it is
 * already inside the same critical section (a mutex is not recursive). */
BOOL dagu_bt_irq_service_ibs(VOID)
{
    if (gTxLock == nullptr) {
        return serviceIbsLocked();
    }
    lck_mtx_lock(gTxLock);
    const BOOL answered = serviceIbsLocked();
    lck_mtx_unlock(gTxLock);
    return answered;
}

/* The other direction: the controller said SLEEP_IND (0xFE), so the frame about to be written would
 * land in a sleeping UART. Send 0xFD and listen for the 0xFC.
 *
 * The shape is the one that makes the link feel immediate (and the one the reference port uses,
 * J716fWcnProbe.cpp:2402-2405): round 0 fast-polls every DAGU_BT_IBS_WAKE_FAST_STEP_US, because a
 * controller that is going to answer at all answers in well under a millisecond. Only if that burst
 * comes back empty are further 0xFDs sent, and each retry polls coarsely -- so the common case costs
 * microseconds, and the worst case is DAGU_BT_IBS_WAKE_TOTAL_MS (95 ms) instead of the 500 ms the
 * 10 x 50 ms geometry used to spend per frame.
 *
 * Two outcomes must be told apart, and the difference is what fixed the "slow" half of v82:
 *   - 0xFC seen: noteIbs() cleared gIbsAsleep and true is returned;
 *   - nothing seen: the frame is still written (the bytes are ordered on the wire and the
 *     controller's RX FIFO holds them -- refusing would turn a slow wake into a failed command),
 *     but gIbsAsleep is cleared *first*, deliberately: "we sent it, treat it as awake". Leaving it
 *     set is what made every following frame pay the whole budget again (a scan then spent
 *     ~100 ms per command, which is exactly the v82 `drops=0` but sluggish run), and a controller
 *     that really is asleep will simply announce 0xFE again. */
BOOL wakeAsleepControllerLocked(VOID)
{
    if (gPort.send == nullptr) {
        return false;
    }
    for (UINT32 round = 0u; round < DAGU_BT_IBS_WAKE_ROUNDS; round++) {
        if (__atomic_load_n(&gIbsAsleep, __ATOMIC_ACQUIRE) == 0u) {
            return true;
        }
        const UINT8 ind[1] = {DAGU_BT_IBS_WAKE_IND};
        if (!gPort.send(ind, 1u)) {
            return false;
        }
        daguBtIrqStatsBump(&gStats.ibs_wake_tx, 1u);
        /* The 0xFC arrives through the ISR (noteIbs() clears gIbsAsleep on IBS_ACK), so this is a
         * poll of the handler's verdict and not of a counter this thread could miss. Round 0 is the
         * fast burst; the retries use the coarse step. */
        const UINT32 steps = (round == 0u) ? (UINT32)DAGU_BT_IBS_WAKE_FAST_STEPS
                                           : (UINT32)DAGU_BT_IBS_WAKE_STEPS;
        const UINT32 stepUs = (round == 0u) ? (UINT32)DAGU_BT_IBS_WAKE_FAST_STEP_US
                                            : (UINT32)DAGU_BT_IBS_WAKE_STEP_US;
        for (UINT32 step = 0u; step < steps; step++) {
            if (__atomic_load_n(&gIbsAsleep, __ATOMIC_ACQUIRE) == 0u) {
                return true;
            }
            IODelay(stepUs);
        }
    }
    /* Timed out. Send the frame anyway, and stop paying for the handshake: see the header comment. */
    __atomic_store_n(&gIbsAsleep, 0u, __ATOMIC_RELEASE);
    LOG_VERBOSE(TAG_BLUETOOTH, BT_CORE,
                "irq: no IBS WAKE_ACK after %u rounds (%u ms); treating the controller as awake\n",
                (unsigned)DAGU_BT_IBS_WAKE_ROUNDS, (unsigned)DAGU_BT_IBS_WAKE_TOTAL_MS);
    return false;
}

BOOL dagu_bt_irq_send(const UINT8 *frame, UINT32 length)
{
    if (frame == nullptr || length == 0u || gPort.send == nullptr) {
        return false;
    }
    /* Serialize the whole wake-write sequence, not just the write: another writer must not slip a
     * frame in between the 0xFD handshake and the bytes it was waking the controller for. */
    if (gTxLock != nullptr) {
        lck_mtx_lock(gTxLock);
    }
    /* Pay any owed WAKE_ACK first, then wake a controller that announced sleep. Both are no-ops on
     * a link where the controller never uses IBS. */
    (void)serviceIbsLocked();
    (void)wakeAsleepControllerLocked();
    const BOOL wrote = gPort.send(frame, length);
    if (gTxLock != nullptr) {
        lck_mtx_unlock(gTxLock);
    }
    if (!wrote) {
        return false;
    }
    daguBtIrqStatsBump(&gStats.tx_bytes, length);
    daguBtIrqStatsBump(&gStats.tx_frames, 1u);
    return true;
}

BOOL dagu_bt_irq_wait_frame(UINT32 timeoutMs, UINT8 *out, UINT32 capacity, UINT32 *got)
{
    if (got != nullptr) {
        *got = 0u;
    }
    if (out == nullptr || capacity == 0u ||
        __atomic_load_n(&gAttached, __ATOMIC_ACQUIRE) == 0u) {
        return false;
    }

    const UINT64 budget = (UINT64)timeoutMs * 1000000ULL;
    const UINT64 start = nowNs();
    for (;;) {
        /* A WAKE_IND that arrived just before this call (or while we slept) is answered here, on
         * the thread, before the frame it is holding back can be expected to show up. */
        (void)dagu_bt_irq_service_ibs();
        const UINT32 length = daguBtIrqPopFrame(&gRing, out, capacity);
        if (length != 0u) {
            if (got != nullptr) {
                *got = length;
            }
            return true;
        }
        /* The storm guard masks the line and wakes us: a masked engine cannot deliver the frame
         * this call is waiting for, so stop waiting instead of burning the whole budget. */
        if (__atomic_load_n(&gStats.masked, __ATOMIC_ACQUIRE) != 0u) {
            return false;
        }
        const UINT64 elapsed = nowNs() - start;
        if (elapsed >= budget) {
            return false;
        }
        UINT64 left = budget - elapsed;
        UINT32 sliceUs = DAGU_BT_IRQ_WAIT_SLICE_US;
        if (left / 1000ULL < (UINT64)sliceUs) {
            sliceUs = (left / 1000ULL < 1ULL) ? 1u : (UINT32)(left / 1000ULL);
        }
        /* Same shape as A650Submit.cpp's FenceSleepOnce(): arm the event, then sleep one slice.
         * A wakeup that lands between the pop above and this assert_wait is not lost in a harmful
         * way -- the frame stays in the ring and the slice boundary re-checks it. */
        const UINT32 entriesBefore = __atomic_load_n(&gStats.irq_count, __ATOMIC_ACQUIRE);
        assert_wait_timeout((event_t)(UINTPTR)&gWakeToken, THREAD_UNINT, sliceUs, NSEC_PER_USEC);
        thread_block(THREAD_CONTINUE_NULL);

        /* The R4 signal, and deliberately *not* a fallback that consumes: the parser and the ring
         * are single-producer (the ISR), so a thread-context drain would feed them concurrently and
         * could tear the reassembly state. This path only counts what the FIFO is holding that no
         * interrupt reported -- "a whole slice passed, the entry counter did not move, and bytes are
         * waiting". `poll_fallback != 0` then refuses `ok=1` and names the failure (`polled`)
         * instead of letting a dead line look like a silent controller. A working line never gets
         * here: its ISR runs microseconds after the byte, long before this 2 ms boundary. */
        const UINT32 entriesAfter = __atomic_load_n(&gStats.irq_count, __ATOMIC_ACQUIRE);
        if (entriesAfter == entriesBefore) {
            const UINT32 waiting =
                readReg(DAGU_BT_GENI_RX_FIFO_STATUS) & DAGU_BT_RX_FIFO_WC_MASK;
            if (waiting != 0u) {
                daguBtIrqStatsBump(&gStats.poll_fallback, waiting);
            }
        }
    }
}

VOID dagu_bt_irq_snapshot(DaguBtIrqSnapshot *out)
{
    if (out == nullptr) {
        return;
    }
    daguBtIrqSnapshotRead(&gStats, out);
}

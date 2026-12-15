// SPDX-License-Identifier: BSD-2-Clause-Patent
// dagu QCA6390 Wi-Fi Phase C-2: the QMI handover, the hardware half.
//
// The decision half (the arena v2 plan, the Q6 heap, the MHI TREs, QRTR framing, every QMI encoder and
// decoder, the record and its formatter) is DaguWifiPhaseC2.h. This file is the order the fourteen
// transactions happen in, and -- after Phase C-1 -- the order is the only safety property left, because
// from here on the endpoint is running firmware and every register this file writes is a conversation
// with it rather than a poke at a PBL.
//
//   1. gate     Phase C-1's record must say a handover was attempted, ended with cerr=0 and left the
//               endpoint at EE == 2 (AMSS). Nothing is mapped before that: QMI addressed to a chip that
//               is still in PBL is a ten-second timeout that reads exactly like a protocol bug.
//   2. arena    the v2 layout, derived from Phase B's record. The IPCR region (0x600000) and the
//               m3.bin reservation (0x700000) have to be host-addressable out of one arena segment,
//               C-1's meta block must not sit inside the Q6 heap, and the heap is initialised with the
//               resulting ceiling. All of that is refused *before* a register is touched.
//   3. map      BAR0, at the base Phase B recorded. Nothing else: C-2 speaks through MHI registers and
//               host memory, and C-1's SMMU route is already installed and must not be re-programmed.
//   4. steps    the fourteen transactions of phase-c-design.md §3.2, in order, each one recorded in the
//               stage it belongs to so a failure says which conversation broke:
//                 (a) START_CHAN(18) on Ch20 (IPCR UL) and Ch21 (IPCR DL), after programming the two
//                     channel contexts into the array C-1 left zeroed -- C-1 deliberately starts no
//                     channel, so these two contexts are C-2's first write.
//                 (b) 32 transfer TREs on the DL ring, one 8 KiB buffer each, and a doorbell per burst.
//                 (c) QRTR HELLO to the broadcast node, then re-HELLO to whoever answers, until a
//                     NEW_SERVER announcement names service 0x45 (WLFW) with a node and a port.
//                 (d) IND_REGISTER_REQ 0x0020, HOST_CAP_REQ 0x0034 (m3_support = m3.bin exists).
//                 (e) REQUEST_MEM_IND 0x0035 -> one Q6 heap allocation per segment -> RESPOND_MEM_REQ
//                     0x0036 -> FW_MEM_READY_IND 0x0037.
//                 (f) CAP_REQ 0x0024 -> fw_version / chip / board / soc / num_macs.
//                 (g) BDF_DOWNLOAD_REQ 0x0025: regdb.bin first (bdf_type 4, four 6144-byte chunks),
//                     then bd_l81a.elf (bdf_type 1, ten chunks). `total_size` is the *file* length, the
//                     spelling j716f measured; the remaining-length variant is one boolean in the
//                     header.
//                 (h) m3.bin into arena+0x700000, clean, M3_INFO_REQ 0x003C.
//                 (i) FW_INIT_DONE_IND 0x0038 -- the phase's criterion.
//                 (j) WLAN_MODE_REQ 0x0022 mode=0 MISSION -- recorded, never a gate (`v69`'s own
//                     outcome, and j716f's: AMSS is reached with no mission ack at all).
//
// The loop is event-driven, not step-by-step: one pass drains the two event rings, hands any packet the
// firmware delivered on Ch21 to the QRTR/QMI decoder, and then advances the handshake by at most one
// message. That is the reference's shape (J716fWcnProbe.cpp:2760-2970) and it is the shape the chip
// wants: the firmware answers a request only after the doorbell it was rung with has been consumed, and
// it may post an indication (REQUEST_MEM_IND) that is *not* a response to anything.
//
// Failure handling is deliberately small. Nothing the endpoint owns is torn down: C-1 left BUS_MASTER
// set and the firmware running, and clearing it now would turn a protocol failure into a dead link. The
// only rollback this file performs is unmapping its own BAR0 window, which leaves the firmware exactly
// where it was -- still able to answer a second attempt, and still printing its own state through C-1's
// record.
//
// Nothing here parses firmware. m3.bin is memcpy'd and cleaned; the BDF and the regdb are sent as bytes
// the firmware asked for. Every number this file prints comes from the record in the header, so a log
// line and a `wifi.status` line are the same line.
#include "DaguWifiPhaseC2.h"

#if !defined(DAGU_WIFI_HOSTED)

#include "DebugUtil/DebugUtil.h"

#include "DaguWifiFirmware.h"

#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOMemoryDescriptor.h>

// Free functions the kernel exports; declared here so this TU needs no pexpert header (the same two
// declarations DaguWifiPhaseB.cpp and DaguWifiPhaseC.cpp carry, for the same reason).
extern "C" {
VOID IODelay(UINT32 microseconds);
VOID IOSleep(UINT32 milliseconds);
}

#endif /* !DAGU_WIFI_HOSTED */

namespace {

// ---------------------------------------------------------------------------------------------
// Register access. Every helper tolerates a null base, so a half-mapped run reports a failure instead
// of faulting: a missing window must not become a wild pointer.
//
// There is no read helper: every fact C-2 needs about the endpoint arrives in an event ring or in a
// host-memory context, both of which are read through the arena. The one register this file would want
// to sample on a failure (MHI_STATUS) is Phase C-1's record -- the firmware's own progression is in
// that line, and a re-read here would be a second, later sample of the same fact.

inline VOID regWrite(const DaguWifiHal *hal, volatile UINT32 *base, UINT32 offset, UINT32 value)
{
    if (base != nullptr) {
        hal->write32(hal->ctx, base, offset, value);
    }
}

// The doorbells are 64-bit registers; the MHI register file splits them into two dwords with the low
// half first (mhi_regs.h: CHDB is 8 bytes per channel, ERDB 8 bytes per ring, CRDB one 8-byte pair).
inline VOID regWrite64(const DaguWifiHal *hal, volatile UINT32 *base, UINT32 offset, UINT64 value)
{
    regWrite(hal, base, offset, (UINT32)(value & 0xFFFFFFFFu));
    regWrite(hal, base, offset + 4u, (UINT32)(value >> 32));
}

// ---------------------------------------------------------------------------------------------
// Host memory. The arena arrives from Phase B as one CPU view per physically contiguous segment, so
// every access below is (arena byte offset) -> (segment, pointer inside it). The two bulk regions C-2
// touches are checked to fit one segment before anything is written, which is why the fixed layout is
// allowed to assume it: a 512 KiB unit is the finest the allocator ever produces and 0x600000/0x700000
// both start on a 512 KiB boundary.

struct C2Windows {
    volatile UINT32 *va[DAGU_WIFI_WIN_COUNT];
    BOOL             mapped[DAGU_WIFI_WIN_COUNT];
    VOID            *token[DAGU_WIFI_WIN_COUNT];
};

VOID windowsClear(C2Windows *w)
{
    for (UINT32 i = 0u; i < DAGU_WIFI_WIN_COUNT; i++) {
        w->va[i] = nullptr;
        w->mapped[i] = false;
        w->token[i] = nullptr;
    }
}

BOOL mapWindow(const DaguWifiHal *hal, C2Windows *w, UINT32 window, UINT64 phys, UINT32 size,
               BOOL writeCombine)
{
    volatile UINT32 *va = nullptr;

    if (window >= DAGU_WIFI_WIN_COUNT) {
        return false;
    }
    const BOOL ok = (writeCombine && (hal->mapWc != nullptr))
                        ? hal->mapWc(hal->ctx, window, phys, size, &va)
                        : hal->map(hal->ctx, window, phys, size, &va);
    if (!ok || (va == nullptr)) {
        return false;
    }
    w->va[window] = va;
    w->mapped[window] = true;
    return true;
}

VOID unmapAll(const DaguWifiHal *hal, C2Windows *w)
{
    for (UINT32 i = 0u; i < DAGU_WIFI_WIN_COUNT; i++) {
        if (w->mapped[i]) {
            hal->unmap(hal->ctx, i);
            w->mapped[i] = false;
            w->va[i] = nullptr;
        }
    }
}

inline VOID arenaPut32(volatile UINT8 *va, UINT32 off, UINT32 value)
{
    daguWifiC2PutLe32((UINT8 *)va + off, value);
}

inline VOID arenaPut64(volatile UINT8 *va, UINT32 off, UINT64 value)
{
    daguWifiC2PutLe64((UINT8 *)va + off, value);
}

inline UINT32 arenaGet32(volatile UINT8 *va, UINT32 off)
{
    return daguWifiC2GetLe32((const UINT8 *)va + off);
}

inline UINT64 arenaGet64(volatile UINT8 *va, UINT32 off)
{
    return daguWifiC2GetLe64((const UINT8 *)va + off);
}

// ---------------------------------------------------------------------------------------------
// The run's own state. File scope rather than a stack object because it is ~1 KiB of ring bookkeeping
// and this is a kernel TU; plain .bss with no initialiser, so it adds nothing to __mod_init_func.

// The phase's own tick budget. The header's error range names the outcome
// (DAGU_WIFI_C2_ERR_TIMEOUT, "the 15 s budget"), so the number lives next to the loop that spends it:
// the reference gives its whole QMI loop 2000 ticks of IOSleep(5) (J716fWcnProbe.cpp:2844), and 3000 is
// the same allowance with the extra second a 64 MiB arena and two BDF files can take.
// Kept under ~10 s wall-clock (XNU IOSleep(5) often wakes at ~10 ms tick granularity) so the
// synchronous USB console always prints the C-2 verdict instead of hitting the 18 s read timeout.
// On real QCA6390 the 14-step QMI handshake completes in ~105 ms (50x-100x headroom).
const UINT32 kC2Ticks = 1000u;         // 1000 x 5 ms (5-10 s wall clock)
const UINT32 kC2PollMs = 5u;
const UINT32 kC2CmdPolls = 200u;       // one START_CHAN: 200 x 5 ms (1-2 s wall clock)
const UINT32 kC2NoAnswer = 0xFFu;      // "the command ring never completed this TRE"

struct C2Ctx {
    const DaguWifiHal          *hal;
    const DaguWifiPhaseBResult *b;
    const DaguWifiFirmwareSet  *fw;
    DaguWifiC2Result           *out;
    DaguWifiArenaPlan           plan;
    C2Windows                   w;
    DaguWifiC2Q6Heap            heap;

    // The IPCR region (rings + 48 buffers), host view and both addresses. `ipcrVa` is the segment's
    // CPU pointer at arena offset 0x600000; every ring/buffer offset below is relative to it.
    volatile UINT8 *ipcrVa;
    UINT64          ipcrPa;
    UINT64          ipcrDma;
    // m3.bin's copy target (0x700000), for the same reason.
    volatile UINT8 *m3Va;
    UINT64          m3Pa;
    UINT64          m3Dma;

    UINT64 ulRingDma;
    UINT64 dlRingDma;
    UINT64 ulBufDma;
    UINT64 dlBufDma;
    UINT64 ulWp;
    UINT64 dlWp;
    UINT64 cmdWp;
    UINT32 ulBufIdx;
    UINT64 erRp[DAGU_WIFI_MHI_EV_RINGS];

    // The three doorbell offsets: CHDB and ERDB are read live from the chip (Phase B's record), CRDB
    // is fixed at 0x70 because this register map has no CRDBOFF register.
    UINT32 chdb;
    UINT32 erdb;

    UINT32 ticks;
    UINT32 txn;
    UINT32 bdfPhase;    // 0 = regdb, 1 = ELF BDF, 2 = both sent
    UINT32 bdfOff;      // offset inside the current file
    UINT32 bdfSeg;      // seg_id inside the current file
    BOOL   bdfInFlight;
    BOOL   sentIndReg;
    BOOL   gotIndRegResp;
    BOOL   sentHostCap;
    BOOL   gotHostCapResp;
    BOOL   gotReqMem;
    BOOL   sentRespMem;
    BOOL   gotRespMemResp;
    BOOL   sentCap;
    BOOL   sentM3;
    BOOL   gotM3Resp;
    BOOL   sentMode;
    BOOL   helloReplied;
    BOOL   packetTruncated;
    UINT32 respResult;
    UINT32 respError;
    // The firmware's own REQUEST_MEM_IND segments, kept until the answer is built.
    DaguWifiC2MemRequest memReq[DAGU_WIFI_C2_QMI_MEM_SEGS_MAX];
    // The step whose response carried a non-zero QMI result, 0 when none has: it is what turns "the
    // firmware refused this request" into the step's error instead of a timeout three seconds later.
    UINT32 refusedStep;

    volatile UINT32 *bar(VOID) const { return w.va[DAGU_WIFI_WIN_BAR0]; }

    // One 5 ms tick. The budget is the header's 15 s (DAGU_WIFI_C2_ERR_TIMEOUT), not per wait: C-2 is
    // one conversation with several handshakes, and the reference gives the whole loop a single
    // 2000-tick allowance on the same 5 ms cadence.
    BOOL tick(VOID)
    {
        if (ticks >= kC2Ticks) {
            return false;
        }
        ticks++;
        out->ms = ticks * kC2PollMs;
        hal->sleepMs(hal->ctx, kC2PollMs);
        return true;
    }

    INT32 fail(UINT32 stage, INT32 error)
    {
        out->stage = stage;
        out->error = error;
        return error;
    }
};

C2Ctx gC2;

// The QMI build/parse scratch. One message at a time, so one buffer; sized for the largest thing C-2
// ever builds (a 6144-byte BDF chunk plus its TLVs) with room for the QRTR header in front of it.
// The frame buffer is four bytes wider than "header + message": QRTR pads the payload to a dword, and
// a 6189-byte message pads to 6192 -- a buffer of exactly 6221 would refuse the last chunk of the BDF,
// which is a failure that only shows up on the tenth message of a run.
UINT8 gQmi[DAGU_WIFI_C2_QMI_BDF_MSG_BYTES];
UINT8 gFrame[DAGU_WIFI_C2_QRTR_HDR_V1_BYTES + DAGU_WIFI_C2_QMI_BDF_MSG_BYTES + 4u];

// ---------------------------------------------------------------------------------------------
// Arena addressing.

// Locates [off, off+bytes) inside ONE arena segment: TRUE only then, with the CPU view and the PA of
// the range's first byte. A range that crosses a unit boundary is refused rather than split, because
// every caller below wants a linear view (a ring, a buffer pool, an image to clean).
BOOL arenaLocate(const DaguWifiPhaseBResult *b, UINT64 off, UINT32 bytes, volatile UINT8 **va,
                 UINT64 *pa)
{
    if ((b == nullptr) || (b->arenaSegs == 0u) || (b->arenaPageBytes == 0u) || (bytes == 0u) ||
        (b->arenaSegs > DAGU_WIFI_ARENA_SEG_COUNT)) {
        return false;
    }
    const UINT64 segBytes = (UINT64)b->arenaPageBytes;
    const UINT64 seg = off / segBytes;

    if (seg >= (UINT64)b->arenaSegs) {
        return false;
    }
    if (((off + (UINT64)bytes - 1u) / segBytes) != seg) {
        return false;   // crosses a unit: the caller needs one linear view
    }
    if (b->arenaVa[seg] == nullptr) {
        return false;
    }
    if (va != nullptr) {
        *va = (volatile UINT8 *)b->arenaVa[seg] + (off - (seg * segBytes));
    }
    if (pa != nullptr) {
        *pa = b->arenaPa[seg] + (off - (seg * segBytes));
    }
    return true;
}

// Clean a host range that is about to become device-visible. The HAL wants a page-aligned physical
// base and a length; everything C-2 cleans is page aligned by construction (rings are 4 KiB aligned,
// buffers 8 KiB, the m3 copy 1 MiB).
VOID cleanRange(const DaguWifiHal *hal, UINT64 pa, UINT32 bytes)
{
    if ((hal != nullptr) && (hal->flush != nullptr) && (pa != 0u) && (bytes != 0u)) {
        // kernelFlush() requires a 4 KiB page-aligned physical address; round down and widen.
        const UINT64 pagePa = pa & ~((UINT64)DAGU_WIFI_PT_PAGE_BYTES - 1u);
        const UINT32 lead = (UINT32)(pa - pagePa);
        hal->flush(hal->ctx, pagePa, lead + bytes);
    }
}

// Zeroes [off, off + bytes) in the arena and cleans every page of it to the point of coherency, walking
// the arena one *unit* at a time. A range handed to the Q6 spans units -- the firmware's 6,160,384-byte
// DDR request is twelve 512 KiB units -- and `arenaLocate` refuses a cross-unit range on purpose, so the
// walk cannot be a single memset over one linear view: each unit has its own CPU pointer and its own
// physical base here, and it is the *physical* base `cleanRange` needs.
//
// This is step 7's last duty and it is the reference's own (J716fWcnProbe.cpp:2727-2731: `memset(va, 0,
// size); cleanInv(va, size);` per segment, inside mhiAllocQ6Segment). Phase B zeroed the whole arena and
// flushed it before the firmware existed, but that is a property of one code path, not of the transfer:
// what makes the hand-out correct is that the bytes the firmware is about to own are zero *and* at the
// point of coherency now, when the address is published -- not that some earlier phase happened to leave
// them that way. A dirty line written back after the firmware has started using the region is the host
// corrupting firmware DDR, which is exactly the failure mode that looks like a firmware hang.
VOID zeroAndCleanArenaRange(UINT64 off, UINT32 bytes)
{
    const DaguWifiPhaseBResult *b = gC2.b;

    if ((b == nullptr) || (b->arenaSegs == 0u) || (b->arenaPageBytes == 0u) || (bytes == 0u)) {
        return;
    }
    const UINT64 segBytes = (UINT64)b->arenaPageBytes;
    const UINT64 end = off + (UINT64)bytes;
    UINT64 at = off;

    if (end < off) {
        return;   // the range wrapped: nothing to zero, and not something to guess at
    }
    while (at < end) {
        const UINT64 seg = at / segBytes;

        if (seg >= (UINT64)b->arenaSegs) {
            break;   // past the arena: the allocator already refuses this, so do not walk off it
        }
        const UINT64 segEnd = (seg + 1u) * segBytes;
        const UINT64 stop = (end < segEnd) ? end : segEnd;
        const UINT64 inUnit = at - (seg * segBytes);
        const UINT32 len = (UINT32)(stop - at);

        if (b->arenaVa[seg] != nullptr) {
            volatile UINT8 *va = (volatile UINT8 *)b->arenaVa[seg] + inUnit;

            for (UINT32 i = 0u; i < len; i++) {
                va[i] = 0u;
            }
            cleanRange(gC2.hal, b->arenaPa[seg] + inUnit, len);
            gC2.out->memZeroed += len;
        }
        at = stop;
    }
}

// The MHI context block's host view and physical base come from the arena plan, not from a fixed
// offset: C-1 puts the meta block at the first 1 MiB boundary after the image in the contiguous shape
// and in the last unit in the fragmented one, and C-2 has to use whichever one C-1 programmed into
// CCABAP/ECABAP/CRCBAP or it would write channel contexts into memory the firmware never reads.
inline volatile UINT8 *ctxBlockVa(VOID)
{
    return (volatile UINT8 *)gC2.plan.ctxVa;
}

VOID ctxClean(UINT32 offInBlock, UINT32 bytes)
{
    const UINT32 pageOff = offInBlock & ~(DAGU_WIFI_PT_PAGE_BYTES - 1u);
    const UINT32 end = offInBlock + bytes;

    for (UINT32 at = pageOff; at < end; at += DAGU_WIFI_PT_PAGE_BYTES) {
        cleanRange(gC2.hal, gC2.plan.ctxPa + at, DAGU_WIFI_PT_PAGE_BYTES);
    }
}

// ---------------------------------------------------------------------------------------------
// MHI: events out, TREs in.

// Pops one event from ring `ring` (0 = control, 1 = data). The device owns ctx+28 (the write pointer it
// will use next); the host owns ctx+36 and the doorbell. An event exists exactly when those two differ.
//
// The element is read at the host's own pointer, which starts at the device's -- see initEvents() -- and
// then advances one element per pop, so a ring that wrapped while the host was busy still yields its
// elements in the order the firmware wrote them.
BOOL popEvent(UINT32 ring, DaguWifiC2Tre *ev)
{
    if ((ev == nullptr) || (ring >= DAGU_WIFI_MHI_EV_RINGS) || (ctxBlockVa() == nullptr)) {
        return false;
    }
    const UINT32 evOff = daguWifiMhiCtxEvOff() + (ring * DAGU_WIFI_MHI_CTX_BYTES);
    const UINT64 ringDma = gC2.plan.ctxDma + daguWifiMhiErRingOff(ring);
    const UINT64 ringBytes = daguWifiMhiErBytes(ring);

    ctxClean(evOff, DAGU_WIFI_MHI_CTX_BYTES);
    const UINT64 devRp = arenaGet64((volatile UINT8 *)ctxBlockVa(), evOff + 28u);

    if ((gC2.erRp[ring] == devRp) || (devRp < ringDma) || (devRp >= (ringDma + ringBytes)) ||
        (((devRp - ringDma) % (UINT64)DAGU_WIFI_C2_TRE_BYTES) != 0u)) {
        return false;   // nothing new, or the ring's pointer is not a pointer into this ring
    }
    const UINT32 at = daguWifiMhiErRingOff(ring) + (UINT32)(gC2.erRp[ring] - ringDma);

    // Invalidate the event-ring slot from the CPU cache before reading it: the firmware DMA-writes
    // the 16-byte completion element non-coherently, and reading a speculatively-cached line yields
    // stale zeros that silently drop responses (v85 0x0036, v86 0x0025 chunk 2).
    ctxClean(at, DAGU_WIFI_C2_TRE_BYTES);
    ev->ptr = arenaGet64((volatile UINT8 *)ctxBlockVa(), at + 0u);
    ev->dword0 = arenaGet32((volatile UINT8 *)ctxBlockVa(), at + 8u);
    ev->dword1 = arenaGet32((volatile UINT8 *)ctxBlockVa(), at + 12u);

    UINT64 next = 0u;
    if (!daguWifiC2RingNext(ringDma, ringBytes, gC2.erRp[ring], &next)) {
        return false;
    }
    gC2.erRp[ring] = next;
    // Acknowledge: ctx+36 is the host's read pointer and the doorbell publishes it. The value is the
    // one element just consumed, wrapped to the ring's last slot when the pointer came back to base --
    // which is the same "trails the read pointer by one" convention C-1 programmed at M0.
    const UINT64 ack = (next == ringDma) ? ((ringDma + ringBytes) - DAGU_WIFI_C2_TRE_BYTES)
                                         : (next - DAGU_WIFI_C2_TRE_BYTES);
    arenaPut64((volatile UINT8 *)ctxBlockVa(), evOff + 36u, ack);
    ctxClean(evOff + 36u, 8u);
    regWrite64(gC2.hal, gC2.bar(), gC2.erdb + (8u * ring), ack);
    return true;
}

// Writes one TRE at the command ring's write pointer and rings CRDB. Returns the TRE's *device*
// address (what a command-completion event must point at), or 0 on a refusal.
UINT64 ringCommand(const DaguWifiC2Tre &tre)
{
    if (ctxBlockVa() == nullptr) {
        return 0u;
    }
    const UINT64 cmdBase = gC2.plan.ctxDma + daguWifiMhiCmdRingOff();
    const UINT64 cmdBytes = (UINT64)(DAGU_WIFI_MHI_CMD_ELEMS * DAGU_WIFI_MHI_ELEM_BYTES);
    const UINT64 treDma = gC2.cmdWp;

    if ((treDma < cmdBase) || (treDma >= (cmdBase + cmdBytes))) {
        return 0u;
    }
    // The TRE lives in the context block, whose host view is the plan's.
    const UINT32 at = daguWifiMhiCmdRingOff() + (UINT32)(treDma - cmdBase);

    arenaPut64((volatile UINT8 *)ctxBlockVa(), at + 0u, tre.ptr);
    arenaPut32((volatile UINT8 *)ctxBlockVa(), at + 8u, tre.dword0);
    arenaPut32((volatile UINT8 *)ctxBlockVa(), at + 12u, tre.dword1);
    ctxClean(at, DAGU_WIFI_C2_TRE_BYTES);

    UINT64 next = 0u;
    if (!daguWifiC2RingNext(cmdBase, cmdBytes, gC2.cmdWp, &next)) {
        return 0u;
    }
    gC2.cmdWp = next;
    const UINT32 cmdCtxOff = daguWifiMhiCtxCmdOff();

    arenaPut64((volatile UINT8 *)ctxBlockVa(), cmdCtxOff + 36u, gC2.cmdWp);
    ctxClean(cmdCtxOff + 36u, 8u);
    regWrite64(gC2.hal, gC2.bar(), DAGU_WIFI_MHI_CRDBOFF, gC2.cmdWp);
    return treDma;
}

// SUBSCRIBE_CHAN: one command TRE, then CC_SUCCESS or the command's own code (0xFF = no answer).
//
// The wait consumes ER0 unconditionally: the same ring carries the EE/state-change events the SBL posts
// and any completion for an older command, and a completion that points at another TRE is *not* the
// answer to this one (daguWifiC2CmdCompleteOk is the only judge).
UINT32 startChannel(UINT32 chid)
{
    const UINT64 treDma = ringCommand(daguWifiC2StartChanTre(chid));

    if (treDma == 0u) {
        return kC2NoAnswer;
    }
    for (UINT32 poll = 0u; poll < kC2CmdPolls; poll++) {
        DaguWifiC2Tre ev;
        // Bounded by the ring's own capacity, like the other two drains: the firmware controls how
        // many events it posts, and an unbounded `while` here is a loop the host does not get to leave
        // -- `v80`'s hang was a flooded ring that never returned to the caller's tick(). A ring cannot
        // hold more live elements than it has slots, so this never drops an event the device posted.
        for (UINT32 n = 0u; (n < daguWifiMhiErElements(0u)) && popEvent(0u, &ev); n++) {
            if (daguWifiC2CmdCompleteOk(&ev, treDma)) {
                return daguWifiC2TreCode(&ev);
            }
        }
        if (!gC2.tick()) {
            break;
        }
    }
    return kC2NoAnswer;
}

// Programs one channel's context (44 bytes at chid*44) exactly as the reference does
// (J716fWcnProbe.cpp:2620-2633): state enabled + burst disabled, direction, event ring 1, the ring's
// device address, its length, and both pointers at the base.
BOOL setupChannel(UINT32 chid, UINT32 direction, UINT64 ringDma)
{
    if (ctxBlockVa() == nullptr) {
        return false;
    }
    const UINT32 at = chid * DAGU_WIFI_MHI_CTX_BYTES;
    const UINT32 ringBytes = DAGU_WIFI_C2_IPCR_RING_BYTES;

    arenaPut32(ctxBlockVa(), at + 0u, DAGU_WIFI_MHI_CH_CFG_VALUE);
    arenaPut32(ctxBlockVa(), at + 4u, direction);
    arenaPut32(ctxBlockVa(), at + 8u, 1u);   // the data event ring
    arenaPut64(ctxBlockVa(), at + 12u, ringDma);
    arenaPut64(ctxBlockVa(), at + 20u, (UINT64)ringBytes);
    arenaPut64(ctxBlockVa(), at + 28u, ringDma);
    arenaPut64(ctxBlockVa(), at + 36u, ringDma);
    ctxClean(at, DAGU_WIFI_MHI_CTX_BYTES);
    return true;
}

// Advances a channel's write pointer and rings its doorbell. The firmware reads the context to find out
// what the host queued, so the context update and the doorbell are one operation.
VOID ringChannel(UINT32 chid, UINT64 wp)
{
    if (ctxBlockVa() == nullptr) {
        return;
    }
    const UINT32 at = (chid * DAGU_WIFI_MHI_CTX_BYTES) + 36u;

    arenaPut64(ctxBlockVa(), at, wp);
    ctxClean(at, 8u);
    regWrite64(gC2.hal, gC2.bar(), gC2.chdb + (8u * chid), wp);
}

// Queues one DL buffer: a transfer TRE pointing at buffer `idx`, then the doorbell.
BOOL queueDlBuffer(UINT32 idx)
{
    if ((idx >= DAGU_WIFI_C2_IPCR_DL_BUFS) || (gC2.ipcrVa == nullptr)) {
        return false;
    }
    const UINT32 at = DAGU_WIFI_C2_IPCR_DL_RING_OFF + (UINT32)(gC2.dlWp - gC2.dlRingDma);
    const UINT64 bufDma = gC2.dlBufDma + ((UINT64)idx * DAGU_WIFI_C2_IPCR_BUF_BYTES);
    const DaguWifiC2Tre tre = daguWifiC2XferTre(bufDma, DAGU_WIFI_C2_IPCR_BUF_BYTES, true);

    if ((gC2.dlWp < gC2.dlRingDma) ||
        ((gC2.dlWp - gC2.dlRingDma) >= DAGU_WIFI_C2_IPCR_RING_BYTES)) {
        return false;
    }
    arenaPut64(gC2.ipcrVa, at + 0u, tre.ptr);
    arenaPut32(gC2.ipcrVa, at + 8u, tre.dword0);
    arenaPut32(gC2.ipcrVa, at + 12u, tre.dword1);
    cleanRange(gC2.hal, gC2.ipcrPa + at, DAGU_WIFI_C2_TRE_BYTES);

    UINT64 next = 0u;
    if (!daguWifiC2RingNext(gC2.dlRingDma, DAGU_WIFI_C2_IPCR_RING_BYTES, gC2.dlWp, &next)) {
        return false;
    }
    gC2.dlWp = next;
    ringChannel(DAGU_WIFI_C2_MHI_CH_DL, gC2.dlWp);
    return true;
}

// Sends `bytes` of `packet` on the UL channel: one UL buffer, one transfer TRE, one doorbell. The
// buffers rotate so the firmware is never handed the buffer it is still reading.
BOOL sendUl(const UINT8 *packet, UINT32 bytes)
{
    if ((packet == nullptr) || (bytes == 0u) || (bytes > DAGU_WIFI_C2_IPCR_BUF_BYTES) ||
        (gC2.ipcrVa == nullptr)) {
        return false;
    }
    const UINT32 idx = gC2.ulBufIdx % DAGU_WIFI_C2_IPCR_UL_BUFS;

    gC2.ulBufIdx++;
    const UINT32 bufOff = DAGU_WIFI_C2_IPCR_UL_BUFS_OFF + (idx * DAGU_WIFI_C2_IPCR_BUF_BYTES);

    for (UINT32 i = 0u; i < bytes; i++) {
        gC2.ipcrVa[bufOff + i] = packet[i];
    }
    cleanRange(gC2.hal, gC2.ipcrPa + bufOff, bytes);

    const UINT32 at = DAGU_WIFI_C2_IPCR_UL_RING_OFF + (UINT32)(gC2.ulWp - gC2.ulRingDma);
    const UINT64 bufDma = gC2.ulBufDma + ((UINT64)idx * DAGU_WIFI_C2_IPCR_BUF_BYTES);
    const DaguWifiC2Tre tre = daguWifiC2XferTre(bufDma, bytes, true);

    if ((gC2.ulWp < gC2.ulRingDma) ||
        ((gC2.ulWp - gC2.ulRingDma) >= DAGU_WIFI_C2_IPCR_RING_BYTES)) {
        return false;
    }
    arenaPut64(gC2.ipcrVa, at + 0u, tre.ptr);
    arenaPut32(gC2.ipcrVa, at + 8u, tre.dword0);
    arenaPut32(gC2.ipcrVa, at + 12u, tre.dword1);
    cleanRange(gC2.hal, gC2.ipcrPa + at, DAGU_WIFI_C2_TRE_BYTES);

    UINT64 next = 0u;
    if (!daguWifiC2RingNext(gC2.ulRingDma, DAGU_WIFI_C2_IPCR_RING_BYTES, gC2.ulWp, &next)) {
        return false;
    }
    gC2.ulWp = next;
    ringChannel(DAGU_WIFI_C2_MHI_CH_UL, gC2.ulWp);
    gC2.out->qrtrTx++;   // every packet the UL channel took, HELLO and RESUME_TX included
    return true;
}

// Wraps one QMI message in a QRTR data packet addressed to the WLFW server and sends it.
BOOL sendQmi(UINT32 bytes)
{
    const UINTN frameBytes = daguWifiC2QrtrEncodeData(
        gFrame, sizeof(gFrame), DAGU_WIFI_C2_QRTR_LOCAL_NODE, DAGU_WIFI_C2_QRTR_CLIENT_PORT,
        gC2.out->qrtrNode, gC2.out->qrtrPort, gQmi, (UINTN)bytes);

    if (frameBytes == 0u) {
        return false;
    }
    if (!sendUl(gFrame, (UINT32)frameBytes)) {
        return false;
    }
    gC2.out->qmiTx++;
    return true;
}

// ---------------------------------------------------------------------------------------------
// The handshake. Each helper is one transaction; the loop below decides which one runs next.

// One response, already decoded: `respResult` 0 means the firmware accepted the request. A non-zero
// result is recorded as the step it belongs to, so the loop stops on it instead of waiting out an
// otherwise identical timeout.
VOID handleResponse(UINT16 msgId)
{
    const UINT16 result = (UINT16)gC2.respResult;
    const UINT16 error = (UINT16)gC2.respError;
    const BOOL ok = (result == DAGU_WIFI_C2_QMI_RESULT_SUCCESS);

    switch (msgId) {
    case DAGU_WIFI_C2_QMI_IND_REGISTER_REQ:
        gC2.gotIndRegResp = ok;
        if (!ok) {
            gC2.refusedStep = DAGU_WIFI_C2_STEP_IND_REG;
        }
        break;
    case DAGU_WIFI_C2_QMI_HOST_CAP_REQ:
        gC2.gotHostCapResp = ok;
        if (!ok) {
            gC2.refusedStep = DAGU_WIFI_C2_STEP_HOST_CAP;
        }
        break;
    case DAGU_WIFI_C2_QMI_RESPOND_MEM_REQ:
        gC2.gotRespMemResp = ok;
        if (!ok) {
            gC2.refusedStep = DAGU_WIFI_C2_STEP_RESP_MEM;
        }
        break;
    case DAGU_WIFI_C2_QMI_M3_INFO_REQ:
        gC2.gotM3Resp = true;
        if (ok) {
            gC2.out->m3Done = true;
        } else {
            gC2.out->m3Err = ((UINT32)result << 16) | (UINT32)error;
        }
        break;
    case DAGU_WIFI_C2_QMI_CAP_REQ:
        if (!ok) {
            // Parsed by handlePacket() where the TLVs are in hand; a refused CAP has no TLVs worth
            // reading, and `capOk` staying false is what keeps the handshake from moving on.
            gC2.refusedStep = DAGU_WIFI_C2_STEP_CAP;
        }
        break;
    case DAGU_WIFI_C2_QMI_BDF_DOWNLOAD_REQ:
        gC2.bdfInFlight = false;
        if (!ok) {
            gC2.out->bdfErr = ((UINT32)result << 16) | (UINT32)error;
            gC2.bdfPhase = 2u;   // no further chunk: the refusal is this chunk's answer
        }
        break;
    case DAGU_WIFI_C2_QMI_WLAN_MODE_REQ:
        if (ok) {
            gC2.out->missionAck = true;
        } else {
            gC2.out->missionErr = ((UINT32)result << 16) | (UINT32)error;
        }
        break;
    default:
        break;
    }
}

// One received QRTR packet. Returns FALSE only when the caller must stop (a corrupt ring entry).
BOOL handlePacket(const UINT8 *pkt, UINT32 bytes)
{
    DaguWifiC2QrtrHeader hdr;
    const UINT8 *payload = nullptr;
    UINTN payloadBytes = 0u;

    // Counted before the decode, which is the reference's own placement (J716fWcnProbe.cpp:2861): a packet
    // this driver cannot parse is still a packet the firmware sent, and lumping the two together is what
    // makes `rx` unreadable on a console -- a firmware talking to the wrong port would look like silence.
    gC2.out->qrtrRx++;
    if (!daguWifiC2QrtrDecode(pkt, (UINTN)bytes, &hdr, &payload, &payloadBytes)) {
        return true;   // not a packet this driver understands: drop it, do not stop the conversation
    }
    // Flow control first: a data packet that arrived with confirm_rx set has to be confirmed with a
    // RESUME_TX from the port that received it, or the endpoint stops sending after its high-water mark.
    if ((hdr.confirmRx != 0u) && (hdr.type == DAGU_WIFI_C2_QRTR_TYPE_DATA)) {
        // The gate is the packet's *type*, not its destination port. confirm_rx is the endpoint saying "my
        // TX credit is spent; ack this or I stop", and the ack is owed whatever port the payload was for --
        // the reference acks every confirm_rx DATA packet (J716fWcnProbe.cpp:2867-2872) and narrows nothing.
        // An unacked packet is a credit the endpoint never gets back: it keeps sending until the window is
        // gone and then stops for good, which on this board would arrive as "step 9 never answered" with a
        // perfectly healthy-looking rx count. `confirmRx > resumeTx` on the status line is that fault.
        gC2.out->confirmRx++;

        UINT8 frame[64];
        const UINTN n = daguWifiC2QrtrEncodeResumeTx(frame, sizeof(frame), hdr.dstNode, hdr.dstPort,
                                                     hdr.srcNode, hdr.srcPort);

        if ((n != 0u) && sendUl(frame, (UINT32)n)) {
            gC2.out->resumeTx++;
        }
    }
    if (hdr.type == DAGU_WIFI_C2_QRTR_TYPE_HELLO) {
        // The endpoint answered the broadcast HELLO. Reply once, directly, and only then start talking:
        // a NEW_SERVER may arrive before the reply has been digested, which is why this only guards the
        // *reply* and not the server announcement.
        if (!gC2.helloReplied && (hdr.srcNode != DAGU_WIFI_C2_QRTR_LOCAL_NODE)) {
            UINT8 frame[64];
            const UINTN n = daguWifiC2QrtrEncodeHello(frame, sizeof(frame),
                                                       DAGU_WIFI_C2_QRTR_LOCAL_NODE, hdr.srcNode);

            gC2.helloReplied = true;
            gC2.out->qrtrHello = 1u;
            // The reply is a QRTR packet, not a QMI message, so sendUl() is what counts it (qrtrTx);
            // qmiTx stays the QMI-message count and must not absorb the two HELLOs.
            (VOID)((n != 0u) && sendUl(frame, (UINT32)n));
        }
        return true;
    }
    if (hdr.type == DAGU_WIFI_C2_QRTR_TYPE_NEW_SERVER) {
        DaguWifiC2QrtrServer srv;

        if (daguWifiC2QrtrParseNewServer(payload, payloadBytes, &srv) &&
            daguWifiC2QrtrIsWlfw(&srv) && (gC2.out->qrtrPort == 0u)) {
            gC2.out->qrtrNode = srv.node;
            gC2.out->qrtrPort = srv.port;
            gC2.out->qrtrInstance = srv.instance;
            gC2.out->stage = DAGU_WIFI_C2_STEP_SERVER;
        }
        return true;
    }
    if ((hdr.type != DAGU_WIFI_C2_QRTR_TYPE_DATA) ||
        (hdr.dstPort != DAGU_WIFI_C2_QRTR_CLIENT_PORT)) {
        return true;   // another client's traffic, or a control packet this driver does not use
    }

    DaguWifiC2QmiHeader qmi;
    const UINT8 *tlvs = nullptr;
    UINTN tlvBytes = 0u;

    if (!daguWifiC2QmiDecodeHeader(payload, payloadBytes, &qmi, &tlvs, &tlvBytes)) {
        return true;   // a QMI message that does not decode: drop it, the firmware will resend or time out
    }
    gC2.out->qmiRx++;
    gC2.out->respMsg = qmi.msgId;   // what the firmware last said: the one fact a timeout line cannot infer
    if (qmi.cntlFlag == DAGU_WIFI_C2_QMI_TYPE_RESP) {
        UINT16 result = 0xFFFFu;
        UINT16 error = 0xFFFFu;

        (VOID)daguWifiC2QmiParseResult(tlvs, tlvBytes, &result, &error);
        gC2.respResult = result;
        gC2.respError = error;
        if (qmi.msgId == DAGU_WIFI_C2_QMI_CAP_REQ) {
            DaguWifiC2CapInfo cap;

            if (daguWifiC2QmiParseCapResp(tlvs, tlvBytes, &cap)) {
                gC2.out->capOk = true;
                gC2.out->fwVer = cap.fwVersion;
                gC2.out->chipId = cap.chipId;
                gC2.out->chipFamily = cap.chipFamily;
                gC2.out->boardId = cap.boardId;
                gC2.out->socId = cap.socId;
                gC2.out->numMacs = cap.numMacs;
                daguWifiC2Copy((UINT8 *)gC2.out->fwBuild, cap.fwBuildId,
                               sizeof(gC2.out->fwBuild) - 1u);
            } else {
                gC2.refusedStep = DAGU_WIFI_C2_STEP_CAP;
            }
        } else {
            handleResponse(qmi.msgId);
        }
        return true;
    }
    if (qmi.cntlFlag != DAGU_WIFI_C2_QMI_TYPE_IND) {
        return true;
    }
    switch (qmi.msgId) {
    case DAGU_WIFI_C2_QMI_REQUEST_MEM_IND: {
        DaguWifiC2MemRequest segs[DAGU_WIFI_C2_QMI_MEM_SEGS_MAX];
        UINT32 count = 0u;
        BOOL truncated = false;

        if (daguWifiC2QmiParseRequestMem(tlvs, tlvBytes, segs, DAGU_WIFI_C2_QMI_MEM_SEGS_MAX, &count,
                                         &truncated)) {
            gC2.gotReqMem = true;
            gC2.packetTruncated = truncated;
            gC2.out->stage = DAGU_WIFI_C2_STEP_REQ_MEM;
            gC2.out->memSegCount = count;
            // Keep the requests where the answer loop can see them; they live in the arena's static
            // state, not on this stack frame.
            for (UINT32 i = 0u; i < count; i++) {
                gC2.memReq[i] = segs[i];
            }
        }
        return true;
    }
    case DAGU_WIFI_C2_QMI_FW_MEM_READY_IND:
        gC2.out->fwMemReady = true;
        gC2.out->stage = DAGU_WIFI_C2_STEP_MEM_READY;
        return true;
    case DAGU_WIFI_C2_QMI_FW_READY_IND:
        // Not C-2's gate, but the firmware posts it and a line that says `fwrdy` is evidence the
        // conversation is alive on a build where FW_INIT_DONE never arrives.
        gC2.out->fwReady = true;
        return true;
    case DAGU_WIFI_C2_QMI_FW_INIT_DONE_IND:
        gC2.out->fwInitDone = true;
        gC2.out->stage = DAGU_WIFI_C2_STEP_FW_INIT;
        return true;
    default:
        return true;
    }
}

// Drains ring 1 (the data ring) and dispatches every packet the firmware delivered on Ch21. The buffer
// index comes from the TRE the event points at, and the buffer is re-queued immediately: the firmware
// owns the ring's depth, and a buffer the host forgot to return is a receive stall 32 packets later.
VOID drainData(VOID)
{
    DaguWifiC2Tre ev;
    // One ring's worth of events per call, then back to the caller's tick(): the ring is the firmware's
    // own depth (ER1 is 256 elements), so a full ring still drains completely, and a device that keeps
    // re-posting cannot pin the host inside this loop.
    for (UINT32 n = 0u; (n < daguWifiMhiErElements(1u)) && popEvent(1u, &ev); n++) {
        if (!daguWifiC2XferEventOk(&ev, DAGU_WIFI_C2_MHI_CH_DL)) {
            continue;   // not a transfer completion on the IPCR DL channel
        }
        const UINT64 treDma = ev.ptr;

        if ((treDma < gC2.dlRingDma) ||
            ((treDma - gC2.dlRingDma) >= DAGU_WIFI_C2_IPCR_RING_BYTES) ||
            (((treDma - gC2.dlRingDma) % DAGU_WIFI_C2_TRE_BYTES) != 0u)) {
            continue;   // not a TRE of this ring: drop it, never divide it into a buffer index
        }
        const UINT32 treOff = (UINT32)(treDma - gC2.dlRingDma);
        const UINT64 bufDma = arenaGet64(gC2.ipcrVa, DAGU_WIFI_C2_IPCR_DL_RING_OFF + treOff);
        UINT32 bufIdx = 0u;

        if (!daguWifiC2DlBufIndex(bufDma, gC2.dlBufDma, DAGU_WIFI_C2_IPCR_BUF_BYTES,
                                  DAGU_WIFI_C2_IPCR_DL_BUFS, &bufIdx)) {
            continue;   // a buffer address outside the pool: not a buffer this run queued
        }
        const UINT32 bufOff = DAGU_WIFI_C2_IPCR_DL_BUFS_OFF + (bufIdx * DAGU_WIFI_C2_IPCR_BUF_BYTES);
        UINT32 bytes = daguWifiC2TreLen(&ev);

        if (bytes > DAGU_WIFI_C2_IPCR_BUF_BYTES) {
            bytes = DAGU_WIFI_C2_IPCR_BUF_BYTES;
        }
        if (bytes > 0u) {
            // The firmware just wrote this buffer, so the read has to come from the point of coherency.
            cleanRange(gC2.hal, gC2.ipcrPa + bufOff, DAGU_WIFI_C2_IPCR_BUF_BYTES);
            (VOID)handlePacket((const UINT8 *)gC2.ipcrVa + bufOff, bytes);
        }
        (VOID)queueDlBuffer(bufIdx);
    }
}

// Drains ring 0 (control): EE events, state changes and every command completion. C-2 has no interest in
// their payloads beyond the completions startChannel() already judged, but leaving them unacked fills a
// 32-element ring and then the firmware stops posting anything at all.
VOID drainControl(VOID)
{
    DaguWifiC2Tre ev;
    // One ring's worth per call, for the same reason as drainData(): ER0 is 32 elements, and a
    // firmware that floods it must not be able to keep this function from returning.
    for (UINT32 n = 0u; (n < daguWifiMhiErElements(0u)) && popEvent(0u, &ev); n++) {
        // Nothing to record: startChannel() reads this ring itself while it waits, and an EE event here
        // is the firmware's own business. The pop is the acknowledgement.
    }
}

// ---------------------------------------------------------------------------------------------
// The handshake steps.

// Step 6/7: answer REQUEST_MEM_IND out of the Q6 heap, one region per segment, then RESPOND_MEM_REQ.
BOOL answerMemoryRequest(VOID)
{
    DaguWifiC2MemResponse resp[DAGU_WIFI_C2_QMI_MEM_SEGS_MAX];

    gC2.out->stage = DAGU_WIFI_C2_STEP_REQ_MEM;
    if (gC2.out->memSegCount == 0u) {
        return true;   // nothing asked: nothing to answer
    }
    gC2.out->memTotalBytes = 0u;
    for (UINT32 i = 0u; i < gC2.out->memSegCount; i++) {
        UINT64 off = 0u;
        UINT64 dma = 0u;
        const UINT32 status = daguWifiC2Q6Alloc(&gC2.heap, gC2.memReq[i].size, &off, &dma);

        if (status != DAGU_WIFI_C2_ALLOC_OK) {
            // The one honest failure: the firmware asked for more memory than this boot's arena can
            // give (`_ROOM`), or the heap never initialised. A region that *crosses* arena units is
            // not a failure: the firmware is handed IOVA that is contiguous whatever the physical
            // units are, and it is the only writer of these bytes (daguWifiC2Q6Alloc).
            return false;
        }
        // Zero and clean the region *before* its address is published in RESPOND_MEM_REQ: the firmware
        // owns these bytes from the moment it reads that message, so leaving the job to a later phase (or
        // to the assumption that Phase B's arena-wide zero is still coherent) is the host writing firmware
        // DDR after the hand-over. Per unit, because the region crosses them (see the helper).
        zeroAndCleanArenaRange(off, gC2.memReq[i].size);
        UINT64 pa = 0u;

        // The PA is diagnostic only: `arenaLocate` answers FALSE for a region that crosses a unit,
        // which a firmware DDR request may legitimately do, so a spanning region records pa=0 and
        // still gets a correct device address (the response on the wire carries the IOVA, never the PA).
        (VOID)arenaLocate(gC2.b, off, gC2.memReq[i].size, nullptr, &pa);
        resp[i].dma = dma;
        resp[i].pa = pa;
        resp[i].off = off;
        resp[i].size = gC2.memReq[i].size;
        resp[i].type = gC2.memReq[i].type;
        resp[i].restore = 0u;
        gC2.out->memSegs[i].dma = dma;
        gC2.out->memSegs[i].pa = pa;
        gC2.out->memSegs[i].off = off;
        gC2.out->memSegs[i].size = resp[i].size;
        gC2.out->memSegs[i].type = resp[i].type;
        gC2.out->memSegs[i].restore = 0u;
        gC2.out->memTotalBytes += (UINT64)resp[i].size;
    }
    gC2.out->stage = DAGU_WIFI_C2_STEP_RESP_MEM;
    const UINTN n = daguWifiC2QmiBuildRespondMemReq(gQmi, sizeof(gQmi), (UINT16)gC2.txn++,
                                                    resp, gC2.out->memSegCount);

    gC2.sentRespMem = true;
    return (n != 0u) && sendQmi((UINT32)n);
}

// Step 8-11: the BDF chunks. Two files, one seg_id counter each, `total_size` = the file's own length
// (j716f's spelling, and the one that produced `bdf=10 err=0` on this board).
BOOL sendBdfChunk(VOID)
{
    const DaguWifiFirmwareSet *fw = gC2.fw;
    const UINT8 *file = nullptr;
    UINT32 fileBytes = 0u;
    UINT8 bdfType = DAGU_WIFI_C2_QMI_BDF_TYPE_BIN;

    if (gC2.bdfPhase == 0u) {
        file = fw->bdf;
        fileBytes = fw->bdfBytes;
        bdfType = DAGU_WIFI_C2_QMI_BDF_TYPE_ELF;
        gC2.out->stage = DAGU_WIFI_C2_STEP_BDF;
    } else if (gC2.bdfPhase == 1u) {
        file = fw->regdb;
        fileBytes = fw->regdbBytes;
        bdfType = DAGU_WIFI_C2_QMI_BDF_TYPE_REGDB;
        gC2.out->stage = DAGU_WIFI_C2_STEP_REGDB;
    } else {
        return true;
    }
    DaguWifiC2BdfChunk chunk;

    if (!daguWifiC2BdfChunkAt(fileBytes, gC2.bdfOff, bdfType, false, &chunk)) {
        gC2.bdfPhase++;   // this file is done
        gC2.bdfOff = 0u;
        gC2.bdfSeg = 0u;
        return true;
    }
    const UINTN n = daguWifiC2QmiBuildBdfDownloadReq(gQmi, sizeof(gQmi), (UINT16)gC2.txn++, 0u,
                                                     chunk.segId, chunk.totalSize,
                                                     file + chunk.off, chunk.len, chunk.isEnd,
                                                     chunk.bdfType);

    if (n == 0u) {
        return false;
    }
    gC2.bdfOff += (UINT32)chunk.len;
    gC2.bdfSeg++;
    gC2.bdfInFlight = true;
    if (bdfType == DAGU_WIFI_C2_QMI_BDF_TYPE_REGDB) {
        gC2.out->regdbChunks = gC2.bdfSeg;
    } else {
        gC2.out->bdfChunks = gC2.bdfSeg;
    }
    if (!sendQmi((UINT32)n)) {
        return false;
    }
    if (gC2.bdfOff >= fileBytes) {
        gC2.bdfPhase++;
        gC2.bdfOff = 0u;
        gC2.bdfSeg = 0u;
    }
    return true;
}

// Step 12: m3.bin into the arena and M3_INFO_REQ. The copy is the only host *write* C-2 makes into the
// firmware's address space, and it is cleaned line by line before the message that publishes it.
BOOL sendM3(VOID)
{
    const DaguWifiFirmwareSet *fw = gC2.fw;

    gC2.out->stage = DAGU_WIFI_C2_STEP_M3;
    gC2.sentM3 = true;
    if ((fw->m3Bytes == 0u) || (fw->m3 == nullptr) || (gC2.m3Va == nullptr)) {
        // No M3 image: nothing to tell the firmware. The phase then either reaches FW_INIT_DONE on its
        // own (a build whose m3.bin is not needed) or times out with `m3=0` on the line, which is the
        // honest record of what this run had.
        gC2.gotM3Resp = true;
        return true;
    }
    if (fw->m3Bytes > DAGU_WIFI_C2_M3_MAX_BYTES) {
        gC2.out->m3Err = fw->m3Bytes;
        return false;
    }
    for (UINT32 i = 0u; i < fw->m3Bytes; i++) {
        gC2.m3Va[i] = fw->m3[i];
    }
    cleanRange(gC2.hal, gC2.m3Pa, fw->m3Bytes);
    const UINTN n = daguWifiC2QmiBuildM3InfoReq(gQmi, sizeof(gQmi), (UINT16)gC2.txn++, gC2.m3Dma,
                                                fw->m3Bytes);

    return (n != 0u) && sendQmi((UINT32)n);
}

// Step 14: WLAN_MODE_REQ, MISSION. Sent only after FW_INIT_DONE, recorded, never a gate.
BOOL sendMission(VOID)
{
    gC2.out->stage = DAGU_WIFI_C2_STEP_MISSION;
    gC2.sentMode = true;
    const UINTN n = daguWifiC2QmiBuildWlanModeReq(gQmi, sizeof(gQmi), (UINT16)gC2.txn++,
                                                  DAGU_WIFI_C2_QMI_MODE_MISSION);

    return (n != 0u) && sendQmi((UINT32)n);
}

// Advances the handshake by at most one message per loop pass. The order is the design's (§3.2) and it
// is also causal: each `else if` only fires once the previous answer is in hand.
BOOL advanceHandshake(VOID)
{
    if (gC2.out->qrtrPort == 0u) {
        return true;   // still waiting for NEW_SERVER
    }
    if (!gC2.sentIndReg) {
        gC2.sentIndReg = true;
        gC2.out->stage = DAGU_WIFI_C2_STEP_IND_REG;
        const UINTN n = daguWifiC2QmiBuildIndRegisterReq(gQmi, sizeof(gQmi), (UINT16)gC2.txn++);

        return (n != 0u) && sendQmi((UINT32)n);
    }
    if (gC2.out->error != DAGU_WIFI_C2_ERR_NONE) {
        return false;
    }
    if (!gC2.gotIndRegResp) {
        return true;   // a refused IND_REGISTER is caught below; until the answer arrives keep waiting
    }
    if (!gC2.sentHostCap) {
        gC2.sentHostCap = true;
        gC2.out->stage = DAGU_WIFI_C2_STEP_HOST_CAP;
        const BOOL m3 = (gC2.fw->m3Bytes != 0u) && (gC2.fw->m3 != nullptr);
        const UINTN n = daguWifiC2QmiBuildHostCapReq(gQmi, sizeof(gQmi), (UINT16)gC2.txn++, m3);

        return (n != 0u) && sendQmi((UINT32)n);
    }
    if (gC2.gotHostCapResp && gC2.gotReqMem && !gC2.sentRespMem) {
        return answerMemoryRequest();
    }
    if (gC2.sentRespMem && gC2.out->fwMemReady && !gC2.sentCap) {
        // FW_MEM_READY_IND (0x0037) is only ever sent after the firmware has accepted RESPOND_MEM_REQ
        // and brought up its DDR heap; do not stall on a missed/reordered RESPOND_MEM_RESP.
        gC2.sentCap = true;
        gC2.out->stage = DAGU_WIFI_C2_STEP_CAP;
        const UINTN n = daguWifiC2QmiBuildCapReq(gQmi, sizeof(gQmi), (UINT16)gC2.txn++);

        return (n != 0u) && sendQmi((UINT32)n);
    }
    if (!gC2.out->capOk) {
        return true;
    }
    if (gC2.bdfPhase < 2u) {
        if (!gC2.bdfInFlight) {
            return sendBdfChunk();
        }
        return true;   // one chunk in flight: the firmware answers each one before the next
    }
    if (!gC2.sentM3) {
        if (!sendM3()) {
            return false;
        }
        return true;
    }
    if (gC2.out->fwInitDone && !gC2.sentMode) {
        (VOID)sendMission();
        return true;
    }
    return true;
}

// A refusal the handshake itself discovered becomes the step's error, so the record names the
// transaction instead of the timeout that follows it.
VOID judgeRefusals(VOID)
{
    if (gC2.refusedStep != 0u) {
        const UINT32 step = gC2.refusedStep;

        gC2.refusedStep = 0u;
        (VOID)gC2.fail(step, DAGU_WIFI_C2_ERR_QMI);
        return;
    }
    if (gC2.out->bdfErr != 0u) {
        // Which of the two files was refused: the regdb is phase 0 and the ELF is phase 1, and the
        // chunk counters say which one had been sending.
        (VOID)gC2.fail(((gC2.bdfPhase == 1u) || (gC2.out->regdbChunks == 0u))
                           ? DAGU_WIFI_C2_STEP_BDF
                           : DAGU_WIFI_C2_STEP_REGDB,
                       DAGU_WIFI_C2_ERR_BDF);
        return;
    }
    if (gC2.out->m3Err != 0u) {
        (VOID)gC2.fail(DAGU_WIFI_C2_STEP_M3, DAGU_WIFI_C2_ERR_M3);
    }
}

}  // namespace

// ---------------------------------------------------------------------------------------------
// The run.

INT32 daguWifiPhaseC2Run(const DaguWifiHal *hal, const DaguWifiPhaseBResult *phaseB,
                         const DaguWifiPhaseCResult *phaseC, const DaguWifiFirmwareSet *firmware,
                         DaguWifiC2Result *out)
{
    if (out == nullptr) {
        return DAGU_WIFI_C2_ERR_ARG;
    }
    daguWifiC2ResultReset(out);
    if ((hal == nullptr) || (phaseB == nullptr) || (phaseC == nullptr) || (firmware == nullptr)) {
        return out->error = DAGU_WIFI_C2_ERR_ARG;
    }
    if (!daguWifiPhaseCHalComplete(hal)) {
        return out->error = DAGU_WIFI_C2_ERR_ARG;
    }
    out->attempted = true;
    out->arenaSegs = phaseB->arenaSegs;
    out->arenaSegBytes = phaseB->arenaPageBytes;

    // ---- 1. Gate ---------------------------------------------------------------------------
    // C-2 is a conversation with running firmware. Everything it could get wrong with a dead endpoint
    // is a timeout whose line blames QMI, so the phase refuses up front and names C-1 instead.
    if (!phaseC->attempted || (phaseC->error != DAGU_WIFI_C_ERR_NONE) ||
        (phaseC->execEnv != DAGU_WIFI_BHI_EE_AMSS)) {
        return out->error = DAGU_WIFI_C2_ERR_GATE;
    }

    // ---- 2. Arena v2 -----------------------------------------------------------------------
    // The plan is C-1's own arithmetic, rebuilt from the same record: it is what tells this file where
    // the meta block (and therefore the MHI context array) is, in either arena shape.
    windowsClear(&gC2.w);
    gC2.hal = hal;
    gC2.b = phaseB;
    gC2.out = out;
    gC2.fw = firmware;
    gC2.ticks = 0u;
    gC2.txn = 1u;
    gC2.bdfPhase = 0u;
    gC2.bdfOff = 0u;
    gC2.bdfSeg = 0u;
    gC2.bdfInFlight = false;
    gC2.sentIndReg = false;
    gC2.gotIndRegResp = false;
    gC2.sentHostCap = false;
    gC2.gotHostCapResp = false;
    gC2.gotReqMem = false;
    gC2.sentRespMem = false;
    gC2.gotRespMemResp = false;
    gC2.sentCap = false;
    gC2.sentM3 = false;
    gC2.gotM3Resp = false;
    gC2.sentMode = false;
    gC2.helloReplied = false;
    gC2.packetTruncated = false;
    gC2.respResult = 0xFFFFu;
    gC2.respError = 0xFFFFu;
    gC2.ulBufIdx = 0u;

    if ((phaseB->dmaBase == 0u) || (phaseB->arenaSegs == 0u) || (phaseB->arenaPageBytes == 0u)) {
        return out->error = DAGU_WIFI_C2_ERR_ARENA;
    }
    if (!daguWifiArenaPlanBuild(phaseB, firmware->amssBytes, &gC2.plan) || !gC2.plan.ok ||
        (gC2.plan.ctxVa == nullptr) || (gC2.plan.ctxDma == 0u)) {
        return out->error = DAGU_WIFI_C2_ERR_ARENA;
    }
    // The one address C-2 must not guess: the MHI context array C-1 handed the firmware through
    // CCABAP/ECABAP/CRCBAP. C-2 writes the two channel contexts and the ring pointers *into* it, so a
    // plan that derives a different block than C-1 programmed would be writing into memory the
    // firmware never reads -- a conversation with nobody, and one that would time out as if the
    // endpoint were dead. The record and the plan are two derivations of the same arithmetic, so they
    // have to agree, and a disagreement is refused here rather than debugged later.
    if ((phaseC->ctxPa != 0u) &&
        ((phaseC->ctxPa != gC2.plan.ctxPa) || (phaseC->ctxDma != gC2.plan.ctxDma) ||
         (phaseC->tablePa != gC2.plan.tablePa) || (phaseC->sinkPa != gC2.plan.sinkPa))) {
        return out->error = DAGU_WIFI_C2_ERR_ARENA;
    }
    const UINT64 arenaBytes = (UINT64)phaseB->arenaSegs * (UINT64)phaseB->arenaPageBytes;

    if (arenaBytes < (UINT64)DAGU_WIFI_C2_ARENA_MIN_BYTES) {
        // 32 MiB is the reference's floor (J716fWcnProbe.cpp:2776-2779): the heap has to hold the
        // firmware's DDR and CALDB regions plus the m3 image with room to spare.
        return out->error = DAGU_WIFI_C2_ERR_ARENA;
    }
    out->arenaOk = true;

    // The two fixed regions this file touches with the CPU. Both start on a 512 KiB boundary, which is
    // the finest arena unit, so "fits one segment" is a property of the layout and not a hope.
    //
    // The m3 probe uses the image's own length when there is one; the *locate* length when there is
    // none is one 512 KiB unit, not the 1 MiB reservation: 7 MiB is a whole number of units (unit 14 in
    // the 512 KiB shape), and a 1 MiB range would cross into unit 15 and be refused -- turning a missing
    // m3.bin into DAGU_WIFI_C2_ERR_ARENA instead of the m3 step's own outcome. The reservation is still
    // cleaned at its full 1 MiB below; this call only needs one linear host view.
    if (!arenaLocate(phaseB, DAGU_WIFI_C2_IPCR_OFF, DAGU_WIFI_C2_IPCR_BYTES, &gC2.ipcrVa, &gC2.ipcrPa) ||
        !arenaLocate(phaseB, DAGU_WIFI_C2_M3_OFF,
                     (firmware->m3Bytes != 0u) ? firmware->m3Bytes : DAGU_WIFI_ARENA_SEG_BYTES,
                     &gC2.m3Va, &gC2.m3Pa)) {
        return out->error = DAGU_WIFI_C2_ERR_ARENA;
    }
    // The Q6 heap. Its ceiling is the arena's end *unless* C-1's meta block (the vector table and the
    // 32 KiB context array the firmware reads in place) lives above the heap's base -- which is what a
    // fragmented arena does, because C-1 puts the block in the last unit. The heap never hands out the
    // context array: the firmware's DDR/CALDB regions are reachable only through the IOVA window, so a
    // region that overlapped the block would be a region the firmware writes into its own contexts.
    // In units, because that is how the heap is described: the whole arena, or all of it but the unit
    // C-1's meta block occupies.
    UINT32 heapSegs = phaseB->arenaSegs;
    const UINT64 metaOff = ((UINT64)phaseB->arenaSegs - 1u) * (UINT64)phaseB->arenaPageBytes;

    if ((gC2.plan.tablePa - phaseB->arenaPa[phaseB->arenaSegs - 1u]) == 0u) {
        if ((metaOff >= (UINT64)DAGU_WIFI_C2_HEAP_OFF) && (metaOff < arenaBytes)) {
            heapSegs = phaseB->arenaSegs - 1u;
        }
    }
    // The heap is given the arena's *real* geometry -- never a single fake unit -- so its record says
    // what the memory behind it is (128 x 512 KiB on the ladder's first rung, one 8 MiB unit on the v1
    // arena, and the last unit dropped when C-1's meta block sits there). A region may cross those
    // units: the firmware's DDR/CALDB regions are pure firmware DDR,
    // the host CPU never fills them, and the address the firmware is handed is one contiguous IOVA
    // range (dmaBase + offset) because the SMMU maps unit i at dmaBase + i*segBytes. That is why
    // daguWifiC2Q6Alloc has no per-unit refusal -- this phase is the caller that never needs it.
    if (!daguWifiC2Q6HeapInit(&gC2.heap, heapSegs, phaseB->arenaPageBytes, phaseB->dmaBase)) {
        return out->error = DAGU_WIFI_C2_ERR_ARENA;
    }
    out->heapOk = true;

    // ---- 3. Map BAR0 ----------------------------------------------------------------------
    if (!mapWindow(hal, &gC2.w, DAGU_WIFI_WIN_BAR0, daguWifiBarBase(phaseB->bar0Assigned),
                   phaseB->bar0Size, true)) {
        return out->error = DAGU_WIFI_C2_ERR_ARG;
    }
    gC2.chdb = phaseB->mhiChdb;
    gC2.erdb = phaseB->mhiErdb;
    if ((gC2.chdb == 0u) || (gC2.erdb == 0u) ||
        ((gC2.chdb + (8u * DAGU_WIFI_C2_MHI_CH_DL)) > phaseB->bar0Size) ||
        ((gC2.erdb + (8u * DAGU_WIFI_MHI_EV_RINGS)) > phaseB->bar0Size)) {
        // Phase B read these live from the chip and its own layout judgement accepted them; a record
        // whose offsets are zero or past BAR0 is not a record this phase can ring a doorbell through.
        unmapAll(hal, &gC2.w);
        return out->error = DAGU_WIFI_C2_ERR_MHI;
    }

    // ---- 4. Rings ------------------------------------------------------------------------
    // The IPCR layout is fixed: UL ring at 0x0, DL ring at 0x1000, 32 DL buffers at 0x10000 and 16 UL
    // buffers at 0x50000, all inside the region the arena maps at 0x600000. Zeroing it removes whatever
    // the previous boot left there: the firmware reads a TRE the moment the doorbell lands.
    for (UINT32 i = 0u; i < DAGU_WIFI_C2_IPCR_BYTES; i++) {
        gC2.ipcrVa[i] = 0u;
    }
    cleanRange(hal, gC2.ipcrPa, DAGU_WIFI_C2_IPCR_BYTES);

    gC2.ipcrDma = phaseB->dmaBase + DAGU_WIFI_C2_IPCR_OFF;
    gC2.m3Dma = phaseB->dmaBase + DAGU_WIFI_C2_M3_OFF;
    gC2.ulRingDma = gC2.ipcrDma + DAGU_WIFI_C2_IPCR_UL_RING_OFF;
    gC2.dlRingDma = gC2.ipcrDma + DAGU_WIFI_C2_IPCR_DL_RING_OFF;
    gC2.ulBufDma = gC2.ipcrDma + DAGU_WIFI_C2_IPCR_UL_BUFS_OFF;
    gC2.dlBufDma = gC2.ipcrDma + DAGU_WIFI_C2_IPCR_DL_BUFS_OFF;
    gC2.ulWp = gC2.ulRingDma;
    gC2.dlWp = gC2.dlRingDma;
    gC2.cmdWp = gC2.plan.ctxDma + daguWifiMhiCmdRingOff();

    // The event rings' read pointers: the device's own (ctx+28) is where the host starts, and the ack
    // (ctx+36 + ERDB) is set one element behind it, which is the state C-1 programmed at M0 and the
    // state the reference re-establishes before it starts talking (J716fWcnProbe.cpp:2562-2575).
    for (UINT32 ring = 0u; ring < DAGU_WIFI_MHI_EV_RINGS; ring++) {
        const UINT32 evOff = daguWifiMhiCtxEvOff() + (ring * DAGU_WIFI_MHI_CTX_BYTES);
        const UINT64 ringDma = gC2.plan.ctxDma + daguWifiMhiErRingOff(ring);
        const UINT64 ringBytes = daguWifiMhiErBytes(ring);
        UINT64 devRp = arenaGet64((volatile UINT8 *)ctxBlockVa(), evOff + 28u);

        if ((devRp < ringDma) || (devRp >= (ringDma + ringBytes)) ||
            (((devRp - ringDma) % (UINT64)DAGU_WIFI_C2_TRE_BYTES) != 0u)) {
            devRp = ringDma;
        }
        gC2.erRp[ring] = devRp;
        const UINT64 ack = (devRp == ringDma) ? ((ringDma + ringBytes) - DAGU_WIFI_C2_TRE_BYTES)
                                              : (devRp - DAGU_WIFI_C2_TRE_BYTES);
        arenaPut64((volatile UINT8 *)ctxBlockVa(), evOff + 36u, ack);
        ctxClean(evOff + 36u, 8u);
        regWrite64(hal, gC2.bar(), gC2.erdb + (8u * ring), ack);
    }

    // ---- 5. (a) START_CHAN ----------------------------------------------------------------
    out->stage = DAGU_WIFI_C2_STEP_START_CHANS;
    if (!setupChannel(DAGU_WIFI_C2_MHI_CH_UL, DAGU_WIFI_MHI_CH_TYPE_OUTBOUND, gC2.ulRingDma) ||
        !setupChannel(DAGU_WIFI_C2_MHI_CH_DL, DAGU_WIFI_MHI_CH_TYPE_INBOUND, gC2.dlRingDma)) {
        unmapAll(hal, &gC2.w);
        return out->error = DAGU_WIFI_C2_ERR_ARENA;
    }
    out->cmd20 = startChannel(DAGU_WIFI_C2_MHI_CH_UL);
    out->cmd21 = startChannel(DAGU_WIFI_C2_MHI_CH_DL);
    if ((out->cmd20 != DAGU_WIFI_C2_MHI_EV_CC_SUCCESS) ||
        (out->cmd21 != DAGU_WIFI_C2_MHI_EV_CC_SUCCESS)) {
        unmapAll(hal, &gC2.w);
        return out->error = DAGU_WIFI_C2_ERR_MHI;
    }

    // ---- 6. (b) the DL buffers ------------------------------------------------------------
    // 32 buffers, one burst: the firmware may send a NEW_SERVER the moment a QRTR HELLO lands, and a
    // ring with no buffer posted is a packet it cannot deliver.
    for (UINT32 i = 0u; i < DAGU_WIFI_C2_IPCR_DL_BUFS; i++) {
        if (!queueDlBuffer(i)) {
            unmapAll(hal, &gC2.w);
            return out->error = DAGU_WIFI_C2_ERR_ARENA;
        }
    }

    // ---- 7. (c) QRTR HELLO ----------------------------------------------------------------
    out->stage = DAGU_WIFI_C2_STEP_HELLO;
    {
        UINT8 frame[64];
        const UINTN n = daguWifiC2QrtrEncodeHello(frame, sizeof(frame), DAGU_WIFI_C2_QRTR_LOCAL_NODE,
                                                   DAGU_WIFI_C2_QRTR_NODE_BCAST);

        if ((n == 0u) || !sendUl(frame, (UINT32)n)) {
            unmapAll(hal, &gC2.w);
            return out->error = DAGU_WIFI_C2_ERR_QRTR;
        }
    }

    // ---- 8. (d)-(j) the loop ---------------------------------------------------------------
    // One pass: drain both event rings, then advance the handshake by one message. The loop ends on
    // FW_INIT_DONE (the criterion), on a refusal, or when the 15 s budget runs out.
    for (;;) {
        drainControl();
        drainData();
        judgeRefusals();
        if (out->error != DAGU_WIFI_C2_ERR_NONE) {
            break;
        }
        if (!advanceHandshake() && (out->error == DAGU_WIFI_C2_ERR_NONE)) {
            // advanceHandshake() returns FALSE only for a *step* failure it could not classify; the
            // allocator's failure is the memory one, everything else is the QMI conversation.
            if (out->stage == DAGU_WIFI_C2_STEP_REQ_MEM) {
                (VOID)gC2.fail(out->stage, DAGU_WIFI_C2_ERR_MEM);
            } else if (out->error == DAGU_WIFI_C2_ERR_NONE) {
                (VOID)gC2.fail(out->stage, DAGU_WIFI_C2_ERR_QMI);
            }
            break;
        }
        if ((out->qrtrPort == 0u) && (out->qrtrHello == 0u) &&
            ((out->stage == DAGU_WIFI_C2_STEP_IDLE) || (out->stage == DAGU_WIFI_C2_STEP_START_CHANS) ||
             (out->stage == DAGU_WIFI_C2_STEP_HELLO))) {
            // Nothing has answered the HELLO yet. A QRTR endpoint that never answers is not a QMI bug,
            // so the stage stays at HELLO and the timeout names it.
            out->stage = DAGU_WIFI_C2_STEP_HELLO;
        }
        if (out->fwInitDone && gC2.sentMode && (out->missionAck || (out->missionErr != 0u))) {
            break;   // the bonus answered: nothing left to wait for
        }
        if (out->fwInitDone && gC2.sentMode && (gC2.ticks >= (kC2Ticks / 4u))) {
            break;   // a mission request that is never answered is not worth four seconds of silence
        }
        if (!gC2.tick()) {
            break;
        }
    }

    // ---- 9. Verdict ------------------------------------------------------------------------
    if (out->error == DAGU_WIFI_C2_ERR_NONE) {
        if (!out->fwInitDone) {
            // The stage names the wait that was running: a HELLO nobody answered, a server that was
            // never announced, a CAP that never came back, or the firmware's own init indication.
            const UINT32 stage = (out->stage == DAGU_WIFI_C2_STEP_IDLE) ? DAGU_WIFI_C2_STEP_HELLO
                                                                        : out->stage;
            // A conversation that never got a WLFW server is a QRTR failure and says so: -84 names the
            // *transport* the next bring-up round has to look at, while -90 would only say "15 s".
            const INT32 error = ((out->qrtrPort == 0u) && (stage <= DAGU_WIFI_C2_STEP_SERVER))
                                    ? DAGU_WIFI_C2_ERR_QRTR
                                    : DAGU_WIFI_C2_ERR_TIMEOUT;

            (VOID)gC2.fail(stage, error);
        } else if (!gC2.sentMode) {
            // FW_INIT_DONE arrived on a pass where the mission request was still ahead of us. It is
            // still a success: the criterion is satisfied, and the bonus gets its own short wait.
            (VOID)sendMission();
            for (UINT32 i = 0u; (i < 40u) && !out->missionAck && (out->missionErr == 0u); i++) {
                drainControl();
                drainData();
                if (!gC2.tick()) {
                    break;
                }
            }
            out->stage = DAGU_WIFI_C2_STEP_DONE;
        } else {
            out->stage = DAGU_WIFI_C2_STEP_DONE;
        }
    }
    unmapAll(hal, &gC2.w);
    return out->error;
}

// =============================================================================================
// Kernel binding: the `wifi.phasec2` console surface and the HAL hooks C-2 needs. Excluded from the
// host build, which calls daguWifiPhaseC2Run() directly.
// =============================================================================================
#if !defined(DAGU_WIFI_HOSTED)

namespace {

// One mapping (BAR0) plus the once-per-boot bit. Plain .bss, no constructor.
struct C2PhaseState {
    IOMemoryMap     *maps[DAGU_WIFI_WIN_COUNT];
    DaguWifiC2Result result;
    UINT32           run;
    UINT32           init;
};

C2PhaseState gC2Phase;

BOOL kernelMap(VOID *ctx, UINT32 window, UINT64 phys, UINT32 size, volatile UINT32 **va)
{
    C2PhaseState *state = static_cast<C2PhaseState *>(ctx);

    if ((state == nullptr) || (va == nullptr) || (window >= DAGU_WIFI_WIN_COUNT)) {
        return false;
    }
    IOMemoryDescriptor *memory = IOMemoryDescriptor::withPhysicalAddress(
        (IOPhysicalAddress)phys, (IOByteCount)size, kIODirectionNone);
    if (memory == nullptr) {
        return false;
    }
    IOMemoryMap *mapping = memory->map(kIOMapAnywhere | kIOMapInhibitCache);
    memory->release();
    if (mapping == nullptr) {
        return false;
    }
    volatile UINT32 *base = reinterpret_cast<volatile UINT32 *>(mapping->getVirtualAddress());
    if (base == nullptr) {
        mapping->release();
        return false;
    }
    state->maps[window] = mapping;
    *va = base;
    return true;
}

VOID kernelUnmap(VOID *ctx, UINT32 window)
{
    C2PhaseState *state = static_cast<C2PhaseState *>(ctx);

    if ((state == nullptr) || (window >= DAGU_WIFI_WIN_COUNT)) {
        return;
    }
    if (state->maps[window] != nullptr) {
        state->maps[window]->release();
        state->maps[window] = nullptr;
    }
}

UINT32 kernelRead32(VOID *, volatile UINT32 *base, UINT32 offset)
{
    return (base == nullptr) ? 0u : base[offset / 4u];
}

VOID kernelWrite32(VOID *, volatile UINT32 *base, UINT32 offset, UINT32 value)
{
    if (base == nullptr) {
        return;
    }
    base[offset / 4u] = value;
    // Every store must have left the CPU before the next access: a doorbell that is rung before the
    // TRE it points at has drained is the one race this phase can lose silently.
    __asm__ volatile("dsb sy" ::: "memory");
}

VOID kernelDelayUs(VOID *, UINT32 us)
{
    IODelay(us);
}

VOID kernelSleepMs(VOID *, UINT32 ms)
{
    IOSleep(ms);
}

// XNU pmap symbols. phystokv() is the kernel's linear alias of the DRAM window
// [gPhysBase, gPhysBase + gPhysSize); a page outside it has no alias and phystokv panics on it, so
// kernelFlush() tests the range first. The same three declarations, for the same reason, are in
// DaguWifiPhaseB.cpp:76-82, DaguWifiPhaseC.cpp:75-82 and package/Audio/hal/DaguAudioService.cpp.
extern "C" UINTN phystokv(UINT64 pa);
extern "C" UINT64 gPhysBase;
extern "C" UINT64 gPhysSize;

// Clean [pa, pa + bytes) to the point of coherency: `dc civac` + `dsb sy` over the kernel's linear
// alias, the same sequence DaguWifiPhaseB.cpp/PhaseC.cpp run on this kernel (and
// package/Audio/dsp/DaguAdspLoad.cpp:cleanToPoc() before them). A TRE, a ring pointer or the m3 image
// that is still in a dirty cache line is a firmware that reads the previous boot's memory.
VOID kernelFlush(VOID *, UINT64 pa, UINT32 bytes)
{
    if ((pa == 0u) || (bytes == 0u) ||
        ((pa & (UINT64)(DAGU_WIFI_PT_PAGE_BYTES - 1u)) != 0u)) {
        return;
    }
    UINT64 ctr = 0u;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const UINTN line = (UINTN)4u << ((UINT32)(ctr >> 16) & 15u);

    if ((line == 0u) || (line > (UINTN)DAGU_WIFI_PT_PAGE_BYTES)) {
        return;
    }
    for (UINT64 offset = 0u; offset < (UINT64)bytes; offset += (UINT64)DAGU_WIFI_PT_PAGE_BYTES) {
        const UINT64 page = pa + offset;

        if ((page < gPhysBase) || ((page - gPhysBase) >= gPhysSize)) {
            continue;
        }
        const ADDRESS alias = (ADDRESS)phystokv(page);

        if (alias == 0u) {
            continue;
        }
        for (ADDRESS at = alias; at < alias + (ADDRESS)DAGU_WIFI_PT_PAGE_BYTES; at += line) {
            __asm__ volatile("dc civac, %0" ::"r"(at) : "memory");
        }
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

// Open this module's own I/W/E bits without disturbing a sibling TAG_WIFI sub-module, then let
// dagu-log-wifi-{v,d,i,w,e} override per level -- the package/Common DebugUtil v2 contract.
VOID openLogBits(VOID)
{
    constexpr UINT64 kOwn = DEBUGUTIL_SUB_BIT(WIFI_CORE);
    constexpr UINT32 kLevels = MASK_I | MASK_W | MASK_E;

    for (UINT32 lvl = LVL_V; lvl < LVL_COUNT; lvl++) {
        if ((kLevels & (1u << lvl)) == 0u) {
            continue;
        }
        const LevelIdx level = static_cast<LevelIdx>(lvl);
        DebugUtil::SetMask(TAG_WIFI, level, DebugUtil::GetMask(TAG_WIFI, level) | kOwn);
    }
    DebugUtil::ApplyBootArgs(TAG_WIFI, MASK_ALL);
}

VOID emitLine(VOID (*emit)(VOID *ctx, const CHAR8 *str), VOID *ctx, const CHAR8 *text)
{
    if ((emit == nullptr) || (text == nullptr)) {
        return;
    }
    emit(ctx, text);
    emit(ctx, "\r\n");
}

VOID logAndEmit(VOID (*emit)(VOID *ctx, const CHAR8 *str), VOID *ctx)
{
    const DaguWifiC2Result &r = gC2Phase.result;
    CHAR8 line[DAGU_WIFI_C2_LINE_MAX];
    CHAR8 text[DAGU_WIFI_C2_LINE_MAX + 24];
    DaguWifiText t;

    daguWifiFormatPhaseC2Result(&r, line, sizeof(line));
    if (daguWifiC2Succeeded(&r)) {
        LOG_INFO(TAG_WIFI, WIFI_CORE, "phase C2 %s\n", line);
        daguWifiTextReset(&t, text, sizeof(text));
        daguWifiTextAppend(&t, "[wifi] phase C2 ok ");
        daguWifiTextAppend(&t, line);
        emitLine(emit, ctx, text);
        return;
    }
    LOG_ERROR(TAG_WIFI, WIFI_CORE, "phase C2 failed %s\n", line);
    daguWifiTextReset(&t, text, sizeof(text));
    daguWifiTextAppend(&t, "[wifi] phase C2 failed ");
    daguWifiTextAppend(&t, line);
    emitLine(emit, ctx, text);
    // The second line only exists for a failure, and it is the one thing the record cannot say: which
    // handshake was running, in words, plus the QMI result the firmware answered with when it was not 0.
    {
        CHAR8 why[DAGU_WIFI_C2_LINE_MAX];
        DaguWifiText w;

        daguWifiTextReset(&w, why, sizeof(why));
        daguWifiTextAppend(&w, "at step ");
        daguWifiTextAppendUint(&w, r.stage, 1u);
        daguWifiTextAppend(&w, " (");
        daguWifiTextAppend(&w, daguWifiC2StepName(r.stage));
        daguWifiTextAppend(&w, ") err=");
        daguWifiTextAppendInt(&w, r.error);
        // The two facts a stalled handshake cannot otherwise state: what the firmware last said, and whether
        // it is holding an unacked TX credit (confirmRx > resumeTx is a flow-control stall, not a timeout).
        daguWifiTextAppend(&w, " rmsg=0x");
        daguWifiTextAppendHex(&w, r.respMsg, 4u);
        daguWifiTextAppend(&w, " cres=");
        daguWifiTextAppendUint(&w, r.confirmRx, 1u);
        daguWifiTextAppendChar(&w, '/');
        daguWifiTextAppendUint(&w, r.resumeTx, 1u);
        if ((r.stage == DAGU_WIFI_C2_STEP_REGDB) && (r.bdfErr != 0u)) {
            daguWifiTextAppend(&w, " regdb refused");
        }
        if (!r.arenaOk) {
            daguWifiTextAppend(&w, " arena=");
            daguWifiTextAppendUint(&w, r.arenaSegs, 1u);
            daguWifiTextAppendChar(&w, 'x');
            daguWifiTextAppendUint(&w, r.arenaSegBytes >> 10, 1u);
            daguWifiTextAppend(&w, "K (needs >= 32 MiB)");
        }
        if (!r.heapOk) {
            daguWifiTextAppend(&w, " the Q6 heap was never initialised");
        }
        LOG_ERROR(TAG_WIFI, WIFI_CORE, "%s\n", why);
        emitLine(emit, ctx, why);
    }
}

}  // namespace

extern "C" VOID dagu_wifi_phase_c2_execute(const DaguWifiPhaseAResult *phaseA,
                                           const DaguWifiPhaseBResult *phaseB,
                                           const DaguWifiPhaseCResult *phaseC,
                                           VOID (*emit)(VOID *ctx, const CHAR8 *str), VOID *ctx)
{
    (VOID)phaseA;   // Phase A is C-1's gate, not C-2's: this phase starts from a running firmware

    if (__atomic_exchange_n(&gC2Phase.run, 1u, __ATOMIC_ACQ_REL) != 0u) {
        // One attempt per boot, for the same reason Phase B and C-1 have one: a second attempt would
        // re-program channel contexts and re-send a BDF against a firmware that has already run, which
        // is a second variable in an experiment that is supposed to have one.
        CHAR8 line[DAGU_WIFI_C2_LINE_MAX];
        daguWifiFormatPhaseC2Result(&gC2Phase.result, line, sizeof(line));
        emitLine(emit, ctx, "[wifi] phase C2 already attempted on this boot; reporting that result");
        emitLine(emit, ctx, line);
        return;
    }
    if (__atomic_load_n(&gC2Phase.init, __ATOMIC_ACQUIRE) == 0u) {
        openLogBits();
        __atomic_store_n(&gC2Phase.init, 1u, __ATOMIC_RELEASE);
    }

    DaguWifiHal hal;
    hal.ctx = &gC2Phase;
    hal.map = kernelMap;
    hal.unmap = kernelUnmap;
    hal.read32 = kernelRead32;
    hal.write32 = kernelWrite32;
    hal.delayUs = kernelDelayUs;
    hal.sleepMs = kernelSleepMs;
    hal.flush = kernelFlush;
    // C-2 allocates nothing: the arena, the Q6 heap it carves regions out of, and every ring are Phase
    // B's. The two hooks stay null so an edit that tries to allocate here fails the completeness gate
    // instead of quietly growing the archive's footprint.
    hal.allocDma = nullptr;
    hal.freeDma = nullptr;
    hal.mapWc = kernelMap;

    const DaguWifiFirmwareSet firmware = daguWifiFirmwareFromImage();

    LOG_DEBUG(TAG_WIFI, WIFI_CORE, "phase C2 start m3=0x%X bdf=0x%X regdb=0x%X arena=0x%X segs=%u\n",
              firmware.m3Bytes, firmware.bdfBytes, firmware.regdbBytes, phaseB ? phaseB->arenaBytes : 0u,
              phaseB ? phaseB->arenaSegs : 0u);

    (VOID)daguWifiPhaseC2Run(&hal, phaseB, phaseC, &firmware, &gC2Phase.result);
    logAndEmit(emit, ctx);
}

extern "C" const DaguWifiC2Result *dagu_wifi_phase_c2_status(VOID)
{
    return &gC2Phase.result;
}

#endif /* !DAGU_WIFI_HOSTED */

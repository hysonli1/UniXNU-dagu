// SPDX-License-Identifier: BSD-2-Clause-Patent
// dagu QCA6390 Wi-Fi Phase C: the firmware handover, decision half.
//
// Phase A brought PCIe0 up and read the endpoint. Phase B made the endpoint *legal* to master
// (private stage-1 bank, identity-mapped arena, BAR0, MHI first read) while keeping BUS_MASTER
// clear. Phase C is the first phase allowed to let the endpoint reach memory, and C-1 is the part
// that needs no protocol stack at all:
//
//   C1-0  chip-internal register window + the 9-step qca6390ChipPowerUp (its own PBL reset)
//   C1-1  BUS_MASTER on -- only after *this* run re-read SMR/S2CR/PARF
//   C1-2  BHI: 512 KiB of amss20.bin (the SBL) at seg[0], doorbell, BHI_STATUS == SUCCESS
//   C1-3  MHI contexts in the arena, M0, wait for EE == SBL
//   C1-4  BHIe: the whole 4,352,144-byte image as 9 segments + a 144-byte vector table,
//         TXVECSTATUS == SUCCESS
//   C1-5  wait for EE == AMSS (mission mode)
//
// Everything here is a pure transformation of its arguments, exactly like DaguWifiPhaseB.h: the
// arena plan, the vector-table construction, the transfer-state judgement and the formatters are
// functions here so `package/Wifi/tests` can drive them against a fake device, and DaguWifiPhaseC.cpp
// owns only the order of the register accesses. Design: _work/modules/wifi/phase-c-design.md.
//
// Three rules this header exists to make checkable:
//   1. The firmware bytes are never parsed. `amss20.bin` is an ELF the SBL decodes; the host copies
//      it verbatim into 512 KiB segments and cleans them. `m3.bin`/`regdb.bin` are not even ELF.
//   2. The BHIe vector table comes out of one function with one arithmetic, so "9 entries, the last
//      157,840 bytes" is a unit test and not a claim.
//   3. A transfer state of 0xFFFFFFFF is "no answer yet", never "failure": the endpoint's PCIe core
//      resets itself between SBL and AMSS (phase-c-design.md F14) and a full-ones read is that
//      moment, not an error.
#ifndef DAGU_WIFI_PHASE_C_H
#define DAGU_WIFI_PHASE_C_H

#include "types.h"

#include "DaguWifiCore.h"
#include "DaguWifiPhaseA.h"
#include "DaguWifiPhaseB.h"

// ---------------------------------------------------------------------------------------------
// Stages, numbered from 1 like A's and B's so a zeroed record reads as "never ran".
#define DAGU_WIFI_C_STAGE_IDLE    0u
#define DAGU_WIFI_C_STAGE_GATE    1u   // A's and B's records inspected; nothing touched yet
#define DAGU_WIFI_C_STAGE_LAYOUT  2u   // arena plan: segments, vector table, context block, sink
#define DAGU_WIFI_C_STAGE_MAP     3u   // BAR0 + config space + SMMU + PARF mapped for this run
#define DAGU_WIFI_C_STAGE_ROM     4u   // C1-0: window arithmetic + qca6390ChipPowerUp
#define DAGU_WIFI_C_STAGE_MASTER  5u   // C1-1: BUS_MASTER, after this run's SMR/S2CR/PARF re-read
#define DAGU_WIFI_C_STAGE_SBL     6u   // C1-2: BHI SBL 512 KiB
#define DAGU_WIFI_C_STAGE_CTX     7u   // C1-3: MHI contexts + M0, wait EE == SBL
#define DAGU_WIFI_C_STAGE_BHIE    8u   // C1-4: BHIe vector table, wait TXVECSTATUS == SUCCESS
#define DAGU_WIFI_C_STAGE_MISSION 9u   // C1-5: wait EE == AMSS
#define DAGU_WIFI_C_STAGE_DONE    10u

// Errors. Their own range again (-60..-70), so `cerr=-62` is never mistaken for a Phase B number.
#define DAGU_WIFI_C_ERR_NONE      (0)
#define DAGU_WIFI_C_ERR_ARG       (-60)  // null record or an incomplete HAL
#define DAGU_WIFI_C_ERR_GATE      (-61)  // Phase A not at L0, or Phase B did not end with berr=0
#define DAGU_WIFI_C_ERR_LAYOUT    (-62)  // the arena cannot hold the image / the meta block / a sink
#define DAGU_WIFI_C_ERR_FIRMWARE  (-63)  // no amss20.bin compiled in, or it is not a whole SBL
#define DAGU_WIFI_C_ERR_MAP       (-64)  // a window this phase needs could not be mapped
#define DAGU_WIFI_C_ERR_ROM       (-65)  // C1-0: the chip did not answer/accept its own reset
#define DAGU_WIFI_C_ERR_MASTER    (-66)  // C1-1: the round's SMR/S2CR/PARF did not hold, or
                                         //       the command-register readback did not stick
#define DAGU_WIFI_C_ERR_SBL       (-67)  // C1-2: BHI_STATUS went ERROR, or the SBL never arrived
#define DAGU_WIFI_C_ERR_CTX       (-68)  // C1-3: MHI never became READY, or EE never said SBL
#define DAGU_WIFI_C_ERR_BHIE      (-69)  // C1-4: BHIe transfer ERROR / never completed
#define DAGU_WIFI_C_ERR_MISSION   (-70)  // C1-5: EE never reached AMSS inside the budget

// Where a run, or a step, gave up. A bitmask, because two of these can be true at once (the SBL
// completed and the execution environment never moved) and the line should say so.
#define DAGU_WIFI_C_FAIL_NONE        ((UINT32)0u)
#define DAGU_WIFI_C_FAIL_LINK_DOWN   BIT(0)   // a status register read 0xFFFFFFFF throughout
#define DAGU_WIFI_C_FAIL_BHI_STATE   BIT(1)   // BHI_STATUS answered ERROR
#define DAGU_WIFI_C_FAIL_BHI_STUCK   BIT(2)   // BHI_STATUS never left PENDING
#define DAGU_WIFI_C_FAIL_EE_SBL      BIT(3)   // EE never left PBL/EDL after the SBL handover
#define DAGU_WIFI_C_FAIL_MHI_READY   BIT(4)   // MHI never became ready: READY never set, or
                                              // MHICTRL.RESET never cleared. Both belong to the same
                                              // state -- the reference's WaitReady wants them together
                                              // (J716fMhiBoot.c:139-141), and a chip still holding
                                              // itself in reset cannot be handed a context block.
#define DAGU_WIFI_C_FAIL_SYSERR      BIT(5)   // MHI_STATUS.SYSERR or a 0xFF state
#define DAGU_WIFI_C_FAIL_BHIE_STATE  BIT(6)   // TXVECSTATUS answered ERROR
#define DAGU_WIFI_C_FAIL_BHIE_STUCK  BIT(7)   // TXVECSTATUS never reported our sequence
#define DAGU_WIFI_C_FAIL_EE_AMSS     BIT(8)   // EE never reached AMSS
#define DAGU_WIFI_C_FAIL_SEQ_MISMATCH BIT(9)  // a completion arrived for somebody else's sequence
#define DAGU_WIFI_C_FAIL_GFSR        BIT(10)  // a global SMMU fault appeared while busy
#define DAGU_WIFI_C_FAIL_CTX_FAULT   BIT(11)  // the private bank's FSR has a *fault* bit (FSR_FAULT);
                                             // FAR is evidence only, and a record qualifier such as
                                             // PTWF(0x400)/AFR(0x800) is not a fault
#define DAGU_WIFI_C_FAIL_CMD_ECHO    BIT(12)  // the config command write did not read back
#define DAGU_WIFI_C_FAIL_WINDOW      BIT(13)  // 0x310C did not echo, so the aperture is not selected
#define DAGU_WIFI_C_FAIL_RP_CMD      BIT(14)  // the *root port's* DBI+0x04 did not take MEM_SPACE |
                                             // BUS_MASTER after C1-0's global reset: with it clear the
                                             // RC drops memory TLPs and the AMSS never boots, so the
                                             // run must stop here rather than hand over an image it
                                             // cannot receive back (F1)
#define DAGU_WIFI_C_FAIL_EE_PRE      BIT(15)  // BHI_EXECENV was not PBL *before* the SBL doorbell:
                                             // something is already running, so the image is not
                                             // handed to it and the doorbell stays unwritten (F4)
#define DAGU_WIFI_C_FAIL_BHIE_ECHO   BIT(16)  // BHIE_TXVECADDR_LOW/HIGH or BHIE_TXVECSIZE did not read
                                             // back what this run wrote: the doorbell would be rung at
                                             // an address the chip never stored, so the run stops
                                             // *before* it rings and the echoed words are on the line

// ---------------------------------------------------------------------------------------------
// The firmware image set. The bytes come from the generated `.incbin` object
// (DaguWifiFirmware.h, built by scripts/dagu/dagu-wifi.py) through the kernel binding, and from a
// test-supplied buffer on the host -- the sequence itself never reads a symbol, so the same code is
// exercised on both sides.
//
// C-1 uses `amss` only. The other three are carried because they are the same four files the archive
// embeds, a build with three of them is a mistake worth reporting, and C-2 will hand them to
// WLFW_BDF_DOWNLOAD/M3_INFO without a second plumbing change.
typedef struct DaguWifiFirmwareSet {
    const UINT8 *amss;
    UINT32       amssBytes;
    const UINT8 *m3;
    UINT32       m3Bytes;
    const UINT8 *bdf;
    UINT32       bdfBytes;
    const UINT8 *regdb;
    UINT32       regdbBytes;
} DaguWifiFirmwareSet;

// Are the bytes C-1 needs present? Kept as a function so the run and the console ask one rule.
static inline BOOL daguWifiFirmwareUsable(const DaguWifiFirmwareSet *fw)
{
    return (fw != nullptr) && (fw->amss != nullptr) && (fw->amssBytes >= DAGU_WIFI_C_SBL_BYTES);
}

// ---------------------------------------------------------------------------------------------
// Transfer-state judgement (BHI_STATUS and BHIE_TXVECSTATUS share the encoding: [31:30] state,
// [29:0] sequence). The cases that matter on hardware, in the order they cost debug cycles:
//   * all-ones while the register file is *dead* -- nothing answered, the PCIe core is between
//     images. PENDING, and the caller re-arms BAR0/COMMAND.
//   * all-ones while the register file is *alive* -- state=ERROR(3) with a full-ones sequence, i.e.
//     the PBL rejected the transfer and wrote BHI_ERRCODE. ERROR. This is the `v72` case and the one
//     the previous revision got wrong: it read `bhi_st=0xffffffff` as "no answer" and spent the whole
//     10 s budget polling a register that had already delivered its verdict, then read ERRCODE anyway
//     and could not say whether 0xef128100 meant anything.
//   * ERROR(3) with a non-zero ERRCODE -- failure, and the caller reads the code.
//   * SUCCESS(2) with a *different* sequence -- a stale completion from the previous doorbell.
//     PENDING: the register is the chip's, and the chip has not taken our write yet.
//   * SUCCESS(2) with sequence 0 -- this IP does not always echo the number back; that is success,
//     and `daguWifiXferSeqEchoed` records the difference for the log.
//
// The "dead or alive" half cannot be decided from the transfer register alone: a live PBL and an
// unplugged BAR answer the *same* word. It is decided from any other register in the same 512 KiB
// block -- MHI_STATUS (0x48) is read by the same poll loop anyway, and `v72` read it as 0x00000000
// while BHI_STATUS said 0xFFFFFFFF, which is proof the aperture was answering.
#define DAGU_WIFI_C_VERDICT_PENDING ((UINT32)0u)
#define DAGU_WIFI_C_VERDICT_SUCCESS ((UINT32)1u)
#define DAGU_WIFI_C_VERDICT_ERROR   ((UINT32)2u)

static inline BOOL daguWifiXferSeqEchoed(UINT32 status, UINT32 seq)
{
    return ((status & DAGU_WIFI_BHI_SEQ_MASK) == (seq & DAGU_WIFI_BHI_SEQ_MASK));
}

// Is the register file answering? `sibling` is any other register of the same block that cannot hold
// all-ones in a live chip. 0xFFFFFFFF here is the standard dead-aperture signature.
static inline BOOL daguWifiXferBusAlive(UINT32 sibling)
{
    return sibling != DAGU_WIFI_XFER_LINK_DOWN;
}

// How long an all-ones transfer status next to a live block is allowed to stay PENDING before it is
// read as the ERROR verdict it is. 40 x 5 ms = 200 ms: long enough that a chip which is merely slow to
// update the register cannot be misjudged, short enough that `v72`'s ten-second wait (and the 50
// pointless BAR0 re-arms that came with it) cannot happen again. It is a *grace*, not a retry: the
// doorbell is never re-rung, because an ERROR verdict is terminal for that transfer.
#define DAGU_WIFI_C_BHI_ONES_GRACE    40u
#define DAGU_WIFI_C_BHI_ONES_GRACE_MS (DAGU_WIFI_C_BHI_ONES_GRACE * DAGU_WIFI_C_POLL_MS)

// How long C1-3 lets `EE == SBL` stand before it hands the endpoint to C1-4.
//
// BHI_EXECENV is not a "ready for BHIe" signal. The SBL writes 1 into it when it starts executing, and
// only *afterwards* does it finish arming its MHI event ring and BHIe engine -- which is why neither
// reference trusts the register alone:
//   * Linux sets `mhi_cntrl->ee = MHI_EE_SBL` only from the SBL's own EE event on the event ring
//     (mhi_main.c:1260-1290), and that event is consumed (read pointer advanced + ERDB written) by the
//     MHI event task before `mhi_fw_load_amss()` runs (mhi_boot.c:655-670).
//   * j716f reads the register, but it also acks ER0 on every 5 ms pass of its boot loop
//     (J716fWcnProbe.cpp:1976-1981 -> ackQca6390MhiEvents(), :1797-1829).
// A doorbell rung in the window between "the SBL is executing" and "the SBL is listening" is dropped,
// the SBL never raises TXVECSTATUS, and the run reports BHIE_STUCK ten seconds later -- which is exactly
// the `cstg=8 cerr=-69 cfail=0x080 bhie_st=0x00000000` this constant exists to prevent. 8 x 5 ms = 35 ms
// is short enough not to cost anything measurable against a 10 s budget and long enough to cover the
// SBL's own arming; when the SBL posts its EE event, C1-3 accepts that (see consumeEventRing) instead of
// waiting out the window.
#define DAGU_WIFI_C_SBL_SETTLE_POLLS  8u

// The MHI event-descriptor type an execution-environment change arrives as (mhi_internal.h:388), and the
// two words that carry it: dword0[31:24] = EXECENV, dword1[23:16] = type (mhi_internal.h:340-346).
#define DAGU_WIFI_MHI_EV_TYPE_EE      0x40u

// Is this event element the SBL's own "I am up" event? Linux's whole handover waits for exactly this
// (mhi_main.c:1260-1290), so C-1 consumes the ring to see it, not to guess from a status register.
static inline BOOL daguWifiErElementIsEeSbl(UINT32 dword0, UINT32 dword1)
{
    const UINT32 type = (dword1 >> 16) & 0xFFu;
    const UINT32 ee = (dword0 >> 24) & 0xFFu;

    return (type == DAGU_WIFI_MHI_EV_TYPE_EE) && (ee == DAGU_WIFI_BHI_EE_SBL);
}

// The read pointer the host publishes after consuming up to `rp`: one element behind the device's newest
// one, wrapped to the ring tail when the device is back at the base. 0 means "nothing new" -- `rp` is not
// a legal device pointer inside the ring, or it is the device pointer already consumed (`seen`) -- and 0
// is the only answer that must not produce an ERDB write. `seen` is the *device* pointer last consumed,
// not the one published: the device leaves its own pointer where it is until it posts the next event, so
// comparing the published one would acknowledge the same event over and over. Pure, so both cases are a
// unit test instead of a register experiment (the reference's ackQca6390MhiEvents() keeps the same state).
static inline UINT64 daguWifiErConsumePointer(UINT64 base, UINT64 bytes, UINT64 rp, UINT64 seen)
{
    if ((base == 0u) || (bytes < (UINT64)DAGU_WIFI_MHI_ELEM_BYTES) || (rp == seen) || (rp < base) ||
        (rp >= (base + bytes))) {
        return 0u;
    }
    return (rp == base) ? ((base + bytes) - (UINT64)DAGU_WIFI_MHI_ELEM_BYTES)
                        : (rp - (UINT64)DAGU_WIFI_MHI_ELEM_BYTES);
}

static inline UINT32 daguWifiXferVerdict(UINT32 status, UINT32 seq, BOOL busAlive)
{
    if (!busAlive) {
        // Nothing answered: no state, no sequence, no error code. Waiting is the only correct answer.
        return DAGU_WIFI_C_VERDICT_PENDING;
    }
    const UINT32 state = status >> DAGU_WIFI_XFER_STATE_SHIFT;

    if (state == DAGU_WIFI_XFER_ERROR) {
        return DAGU_WIFI_C_VERDICT_ERROR;
    }
    if (state != DAGU_WIFI_XFER_SUCCESS) {
        return DAGU_WIFI_C_VERDICT_PENDING;
    }
    // Sequence 0 means "this IP did not echo it": accept, and the record says so.
    if ((status & DAGU_WIFI_BHI_SEQ_MASK) == 0u) {
        return DAGU_WIFI_C_VERDICT_SUCCESS;
    }
    return daguWifiXferSeqEchoed(status, seq) ? DAGU_WIFI_C_VERDICT_SUCCESS
                                             : DAGU_WIFI_C_VERDICT_PENDING;
}

// ---------------------------------------------------------------------------------------------
// The chip-internal window. Everything at or above 0x80000 is *inside a window*: BAR0 shows 512 KiB
// of the chip at a time and 0x310C selects which. A pure function so the arithmetic that decides
// "remap or not" is a unit test rather than a register dump.
typedef struct DaguWifiChipWindow {
    UINT32 index;      // 0..63: which 512 KiB window
    UINT32 offset;     // where the access lands inside the data aperture (0x80000 + ...)
    BOOL   direct;     // TRUE: below 0x80000, no remap needed (the host register file)
} DaguWifiChipWindow;

static inline DaguWifiChipWindow daguWifiChipWindowOf(UINT32 reg)
{
    DaguWifiChipWindow w;

    if (reg < DAGU_WIFI_QCA_DIRECT_MAX) {
        w.index = 0u;
        w.offset = reg;
        w.direct = true;
        return w;
    }
    w.index = (reg >> DAGU_WIFI_QCA_WINDOW_SHIFT) & DAGU_WIFI_QCA_WINDOW_INDEX_MASK;
    w.offset = DAGU_WIFI_QCA_WINDOW_DATA + (reg & DAGU_WIFI_QCA_WINDOW_OFF_MASK);
    w.direct = false;
    return w;
}

static inline UINT32 daguWifiChipWindowSelectValue(UINT32 index)
{
    return DAGU_WIFI_QCA_WINDOW_SEL | (index & DAGU_WIFI_QCA_WINDOW_INDEX_MASK);
}

// The address a BAR0 mapping must use. Phase B records the *config dword*, flags and all --
// 0x61000004 on this part, where bit 2 is the 64-bit-BAR flag -- and a mapping made from that value
// is shifted by the flag nibble: every register then lands four bytes past its real address. The
// window select at 0x310C misses, so the 512 KiB aperture is never enabled and every internal read
// answers 0xFFFFFFFF (`v69`: rom=0xffffffff, cerr=-65). The reference masks exactly here before it
// maps (J716fWcnProbe.cpp:1924 `epBar0Assigned & ~0xFu`), and Phase B maps the constant base. A pure
// function so the one arithmetic that decides *every* C-1 access is a unit test.
static inline UINT64 daguWifiBarBase(UINT32 assigned)
{
    return (UINT64)(assigned & ~DAGU_WIFI_BAR_FLAG_MASK);
}

// Is that base something a mapping can be built from? Zero means "nothing assigned", and a base
// that is not page aligned cannot be a BAR: both would produce a window that silently reads all
// ones for a reason that has nothing to do with the chip.
static inline BOOL daguWifiBarBaseOk(UINT32 assigned)
{
    const UINT64 base = daguWifiBarBase(assigned);

    return (base != 0u) && ((base & (UINT64)(DAGU_WIFI_PT_PAGE_BYTES - 1u)) == 0u);
}

// The command-register transition C1-1 owns: MEM_SPACE stays, BUS_MASTER goes on, nothing else is
// invented (the upper half of the register is status and is written back as read).
static inline UINT32 daguWifiCommandBusMaster(UINT32 command)
{
    return (command & 0xFFFFu) | DAGU_WIFI_DBI_COMMAND_MEM_SPACE |
           DAGU_WIFI_DBI_COMMAND_BUS_MASTER;
}

static inline UINT32 daguWifiCommandNoMaster(UINT32 command)
{
    return (command & 0xFFFFu) & ~DAGU_WIFI_DBI_COMMAND_BUS_MASTER;
}

// Is this round's route the one Phase B built? All three values are re-read by C1-1 (nothing is
// inherited from Phase B's record): the SMMU is re-initialised every boot and a route that "was
// configured" is not a route that is configured now.
static inline BOOL daguWifiRouteIntact(UINT32 smr, UINT32 s2cr, UINT32 parfEntry, UINT32 wantSmr,
                                       UINT32 wantS2cr, UINT32 wantParf)
{
    return (smr == wantSmr) && (s2cr == wantS2cr) && (parfEntry == wantParf);
}

// ---------------------------------------------------------------------------------------------
// The arena plan: which 512 KiB units of Phase B's identity-mapped arena the image, the vector
// table, the MHI context block and the MSI sink live in. Pure arithmetic over Phase B's record --
// no allocation, no mapping, no cache maintenance.
//
// Two arena shapes exist (DaguWifiPhaseB.h) and both are handled without a special case in the
// sequence:
//   * one contiguous 8 MiB block:  segments 0..8 are the image (4.5 MiB, *not* 1 MiB aligned), the
//     meta block starts at the first 1 MiB boundary after them (0x500000), and the sink is the last
//     4 KiB of the block -- 0x7FF000, far from both.
//   * 16 x 512 KiB segments:        segments 0..8 are the image and the *last* unit (15) carries the
//     meta block at its head and the sink at its tail. The last unit is chosen because it is the
//     only one no image segment can occupy and because Phase B put the MSI sink at exactly that tail.
#define DAGU_WIFI_C_META_TABLE_OFF ((UINT32)0x00000000u)
#define DAGU_WIFI_C_META_CTX_OFF   ((UINT32)0x00010000u)  // 64 KiB in: one page past the table
#define DAGU_WIFI_C_META_BYTES     (DAGU_WIFI_C_META_CTX_OFF + DAGU_WIFI_MHI_CTX_BLOCK_BYTES)

// Every entry of the arena exists twice: `*Pa`/`*Va` is the CPU side (memcpy target, cache
// maintenance), `*Dma` is the address the endpoint's registers get. They differ by exactly
// Phase B's `dmaBase`: the stage-1 tables translate 0xA0000000 + offset to Pa, so a register that
// gets a Pa is a transfer the firmware cannot carry out (that is what ended `v72` at C1-2 with
// `bhi_st=0xffffffff`). Keeping both in the plan is what makes the mistake unrepresentable: a call
// site that wants the device side has a field to name.
typedef struct DaguWifiArenaPlan {
    BOOL   ok;
    UINT32 segCount;                                    // image segments (9 for amss20.bin)
    UINT32 imageBytes;
    UINT64 dmaBase;                                     // device-visible base of arena byte 0
    UINT64 segPa[DAGU_WIFI_C_BHIE_SEGS_MAX];
    UINT64 segDma[DAGU_WIFI_C_BHIE_SEGS_MAX];
    volatile UINT32 *segVa[DAGU_WIFI_C_BHIE_SEGS_MAX];
    UINT64 tablePa;
    UINT64 tableDma;
    volatile UINT32 *tableVa;
    UINT64 ctxPa;
    UINT64 ctxDma;
    volatile UINT32 *ctxVa;
    UINT64 sinkPa;
    UINT64 sinkDma;
    // The sink page's CPU view. A pointer rather than an offset off tableVa: the sink is the arena tail,
    // and in an arena of several units that is the *last* unit while the meta block sits in the first,
    // so "N bytes past the table" is the same buffer only when the arena is one block.
    volatile UINT32 *sinkVa;
    BOOL   contiguous;  // shape 1: the layout sits inside unit 0 (not "the arena is one block")
} DaguWifiArenaPlan;

static inline VOID daguWifiArenaPlanReset(DaguWifiArenaPlan *plan)
{
    if (plan == nullptr) {
        return;
    }
    plan->ok = false;
    plan->segCount = 0u;
    plan->imageBytes = 0u;
    plan->dmaBase = 0u;
    for (UINT32 i = 0u; i < DAGU_WIFI_C_BHIE_SEGS_MAX; i++) {
        plan->segPa[i] = 0u;
        plan->segDma[i] = 0u;
        plan->segVa[i] = nullptr;
    }
    plan->tablePa = 0u;
    plan->tableDma = 0u;
    plan->tableVa = nullptr;
    plan->ctxPa = 0u;
    plan->ctxDma = 0u;
    plan->ctxVa = nullptr;
    plan->sinkPa = 0u;
    plan->sinkDma = 0u;
    plan->sinkVa = nullptr;
    plan->contiguous = false;
}

// Builds the plan from Phase B's record. FALSE (with `ok` false) when the arena cannot hold what
// C-1 needs; the caller turns that into DAGU_WIFI_C_ERR_LAYOUT *before* any register is touched.
static inline BOOL daguWifiArenaPlanBuild(const DaguWifiPhaseBResult *b, UINT32 imageBytes,
                                          DaguWifiArenaPlan *plan)
{
    if (plan == nullptr) {
        return false;
    }
    daguWifiArenaPlanReset(plan);
    if ((b == nullptr) || (b->dmaBase == 0u) || (b->arenaSegs == 0u) ||
        (b->arenaSegs > DAGU_WIFI_ARENA_SEG_COUNT) ||
        (b->arenaPageBytes < DAGU_WIFI_C_SBL_BYTES) || (imageBytes == 0u)) {
        return false;
    }
    // The device side must be a window the firmware can address: everything C-1 hands over is
    // dmaBase + an offset inside the arena, so the whole arena has to be below 4 GiB. That is a
    // property of the *window*, not of the memory behind it.
    if (daguWifiPtT0szForWindow(b->dmaBase, (UINT64)b->arenaSegs * b->arenaPageBytes) == 0u) {
        return false;
    }
    plan->dmaBase = b->dmaBase;
    const UINT32 segCount =
        (imageBytes + DAGU_WIFI_C_SBL_BYTES - 1u) / DAGU_WIFI_C_SBL_BYTES;

    if ((segCount == 0u) || (segCount > DAGU_WIFI_C_BHIE_SEGS_MAX)) {
        return false;
    }
    plan->imageBytes = imageBytes;
    plan->segCount = segCount;

    // Shape 1 is "the arena's first unit is large enough to hold the whole C-1 layout", not "the arena
    // is one block" and not "a block of exactly 8 MiB". The layout is the nine BHIe segments (4.5 MiB)
    // and the meta block at the first 1 MiB boundary after them (5 MiB), so any unit of 8 MiB or more
    // holds all of it at base + offset -- whatever the *rest* of the arena is, and however many units
    // follow. That is what makes the v79 ladder's 8 x 8 MiB rung a C-1 success: the nine segments and
    // the meta block live in unit 0, and units 1..7 are the Q6 heap.
    if (b->arenaPageBytes >= DAGU_WIFI_ARENA_V1_BYTES) {
        // Shape 1: unit 0 is one contiguous block. Every segment is addressable as base + i * 512 KiB.
        const UINT64 base = b->arenaPa[0];
        volatile UINT32 *va = b->arenaVa[0];

        for (UINT32 i = 0u; i < segCount; i++) {
            const UINT64 delta = (UINT64)i * (UINT64)DAGU_WIFI_C_SBL_BYTES;

            plan->segPa[i] = base + delta;
            plan->segDma[i] = daguWifiArenaDma(b, delta);
            plan->segVa[i] = (va != nullptr) ? (va + delta / 4u) : nullptr;
        }
        // The meta block goes at the first 1 MiB boundary after the image: 0x500000 for 9 segments
        // (4.5 MiB is not 1 MiB aligned), so the vector table, whose entries the firmware reads as
        // one 144-byte structure, cannot straddle that boundary.
        const UINT64 metaDelta =
            ((UINT64)segCount * DAGU_WIFI_C_SBL_BYTES + 0xFFFFFULL) & ~0xFFFFFULL;

        if ((metaDelta + DAGU_WIFI_C_META_BYTES) > (UINT64)b->arenaPageBytes) {
            return false;
        }
        plan->tablePa = base + metaDelta;
        plan->tableDma = daguWifiArenaDma(b, metaDelta);
        plan->tableVa = (va != nullptr) ? (va + metaDelta / 4u) : nullptr;
        plan->contiguous = true;
    } else {
        // Shape 2: fragmented 512 KiB units. The image takes units 0..segCount-1 verbatim and the meta
        // block lives in the last unit, which no image segment can reach (the arena is 16 units and the
        // cap is 9). The unit size is load-bearing here: unit i is published as the window's i-th
        // 512 KiB and the window maps unit i at dmaBase + i * arenaPageBytes, so the two strides agree
        // only when a unit *is* one BHI segment. A 4 MiB-unit arena would silently publish each segment
        // at an address that resolves into unit 0, so it is refused rather than mis-programmed; such an
        // arena has no shape in this layout anyway (the image is 4.5 MiB).
        if ((b->arenaPageBytes != DAGU_WIFI_C_SBL_BYTES) || (b->arenaSegs < (segCount + 1u))) {
            return false;
        }
        for (UINT32 i = 0u; i < segCount; i++) {
            plan->segPa[i] = b->arenaPa[i];
            // Unit i is the i-th 512 KiB *of the window* in this shape too: dmaBase + i*512 KiB.
            plan->segDma[i] = daguWifiArenaDma(b, (UINT64)i * (UINT64)DAGU_WIFI_ARENA_SEG_BYTES);
            plan->segVa[i] = b->arenaVa[i];
        }
        const UINT32 last = b->arenaSegs - 1u;

        if (b->arenaPageBytes < DAGU_WIFI_C_META_BYTES) {
            return false;
        }
        plan->tablePa = b->arenaPa[last];
        plan->tableDma = daguWifiArenaDma(b, (UINT64)last * (UINT64)b->arenaPageBytes);
        plan->tableVa = b->arenaVa[last];
        plan->contiguous = false;
    }

    plan->ctxPa = plan->tablePa + DAGU_WIFI_C_META_CTX_OFF;
    plan->ctxDma = plan->tableDma + DAGU_WIFI_C_META_CTX_OFF;
    plan->ctxVa = (plan->tableVa != nullptr) ? (plan->tableVa + DAGU_WIFI_C_META_CTX_OFF / 4u)
                                             : nullptr;
    // The sink is the arena tail in both shapes: it is the page Phase B's MSI step already owns, and
    // it is inside the stage-1 map, so it stays the one safe DMA target for a message write.
    plan->sinkPa = daguWifiArenaTailPa(b->arenaPa, b->arenaSegs, b->arenaPageBytes);
    if (plan->sinkPa == 0u) {
        return false;
    }
    // The sink's CPU view comes from the *last* unit's own buffer, not from an offset off the meta
    // block: with eight units (the v79 ladder's 8 x 8 MiB rung) the meta block is in unit 0 and the
    // sink in unit 7, and their host buffers are unrelated. The offset inside the last unit is the
    // sink page's (pageBytes - SINK) from that unit's base.
    volatile UINT32 *lastVa = b->arenaVa[b->arenaSegs - 1u];

    plan->sinkVa = (lastVa != nullptr)
                       ? (lastVa + (UINTN)((b->arenaPageBytes - DAGU_WIFI_MSI_SINK_BYTES) / 4u))
                       : nullptr;
    plan->sinkDma = daguWifiArenaDma(
        b, (UINT64)b->arenaSegs * b->arenaPageBytes - DAGU_WIFI_MSI_SINK_BYTES);
    if (plan->sinkDma != b->msiSinkDma) {
        // Phase B armed the capability with one address; if this derivation disagrees, the plan is
        // describing a different arena than the one the SMMU was pointed at. Refuse rather than
        // program a doorbell the firmware's writes cannot reach.
        return false;
    }
    // The meta block and the sink must not overlap: the context block is one 32 KiB structure the
    // firmware reads in place, and a message write landing inside it would be silent corruption.
    if ((plan->tablePa + (UINT64)DAGU_WIFI_C_META_BYTES) > plan->sinkPa) {
        return false;
    }
    plan->ok = true;
    return true;
}

// ---------------------------------------------------------------------------------------------
// The BHIe vector table: one `{u64 address, u64 size}` per 512 KiB segment, the last one short.
//
// mhi_boot.c allocates `ceil(size/seg_len)+1` buffers and puts the table in the last one; j716f puts
// the table in its own 4 KiB page and passes exactly `entries` (phase-c-design.md F5/U2). We do what
// j716f measured: the table is its own structure and its entries are exactly the segments, so a
// 4,352,144-byte image is 9 entries / 144 bytes and entry 8 is 157,840 bytes.
typedef struct DaguWifiBhieEntry {
    UINT64 address;
    UINT64 size;
} DaguWifiBhieEntry;

static inline UINT32 daguWifiBhieEntryBuild(DaguWifiBhieEntry *table, UINT32 count,
                                            const UINT64 *addresses, UINT32 imageBytes,
                                            UINT32 segBytes)
{
    if ((table == nullptr) || (addresses == nullptr) || (segBytes == 0u) || (imageBytes == 0u)) {
        return 0u;
    }
    const UINT32 needed = (imageBytes + segBytes - 1u) / segBytes;

    if ((needed == 0u) || (needed > count)) {
        return 0u;
    }
    for (UINT32 i = 0u; i < needed; i++) {
        const UINT32 left = imageBytes - (i * segBytes);

        table[i].address = addresses[i];
        table[i].size = (left < segBytes) ? (UINT64)left : (UINT64)segBytes;
    }
    return needed;
}

static inline UINT32 daguWifiBhieTableBytes(UINT32 entries)
{
    return entries * (UINT32)sizeof(DaguWifiBhieEntry);
}

// ---------------------------------------------------------------------------------------------
// MHI context-block layout (mhi_internal.h): 128 x 44 B channel contexts, then two 44 B event-ring
// contexts, then one 44 B command-ring context, then the rings at the next 4 KiB boundary. Kept as
// functions because the offsets are the contract with the firmware: a wrong one is a silent hang.
static inline UINT32 daguWifiMhiCtxEvOff(VOID)
{
    return DAGU_WIFI_MHI_CHANNELS * DAGU_WIFI_MHI_CTX_BYTES;
}

static inline UINT32 daguWifiMhiCtxCmdOff(VOID)
{
    return daguWifiMhiCtxEvOff() + (DAGU_WIFI_MHI_EV_RINGS * DAGU_WIFI_MHI_CTX_BYTES);
}

// How many bytes of the context block are actually used: everything from the tables through the
// command ring. 12,928 bytes for this geometry, inside the 32 KiB reserved for it.
static inline UINT32 daguWifiMhiCtxUsage(VOID)
{
    const UINT32 rings = DAGU_WIFI_MHI_CTX_RINGS_OFF;

    return rings + (DAGU_WIFI_MHI_ER0_ELEMS * DAGU_WIFI_MHI_ELEM_BYTES) +
           (DAGU_WIFI_MHI_ER1_ELEMS * DAGU_WIFI_MHI_ELEM_BYTES) +
           (DAGU_WIFI_MHI_CMD_ELEMS * DAGU_WIFI_MHI_ELEM_BYTES);
}

static inline UINT32 daguWifiMhiErElements(UINT32 ring)
{
    return (ring == 0u) ? DAGU_WIFI_MHI_ER0_ELEMS : DAGU_WIFI_MHI_ER1_ELEMS;
}

static inline UINT32 daguWifiMhiErBytes(UINT32 ring)
{
    return daguWifiMhiErElements(ring) * DAGU_WIFI_MHI_ELEM_BYTES;
}

// Where ring `ring` starts inside the context block.
static inline UINT32 daguWifiMhiErRingOff(UINT32 ring)
{
    return DAGU_WIFI_MHI_CTX_RINGS_OFF +
           ((ring == 0u) ? 0u : (DAGU_WIFI_MHI_ER0_ELEMS * DAGU_WIFI_MHI_ELEM_BYTES));
}

static inline UINT32 daguWifiMhiCmdRingOff(VOID)
{
    return DAGU_WIFI_MHI_CTX_RINGS_OFF +
           (DAGU_WIFI_MHI_ER0_ELEMS * DAGU_WIFI_MHI_ELEM_BYTES) +
           (DAGU_WIFI_MHI_ER1_ELEMS * DAGU_WIFI_MHI_ELEM_BYTES);
}

// MHICFG as the reference writes it (J716fWcnProbe.cpp:1792):
//   (rd & ~0xFFFF0000u) | (kEvents << 16)
//
// `v76` cleared NER alone, i.e. a read-modify-write that deliberately *kept* NHWER -- the three bits
// above NER. That was the one place C-1's handover sequence differed from the implementation that
// boots on this board: the whole upper half [31:16] is composed by the host (NHWER is the "how many
// event rings are enabled" mirror), so whatever the PBL left there must not survive into the M0
// handover. NCH and NHWCH (bits 0..15) are chip fields and stay untouched in both forms.
#define DAGU_WIFI_MHI_CFG_UPPER_MASK ((UINT32)0xFFFF0000u)

static inline UINT32 daguWifiMhiCfgWithNer(UINT32 cfg, UINT32 ner)
{
    return (cfg & ~DAGU_WIFI_MHI_CFG_UPPER_MASK) | (ner << DAGU_WIFI_MHI_CFG_NER_SHIFT);
}

// ---------------------------------------------------------------------------------------------
// C1-1b: the endpoint's own link/MSI repair, the half of the reference C-1 was missing.
//
// qca6390ChipPowerUp() ends with PCIE_SOC_GLOBAL_RESET -- the chip's *own* PCIe core reset -- and the
// reference follows it immediately with qca6390EndpointLinkSetup(cfg, sink) (J716fWcnProbe.cpp:1715-1740,
// called at :1938-1939). That function does two things: it drops ASPM L0s/L1 from the PCIe capability
// (so the SBL's download is not interrupted by a link that enters a low-power state), and it points the
// MSI capability at the sink and re-enables it with MME = 2. C-1 programmed both once in Phase B and
// then let C1-0's reset clear them, so from C1-4 on the endpoint had MSI disabled and the only evidence
// of a BHIe completion was a polled status register with nothing behind it.
//
// The three helpers below are that repair as arithmetic, so the host suite can drive every word the
// sequence writes -- the same rule as the plan and the vector table: one expression, not two that drift.
static inline UINT32 daguWifiEpAspmLinkCtrl(UINT32 linkCtrl)
{
    // J716fWcnProbe.cpp:1723-1724: Link Control with L0s|L1 cleared, nothing else touched.
    return linkCtrl & ~DAGU_WIFI_PCIE_LINK_CTRL_ASPM_MASK;
}

// Message Control the reference composes (:1735):
//   (w & 0xFFFFu) | ((((w >> 16) & ~0x70u) | 0x20u | 1u) << 16)
// -- low half (cap id / next) preserved, MME = 2 (4 vectors), MSI Enable = 1, everything else in the
// control half preserved. daguWifiMsiControlValue() is the *same* arithmetic Phase B uses, so the two
// phases cannot disagree about what "armed" means.
static inline UINT32 daguWifiEpMsiControl(UINT32 capWord)
{
    return daguWifiMsiControlValue(capWord, DAGU_WIFI_MSI_MME_EXPONENT, true);
}

// May this capability be handed `sinkDma`? The reference writes sinkPa unconditionally (:1728-1733);
// that is safe there because its sink is below 4 GiB by construction. Here the rule is stated in the
// code instead of relying on the board's arithmetic: a 32-bit Message Address must never receive the
// low half of a wider address (the truncation would be a wild DMA write, which is worse than no MSI).
static inline BOOL daguWifiEpMsiAddrOk(UINT32 capWord, UINT64 sinkDma)
{
    return daguWifiMsiAddrFits(capWord, sinkDma);
}

// The CPU view of the plan's sink page, for the uncached peek that proves what the endpoint's message
// write actually landed on. The plan carries the pointer itself (built from the *last* unit's buffer)
// because the sink is the arena tail while the meta block is at 5 MiB: in an arena of several units
// those are different host buffers, so "sinkPa - tablePa bytes past tableVa" is only the same buffer
// when the whole arena is one block. NULL when the plan has no arena behind it -- the caller reads that
// as "the peek cannot answer", never as "the word is zero".
static inline volatile UINT32 *daguWifiArenaPlanSinkVa(const DaguWifiArenaPlan *plan)
{
    if ((plan == nullptr) || (plan->sinkVa == nullptr)) {
        return nullptr;
    }
    return plan->sinkVa;
}

// What the first vector-table entry must be once it reaches DRAM, as the two dwords the peek reads
// back: `{u64 address, u64 size}` for segment 0 -> word0 = low(address) = the window base (0xA0000000)
// and word2 = low(size) = 512 KiB for a full image (the image itself for a one-segment one). A pair of
// helpers because "the table in DRAM is the table the host built" has to be checkable as arithmetic.
static inline UINT32 daguWifiBhieTableWord0(UINT64 seg0Dma)
{
    return (UINT32)(seg0Dma & 0xFFFFFFFFULL);
}

static inline UINT32 daguWifiBhieTableWord2(UINT32 imageBytes)
{
    return (imageBytes < DAGU_WIFI_C_SBL_BYTES) ? imageBytes : DAGU_WIFI_C_SBL_BYTES;
}

// Does the pair read back out of DRAM match what the entry must hold? Used by the formatter to decide
// whether `tbl0=` is evidence worth printing (a mismatch is the only thing it has to say).
static inline BOOL daguWifiBhieTableWordsOk(UINT64 seg0Dma, UINT32 imageBytes, UINT32 word0,
                                            UINT32 word2)
{
    return (word0 == daguWifiBhieTableWord0(seg0Dma)) &&
           (word2 == daguWifiBhieTableWord2(imageBytes));
}


// ---------------------------------------------------------------------------------------------
// What C-1 measured. One struct, every register a later phase or an operator may ask about.
typedef struct DaguWifiPhaseCResult {
    UINT32 stage;      // DAGU_WIFI_C_STAGE_*
    INT32  error;      // DAGU_WIFI_C_ERR_*
    BOOL   attempted;
    BOOL   gateOk;
    BOOL   firmwareOk;
    UINT32 cFail;      // DAGU_WIFI_C_FAIL_*

    // The plan it executed against, echoed so a failure line names the addresses the firmware was
    // actually given (and so Phase C-2 can reuse them without recomputing from scratch).
    BOOL   planOk;
    UINT32 segCount;
    UINT32 imageBytes;
    UINT64 tablePa;
    UINT64 ctxPa;
    UINT64 sinkPa;
    // The device-visible twins of the three plan addresses. Kept next to the physical ones for the
    // same reason the plan keeps both: a reader (or a later phase) must be able to see, without
    // recomputing, that what the firmware was handed is not where the memory is.
    UINT64 tableDma;
    UINT64 ctxDma;
    // The device-visible twin of `sinkPa`: what Phase B put into the MSI Message Address. The pair is
    // the shortest possible statement of what this whole revision changed -- one is memory, the other
    // is what the chip is told to write to, and they are no longer the same number.
    UINT64 sinkDma;
    // Device-visible address of BHI image segment 0, i.e. the value BHI_IMGADDR got.
    UINT64 sblDma;
    UINT32 tableBytes;
    UINT32 entries;
    // The BAR0 *base* this run mapped: Phase B's config readback with its flag nibble masked off.
    // Recorded next to the plan because it is the one address every C-1 register access goes through,
    // and a mapping made from the raw config dword is four bytes high for the whole phase.
    UINT32 barPa;

    // C1-0: the chip's own reset. The nine steps are numbered 0..8 in execution order, and the record
    // keeps the *step* that was running when the phase gave up -- a bare `cerr=-65` cannot tell "the
    // window select never landed" (romSel != romEcho) from "the chip refuses its own reset" (both
    // echo, and romCtl is still wrong).
    UINT32 romCtl;         // step 0's readback: 0x1E081B0 must answer 0x111 (stays that value for later steps)
    UINT32 romTries;       // step 0: how many writes it took (5 max)
    UINT32 romStep;        // 0..8: which of the nine steps was running when the phase gave up
    UINT32 romOff;         // that step's chip-internal offset, e.g. 0x1E081B0
    UINT32 romWin;         // its window index (0x3C for the SOC reset control), 0 when direct
    UINT32 romAperture;    // the BAR0 offset the access used: 0x80000 + (off & 0x7FFFF)
    UINT32 romSel;         // the value written to 0x310C
    UINT32 romEcho;        // what 0x310C read back (0xFFFFFFFF: the select never landed)
    // The last answer this step actually judged: a data-aperture read, or -- for step 8, whose
    // target 0x38 is below the aperture -- the MHICTRL readback (0xFFFFFFFF: no answer).
    UINT32 romData;
    UINT32 romMs;          // milliseconds C1-0 itself slept (step 0 alone is 5..25 ms)
    UINT32 romBhieoff;     // BHIEOFF as read before the BHIe doorbell clear
    // MHICTRL as last read: after the reset pulse in C1-0, in the READY wait, or -- on a failure --
    // the value sampled the moment fail() ran. This is the field that explains a `bits=0x20`/`0x10`,
    // because neither bit can be judged without it.
    UINT32 mhiCtrlReset;
    UINT32 bhiVerAfter;    // BHI_VER re-read after the reset (must not be all ones)

    // C1-1.
    UINT32 cmdBefore;
    UINT32 cmdAfter;
    // The *root port's* command register (DBI+0x04), sampled around the re-programming that C1-0's
    // chip-internal PCIe core reset makes necessary. The pair is the whole evidence for F1: `before`
    // is what the reset left (0 on a real part, because the reset clears MEM_SPACE/BUS_MASTER), and
    // `after` must have both bits or the run stops at STAGE_MASTER. Without this pair the same failure
    // is indistinguishable from `cmdAfter` -- which is the *endpoint's* register and is fine.
    UINT32 rpCmdBefore;
    UINT32 rpCmdAfter;
    UINT32 rpMemWin;       // DBI MEM_BASE_LIMIT as programmed (0x63F06030 for this window)
    UINT32 smrRead;
    UINT32 s2crRead;
    UINT32 parfEntry;
    BOOL   routeIntact;
    // C1-1b: the endpoint's link/MSI repair after C1-0's chip-internal core reset. `epMsiCapOff` and
    // `epPcieCapOff` are where the capability walk found the two caps (0 = not found, which is itself
    // the answer to "why is msi=0x00000000"), `epMsiAfter` the Message Control read back after the
    // re-arm and `epAspmAfter` the Link Control read back after the clear. `v76` had neither: the
    // endpoint's MSI was armed by Phase B, silently disarmed by C1-0, and the failure record could not
    // say so. `epLinkDone` separates "the step ran and read these" from "the zeros are defaults".
    UINT32 epMsiCapOff;
    UINT32 epPcieCapOff;
    UINT32 epMsiAfter;
    UINT32 epAspmAfter;
    BOOL   epLinkDone;

    // C1-2 (BHI SBL).
    // BHI_EXECENV *before* the SBL doorbell (F4): the doorbell belongs to a chip still in PBL, and
    // anything else means an image would be handed to something that is already running.
    UINT32 sblEeBefore;
    UINT32 sblSeq;
    UINT32 bhiStatus;
    UINT32 bhiErrCode;
    // The three words behind the verdict (F3). ERRCODE says the image was refused; these say where the
    // PBL stopped, and they are the only registers on this path that distinguish "bad size field"
    // from "the decode itself failed". Read in the same sweep as ERRCODE, on the error path only.
    UINT32 bhiDbg1;
    UINT32 bhiDbg2;
    UINT32 bhiDbg3;
    UINT32 sblEe;
    BOOL   sblSeqEchoed;
    // What was actually written into the four transfer registers, read back from the chip in the same
    // sweep as IMGTXDB. `v72` printed only `bhi_st=0xffffffff bhi_ec=0xef128100`, which cannot be told
    // apart from a chip that got a bad *address* or a bad *size* -- and on a dead aperture the ERRCODE
    // read is garbage anyway, so the programmed values are the only trustworthy half of the evidence.
    // bhiAddrLo/Hi are the device-visible address (0xA0000000 with the window map), not the PA.
    UINT32 bhiRaw;         // BHI_STATUS as written by this run (0 here: the register is reset first)
    UINT32 bhiAddrLo;
    UINT32 bhiAddrHi;
    UINT32 bhiSz;
    UINT32 bhiAddrEchoLo;  // read-back of the same registers: a write the chip dropped shows here
    UINT32 bhiAddrEchoHi;
    UINT32 bhiSzEcho;
    UINT32 bhiOnes;        // polls that read BHI_STATUS == 0xFFFFFFFF (the aperture was not answering)
    // The first four bytes of segment 0, read back *after* the clean and through a mapping that
    // cannot answer from this core's cache (kernel: a fresh kIOMapInhibitCache mapping of segPa[0];
    // host: the segment VA itself, which is host memory). `bhi_addr_lo` says which address the PBL
    // was given; this says what is actually at the other end of it. The SBL is an ELF, so the only
    // healthy value is 0x464C457F ("\x7fELF") -- and anything else means the PBL would be reading
    // either stale memory (the flush never reached DRAM) or the wrong page (the address is wrong).
    UINT32 sblWord0;

    // C1-3 (MHI contexts + M0).
    UINT32 mhiCfg;
    UINT32 mhiStatus;
    UINT32 mhiReadyAt;     // ticks spent waiting for READY
    UINT32 erdb;
    // The ring bases the context block was given, 64-bit on purpose: a 36-bit arena (the `v13a759000`
    // case in Phase B) does not fit a UINT32, and a truncated write pointer in the ERDB is exactly the
    // kind of "the firmware hangs one ring later" bug this record exists to prevent.
    UINT64 ctxErBase[2];
    UINT64 ctxCmdBase;

    // C1-4 (BHIe).
    UINT32 bhieSeq;
    UINT32 bhieStatus;
    BOOL   bhieSeqEchoed;
    // What C1-4 programmed, read back from the chip in the same sweep as the doorbell. `bhie_st=0` on
    // its own cannot distinguish "the doorbell was dropped" from "the table was published at an address
    // the chip never stored" -- and the second is a one-field fix once the echoed words are visible.
    // `bhieAddrLo` is the table's *device* address (0xA0000000 + the arena offset), never its PA: the
    // SBL fetches through the same stage-1 window BHI used, so a PA here is a copy that cannot happen.
    UINT32 bhieOff;         // the live BHIEOFF base every BHIe access went through (0x224 on this chip)
    UINT32 bhieAddrLo;      // BHIE_TXVECADDR_LOW as written
    UINT32 bhieAddrHi;      // BHIE_TXVECADDR_HIGH as written (0 while the table is below 4 GiB)
    UINT32 bhieSz;          // BHIE_TXVECSIZE as written (entries * 16 = 144 here)
    UINT32 bhieAddrEchoLo;
    UINT32 bhieAddrEchoHi;
    UINT32 bhieSzEcho;
    // `v77`: what the vector table *really* says in DRAM, and what the doorbell really did. The table is
    // built in host memory, cleaned, and its device address published -- and `v76` still read
    // `bhie_st=0x00000000` for ten seconds. Those two facts have exactly three explanations: the table
    // never reached DRAM (a flush/paging bug), the address published is not the one the SBL reads, or the
    // doorbell never reached the SBL. `tableWord0`/`tableWord2` are entry 0's address low half and size
    // low half read back through an uncached mapping (0xA0000000 / 0x00080000 when healthy), so the first
    // explanation is answered *before* the doorbell instead of after a timeout. `tablePeekOk` says the
    // read happened at all -- on the host the arena is host memory, in the kernel it is a fresh
    // kIOMapInhibitCache window -- and never that the word is zero.
    UINT32 tableWord0;
    UINT32 tableWord2;
    BOOL   tablePeekOk;
    // The doorbell itself, read back immediately after the write and again at the instant fail() ran.
    // TXVECDB is a write-only register on this IP, so `->0` is not a defect; what the pair rules out is
    // the one failure a polled status register cannot show: the write that never left the host.
    UINT32 bhieDbAfter;
    UINT32 bhieDbFail;
    // The first word of the MSI sink page, read through the same uncached path: the endpoint's message
    // write is the only host-visible evidence that the MSI capability is armed at an address that exists.
    UINT32 sinkWord0;
    BOOL   sinkPeekOk;
    // C1-3's handover evidence. `sblSettle` is how many consecutive EE==SBL samples it required (0 when
    // the run never got that far); `erEvents` is how many ER0 events were consumed and acknowledged, and
    // `erEe` how many of them were the SBL's own EE event -- Linux never loads the image without that
    // event, so a `0/0` next to `bhie_st=0` says the doorbell was rung before the SBL was listening.
    UINT32 sblSettle;
    UINT32 erEvents;
    UINT32 erEe;

    // C1-5 and the exit state.
    // BHI_EXECENV as last read: 0 PBL, 1 SBL, 2 AMSS, 3 RDDM, 4 WFW. On a *failure* this is the value
    // fail() sampled, not a zero-initialised default -- `v70` printed `ee=0` from a record that had
    // never read the register, which reads like a chip in PBL.
    UINT32 execEnv;
    UINT32 gfsr;
    // C1-1 records the FSR twice: `cbFsrStale` is what the bank held *before* the clear this step
    // does, `cbFsr` is the value read after BUS_MASTER. The pair is the whole diagnosis of the
    // `cstg=5 cerr=-66` case -- a residue of 0x400 that was not a fault, and a clean read after the
    // arming, looks nothing like a translation fault on the first device access.
    UINT32 cbFsrStale;
    UINT32 cbFsr;
    UINT32 cbFar;
    UINT32 coreRefresh;    // exception A: how many times the endpoint's own PCIe core was re-armed
    UINT32 ms;             // elapsed, from the HAL's own clock (5 ms per poll tick)
    BOOL   rolledBack;     // BUS_MASTER was cleared on the failure path
    UINT32 rollbackCmd;

    // Link / UR evidence, sampled by fail() (F6). A UR is what an endpoint raises when a TLP reaches it
    // with no matching BAR or with a request it cannot serve, so "the AMSS never booted" and "the RC
    // dropped or mis-addressed our memory TLPs" are told apart here and nowhere else. All three are
    // read on the failure path only; 0xFFFFFFFF means the register did not answer.
    UINT32 parfIntStatus;  // PARF+0x224: the controller's own interrupt status latch
    UINT32 parfCoreErrs;   // PARF+0x3C0: core-level errors (abort/timeouts on the link)
    UINT32 epDevStatus;    // EP PCIe cap Device Status (bit 3 = UR detected): the endpoint's side
} DaguWifiPhaseCResult;
static inline VOID daguWifiPhaseCResultReset(DaguWifiPhaseCResult *out)
{
    if (out == nullptr) {
        return;
    }
    out->stage = DAGU_WIFI_C_STAGE_IDLE;
    out->error = DAGU_WIFI_C_ERR_NONE;
    out->attempted = false;
    out->gateOk = false;
    out->firmwareOk = false;
    out->cFail = DAGU_WIFI_C_FAIL_NONE;
    out->planOk = false;
    out->segCount = 0u;
    out->imageBytes = 0u;
    out->tablePa = 0u;
    out->ctxPa = 0u;
    out->sinkPa = 0u;
    out->tableDma = 0u;
    out->ctxDma = 0u;
    out->sinkDma = 0u;
    out->sblDma = 0u;
    out->tableBytes = 0u;
    out->entries = 0u;
    out->barPa = 0u;
    out->romCtl = 0u;
    out->romTries = 0u;
    out->romStep = 0u;
    out->romOff = 0u;
    out->romWin = 0u;
    out->romAperture = 0u;
    out->romSel = 0u;
    out->romEcho = 0u;
    out->romData = 0u;
    out->romMs = 0u;
    out->romBhieoff = 0u;
    out->mhiCtrlReset = 0u;
    out->bhiVerAfter = 0u;
    out->cmdBefore = 0u;
    out->cmdAfter = 0u;
    out->rpCmdBefore = 0u;
    out->rpCmdAfter = 0u;
    out->rpMemWin = 0u;
    out->smrRead = 0u;
    out->s2crRead = 0u;
    out->parfEntry = 0u;
    out->routeIntact = false;
    out->epMsiCapOff = 0u;
    out->epPcieCapOff = 0u;
    out->epMsiAfter = 0u;
    out->epAspmAfter = 0u;
    out->epLinkDone = false;
    out->sblSeq = 0u;
    out->bhiStatus = 0u;
    out->bhiErrCode = 0u;
    out->bhiDbg1 = 0u;
    out->bhiDbg2 = 0u;
    out->bhiDbg3 = 0u;
    out->sblEeBefore = 0u;
    out->sblEe = 0u;
    out->sblSeqEchoed = false;
    out->bhiRaw = 0u;
    out->bhiAddrLo = 0u;
    out->bhiAddrHi = 0u;
    out->bhiSz = 0u;
    out->bhiAddrEchoLo = 0u;
    out->bhiAddrEchoHi = 0u;
    out->bhiSzEcho = 0u;
    out->bhiOnes = 0u;
    out->sblWord0 = 0u;
    out->mhiCfg = 0u;
    out->mhiStatus = 0u;
    out->mhiReadyAt = 0u;
    out->erdb = 0u;
    out->ctxErBase[0] = 0u;
    out->ctxErBase[1] = 0u;
    out->ctxCmdBase = 0u;
    out->bhieSeq = 0u;
    out->bhieStatus = 0u;
    out->bhieSeqEchoed = false;
    out->bhieOff = 0u;
    out->bhieAddrLo = 0u;
    out->bhieAddrHi = 0u;
    out->bhieSz = 0u;
    out->bhieAddrEchoLo = 0u;
    out->bhieAddrEchoHi = 0u;
    out->bhieSzEcho = 0u;
    out->tableWord0 = 0u;
    out->tableWord2 = 0u;
    out->tablePeekOk = false;
    out->bhieDbAfter = 0u;
    out->bhieDbFail = 0u;
    out->sinkWord0 = 0u;
    out->sinkPeekOk = false;
    out->sblSettle = 0u;
    out->erEvents = 0u;
    out->erEe = 0u;
    out->execEnv = 0u;
    out->gfsr = 0u;
    out->cbFsrStale = 0u;
    out->cbFsr = 0u;
    out->cbFar = 0u;
    out->coreRefresh = 0u;
    out->ms = 0u;
    out->rolledBack = false;
    out->rollbackCmd = 0u;
    out->parfIntStatus = 0u;
    out->parfCoreErrs = 0u;
    out->epDevStatus = 0u;
}

// HAL completeness. C-1 allocates nothing (the arena, the vector table, the context block and the
// sink are all inside Phase B's mapping), so it needs exactly what Phase B needed plus nothing.
static inline BOOL daguWifiPhaseCHalComplete(const DaguWifiHal *hal)
{
    return daguWifiHalComplete(hal) && (hal->flush != nullptr);
}

// ---------------------------------------------------------------------------------------------
// Gate: Phase A at L0 with the QCA6390, and Phase B ended with berr=0 on a *translated* map (one
// whose device window exists). A run that inherits a failed Phase B must not set BUS_MASTER -- the
// arena would be unmapped and the first
// device access would abort the bus (phase-c-design.md red line 1).
static inline INT32 daguWifiPhaseCGateError(const DaguWifiPhaseAResult *phaseA,
                                            const DaguWifiPhaseBResult *phaseB)
{
    const INT32 aGate = daguWifiPhaseBGateError(phaseA);

    if (aGate != DAGU_WIFI_B_ERR_NONE) {
        return DAGU_WIFI_C_ERR_GATE;
    }
    if ((phaseB == nullptr) || !phaseB->attempted || (phaseB->error != DAGU_WIFI_B_ERR_NONE) ||
        (phaseB->mode != DAGU_WIFI_PHASEB_MODE_IDENTITY) || (phaseB->dmaBase == 0u) ||
        (phaseB->arenaSegs == 0u) || (phaseB->bar0Size < DAGU_WIFI_QCA_WINDOW_BYTES * 2u) ||
        !daguWifiBarBaseOk(phaseB->bar0Assigned) ||
        (daguWifiBarBase(phaseB->bar0Assigned) != DAGU_WIFI_BAR0_BASE)) {
        // The BAR0 bound is not decoration: C1-0 needs both the window register (0x310C) and the
        // 512 KiB data aperture (0x80000..0xFFFFF) inside the mapped BAR, i.e. 1 MiB. The *base* is
        // checked against the one Phase B was told to assign as well: nothing in C-1 can discover a
        // shifted base at run time (the window register is self-consistent when every access is four
        // bytes high), so a record that does not name 0x61000000 is refused here instead of being
        // mapped over whatever lives next door. `v69` read all ones for exactly this reason.
        return DAGU_WIFI_C_ERR_GATE;
    }
    return DAGU_WIFI_C_ERR_NONE;
}

// ---------------------------------------------------------------------------------------------
// `wifi.phasec [1|2|3]`. 1 = C-1 (the only step implemented); 2/3 are recognised so an operator gets
// "not in this build" instead of a silently different run.
#define DAGU_WIFI_C_ARG_BAD     (-1)
#define DAGU_WIFI_C_ARG_DEFAULT 1
#define DAGU_WIFI_C_ARG_C1      1
#define DAGU_WIFI_C_ARG_C2      2
#define DAGU_WIFI_C_ARG_C3      3

static inline INT32 daguWifiPhaseCArgFromCommand(const CHAR8 *cmd)
{
    if (cmd == nullptr) {
        return DAGU_WIFI_C_ARG_DEFAULT;
    }
    const CHAR8 *p = cmd;

    while ((*p == ' ') || (*p == '\t')) {
        p++;
    }
    while ((*p != '\0') && (*p != ' ') && (*p != '\t') && (*p != '\r') && (*p != '\n')) {
        p++;
    }
    while ((*p == ' ') || (*p == '\t')) {
        p++;
    }
    const CHAR8 *end = p;

    while ((*end != '\0') && (*end != ' ') && (*end != '\t') && (*end != '\r') && (*end != '\n')) {
        end++;
    }
    const UINTN len = (UINTN)(end - p);

    if (len == 0u) {
        return DAGU_WIFI_C_ARG_DEFAULT;
    }
    if ((len == 1u) && ((p[0] == '1'))) {
        return DAGU_WIFI_C_ARG_C1;
    }
    if ((len == 1u) && ((p[0] == '2'))) {
        return DAGU_WIFI_C_ARG_C2;
    }
    if ((len == 1u) && ((p[0] == '3'))) {
        return DAGU_WIFI_C_ARG_C3;
    }
    if ((len == 2u) && (p[0] == 'c') && (p[1] == '1')) {
        return DAGU_WIFI_C_ARG_C1;
    }
    if ((len == 2u) && (p[0] == 'c') && (p[1] == '2')) {
        return DAGU_WIFI_C_ARG_C2;
    }
    if ((len == 2u) && (p[0] == 'c') && (p[1] == '3')) {
        return DAGU_WIFI_C_ARG_C3;
    }
    return DAGU_WIFI_C_ARG_BAD;
}

// ---------------------------------------------------------------------------------------------
// Formatter. One line, fixed order, and the fields an operator needs to decide whether C-2 may
// start -- which is the same "six numbers" gate the design doc names, plus the two addresses that
// C-2 will reuse:
//
//   cstg=<n> cerr=<n> cfail=0x<3> img=0x<8> segs=<n> ent=<n> tbl=0x<a> ctx=0x<a> sink=0x<a>
//   cmd=0x<4>->0x<4> rp_cmd=0x<4>->0x<4> rom=0x<3> bhi_seq=0x<8> bhi_st=0x<8> bhi_ec=0x<8>
//   sbl0=0x<8> sbl_ee=<n>
//   mhi_st=0x<8> erdb=0x<3> bhie_seq=0x<8> bhie_st=0x<8> ee=<n> gfsr=0x<8> cfsr0=0x<8>
//   cfsr=0x<8> far=0x<8> ms=<n>
//
// `ee` is the single number that says the handover worked: 0 = PBL, 1 = SBL, 2 = AMSS (mission).
// It is printed next to the two status registers rather than instead of them, because "ee=2 but
// gfsr!=0" and "ee=2 with a clean SMMU" are different outcomes.
#define DAGU_WIFI_PHASEC_LINE_MAX 512u
#if DAGU_WIFI_PHASEC_LINE_MAX > DAGU_WIFI_STATUS_CONSOLE_MAX
#error "the wifi.status buffer must fit the Phase C record too"
#endif

static inline const CHAR8 *daguWifiExecEnvName(UINT32 ee)
{
    switch (ee) {
    case DAGU_WIFI_BHI_EE_PBL: return "pbl";
    case DAGU_WIFI_BHI_EE_SBL: return "sbl";
    case DAGU_WIFI_BHI_EE_AMSS: return "amss";
    case 3u: return "rddm";
    case 4u: return "wfw";
    case 5u: return "pthru";
    case 6u: return "edl";
    case 7u: return "fp";
    default: return "?";
    }
}

static inline VOID daguWifiFormatPhaseCResult(const DaguWifiPhaseCResult *r, CHAR8 *buf, UINTN cap)
{
    DaguWifiText t;

    daguWifiTextReset(&t, buf, cap);
    if (r == nullptr) {
        return;
    }
    daguWifiTextAppend(&t, "cstg=");
    daguWifiTextAppendUint(&t, r->stage, 1u);
    daguWifiTextAppend(&t, " cerr=");
    daguWifiTextAppendInt(&t, r->error);
    daguWifiTextAppend(&t, " cfail=0x");
    daguWifiTextAppendHex(&t, r->cFail, 3u);
    daguWifiTextAppend(&t, " img=0x");
    daguWifiTextAppendHex(&t, r->imageBytes, 8u);
    daguWifiTextAppend(&t, " segs=");
    daguWifiTextAppendUint(&t, r->segCount, 1u);
    daguWifiTextAppend(&t, " ent=");
    daguWifiTextAppendUint(&t, r->entries, 1u);
    daguWifiTextAppend(&t, " tbl=0x");
    daguWifiTextAppendHex64(&t, r->tablePa, 10u);
    daguWifiTextAppend(&t, " ctx=0x");
    daguWifiTextAppendHex64(&t, r->ctxPa, 10u);
    daguWifiTextAppend(&t, " sink=0x");
    daguWifiTextAppendHex64(&t, r->sinkPa, 10u);
    // The base every C-1 register access goes through. Next to tbl/ctx/sink because a wrong one is a
    // wrong *mapping*, not a wrong register: `sink=0x...` and `barpa=0x...` disagreeing means the phase
    // never touched the chip at all.
    daguWifiTextAppend(&t, " barpa=0x");
    daguWifiTextAppendHex(&t, r->barPa, 8u);
    daguWifiTextAppend(&t, " cmd=0x");
    daguWifiTextAppendHex(&t, r->cmdBefore, 4u);
    daguWifiTextAppend(&t, "->0x");
    daguWifiTextAppendHex(&t, r->cmdAfter, 4u);
    // The root port's own command register, next to the endpoint's: `cmd` is what lets the *endpoint*
    // master, `rp_cmd` is what lets the *RC* forward -- and on this part the second one is cleared by
    // C1-0's chip-internal reset, so a `0x0000->0x0006` here is the F1 repair and a `->0x0000` is the
    // failure that used to look like an AMSS that had died on its own.
    daguWifiTextAppend(&t, " rp_cmd=0x");
    daguWifiTextAppendHex(&t, r->rpCmdBefore, 4u);
    daguWifiTextAppend(&t, "->0x");
    daguWifiTextAppendHex(&t, r->rpCmdAfter, 4u);
    daguWifiTextAppend(&t, " rom=0x");
    daguWifiTextAppendHex(&t, r->romCtl, 3u);
    // C1-0's own sleeps, separate from `ms` (which counts 5 ms polls): a `rom_ms` of 0 next to a
    // failed step 0 would mean the five retries never ran, which `ms=0` alone cannot say.
    daguWifiTextAppend(&t, " rom_ms=");
    daguWifiTextAppendUint(&t, r->romMs, 1u);
    daguWifiTextAppend(&t, " bhi_seq=0x");
    daguWifiTextAppendHex(&t, r->sblSeq, 8u);
    // The address BHI_IMGADDR got: 8 digits because the whole point of the window map is that it is
    // always below 4 GiB. A 12-digit value here would be the identity map that failed on `v72`.
    daguWifiTextAppend(&t, " bhi=0x");
    daguWifiTextAppendHex(&t, (UINT32)r->sblDma, 8u);
    daguWifiTextAppend(&t, " bhi_st=0x");
    daguWifiTextAppendHex(&t, r->bhiStatus, 8u);
    daguWifiTextAppend(&t, " bhi_ec=0x");
    daguWifiTextAppendHex(&t, r->bhiErrCode, 8u);
    // What was really staged there. Printed next to the address the PBL was told, because the pair
    // is the whole question: `bhi=0xa0000000` with `sbl0=0x464c457f` is an image in DRAM, and any
    // other word is memory the PBL must not be handed.
    daguWifiTextAppend(&t, " sbl0=0x");
    daguWifiTextAppendHex(&t, r->sblWord0, 8u);
    daguWifiTextAppend(&t, " sbl_ee=");
    daguWifiTextAppendUint(&t, r->sblEe, 1u);
    // The MHI half is only meaningful once C1-3 ran; it is printed as read so "never reached" is
    // visible as zeros next to a stage number that says so.
    daguWifiTextAppend(&t, " mhi_st=0x");
    daguWifiTextAppendHex(&t, r->mhiStatus, 8u);
    daguWifiTextAppend(&t, " erdb=0x");
    daguWifiTextAppendHex(&t, r->erdb, 3u);
    daguWifiTextAppend(&t, " bhie_seq=0x");
    daguWifiTextAppendHex(&t, r->bhieSeq, 8u);
    daguWifiTextAppend(&t, " bhie_st=0x");
    daguWifiTextAppendHex(&t, r->bhieStatus, 8u);
    daguWifiTextAppend(&t, " ee=");
    daguWifiTextAppendUint(&t, r->execEnv, 1u);
    daguWifiTextAppend(&t, " gfsr=0x");
    daguWifiTextAppendHex(&t, r->gfsr, 8u);
    // cfsr0 is the residue C1-1 cleared before arming (0 = never read there); cfsr is the read
    // that decides the step. `v71`'s failure was cfsr0=0x00000400 with cfsr=0x00000400 -- PTWF,
    // not a fault -- and the two numbers printed apart are what says so.
    daguWifiTextAppend(&t, " cfsr0=0x");
    daguWifiTextAppendHex(&t, r->cbFsrStale, 8u);
    daguWifiTextAppend(&t, " cfsr=0x");
    daguWifiTextAppendHex(&t, r->cbFsr, 8u);
    daguWifiTextAppend(&t, " far=0x");
    daguWifiTextAppendHex(&t, r->cbFar, 8u);
    daguWifiTextAppend(&t, " ms=");
    daguWifiTextAppendUint(&t, r->ms, 1u);
}

// The second line, printed on failure only: which of the two USB-like handovers gave up and what it
// last saw. A `cerr=-67` alone cannot distinguish "the endpoint never answered" (BHI stayed 0) from
// "the PBL rejected the image" (BHI=0xC0000000 + ERRCODE), and those have completely different
// fixes. Its C1-0 block is the same idea for the chip's own reset: a `cerr=-65` alone cannot tell
// "the window select never landed" (rom_sel != rom_echo) from "the chip refuses its own reset" (both
// echo, rom is still wrong), and the first is a *mapping* bug that has nothing to do with the chip.
// A ROM-stage failure therefore always prints this line, even with every cFail bit clear.
// The buffer is 768, and every increase has been forced by a field that would otherwise be cut off
// silently -- which is the same defect as omitting it. The history: 384 (`v70`), then 512 for
// `mhi_ctrl` + the four BHI transfer registers and their counters (~130 bytes), and now 768 for the
// F3/F6 evidence (`dbg=0x.../0x.../0x...`, `rp_cmd=0x...->0x...`, `ee_pre=`, `parf=0x.../0x...`,
// `devsta=0x...`, ~130 more). The ROM-stage variant is the widest line in the suite (~506 before these
// fields, ~660 with them), and the worst case is asserted in package/Wifi/tests, not left to arithmetic
// here: a constant that merely "looks big enough" is how the previous truncation happened.
// 960: the 768 above plus the C1-4 half (`bhie_off`/`bhie_addr_lo`/`bhie_addr_hi`/`bhie_sz`, the
// `bhie_echo` block when a write did not stick, `sbl_settle` and `er`), ~205 bytes at their widest. The
// same rule as before: the worst case is measured in package/Wifi/tests from a fully populated record
// (863 bytes then), not left to this comment, and 960 kept ~100 bytes of headroom for the next field.
// 1152 (`v77`): three more observations, ~120 bytes at their widest -- `tbl0=0x<8>/0x<8>` (the vector
// table's first entry as DRAM really holds it), `bhie_db=0x<8>->0x<8>` (the doorbell write and its
// readback), `sink0=0x<8>` (the MSI sink's first word) plus `msi=0x<8>`/`aspm=0x<4>` (the endpoint's
// capability readbacks from C1-1b). 863 + ~120 is 983, i.e. past 960: the constant grew *before* the
// fields did, and the suite's "widest record fits" check is what keeps that honest.
#define DAGU_WIFI_PHASEC_FAIL_LINE_MAX 1152u

static inline VOID daguWifiFormatPhaseCFail(const DaguWifiPhaseCResult *r, CHAR8 *buf, UINTN cap)
{
    DaguWifiText t;

    daguWifiTextReset(&t, buf, cap);
    if ((r == nullptr) ||
        ((r->cFail == DAGU_WIFI_C_FAIL_NONE) && (r->stage != DAGU_WIFI_C_STAGE_ROM))) {
        return;
    }
    daguWifiTextAppend(&t, "cfail stg=");
    daguWifiTextAppendUint(&t, r->stage, 1u);
    daguWifiTextAppend(&t, " err=");
    daguWifiTextAppendInt(&t, r->error);
    daguWifiTextAppend(&t, " bits=0x");
    daguWifiTextAppendHex(&t, r->cFail, 3u);
    daguWifiTextAppend(&t, " bhi_st=0x");
    daguWifiTextAppendHex(&t, r->bhiStatus, 8u);
    daguWifiTextAppend(&t, " bhi_ec=0x");
    daguWifiTextAppendHex(&t, r->bhiErrCode, 8u);
    // The three words behind the verdict (F3): where the PBL stopped. Printed next to the ERRCODE for
    // the same reason the ERRCODE is printed next to the status -- a code with no position is a number.
    daguWifiTextAppend(&t, " dbg=0x");
    daguWifiTextAppendHex(&t, r->bhiDbg1, 8u);
    daguWifiTextAppend(&t, "/0x");
    daguWifiTextAppendHex(&t, r->bhiDbg2, 8u);
    daguWifiTextAppend(&t, "/0x");
    daguWifiTextAppendHex(&t, r->bhiDbg3, 8u);
    // The four transfer registers as this run programmed them, plus the counter that says whether the
    // status register was answering at all. `v72` printed `bhi_st=0xffffffff bhi_ec=0xef128100` and
    // nothing else, which left two very different stories open: "the PBL rejected this image" (an
    // ERRCODE worth reading) and "the aperture stopped answering, so 0xef128100 is noise". `bhi_raw`
    // is what the run wrote into BHI_STATUS, `bhi_addr_lo/hi` the device-visible IMGADDR (0xA0000000
    // with the window map, and a >4 GiB number would be the bug), `bhi_sz` IMGSIZE, and `bhi_ones`
    // how many polls read all-ones. `bhi_echo` prints only when a write did not stick.
    daguWifiTextAppend(&t, " bhi_raw=0x");
    daguWifiTextAppendHex(&t, r->bhiRaw, 8u);
    daguWifiTextAppend(&t, " bhi_addr_lo=0x");
    daguWifiTextAppendHex(&t, r->bhiAddrLo, 8u);
    daguWifiTextAppend(&t, " bhi_addr_hi=0x");
    daguWifiTextAppendHex(&t, r->bhiAddrHi, 8u);
    daguWifiTextAppend(&t, " bhi_sz=0x");
    daguWifiTextAppendHex(&t, r->bhiSz, 8u);
    if ((r->bhiAddrEchoLo != r->bhiAddrLo) || (r->bhiAddrEchoHi != r->bhiAddrHi) ||
        (r->bhiSzEcho != r->bhiSz)) {
        daguWifiTextAppend(&t, " bhi_echo=0x");
        daguWifiTextAppendHex(&t, r->bhiAddrEchoLo, 8u);
        daguWifiTextAppend(&t, "/0x");
        daguWifiTextAppendHex(&t, r->bhiAddrEchoHi, 8u);
        daguWifiTextAppend(&t, "/0x");
        daguWifiTextAppendHex(&t, r->bhiSzEcho, 8u);
    }
    daguWifiTextAppend(&t, " bhi_ones=");
    daguWifiTextAppendUint(&t, r->bhiOnes, 1u);
    // D1's proof: the segment's first word read back through a mapping that bypasses this core's
    // cache after the clean. 0x464c457f for a healthy staging; anything else is what the PBL would
    // have executed instead. 0 means nothing could be read at all (no descriptor, no segment VA) --
    // a claim of absence, not an absence of a claim.
    daguWifiTextAppend(&t, " sbl0=0x");
    daguWifiTextAppendHex(&t, r->sblWord0, 8u);
    // BHI_EXECENV *before* the doorbell (F4). `ee` below is the value fail() sampled, which is after
    // whatever the doorbell did; only this one says what the chip was already running when the image
    // was (or was not) handed over.
    daguWifiTextAppend(&t, " ee_pre=");
    daguWifiTextAppendUint(&t, r->sblEeBefore, 1u);
    daguWifiTextAppend(&t, " bhi_seq=0x");
    daguWifiTextAppendHex(&t, r->sblSeq, 8u);
    daguWifiTextAppend(&t, " echo=");
    daguWifiTextAppendUint(&t, r->sblSeqEchoed ? 1u : 0u, 1u);
    daguWifiTextAppend(&t, " bhie_st=0x");
    daguWifiTextAppendHex(&t, r->bhieStatus, 8u);
    daguWifiTextAppend(&t, " bhie_seq=0x");
    daguWifiTextAppendHex(&t, r->bhieSeq, 8u);
    // C1-4's own half of the story, next to the status it never moved. `bhie_st=0x00000000` is the
    // RESET state -- "the SBL never touched this transfer" -- and the three programmed words are what
    // separates "the doorbell was dropped" from "the table address was not the one the chip stored".
    // `bhie_off` is printed because a BHIe access at the wrong base reads a zero forever and looks
    // exactly like a chip that ignored the doorbell.
    daguWifiTextAppend(&t, " bhie_off=0x");
    daguWifiTextAppendHex(&t, r->bhieOff, 3u);
    daguWifiTextAppend(&t, " bhie_addr_lo=0x");
    daguWifiTextAppendHex(&t, r->bhieAddrLo, 8u);
    daguWifiTextAppend(&t, " bhie_addr_hi=0x");
    daguWifiTextAppendHex(&t, r->bhieAddrHi, 8u);
    daguWifiTextAppend(&t, " bhie_sz=0x");
    daguWifiTextAppendHex(&t, r->bhieSz, 8u);
    if ((r->bhieAddrEchoLo != r->bhieAddrLo) || (r->bhieAddrEchoHi != r->bhieAddrHi) ||
        (r->bhieSzEcho != r->bhieSz)) {
        daguWifiTextAppend(&t, " bhie_echo=0x");
        daguWifiTextAppendHex(&t, r->bhieAddrEchoLo, 8u);
        daguWifiTextAppend(&t, "/0x");
        daguWifiTextAppendHex(&t, r->bhieAddrEchoHi, 8u);
        daguWifiTextAppend(&t, "/0x");
        daguWifiTextAppendHex(&t, r->bhieSzEcho, 8u);
    }
    // `v77`'s three new observations, each one a question `v76` could not answer:
    //   tbl0    -- what the vector table says in DRAM, read through the uncached peek *before* the
    //              doorbell. Printed only when the peek answered and the two words are not what entry 0
    //              must hold (`{u64 0xA0000000, u64 0x00080000}`): a match is not evidence, a mismatch
    //              is the whole diagnosis (the flush/paging path, not the SBL).
    //   bhie_db -- TXVECDB as read back right after the write and again at the failure instant. A status
    //              register that stays 0 cannot show a doorbell write that never left the host; this can.
    //   sink0   -- the sink page's first word, i.e. what the endpoint's MSI write actually landed on;
    //              `msi=`/`aspm=` are the endpoint's capability readbacks from C1-1b, printed next to it
    //              because "MSI armed at a dead address" and "MSI never re-armed after C1-0's reset"
    //              are identical from the status registers alone.
    if (r->tablePeekOk &&
        !daguWifiBhieTableWordsOk(r->sblDma, r->imageBytes, r->tableWord0, r->tableWord2)) {
        daguWifiTextAppend(&t, " tbl0=0x");
        daguWifiTextAppendHex(&t, r->tableWord0, 8u);
        daguWifiTextAppend(&t, "/0x");
        daguWifiTextAppendHex(&t, r->tableWord2, 8u);
    }
    if (r->bhieSeq != 0u) {
        daguWifiTextAppend(&t, " bhie_db=0x");
        daguWifiTextAppendHex(&t, r->bhieDbAfter, 8u);
        daguWifiTextAppend(&t, "->0x");
        daguWifiTextAppendHex(&t, r->bhieDbFail, 8u);
    }
    if (r->sinkPeekOk) {
        daguWifiTextAppend(&t, " sink0=0x");
        daguWifiTextAppendHex(&t, r->sinkWord0, 8u);
    }
    if (r->epLinkDone) {
        daguWifiTextAppend(&t, " msi=0x");
        daguWifiTextAppendHex(&t, r->epMsiAfter, 8u);
        daguWifiTextAppend(&t, " aspm=0x");
        daguWifiTextAppendHex(&t, r->epAspmAfter & 0xFFFFu, 4u);
    }
    // The handover's own evidence (see DAGU_WIFI_C_SBL_SETTLE_POLLS): how long EE==SBL was required to
    // stand, and how many ER0 events -- and SBL EE events -- C1-3 consumed before it handed over.
    daguWifiTextAppend(&t, " sbl_settle=");
    daguWifiTextAppendUint(&t, r->sblSettle, 1u);
    daguWifiTextAppend(&t, " er=");
    daguWifiTextAppendUint(&t, r->erEvents, 1u);
    daguWifiTextAppend(&t, "/");
    daguWifiTextAppendUint(&t, r->erEe, 1u);
    daguWifiTextAppend(&t, " ee=");
    daguWifiTextAppendUint(&t, r->execEnv, 1u);
    daguWifiTextAppend(&t, " mhi_st=0x");
    daguWifiTextAppendHex(&t, r->mhiStatus, 8u);
    // MHICTRL.RESET is the one bit C1-0's last step and C1-3's READY wait both judge, and `v70`
    // printed it nowhere: a `bits=0x020` at rom_step=8 could have been 0x2 (the bit had not cleared)
    // or 0xFFFFFFFF (the register file was gone), and the line could not tell them apart.
    daguWifiTextAppend(&t, " mhi_ctrl=0x");
    daguWifiTextAppendHex(&t, r->mhiCtrlReset, 8u);
    // Only when it happened: a core that re-armed itself is the difference between "the link was
    // never there" and "the chip reset its own PCIe core mid-transfer and we brought it back".
    if (r->coreRefresh != 0u) {
        daguWifiTextAppend(&t, " core=");
        daguWifiTextAppendUint(&t, r->coreRefresh, 1u);
    }
    daguWifiTextAppend(&t, " rb=");
    daguWifiTextAppendUint(&t, r->rolledBack ? 1u : 0u, 1u);
    daguWifiTextAppend(&t, " cmd=0x");
    daguWifiTextAppendHex(&t, r->rollbackCmd, 4u);
    // The root port's command register before/after the F1 repair, next to the endpoint's rollback
    // value: `cmd` is what the *endpoint* kept, `rp_cmd` what the *RC* kept, and on a failed run the
    // two have to be read together or the AMSS stall has no address.
    daguWifiTextAppend(&t, " rp_cmd=0x");
    daguWifiTextAppendHex(&t, r->rpCmdBefore, 4u);
    daguWifiTextAppend(&t, "->0x");
    daguWifiTextAppendHex(&t, r->rpCmdAfter, 4u);
    daguWifiTextAppend(&t, " gfsr=0x");
    daguWifiTextAppendHex(&t, r->gfsr, 8u);
    // The link/UR evidence F6 adds. `parf` is the controller's own latch pair (interrupt status and
    // core errors), `devsta` the *endpoint's* Device Status with its UR-Detected bit: a UR that the
    // endpoint raised is a TLP that reached it and was refused, which is what a wrong BAR or a missing
    // MEM_SPACE on the RC looks like from the other end. 0xFFFFFFFF means the register did not answer.
    daguWifiTextAppend(&t, " parf=0x");
    daguWifiTextAppendHex(&t, r->parfIntStatus, 8u);
    daguWifiTextAppend(&t, "/0x");
    daguWifiTextAppendHex(&t, r->parfCoreErrs, 8u);
    daguWifiTextAppend(&t, " devsta=0x");
    daguWifiTextAppendHex(&t, r->epDevStatus, 8u);
    // C1-0's own numbers, whenever C1-0 is where the phase stopped. `rom_step` is 0..8 in execution
    // order, `rom_off` the chip-internal offset that step addressed, `rom_ap` the BAR0 offset the
    // access actually used, and `rom_sel`/`rom_echo` the window write and its readback -- 0x4000003C
    // and 0xFFFFFFFF together are the exact signature of a BAR0 mapped four bytes high (`v69`).
    if (r->stage == DAGU_WIFI_C_STAGE_ROM) {
        daguWifiTextAppend(&t, " rom=0x");
        daguWifiTextAppendHex(&t, r->romCtl, 8u);
        daguWifiTextAppend(&t, " rom_ms=");
        daguWifiTextAppendUint(&t, r->romMs, 1u);
        daguWifiTextAppend(&t, " rom_step=");
        daguWifiTextAppendUint(&t, r->romStep, 1u);
        daguWifiTextAppend(&t, " rom_off=0x");
        daguWifiTextAppendHex(&t, r->romOff, 1u);
        daguWifiTextAppend(&t, " rom_win=0x");
        daguWifiTextAppendHex(&t, r->romWin, 2u);
        daguWifiTextAppend(&t, " rom_ap=0x");
        daguWifiTextAppendHex(&t, r->romAperture, 5u);
        daguWifiTextAppend(&t, " rom_sel=0x");
        daguWifiTextAppendHex(&t, r->romSel, 1u);
        daguWifiTextAppend(&t, " rom_echo=0x");
        daguWifiTextAppendHex(&t, r->romEcho, 1u);
        daguWifiTextAppend(&t, " rom_data=0x");
        daguWifiTextAppendHex(&t, r->romData, 1u);
        daguWifiTextAppend(&t, " barpa=0x");
        daguWifiTextAppendHex(&t, r->barPa, 8u);
    }
}

// ---------------------------------------------------------------------------------------------
// Entry points.
//
// daguWifiPhaseCRun() is C-1 and only C-1. It refuses (DAGU_WIFI_C_ERR_GATE) unless BOTH records say
// the way is clear, executes the six steps in order, and on failure clears BUS_MASTER before
// returning. It never runs at boot: the console owns the trigger (`wifi.phasec`), because a phase
// that lets the endpoint master belongs to an operator watching the line it produces.
INT32 daguWifiPhaseCRun(const DaguWifiHal *hal, const DaguWifiPhaseAResult *phaseA,
                        const DaguWifiPhaseBResult *phaseB, const DaguWifiFirmwareSet *firmware,
                        DaguWifiPhaseCResult *out);

// The kernel binding (DaguWifiPhaseC.cpp, !DAGU_WIFI_HOSTED). Declared here because the console
// handler lives in DaguWifiPhaseA.cpp: one TU owns the sequence, the console only forwards.
//
// `dagu_wifi_phase_c_execute` deliberately takes *both* records: Phase B's is the arena the image is
// written into, and a C-1 run with the wrong one is the failure mode that would put BUS_MASTER on
// against an unmapped arena.
extern "C" VOID dagu_wifi_phase_c_execute(const DaguWifiPhaseAResult *phaseA,
                                          const DaguWifiPhaseBResult *phaseB,
                                          VOID (*emit)(VOID *ctx, const CHAR8 *str), VOID *ctx);

// Last Phase C record (never null; stage IDLE until something ran), for `wifi.status`.
extern "C" const DaguWifiPhaseCResult *dagu_wifi_phase_c_status(VOID);

#endif /* DAGU_WIFI_PHASE_C_H */

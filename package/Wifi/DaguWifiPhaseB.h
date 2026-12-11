// SPDX-License-Identifier: BSD-2-Clause-Patent
// dagu QCA6390 Wi-Fi Phase B: the decision half (pure) plus the contract between the sequence and
// its callers.
//
// Phase A answered "does the link train and does the QCA6390 answer its config space". Phase B is
// the first phase allowed to let the endpoint reach memory, and its whole design is one sentence:
//
//   from the moment this stream can issue DMA, it must have a legal, private, explainable stage-1
//   context -- and BUS_MASTER must still be off while that is being arranged.
//
// Everything in this header is a pure transformation of its arguments: no MMIO, no IOKit, no
// allocation, no global state. DaguWifiPhaseB.cpp owns the register sequence and the mappings;
// package/Wifi/tests drives both halves against a fake device model, which is why the numbers that
// matter (the CRC8 slot of BDF 0x0100, the SMR/S2CR encoding, the bank-selection rule, the BAR0
// size probe, the MHI/BHI judgement) are functions here instead of literals in the .cpp.
//
// Design sources: _work/modules/wifi/phase-b-design.md (register-level design and its nine hard
// red lines); drivers/iommu/arm-smmu-regs.h for every SMMU field; drivers/bus/mhi/core/
// mhi_internal.h for MHI/BHI; A650Smmu.cpp:392-445 for the CB image that already translates on
// this board; refs/other/...j716f for the BAR0 sizing and MSI-capability walk.
#ifndef DAGU_WIFI_PHASE_B_H
#define DAGU_WIFI_PHASE_B_H

#include "types.h"

#include "DaguWifiCore.h"

// ---------------------------------------------------------------------------------------------
// Two implementation levels of the same private stage-1 bank (phase-b-design.md §3). They differ
// in exactly one bit -- CBn.SCTLR.M -- and in nothing else, so a bring-up run can start on B-1 and
// switch to B-2 without touching the routing code.
//
//   B-1 PASSTHROUGH  SCTLR.M=0. The CB is still CBAR.TYPE=1 (S1_TRANS_S2_BYPASS); only stage-1
//                    translation is off. j716f drives the QCA6390 this way, but it uses a shared
//                    *bypass* bank; we keep our own translating CB, which is the point.
//   B-2 IDENTITY     SCTLR.M=1 plus an identity table that maps exactly one arena. An out-of-range
//                    DMA becomes a context fault (CBn.FSR / FAR readable, CBFRSYNRA carries the
//                    SID) instead of a global fault / bus abort. This is Phase B's target shape.
#define DAGU_WIFI_PHASEB_MODE_IDENTITY    0u
#define DAGU_WIFI_PHASEB_MODE_PASSTHROUGH 1u

// Console argument mapping for `wifi.phaseb`. The default is B-2 (the target form); `b1` exists so
// the first hardware gate can confirm the MHI read with the minimum number of moving parts.
#define DAGU_WIFI_PHASEB_ARG_DEFAULT  0
#define DAGU_WIFI_PHASEB_ARG_B1       1
#define DAGU_WIFI_PHASEB_ARG_B2       2
#define DAGU_WIFI_PHASEB_ARG_BAD      (-1)

// The arena this run should try to get. V1 is what Phase B and C-1 have always used (and the
// default, so nothing that does not ask for v2 changes behaviour); V2 is the 64 MiB window Phase C-2
// needs for its own layout. The value is a *request*, not a promise: allocateArena() walks its rung
// ladder and, for V2, falls back through 32 MiB and then the v1 rungs, so a machine that cannot
// serve 32 MiB still finishes Phase B and C-1 exactly as before -- C-2 then refuses with
// DAGU_WIFI_C2_ERR_ARENA rather than being handed an arena it cannot lay itself out in.
#define DAGU_WIFI_PHASEB_ARENA_DEFAULT 0u   // the 8 MiB v1 arena (DAGU_WIFI_ARENA_V1_BYTES)
#define DAGU_WIFI_PHASEB_ARENA_V2      2u   // the 64 MiB v2 arena (DAGU_WIFI_ARENA_V2_BYTES)

typedef struct DaguWifiPhaseBOptions {
    UINT32 mode;        // DAGU_WIFI_PHASEB_MODE_*
    UINT32 arenaRequest; // DAGU_WIFI_PHASEB_ARENA_*
} DaguWifiPhaseBOptions;

// ---------------------------------------------------------------------------------------------
// Stages. Numbered from 1 so a zeroed record reads as "never ran" the same way Phase A's does.
#define DAGU_WIFI_B_STAGE_IDLE      0u
#define DAGU_WIFI_B_STAGE_GATE      1u   // Phase A result inspected; nothing touched yet
#define DAGU_WIFI_B_STAGE_SMMU      2u   // windows mapped, SMMU first read, bank selected
#define DAGU_WIFI_B_STAGE_HASH      3u   // PARF BDF->SID slot for BDF 0x0100
#define DAGU_WIFI_B_STAGE_TABLE     4u   // stage-1 window tables built and cleaned
#define DAGU_WIFI_B_STAGE_CTX       5u   // context-bank image + SCTLR.M
#define DAGU_WIFI_B_STAGE_ROUTE     6u   // S2CR then SMR, readback, TLBIALLNSNH
#define DAGU_WIFI_B_STAGE_BAR       7u   // iATU region 1, MEM_BASE_LIMIT, BAR0, MEM_SPACE
#define DAGU_WIFI_B_STAGE_MHI       8u   // BAR0 mapped, MHI/BHI first read
#define DAGU_WIFI_B_STAGE_MSI       9u   // MSI capability -> arena-tail sink, MME, ASPM off
#define DAGU_WIFI_B_STAGE_DONE      10u

// Errors. Deliberately in their own range (-20..-32): a line that says err=-24 is Phase B's, and
// a reader never has to wonder whether -9 meant "no endpoint" or "no free bank".
#define DAGU_WIFI_B_ERR_NONE        (0)
#define DAGU_WIFI_B_ERR_ARG         (-20)  // null result, bad mode, incomplete HAL
#define DAGU_WIFI_B_ERR_GATE        (-21)  // Phase A did not end at L0 with the QCA6390 present
#define DAGU_WIFI_B_ERR_MAP         (-22)  // a window could not be mapped
#define DAGU_WIFI_B_ERR_SMMU        (-23)  // SMMU absent/unusable/CLIENTPD/CACHE_LOCK
#define DAGU_WIFI_B_ERR_HASH        (-24)  // slot 0x15 did not read back as our BDF->SID entry
#define DAGU_WIFI_B_ERR_BANK        (-25)  // no unused context bank, or no free SMR slot
// Which allocation a `berr=-26` died on. Recorded (with the size, the masks tried and the last
// physical address the HAL returned) so a failure line names its own cause instead of saying only
// "alloc failed" -- the `bstg=4 berr=-26` report had nothing else to go on.
#define DAGU_WIFI_ALLOC_NONE        0u
#define DAGU_WIFI_ALLOC_PT_POOL     1u   // stage-1 table pool: one allocation per table page
#define DAGU_WIFI_ALLOC_ARENA       2u   // firmware arena, mapped into the 0xA0000000 window
#define DAGU_WIFI_ALLOC_MSI_SINK    3u   // B-1 only: a standalone 4 KiB MSI sink page
// How many allocations one run can own at once: the page-granular table pool, the arena segments (one
// for the contiguous 8 MiB block, up to DAGU_WIFI_ARENA_SEG_COUNT for the fallback) and, in B-1
// only, the standalone sink (B-2 carves it out of the arena). The kernel HAL sizes its descriptor
// table from this, so growing the pool or the segment cap cannot silently turn into "allocDma
// refused because the slot array is full".
#define DAGU_WIFI_PHASEB_DMA_SLOTS \
    (DAGU_WIFI_PT_POOL_TABLES + DAGU_WIFI_ARENA_SEG_COUNT + 1u)
#define DAGU_WIFI_B_ERR_ALLOC       (-26)  // page-table pool / DMA arena / MSI sink allocation
#define DAGU_WIFI_B_ERR_TABLE       (-27)  // arena not mappable by the stage-1 geometry
#define DAGU_WIFI_B_ERR_CTX         (-28)  // a context-bank register did not read back
#define DAGU_WIFI_B_ERR_ROUTE       (-29)  // SMR/S2CR did not read back, or TLBI never synced
#define DAGU_WIFI_B_ERR_BAR         (-30)  // BAR0 sizing/assignment/iATU/MEM_BASE_LIMIT
#define DAGU_WIFI_B_ERR_MHI         (-31)  // MHI/BHI first-read judgement failed
#define DAGU_WIFI_B_ERR_MSI         (-32)  // no MSI capability, or its configuration did not stick

// Per-field reasons behind DAGU_WIFI_B_ERR_MHI / _MSI. Recorded in the result so a failure line
// says which judgement failed instead of just "MHI".
#define DAGU_WIFI_MHI_FAIL_REGLEN   BIT(0)
#define DAGU_WIFI_MHI_FAIL_CHDB     BIT(1)
#define DAGU_WIFI_MHI_FAIL_ERDB     BIT(2)
#define DAGU_WIFI_MHI_FAIL_BHIOFF   BIT(3)
#define DAGU_WIFI_MHI_FAIL_BHIEOFF  BIT(4)
#define DAGU_WIFI_MHI_FAIL_STATUS   BIT(5)
#define DAGU_WIFI_MHI_FAIL_CTRL     BIT(6)
#define DAGU_WIFI_MHI_FAIL_VER      BIT(7)
#define DAGU_WIFI_MHI_FAIL_EXECENV  BIT(8)
#define DAGU_WIFI_MHI_FAIL_BHISTAT  BIT(9)
#define DAGU_WIFI_MHI_FAIL_LAYOUT   (DAGU_WIFI_MHI_FAIL_REGLEN | DAGU_WIFI_MHI_FAIL_CHDB | \
                                     DAGU_WIFI_MHI_FAIL_ERDB | DAGU_WIFI_MHI_FAIL_BHIOFF | \
                                     DAGU_WIFI_MHI_FAIL_BHIEOFF)

#define DAGU_WIFI_MSI_FAIL_NONE     ((UINT32)0u)
#define DAGU_WIFI_MSI_FAIL_CAP      BIT(0)   // no MSI capability in the chain
#define DAGU_WIFI_MSI_FAIL_ADDR     BIT(1)   // Message Address did not read back
#define DAGU_WIFI_MSI_FAIL_CONTROL  BIT(2)   // MSI Enable / MME did not read back
#define DAGU_WIFI_MSI_FAIL_ASPM     BIT(3)   // Link Control still has L0s/L1 enabled

// How the MSI capability ended up. ARMED means the endpoint was given an address it can carry and
// MSI Enable is set in the readback; POLL means the sink is real memory inside the identity map but
// the capability cannot name it (a 32-bit Message Address with the arena above 4 GiB), so the
// capability is left *disabled* and the firmware must be driven by polling -- which is exactly what
// C-1 does. NONE is "never reached". A polled run is a pass, not a failure: the alternative would be
// to disarm the endpoint's ability to reach memory altogether on a machine whose only free memory
// sits above 4 GiB, and then C-1 could not run at all.
#define DAGU_WIFI_MSI_MODE_NONE     ((UINT32)0u)
#define DAGU_WIFI_MSI_MODE_ARMED    ((UINT32)1u)
#define DAGU_WIFI_MSI_MODE_POLL     ((UINT32)2u)

// How many context banks the bank-scan diagnostic keeps verbatim. Three is enough to show the
// tail the selector starts from (NUMCB-1, -2, -3) in one log line, which is what a `berr=-25`
// needed and did not have.
#define DAGU_WIFI_PHASEB_TAIL_BANKS 3u

// ---------------------------------------------------------------------------------------------
// What Phase B measured. One struct, every register a later phase or an operator may ask about.
typedef struct DaguWifiPhaseBResult {
    UINT32 stage;    // DAGU_WIFI_B_STAGE_*
    INT32  error;    // DAGU_WIFI_B_ERR_*
    BOOL   attempted;
    BOOL   gateOk;
    UINT32 mode;     // DAGU_WIFI_PHASEB_MODE_*

    // apps-SMMU identity, as read before anything was written.
    UINT32 scr0;
    UINT32 acr;
    UINT32 idr0;
    UINT32 idr1;
    UINT32 idr2;
    UINT32 gfsr;
    UINT32 numSmr;
    UINT32 numCb;
    UINT32 pages;      // 1 << (NUMPAGENDXB + 1)
    UINT32 cbBaseOff;  // pages * 4096, i.e. where CB0 lives inside the SMMU window
    BOOL   cacheLockCleared;

    // Bank-scan diagnostic. Captured while the scan runs, so a `berr=-25` line can say what the
    // tail banks actually read without a second attempt on a boot that already wrote registers.
    // tailBank[0] is always NUMCB-1; entries run downwards. tailBusy is the DAGU_WIFI_CB_BUSY_*
    // mask, so 0x20 on entry 0 is "that is the shared bypass bank" and 0x03 is "something routes
    // here and it is translating".
    UINT32 referencedBanks;   // how many banks an S2CR names
    UINT32 busyBanks;         // how many banks are refused on their own record (registers or index)
    UINT32 tailCount;         // entries captured: min(numCb, DAGU_WIFI_PHASEB_TAIL_BANKS)
    UINT32 tailBank[DAGU_WIFI_PHASEB_TAIL_BANKS];
    UINT32 tailCbar[DAGU_WIFI_PHASEB_TAIL_BANKS];
    UINT32 tailSctlr[DAGU_WIFI_PHASEB_TAIL_BANKS];
    UINT64 tailTtbr0[DAGU_WIFI_PHASEB_TAIL_BANKS];
    UINT32 tailBusy[DAGU_WIFI_PHASEB_TAIL_BANKS];

    // The private bank and the stream route.
    UINT32 smrSlot;
    UINT32 bank;
    UINT32 cbCbar;
    UINT32 cbSctlr;
    UINT32 cbTtbcr;      // TTBCR readback: its T0SZ field is checked against t0sz
    UINT32 cbActlr;
    UINT32 cbTtbr0Lo;
    UINT32 cbTtbr0Hi;
    UINT32 cbfrsynra;
    UINT32 s2cr;
    UINT32 smr;
    BOOL   tbuHalted;    // the SMR-readback fallback was used
    // `bstg=5 berr=-28` forensics. Recorded by the same sweep the sequence already does, so the line
    // costs no extra register access: ctxRecorded says the CB stage ran (nothing is printed for a
    // stage that never touched a bank), ctxFailReg is the DAGU_WIFI_CB_REG_* that refused its image
    // or DAGU_WIFI_CB_REG_NONE when all of them matched, and the rest is the whole image exactly as
    // it read back. ctxTolerated keeps the deviations this IP is allowed to make (SCTLR.ASIDPNE
    // dropped, TTBCR2.TBI0/TBI1 raised), so "passed with masks" is visible instead of silent.
    BOOL   ctxRecorded;
    UINT32 ctxFailReg;
    UINT32 ctxFailWrote;
    UINT32 ctxFailRead;
    UINT32 ctxTolerated;
    UINT32 ctxCbar;
    UINT32 ctxCba2r;
    UINT32 ctxTtbcr2;
    UINT32 ctxTtbcr;
    UINT64 ctxTtbr0;
    UINT32 ctxMair0;
    UINT32 ctxMair1;
    UINT32 ctxSctlr;
    // TRUE when the CB-local invalidate never drained: the image matched, so ctxFailReg stays NONE,
    // and this is what tells the two -28 shapes apart in the log.
    BOOL   ctxDrainStuck;
    // Stage-1 tables (B-2 only; zero in B-1).
    BOOL   identityMap;   // VA == PA: only ever true if the arena happened to be put at dmaBase
    // The device-visible base of arena byte+0. In B-2 this is DAGU_WIFI_IOVA_BASE (0xA0000000): the
    // tables translate that window to the arena's physical memory, so *every* address the endpoint's
    // firmware is handed is below 4 GiB no matter where the allocator put the memory. 0 in B-1.
    // Phase C turns an arena byte offset `off` into the address the chip must be given as
    // `dmaBase + off`; the CPU still touches the arena through arenaVa[] and cleans by arenaPa[].
    UINT64 dmaBase;
    UINT64 rootPa;
    // The arena, one entry per physically contiguous segment (the *output* side of the map).
    // arenaSegs == 1 means "one contiguous block" whose size is arenaPageBytes: 8 MiB for the v1
    // arena, and it is the only shape a single block may take in the v1 request -- no rung there asks
    // for more than 8 MiB (a 64/32/16 MiB contiguous request hangs a booted 6 GiB machine). The v2
    // arena is built from 512 KiB runs only: 128 x 512 KiB and its 32 MiB floor as 64 x 512 KiB, then
    // the v1 tail (16 x 512 KiB). There is no 4 MiB rung and no 8 MiB one -- a 4 MiB unit is neither of
    // Phase C-1's shapes, and an 8 MiB run is exactly the ask a booted 6 GiB machine no longer serves
    // (see DaguWifiBoard.h and the ladder's own comment in DaguWifiPhaseB.cpp).
    // Phase C hands segment i to BHI segment i, which is why the table is kept rather than only the
    // total. Phase C-2 lays itself out at fixed *arena byte* offsets (IPCR at 6 MiB, m3.bin at 7 MiB),
    // so what it needs is that those two regions each sit inside one unit -- which every shape here
    // satisfies, since the units are all >= 512 KiB and both offsets are 512 KiB aligned. What it
    // refuses, with DAGU_WIFI_C2_ERR_ARENA, is an arena below 32 MiB: the v1 tail is a Phase B
    // success and a C-2 refusal, and the record says which.
    UINT64 arenaPa[DAGU_WIFI_ARENA_SEG_COUNT];  // segment base PA (the *output* side of the map)
    UINT32 arenaSegs;       // segments live: 1 (contiguous) .. DAGU_WIFI_ARENA_SEG_COUNT
    UINT32 arenaPageBytes;  // bytes per segment: 8 MiB (v1 top) or DAGU_WIFI_ARENA_SEG_BYTES -- never more
    UINT32 arenaBytes;      // total bytes mapped (arenaSegs * arenaPageBytes)
    UINT32 arenaRequested;  // DAGU_WIFI_PHASEB_ARENA_* the run was asked for (diagnosis only)
    // The segment count of the rung that was live when the run stopped -- the `balloc` line's
    // denominator. It is the *rung's* number and not the arena's cap (128) because "5 of 16" is what
    // an operator needs when the v1 ladder is the one that gave up; 0 means no rung was attempted.
    UINT32 arenaRungSegs;
    UINT32 t0sz;            // stage-1 VA width the map was built for: 32 with the fixed window (0 in B-1)
    // The *CPU* view of the same segments. Phase C has to memcpy a 4.3 MiB firmware image into the
    // arena and clean it, and the memory only ever exists as an allocDma() result, so the pointers
    // are published here instead of being re-derived (or re-mapped uncached) by Phase C. They are
    // valid exactly while arenaSegs > 0, i.e. on a B-2 run whose allocations were kept -- which is
    // what the success path does on purpose (the CB points at the root table, so nothing may move).
    volatile UINT32 *arenaVa[DAGU_WIFI_ARENA_SEG_COUNT];

    // Allocation diagnosis. A `berr=-26` that says nothing else cost one flash cycle, so every
    // allocation names itself before it is attempted: allocWhich is DAGU_WIFI_ALLOC_*, allocBytes
    // the requested size, allocTries how many physical masks were tried, allocMask the last mask
    // handed to the HAL (allocMaskBits its width: 32 for below-4 GiB, 36 for the SMMU's OAS) and
    // allocPa the last physical address the HAL returned, i.e. the block that was rejected because
    // it was outside every legal geometry. allocPa is 0 when the HAL refused without returning one.
    UINT32 allocWhich;
    UINT32 allocBytes;
    UINT32 allocTries;
    UINT32 allocMaskBits;
    UINT64 allocMask;
    UINT64 allocPa;
    UINT32 allocSegs;   // arena segments already live when the fallback died (0..SEG_COUNT-1)
    // Blocks the allocator handed back and the run refused (outside every legal geometry), and the
    // last such address. Kept across success on purpose: a boot that *worked* but only after
    // throwing a block away is exactly what an operator wants to see on the summary line, and the
    // allocation-time fields above are reset by the next (successful) allocation.
    UINT32 rejectCount;
    UINT64 rejectPa;

    // PARF BDF->SID. The four raw values are what makes a future `berr=-24` readable from one log
    // line: what the slot held before this step ran, what it holds after, and what the translation
    // config register says about whether the table is even consulted.
    UINT32 bdfHash;          // expected 0x15 for BDF 0x0100
    UINT32 bdfEntry;         // value in the slot after the step (== 0x01000100 on success)
    UINT32 bdfHashBefore;    // slot 0x15 as read *before* the table was zeroed (residue/empty/ours)
    UINT32 bdfHashAfter;     // slot 0x15 as read back after our write
    UINT32 bdfSlotClass;     // DAGU_WIFI_BDF_SLOT_* classification of bdfHashBefore
    UINT32 bdfTableNonzero;  // non-zero slots found before zeroing (0..256): was the table dirty?
    UINT32 bdfTableDirtyAfter; // non-zero slots after the zeroing pass: 0 proves the wipe took
    UINT32 parfCfg;          // PARF_BDF_TO_SID_CFG as read before the bypass bit was cleared
    UINT32 parfCfgAfter;     // ... and as read back after the RMW
    BOOL   bdfPreexisting;   // the slot already held our entry (rewrite was a no-op)
    BOOL   bdfTableCleared;  // all 256 slots were zeroed before the entry was written

    // BAR0 / iATU / command register.
    UINT32 bar0Mask;         // sizing readback
    UINT32 bar0Size;         // ~(mask & ~0xF) + 1
    UINT32 bar0Assigned;     // config 0x10 readback
    UINT32 epCommand;        // config 0x04 readback (BUS_MASTER must be 0 here)
    UINT32 rpMemWin;         // DBI MEM_BASE_LIMIT readback
    UINT32 atuCr2;           // iATU region 1 control readback

    // MHI / BHI first read.
    UINT32 mhiReglen;
    UINT32 mhiVer;
    UINT32 mhiCfg;
    UINT32 mhiChdb;
    UINT32 mhiErdb;
    UINT32 mhiBhi;
    UINT32 mhiBhie;
    UINT32 mhiCtrl;
    UINT32 mhiStatus;
    // The BHI block is only read once the layout judgement passed, so `mhiRecorded` says whether
    // the chip was ever asked for its version/execution environment. Without it a layout failure
    // would print `bhi_min=0` in the diagnostic line as if the BHI had answered zero -- which is
    // exactly how `v67 bv=0x00000000` was misread.
    BOOL   mhiRecorded;
    UINT32 bhiMinor;         // BHI_BHIVERSION_MINOR as read (= bhiVer >> 16)
    UINT32 bhiMajor;         // BHI_BHIVERSION_MAJOR as read (= bhiVer & 0xFFFF)
    UINT32 bhiVer;           // (VER_MINOR << 16) | VER_MAJOR, expected 0x00020001
    UINT32 bhiExecEnv;       // 0 = PBL (the only acceptable value in Phase B)
    UINT32 bhiStatus;
    UINT32 bhiErrCode;
    UINT32 mhiFail;          // DAGU_WIFI_MHI_FAIL_*

    // MSI.
    UINT32 msiCapOff;
    UINT32 msiControl;
    UINT32 msiAddrLo;
    UINT32 msiAddrHi;        // Message Address high half (written only for a 64-bit capability)
    UINT32 msiData;          // Message Data as written (0: the sink is polled, never decoded)
    UINT32 msiFail;          // DAGU_WIFI_MSI_FAIL_*
    // Where the sink actually is, and whether the endpoint was *armed* with it. On a B-2 run the sink
    // is the last 4 KiB of the arena -- inside the stage-1 map by construction, which is why the MSI
    // write can no longer fault once BUS_MASTER goes on, and why `berr=-26` cannot happen here.
    // `msiSinkDma` is the half that goes into the capability: dmaBase + tail offset, which the fixed
    // 0xA0000000 window lands at 0xA07FF000 -- below 4 GiB, so this board's 32-bit Message Address
    // *can* name it even though the memory behind it is above 4 GiB. That is the difference `v68`
    // needed: `msiMode=armed` is now reachable whatever the allocator returns. A sink the capability
    // still cannot carry (a 32-bit one with --dmaBase off, i.e. B-1) is left disabled rather than
    // pointed at a truncated address.
    UINT32 msiMode;          // DAGU_WIFI_MSI_MODE_*
    UINT64 msiSinkPa;        // physical base of the sink page (arena tail, or a B-1 allocation)
    UINT64 msiSinkDma;       // device-visible base of the same page: what Message Address gets
} DaguWifiPhaseBResult;

static inline VOID daguWifiPhaseBResultReset(DaguWifiPhaseBResult *out)
{
    if (out == nullptr) {
        return;
    }
    out->stage = DAGU_WIFI_B_STAGE_IDLE;
    out->error = DAGU_WIFI_B_ERR_NONE;
    out->attempted = false;
    out->gateOk = false;
    out->mode = DAGU_WIFI_PHASEB_MODE_IDENTITY;

    out->scr0 = 0u;
    out->acr = 0u;
    out->idr0 = 0u;
    out->idr1 = 0u;
    out->idr2 = 0u;
    out->gfsr = 0u;
    out->numSmr = 0u;
    out->numCb = 0u;
    out->pages = 0u;
    out->cbBaseOff = 0u;
    out->cacheLockCleared = false;

    out->referencedBanks = 0u;
    out->busyBanks = 0u;
    out->tailCount = 0u;
    for (UINT32 i = 0u; i < DAGU_WIFI_PHASEB_TAIL_BANKS; i++) {
        out->tailBank[i] = 0u;
        out->tailCbar[i] = 0u;
        out->tailSctlr[i] = 0u;
        out->tailTtbr0[i] = 0u;
        out->tailBusy[i] = 0u;
    }

    out->smrSlot = 0u;
    out->bank = 0u;
    out->cbCbar = 0u;
    out->cbSctlr = 0u;
    out->cbTtbcr = 0u;
    out->cbActlr = 0u;
    out->cbTtbr0Lo = 0u;
    out->cbTtbr0Hi = 0u;
    out->cbfrsynra = 0u;
    out->s2cr = 0u;
    out->smr = 0u;
    out->tbuHalted = false;
    out->ctxRecorded = false;
    out->ctxFailReg = DAGU_WIFI_CB_REG_NONE;
    out->ctxFailWrote = 0u;
    out->ctxFailRead = 0u;
    out->ctxTolerated = 0u;
    out->ctxCbar = 0u;
    out->ctxCba2r = 0u;
    out->ctxTtbcr2 = 0u;
    out->ctxTtbcr = 0u;
    out->ctxTtbr0 = 0u;
    out->ctxMair0 = 0u;
    out->ctxMair1 = 0u;
    out->ctxSctlr = 0u;
    out->ctxDrainStuck = false;
    out->identityMap = false;
    out->dmaBase = 0u;
    out->rootPa = 0u;
    for (UINT32 i = 0u; i < DAGU_WIFI_ARENA_SEG_COUNT; i++) {
        out->arenaPa[i] = 0u;
        out->arenaVa[i] = nullptr;
    }
    out->arenaSegs = 0u;
    out->arenaPageBytes = 0u;
    out->arenaBytes = 0u;
    out->arenaRequested = DAGU_WIFI_PHASEB_ARENA_DEFAULT;
    out->arenaRungSegs = 0u;
    out->t0sz = 0u;

    out->allocSegs = 0u;
    out->rejectCount = 0u;
    out->rejectPa = 0u;
    out->allocWhich = DAGU_WIFI_ALLOC_NONE;
    out->allocBytes = 0u;
    out->allocTries = 0u;
    out->allocMaskBits = 0u;
    out->allocMask = 0u;
    out->allocPa = 0u;

    out->bdfHash = 0u;
    out->bdfEntry = 0u;
    out->bdfHashBefore = 0u;
    out->bdfHashAfter = 0u;
    out->bdfSlotClass = 0u;   // DAGU_WIFI_BDF_SLOT_EMPTY, defined with the slot helpers below
    out->bdfTableNonzero = 0u;
    out->bdfTableDirtyAfter = 0u;
    out->parfCfg = 0u;
    out->parfCfgAfter = 0u;
    out->bdfPreexisting = false;
    out->bdfTableCleared = false;

    out->bar0Mask = 0u;
    out->bar0Size = 0u;
    out->bar0Assigned = 0u;
    out->epCommand = 0u;
    out->rpMemWin = 0u;
    out->atuCr2 = 0u;

    out->mhiReglen = 0u;
    out->mhiVer = 0u;
    out->mhiCfg = 0u;
    out->mhiChdb = 0u;
    out->mhiErdb = 0u;
    out->mhiBhi = 0u;
    out->mhiBhie = 0u;
    out->mhiCtrl = 0u;
    out->mhiStatus = 0u;
    out->mhiRecorded = false;
    out->bhiMinor = 0u;
    out->bhiMajor = 0u;
    out->bhiVer = 0u;
    out->bhiExecEnv = 0u;
    out->bhiStatus = 0u;
    out->bhiErrCode = 0u;
    out->mhiFail = 0u;

    out->msiCapOff = 0u;
    out->msiControl = 0u;
    out->msiAddrLo = 0u;
    out->msiAddrHi = 0u;
    out->msiData = 0u;
    out->msiFail = DAGU_WIFI_MSI_FAIL_NONE;
    out->msiMode = DAGU_WIFI_MSI_MODE_NONE;
    out->msiSinkPa = 0u;
    out->msiSinkDma = 0u;
}

// ---------------------------------------------------------------------------------------------
// HAL completeness for Phase B. allocDma/freeDma are required in both modes (the MSI sink is
// ordinary memory even in B-1); flush is required only where a page table is handed to the walker.
static inline BOOL daguWifiPhaseBHalComplete(const DaguWifiHal *hal, UINT32 mode)
{
    if (!daguWifiHalComplete(hal) || (hal->allocDma == nullptr) || (hal->freeDma == nullptr)) {
        return false;
    }
    if (mode == DAGU_WIFI_PHASEB_MODE_PASSTHROUGH) {
        return true;
    }
    return (mode == DAGU_WIFI_PHASEB_MODE_IDENTITY) && (hal->flush != nullptr);
}

// ---------------------------------------------------------------------------------------------
// Gate. Phase B is only allowed to exist if Phase A ended at L0 with the QCA6390 answering
// 0x110117CB. Anything else -- never ran, failed early, wrong vendor, link down -- is refused
// *before the first MMIO*, which is the whole point: at that moment nothing can have been made
// worse, and SMMU/BAR are untouched.
static inline INT32 daguWifiPhaseBGateError(const DaguWifiPhaseAResult *phaseA)
{
    if (phaseA == nullptr) {
        return DAGU_WIFI_B_ERR_ARG;
    }
    if (!phaseA->attempted || (phaseA->error != DAGU_WIFI_ERR_NONE) ||
        (phaseA->stage != DAGU_WIFI_STAGE_DONE)) {
        return DAGU_WIFI_B_ERR_GATE;
    }
    if (!phaseA->linkUp || !phaseA->epFound || (phaseA->epId != DAGU_WIFI_QCA_VENDOR_DEVICE)) {
        return DAGU_WIFI_B_ERR_GATE;
    }
    return DAGU_WIFI_B_ERR_NONE;
}

// ---------------------------------------------------------------------------------------------
// PARF BDF->SID hash table (phase-b-design.md §2.2).
//
// The vendor hardware does not derive a stream ID from the requester ID: pci-msm fills a 256-entry
// table at PARF + 0x2000, indexed by crc8(bdf as two big-endian bytes), with the entry
// `BDF << 16 | pcie_sid << 8 | NEXT`. pcie_sid is `smmu_sid - smmu_sid_base`, so our stream is
// `0x1c01 - 0x1c00 = 1` and BDF 0x0100 lands in slot 0x15.
//
// Both reference implementations treat the table as scratch SRAM that must be *cleared*, not as a
// structure to merge into:
//
//   pci-msm.c:4851-4861  `static void msm_pcie_config_sid()` opens with
//                        /* Registers need to be zero out first */
//                        memset_io(bdf_to_sid_base, 0, CRC8_TABLE_SIZE * sizeof(u32));
//                        and only then programs the entries. `CRC8_TABLE_SIZE` is 256
//                        (include/linux/crc8.h:33).
//   J716fWcnProbe.cpp:1413-1418 (same SM8250 + QCA6390 pair) zeroes all 256 words, clears bit 0
//                        of PARF_BDF_TO_SID_CFG, and only then writes the one entry.
//
// So this file follows that order: read the slot for the record, zero the whole table, clear the
// CFG bypass bit, write ours, read it back. The boot-time value in the slot is *evidence*, never a
// reason to stop: on v64 it was a non-zero residue left by an earlier stage of the boot chain, and
// refusing to touch it is what produced `bstg=3 berr=-24`.
//
// The design's old trap note still holds for the readback: the RC's own BDF 0x0000 hashes to 0x00
// and encodes to 0x00000000 -- identical to an empty slot. "The table is not all zeroes" is
// therefore never the test; the test is whether *our* slot holds *our* entry afterwards.
static inline UINT32 daguWifiBdfCrc8(UINT16 bdf)
{
    // MSM_PCIE_CRC8_POLYNOMIAL = BIT2|BIT1|BIT0, MSB-first, init 0 (pci-msm.c:167,7179).
    const UINT8 bytes[2] = {(UINT8)(bdf >> 8), (UINT8)(bdf & 0xFFu)};
    UINT8 crc = 0u;

    for (UINT32 i = 0u; i < 2u; i++) {
        crc ^= bytes[i];
        for (UINT32 bit = 0u; bit < 8u; bit++) {
            crc = ((crc & 0x80u) != 0u) ? (UINT8)(((UINT32)crc << 1) ^ 0x07u) : (UINT8)((UINT32)crc << 1);
        }
    }
    return (UINT32)crc;
}

static inline UINT32 daguWifiBdfSidEntry(UINT16 bdf, UINT32 pcieSid)
{
    return (((UINT32)bdf) << 16) | ((pcieSid & 0xFFu) << 8);
}

// Classification of one table slot, which is now only a *description of what was found*, not a
// branch the sequence takes (the table is zeroed and rewritten either way, see above):
//   0 EMPTY   -- all zero: nothing was left in the slot
//   1 OURS    -- already holds BDF<<16 | 1<<8: an earlier stage programmed it, and the rewrite is
//                idempotent
//   2 FOREIGN -- some other value: a residue/another BDF. Zeroing it is the whole point of the
//                reference sequence; on v64 exactly this was the berr=-24.
#define DAGU_WIFI_BDF_SLOT_EMPTY   0u
#define DAGU_WIFI_BDF_SLOT_OURS    1u
#define DAGU_WIFI_BDF_SLOT_FOREIGN 2u

static inline UINT32 daguWifiBdfSlotClass(UINT32 entry, UINT16 bdf)
{
    if (entry == 0u) {
        return DAGU_WIFI_BDF_SLOT_EMPTY;
    }
    if ((entry >> 16) == (UINT32)bdf) {
        return DAGU_WIFI_BDF_SLOT_OURS;
    }
    return DAGU_WIFI_BDF_SLOT_FOREIGN;
}

static inline const CHAR8 *daguWifiBdfSlotClassName(UINT32 slotClass)
{
    switch (slotClass) {
    case DAGU_WIFI_BDF_SLOT_EMPTY: return "empty";
    case DAGU_WIFI_BDF_SLOT_OURS: return "ours";
    case DAGU_WIFI_BDF_SLOT_FOREIGN: return "foreign";
    default: return "?";
    }
}

static inline UINT32 daguWifiBdfSlotOffset(UINT32 hash)
{
    return DAGU_WIFI_PARF_BDF_TO_SID_TABLE + 4u * (hash & 0xFFu);
}

// ---------------------------------------------------------------------------------------------
// apps-SMMU capability decode (phase-b-design.md §2.2 / §4.2).
//
// This IP is stage-1 only (ID0.S2TS=0, ID1.NUMS2CB=0) with 4 KiB pages and 36-bit addresses. The
// check is deliberately about *shape*, not about exact model numbers: NUMPAGENDXB and NUMCB come
// from the registers (the design's 6/74 are XBL's word for it, not runtime reads), and the CB base
// is derived from them instead of being assumed to be 0x80000.
typedef struct DaguWifiSmmuCaps {
    BOOL   valid;
    UINT32 numSmr;
    UINT32 numCb;
    UINT32 numS2Cb;
    UINT32 pages;
    UINT32 cbBaseOff;
    UINT32 iasCode;
    BOOL   stage1Only;
    BOOL   exids;
    BOOL   ptr4k;
} DaguWifiSmmuCaps;

static inline BOOL daguWifiSmmuDecodeCaps(UINT32 idr0, UINT32 idr1, UINT32 idr2,
                                         DaguWifiSmmuCaps *out)
{
    if (out == nullptr) {
        return false;
    }
    out->valid = false;
    out->numSmr = idr0 & DAGU_WIFI_SMMU_ID0_NUMSMRG_MASK;
    out->numCb = idr1 & DAGU_WIFI_SMMU_ID1_NUMCB_MASK;
    out->numS2Cb = (idr1 >> DAGU_WIFI_SMMU_ID1_NUMS2CB_SHIFT) & DAGU_WIFI_SMMU_ID1_NUMS2CB_MASK;
    const UINT32 ndxb = (idr1 >> DAGU_WIFI_SMMU_ID1_NUMPAGENDXB_SHIFT) &
                        DAGU_WIFI_SMMU_ID1_NUMPAGENDXB_MASK;
    out->pages = 1u << (ndxb + 1u);
    out->cbBaseOff = out->pages * DAGU_WIFI_PT_PAGE_BYTES;
    out->iasCode = idr2 & DAGU_WIFI_SMMU_ID2_IAS_MASK;
    out->exids = ((idr0 & DAGU_WIFI_SMMU_ID0_EXIDS) != 0u);
    out->ptr4k = ((idr2 & DAGU_WIFI_SMMU_ID2_PTFS_4K) != 0u);
    out->stage1Only = ((idr0 & DAGU_WIFI_SMMU_ID0_S1TS) != 0u) &&
                      ((idr0 & DAGU_WIFI_SMMU_ID0_S2TS) == 0u);

    // Shape checks. S1TS required (we need stage-1), S2TS forbidden (this IP has no stage-2 bank),
    // 4 KiB pages required, at least two banks and two SMRs, and the CB array plus every bank must
    // fit inside the one 1 MiB window we map. EXIDS is recorded, not required either way: it
    // changes the SMR encoding, and the sequence refuses to run if it is set because the design
    // and every reference implementation assume the exact-match form.
    const UINT32 cbSpan = out->cbBaseOff + out->numCb * DAGU_WIFI_PT_PAGE_BYTES;
    out->valid = out->stage1Only && out->ptr4k && !out->exids && (out->numCb >= 2u) &&
                 (out->numSmr >= 2u) && (out->pages >= 1u) && (cbSpan <= DAGU_WIFI_SMMU_SIZE) &&
                 (out->iasCode >= 1u);  // 1 => 36-bit, the smallest that covers this board's RAM
    return out->valid;
}

// ---------------------------------------------------------------------------------------------
// Bank selection (phase-b-design.md §4.3, corrected against the real apps-SMMU). A *scan*, not a
// table snapshot: the sequence reads each register once and feeds it here, so there is no
// 256-entry array on the stack and no chance of a "select from a stale copy" bug.
//
// A bank is ours to take iff every one of these holds -- "nothing routes to it, nothing translates
// through it, no page table is installed, no stage-2 owner picked it, it is not the bypass bank":
//
//   referenced == false              // no S2CR names it, whether its SMR is VALID or not
//   SCTLR.M == 0                     // not translating (the other SCTLR bits are not ownership)
//   TTBR0[51:12] == 0                // no table is installed (ASID alone does not count)
//   CBAR.VMID == 0, CBAR.TYPE <= 1    // no stage-2 owner
//   bank != NUMCB-1                  // the shared bypass bank (see below)
//
//   bank = max(candidates)           // from the tail: the firmware allocates low-to-high
//
// Why not the old `CBAR == 0 && SCTLR == 0 && TTBR0 == 0`: those are the reset values of a *cold*
// SMMU-500, and this block is not cold. XBL hands the apps-SMMU over in its bypass/handoff shape:
// CBAR.TYPE = S1_TRANS_S2_BYPASS = 0x00010000 (drivers/iommu/arm-smmu-regs.h:152) with the SCTLR
// fault bits left set -- on this very board the display's handoff bank reads CBAR type 1 and
// SCTLR 0xE0, i.e. "translation off, fault reporting on" (package/NativeUfs-dagu/NativeUfs.cpp:1550).
// The DT has `qcom,skip-init` (.cache/device-dump-20261201/fdt.dts:11853), so Linux never
// normalises them either: its reset only writes SCTLR=0 for unassigned banks and never touches
// CBAR (arm-smmu.c:2298-2300, 4903-4908). Demanding all-zero therefore rejects *every* bank on the
// device and the failure is `berr=-25` with 74 banks scanned, which is exactly what was measured.
// The board's own working planner already uses the reduced test -- "translation off and no valid
// stream routes here" (package/NativeUfs-dagu/SmmuTakeover.h:154-166).
//
// The top bank, NUMCB-1, is never a candidate whatever its registers say. On this SoC it is the
// shared bypass bank: the storage path claims it for its pass-through streams (SmmuTakeover.h:45-46,
// the Linux qcom bypass_quirk, NativeUfs.cpp:302-312) and the display planner refuses to hand it out
// (SmmuTakeover.h:139-140,154-155). A private *translating* bank there would either disable the
// storage's bypass or route its DMA through a table that does not map it.
#define DAGU_WIFI_SMMU_SLOT_NONE ((UINT32)0xFFFFFFFFu)

typedef struct DaguWifiSmmuScan {
    UINT32 numSmr;
    UINT32 numCb;
    UINT32 usedCb[DAGU_WIFI_SMMU_BANK_WORDS];  // an S2CR points here
    UINT32 busyCb[DAGU_WIFI_SMMU_BANK_WORDS];  // not takeable: SCTLR.M / TTBR0 / CBAR / top bank
    UINT32 freeSmrSlot;                        // first SMR with VALID clear
    UINT32 validSmrCount;
    UINT32 faultSmrCount;                      // existing entries whose TYPE reads back FAULT
} DaguWifiSmmuScan;

static inline VOID daguWifiBankMaskSet(UINT32 *mask, UINT32 index)
{
    if ((index < DAGU_WIFI_SMMU_MAX_CB) && (mask != nullptr)) {
        mask[index / 32u] |= BIT(index % 32u);
    }
}

static inline BOOL daguWifiBankMaskGet(const UINT32 *mask, UINT32 index)
{
    if ((index >= DAGU_WIFI_SMMU_MAX_CB) || (mask == nullptr)) {
        return false;
    }
    return ((mask[index / 32u] & BIT(index % 32u)) != 0u);
}

static inline VOID daguWifiSmmuScanReset(DaguWifiSmmuScan *scan, UINT32 numSmr, UINT32 numCb)
{
    if (scan == nullptr) {
        return;
    }
    scan->numSmr = (numSmr > DAGU_WIFI_SMMU_MAX_SMR) ? DAGU_WIFI_SMMU_MAX_SMR : numSmr;
    scan->numCb = (numCb > DAGU_WIFI_SMMU_MAX_CB) ? DAGU_WIFI_SMMU_MAX_CB : numCb;
    for (UINT32 i = 0u; i < DAGU_WIFI_SMMU_BANK_WORDS; i++) {
        scan->usedCb[i] = 0u;
        scan->busyCb[i] = 0u;
    }
    scan->freeSmrSlot = DAGU_WIFI_SMMU_SLOT_NONE;
    scan->validSmrCount = 0u;
    scan->faultSmrCount = 0u;
}

static inline VOID daguWifiSmmuScanSmr(DaguWifiSmmuScan *scan, UINT32 slot, UINT32 smr)
{
    if ((scan == nullptr) || (slot >= scan->numSmr)) {
        return;
    }
    if ((smr & DAGU_WIFI_SMMU_SMR_VALID) != 0u) {
        scan->validSmrCount++;
        return;
    }
    if (scan->freeSmrSlot == DAGU_WIFI_SMMU_SLOT_NONE) {
        scan->freeSmrSlot = slot;
    }
}

static inline VOID daguWifiSmmuScanS2cr(DaguWifiSmmuScan *scan, UINT32 s2cr)
{
    if (scan == nullptr) {
        return;
    }
    const UINT32 type = (s2cr >> DAGU_WIFI_SMMU_S2CR_TYPE_SHIFT) & DAGU_WIFI_SMMU_S2CR_TYPE_MASK;
    if (type == DAGU_WIFI_SMMU_S2CR_TYPE_FAULT) {
        scan->faultSmrCount++;
    }
    if (type == DAGU_WIFI_SMMU_S2CR_TYPE_TRANS) {
        daguWifiBankMaskSet(scan->usedCb, s2cr & DAGU_WIFI_SMMU_S2CR_CBNDX_MASK);
    }
}

// Does this S2CR name a bank somebody intends to use? Two conditions, and the second is the one
// that keeps the diagnostic honest:
//   * TYPE must be TRANSLATE (BYPASS/FAULT steer no stream into a context bank);
//   * the word must carry more than the type field. Exactly 0x0 is what an *unwritten* slot reads
//     (the hardware resets CBNDX to 0 with TYPE=TRANSLATE), and on this block with `qcom,skip-init`
//     there are ~80 such slots. Counting them would claim bank 0 on every SMMU and would print
//     `ref=87` on a board with three real routes -- the exact kind of noise this line exists to
//     avoid. It is also safe to ignore: a zero S2CR with an invalid SMR routes nothing.
static inline BOOL daguWifiSmmuS2crRoutes(UINT32 s2cr)
{
    const UINT32 type = (s2cr >> DAGU_WIFI_SMMU_S2CR_TYPE_SHIFT) & DAGU_WIFI_SMMU_S2CR_TYPE_MASK;
    const UINT32 rest = s2cr & ~((UINT32)DAGU_WIFI_SMMU_S2CR_TYPE_MASK << DAGU_WIFI_SMMU_S2CR_TYPE_SHIFT);

    return (type == DAGU_WIFI_SMMU_S2CR_TYPE_TRANS) && (rest != 0u);
}

// The same classification for *every* slot, not only the ones whose SMR is VALID. Linux writes
// S2CR before SMR (arm-smmu.c:2885-2889), so a TRANSLATE S2CR whose SMR is still invalid is a pair
// somebody is in the middle of installing. Reading it as "unowned" would let us take the bank it
// names moments before it goes live.
static inline VOID daguWifiSmmuScanS2crAny(DaguWifiSmmuScan *scan, UINT32 s2cr)
{
    if (scan == nullptr) {
        return;
    }
    if (daguWifiSmmuS2crRoutes(s2cr)) {
        daguWifiBankMaskSet(scan->usedCb, s2cr & DAGU_WIFI_SMMU_S2CR_CBNDX_MASK);
    }
}


// ---------------------------------------------------------------------------------------------
// Why a bank is not ours, one bit per independent signal. Returned as a mask rather than folded
// into a bool because `berr=-25` on its own was unactionable: the failure line now names the signal
// that fired for each of the tail banks instead of just saying "no free bank".
#define DAGU_WIFI_CB_BUSY_REFERENCED BIT(0)  // an S2CR routes some stream here
#define DAGU_WIFI_CB_BUSY_SCTLR_M    BIT(1)  // SCTLR.M=1: translating right now
#define DAGU_WIFI_CB_BUSY_TTBR0      BIT(2)  // a stage-1 table is installed
#define DAGU_WIFI_CB_BUSY_CBAR_VMID  BIT(3)  // a stage-2 owner assigned this bank a VMID
#define DAGU_WIFI_CB_BUSY_CBAR_TYPE  BIT(4)  // CBAR encodes a stage-2 fault/translate intent
#define DAGU_WIFI_CB_BUSY_RESERVED   BIT(5)  // NUMCB-1: the shared bypass bank

// CBAR field decode (arm-smmu-regs.h:140-156).
static inline UINT32 daguWifiSmmuCbarTypeOf(UINT32 cbar)
{
    return (cbar >> DAGU_WIFI_SMMU_CBAR_TYPE_SHIFT) & DAGU_WIFI_SMMU_CBAR_TYPE_MASK;
}

static inline UINT32 daguWifiSmmuCbarVmidOf(UINT32 cbar)
{
    return cbar & DAGU_WIFI_SMMU_CBAR_VMID_MASK;
}

// The top bank is the SoC's shared bypass bank; it is never a candidate, whatever it reads.
static inline BOOL daguWifiSmmuBankReserved(const DaguWifiSmmuScan *scan, UINT32 bank)
{
    return (scan != nullptr) && ((bank + 1u) >= scan->numCb);
}

// Every reason this bank is not ours. The signal that decides ownership is *not* "the registers
// look untouched" -- an untouched bank on this block reads CBAR=0x00010000 and SCTLR=0xE0 -- but
// "nobody routes to it, nobody is translating through it, no table is installed, and no stage-2
// owner claimed it".
static inline UINT32 daguWifiSmmuBankBusy(const DaguWifiSmmuScan *scan, UINT32 bank, UINT32 cbar,
                                          UINT32 sctlr, UINT64 ttbr0)
{
    UINT32 busy = 0u;
    const UINT32 type = daguWifiSmmuCbarTypeOf(cbar);

    if ((scan == nullptr) || (bank >= scan->numCb)) {
        return DAGU_WIFI_CB_BUSY_REFERENCED;   // out of range: never take it
    }
    if (daguWifiBankMaskGet(scan->usedCb, bank)) {
        busy |= DAGU_WIFI_CB_BUSY_REFERENCED;
    }
    if ((sctlr & DAGU_WIFI_SMMU_CB_SCTLR_M) != 0u) {
        busy |= DAGU_WIFI_CB_BUSY_SCTLR_M;
    }
    // TTBR0[63:48] is the ASID (may legitimately be set on a bank whose translation is off -- the
    // B-1 image mirrors it) and TTBR0[11:6]/[5:0] are CnP/SBZ; the *table base* [47:12] is what
    // makes a walker reach memory, so that is all this test looks at.
    if ((ttbr0 & 0x0000FFFFFFFFF000ULL) != 0u) {
        busy |= DAGU_WIFI_CB_BUSY_TTBR0;
    }
    if (daguWifiSmmuCbarVmidOf(cbar) != 0u) {
        busy |= DAGU_WIFI_CB_BUSY_CBAR_VMID;
    }
    if ((type == DAGU_WIFI_SMMU_CBAR_TYPE_S1_TRANS_S2_FAULT) ||
        (type == DAGU_WIFI_SMMU_CBAR_TYPE_S1_TRANS_S2_TRANS)) {
        busy |= DAGU_WIFI_CB_BUSY_CBAR_TYPE;
    }
    if (daguWifiSmmuBankReserved(scan, bank)) {
        busy |= DAGU_WIFI_CB_BUSY_RESERVED;
    }
    return busy;
}

// Records the bank for selectBank(). The reference bit already lives in usedCb, so it is masked
// out here and the two masks stay disjoint: usedCb answers "who routes here", busyCb answers "is
// the bank itself quiet".
static inline VOID daguWifiSmmuScanBank(DaguWifiSmmuScan *scan, UINT32 bank, UINT32 cbar,
                                        UINT32 sctlr, UINT64 ttbr0)
{
    if ((scan == nullptr) || (bank >= scan->numCb)) {
        return;
    }
    if ((daguWifiSmmuBankBusy(scan, bank, cbar, sctlr, ttbr0) &
         ~(UINT32)DAGU_WIFI_CB_BUSY_REFERENCED) != 0u) {
        daguWifiBankMaskSet(scan->busyCb, bank);
    }
}

static inline UINT32 daguWifiBankMaskCount(const UINT32 *mask)
{
    UINT32 count = 0u;

    if (mask == nullptr) {
        return 0u;
    }
    for (UINT32 word = 0u; word < DAGU_WIFI_SMMU_BANK_WORDS; word++) {
        UINT32 bits = mask[word];
        while (bits != 0u) {
            count += (bits & 1u);
            bits >>= 1;
        }
    }
    return count;
}

// Highest takeable bank, or DAGU_WIFI_SMMU_SLOT_NONE when every bank is referenced, busy or the
// reserved bypass bank.
static inline UINT32 daguWifiSmmuSelectBank(const DaguWifiSmmuScan *scan)
{
    if (scan == nullptr) {
        return DAGU_WIFI_SMMU_SLOT_NONE;
    }
    for (UINT32 n = scan->numCb; n > 0u; n--) {
        const UINT32 bank = n - 1u;
        if (daguWifiSmmuBankReserved(scan, bank) || daguWifiBankMaskGet(scan->usedCb, bank) ||
            daguWifiBankMaskGet(scan->busyCb, bank)) {
            continue;
        }
        return bank;
    }
    return DAGU_WIFI_SMMU_SLOT_NONE;
}

// ---------------------------------------------------------------------------------------------
// SMR / S2CR encoding (phase-b-design.md §4.6).
//
// S2CR first, SMR second: the moment SMR.VALID appears the stream takes effect, so the context it
// lands on must already be correct. EXIDS=0 on this IP, so SMR carries VALID and S2CR must not
// carry EXIDVALID. TYPE is always TRANSLATE: BYPASS (1) reads back as FAULT (2) on this family,
// and an unmapped stream aborts the bus.
static inline UINT32 daguWifiSmmuS2crTranslate(UINT32 bank)
{
    return (DAGU_WIFI_SMMU_S2CR_TYPE_TRANS << DAGU_WIFI_SMMU_S2CR_TYPE_SHIFT) |
           (DAGU_WIFI_SMMU_S2CR_SHCFG_NSH << DAGU_WIFI_SMMU_S2CR_SHCFG_SHIFT) |
           (bank & DAGU_WIFI_SMMU_S2CR_CBNDX_MASK);
}

static inline UINT32 daguWifiSmmuSmrForSid(UINT32 sid)
{
    return DAGU_WIFI_SMMU_SMR_VALID | (sid & DAGU_WIFI_SMMU_SID_MASK);
}

static inline UINT32 daguWifiSmmuS2crType(UINT32 s2cr)
{
    return (s2cr >> DAGU_WIFI_SMMU_S2CR_TYPE_SHIFT) & DAGU_WIFI_SMMU_S2CR_TYPE_MASK;
}

static inline UINT32 daguWifiSmmuS2crBank(UINT32 s2cr)
{
    return s2cr & DAGU_WIFI_SMMU_S2CR_CBNDX_MASK;
}

// ---------------------------------------------------------------------------------------------
// Context-bank image. The SCTLR value is the only thing the two modes disagree about.
static inline UINT64 daguWifiSmmuTtbr0(UINT64 rootPa, UINT64 asid)
{
    return ((asid & 0xFFu) << 48) | (rootPa & 0x0000FFFFFFFFFFFFULL);
}

static inline UINT32 daguWifiSmmuCbSctlr(UINT32 mode)
{
    return (mode == DAGU_WIFI_PHASEB_MODE_PASSTHROUGH) ? DAGU_WIFI_SMMU_CB_SCTLR_PASSTHROUGH
                                                       : DAGU_WIFI_SMMU_CB_SCTLR_VALUE;
}

// CBn.TTBCR for an identity map of the given width. The base value is the image this board already
// translates with (T0SZ=32); T0SZ is the only field the 36-bit fallback changes, because IAS/OAS
// are 36-bit (IDR2 = 0x00005111) and the walker then has to accept VA bits above 31.
static inline UINT32 daguWifiSmmuCbTtbcr(UINT32 t0sz)
{
    const UINT32 t0szValue = (t0sz == DAGU_WIFI_PT_T0SZ_28) ? DAGU_WIFI_PT_T0SZ_28
                                                            : DAGU_WIFI_PT_T0SZ_32;
    return (DAGU_WIFI_SMMU_CB_TTBCR_VALUE & ~DAGU_WIFI_SMMU_CB_TTBCR_T0SZ_MASK) |
           (t0szValue & DAGU_WIFI_SMMU_CB_TTBCR_T0SZ_MASK);
}

// ---------------------------------------------------------------------------------------------
// The context-bank image, as an operand a readback can be compared against.
//
// `bstg=5 berr=-28` is one stage that writes eight registers and used to fail as a bare number, so
// two things live here instead of inside the sequence: the image itself (write side and read side
// share one struct, which is what makes a whole-image sweep possible before anything is judged) and
// the per-register rule that says which bits must match. The rule table is the architecture, not a
// convenience: every mask below is either a field the walker reads or one this IP is documented to
// answer differently (see DaguWifiBoard.h's SCTLR/ASIDPNE and TTBCR2/TBI block).
//
// The index is also the identity the `bctx` diagnostic prints ("reg=sctlr#6"), because a name alone
// cannot tell whether the mismatch was the write-order slot or the register.
typedef struct DaguWifiCbImage {
    UINT32 cba2r;   // GR1 + 0x800 + 4*bank
    UINT32 cbar;    // GR1 + 0x000 + 4*bank
    UINT32 ttbcr2;  // CB + 0x10
    UINT32 ttbcr;   // CB + 0x30
    UINT64 ttbr0;   // CB + 0x20 (64-bit: requires CBA2R.RW64)
    UINT32 mair0;   // CB + 0x38
    UINT32 mair1;   // CB + 0x3c (written 0; recorded, never required)
    UINT32 sctlr;   // CB + 0x00
} DaguWifiCbImage;
// The context-bank registers a readback is judged by, in the order the sequence installs them.
// Also their identity in the `bctx` diagnostic ("reg=sctlr#6"), because a name alone cannot tell
// whether the mismatch was in the register or in the write-order slot. The values live in
// DaguWifiBoard.h with the rest of the CB map; MAIR1 is written 0 and is recorded, never required,
// so it has no slot.

// The register name for the diagnostic. Order matches DAGU_WIFI_CB_REG_*.
static inline const CHAR8 *daguWifiCbRegName(UINT32 reg)
{
    switch (reg) {
    case DAGU_WIFI_CB_REG_CBA2R: return "cba2r";
    case DAGU_WIFI_CB_REG_CBAR: return "cbar";
    case DAGU_WIFI_CB_REG_TTBCR2: return "ttbcr2";
    case DAGU_WIFI_CB_REG_TTBCR: return "ttbcr";
    case DAGU_WIFI_CB_REG_TTBR0: return "ttbr0";
    case DAGU_WIFI_CB_REG_MAIR0: return "mair0";
    case DAGU_WIFI_CB_REG_SCTLR: return "sctlr";
    default: return "none";
    }
}

// One register's readback rule. `mask` bits are compared against what was written; `mayDrop` bits
// were written 1 and may read 0 (SCTLR.S1_ASIDPNE); `maySet` bits were written 0 and may read 1
// (TTBCR2.TBI0/TBI1). Every other bit is outside the check: reserved readback is not our business.
typedef struct DaguWifiCbRegRule {
    UINT32 reg;
    UINT32 mask;
    UINT32 mayDrop;
    UINT32 maySet;
} DaguWifiCbRegRule;

// What a readback of one 32-bit CB register is allowed to be. Returns TRUE when the word satisfies
// the rule, and reports the word for whichever side of the comparison failed plus the bits that
// differed only in the tolerated direction (so a boot can say "the IP dropped ASIDPNE again").
static inline BOOL daguWifiCbRegMatches(const DaguWifiCbRegRule *rule, UINT32 wrote, UINT32 read,
                                        UINT32 *wroteWord, UINT32 *readWord, UINT32 *tolerated)
{
    // Strict bits first, then the two directional freedoms. `mayDrop` means "we wrote 1 and the IP
    // may answer 0"; a 0 that answers 1 there is still a failure, because it would mean somebody
    // else's bit is set in a register this run owns. `maySet` is the mirror image.
    const UINT32 diff = (wrote ^ read) & rule->mask;
    const UINT32 badDrop = wrote & ~read & rule->maySet;
    const UINT32 badSet = read & ~wrote & rule->mayDrop;

    if (tolerated != nullptr) {
        *tolerated |= ((wrote & ~read & rule->mayDrop) | (read & ~wrote & rule->maySet));
    }
    if ((diff == 0u) && (badDrop == 0u) && (badSet == 0u)) {
        return true;
    }
    if (wroteWord != nullptr) {
        *wroteWord = wrote;
    }
    if (readWord != nullptr) {
        *readWord = read;
    }
    return false;
}

// The rule for register `reg`, or a zero-mask rule for anything outside the table (MAIR1 is written
// 0 and never required, so it must not accidentally become mandatory).
static inline DaguWifiCbRegRule daguWifiCbRegRuleFor(UINT32 reg)
{
    DaguWifiCbRegRule rule;

    rule.reg = reg;
    rule.mask = 0u;
    rule.mayDrop = 0u;
    rule.maySet = 0u;
    switch (reg) {
    case DAGU_WIFI_CB_REG_CBA2R:
        rule.mask = DAGU_WIFI_SMMU_CBA2R_CHECK_MASK;
        break;
    case DAGU_WIFI_CB_REG_CBAR:
        rule.mask = DAGU_WIFI_SMMU_CBAR_CHECK_MASK;
        break;
    case DAGU_WIFI_CB_REG_TTBCR2:
        rule.mask = (UINT32)~DAGU_WIFI_SMMU_CB_TTBCR2_TBI_MASK;
        rule.maySet = DAGU_WIFI_SMMU_CB_TTBCR2_TBI_MASK;
        break;
    case DAGU_WIFI_CB_REG_TTBCR:
        rule.mask = DAGU_WIFI_SMMU_CB_TTBCR_CHECK_MASK;
        break;
    case DAGU_WIFI_CB_REG_MAIR0:
        rule.mask = 0xFFFFFFFFu;
        break;
    case DAGU_WIFI_CB_REG_SCTLR:
        rule.mask = DAGU_WIFI_SMMU_CB_SCTLR_CHECK_MASK;
        rule.mayDrop = DAGU_WIFI_SMMU_CB_SCTLR_ASIDPNE;
        break;
    default:
        break;
    }
    return rule;
}

// The single 32-bit half of `reg` that the rules table compares (TTBR0 is handled separately).
static inline UINT32 daguWifiCbImageWord(const DaguWifiCbImage *img, UINT32 reg)
{
    switch (reg) {
    case DAGU_WIFI_CB_REG_CBA2R: return img->cba2r;
    case DAGU_WIFI_CB_REG_CBAR: return img->cbar;
    case DAGU_WIFI_CB_REG_TTBCR2: return img->ttbcr2;
    case DAGU_WIFI_CB_REG_TTBCR: return img->ttbcr;
    case DAGU_WIFI_CB_REG_MAIR0: return img->mair0;
    case DAGU_WIFI_CB_REG_SCTLR: return img->sctlr;
    default: return 0u;
    }
}

// First register whose readback does not satisfy its rule, or DAGU_WIFI_CB_REG_NONE.
//
// `wroteWord`/`readWord` receive the failing word (for TTBR0 the *half* that differs: an ASID that
// did not stick lives above bit 47 and would otherwise print as two identical low words). `tolerated`
// accumulates the bits that came back different in a documented way.
static inline UINT32 daguWifiCbImageFirstMismatch(const DaguWifiCbImage *want, const DaguWifiCbImage *got,
                                                  UINT32 *wroteWord, UINT32 *readWord,
                                                  UINT32 *tolerated)
{
    if ((want == nullptr) || (got == nullptr)) {
        return DAGU_WIFI_CB_REG_NONE;
    }
    for (UINT32 reg = 0u; reg < DAGU_WIFI_CB_REG_COUNT; reg++) {
        if (reg == DAGU_WIFI_CB_REG_TTBR0) {
            const UINT64 diff = (want->ttbr0 ^ got->ttbr0) & DAGU_WIFI_SMMU_CB_TTBR0_CHECK_MASK;

            if (diff == 0u) {
                continue;
            }
            if (wroteWord != nullptr) {
                *wroteWord = ((UINT32)(diff >> 32) != 0u) ? (UINT32)(want->ttbr0 >> 32)
                                                          : (UINT32)want->ttbr0;
            }
            if (readWord != nullptr) {
                *readWord = ((UINT32)(diff >> 32) != 0u) ? (UINT32)(got->ttbr0 >> 32)
                                                         : (UINT32)got->ttbr0;
            }
            return reg;
        }
        const DaguWifiCbRegRule rule = daguWifiCbRegRuleFor(reg);

        if (rule.mask == 0u) {
            continue;
        }
        if (!daguWifiCbRegMatches(&rule, daguWifiCbImageWord(want, reg),
                                  daguWifiCbImageWord(got, reg), wroteWord, readWord, tolerated)) {
            return reg;
        }
    }
    return DAGU_WIFI_CB_REG_NONE;
}

// ---------------------------------------------------------------------------------------------
// Stage-1 page-table arithmetic (4 KiB granule). The L1 index is computed with the wider of the two
// geometries (T0SZ=28, VA[35:30]); under T0SZ=32 only the low two bits can ever be non-zero, so one
// helper serves both and no caller has to know which geometry is live to use it.
static inline UINT32 daguWifiPtL1EntriesForT0sz(UINT32 t0sz)
{
    return (t0sz == DAGU_WIFI_PT_T0SZ_28) ? DAGU_WIFI_PT_L1_ENTRIES_36B
                                          : DAGU_WIFI_PT_L1_ENTRIES_4G;
}

// The VA a geometry can express; an identity map must end at or below it.
static inline UINT64 daguWifiPtVaLimit(UINT32 t0sz)
{
    return (t0sz == DAGU_WIFI_PT_T0SZ_28) ? DAGU_WIFI_PT_VA_LIMIT_36B : DAGU_WIFI_PT_VA_LIMIT_4G;
}

static inline UINT32 daguWifiPtL1Index(UINT64 va)
{
    return (UINT32)((va >> DAGU_WIFI_PT_L1_SHIFT) & DAGU_WIFI_PT_L1_INDEX_MASK);
}

static inline UINT32 daguWifiPtL2Index(UINT64 va)
{
    return (UINT32)((va >> DAGU_WIFI_PT_L2_SHIFT) & DAGU_WIFI_PT_INDEX_MASK);
}

static inline UINT32 daguWifiPtL3Index(UINT64 va)
{
    return (UINT32)((va >> DAGU_WIFI_PT_L3_SHIFT) & DAGU_WIFI_PT_INDEX_MASK);
}

static inline UINT64 daguWifiPtTableDesc(UINT64 pa)
{
    return (pa & ~0xFFFULL) | DAGU_WIFI_PT_TABLE_DESC_BITS;
}

static inline UINT64 daguWifiPtLeaf(UINT64 pa)
{
    return (pa & ~0xFFFULL) | DAGU_WIFI_PT_LEAF_BITS;
}

// Identity-mapping eligibility. Everything the walker can reach must be page aligned, non-empty and
// inside the 36-bit input/output width; returning the page count keeps the caller from recomputing
// it. Whether the range also fits the *narrow* T0SZ=32 window is a separate question -- that is
// daguWifiPtT0szFor() below, so a high arena is a geometry choice rather than a failure.
static inline BOOL daguWifiPtRangeOk(UINT64 pa, UINT32 bytes, UINT32 *pagesOut)
{
    if ((bytes == 0u) || ((pa & (DAGU_WIFI_PT_PAGE_BYTES - 1u)) != 0u) ||
        ((bytes & (DAGU_WIFI_PT_PAGE_BYTES - 1u)) != 0u)) {
        return false;
    }
    const UINT64 end = pa + (UINT64)bytes;
    if ((end < pa) || (end > DAGU_WIFI_PT_MAX_PA)) {
        return false;
    }
    if (pagesOut != nullptr) {
        *pagesOut = bytes / DAGU_WIFI_PT_PAGE_BYTES;
    }
    return true;
}

// NOTE (the window map): B-2 no longer asks either of the next two functions -- the device window is a
// constant (DAGU_WIFI_IOVA_BASE, T0SZ=32) so the geometry cannot depend on the allocation, which is the
// property that keeps every firmware-visible address below 4 GiB. They are kept because they are the
// exact statement of what an *identity* map would need, they are unit-tested (phaseB-geometry), and a
// B-1-style pass-through run still has no window to describe.
//
// The T0SZ an identity map of one contiguous [pa, pa+bytes) run needs: 32 when the block fits the
// 4 GiB window (the geometry the GPU context already runs on this board), 28 when it does not but is
// still inside the SMMU's 36-bit IAS, 0 when no geometry can express it. The caller derives the table
// arithmetic and CBn.TTBCR from this one number, so "where the allocator put the arena" and "what
// the walker was told" can never disagree.
static inline UINT32 daguWifiPtT0szFor(UINT64 pa, UINT32 bytes)
{
    if (!daguWifiPtRangeOk(pa, bytes, nullptr)) {
        return 0u;
    }
    return ((pa + (UINT64)bytes) <= DAGU_WIFI_PT_VA_LIMIT_4G) ? DAGU_WIFI_PT_T0SZ_32
                                                            : DAGU_WIFI_PT_T0SZ_28;
}

// The same question for the segmented arena: one geometry has to cover *every* segment, so the
// answer is 32 only while the highest segment end stays under 4 GiB, and 28 as soon as any segment
// sits above it (36-bit IAS/OAS leaves room for both, and one TTBCR cannot say "32 for segment 0 and
// 28 for segment 9"). Any segment that no geometry can express makes the whole map impossible, hence
// 0 rather than a silently truncated map.
static inline UINT32 daguWifiPtT0szForSegs(const UINT64 *segPa, UINT32 segs, UINT32 segBytes)
{
    if ((segPa == nullptr) || (segs == 0u) || (segs > DAGU_WIFI_ARENA_SEG_COUNT)) {
        return 0u;
    }
    UINT64 highest = 0u;

    for (UINT32 i = 0u; i < segs; i++) {
        if (!daguWifiPtRangeOk(segPa[i], segBytes, nullptr)) {
            return 0u;
        }
        const UINT64 end = segPa[i] + (UINT64)segBytes;
        if (end > highest) {
            highest = end;
        }
    }
    return (highest <= DAGU_WIFI_PT_VA_LIMIT_4G) ? DAGU_WIFI_PT_T0SZ_32 : DAGU_WIFI_PT_T0SZ_28;
}

// The geometry a *translated* window needs: [vaBase, vaBase + bytes) is the input side and the
// output side may be anywhere the SMMU's 36-bit OAS reaches, so "where did the allocator put the
// memory" (daguWifiPtRangeOk, one leaf at a time) and "what may the firmware address" (this
// function) are separate questions. T0SZ=32 is the only answer that keeps the whole window inside
// 32 bits -- the property the endpoint's own registers require -- so the answer is 32 or 0, never 28.
static inline UINT32 daguWifiPtT0szForWindow(UINT64 vaBase, UINT64 bytes)
{
    if ((bytes == 0u) || ((vaBase & (DAGU_WIFI_PT_PAGE_BYTES - 1u)) != 0u) ||
        ((bytes & (DAGU_WIFI_PT_PAGE_BYTES - 1u)) != 0u) || (vaBase >= DAGU_WIFI_PT_VA_LIMIT_4G) ||
        (bytes > (DAGU_WIFI_PT_VA_LIMIT_4G - vaBase))) {
        return 0u;
    }
    return DAGU_WIFI_PT_T0SZ_32;
}

// The device address of arena byte `off`: what the endpoint's own registers must be given. `0` while
// no window exists (B-1), so a caller that skips the gate programs nothing rather than a physical
// address the firmware cannot reach.
static inline UINT64 daguWifiArenaDma(const DaguWifiPhaseBResult *b, UINT64 off)
{
    if ((b == nullptr) || (b->dmaBase == 0u)) {
        return 0u;
    }
    return b->dmaBase + off;
}

// Width of a physical-address mask (the highest address bit it allows, plus one): 32 for
// 0x00000000FFFFF000 and 36 for 0x0000000FFFFFF000. Only the `berr=-26` diagnosis needs it, so it
// counts from the page offset up rather than assuming any particular mask shape.
static inline UINT32 daguWifiDmaMaskBits(UINT64 mask)
{
    UINT32 bits = DAGU_WIFI_DMA_MASK_BITS_LOW;
    UINT64 m = mask >> DAGU_WIFI_DMA_MASK_BITS_LOW;

    while (((m & 1u) != 0u) && (bits < 64u)) {
        bits++;
        m >>= 1u;
    }
    return bits;
}

// ---------------------------------------------------------------------------------------------
// BAR0 (phase-b-design.md §5). The sizing probe writes all ones into the BAR, reads back the
// implementation mask, and restores the saved value; the decoded size is
// `~(mask & ~0xF) + 1`. A 64-bit memory BAR answers with bit 2 set, which is also what decides
// whether config 0x14 belongs to this BAR or to the next one.
static inline UINT32 daguWifiBarSize(UINT32 mask)
{
    const UINT32 addressBits = mask & ~DAGU_WIFI_BAR_FLAG_MASK;

    // All-ones is not a size: a sizing readback of 0xFFFFFFFF means the BAR is not implemented,
    // so there is nothing to assign (the same goes for a mask with no address bits at all).
    if ((addressBits == 0u) || (addressBits == ~DAGU_WIFI_BAR_FLAG_MASK)) {
        return 0u;
    }
    return ~addressBits + 1u;
}

static inline BOOL daguWifiBarIs64(UINT32 mask)
{
    return ((mask & DAGU_WIFI_BAR_FLAG_MASK) & DAGU_WIFI_BAR_FLAG_64BIT) != 0u;
}

static inline UINT32 daguWifiBarAssignValue(UINT64 base, UINT32 mask)
{
    return ((UINT32)(base & 0xFFFFFFFFULL)) | (mask & DAGU_WIFI_BAR_FLAG_MASK);
}

// The RC's forwarding window (DBI MEM_BASE_LIMIT, 0x20): the vendor driver writes
// `(limit & 0xFFF00000) | ((base >> 16) & 0xFFF0)`. Both halves are needed, otherwise the root
// port forwards either a window that does not start at the base or one that stops short of BAR0.
static inline UINT32 daguWifiMemBaseLimit(UINT64 base, UINT32 size)
{
    const UINT64 limit = base + (UINT64)size - 1u;

    return ((UINT32)(limit & 0xFFFFFFFFULL) & 0xFFF00000u) |
           ((UINT32)((base >> 16) & 0xFFFFFFFFULL) & 0x0000FFF0u);
}

// ---------------------------------------------------------------------------------------------
// MSI capability (phase-b-design.md §6.2). Phase B points the endpoint at a 4 KiB sink page
// with 4 vectors and leaves the GIC alone; the whole message-control word is rebuilt from the
// capability's own high half so the read-only "multiple message capable" field is never disturbed.
static inline BOOL daguWifiMsiIs64(UINT32 capDword)
{
    return ((capDword >> 16) & DAGU_WIFI_MSI_CAP_CONTROL64) != 0u;
}

static inline UINT32 daguWifiMsiControlValue(UINT32 capDword, UINT32 mmeExponent, BOOL enable)
{
    const UINT32 control = (capDword >> 16) & 0xFFFFu;
    UINT32 next = control & ~DAGU_WIFI_MSI_MME_MASK;

    next |= ((mmeExponent << DAGU_WIFI_MSI_MME_SHIFT) & DAGU_WIFI_MSI_MME_MASK);
    if (enable) {
        next |= DAGU_WIFI_MSI_ENABLE;
    } else {
        next &= ~DAGU_WIFI_MSI_ENABLE;
    }
    return (capDword & 0x0000FFFFu) | (next << 16);
}

static inline BOOL daguWifiMsiControlEnabled(UINT32 capDword, UINT32 mmeExponent)
{
    const UINT32 control = (capDword >> 16) & 0xFFFFu;

    return ((control & DAGU_WIFI_MSI_ENABLE) != 0u) &&
           ((control & DAGU_WIFI_MSI_MME_MASK) ==
            ((mmeExponent << DAGU_WIFI_MSI_MME_SHIFT) & DAGU_WIFI_MSI_MME_MASK));
}

// Can this capability name `pa`? This is the question `v68` answered "no" to at the *last*
// allocation and the code asked in the wrong place: a 32-bit Message Address cannot carry anything
// at or above 4 GiB, whatever mask the allocator was willing to honour. Asked here, once, and it
// decides between "armed" and "polled" instead of between "allocated" and "berr=-26".
static inline BOOL daguWifiMsiAddrFits(UINT32 capDword, UINT64 pa)
{
    return pa < (daguWifiMsiIs64(capDword) ? DAGU_WIFI_PT_MAX_PA : DAGU_WIFI_PT_VA_LIMIT_4G);
}

// The MSI sink's physical base inside the arena: the last 4 KiB of the last unit.
//
// Why the tail and not a separate allocation: the sink is a *DMA target*, so once C1-1 sets
// BUS_MASTER the endpoint's MSI write goes through the same stage-1 context as everything else. A
// page outside the identity map would be the one write in the whole design that faults -- and on
// this machine the standalone 4 KiB allocation could not even be served below 4 GiB (`v68`:
// `tries=2/2 mask=0x0000000ffffff000 bits=36 lastpa=0x022252a000`, i.e. the 36-bit mask returned a
// block and the 4 GiB Message-Address limit refused it). Carving it out of the arena answers both at
// once: no allocation, and the page is mapped by construction. Nothing else uses the tail: the
// firmware segments start at unit 0, and Phase C's context block sits at the *head* of a unit.
static inline UINT64 daguWifiArenaTailPa(const UINT64 *pa, UINT32 segs, UINT32 pageBytes)
{
    if ((pa == nullptr) || (segs == 0u) || (pageBytes < DAGU_WIFI_MSI_SINK_BYTES)) {
        return 0u;
    }
    return pa[segs - 1u] + (UINT64)pageBytes - (UINT64)DAGU_WIFI_MSI_SINK_BYTES;
}

// ---------------------------------------------------------------------------------------------
// MHI / BHI first read (phase-b-design.md §7).
//
// Order is part of the judgement: REGLEN decides whether the MHI block is real at all, and
// BHIOFF/BHIEOFF are garbage until it says so. Reading BHIOFF first and
// dereferencing it is how a probe walks off the end of the BAR into unmapped space.
typedef struct DaguWifiMhiValues {
    UINT32 reglen;
    UINT32 ver;
    UINT32 cfg;
    UINT32 chdb;
    UINT32 erdb;
    UINT32 bhi;
    UINT32 bhie;
    UINT32 ctrl;
    UINT32 status;
} DaguWifiMhiValues;

// A sub-block offset (BHIOFF/BHIEOFF) is BAR0-relative and is judged against the *mapped aperture*,
// never against REGLEN: on QCA6390 BHIOFF == REGLEN == 0x100 and the BHI block extends past it, so
// "inside REGLEN" is the one rule that cannot hold on the hardware this probe exists for
// (DaguWifiBoard.h first-read bounds; `v67 bstg=8 berr=-31` was exactly that rejection).
static inline BOOL daguWifiMhiOffsetOk(UINT32 offset, UINT32 mappedBytes, UINT32 blockBytes)
{
    if (offset < DAGU_WIFI_MHI_OFF_MIN) {
        return false;
    }
    if ((offset & (DAGU_WIFI_MHI_ALIGN - 1u)) != 0u) {
        return false;
    }
    if (blockBytes > mappedBytes) {
        return false;
    }
    return offset <= (mappedBytes - blockBytes);
}

static inline UINT32 daguWifiMhiFailMask(const DaguWifiMhiValues *mhi, UINT32 mappedBytes)
{
    UINT32 fail = 0u;

    if (mhi == nullptr) {
        return DAGU_WIFI_MHI_FAIL_REGLEN;
    }
    // REGLEN: a real block, inside the BAR we mapped, at least one register long. It only has to
    // describe the MHI block; the sub-block offsets below are bounded by mappedBytes.
    if ((mhi->reglen < DAGU_WIFI_MHI_REGLEN_MIN) || (mhi->reglen > DAGU_WIFI_MHI_REGLEN_MAX) ||
        ((mhi->reglen & (DAGU_WIFI_MHI_ALIGN - 1u)) != 0u) || (mhi->reglen > mappedBytes)) {
        fail |= DAGU_WIFI_MHI_FAIL_REGLEN;
    }
    // Doorbells: Linux only refuses an offset that is not below the mapping (`val >= len`) and the
    // arrays are 4-byte registers, so alignment is all that is added here.
    if ((mhi->chdb >= mappedBytes) || ((mhi->chdb & (DAGU_WIFI_MHI_ALIGN - 1u)) != 0u)) {
        fail |= DAGU_WIFI_MHI_FAIL_CHDB;
    }
    if ((mhi->erdb >= mappedBytes) || ((mhi->erdb & (DAGU_WIFI_MHI_ALIGN - 1u)) != 0u)) {
        fail |= DAGU_WIFI_MHI_FAIL_ERDB;
    }
    // The two sub-blocks are only judged once REGLEN itself is trustworthy (a garbage REGLEN means
    // the BAR is a hole, and every field would read the same garbage).
    if ((fail & DAGU_WIFI_MHI_FAIL_REGLEN) == 0u) {
        if (!daguWifiMhiOffsetOk(mhi->bhi, mappedBytes, DAGU_WIFI_BHI_BLOCK_BYTES)) {
            fail |= DAGU_WIFI_MHI_FAIL_BHIOFF;
        }
        if (!daguWifiMhiOffsetOk(mhi->bhie, mappedBytes, DAGU_WIFI_BHIE_BLOCK_BYTES)) {
            fail |= DAGU_WIFI_MHI_FAIL_BHIEOFF;
        }
    } else {
        fail |= DAGU_WIFI_MHI_FAIL_BHIOFF | DAGU_WIFI_MHI_FAIL_BHIEOFF;
    }
    // 0xFFFFFFFF is the "link is dead / BAR is a hole" value; every field would read it.
    if ((mhi->status == 0xFFFFFFFFu) || (mhi->ver == 0xFFFFFFFFu)) {
        fail |= DAGU_WIFI_MHI_FAIL_STATUS;
    }
    if ((mhi->ctrl & DAGU_WIFI_MHI_CTRL_RESET) != 0u) {
        fail |= DAGU_WIFI_MHI_FAIL_CTRL;
    }
    return fail;
}

static inline UINT32 daguWifiBhiVerCompose(UINT32 minor, UINT32 major)
{
    return ((minor & 0xFFFFu) << 16) | (major & 0xFFFFu);
}

// "BHI is alive": both version halves read back as something other than all-ones and the major is
// a plausible small byte. The exact QCA6390 value (0x00020001) is reported separately -- it is a
// cross-check, not the pass condition, because it is one reference implementation's observation.
static inline BOOL daguWifiBhiVerAlive(UINT32 minor, UINT32 major)
{
    if ((minor == 0xFFFFFFFFu) || (major == 0xFFFFFFFFu)) {
        return false;
    }
    return (major & 0xFFFFFF00u) == 0u;
}

static inline UINT32 daguWifiBhiFailMask(UINT32 minor, UINT32 major, UINT32 execEnv, UINT32 status)
{
    UINT32 fail = 0u;

    if (!daguWifiBhiVerAlive(minor, major)) {
        fail |= DAGU_WIFI_MHI_FAIL_VER;
    }
    // Phase B's premise is "firmware has not run yet": PBL is the only acceptable execution
    // environment. Anything else means somebody already loaded SBL/AMSS behind our back.
    if (execEnv != DAGU_WIFI_BHI_EE_PBL) {
        fail |= DAGU_WIFI_MHI_FAIL_EXECENV;
    }
    if (((status >> DAGU_WIFI_BHI_STATUS_SHIFT) & 0x3u) == DAGU_WIFI_BHI_STATUS_ERROR) {
        fail |= DAGU_WIFI_MHI_FAIL_BHISTAT;
    }
    return fail;
}

// MHI is ready for Phase C only when every hard criterion passed.
static inline BOOL daguWifiMhiPassed(UINT32 failMask)
{
    return failMask == 0u;
}

// ---------------------------------------------------------------------------------------------
// Console argument parsing for `wifi.phaseb [b1|b2]`. Pure text, no state: the classifier in
// DaguWifiPhaseA.cpp already decided the line is `wifi.phaseb`, this only reads the second token.
//
//   "wifi.phaseb"                -> IDENTITY (B-2, the target form)
//   "wifi.phaseb b2" / "identity"-> IDENTITY
//   "wifi.phaseb b1" / "passthrough" -> PASSTHROUGH
//   anything else                -> BAD (the command answers, refuses to run)
static inline BOOL daguWifiTokenIs(const CHAR8 *token, UINTN len, const CHAR8 *word)
{
    UINTN i = 0u;

    while (word[i] != '\0') {
        if ((i >= len) || (token[i] != word[i])) {
            return false;
        }
        i++;
    }
    return i == len;
}

static inline INT32 daguWifiPhaseBModeFromCommand(const CHAR8 *cmd)
{
    if (cmd == nullptr) {
        return DAGU_WIFI_PHASEB_ARG_BAD;
    }
    const CHAR8 *p = cmd;

    while ((*p == ' ') || (*p == '\t')) {
        p++;
    }
    // Skip the family/sub-command token, whatever it is: the classifier already accepted the line.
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
        return DAGU_WIFI_PHASEB_ARG_DEFAULT;
    }
    if (daguWifiTokenIs(p, len, "b2") || daguWifiTokenIs(p, len, "identity")) {
        return DAGU_WIFI_PHASEB_ARG_B2;
    }
    if (daguWifiTokenIs(p, len, "b1") || daguWifiTokenIs(p, len, "passthrough")) {
        return DAGU_WIFI_PHASEB_ARG_B1;
    }
    return DAGU_WIFI_PHASEB_ARG_BAD;
}

// `wifi.phaseb b2 v2` / `wifi.phaseb b2 64m` / `wifi.phaseb b2 arena` selects the 64 MiB arena. It is
// a *third* token rather than a second one so the two features stay orthogonal: the mode chooses
// what the bank does (SCTLR.M), the arena chooses how much memory the window maps. Any other token
// leaves the default, because an operator who typed `wifi.phaseb b2` must get exactly the run that
// was green before -- the v2 arena is opt-in, never inferred.
static inline UINT32 daguWifiPhaseBArenaFromCommand(const CHAR8 *cmd)
{
    if (cmd == nullptr) {
        return DAGU_WIFI_PHASEB_ARENA_DEFAULT;
    }
    const CHAR8 *p = cmd;

    // Walk every token after the first and look for the v2 one. A token compare is bounded by the
    // token's own end, so the CR/LF a console may leave behind cannot be part of it.
    for (UINT32 token = 0u; token < 8u; token++) {
        while ((*p == ' ') || (*p == '\t')) {
            p++;
        }
        if ((*p == '\0') || (*p == '\r') || (*p == '\n')) {
            break;
        }
        const CHAR8 *end = p;

        while ((*end != '\0') && (*end != ' ') && (*end != '\t') && (*end != '\r') && (*end != '\n')) {
            end++;
        }
        const UINTN len = (UINTN)(end - p);

        // The first token is `wifi.phaseb` itself; skip it by position, not by name, so a leading
        // blank or a spelled-out family cannot change the answer.
        if (token > 0u) {
            if (daguWifiTokenIs(p, len, "v2") || daguWifiTokenIs(p, len, "64m") ||
                daguWifiTokenIs(p, len, "arena")) {
                return DAGU_WIFI_PHASEB_ARENA_V2;
            }
        }
        p = end;
    }
    return DAGU_WIFI_PHASEB_ARENA_DEFAULT;
}

// ---------------------------------------------------------------------------------------------
// Formatter. One line, fixed order, and short enough for the console: the fields an operator needs
// to decide whether Phase C may start (design §9): the staged SMMU route, CB number, BAR0, the two
// BHI offsets, and the BHI version/execution environment.
//
//   bstg=<n> berr=<n> mode=<b1|b2> cb=<n> slot=<n> s2cr=0x<8> smr=0x<8> bar0=0x<8> barsz=0x<8>
//   cmd=0x<4> bhioff=0x<3> bhieoff=0x<3> bv=0x<8> ee=<n> reglen=0x<8> gfsr=0x<8> ncb=<n> nsmr=<n>
//   parf_cfg=0x<8> hash_before=0x<8> hash_after=0x<8> tnz=<n> tnz_after=<n>
//   arena=0x<12>/0x<8> segs=<n> [rej=<n>] t0sz=<n> [alloc=<which> atries=<n>]
//
// This line is a *summary*, and `bv` on it is only as good as whether the BHI block was read at all:
// `bv=0x00000000` means "the chip answered zero" or "nothing was read", and `v67` was the second
// case. The field that decides which is the companion `bmhi` line (daguWifiFormatPhaseBMhi), which
// prints `rec=` and the raw judgement. Keep them together: a bstg line without its bmhi line is the
// ambiguity that cost one flash cycle.
//
// The two counts are the cheapest part of the `berr=-25` fix: without them a failure line could not
// even say whether "no free bank" meant 74 banks scanned or 0. The last group does the same for
// `berr=-24`: parf_cfg is PARF_BDF_TO_SID_CFG as found (bit 0 set means the table was bypassed),
// hash_before is what slot 0x15 held before Phase B zeroed it, hash_after what it read back
// afterwards, tnz how many of the 256 slots held anything at all before the wipe and tnz_after how
// many still do. So `tnz=1 tnz_after=0 hash_before=0x02000100 hash_after=0x01000100` is a fixed run,
// `tnz_after=1` (== tnz) means the table refused the writes outright, and `hash_before==hash_after`
// with `tnz_after=0` means the table took the wipe but not our entry.
//
// The last group is the `berr=-26` half: arena is the lowest segment's physical base and the total
// bytes (what Phase C will download firmware into), segs how many physically contiguous pieces the
// identity map is made of -- 1 means one contiguous 8 MiB block, 16 means the 512 KiB fallback that
// a fragmented 6 GiB machine forces -- t0sz which geometry was chosen for the *whole* map (28 means
// some segment sits above 4 GiB and the walker was told the VA is 36-bit), and rej, when non-zero,
// how many blocks the allocator returned that no geometry could express and the run threw away. On
// a failed allocation only, alloc/atries name which of the three allocations died and how many mask
// attempts it took; the size, the mask, the last rejected physical address and how far the fallback
// got are on the `balloc` line that follows a failure, so the summary line stays short on success.
#define DAGU_WIFI_PHASEB_LINE_MAX 480u   // +~90 bytes for the arena/segs/t0sz/alloc group
// Bank-scan diagnosis: one line, the tail banks verbatim. Worst case is ~290 bytes (3 entries of
// ~80), so 384 never truncates.
#define DAGU_WIFI_PHASEB_SCAN_LINE_MAX 384u
// Allocation diagnosis: one line naming the failed allocation. Worst case is
// "balloc which=msi_sink sz=0x00001000 tries=2/2 mask=0x00000000fffff000 bits=32 lastpa=0x... segs=16/49 t0sz=28"
// (~150 bytes), so 224 leaves room for a longer allocation name and a 36-bit address.
#define DAGU_WIFI_PHASEB_ALLOC_LINE_MAX 224u
// MHI/BHI + MSI diagnosis (`bmhi`): one line with every register the first read and the MSI step
// captured. Worst case is ~300 bytes (`mhiver`/`mhicfg`/`chdb`/`erdb`/`mhictrl`/`mhistatus`/
// `bhi_st`/`msi_addr`/`msi_data`/`msi_ctrl` are all 8-digit, the rest short), so 384 never
// truncates -- and a truncated diagnostic line is how `reglen=0x00000100` would have hidden the
// fact that `bhioff=0x100` is the chip's correct answer rather than a bus failure.
#define DAGU_WIFI_PHASEB_BMHI_LINE_MAX 448u   // + ~55 bytes for msi_mode / msi_sink
// Context-bank diagnosis: one line, printed when the CB image did not read back. Worst case is
// `bctx bank=72 cb=0x000c8000 reg=sctlr#6 wrote=0x00001167 read=0x00000167 cbar=0x0001f300
// cba2r=0x00000001 ttbcr2=0x00038071 ttbcr=0x8080201c ttbr0=0x0002000d3a759000 mair0=0x0000ff44
// sctlr=0x00000167 actlr=0x00000000 tol=0x00001060` -- about 235 bytes -- so 320 leaves room for a
// and a wider bank index.
#define DAGU_WIFI_PHASEB_CTX_LINE_MAX 320u
// The console `wifi.status` buffer formats Phase A's record *and* Phase B's through the same array,
// so it has to be sized by the longer of the two. v66 cut `arena=0x00013a759000/0x0080` in half
// exactly here: the Phase B record had grown to DAGU_WIFI_PHASEB_LINE_MAX while `wifi.status` still
// declared DAGU_WIFI_STATUS_LINE_MAX (320). Both the record and the console buffer are pinned below
// so the two can never drift apart again.
// 512: the console buffer holds *one* record at a time but is shared by all of them, and Phase C's
// line is the longest (it carries three 40-bit addresses and two transfer states). Pinned as a
// number rather than as "Phase B's maximum" so a later record cannot outgrow it silently -- both
// records then assert at compile time that they still fit.
#define DAGU_WIFI_STATUS_CONSOLE_MAX 512u
#if DAGU_WIFI_STATUS_CONSOLE_MAX < DAGU_WIFI_STATUS_LINE_MAX
#error "wifi.status must be at least as large as the Phase A record"
#endif
#if DAGU_WIFI_STATUS_CONSOLE_MAX < DAGU_WIFI_PHASEB_LINE_MAX
#error "wifi.status must be at least as large as the Phase B record"
#endif

static inline const CHAR8 *daguWifiPhaseBModeName(UINT32 mode)
{
    switch (mode) {
    case DAGU_WIFI_PHASEB_MODE_IDENTITY: return "b2";
    case DAGU_WIFI_PHASEB_MODE_PASSTHROUGH: return "b1";
    default: return "?";
    }
}

// Which allocation a record names (DAGU_WIFI_ALLOC_*). Next to the mode name so both formatters
// below can use it; the `balloc` line would be unreadable as a number.
static inline const CHAR8 *daguWifiAllocName(UINT32 which)
{
    switch (which) {
    case DAGU_WIFI_ALLOC_PT_POOL: return "pt_pool";
    case DAGU_WIFI_ALLOC_ARENA: return "arena";
    case DAGU_WIFI_ALLOC_MSI_SINK: return "msi_sink";
    default: return "none";
    }
}

// How the MSI capability ended up (DAGU_WIFI_MSI_MODE_*). `poll` is a pass with a caveat, not a
// failure: the sink exists and is mapped, but this chip's 32-bit Message Address cannot name it, so
// the capability is left disabled and C-1 polls instead. Printing the word is the difference between
// an operator knowing the endpoint is interrupt-free on purpose and believing it was armed.
static inline const CHAR8 *daguWifiMsiModeName(UINT32 mode)
{
    switch (mode) {
    case DAGU_WIFI_MSI_MODE_ARMED: return "arm";
    case DAGU_WIFI_MSI_MODE_POLL: return "poll";
    default: return "none";
    }
}

static inline VOID daguWifiFormatPhaseBResult(const DaguWifiPhaseBResult *r, CHAR8 *buf, UINTN cap)
{
    DaguWifiText t;

    daguWifiTextReset(&t, buf, cap);
    if (r == nullptr) {
        return;
    }

    daguWifiTextAppend(&t, "bstg=");
    daguWifiTextAppendUint(&t, r->stage, 1u);
    daguWifiTextAppend(&t, " berr=");
    daguWifiTextAppendInt(&t, r->error);
    daguWifiTextAppend(&t, " mode=");
    daguWifiTextAppend(&t, daguWifiPhaseBModeName(r->mode));
    daguWifiTextAppend(&t, " cb=");
    daguWifiTextAppendUint(&t, r->bank, 1u);
    daguWifiTextAppend(&t, " slot=");
    daguWifiTextAppendUint(&t, r->smrSlot, 1u);
    daguWifiTextAppend(&t, " s2cr=0x");
    daguWifiTextAppendHex(&t, r->s2cr, 8u);
    daguWifiTextAppend(&t, " smr=0x");
    daguWifiTextAppendHex(&t, r->smr, 8u);
    daguWifiTextAppend(&t, " bar0=0x");
    daguWifiTextAppendHex(&t, r->bar0Assigned, 8u);
    daguWifiTextAppend(&t, " barsz=0x");
    daguWifiTextAppendHex(&t, r->bar0Size, 8u);
    daguWifiTextAppend(&t, " cmd=0x");
    daguWifiTextAppendHex(&t, r->epCommand, 4u);
    daguWifiTextAppend(&t, " bhioff=0x");
    daguWifiTextAppendHex(&t, r->mhiBhi, 3u);
    daguWifiTextAppend(&t, " bhieoff=0x");
    daguWifiTextAppendHex(&t, r->mhiBhie, 3u);
    daguWifiTextAppend(&t, " bv=0x");
    daguWifiTextAppendHex(&t, r->bhiVer, 8u);
    daguWifiTextAppend(&t, " ee=");
    daguWifiTextAppendUint(&t, r->bhiExecEnv, 1u);
    daguWifiTextAppend(&t, " reglen=0x");
    daguWifiTextAppendHex(&t, r->mhiReglen, 8u);
    daguWifiTextAppend(&t, " gfsr=0x");
    daguWifiTextAppendHex(&t, r->gfsr, 8u);
    daguWifiTextAppend(&t, " ncb=");
    daguWifiTextAppendUint(&t, r->numCb, 1u);
    daguWifiTextAppend(&t, " nsmr=");
    daguWifiTextAppendUint(&t, r->numSmr, 1u);
    daguWifiTextAppend(&t, " parf_cfg=0x");
    daguWifiTextAppendHex(&t, r->parfCfg, 8u);
    daguWifiTextAppend(&t, " hash_before=0x");
    daguWifiTextAppendHex(&t, r->bdfHashBefore, 8u);
    daguWifiTextAppend(&t, " hash_after=0x");
    daguWifiTextAppendHex(&t, r->bdfHashAfter, 8u);
    daguWifiTextAppend(&t, " tnz=");
    daguWifiTextAppendUint(&t, r->bdfTableNonzero, 1u);
    daguWifiTextAppend(&t, " tnz_after=");
    daguWifiTextAppendUint(&t, r->bdfTableDirtyAfter, 1u);
    // The arena and the geometry it forced: without these three a `berr=-26` line could not say
    // whether the run got a block at all, and Phase C has to find the same block(s) anyway. `segs=`
    // is 1 for one contiguous 8 MiB block and 16 for the fragmented fallback, so the line also says
    // which shape Phase C will be programming into BHI.
    daguWifiTextAppend(&t, " arena=0x");
    daguWifiTextAppendHex64(&t, (r->arenaSegs != 0u) ? r->arenaPa[0] : 0u, 12u);
    daguWifiTextAppend(&t, "/0x");
    daguWifiTextAppendHex(&t, r->arenaBytes, 8u);
    daguWifiTextAppend(&t, " segs=");
    daguWifiTextAppendUint(&t, r->arenaSegs, 1u);
    // A non-zero `rej=` is "this boot only worked because a block was thrown away", which is the
    // early warning for the next kernel that has to allocate here.
    if (r->rejectCount != 0u) {
        daguWifiTextAppend(&t, " rej=");
        daguWifiTextAppendUint(&t, r->rejectCount, 1u);
    }
    daguWifiTextAppend(&t, " t0sz=");
    daguWifiTextAppendUint(&t, r->t0sz, 1u);
    // `dma=` is the input side of the translation: the one address the *endpoint* ever sees for
    // arena byte 0. `arena=` above is the output side (physical memory). Without this field a run
    // that handed the firmware a >4 GiB identity address could not be told apart from one that
    // handed it the 0xA0000000 window -- and that difference was the whole C1-2 failure.
    daguWifiTextAppend(&t, " dma=0x");
    daguWifiTextAppendHex64(&t, r->dmaBase, 10u);
    if (r->allocWhich != DAGU_WIFI_ALLOC_NONE) {
        daguWifiTextAppend(&t, " alloc=");
        daguWifiTextAppend(&t, daguWifiAllocName(r->allocWhich));
        daguWifiTextAppend(&t, " atries=");
        daguWifiTextAppendUint(&t, r->allocTries, 1u);
    }
    // How the endpoint's MSI ended up: `arm` (the capability carries the arena tail and MSI Enable
    // is set) or `poll` (the sink is mapped but cannot be named, so it stays disabled and C-1 polls).
    daguWifiTextAppend(&t, " msi=");
    daguWifiTextAppend(&t, daguWifiMsiModeName(r->msiMode));
}

// ---------------------------------------------------------------------------------------------
// Allocation diagnosis, printed only when an allocation failed. One line, and it names the
// allocation, so `berr=-26` never again arrives as a bare number:
//
//   balloc which=arena sz=0x00800000 tries=2/2 mask=0x0000000ffffff000 bits=36 lastpa=0x180000000 t0sz=0
//
// `tries` is (attempts made)/(masks available) -- 2/2 means both windows were refused, 1/2 means the
// first was refused and the second never happened -- and `lastpa` is the block the HAL did return
// and the run rejected as outside every geometry (0 = the HAL returned nothing at all).
// ---------------------------------------------------------------------------------------------

static inline VOID daguWifiFormatPhaseBAlloc(const DaguWifiPhaseBResult *r, CHAR8 *buf, UINTN cap)
{
    DaguWifiText t;

    daguWifiTextReset(&t, buf, cap);
    if ((r == nullptr) || (r->allocWhich == DAGU_WIFI_ALLOC_NONE)) {
        return;
    }
    daguWifiTextAppend(&t, "balloc which=");
    daguWifiTextAppend(&t, daguWifiAllocName(r->allocWhich));
    daguWifiTextAppend(&t, " sz=0x");
    daguWifiTextAppendHex(&t, r->allocBytes, 8u);
    daguWifiTextAppend(&t, " tries=");
    daguWifiTextAppendUint(&t, r->allocTries, 1u);
    daguWifiTextAppend(&t, "/");
    daguWifiTextAppendUint(&t, DAGU_WIFI_DMA_ALLOC_TRIES, 1u);
    daguWifiTextAppend(&t, " mask=0x");
    daguWifiTextAppendHex64(&t, r->allocMask, 16u);
    daguWifiTextAppend(&t, " bits=");
    daguWifiTextAppendUint(&t, r->allocMaskBits, 1u);
    daguWifiTextAppend(&t, " lastpa=0x");
    daguWifiTextAppendHex64(&t, r->allocPa, 10u);
    // `segs` only says anything for the arena: it is how many 512 KiB fallback segments were
    // already live when the next one failed, so "arena 7/16 then sz=0x00080000" reads out of one
    // line instead of needing a second boot to bisect.
    // The denominator depends on which allocation died: the pool's units are 4 KiB pages, the
    // arena's units are segments. "segs=10/49" for the pool and "segs=5/16" for the arena are the
    // difference between "page 10 of 49" and "segment 5 of 16" at a glance.
    daguWifiTextAppend(&t, " segs=");
    daguWifiTextAppendUint(&t, r->allocSegs, 1u);
    daguWifiTextAppend(&t, "/");
    daguWifiTextAppendUint(&t, (r->allocWhich == DAGU_WIFI_ALLOC_PT_POOL)
                                  ? DAGU_WIFI_PT_POOL_TABLES
                                  : ((r->allocWhich == DAGU_WIFI_ALLOC_ARENA)
                                         ? ((r->arenaRungSegs != 0u) ? r->arenaRungSegs
                                                                     : DAGU_WIFI_ARENA_SEG_COUNT)
                                         : 1u),
                              1u);
    daguWifiTextAppend(&t, " t0sz=");
    daguWifiTextAppendUint(&t, r->t0sz, 1u);
}
// Bank-scan diagnosis, printed only when Phase B did not finish. One line:
//
//   bscan ncb=74 nsmr=87 idr0=0x4c017e57 idr1=0x6000004a idr2=0x00005111 pages=128
//     cboff=0x00080000 ref=3 busy=74 [73 cbar=0x00010000 sctlr=0x000000e0
//     ttbr0=0x0000000000000000 busy=0x20] [72 cbar=0x00010000 sctlr=0x000000e0 ...]
//     [71 ...]
//
// (the line is emitted unbroken; the wrap above is only for reading)
//
// `ref` counts banks an S2CR names; `busy` counts banks refused on their own record (registers, or
// the reserved top index). Each tail
// entry then carries the raw CBAR/SCTLR/TTBR0 the scan read plus the DAGU_WIFI_CB_BUSY_* mask, so a
// future boundary case is one log line away from being diagnosed rather than one more flash away.
static inline VOID daguWifiFormatPhaseBBankScan(const DaguWifiPhaseBResult *r, CHAR8 *buf, UINTN cap)
{
    DaguWifiText t;

    daguWifiTextReset(&t, buf, cap);
    if (r == nullptr) {
        return;
    }
    daguWifiTextAppend(&t, "bscan ncb=");
    daguWifiTextAppendUint(&t, r->numCb, 1u);
    daguWifiTextAppend(&t, " nsmr=");
    daguWifiTextAppendUint(&t, r->numSmr, 1u);
    // The raw IDRs too: `berr=-23` means the capability decode refused the block, and the only way
    // to see *why* from a console line is the three words it refused.
    daguWifiTextAppend(&t, " idr0=0x");
    daguWifiTextAppendHex(&t, r->idr0, 8u);
    daguWifiTextAppend(&t, " idr1=0x");
    daguWifiTextAppendHex(&t, r->idr1, 8u);
    daguWifiTextAppend(&t, " idr2=0x");
    daguWifiTextAppendHex(&t, r->idr2, 8u);
    // The geometry too: if a future run reads a different CB base, "no free bank" would otherwise
    // look like an ownership problem when it is an offset problem.
    daguWifiTextAppend(&t, " pages=");
    daguWifiTextAppendUint(&t, r->pages, 1u);
    daguWifiTextAppend(&t, " cboff=0x");
    daguWifiTextAppendHex(&t, r->cbBaseOff, 8u);
    daguWifiTextAppend(&t, " ref=");
    daguWifiTextAppendUint(&t, r->referencedBanks, 1u);
    daguWifiTextAppend(&t, " busy=");
    daguWifiTextAppendUint(&t, r->busyBanks, 1u);
    for (UINT32 i = 0u; (i < DAGU_WIFI_PHASEB_TAIL_BANKS) && (i < r->tailCount); i++) {
        daguWifiTextAppend(&t, " [");
        daguWifiTextAppendUint(&t, r->tailBank[i], 1u);
        daguWifiTextAppend(&t, " cbar=0x");
        daguWifiTextAppendHex(&t, r->tailCbar[i], 8u);
        daguWifiTextAppend(&t, " sctlr=0x");
        daguWifiTextAppendHex(&t, r->tailSctlr[i], 8u);
        daguWifiTextAppend(&t, " ttbr0=0x");
        daguWifiTextAppendHex64(&t, r->tailTtbr0[i], 16u);
        daguWifiTextAppend(&t, " busy=0x");
        daguWifiTextAppendHex(&t, r->tailBusy[i], 2u);
        daguWifiTextAppendChar(&t, ']');
    }
}

// MHI/BHI + MSI diagnosis, one line, always printed once the MHI stage was reached:
//
//   bmhi mhiver=0x00300000 mhicfg=0x00020880 chdboff=0x00000c00 erdboff=0x00000d00
//     mhictrl=0x00000000 mhistatus=0x00000000 bhi_min=0x0002 bhi_maj=0x0001 bhi_ee=0
//     bhi_st=0x00000000 mhi_fail=0x000 msi_addr=0x90000000 msi_addr_hi=0x00000000
//     msi_data=0x00000000 msi_ctrl=0x00a15005 msi_fail=0x00 rec=1
//
// (emitted unbroken; the wrap above is only for reading)
//
// Why it exists: the `bstg` line reports `bhioff`/`bhieoff`/`bv`/`ee`, but `bv=0x00000000` is
// ambiguous on its own -- a BHI that answered zero, a BHI that was never read because the layout
// judgement refused its offset, and a bus that returned zeros all print the same word. `v67` was
// the second case, and the only way to tell from one log line is to print the judgement itself:
// `mhi_fail` names the field that refused (BIT(0) REGLEN, BIT(3) BHIOFF, BIT(4) BHIEOFF), and the
// raw `mhiver`/`mhicfg`/`chdboff`/`erdboff`/`mhictrl`/`mhistatus` say whether the block answered.
// The MSI half is here because `bstg=9` has the same problem: `msi_addr`/`msi_data`/`msi_ctrl` are
// what the capability read back, so a refused sink is one line away instead of one more boot.
static inline VOID daguWifiFormatPhaseBMhi(const DaguWifiPhaseBResult *r, CHAR8 *buf, UINTN cap)
{
    DaguWifiText t;

    daguWifiTextReset(&t, buf, cap);
    if (r == nullptr) {
        return;
    }
    daguWifiTextAppend(&t, "bmhi mhiver=0x");
    daguWifiTextAppendHex(&t, r->mhiVer, 8u);
    daguWifiTextAppend(&t, " mhicfg=0x");
    daguWifiTextAppendHex(&t, r->mhiCfg, 8u);
    daguWifiTextAppend(&t, " chdboff=0x");
    daguWifiTextAppendHex(&t, r->mhiChdb, 8u);
    daguWifiTextAppend(&t, " erdboff=0x");
    daguWifiTextAppendHex(&t, r->mhiErdb, 8u);
    daguWifiTextAppend(&t, " mhictrl=0x");
    daguWifiTextAppendHex(&t, r->mhiCtrl, 8u);
    daguWifiTextAppend(&t, " mhistatus=0x");
    daguWifiTextAppendHex(&t, r->mhiStatus, 8u);
    // `bhi_min`/`bhi_maj` are printed as read, not composed, because the composition is the thing
    // under test: a swap would still produce a plausible `bv` on the bstg line.
    daguWifiTextAppend(&t, " bhi_min=0x");
    daguWifiTextAppendHex(&t, r->bhiMinor, 4u);
    daguWifiTextAppend(&t, " bhi_maj=0x");
    daguWifiTextAppendHex(&t, r->bhiMajor, 4u);
    daguWifiTextAppend(&t, " bhi_ee=");
    daguWifiTextAppendUint(&t, r->bhiExecEnv, 1u);
    daguWifiTextAppend(&t, " bhi_st=0x");
    daguWifiTextAppendHex(&t, r->bhiStatus, 8u);
    // 3 digits: the judgement has ten fields and BIT(9) is the highest, so `0x3ff` is the ceiling
    // and a wider format would only pad the line.
    daguWifiTextAppend(&t, " mhi_fail=0x");
    daguWifiTextAppendHex(&t, r->mhiFail, 3u);
    daguWifiTextAppend(&t, " msi_addr=0x");
    daguWifiTextAppendHex(&t, r->msiAddrLo, 8u);
    daguWifiTextAppend(&t, " msi_addr_hi=0x");
    daguWifiTextAppendHex(&t, r->msiAddrHi, 8u);
    daguWifiTextAppend(&t, " msi_data=0x");
    daguWifiTextAppendHex(&t, r->msiData, 8u);
    daguWifiTextAppend(&t, " msi_ctrl=0x");
    daguWifiTextAppendHex(&t, r->msiControl, 8u);
    daguWifiTextAppend(&t, " msi_fail=0x");
    daguWifiTextAppendHex(&t, r->msiFail, 2u);
    // The sink's *device* address and whether the capability could carry it. `msi_sink=` is the
    // value Message Address must hold (dmaBase + tail offset: 0xA07FF000 on this board, below 4 GiB
    // whatever the arena's physical address is), and `msi_sink_pa=` is the memory behind it, which is
    // what a fault report would name. Printing both is the point: one is 32 bits by construction,
    // the other is not, and only the pair shows the translation working.
    daguWifiTextAppend(&t, " msi_mode=");
    daguWifiTextAppend(&t, daguWifiMsiModeName(r->msiMode));
    daguWifiTextAppend(&t, " msi_sink=0x");
    daguWifiTextAppendHex64(&t, r->msiSinkDma, 8u);
    daguWifiTextAppend(&t, " msi_sink_pa=0x");
    daguWifiTextAppendHex64(&t, r->msiSinkPa, 10u);
    // `rec=0` is the honest answer for a run that stopped before the BHI read: the four BHI fields
    // above are then "not measured", not "measured zero".
    daguWifiTextAppend(&t, " rec=");
    daguWifiTextAppendUint(&t, r->mhiRecorded ? 1u : 0u, 1u);
}

// Context-bank diagnosis, printed only when this stage touched the CB registers. One line:
//
//   bctx bank=72 cb=0x000c8000 reg=sctlr#6 wrote=0x00001167 read=0x00000167 cbar=0x0001f300
//     cba2r=0x00000001 ttbcr2=0x00038071 ttbcr=0x8080201c ttbr0=0x0002000d3a759000
//     mair0=0x0000ff44 sctlr=0x00000167 actlr=0x00000000 tol=0x00001060
//
// (emitted unbroken; the wrap above is only for reading)
//
// Why a line of its own: `bstg=5 berr=-28` means "some register of the context-bank image did not
// read back", and the eight registers are written in one block. Without reg/wrote/read the number
// says nothing about which one, and the fix for one is wrong for the next. `reg=<name>#<n>` is both
// the register and its slot in the validation order, `cb` is the absolute offset the sequence wrote
// to (a wrong geometry and a refused write look identical otherwise), `tol` is the bits that came
// back different in a documented way (SCTLR.ASIDPNE, TTBCR2.TBI0/TBI1 -- see DaguWifiBoard.h), and
// the rest are the whole image as it was read back in the same sweep, so a mismatch in one register
// can be judged against the values the others got.
static inline VOID daguWifiFormatPhaseBCtx(const DaguWifiPhaseBResult *r, CHAR8 *buf, UINTN cap)
{
    DaguWifiText t;

    daguWifiTextReset(&t, buf, cap);
    if (r == nullptr) {
        return;
    }
    daguWifiTextAppend(&t, "bctx bank=");
    daguWifiTextAppendUint(&t, r->bank, 1u);
    daguWifiTextAppend(&t, " cb=0x");
    daguWifiTextAppendHex(&t, r->cbBaseOff + r->bank * DAGU_WIFI_PT_PAGE_BYTES, 8u);
    if (r->ctxFailReg != DAGU_WIFI_CB_REG_NONE) {
        daguWifiTextAppend(&t, " reg=");
        daguWifiTextAppend(&t, daguWifiCbRegName(r->ctxFailReg));
        daguWifiTextAppendChar(&t, '#');
        daguWifiTextAppendUint(&t, r->ctxFailReg, 1u);
        daguWifiTextAppend(&t, " wrote=0x");
        daguWifiTextAppendHex(&t, r->ctxFailWrote, 8u);
        daguWifiTextAppend(&t, " read=0x");
        daguWifiTextAppendHex(&t, r->ctxFailRead, 8u);
    }
    daguWifiTextAppend(&t, " cbar=0x");
    daguWifiTextAppendHex(&t, r->ctxCbar, 8u);
    daguWifiTextAppend(&t, " cba2r=0x");
    daguWifiTextAppendHex(&t, r->ctxCba2r, 8u);
    daguWifiTextAppend(&t, " ttbcr2=0x");
    daguWifiTextAppendHex(&t, r->ctxTtbcr2, 8u);
    daguWifiTextAppend(&t, " ttbcr=0x");
    daguWifiTextAppendHex(&t, r->ctxTtbcr, 8u);
    daguWifiTextAppend(&t, " ttbr0=0x");
    daguWifiTextAppendHex64(&t, r->ctxTtbr0, 16u);
    daguWifiTextAppend(&t, " mair0=0x");
    daguWifiTextAppendHex(&t, r->ctxMair0, 8u);
    daguWifiTextAppend(&t, " sctlr=0x");
    daguWifiTextAppendHex(&t, r->ctxSctlr, 8u);
    // ACTLR is not part of the sweep -- it is read after SCTLR.M so the errata clear can be seen --
    // but it is one of the ten registers this stage owns and it is the one with a documented
    // "write may not stick" history (CPRE), so it rides along. 0 means the stage never got there.
    daguWifiTextAppend(&t, " actlr=0x");
    daguWifiTextAppendHex(&t, r->cbActlr, 8u);
    daguWifiTextAppend(&t, " tol=0x");
    daguWifiTextAppendHex(&t, r->ctxTolerated, 8u);
    if (r->ctxDrainStuck) {
        daguWifiTextAppend(&t, " drain=stuck");
    }
}

// ---------------------------------------------------------------------------------------------
// The sequence (DaguWifiPhaseB.cpp). Hosted builds link the function directly against a fake
// device; the kernel build wraps it in the console/KernelWindows binding below the same file's
// `#if !defined(DAGU_WIFI_HOSTED)`.
//
// `phaseA` is the *record*, not an implicit global, so the gate is testable and the caller cannot
// accidentally run Phase B on a link that never came up.
INT32 daguWifiPhaseBRun(const DaguWifiHal *hal, const DaguWifiPhaseAResult *phaseA,
                        const DaguWifiPhaseBOptions *options, DaguWifiPhaseBResult *out);

// Kernel-side entry points. Present only in the kernel build of DaguWifiPhaseB.cpp: `execute` runs
// Phase B at most once per boot (the console command is a bring-up experiment, never a boot
// default), and `status` hands the record to `wifi.status`.
extern "C" VOID dagu_wifi_phase_b_execute(const DaguWifiPhaseAResult *phaseA, UINT32 mode,
                                          UINT32 arenaRequest,
                                          VOID (*emit)(VOID *ctx, const CHAR8 *str), VOID *ctx);
extern "C" const DaguWifiPhaseBResult *dagu_wifi_phase_b_status(VOID);

#endif /* DAGU_WIFI_PHASE_B_H */

/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host tests for package/Wifi -- the M5 QCA6390 Phase A stop-loss probe.
 *
 * Everything here runs without IOKit, without a kernel and without a device:
 *
 *   1. The board constants (DaguWifiBoard.h): the 99-step QMP sequence is compared entry by entry
 *      against a second transcription (the TB-J716F SM8250-AC + QCA6390 tree that already trained
 *      this PHY on hardware), every offset must land inside the 4 KiB PHY window and be unique,
 *      and the four TLMM pins are pinned to their absolute addresses and ctl words.
 *   2. The decoders (DaguWifiCore.h): the Synopsys LTSSM table (0x11 == L0, and 0x0B really is
 *      Config.Complete, not L0), PCIe link speed/width from the *high* half of DBI 0x80, and the
 *      QCA6390 vendor/device word.
 *   3. The iATU region layout: base/limit/target/type/enable for region 0 and the 0x200 stride.
 *   4. The real daguWifiPhaseARun() -- the file the kernel compiles -- linked as a hosted TU
 *      against a fake MMIO device. That is what lets these tests assert the *order* of the
 *      sequence (pins before power, GDSC before PHY, PERST# release before LTSSM enable, iATU
 *      enable before the first config read) and, more importantly, that every failure path puts
 *      the endpoint back into reset before dropping the mappings.
 *   5. The console family's token rules (dagu_wifi_classify_command(), the same code the kernel
 *      console calls): the exact `wifi.` prefix, whole-token sub-commands (`wifi.status2` is not
 *      `wifi.status`), and CR/LF-trimmed endings. These run under ASan over exact-size buffers,
 *      because a token compare that steps past a short line's NUL is the one class of bug this
 *      parser is exposed to (the Bluetooth console shipped with exactly that off-by-one).
 *
 * Build/run: tests/run-host-tests.sh (also compiles with -Wall -Wextra -Werror).
 */
#include "DaguWifiBoard.h"
#include "DaguWifiCore.h"
#include "DaguWifiPhaseA.h"
#include "DaguWifiPhaseB.h"
#include "DaguWifiPhaseC.h"
#include "DaguWifiPhaseC2.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
/* What XBL leaves in an untouched context bank on this SoC, and the reason `berr=-25` happened:
 * CBAR = TYPE(1) S1_TRANS_S2_BYPASS | everything else zero, SCTLR = the fault-reporting bits with
 * M clear (0xE0 on the display's handoff bank, package/NativeUfs-dagu/NativeUfs.cpp:1550). The
 * board DT carries `qcom,skip-init`, so nothing in the boot chain normalises either register. */
#define DAGU_WIFI_SMMU_CBAR_HANDOFF 0x00010000u
#define DAGU_WIFI_SMMU_CBAR_HANDOFF_SCTLR 0x000000E0u

/* The v1 arena's unit count. The segment *cap* (DAGU_WIFI_ARENA_SEG_COUNT) is now the 64 MiB v2
 * arena's 128 units, so every test that means "16 x 512 KiB" says so with this instead of borrowing
 * the cap -- the two numbers answered the same question only while there was one arena size. */
static const UINT32 kV1ArenaSegs = DAGU_WIFI_ARENA_V1_BYTES / DAGU_WIFI_ARENA_SEG_BYTES;

/* ---------------------------------------------------------------------------------------------
 * Check harness.
 */

static UINT32 gChecks;
static UINT32 gFailures;
static const char *gSection = "?";

static VOID Section(const char *name)
{
    gSection = name;
}

static VOID Check(BOOL ok, const char *what)
{
    gChecks++;
    if (!ok) {
        std::printf("FAIL [%s] %s\n", gSection, what);
        gFailures++;
    }
}

static VOID CheckU32(UINT32 got, UINT32 want, const char *what)
{
    gChecks++;
    if (got != want) {
        std::printf("FAIL [%s] %s: got 0x%08x, want 0x%08x\n", gSection, what, got, want);
        gFailures++;
    }
}

static VOID CheckU64(UINT64 got, UINT64 want, const char *what)
{
    gChecks++;
    if (got != want) {
        std::printf("FAIL [%s] %s: got 0x%016llx, want 0x%016llx\n", gSection, what,
                    (unsigned long long)got, (unsigned long long)want);
        gFailures++;
    }
}

static VOID CheckI32(INT32 got, INT32 want, const char *what)
{
    gChecks++;
    if (got != want) {
        std::printf("FAIL [%s] %s: got %d, want %d\n", gSection, what, (int)got, (int)want);
        gFailures++;
    }
}

static VOID CheckStr(const char *got, const char *want, const char *what)
{
    gChecks++;
    if (std::strcmp(got, want) != 0) {
        std::printf("FAIL [%s] %s:\n  got  \"%s\"\n  want \"%s\"\n", gSection, what, got, want);
        gFailures++;
    }
}

/* ---------------------------------------------------------------------------------------------
 * The expected PHY sequence, transcribed independently of DaguWifiBoard.h from the TB-J716F
 * (SM8250-AC, QCA6390) board header that trained this exact PHY to L0 on hardware. Two
 * transcriptions of the same device-tree property is the whole point: a typo in either shows up
 * here instead of as a link that never trains.
 */
static const UINT16 kExpectedPhy[DAGU_WIFI_PHY_SEQ_LEN][2] = {
    {0x0840, 0x03}, {0x0094, 0x08}, {0x0154, 0x34}, {0x016C, 0x08}, {0x0058, 0x0F},
    {0x00A4, 0x42}, {0x0110, 0x24}, {0x011C, 0x03}, {0x0118, 0xB4}, {0x010C, 0x02},
    {0x01BC, 0x11}, {0x00BC, 0x82}, {0x00D4, 0x03}, {0x00D0, 0x55}, {0x00CC, 0x55},
    {0x00B0, 0x1A}, {0x00AC, 0x0A}, {0x00C4, 0x68}, {0x00E0, 0x02}, {0x00DC, 0xAA},
    {0x00D8, 0xAB}, {0x00B8, 0x34}, {0x00B4, 0x14}, {0x0158, 0x01}, {0x0074, 0x06},
    {0x007C, 0x16}, {0x0084, 0x36}, {0x0078, 0x06}, {0x0080, 0x16}, {0x0088, 0x36},
    {0x01B0, 0x1E}, {0x01AC, 0xCA}, {0x01B8, 0x18}, {0x01B4, 0xA2}, {0x0050, 0x07},
    {0x0010, 0x01}, {0x001C, 0x31}, {0x0020, 0x01}, {0x0024, 0xDE}, {0x0028, 0x07},
    {0x0030, 0x4C}, {0x0034, 0x06}, {0x029C, 0x12}, {0x0284, 0x35}, {0x023C, 0x11},
    {0x051C, 0x03}, {0x0518, 0x1C}, {0x0524, 0x1E}, {0x04E8, 0x00}, {0x04EC, 0x0E},
    {0x04F0, 0x4A}, {0x04F4, 0x0F}, {0x05B4, 0x04}, {0x0434, 0x7F}, {0x0444, 0x70},
    {0x0510, 0x17}, {0x04D4, 0x04}, {0x04D8, 0x07}, {0x0598, 0xD4}, {0x059C, 0x54},
    {0x05A0, 0xDB}, {0x05A4, 0x3B}, {0x05A8, 0x31}, {0x0584, 0x24}, {0x0588, 0xE4},
    {0x058C, 0xEC}, {0x0590, 0x3B}, {0x0594, 0x36}, {0x0570, 0x3F}, {0x0574, 0x3F},
    {0x0578, 0xFF}, {0x057C, 0x7F}, {0x0580, 0x14}, {0x04FC, 0x00}, {0x04F8, 0xC0},
    {0x0460, 0x30}, {0x0464, 0x00}, {0x05BC, 0x0C}, {0x04DC, 0x1B}, {0x0408, 0x0C},
    {0x0414, 0x03}, {0x05B8, 0x30}, {0x09A4, 0x01}, {0x0C90, 0x00}, {0x0C40, 0x01},
    {0x0C48, 0x01}, {0x0C50, 0x00}, {0x0CB4, 0x33}, {0x0CBC, 0x00}, {0x0CE0, 0x58},
    {0x0CA4, 0x0F}, {0x0048, 0x90}, {0x0C1C, 0xC1}, {0x0988, 0x77}, {0x0998, 0x0B},
    {0x08DC, 0x0D}, {0x09EC, 0x12}, {0x0800, 0x00}, {0x0844, 0x03},
};

/* ---------------------------------------------------------------------------------------------
 * Fake MMIO device. One flat register array per window plus a model of the six pieces of state
 * the probe actually waits on: GPLL0 lock, pcie_0_gdsc PWR_ON, the ten CBCR halt bits, the PHY
 * status bit, the LTSSM/link-up pair and the QCA6390's config dwords.
 */

static const UINT32 kNoWindow = 0xFFFFFFFFu;
static const UINT32 kNoIndex = 0xFFFFFFFFu;

enum EventKind {
    kEvRead = 0,
    kEvWrite = 1,
    kEvMap = 2,
    kEvUnmap = 3,
    kEvFlush = 4,   /* Phase B: clean [phys, phys+value) to the point of coherency */
    kEvAlloc = 5,   /* Phase B: allocDma(bytes=offset, pa=phys) */
    kEvFree = 6,    /* Phase B: freeDma */
};

struct Event {
    UINT32 kind;
    UINT32 window;
    UINT32 offset;
    UINT32 value;
    UINT64 phys;
};

static const UINT32 kEventMax = 8192u;
/* One slot per allocation the run can own (page-granular table pool + arena segments + the sink),
 * plus slack so a test can prove the run stops allocating rather than overrunning the model. */
static const UINT32 kFakeDmaSlots = DAGU_WIFI_PHASEB_DMA_SLOTS + 8u;

struct FakeDev {
    /* windows */
    UINT32 *mem[DAGU_WIFI_WIN_COUNT];
    UINT32  words[DAGU_WIFI_WIN_COUNT];
    BOOL    mapped[DAGU_WIFI_WIN_COUNT];
    UINT64  mapPhys[DAGU_WIFI_WIN_COUNT];
    UINT32  mapSize[DAGU_WIFI_WIN_COUNT];

    /* event log */
    Event  events[kEventMax];
    UINT32 eventCount;
    BOOL   overflow;

    /* behaviour knobs */
    UINT32 denyWindow;
    UINT32 gdscPollDelay;
    UINT32 phyBusyReads;
    UINT32 forceCbcrOffMask;
    BOOL   iatuSticks;
    UINT32 gpllLocked;
    UINT32 epId;
    UINT32 epClass;
    UINT32 epSubsys;
    UINT32 rpId;
    UINT64 linkDelayUs;

    /* modelled device state */
    UINT32 gdscReads;
    BOOL   gdscPowered;
    UINT64 nowUs;
    UINT64 perstUs;
    BOOL   perstHigh;
    UINT64 ltssmUs;
    BOOL   ltssmEnabled;

    /* ---- Phase B: apps-SMMU model ------------------------------------------------------- */
    UINT32 smmuScr0;
    UINT32 smmuAcr;
    UINT32 smmuIdr0;
    UINT32 smmuIdr1;
    UINT32 smmuIdr2;
    UINT32 gfsr;
    BOOL   cacheLockSticky;
    BOOL   smrNeverSticks;
    UINT32 smrLostWrites;      /* the first N VALID SMR writes read back 0 (TBU fallback test) */
    UINT32 tbuHalts;
    BOOL   tbuHalted;
    BOOL   tlbGStatusStuck;

    /* ---- Phase B: context-bank readback quirks ------------------------------------------
     * The CB array is plain memory in this model, so by default a write reads back verbatim and the
     * exact-word comparisons of the old code passed here while failing on the device. These knobs
     * reproduce what the MMU-500 in this phone family is *documented* to do instead:
     *   smmuCbSctlrClear -- read-only-0 bits (the family drops SCTLR.S1_ASIDPNE, "int-009")
     *   smmuCbTtbcr2Set  -- read-only-1 bits (the family raises TTBCR2.TBI0/TBI1, "int-008")
     *   smmuCbCbarMask   -- bits CBAR actually keeps (BPSHCFG/S1_MEMATTR are hints, possibly RAZ)
     *   smmuCbTtbr0Mask  -- bits TTBR0 actually keeps (an ASID that does not stick)
     *   smmuCbSctlrStuckM -- TRUE: the SCTLR write that sets M is dropped, so the bank stays
     *                        disabled and the image cannot be enabled (berr=-28)
     * The defaults are "plain memory", which is what the pre-v66 tests assumed. */
    UINT32 smmuCbSctlrClear;
    UINT32 smmuCbTtbcr2Set;
    UINT32 smmuCbCbarMask;
    UINT64 smmuCbTtbr0Mask;
    BOOL   smmuCbSctlrStuckM;
    BOOL   smmuCbDrainStuck;   /* CBn.TLBSTATUS.SACTIVE never clears */
    /* ---- Phase B: PARF BDF->SID table ---------------------------------------------------
     * The real table is scratch SRAM: whatever the previous stage of the boot chain left in it
     * survives a warm restart, which is exactly the `bstg=3 berr=-24` case the suite models. So
     * the default model is plain memory that *keeps* a preset residue, and the only failure knob
     * is a table that drops writes (the readback is then the sole remaining berr=-24 cause). */
    BOOL   bdfTableSticky;     /* FALSE: writes to the table are swallowed */

    /* ---- Phase B: config space / BAR0 --------------------------------------------------- */
    /* The one thing BUS_MASTER itself can do wrong: the endpoint's first transaction after the bit
     * is set hits a page-table hole, so the bank latches a fault *between* C1-1's W1C clear and its
     * readback. That is the shape the step exists to catch (`v71` had the opposite: a residue with
     * no fault bit), and the model needs it or the fault path is never exercised. */
    UINT32 busMasterFault;     /* non-zero: latch this into the routed bank's CBn.FSR on the arming write */
    /* The mirror image of busMasterFault, one step later: a fault the *device* raises on its first
     * fetch after the SBL doorbell. C1-1 read the SMMU long before that, so only a re-sample taken
     * at the moment of the failure (fail(), D4) can see it -- and this knob is what proves the
     * re-sample happens at all. Zero = the model raises nothing. */
    UINT32 doorbellFault;      /* non-zero: latch this into the routed bank's CBn.FSR on the SBL doorbell */
    UINT32 doorbellFar;        /* ... and this into CBn.FAR, as the walker would */
    UINT32 doorbellGfsr;       /* ... and this into sGFSR */
    UINT32 smmuRouteCb;        /* CBNDX the last S2CR write pointed at, so the latch lands in *that* bank */
    UINT32 cfgBar0;
    UINT32 cfgBar0High;
    UINT32 command;
    BOOL   barSizePending;
    UINT32 bar0Mask;
    BOOL   barSticks;          /* FALSE: a BAR0 write does not read back -> ERR_BAR */
    BOOL   forceBusMaster;     /* readback of the command register reports BUS_MASTER */
    BOOL   aspmSticky;         /* Link Control ignores the ASPM clear */
    UINT32 capPtr;
    UINT32 pcieCapOff;
    UINT32 msiCapOff;
    BOOL   msiNoCap;
    UINT32 bhiDbg1;            /* BHI_ERRDBG1/2/3 as read on the failure path (F3) */
    UINT32 bhiDbg2;
    UINT32 bhiDbg3;
    UINT32 bhiStatusStuck;     /* non-zero: the BHI_STATUS clear does not stick and reads this back */
    BOOL   msiAddrSticky;
    BOOL   atuRegion1Sticks;
    /* ---- F1/F2: the root port's own config space (DBI) -----------------------------------
     * `rpResetClearsCmd` models the one behaviour the whole fix is about: the chip's C1-0 global reset
     * (PCIe internal 0x3008) clears the RC's DBI command register, its bus numbers and its forwarding
     * window. Without it the host model would keep whatever Phase A wrote and the F1 repair would look
     * like a no-op that still works. `rpCmdSticky` is the *refusal* knob: the write lands nowhere, which
     * is the shape a mapping fault or a core still in reset produces. */
    BOOL   rpResetClearsCmd;
    BOOL   rpCmdSticky;
    UINT32 epDevStatus;        /* EP PCIe-cap Device Status dword (bit 19 = UR detected) */

    /* ---- Phase B: MHI / BHI ------------------------------------------------------------- */
    UINT32 mhiReglen;
    UINT32 mhiVer;
    UINT32 mhiCfg;
    UINT32 mhiChdb;
    UINT32 mhiErdb;
    UINT32 mhiBhi;
    UINT32 mhiBhie;
    UINT32 mhiCtrl;
    UINT32 mhiStatus;
    UINT32 bhiMinor;
    UINT32 bhiMajor;
    UINT32 bhiExecEnv;
    UINT32 bhiStatus;
    UINT32 bhiErrCode;

    /* ---- Phase C: the chip-internal register file and the boot progression -----------------
     * 0x80000 and above inside BAR0 is a 512 KiB window selected by 0x310C; the model keeps a small
     * associative table of the internal registers chipPowerUp touches. The *boot progression* is what
     * makes the BHI/BHIe handshake observable: a doorbell write latches a completion into the status
     * register and moves the execution environment, so the sequence's polls finish for the same
     * reason they finish on hardware. Every knob below stops exactly one of those transitions. */
    UINT32 qcaWindow;           /* 0xFFFFFFFF until 0x310C is written */
    UINT32 chipOff[48];
    UINT32 chipVal[48];
    UINT32 chipCount;
    BOOL   chipDead;            /* internal reads answer 0xFFFFFFFF (nothing behind the window) */
    BOOL   windowSelSticky;     /* FALSE: the 0x310C write is dropped, so no window is ever selected */
    BOOL   romNeverSticks;      /* the chip refuses the 0x111 SOC reset write (window select is fine) */
    UINT32 bhieStatus;          /* BHIE_TXVECSTATUS */
    BOOL   sblNeverCompletes;
    BOOL   sblError;
    BOOL   bhieNeverCompletes;
    BOOL   bhieError;
    BOOL   neverReady;
    BOOL   eeNeverSbl;
    BOOL   eeNeverAmss;
    BOOL   cmdSticky;           /* the config command write is dropped */
    BOOL   mhiCtrlStuckReset;   /* MHICTRL.RESET never self-clears: the core refused the reset */
    UINT32 mhiSysErrReads;      /* the next N MHISTATUS reads answer 0x0000FF04 (SYS_ERR); ~0 = forever */
    BOOL   mhiCtrlDead;         /* 0x38 answers all ones: the register file is not there */
    UINT32 bhieDeadReads;       /* the next N *polls* of the block answer 0xFFFFFFFF (core reset):
                                 * one dead window takes TXVECSTATUS, MHI_STATUS and BHI_STATUS with
                                 * it, because that is what a PCIe core reset does. Counted on the
                                 * MHI_STATUS read (once per poll) so the two halves of a poll can
                                 * never disagree -- an artifact of the fake, not of the hardware. */
    UINT32 statusDeadReads;     /* the next N polls answer 0xFFFFFFFF in *every* register of the
                                 * block (a real core reset). Counted on the MHI_STATUS read. */
    UINT32 deadAfterDoorbell;   /* the SBL doorbell arms `statusDeadReads` with this: the core reset
                                 * lands *after* the transfer started, which is where Exception A
                                 * actually happens. Without it the dead window would be eaten by the
                                 * arm gate, which polls the same register. */
    UINT32 bhiOnesReads;        /* the next N BHI_STATUS reads answer 0xFFFFFFFF while the rest of the
                                 * block keeps answering: the `v72` case -- a live PBL reporting
                                 * state=ERROR with a full-ones sequence, not a dead bus. */
    /* C1-3 -> C1-4 handover. The register is not a readiness signal (see DAGU_WIFI_C_SBL_SETTLE_POLLS),
     * so the fake has to be able to say "M0 happened, the SBL still reads PBL for a few reads" and to
     * count any doorbell rung in that window -- that count is the requirement, asserted as 0. */
    UINT32 eeSblDelayReads;     /* after M0, the next N BHI_EXECENV reads still answer PBL */
    UINT32 bhieEarlyDoorbells;  /* BHIE_TXVECDB written while the model's EE was not SBL: must stay 0 */
    BOOL   bhieAddrSticky;      /* the TXVECADDR/SIZE writes land nowhere: readback keeps the old value */
    BOOL   erEventOnM0;         /* the SBL posts its EE event when it is handed M0: ER0 advances and an
                                 * EE descriptor (type 0x40, EXECENV=SBL) is written into the ring */
    UINT8 *erEventCtxVa;        /* the context block's host view, when erEventOnM0 is armed */
    UINT64 erEventCtxDma;       /* ... and its device base, so the fake can advance the read pointer */
    UINT32 pcStage;             /* 0 idle, 1 sbl done, 2 M0 done, 3 BHIe done, 4 mission */

    /* ---- Phase B: DMA / flush -----------------------------------------------------------
     * The model is an allocator, not a rubber stamp: it refuses a block that does not fit the
     * physical mask it was given and a block larger than the largest run this "machine" still
     * has (dmaMaxBlock). Those two refusals are the whole subject of the `bstg=4 berr=-26` fix, so
     * the fake has to be able to produce them -- and, with dmaIgnoreMask, to *not* produce them, so
     * the run's own post-allocation check (the address that came back) can be exercised too. */
    UINT32 dmaAllocCount;      /* attempts that succeeded */
    UINT32 dmaAllocAttempts;
    UINT32 dmaFreeCount;
    UINT32 dmaFailAfter;       /* fail the attempt once dmaAllocCount >= this */
    UINT32 dmaMaxBlock;        /* largest contiguous block served; 0 = unlimited (a fresh machine) */
    UINT32 dmaMaxLive;         /* most blocks that can be live at once; 0 = unlimited. This is the
                                * knob that makes a rung fail *after* getting partway, which is how a
                                * 64 MiB ladder walks itself down to its 8 MiB tail. */
    UINT64 dmaLastMask;
    UINT32 flushCount;
    UINT32 wcMapCount;
    UINT64 dmaNextPa;
    BOOL   dmaHighFirst;       /* the first 8 MiB arena attempt starts above 4 GiB */
    UINT64 dmaHighPa;          /* ... at this address (daguWifiPhaseB.h: OAS is 36-bit) */
    BOOL   dmaIgnoreMask;      /* the allocator hands back blocks outside the mask (a lying HAL) */
    /* ---- Phase C-2: the IPCR endpoint --------------------------------------------------
     * C-2 is a conversation, so the fake has to be the other end of it: it answers a QRTR HELLO with
     * a HELLO plus a NEW_SERVER for service 0x45, answers every QMI request with a response built
     * here (a second transcription of the IDL, never the driver's own encoders), and posts the three
     * indications the handshake waits for. The arm flag matters: C-1 rings ERDB too, and a model that
     * answered C-1's doorbells would be answering the wrong phase. */
    BOOL   c2Armed;
    UINT8 *c2Ctx;              /* host view of the MHI context block */
    UINT64 c2CtxDma;           /* its device base (CCABAP) */
    /* The arena is NOT host-contiguous: Phase B's ladder hands it over as `c2ArenaCount` separate blocks
     * of `c2ArenaSegBytes` each (one 8 MiB unit on the v1 arena, 128 x 512 KiB on the v2 one), while the
     * device is shown one linear range at dmaBase + offset. The model translates between the two the way
     * the CB walker would -- there is no single host base pointer to add an offset to any more. */
    volatile UINT32 *const *c2ArenaVa;  /* Phase B's own per-unit host views, in order */
    UINT32 c2ArenaCount;       /* how many units (arenaSegs) */
    UINT32 c2ArenaSegBytes;    /* and how big each is (arenaPageBytes) */
    UINT64 c2Base;             /* device base of arena byte 0 (dmaBase) */
    UINT32 c2DlSlot;           /* the next DL ring slot this endpoint will complete into */
    UINT32 c2UlPackets;        /* QRTR packets received on Ch20 */
    UINT32 c2QmiSeen;          /* QMI messages decoded out of them */
    UINT32 c2BdfChunks;        /* BDF_DOWNLOAD_REQ messages answered with result 0 */
    UINT16 c2BdfTypeSeen[2];   /* the bdf_type of the first regdb and first ELF chunk */
    UINT32 c2MemSegsAsked;     /* segments asked for in REQUEST_MEM_IND */
    UINT64 c2MemAddr[4];       /* the addresses the host answered with, as decoded off the wire */
    UINT32 c2MemCount;         /* how many of them were decoded */
    UINT64 c2M3Addr;           /* M3_INFO_REQ's address field */
    UINT32 c2M3Bytes;          /* ... and its size */
    UINT32 c2Mode;             /* WLAN_MODE_REQ's mode field */
    BOOL   c2QmiRefuseIndReg;  /* answer IND_REGISTER with result 1 */
    BOOL   c2QmiRefuseBdf;     /* answer every BDF chunk with result 1 */
    BOOL   c2NoHello;          /* never answer the HELLO: the QRTR timeout */
    BOOL   c2NoNewServer;      /* answer HELLO but never announce service 0x45 */
    BOOL   c2NoInitDone;       /* never post FW_INIT_DONE_IND: the C-2 timeout */
    BOOL   c2NoMissionAck;     /* never answer WLAN_MODE_REQ (the bonus, not a gate) */
    BOOL   c2NoMemReady;       /* never post FW_MEM_READY_IND */
    UINT32 c2MemRequestBytes;  /* first segment's size (6160384 by default) */
    BOOL   c2DuplicateHello;   /* send the HELLO reply twice (the reply must stay single) */
    BOOL   c2RawBuildId;       /* write CAP_RESP TLV 0x14 without the QMI_STRING length prefix */
    BOOL   c2ForeignConfirmRx;  /* post one confirm_rx DATA packet addressed to a port the driver does not own */
    UINT32 c2ResumeTxCount;    /* RESUME_TX packets received on Ch20 */
    UINT32 c2ResumeSrcPort;    /* ... the last one's source port: the port that owed the ack */
    UINT32 c2ResumeDstPort;    /* ... and where it was addressed */
    UINT32 c2CmdCompletions;   /* START_CHAN completions posted */
    UINT32 c2TxEvents;         /* transfer events posted on ER1 */
    VOID  *dmaVa[kFakeDmaSlots];
    UINT64 dmaPa[kFakeDmaSlots];
    UINT32 dmaBytes[kFakeDmaSlots];
    UINT32 dmaCount;
};

static UINT32 fakeWindowSize(UINT32 window)
{
    switch (window) {
    case DAGU_WIFI_WIN_GCC: return DAGU_WIFI_GCC_SIZE;
    case DAGU_WIFI_WIN_TLMM: return DAGU_WIFI_TLMM_NORTH_SIZE;
    case DAGU_WIFI_WIN_PARF: return DAGU_WIFI_PARF_SIZE;
    case DAGU_WIFI_WIN_PHY: return DAGU_WIFI_PHY_SIZE;
    case DAGU_WIFI_WIN_DBI: return DAGU_WIFI_DBI_SIZE;
    case DAGU_WIFI_WIN_ATU: return DAGU_WIFI_ATU_SIZE;
    case DAGU_WIFI_WIN_CFG: return DAGU_WIFI_CFG_SIZE;
    case DAGU_WIFI_WIN_SMMU: return DAGU_WIFI_SMMU_SIZE;
    case DAGU_WIFI_WIN_TBU: return DAGU_WIFI_TBU_SIZE;
    case DAGU_WIFI_WIN_BAR0: return DAGU_WIFI_BAR0_SIZE;
    default: return 0u;
    }
}

static VOID fakeRecord(FakeDev *f, UINT32 kind, UINT32 window, UINT32 offset, UINT32 value,
                       UINT64 phys)
{
    if (f->eventCount >= kEventMax) {
        f->overflow = true;
        return;
    }
    f->events[f->eventCount].kind = kind;
    f->events[f->eventCount].window = window;
    f->events[f->eventCount].offset = offset;
    f->events[f->eventCount].value = value;
    f->events[f->eventCount].phys = phys;
    f->eventCount++;
}

static BOOL fakeInit(FakeDev *f)
{
    std::memset(f, 0, sizeof(*f));
    f->denyWindow = kNoWindow;
    f->gdscPollDelay = 3u;
    f->phyBusyReads = 3u;
    f->iatuSticks = true;
    f->gpllLocked = 1u;
    f->epId = DAGU_WIFI_QCA_VENDOR_DEVICE;
    f->epClass = 0x02800000u;
    f->epSubsys = 0x17CB1101u;
    f->rpId = 0x17CB0100u;
    f->linkDelayUs = 3000u;

    /* Phase B defaults: the apps-SMMU shape the design doc predicts (stage-1 only, 4 KiB pages,
     * 87 SMRs / 74 banks, CLIENTPD clear), an empty BDF->SID slot, and -- from `v67` on -- the BAR0
     * and MHI/BHI shape the QCA6390 *actually* reports: a 1 MiB 64-bit BAR0 whose MHI register block
     * is 0x100 bytes long, with BHI starting exactly at 0x100 and BHIe at 0x224.
     *
     * The old fixture used a 16 MiB BAR and REGLEN = 0x1000, a shape in which "offset + block <=
     * REGLEN" and "offset + block <= the mapped BAR" agree -- and that agreement is precisely why
     * the 0x100/0x100 layout passed 972 host checks and then failed `bstg=8 berr=-31` on the device.
     * Individual tests still bend one knob at a time. */
    f->smmuScr0 = 0x00260406u;
    f->smmuAcr = 0u;
    f->smmuIdr0 = 0x4C017E57u;
    f->smmuIdr1 = 0x6000004Au;
    f->smmuIdr2 = 0x00005111u;
    f->gfsr = 0u;
    /* Plain-memory CB readback by default: the quirks are opt-in, one test each. */
    f->smmuCbCbarMask = 0xFFFFFFFFu;
    f->smmuCbTtbr0Mask = 0xFFFFFFFFFFFFFFFFULL;
    f->bdfTableSticky = true;
    f->dmaFailAfter = 0xFFFFFFFFu;
    f->dmaNextPa = 0x90000000ULL;
    f->dmaHighPa = 0x120000000ULL;
    f->bar0Mask = 0xFFF00004u;   /* ~(mask & ~0xF) + 1 == 1 MiB, 64-bit: the QCA6390's real BAR0 */
    f->barSticks = true;
    f->atuRegion1Sticks = true;
    f->capPtr = 0x40u;
    f->msiCapOff = 0x40u;
    f->pcieCapOff = 0x50u;
    f->mhiReglen = 0x0100u;      /* the MHI register block is 0x100 bytes, not the whole BAR */
    f->mhiVer = 0x00300000u;
    f->mhiCfg = 0x00020880u;
    /* CHDBOFF/ERDBOFF: the `v67` line does not report them, so the fake uses doorbell arrays
     * somewhere inside the 1 MiB aperture. What matters (and is tested below) is that they are
     * judged against the mapped BAR, not against the 0x100-byte MHI block. */
    f->mhiChdb = 0x0C00u;
    f->mhiErdb = 0x0D00u;
    f->mhiBhi = 0x0100u;         /* == MHIREGLEN: correct on this chip, and what -31 rejected */
    f->mhiBhie = 0x0224u;
    f->mhiCtrl = 0u;
    f->mhiStatus = 0u;
    f->bhiMinor = 2u;
    f->bhiMajor = 1u;
    f->bhiExecEnv = 0u;
    f->bhiStatus = 0u;
    f->bhiErrCode = 0u;
    f->qcaWindow = 0xFFFFFFFFu;
    f->windowSelSticky = true;
    f->romNeverSticks = false;
    f->bhieStatus = 0u;

    for (UINT32 i = 0u; i < DAGU_WIFI_WIN_COUNT; i++) {
        const UINT32 size = fakeWindowSize(i);
        f->words[i] = size / 4u;
        f->mem[i] = static_cast<UINT32 *>(std::calloc(f->words[i], sizeof(UINT32)));
        if (f->mem[i] == nullptr) {
            return false;
        }
    }

    /* Two streams already routed (the ABL-handoff shape on this board: a masked DPU stream on bank
     * 4 and UFS on bank 2), plus one bank whose CB is translating.
     *
     * And the shape the real block is actually in: with `qcom,skip-init` in the board DT, XBL hands
     * every context bank over in its bypass/handoff form, so an *unused* bank reads
     * CBAR=0x00010000 (TYPE=S1_TRANS_S2_BYPASS) and SCTLR=0xE0 (fault bits set, M=0) -- exactly
     * what packed the real run's `berr=-25`: no bank read all-zero. The fixture reproduces that, so
     * the "pristine" regressions below would fail against the old all-zero rule. Bank 73 (NUMCB-1)
     * is the storage/display shared bypass bank and is never handed out, so the private bank is 72. */
    for (UINT32 bank = 0u; bank < 74u; bank++) {
        f->mem[DAGU_WIFI_WIN_SMMU][(DAGU_WIFI_SMMU_CBAR_BASE + 4u * bank) / 4u] =
            DAGU_WIFI_SMMU_CBAR_HANDOFF;
        f->mem[DAGU_WIFI_WIN_SMMU][(0x80000u + bank * DAGU_WIFI_PT_PAGE_BYTES) / 4u] =
            DAGU_WIFI_SMMU_CBAR_HANDOFF_SCTLR;
    }
    f->mem[DAGU_WIFI_WIN_SMMU][(DAGU_WIFI_SMMU_SMR_BASE + 0u) / 4u] = 0x84020820u;
    f->mem[DAGU_WIFI_WIN_SMMU][(DAGU_WIFI_SMMU_S2CR_BASE + 0u) / 4u] = 0x00000304u;
    f->mem[DAGU_WIFI_WIN_SMMU][(DAGU_WIFI_SMMU_SMR_BASE + 4u) / 4u] = 0x80000001u;
    f->mem[DAGU_WIFI_WIN_SMMU][(DAGU_WIFI_SMMU_S2CR_BASE + 4u) / 4u] = 0x00000302u;
    f->mem[DAGU_WIFI_WIN_SMMU][DAGU_WIFI_SMMU_CBAR_BASE + 4u * 4u] = DAGU_WIFI_SMMU_CBAR_VALUE;
    f->mem[DAGU_WIFI_WIN_SMMU][DAGU_WIFI_SMMU_CBAR_BASE + 4u * 2u] = DAGU_WIFI_SMMU_CBAR_VALUE;
    /* bank 70: SCTLR.M=1 -> translating, excluded even though nothing routes there. */
    f->mem[DAGU_WIFI_WIN_SMMU][(0x80000u + 70u * DAGU_WIFI_PT_PAGE_BYTES) / 4u] =
        DAGU_WIFI_SMMU_CB_SCTLR_M;

    /* Config space capability chain: 0x34 -> 0x40 (MSI, 64-bit capable, MMC 0) -> 0x50 (PCIe). */
    f->mem[DAGU_WIFI_WIN_CFG][(DAGU_WIFI_CFG_CAPABILITY) / 4u] = 0x00000040u;
    f->mem[DAGU_WIFI_WIN_CFG][0x40u / 4u] =
        (DAGU_WIFI_MSI_CAP_ID) | (0x50u << 8) | (DAGU_WIFI_MSI_CAP_CONTROL64 << 16);
    f->mem[DAGU_WIFI_WIN_CFG][0x50u / 4u] = DAGU_WIFI_PCIE_CAP_ID;
    f->mem[DAGU_WIFI_WIN_CFG][(0x50u + DAGU_WIFI_PCIE_CAP_LINK_CTRL) / 4u] = 0x3u;  /* L0s|L1 on */
    return true;
}

static VOID fakeFree(FakeDev *f)
{
    for (UINT32 i = 0u; i < DAGU_WIFI_WIN_COUNT; i++) {
        std::free(f->mem[i]);
        f->mem[i] = nullptr;
    }
    for (UINT32 i = 0u; i < f->dmaCount; i++) {
        std::free(f->dmaVa[i]);
        f->dmaVa[i] = nullptr;
    }
    f->dmaCount = 0u;
}

static UINT32 fakeWindowOf(FakeDev *f, volatile UINT32 *base)
{
    const UINT32 *plain = const_cast<const UINT32 *>(base);

    for (UINT32 i = 0u; i < DAGU_WIFI_WIN_COUNT; i++) {
        if ((plain != nullptr) && (f->mem[i] == plain)) {
            return i;
        }
    }
    return kNoWindow;
}
/* Window'd offsets are decoded by the *endpoint*, through the physical base the run mapped. BAR0 is
 * the one window whose base comes from a record rather than from a board constant (Phase B's config
 * readback, 64-bit flag included), so the fake translates it the way the chip does: the chip sees
 * offset + (mapped base - DAGU_WIFI_BAR0_BASE). A mapping made from 0x61000004 therefore lands four
 * bytes high here too, which is what makes `v69`'s rom=0xFFFFFFFF reproducible on the host: the window
 * select write goes to 0x3110, no window is ever selected, and the aperture answers all ones. With
 * the correct base the delta is zero and every other expectation in this file is unchanged. */
static BOOL fakeBar0Offset(const FakeDev *f, UINT32 offset, UINT32 *out)
{
    const UINT64 mapped = f->mapPhys[DAGU_WIFI_WIN_BAR0];

    if ((mapped == 0u) || (mapped == DAGU_WIFI_BAR0_BASE)) {
        *out = offset;   /* not mapped yet, or mapped where it belongs */
        return true;
    }
    const UINT32 limit = f->mapSize[DAGU_WIFI_WIN_BAR0];
    const UINT64 shifted = (UINT64)offset + (mapped - DAGU_WIFI_BAR0_BASE);

    /* Only a shifted mapping can step past the BAR; an unshifted one keeps the old behaviour, so the
     * window sizes the rest of the suite relies on are not re-litigated here. Past the BAR the
     * completer aborts, and an aborted read is all ones -- the same value an unselected aperture
     * gives. */
    if ((limit != 0u) && (shifted >= (UINT64)limit)) {
        return false;
    }
    *out = (UINT32)shifted;
    return true;
}

static UINT32 fakeMemRead(FakeDev *f, UINT32 window, UINT32 offset)
{
    const UINT32 index = offset / 4u;

    if ((window >= DAGU_WIFI_WIN_COUNT) || (index >= f->words[window])) {
        return 0u;
    }
    return f->mem[window][index];
}

static VOID fakeMemWrite(FakeDev *f, UINT32 window, UINT32 offset, UINT32 value)
{
    const UINT32 index = offset / 4u;

    if ((window >= DAGU_WIFI_WIN_COUNT) || (index >= f->words[window])) {
        return;
    }
    f->mem[window][index] = value;
}

static UINT32 fakeCbcrIndex(UINT32 offset)
{
    for (UINT32 i = 0u; i < DAGU_WIFI_CBCR_COUNT; i++) {
        if (kDaguWifiClockBranches[i].offset == offset) {
            return i;
        }
    }
    return kNoIndex;
}

static BOOL fakeLinkUp(FakeDev *f)
{
    UINT64 ready = (f->perstUs > f->ltssmUs) ? f->perstUs : f->ltssmUs;

    ready += f->linkDelayUs;
    return f->perstHigh && f->ltssmEnabled && (f->nowUs >= ready);
}
// Where the context-bank array starts inside the SMMU window: 1 << (ID1.NUMPAGENDXB + 1) pages.
// The same arithmetic the run's daguWifiSmmuDecodeCaps() does, repeated here on purpose -- the model
// must not borrow the value under test, or a wrong cbBaseOff would agree with itself.
static UINT32 fakeCbBase(const FakeDev *f)
{
    const UINT32 pages = 1u << (((f->smmuIdr1 >> DAGU_WIFI_SMMU_ID1_NUMPAGENDXB_SHIFT) &
                                 DAGU_WIFI_SMMU_ID1_NUMPAGENDXB_MASK) + 1u);

    return pages * DAGU_WIFI_PT_PAGE_BYTES;
}
/* ---- Phase C: the endpoint's own register file ------------------------------------------------
 * Everything at or above 0x80000 is *inside a chip window*: 0x310C selects it and the data appears at
 * 0x80000 + (internal & 0x7FFFF). Everything below is the host-side MHI/BHI/BHIe block, which is what
 * the boot progression below is expressed in. */
static UINT32 fakeChipRead(FakeDev *f, UINT32 internal)
{
    if (f->chipDead) {
        return 0xFFFFFFFFu;
    }
    for (UINT32 i = 0u; i < f->chipCount; i++) {
        if (f->chipOff[i] == internal) {
            return f->chipVal[i];
        }
    }
    return 0u;
}

static VOID fakeChipWrite(FakeDev *f, UINT32 internal, UINT32 value)
{
    /* The chip rejects its own SOC reset write: the window select lands, the register does not take
     * 0x111. That is the *other* C1-0 failure shape -- a real chip fault, not a mapping fault -- and
     * the two have to produce different evidence (`rom_sel == rom_echo`, `rom` still wrong). */
    if (f->romNeverSticks && (internal == DAGU_WIFI_QCA_REG_PCIE_SOC_RESET)) {
        return;
    }
    for (UINT32 i = 0u; i < f->chipCount; i++) {
        if (f->chipOff[i] == internal) {
            f->chipVal[i] = value;
            return;
        }
    }
    if (f->chipCount < (sizeof(f->chipOff) / sizeof(f->chipOff[0]))) {
        f->chipOff[f->chipCount] = internal;
        f->chipVal[f->chipCount] = value;
        f->chipCount++;
    }
}

static UINT32 fakeBarRead(FakeDev *f, UINT32 offset)
{
    if (offset >= DAGU_WIFI_QCA_WINDOW_DATA) {
        /* A data-aperture access only means something after a window has been selected; before that
         * the chip answers all ones, which is exactly why chipPowerUp reselects one. The written
         * value carries the 0x40000000 marker, so the index has to be masked out of it. */
        if (f->qcaWindow == 0xFFFFFFFFu) {
            return 0xFFFFFFFFu;
        }
        const UINT32 internal = (((f->qcaWindow & DAGU_WIFI_QCA_WINDOW_INDEX_MASK)
                                  << DAGU_WIFI_QCA_WINDOW_SHIFT) |
                                 ((offset - DAGU_WIFI_QCA_WINDOW_DATA) &
                                  DAGU_WIFI_QCA_WINDOW_OFF_MASK));
        return fakeChipRead(f, internal);
    }
    if (offset == DAGU_WIFI_QCA_WINDOW_REG) {
        return f->qcaWindow;
    }
    if (offset == DAGU_WIFI_MHI_REGLEN) {
        return f->mhiReglen;
    }
    if (offset == DAGU_WIFI_MHI_VER) {
        return f->mhiVer;
    }
    if (offset == DAGU_WIFI_MHI_CFG) {
        return f->mhiCfg;
    }
    if (offset == DAGU_WIFI_MHI_CHDBOFF) {
        return f->mhiChdb;
    }
    if (offset == DAGU_WIFI_MHI_ERDBOFF) {
        return f->mhiErdb;
    }
    if (offset == DAGU_WIFI_MHI_BHIOFF) {
        return f->mhiBhi;
    }
    if (offset == DAGU_WIFI_MHI_BHIEOFF) {
        return f->mhiBhie;
    }
    if (offset == DAGU_WIFI_MHI_CTRL) {
        if (f->mhiCtrlDead) {
            return 0xFFFFFFFFu;   /* nothing answers at 0x38: the register file is gone */
        }
        return f->mhiCtrl;
    }
    if (offset == DAGU_WIFI_MHI_STATUS) {
        /* C1-0's MHICTRL.RESET leaves the block in SYS_ERR for a while: MHISTATE=0xFF, SYSERR=1,
         * READY=0 -- exactly the `mhi_st=0x0000ff04` of the `v71` line. */
        if (f->mhiSysErrReads != 0u) {
            f->mhiSysErrReads--;
            return 0x0000FF04u;
        }
        /* Exception A: the endpoint's PCIe core reset itself and answers nothing for a while. */
        if (f->statusDeadReads != 0u) {
            f->statusDeadReads--;
            return 0xFFFFFFFFu;
        }
        /* A core reset takes the whole 512 KiB block with it, not one register: once the SBL is
         * running (pcStage 2) the same window that blinds TXVECSTATUS also blinds MHI_STATUS. That is
         * not a convenience -- it is the evidence the run uses to tell "the block is dead" from "the
         * SBL answered ERROR", and the reference keys its own BAR0 re-arm off exactly this read
         * (J716fWcnProbe.cpp:1966-1974). Before C1-4 the gate below keeps this hook out of the way. */
        if ((f->bhieDeadReads != 0u) && (f->pcStage >= 2u)) {
            f->bhieDeadReads--;   /* one dead poll, counted here so both reads of it agree */
            return 0xFFFFFFFFu;
        }
        return f->mhiStatus;
    }
    if (offset == f->mhiBhi + DAGU_WIFI_BHI_VER_MINOR) {
        return f->bhiMinor;
    }
    if (offset == f->mhiBhi + DAGU_WIFI_BHI_VER_MAJOR) {
        return f->bhiMajor;
    }
    if (offset == f->mhiBhi + DAGU_WIFI_BHI_EXECENV) {
        /* The SBL writes EXECENV=1 when it starts, and only then finishes arming BHIe. `eeSblDelayReads`
         * models the first half of that gap: M0 has been handed over, and the register still says PBL
         * for a few reads. A run that rings BHIe on its first look at the word is caught here (the
         * doorbell counter), not on the device. */
        if ((f->eeSblDelayReads != 0u) && (f->pcStage == 2u) &&
            (f->bhiExecEnv == DAGU_WIFI_BHI_EE_SBL)) {
            f->eeSblDelayReads--;
            return DAGU_WIFI_BHI_EE_PBL;
        }
        return f->bhiExecEnv;
    }
    if (offset == f->mhiBhi + DAGU_WIFI_BHI_STATUS) {
        /* F5: a clear that does not stick. The run must report what the register actually reads, not
         * the 0 it wrote -- this knob is the only way a host test can tell those two apart. */
        if (f->bhiStatusStuck != 0u) {
            return f->bhiStatusStuck;
        }
        /* A dead block answers all-ones here too; the MHI_STATUS read of the same poll owns the
         * counter, so a poll can never be half dead. */
        if (f->statusDeadReads != 0u) {
            return 0xFFFFFFFFu;
        }
        /* `v72`: BHI_STATUS = 0xFFFFFFFF next to a live MHI_STATUS. That is not "no answer", it is
         * state=ERROR(3) with a full-ones sequence, and the ERRCODE behind it is worth reading. */
        if (f->bhiOnesReads != 0u) {
            f->bhiOnesReads--;
            f->bhiErrCode = 0xEF128100u;   /* the exact code `v72` reported */
            return 0xFFFFFFFFu;
        }
        return f->bhiStatus;
    }
    if (offset == f->mhiBhi + DAGU_WIFI_BHI_ERRCODE) {
        return f->bhiErrCode;
    }
    /* F3: the three words behind the verdict. Plain model state -- what matters is that the run reads
     * them at all and that the failure line carries them verbatim. */
    if (offset == f->mhiBhi + DAGU_WIFI_BHI_ERRDBG1) {
        return f->bhiDbg1;
    }
    if (offset == f->mhiBhi + DAGU_WIFI_BHI_ERRDBG2) {
        return f->bhiDbg2;
    }
    if (offset == f->mhiBhi + DAGU_WIFI_BHI_ERRDBG3) {
        return f->bhiDbg3;
    }
    if (offset == f->mhiBhie + DAGU_WIFI_BHIE_TXVECSTATUS) {
        /* Exception A during the SBL -> AMSS transition: the endpoint answers nothing for a while.
         * No decrement here -- the MHI_STATUS read of the same poll owns the counter. */
        if ((f->bhieDeadReads != 0u) && (f->pcStage >= 2u)) {
            return 0xFFFFFFFFu;
        }
        return f->bhieStatus;
    }
    return fakeMemRead(f, DAGU_WIFI_WIN_BAR0, offset);
}

static UINT32 fakeRegisterRead(FakeDev *f, UINT32 window, UINT32 offset)
{
    switch (window) {
    case DAGU_WIFI_WIN_GCC: {
        if (offset == DAGU_WIFI_GCC_GPLL0_STATUS) {
            return (f->gpllLocked != 0u) ? DAGU_WIFI_GCC_GPLL_LOCK_DET : 0u;
        }
        if (offset == DAGU_WIFI_GDSC_GCC_OFFSET) {
            UINT32 value = fakeMemRead(f, window, offset);
            if (f->gdscReads > 0u) {
                f->gdscReads--;
            } else if (f->gdscPowered) {
                value |= DAGU_WIFI_GDSC_PWR_ON;
            }
            return value;
        }
        const UINT32 cbcr = fakeCbcrIndex(offset);
        if ((cbcr != kNoIndex) && (((f->forceCbcrOffMask >> cbcr) & 1u) != 0u)) {
            /* Hardware-gate acknowledge deliberately absent: the branch reads as gated off. */
            return (fakeMemRead(f, window, offset) | DAGU_WIFI_CBCR_OFF) & ~DAGU_WIFI_CBCR_HWCG;
        }
        break;
    }
    case DAGU_WIFI_WIN_PHY:
        if (offset == DAGU_WIFI_PHY_STATUS_OFFSET) {
            if (f->phyBusyReads > 0u) {
                f->phyBusyReads--;
                return DAGU_WIFI_PHY_STATUS_BUSY;
            }
            return 0u;
        }
        break;
    case DAGU_WIFI_WIN_DBI:
        if (offset == DAGU_WIFI_DBI_PORT_DEBUG0) {
            if (fakeLinkUp(f)) {
                return DAGU_WIFI_LTSSM_L0;
            }
            return f->perstHigh ? 0x07u : 0x00u;
        }
        if (offset == DAGU_WIFI_DBI_PORT_DEBUG1) {
            return fakeLinkUp(f) ? DAGU_WIFI_DBI_PORT_DEBUG1_LINK_UP : 0u;
        }
        if (offset == DAGU_WIFI_DBI_LINK_CTRL_STATUS) {
            /* Link control (low half) 0, link status (high half) = speed 2 / width 1. */
            return fakeLinkUp(f) ? (0x0012u << 16) : 0u;
        }
        if (offset == DAGU_WIFI_DBI_VENDOR_DEVICE) {
            return f->rpId;
        }
        break;
    case DAGU_WIFI_WIN_CFG:
        if (offset == DAGU_WIFI_CFG_VENDOR_DEVICE) {
            return f->epId;
        }
        if (offset == DAGU_WIFI_CFG_CLASS_REVISION) {
            return f->epClass;
        }
        if (offset == DAGU_WIFI_CFG_SUBSYSTEM_IDS) {
            return f->epSubsys;
        }
        if (offset == DAGU_WIFI_CFG_BAR0) {
            if (f->barSizePending) {
                f->barSizePending = false;
                return f->bar0Mask;
            }
            return f->cfgBar0;
        }
        if (offset == DAGU_WIFI_CFG_BAR0_HIGH) {
            return f->cfgBar0High;
        }
        if (offset == DAGU_WIFI_CFG_COMMAND) {
            UINT32 value = f->command & 0xFFFFu;
            if (f->forceBusMaster) {
                value |= DAGU_WIFI_DBI_COMMAND_BUS_MASTER;
            }
            return value;
        }
        /* F6: the PCIe capability's Device Control|Status dword, so the run's bounded cap walk finds a
         * real answer instead of a zero. `epDevStatus` is the *Status half* (the units the record keeps,
         * bit 3 = UR detected) and the model places it where the register has it, in the high half. */
        if (offset == f->pcieCapOff + DAGU_WIFI_PCIE_CAP_DEV_CTRL_STATUS) {
            return f->epDevStatus << 16;
        }
        break;
    case DAGU_WIFI_WIN_SMMU: {
        if (offset == DAGU_WIFI_SMMU_SCR0) {
            return f->smmuScr0;
        }
        if (offset == DAGU_WIFI_SMMU_ACR) {
            return f->smmuAcr;
        }
        if (offset == DAGU_WIFI_SMMU_ID0) {
            return f->smmuIdr0;
        }
        if (offset == DAGU_WIFI_SMMU_ID1) {
            return f->smmuIdr1;
        }
        if (offset == DAGU_WIFI_SMMU_ID2) {
            return f->smmuIdr2;
        }
        if (offset == DAGU_WIFI_SMMU_GFSR) {
            return f->gfsr;
        }
        if (offset == DAGU_WIFI_SMMU_TLBGSTATUS) {
            return f->tlbGStatusStuck ? DAGU_WIFI_SMMU_TLBGSTATUS_GSACTIVE : 0u;
        }
        /* CBn.TLBSTATUS: it drains immediately in this model unless a test says the bank will not. */
        if ((offset & 0xFFFu) == DAGU_WIFI_SMMU_CB_TLBSTATUS) {
            return f->smmuCbDrainStuck ? 1u : 0u;
        }
        /* CBn register readback, with the quirks this IP is documented to have. Everything at or
         * above the context-bank array is one of the bank pages, and `offset & 0xFFF` is the register
         * inside it, so one post-process covers every bank without the model knowing which one the
         * run picked. */
        UINT32 value = fakeMemRead(f, window, offset);

        if ((offset >= fakeCbBase(f)) && (offset < fakeCbBase(f) + 128u * DAGU_WIFI_PT_PAGE_BYTES)) {
            switch (offset & 0xFFFu) {
            case DAGU_WIFI_SMMU_CB_SCTLR:
                value &= ~f->smmuCbSctlrClear;
                break;
            case DAGU_WIFI_SMMU_CB_TTBCR2:
                value |= f->smmuCbTtbcr2Set;
                break;
            case DAGU_WIFI_SMMU_CB_TTBR0:
                value &= (UINT32)f->smmuCbTtbr0Mask;
                break;
            case DAGU_WIFI_SMMU_CB_TTBR0 + 4u:
                value &= (UINT32)(f->smmuCbTtbr0Mask >> 32);
                break;
            default:
                break;
            }
        } else if ((offset >= DAGU_WIFI_SMMU_CBAR_BASE) &&
                   (offset < DAGU_WIFI_SMMU_CBFRSYNRA_BASE)) {
            value &= f->smmuCbCbarMask;
        }
        return value;
    }
    case DAGU_WIFI_WIN_TBU:
        if (offset == DAGU_WIFI_TBU_HALT_REG) {
            return f->tbuHalted ? DAGU_WIFI_TBU_HALT_BIT : 0u;
        }
        if (offset == DAGU_WIFI_TBU_ACK_REG) {
            return f->tbuHalted ? DAGU_WIFI_TBU_ACK_BIT : 0u;
        }
        break;
    case DAGU_WIFI_WIN_BAR0:
        return fakeBarRead(f, offset);
    default:
        break;
    }
    return fakeMemRead(f, window, offset);
}

static BOOL fakeMap(VOID *ctx, UINT32 window, UINT64 phys, UINT32 size, volatile UINT32 **va)
{
    FakeDev *f = static_cast<FakeDev *>(ctx);

    fakeRecord(f, kEvMap, window, 0u, size, phys);
    if ((window >= DAGU_WIFI_WIN_COUNT) || (f->denyWindow == window)) {
        return false;
    }
    f->mapped[window] = true;
    f->mapPhys[window] = phys;
    f->mapSize[window] = size;
    *va = reinterpret_cast<volatile UINT32 *>(f->mem[window]);
    return true;
}

static VOID fakeUnmap(VOID *ctx, UINT32 window)
{
    FakeDev *f = static_cast<FakeDev *>(ctx);

    fakeRecord(f, kEvUnmap, window, 0u, 0u, 0u);
    if (window < DAGU_WIFI_WIN_COUNT) {
        f->mapped[window] = false;
    }
}

static UINT32 fakeRead32(VOID *ctx, volatile UINT32 *base, UINT32 offset)
{
    FakeDev *f = static_cast<FakeDev *>(ctx);
    const UINT32 window = fakeWindowOf(f, base);

    fakeRecord(f, kEvRead, window, offset, 0u, 0u);
    if (window == kNoWindow) {
        return 0u;
    }
    UINT32 windowOffset = offset;

    if ((window == DAGU_WIFI_WIN_BAR0) && !fakeBar0Offset(f, offset, &windowOffset)) {
        return 0xFFFFFFFFu;   /* past the mapped BAR */
    }
    return fakeRegisterRead(f, window, windowOffset);
}

/* ---------------------------------------------------------------------------------------------
 * Phase C-2's other end: an IPCR endpoint that speaks QRTR and QMI.
 *
 * The driver's side of this conversation is DaguWifiPhaseC2.cpp; the wire format it expects is pinned
 * by DaguWifiPhaseC2.h's own unit tests. What is built here is a *second* transcription of the same
 * wire format -- hand-rolled little-endian puts, the header written field by field, one TLV at a time
 * -- so a test that passes proves the two transcriptions agree, not that the codec is self-consistent
 * with itself. It is the same rule the Phase A/B/C fakes follow for their registers.
 *
 * The endpoint answers the fourteen transactions and nothing else: it has no brain, one scripted
 * behaviour per request, and the knobs above let a test break exactly one of them.
 */

static VOID c2Put16(UINT8 *p, UINT16 v)
{
    p[0] = (UINT8)(v & 0xFFu);
    p[1] = (UINT8)(v >> 8);
}

static VOID c2Put32(UINT8 *p, UINT32 v)
{
    p[0] = (UINT8)(v & 0xFFu);
    p[1] = (UINT8)((v >> 8) & 0xFFu);
    p[2] = (UINT8)((v >> 16) & 0xFFu);
    p[3] = (UINT8)((v >> 24) & 0xFFu);
}

static UINT16 c2Get16(const UINT8 *p)
{
    return (UINT16)((UINT16)p[0] | ((UINT16)p[1] << 8));
}

static UINT32 c2Get32(const UINT8 *p)
{
    return (UINT32)p[0] | ((UINT32)p[1] << 8) | ((UINT32)p[2] << 16) | ((UINT32)p[3] << 24);
}

static UINT64 c2Get64(const UINT8 *p)
{
    return (UINT64)c2Get32(p) | ((UINT64)c2Get32(p + 4u) << 32);
}

/* One QRTR v1 packet: 32-byte header, payload, dword padding. Field order per qrtr.h v1:
 * version/type/src_node/src_port/confirm_rx/size/dst_node/dst_port. */
static UINT32 c2Qrtr(UINT8 *out, UINT32 cap, UINT32 type, UINT32 srcNode, UINT32 srcPort,
                     UINT32 dstNode, UINT32 dstPort, UINT32 confirmRx, const UINT8 *payload,
                     UINT32 payloadBytes)
{
    const UINT32 total = 32u + ((payloadBytes + 3u) & ~3u);

    if (total > cap) {
        return 0u;
    }
    std::memset(out, 0, total);
    c2Put32(out + 0u, 1u);
    c2Put32(out + 4u, type);
    c2Put32(out + 8u, srcNode);
    c2Put32(out + 12u, srcPort);
    c2Put32(out + 16u, confirmRx);
    c2Put32(out + 20u, payloadBytes);
    c2Put32(out + 24u, dstNode);
    c2Put32(out + 28u, dstPort);
    if (payloadBytes != 0u) {
        std::memcpy(out + 32u, payload, payloadBytes);
    }
    return total;
}

#define C2_QLFW_NODE   2u
#define C2_QLFW_PORT   0x1000u
#define C2_QCLI_NODE   1u
#define C2_QCLI_PORT   0x4001u
#define C2_QWLFW_SVC   0x45u

/* A QMI message under construction: the seven-byte header, then TLVs. */
struct C2QmiBuf {
    UINT8  raw[8192];
    UINT32 pos;
};

static void c2QmiBegin(C2QmiBuf *m, UINT8 type, UINT16 txn, UINT16 msgId)
{
    std::memset(m->raw, 0, sizeof(m->raw));
    m->pos = 7u;
    m->raw[0] = type;
    c2Put16(m->raw + 1u, txn);
    c2Put16(m->raw + 3u, msgId);
}

static void c2QmiTlv(C2QmiBuf *m, UINT8 tag, const UINT8 *body, UINT16 len)
{
    m->raw[m->pos++] = tag;
    c2Put16(m->raw + m->pos, len);
    m->pos += 2u;
    if (len != 0u) {
        std::memcpy(m->raw + m->pos, body, len);
        m->pos += len;
    }
}

static void c2QmiTlvU8(C2QmiBuf *m, UINT8 tag, UINT8 v)
{
    c2QmiTlv(m, tag, &v, 1u);
}

static void c2QmiTlvU32(C2QmiBuf *m, UINT8 tag, UINT32 v)
{
    UINT8 raw[4];

    c2Put32(raw, v);
    c2QmiTlv(m, tag, raw, 4u);
}

static void c2QmiTlvStr(C2QmiBuf *m, UINT8 tag, const char *s)
{
    UINT8 raw[130];
    const UINT32 n = (UINT32)std::strlen(s);

    raw[0] = (UINT8)n;
    std::memcpy(raw + 1u, s, n);
    c2QmiTlv(m, tag, raw, (UINT16)(n + 1u));
}

/* The result TLV every response carries: {result:2, error:2}. */
static void c2QmiResult(C2QmiBuf *m, UINT16 result, UINT16 error)
{
    UINT8 raw[4];

    c2Put16(raw, result);
    c2Put16(raw + 2u, error);
    c2QmiTlv(m, 0x02u, raw, 4u);
}

static UINT32 c2QmiFinish(C2QmiBuf *m)
{
    c2Put16(m->raw + 5u, (UINT16)(m->pos - 7u));
    return m->pos;
}

/* The device reaches the arena as one linear IOVA range -- dmaBase + offset -- because Phase C-1
 * publishes unit i at dmaBase + i * unitBytes. The host holds it as `c2ArenaCount` separate blocks that
 * are not adjacent (that is the whole point of the ladder), so a host pointer can only be derived per
 * unit. This is that translation. Every caller passes the *start* of a range that fits inside one unit
 * (the context block, the IPCR region, one ring element, one buffer), so the returned pointer stays
 * linear; the unit table is Phase B's own arenaVa[], so the model reads the memory the run really got. */
static UINT8 *c2ArenaHost(FakeDev *f, UINT64 off)
{
    if ((f->c2ArenaVa == nullptr) || (f->c2ArenaCount == 0u) || (f->c2ArenaSegBytes == 0u)) {
        return nullptr;
    }
    const UINT64 seg = off / (UINT64)f->c2ArenaSegBytes;

    if (seg >= (UINT64)f->c2ArenaCount) {
        return nullptr;
    }
    volatile UINT32 *unit = f->c2ArenaVa[seg];

    if (unit == nullptr) {
        return nullptr;
    }
    UINT8 *base = reinterpret_cast<UINT8 *>(
        const_cast<UINT32 *>(const_cast<const volatile UINT32 *>(unit)));

    return base + (off - (seg * (UINT64)f->c2ArenaSegBytes));
}

/* Posts one event element on ring `ring` and advances the device's own write pointer (ctx+28), which
 * is the only pointer the device owns. The host's read pointer starts at it and chases it. */
static void c2PostEvent(FakeDev *f, UINT32 ring, UINT64 ptr, UINT32 dword0, UINT32 dword1)
{
    if ((f->c2Ctx == nullptr) || (ring >= DAGU_WIFI_MHI_EV_RINGS)) {
        return;
    }
    const UINT32 evOff = daguWifiMhiCtxEvOff() + (ring * DAGU_WIFI_MHI_CTX_BYTES);
    const UINT64 base = f->c2CtxDma + daguWifiMhiErRingOff(ring);
    const UINT32 bytes = daguWifiMhiErBytes(ring);
    UINT64 rp = 0u;

    std::memcpy(&rp, f->c2Ctx + evOff + 28u, 8u);
    if ((rp < base) || (rp >= (base + bytes))) {
        rp = base;
    }
    const UINT32 at = daguWifiMhiErRingOff(ring) + (UINT32)(rp - base);

    std::memcpy(f->c2Ctx + at + 0u, &ptr, 8u);
    std::memcpy(f->c2Ctx + at + 8u, &dword0, 4u);
    std::memcpy(f->c2Ctx + at + 12u, &dword1, 4u);
    const UINT64 next = ((at + 16u + 16u) > (daguWifiMhiErRingOff(ring) + bytes))
                            ? base
                            : (rp + 16u);
    std::memcpy(f->c2Ctx + evOff + 28u, &next, 8u);
}

/* Delivers one QRTR packet to the host the way the chip does: into the next DL buffer that a queued
 * transfer TRE points at, then a transfer event naming that TRE. The host re-queues the buffer. */
static BOOL c2PostPacket(FakeDev *f, const UINT8 *pkt, UINT32 bytes)
{
    UINT8 *dlRing = c2ArenaHost(f, DAGU_WIFI_C2_IPCR_OFF + DAGU_WIFI_C2_IPCR_DL_RING_OFF);

    if ((f->c2Ctx == nullptr) || (dlRing == nullptr) || (bytes > DAGU_WIFI_C2_IPCR_BUF_BYTES)) {
        return false;
    }
    const UINT32 slot = f->c2DlSlot % DAGU_WIFI_C2_IPCR_DL_BUFS;

    f->c2DlSlot++;
    UINT64 bufDma = 0u;

    std::memcpy(&bufDma, dlRing + (slot * DAGU_WIFI_C2_TRE_BYTES), 8u);
    if ((bufDma < f->c2Base) || ((bufDma - f->c2Base) >= (UINT64)DAGU_WIFI_C2_ARENA_BYTES)) {
        return false;
    }
    const UINT64 bufOff = bufDma - f->c2Base;
    UINT8 *buf = c2ArenaHost(f, bufOff);

    if ((buf == nullptr) || ((bufOff + bytes) > (UINT64)DAGU_WIFI_C2_ARENA_BYTES)) {
        return false;
    }
    std::memcpy(buf, pkt, bytes);
    const UINT32 dword0 = bytes & 0xFFFFu;
    const UINT32 dword1 = (DAGU_WIFI_C2_MHI_CH_DL << 24) | (0x22u << 16);

    c2PostEvent(f, 1u, f->c2Base + DAGU_WIFI_C2_IPCR_OFF + DAGU_WIFI_C2_IPCR_DL_RING_OFF +
                           (UINT64)(slot * DAGU_WIFI_C2_TRE_BYTES),
                dword0, dword1);
    f->c2TxEvents++;
    return true;
}

/* QRTR control payload for HELLO / NEW_SERVER: qrtr_ctrl_pkt, cmd first, then four dwords. */
static UINT32 c2CtrlPayload(UINT8 *out, UINT32 cmd, UINT32 a, UINT32 b, UINT32 c, UINT32 d)
{
    c2Put32(out + 0u, cmd);
    c2Put32(out + 4u, a);
    c2Put32(out + 8u, b);
    c2Put32(out + 12u, c);
    c2Put32(out + 16u, d);
    return 20u;
}

static void c2AnswerHello(FakeDev *f)
{
    UINT8 ctrl[20];
    UINT8 pkt[128];

    (VOID)c2CtrlPayload(ctrl, 2u, 0u, 0u, 0u, 0u);   /* QRTR_TYPE_HELLO */
    UINT32 n = c2Qrtr(pkt, sizeof(pkt), 2u, C2_QLFW_NODE, 0xFFFFFFFEu, C2_QCLI_NODE,
                      0xFFFFFFFEu, 0u, ctrl, 20u);

    (VOID)c2PostPacket(f, pkt, n);
    if (f->c2DuplicateHello) {
        (VOID)c2PostPacket(f, pkt, n);
    }
    if (!f->c2NoNewServer) {
        (VOID)c2CtrlPayload(ctrl, 4u, C2_QWLFW_SVC, 0u, C2_QLFW_NODE, C2_QLFW_PORT);
        n = c2Qrtr(pkt, sizeof(pkt), 4u, C2_QLFW_NODE, 0xFFFFFFFEu, 0xFFFFFFFFu, 0xFFFFFFFEu, 0u,
                   ctrl, 20u);
        (VOID)c2PostPacket(f, pkt, n);
    }
    /* One DATA packet with confirm_rx set, addressed to a port this driver does not own (0x4002: another
     * QRTR client). confirm_rx is the endpoint's "my TX credit is spent" mark and the ack it asks for is
     * owed whatever port the payload was for, so C-2 has to answer this one too -- see the reference,
     * J716fWcnProbe.cpp:2867-2872, which gates on the packet type and on nothing else. A driver that
     * narrows the ack to its own port leaks this credit and eventually stops the endpoint for good. */
    if (f->c2ForeignConfirmRx) {
        UINT8 data[7];

        /* Exactly once: this endpoint answers *every* HELLO whose destination port is the control port,
         * and the host's own HELLO reply looks like one, so c2AnswerHello() runs twice per boot. The
         * extra control packets are ignored by the driver; a second copy of this one would be a second
         * unacked credit and would make the confirm/resume counts say two. */
        f->c2ForeignConfirmRx = false;
        for (UINT32 i = 0u; i < sizeof(data); i++) {
            data[i] = 0u;
        }
        data[0] = 0x04u;                       /* an IND the driver will not decode: the port is not its own */
        data[3] = 0x35u;                       /* msg_id 0x0035, arbitrary */
        n = c2Qrtr(pkt, sizeof(pkt), 1u, C2_QLFW_NODE, C2_QLFW_PORT, C2_QCLI_NODE, 0x4002u, 1u, data,
                   sizeof(data));
        (VOID)c2PostPacket(f, pkt, n);
    }
}

/* Builds the response to `msgId` (and, where the transaction is a handshake, posts the indication that
 * follows it). Returns the QRTR bytes posted, 0 when the request is one the endpoint never answers. */
static UINT32 c2AnswerQmi(FakeDev *f, UINT16 msgId, UINT16 txn, const UINT8 *tlvs, UINT32 tlvBytes)
{
    C2QmiBuf qmi;
    UINT8 pkt[8192 + 64];

    switch (msgId) {
    case 0x0020u:   /* IND_REGISTER_REQ */
        c2QmiBegin(&qmi, 0x02u, txn, msgId);
        c2QmiResult(&qmi, f->c2QmiRefuseIndReg ? 1u : 0u, 0u);
        break;
    case 0x0034u: { /* HOST_CAP_REQ: answer, then ask for memory (the firmware's own order) */
        UINT8 req[64];
        UINT32 reqLen = 0u;

        c2QmiBegin(&qmi, 0x02u, txn, msgId);
        c2QmiResult(&qmi, 0u, 0u);
        const UINT32 respLen = c2QmiFinish(&qmi);
        UINT32 n = c2Qrtr(pkt, sizeof(pkt), 1u, C2_QLFW_NODE, C2_QLFW_PORT, C2_QCLI_NODE,
                          C2_QCLI_PORT, 0u, qmi.raw, respLen);

        (VOID)c2PostPacket(f, pkt, n);
        /* REQUEST_MEM_IND: {count, count x {size:4, type:4, cfg_len:1}} under TLV 0x01. */
        req[reqLen++] = (UINT8)f->c2MemSegsAsked;
        for (UINT32 i = 0u; i < f->c2MemSegsAsked; i++) {
            c2Put32(req + reqLen, (i == 0u) ? f->c2MemRequestBytes : 884736u);
            reqLen += 4u;
            c2Put32(req + reqLen, i);   /* type 0 = DDR, 1 = CALDB */
            reqLen += 4u;
            req[reqLen++] = 0u;         /* cfg_len */
        }
        c2QmiBegin(&qmi, 0x04u, 0u, 0x0035u);
        c2QmiTlv(&qmi, 0x01u, req, (UINT16)reqLen);
        const UINT32 indLen = c2QmiFinish(&qmi);

        n = c2Qrtr(pkt, sizeof(pkt), 1u, C2_QLFW_NODE, C2_QLFW_PORT, C2_QCLI_NODE, C2_QCLI_PORT, 0u,
                   qmi.raw, indLen);
        (VOID)c2PostPacket(f, pkt, n);
        return respLen;
    }
    case 0x0036u:   /* RESPOND_MEM_REQ: record the addresses, answer, then FW_MEM_READY */
        f->c2MemCount = 0u;
        if ((tlvBytes >= 3u) && (tlvs[0] == 0x01u)) {
            const UINT32 tlvLen = (UINT32)c2Get16(tlvs + 1u);
            const UINT32 count = tlvs[3];

            for (UINT32 i = 0u; (i < count) && (i < 4u) &&
                                 ((4u + ((i + 1u) * 17u)) <= (tlvLen + 3u)); i++) {
                f->c2MemAddr[i] = c2Get64(tlvs + 4u + (i * 17u));
                f->c2MemCount++;
            }
        }
        c2QmiBegin(&qmi, 0x02u, txn, msgId);
        c2QmiResult(&qmi, 0u, 0u);
        break;
    case 0x0024u: { /* CAP_REQ: the numbers the design's step 9 records */
        c2QmiBegin(&qmi, 0x02u, txn, msgId);
        c2QmiResult(&qmi, 0u, 0u);
        c2QmiTlvU32(&qmi, 0x10u, 0x00100100u);   /* chip id */
        {
            UINT8 chip[8];

            c2Put32(chip, 0x00100100u);
            c2Put32(chip + 4u, 0x00000002u);
            c2QmiTlv(&qmi, 0x10u, chip, 8u);
        }
        c2QmiTlvU32(&qmi, 0x11u, 0x000000FFu);
        c2QmiTlvU32(&qmi, 0x12u, 0x00000123u);
        {
            UINT8 fw[6];

            c2Put32(fw, DAGU_WIFI_C2_FW_VERSION_EXPECTED);
            fw[4] = 1u;            /* QMI_STRING length */
            fw[5] = 'T';
            c2QmiTlv(&qmi, 0x13u, fw, 6u);
        }
        if (f->c2RawBuildId) {
            /* The same field without the 1-byte QMI_STRING prefix, which is how the reference's table
             * reads it (J716fMhiQrtr.c:245-249): the driver has to accept both spellings of 0x14. */
            c2QmiTlv(&qmi, 0x14u, reinterpret_cast<const UINT8 *>("DAGU-C2-TEST"), 12u);
        } else {
            c2QmiTlvStr(&qmi, 0x14u, "DAGU-C2-TEST");
        }
        c2QmiTlvU8(&qmi, 0x15u, 2u);
        break;
    }
    case 0x0025u: { /* BDF_DOWNLOAD_REQ */
        if (f->c2QmiRefuseBdf) {
            c2QmiBegin(&qmi, 0x02u, txn, msgId);
            c2QmiResult(&qmi, 1u, 0x10u);
            break;
        }
        f->c2BdfChunks++;
        c2QmiBegin(&qmi, 0x02u, txn, msgId);
        c2QmiResult(&qmi, 0u, 0u);
        break;
    }
    case 0x003Cu: { /* M3_INFO_REQ: record the address, answer, then FW_INIT_DONE */
        if ((tlvs != nullptr) && (tlvBytes >= 3u) && (tlvs[0] == 0x01u)) {
            const UINT32 len = (UINT32)c2Get16(tlvs + 1u);

            if (len >= 8u) {
                f->c2M3Addr = c2Get64(tlvs + 3u);
            }
        }
        for (UINT32 i = 0u; (i + 3u) <= tlvBytes;) {
            const UINT32 len = (UINT32)c2Get16(tlvs + i + 1u);

            if ((tlvs[i] == 0x02u) && (len >= 4u)) {
                f->c2M3Bytes = c2Get32(tlvs + i + 3u);
            }
            i += 3u + len;
        }
        c2QmiBegin(&qmi, 0x02u, txn, msgId);
        c2QmiResult(&qmi, 0u, 0u);
        const UINT32 respLen = c2QmiFinish(&qmi);
        UINT32 n = c2Qrtr(pkt, sizeof(pkt), 1u, C2_QLFW_NODE, C2_QLFW_PORT, C2_QCLI_NODE,
                          C2_QCLI_PORT, 0u, qmi.raw, respLen);

        (VOID)c2PostPacket(f, pkt, n);
        if (!f->c2NoInitDone) {
            c2QmiBegin(&qmi, 0x04u, 0u, 0x0038u);
            c2QmiResult(&qmi, 0u, 0u);
            const UINT32 indLen = c2QmiFinish(&qmi);

            n = c2Qrtr(pkt, sizeof(pkt), 1u, C2_QLFW_NODE, C2_QLFW_PORT, C2_QCLI_NODE, C2_QCLI_PORT,
                       0u, qmi.raw, indLen);
            (VOID)c2PostPacket(f, pkt, n);
        }
        return respLen;
    }
    case 0x0022u: { /* WLAN_MODE_REQ */
        if (f->c2NoMissionAck) {
            return 0u;
        }
        if ((tlvs != nullptr) && (tlvBytes >= 7u) && (tlvs[0] == 0x01u)) {
            f->c2Mode = c2Get32(tlvs + 3u);
        }
        c2QmiBegin(&qmi, 0x02u, txn, msgId);
        c2QmiResult(&qmi, 0u, 0u);
        break;
    }
    default:
        return 0u;
    }
    const UINT32 len = c2QmiFinish(&qmi);
    UINT32 posted = c2Qrtr(pkt, sizeof(pkt), 1u, C2_QLFW_NODE, C2_QLFW_PORT, C2_QCLI_NODE,
                           C2_QCLI_PORT, 0u, qmi.raw, len);

    if (posted != 0u) {
        (VOID)c2PostPacket(f, pkt, posted);
        /* FW_MEM_READY follows a *successful* RESPOND_MEM_REQ, which is how the reference's firmware
         * behaves and what makes the CAP_REQ step wait for the right thing. */
        if ((msgId == 0x0036u) && !f->c2NoMemReady) {
            c2QmiBegin(&qmi, 0x04u, 0u, 0x0037u);
            c2QmiResult(&qmi, 0u, 0u);
            const UINT32 readyLen = c2QmiFinish(&qmi);

            posted = c2Qrtr(pkt, sizeof(pkt), 1u, C2_QLFW_NODE, C2_QLFW_PORT, C2_QCLI_NODE,
                            C2_QCLI_PORT, 0u, qmi.raw, readyLen);
            (VOID)c2PostPacket(f, pkt, posted);
        }
    }
    (VOID)posted;
    return posted;
}

/* The UL channel's doorbell: the host queued a TRE, so read the packet it points at and answer it. */
static void c2OnUlDoorbell(FakeDev *f)
{
    UINT8 *ulRing = c2ArenaHost(f, DAGU_WIFI_C2_IPCR_OFF + DAGU_WIFI_C2_IPCR_UL_RING_OFF);

    if ((f->c2Ctx == nullptr) || (ulRing == nullptr)) {
        return;
    }
    const UINT32 chOff = (DAGU_WIFI_C2_MHI_CH_UL * DAGU_WIFI_MHI_CTX_BYTES) + 36u;
    UINT64 wp = 0u;

    std::memcpy(&wp, f->c2Ctx + chOff, 8u);
    /* The IPCR rings live in the *arena* (its byte 0x600000), not in the context block: the device
     * address is dmaBase + the arena offset, which is the one address space the firmware knows. */
    const UINT64 ringBase = f->c2Base + DAGU_WIFI_C2_IPCR_OFF + DAGU_WIFI_C2_IPCR_UL_RING_OFF;
    const UINT64 ringBytes = DAGU_WIFI_C2_IPCR_RING_BYTES;

    if ((wp < ringBase) || (wp > (ringBase + ringBytes))) {
        return;
    }
    const UINT64 treDma = (wp == ringBase) ? ((ringBase + ringBytes) - 16u) : (wp - 16u);
    UINT64 bufDma = 0u;

    /* The TRE is inside the UL ring, so it is inside the same unit as `ulRing`: the ring element is
     * read with an offset from that base rather than through a fresh translation. */
    UINT8 *tre = ulRing + (treDma - ringBase);

    std::memcpy(&bufDma, tre, 8u);
    if ((bufDma < f->c2Base) || ((bufDma - f->c2Base) >= (UINT64)DAGU_WIFI_C2_ARENA_BYTES)) {
        return;
    }
    const UINT32 bufOff = (UINT32)(bufDma - f->c2Base);
    const UINT8 *pkt = c2ArenaHost(f, bufOff);

    if (pkt == nullptr) {
        return;
    }
    const UINT32 payloadLen = c2Get32(pkt + 20u);
    const UINT32 type = c2Get32(pkt + 4u);
    const UINT32 srcPort = c2Get32(pkt + 12u);
    const UINT32 dstPort = c2Get32(pkt + 28u);

    f->c2UlPackets++;
    if ((type == 2u) && (dstPort == 0xFFFFFFFEu)) {          /* HELLO to the broadcast node */
        if (!f->c2NoHello) {
            c2AnswerHello(f);
        }
        return;
    }
    if (type == 7u) {                                        /* RESUME_TX: the flow-control ack */
        f->c2ResumeTxCount++;
        f->c2ResumeSrcPort = srcPort;
        f->c2ResumeDstPort = dstPort;
        return;   /* nothing to answer: the ack itself is the whole message */
    }
    if ((type != 1u) || (srcPort != C2_QCLI_PORT) || (dstPort != C2_QLFW_PORT)) {
        return;   /* a control packet, or another client's traffic */
    }
    if ((payloadLen < 7u) || ((payloadLen + 32u) > DAGU_WIFI_C2_IPCR_BUF_BYTES)) {
        return;
    }
    const UINT8 *qmi = pkt + 32u;
    const UINT16 msgId = c2Get16(qmi + 3u);
    const UINT16 txn = c2Get16(qmi + 1u);
    const UINT32 len = c2Get16(qmi + 5u);

    if ((7u + len) > payloadLen) {
        return;
    }
    f->c2QmiSeen++;
    if (msgId == 0x0025u) {
        /* bdf_type lives in the last TLV (0x15); record the first of each kind for the test. */
        for (UINT32 i = 7u; (i + 3u) <= (7u + len);) {
            const UINT32 tlvLen = c2Get16(qmi + i + 1u);

            if ((qmi[i] == 0x15u) && (tlvLen >= 1u)) {
                const UINT32 which = (f->c2BdfTypeSeen[0] == 0u) ? 0u : 1u;

                f->c2BdfTypeSeen[which] = qmi[i + 3u];
            }
            i += 3u + tlvLen;
        }
    }
    (VOID)c2AnswerQmi(f, msgId, txn, qmi + 7u, len);
}

/* The command ring's doorbell: START_CHAN is the only command C-2 sends, and its completion is what
 * every later step waits for. */
static void c2OnCmdDoorbell(FakeDev *f)
{
    if ((f->c2Ctx == nullptr) || (f->c2CtxDma == 0u)) {
        return;
    }
    const UINT32 cmdCtxOff = daguWifiMhiCtxCmdOff();
    UINT64 wp = 0u;

    std::memcpy(&wp, f->c2Ctx + cmdCtxOff + 36u, 8u);
    const UINT64 ringBase = f->c2CtxDma + daguWifiMhiCmdRingOff();
    const UINT64 ringBytes = (UINT64)(DAGU_WIFI_MHI_CMD_ELEMS * DAGU_WIFI_MHI_ELEM_BYTES);

    if ((wp < ringBase) || (wp > (ringBase + ringBytes))) {
        return;
    }
    const UINT64 treDma = (wp == ringBase) ? ((ringBase + ringBytes) - 16u) : (wp - 16u);
    const UINT32 treOff = daguWifiMhiCmdRingOff() + (UINT32)(treDma - ringBase);
    UINT32 dword1 = 0u;

    std::memcpy(&dword1, f->c2Ctx + treOff + 12u, 4u);
    const UINT32 chid = (dword1 >> 24) & 0xFFu;
    const UINT32 cmd = (dword1 >> 16) & 0xFFu;

    if (cmd != DAGU_WIFI_C2_MHI_CMD_START_CHAN) {
        return;
    }
    c2PostEvent(f, 0u, treDma, (UINT32)DAGU_WIFI_C2_MHI_EV_CC_SUCCESS << 24,
                (chid << 24) | (0x21u << 16));
    f->c2CmdCompletions++;
}

static VOID fakeBarWrite(FakeDev *f, UINT32 offset, UINT32 value)
{
    /* ---- Phase C-2: the IPCR endpoint's three doorbells ----------------------------------------
     * Armed only for a C-2 run: C-1 rings ERDB too (while it consumes the SBL's own events), and a
     * model that treated that as "the firmware has something to say" would answer the wrong phase. */
    if (f->c2Armed) {
        if ((offset == f->mhiChdb + (8u * DAGU_WIFI_C2_MHI_CH_UL)) ||
            ((offset == (f->mhiChdb + (8u * DAGU_WIFI_C2_MHI_CH_UL) + 4u)))) {
            if ((offset & 7u) == 0u) {
                c2OnUlDoorbell(f);
            }
            return;
        }
        if (offset == DAGU_WIFI_MHI_CRDBOFF) {
            c2OnCmdDoorbell(f);
            return;
        }
        if ((offset >= (f->mhiChdb + (8u * DAGU_WIFI_C2_MHI_CH_DL))) &&
            (offset < (f->mhiChdb + (8u * DAGU_WIFI_C2_MHI_CH_DL) + 8u))) {
            return;   /* the DL ring was fed: nothing to answer, the host is the producer */
        }
        if ((offset >= f->mhiErdb) && (offset < (f->mhiErdb + 16u))) {
            return;   /* the host acknowledging an event: the model has no further bookkeeping */
        }
    }
    if (offset == DAGU_WIFI_QCA_WINDOW_REG) {
        if (f->windowSelSticky) {
            f->qcaWindow = value & (DAGU_WIFI_QCA_WINDOW_SEL | DAGU_WIFI_QCA_WINDOW_INDEX_MASK);
        }
        return;
    }
    if (offset >= DAGU_WIFI_QCA_WINDOW_DATA) {
        if (f->qcaWindow == 0xFFFFFFFFu) {
            return;   /* no window selected: the write goes nowhere, as on the chip */
        }
        const UINT32 internal = (((f->qcaWindow & DAGU_WIFI_QCA_WINDOW_INDEX_MASK)
                                  << DAGU_WIFI_QCA_WINDOW_SHIFT) |
                                 ((offset - DAGU_WIFI_QCA_WINDOW_DATA) &
                                  DAGU_WIFI_QCA_WINDOW_OFF_MASK));
        fakeChipWrite(f, internal, value);
        return;
    }
    /* F1/F2: the chip's own PCIe core reset (internal 0x3008, below the aperture). Modelled because the
     * whole fix is about what that reset clears: the RC's command register, its bus numbers and its
     * forwarding window. A host model that keeps them makes the F1 repair unobservable. */
    if ((offset == DAGU_WIFI_QCA_REG_PCIE_SOC_GLOBAL_RST) &&
        ((value & DAGU_WIFI_QCA_PCIE_SOC_GLOBAL_RST_BIT) != 0u) && f->rpResetClearsCmd) {
        fakeMemWrite(f, DAGU_WIFI_WIN_DBI, DAGU_WIFI_DBI_COMMAND, 0u);
        fakeMemWrite(f, DAGU_WIFI_WIN_DBI, DAGU_WIFI_DBI_BUS_NUMBERS, 0u);
        fakeMemWrite(f, DAGU_WIFI_WIN_DBI, DAGU_WIFI_DBI_MEM_BASE_LIMIT, 0u);
    }
    /* C1-4's readback proof, from the refusal side: the three transfer registers accept nothing, so the
     * values the run reads back are 0. The run must stop before the doorbell and name the words. */
    if (f->bhieAddrSticky &&
        ((offset == f->mhiBhie + DAGU_WIFI_BHIE_TXVECADDR_HI) ||
         (offset == f->mhiBhie + DAGU_WIFI_BHIE_TXVECADDR_LO) ||
         (offset == f->mhiBhie + DAGU_WIFI_BHIE_TXVECSIZE))) {
        return;
    }
    fakeMemWrite(f, DAGU_WIFI_WIN_BAR0, offset, value);
    if (offset == DAGU_WIFI_MHI_CTRL) {
        if (f->mhiCtrlStuckReset && ((value & DAGU_WIFI_MHI_CTRL_RESET) != 0u)) {
            f->mhiCtrl = value;          /* RESET stays set: chipPowerUp's criterion then fails */
            return;
        }
        f->mhiCtrl = value & ~DAGU_WIFI_MHI_CTRL_RESET;   /* RESET is self-clearing */
        const UINT32 state = (value >> DAGU_WIFI_MHI_STATE_SHIFT) & 0xFFu;
        if (state == DAGU_WIFI_MHI_STATE_M0) {
            f->pcStage = 2u;
            if (!f->eeNeverSbl) {
                f->bhiExecEnv = DAGU_WIFI_BHI_EE_SBL;
                if (f->erEventOnM0 && (f->erEventCtxVa != nullptr) && (f->erEventCtxDma != 0u)) {
                    /* The SBL's own "I am up" event: the read pointer it owns moves one element past the
                     * base and an EE descriptor lands at the ring's first slot (mhi_internal.h:292,
                     * :340-346 -- 16-byte TRE, type in dword1[23:16], EXECENV in dword0[31:24]). This
                     * is the event Linux waits for, so the run must consume it (`er=1/1`) and use it
                     * instead of the settle window. */
                    const UINT32 evOff = daguWifiMhiCtxEvOff();
                    const UINT32 ringOff = daguWifiMhiErRingOff(0u);
                    const UINT64 rp = f->erEventCtxDma + ringOff + DAGU_WIFI_MHI_ELEM_BYTES;
                    const UINT32 dword0 = (UINT32)DAGU_WIFI_BHI_EE_SBL << 24;
                    const UINT32 dword1 = DAGU_WIFI_MHI_EV_TYPE_EE << 16;

                    std::memcpy(f->erEventCtxVa + evOff + 28u, &rp, 8u);
                    std::memcpy(f->erEventCtxVa + ringOff + 8u, &dword0, 4u);
                    std::memcpy(f->erEventCtxVa + ringOff + 12u, &dword1, 4u);
                }
            }
        }
        return;
    }
    if (offset == f->mhiBhi + DAGU_WIFI_BHI_STATUS) {
        /* The sequence's own "clear before transfer" write. `bhiStatusStuck` models a register that
         * refuses it, which is the only way the host can tell a real readback from the constant 0 the
         * record used to carry (F5). */
        if (f->bhiStatusStuck == 0u) {
            f->bhiStatus = value;
        }
        return;
    }
    if (offset == f->mhiBhi + DAGU_WIFI_BHI_IMGTXDB) {
        f->bhiStatusStuck = 0u;   /* ringing the doorbell supersedes the stale-clear model */
        /* D4's subject: the PBL takes the doorbell and its first fetch faults. C1-1 sampled the
         * SMMU before this, so a record that never re-samples would report "no fault" for a chip
         * that has one -- the observability hole the failure line used to have. */
        if (f->doorbellFault != 0u) {
            const UINT32 cbPage = fakeCbBase(f) + (f->smmuRouteCb * DAGU_WIFI_PT_PAGE_BYTES);

            fakeMemWrite(f, DAGU_WIFI_WIN_SMMU, cbPage + DAGU_WIFI_SMMU_CB_FSR, f->doorbellFault);
            fakeMemWrite(f, DAGU_WIFI_WIN_SMMU, cbPage + DAGU_WIFI_SMMU_CB_FAR, f->doorbellFar);
            f->gfsr = f->doorbellGfsr;
        }
        if (f->deadAfterDoorbell != 0u) {
            /* The core reset right after the doorbell: the block answers nothing for N polls, then
             * comes back with the completion the chip had already produced. The normal path below
             * still runs, so the *completion* is armed and only the visibility of it is delayed. */
            f->statusDeadReads = f->deadAfterDoorbell;
            f->deadAfterDoorbell = 0u;
        }
        if (f->sblError) {
            f->bhiStatus = 0xC0000000u;
            f->bhiErrCode = 0x00000011u;
        } else if (!f->sblNeverCompletes) {
            f->bhiStatus = 0x80000000u | (value & DAGU_WIFI_BHI_SEQ_MASK);
            f->pcStage = 1u;
            if (!f->neverReady) {
                f->mhiStatus = DAGU_WIFI_MHI_STATUS_READY;
            }
        }
        return;
    }
    if (offset == f->mhiBhie + DAGU_WIFI_BHIE_TXVECDB) {
        if (value == 0u) {
            /* chipPowerUp's clear of the four BHIe words (J716fWcnProbe.cpp:1683-1689), not a
             * handover: the sequence number is the payload, and 0 is not one. Treating this as a
             * doorbell made the fake hand the AMSS to a run that never reached C1-4. */
            return;
        }
        /* The requirement, made observable: a doorbell rung at an environment that is not the SBL is a
         * doorbell nobody answers. Counted, so a test can assert it never happened. */
        if (f->bhiExecEnv != DAGU_WIFI_BHI_EE_SBL) {
            f->bhieEarlyDoorbells++;
        }
        if (f->bhieError) {
            f->bhieStatus = 0xC0000000u;
        } else if (!f->bhieNeverCompletes) {
            f->bhieStatus = 0x80000000u | (value & DAGU_WIFI_BHI_SEQ_MASK);
            f->pcStage = 3u;
            if (!f->eeNeverAmss) {
                f->bhiExecEnv = DAGU_WIFI_BHI_EE_AMSS;
            }
        }
        return;
    }
}

static VOID fakeWrite32(VOID *ctx, volatile UINT32 *base, UINT32 offset, UINT32 value)
{
    FakeDev *f = static_cast<FakeDev *>(ctx);
    const UINT32 window = fakeWindowOf(f, base);

    fakeRecord(f, kEvWrite, window, offset, value, 0u);
    if (window == kNoWindow) {
        return;
    }

    /* PARF BDF->SID table: plain SRAM. `bdfTableSticky == FALSE` models the one remaining way for
     * the stage to fail -- the slot accepts nothing and the readback still shows the old value. */
    if ((window == DAGU_WIFI_WIN_PARF) &&
        (offset >= DAGU_WIFI_PARF_BDF_TO_SID_TABLE) &&
        (offset < (DAGU_WIFI_PARF_BDF_TO_SID_TABLE +
                   4u * DAGU_WIFI_PARF_BDF_TO_SID_SLOTS))) {
        if (f->bdfTableSticky) {
            fakeMemWrite(f, window, offset, value);
        }
        return;
    }

    /* ---- Phase C: the endpoint's own register file. A BAR0 write either selects a chip window (and
     * then lands inside it), or is a host-side MHI/BHI/BHIe register whose side effect *is* the boot
     * progression -- the doorbells, the READY bit and the execution environment moving on. */
    if (window == DAGU_WIFI_WIN_BAR0) {
        UINT32 windowOffset = offset;

        /* The same translation the read side does: a mapping made from the raw config dword moves
         * every BAR0 write four bytes high, which is exactly how the window select misses 0x310C. */
        if (!fakeBar0Offset(f, offset, &windowOffset)) {
            return;
        }
        fakeBarWrite(f, windowOffset, value);
        return;
    }

    /* F1/F2: the RC's own config space. `rpCmdSticky` is the refusal shape -- the write lands nowhere
     * and the readback still shows what was there, which is what a mapping fault or a core held in
     * reset produces, and the run has to fail on it rather than arm the endpoint. */
    if (window == DAGU_WIFI_WIN_DBI) {
        if ((offset == DAGU_WIFI_DBI_COMMAND) && f->rpCmdSticky) {
            return;
        }
        fakeMemWrite(f, window, offset, value);
        return;
    }
    /* ---- Phase B models. Each returns after doing (or deliberately not doing) the store, so the
     * generic register array below never sees the writes that have their own semantics. */
    if (window == DAGU_WIFI_WIN_CFG) {
        if (offset == DAGU_WIFI_CFG_BAR0) {
            if (value == 0xFFFFFFFFu) {
                f->barSizePending = true;   /* sizing probe: next read answers the mask */
            } else if (f->barSticks) {
                f->cfgBar0 = value;
            }
            return;
        }
        if (offset == DAGU_WIFI_CFG_BAR0_HIGH) {
            f->cfgBar0High = value;
            return;
        }
        if (offset == DAGU_WIFI_CFG_COMMAND) {
            if (!f->cmdSticky) {
                f->command = value & 0xFFFFu;
            }
            /* Arming the endpoint is what lets it write host memory, so a real mapping hole shows up
             * here and not before: latch `busMasterFault` into the routed bank's FSR, i.e. after
             * C1-1's clear and before its readback. */
            if (!f->cmdSticky && (f->busMasterFault != 0u) &&
                ((value & DAGU_WIFI_DBI_COMMAND_BUS_MASTER) != 0u)) {
                fakeMemWrite(f, DAGU_WIFI_WIN_SMMU,
                             fakeCbBase(f) + (f->smmuRouteCb * DAGU_WIFI_PT_PAGE_BYTES) +
                                 DAGU_WIFI_SMMU_CB_FSR,
                             f->busMasterFault);
            }
            return;
        }
        if (f->aspmSticky && (offset == f->pcieCapOff + DAGU_WIFI_PCIE_CAP_LINK_CTRL)) {
            return;   /* the endpoint refuses to drop L0s/L1 */
        }
        if (f->msiAddrSticky && (offset == f->msiCapOff + DAGU_WIFI_MSI_CAP_ADDR)) {
            return;
        }
    } else if (window == DAGU_WIFI_WIN_SMMU) {
        if (offset == DAGU_WIFI_SMMU_ACR) {
            if (!f->cacheLockSticky) {
                f->smmuAcr = value;
            }
            return;
        }
        if ((offset >= DAGU_WIFI_SMMU_SMR_BASE) && (offset < DAGU_WIFI_SMMU_S2CR_BASE)) {
            if ((value & DAGU_WIFI_SMMU_SMR_VALID) != 0u) {
                if (f->smrNeverSticks || (f->smrLostWrites > 0u)) {
                    if (f->smrLostWrites > 0u) {
                        f->smrLostWrites--;
                    }
                    fakeMemWrite(f, window, offset, 0u);
                    return;
                }
            }
            fakeMemWrite(f, window, offset, value);
            return;
        }
        if ((offset >= DAGU_WIFI_SMMU_S2CR_BASE) && (offset < DAGU_WIFI_SMMU_CBAR_BASE)) {
            /* Which bank the route points at. The model has no other way to know which context bank
             * Phase B leased, and the BUS_MASTER latch above has to land in that one. */
            f->smmuRouteCb = value & DAGU_WIFI_SMMU_S2CR_CBNDX_MASK;
            fakeMemWrite(f, window, offset, value);
            return;
        }
        if (offset == DAGU_WIFI_SMMU_TLBIALLNSNH) {
            return;   /* write-only invalidate, no state to keep */
        }
        if ((offset & 0xFFFu) == DAGU_WIFI_SMMU_CB_FSR) {
            /* Write-1-to-clear: clearing a fault must leave 0, not the ones that were written. */
            fakeMemWrite(f, window, offset, fakeMemRead(f, window, offset) & ~value);
            return;
        }
        /* A bank that refuses to *enable*: the M-setting write is dropped while the SCTLR=0 baseline
         * still lands, so the configuration check passes and the post-enable check is what fails --
         * the realistic shape, and the one that exercises the second sweep. */
        if (f->smmuCbSctlrStuckM && ((value & DAGU_WIFI_SMMU_CB_SCTLR_M) != 0u) &&
            (offset >= fakeCbBase(f)) && ((offset & 0xFFFu) == DAGU_WIFI_SMMU_CB_SCTLR)) {
            return;
        }
        fakeMemWrite(f, window, offset, value);
        return;
    } else if (window == DAGU_WIFI_WIN_TBU) {
        if (offset == DAGU_WIFI_TBU_HALT_REG) {
            if ((value & DAGU_WIFI_TBU_HALT_BIT) != 0u) {
                if (!f->tbuHalted) {
                    f->tbuHalted = true;
                    f->tbuHalts++;
                }
            } else {
                f->tbuHalted = false;
            }
        }
        return;
    } else if ((window == DAGU_WIFI_WIN_ATU) &&
               (offset == daguWifiIatuRegOffset(1u, DAGU_WIFI_ATU_CR2)) &&
               !f->atuRegion1Sticks) {
        fakeMemWrite(f, window, offset, value & ~DAGU_WIFI_ATU_REGION_ENABLE);
        return;
    }

    if ((window == DAGU_WIFI_WIN_ATU) && (offset == DAGU_WIFI_ATU_CR2) && !f->iatuSticks) {
        fakeMemWrite(f, window, offset, value & ~DAGU_WIFI_ATU_REGION_ENABLE);
        return;
    }
    fakeMemWrite(f, window, offset, value);

    if (window == DAGU_WIFI_WIN_GCC) {
        if (offset == DAGU_WIFI_GDSC_GCC_OFFSET) {
            if ((value & DAGU_WIFI_GDSC_SW_COLLAPSE) == 0u) {
                f->gdscPowered = true;
                f->gdscReads = f->gdscPollDelay;
            } else {
                f->gdscPowered = false;
            }
        } else if (offset == DAGU_WIFI_GCC_APCS_GPLL_ENA_VOTE) {
            if ((value & DAGU_WIFI_GCC_GPLL0_VOTE) != 0u) {
                f->gpllLocked = 1u;
            }
        }
    } else if (window == DAGU_WIFI_WIN_TLMM) {
        const UINT32 perstCtl = DAGU_WIFI_GPIO_PCIE0_PERST * DAGU_WIFI_TLMM_GPIO_STRIDE;
        if (offset == perstCtl + DAGU_WIFI_TLMM_REG_IO) {
            const BOOL high = (value & 2u) != 0u;
            if (high && !f->perstHigh) {
                f->perstUs = f->nowUs;
            }
            f->perstHigh = high;
        }
    } else if ((window == DAGU_WIFI_WIN_PARF) && (offset == DAGU_WIFI_PARF_LTSSM)) {
        if (((value & DAGU_WIFI_PARF_LTSSM_ENABLE) != 0u) && !f->ltssmEnabled) {
            f->ltssmEnabled = true;
            f->ltssmUs = f->nowUs;
        }
    }
}

static VOID fakeDelayUs(VOID *ctx, UINT32 us)
{
    FakeDev *f = static_cast<FakeDev *>(ctx);

    f->nowUs += us;
}

static VOID fakeSleepMs(VOID *ctx, UINT32 ms)
{
    FakeDev *f = static_cast<FakeDev *>(ctx);

    f->nowUs += (UINT64)ms * 1000u;
}

/* A physical-address mask permits any block whose address bits *above* the page offset fit inside
 * it; the offset itself is always free (that is how XNU's inTaskWithPhysicalMask reads the same
 * word). Comparing the raw address against ~mask instead would refuse every block, because ~mask
 * has the page bits set. */
static BOOL fakeMaskFits(UINT64 pa, UINT32 bytes, UINT64 mask)
{
    const UINT64 pageMask = (UINT64)DAGU_WIFI_PT_PAGE_BYTES - 1u;

    if (bytes == 0u) {
        return false;
    }
    return ((((pa & ~pageMask) & ~mask) == 0u) &&
            ((((pa + (UINT64)bytes - 1u) & ~pageMask) & ~mask) == 0u));
}

static BOOL fakeAllocDma(VOID *ctx, UINT32 bytes, UINT32 align, UINT64 physMask, UINT64 *pa,
                        volatile UINT32 **va)
{
    FakeDev *f = static_cast<FakeDev *>(ctx);
    void *mem;
    UINT64 base;

    f->dmaAllocAttempts++;
    f->dmaLastMask = physMask;
    if ((f->dmaAllocCount >= f->dmaFailAfter) || (f->dmaCount >= kFakeDmaSlots) ||
        (pa == nullptr) || (va == nullptr) || (bytes == 0u)) {
        return false;
    }
    /* Fragmentation: on a booted 6 GiB machine the largest free contiguous run is a property of the
     * machine, not of the request. A request bigger than it cannot be served however the mask looks
     * -- this is the refusal `IOMallocContiguous(8 MiB, 2 MiB)` kept getting. */
    if ((f->dmaMaxBlock != 0u) && (bytes > f->dmaMaxBlock)) {
        return false;
    }
    if ((f->dmaMaxLive != 0u) && (f->dmaCount >= f->dmaMaxLive)) {
        return false;   /* the machine has no more free blocks, whatever their size */
    }
    base = f->dmaNextPa;
    if ((align > 1u) && ((base & (UINT64)(align - 1u)) != 0u)) {
        base = (base + (UINT64)align - 1u) & ~((UINT64)align - 1u);
    }
    if (f->dmaHighFirst && (bytes == DAGU_WIFI_DMA_BYTES)) {
        base = f->dmaHighPa;     /* above the 4 GiB stage-1 VA limit (or, in one test, past the OAS) */
        f->dmaHighFirst = false;
    } else {
        f->dmaNextPa = base + (UINT64)bytes + 0x10000ULL;
    }
    /* The bound is enforced the way contigmalloc enforces it: a block whose first or last byte is
     * outside the mask is simply not returned. dmaIgnoreMask turns that off, which is how a HAL that
     * ignores the bound is simulated -- the run is then the only thing standing between such a block
     * and a page table that lies about where it points. */
    if (!f->dmaIgnoreMask && !fakeMaskFits(base, bytes, physMask)) {
        return false;
    }
    mem = std::calloc((bytes != 0u) ? bytes : 4u, 1u);
    if (mem == nullptr) {
        return false;
    }
    f->dmaVa[f->dmaCount] = mem;
    f->dmaPa[f->dmaCount] = base;
    f->dmaBytes[f->dmaCount] = bytes;
    f->dmaCount++;
    f->dmaAllocCount++;
    *pa = base;
    *va = reinterpret_cast<volatile UINT32 *>(mem);
    /* value carries the mask width (32 or 36) so a test can assert the low-window-first order. */
    fakeRecord(f, kEvAlloc, kNoWindow, bytes, daguWifiDmaMaskBits(physMask), base);
    return true;
}

static VOID fakeFreeDma(VOID *ctx, volatile UINT32 *va, UINT32 bytes)
{
    FakeDev *f = static_cast<FakeDev *>(ctx);
    void *addr = const_cast<void *>(static_cast<const volatile void *>(va));

    for (UINT32 i = 0u; i < f->dmaCount; i++) {
        if (f->dmaVa[i] != addr) {
            continue;
        }
        std::free(f->dmaVa[i]);
        for (UINT32 j = i + 1u; j < f->dmaCount; j++) {
            f->dmaVa[j - 1u] = f->dmaVa[j];
            f->dmaPa[j - 1u] = f->dmaPa[j];
            f->dmaBytes[j - 1u] = f->dmaBytes[j];
        }
        f->dmaCount--;
        f->dmaVa[f->dmaCount] = nullptr;
        f->dmaPa[f->dmaCount] = 0u;
        f->dmaBytes[f->dmaCount] = 0u;
        f->dmaFreeCount++;
        fakeRecord(f, kEvFree, kNoWindow, bytes, 0u, 0u);
        return;
    }
}

static VOID fakeFlush(VOID *ctx, UINT64 pa, UINT32 bytes)
{
    FakeDev *f = static_cast<FakeDev *>(ctx);

    f->flushCount++;
    fakeRecord(f, kEvFlush, kNoWindow, bytes, 0u, pa);
}

static BOOL fakeMapWc(VOID *ctx, UINT32 window, UINT64 phys, UINT32 size, volatile UINT32 **va)
{
    FakeDev *f = static_cast<FakeDev *>(ctx);

    if (!fakeMap(ctx, window, phys, size, va)) {
        return false;
    }
    f->wcMapCount++;
    return true;
}

static VOID fakeHalInit(DaguWifiHal *hal, FakeDev *f)
{
    hal->ctx = f;
    hal->map = fakeMap;
    hal->unmap = fakeUnmap;
    hal->read32 = fakeRead32;
    hal->write32 = fakeWrite32;
    hal->delayUs = fakeDelayUs;
    hal->sleepMs = fakeSleepMs;
    hal->flush = fakeFlush;
    hal->allocDma = fakeAllocDma;
    hal->freeDma = fakeFreeDma;
    hal->mapWc = fakeMapWc;
}

/* ---------------------------------------------------------------------------------------------
 * Event-log queries.
 */

static INT32 findEvent(const FakeDev &f, UINT32 kind, UINT32 window, UINT32 offset,
                       BOOL matchValue, UINT32 value)
{
    for (UINT32 i = 0u; i < f.eventCount; i++) {
        const Event &e = f.events[i];
        if ((e.kind == kind) && (e.window == window) && (e.offset == offset) &&
            (!matchValue || (e.value == value))) {
            return (INT32)i;
        }
    }
    return -1;
}

static UINT32 countKind(const FakeDev &f, UINT32 kind)
{
    UINT32 n = 0u;

    for (UINT32 i = 0u; i < f.eventCount; i++) {
        if (f.events[i].kind == kind) {
            n++;
        }
    }
    return n;
}

static UINT32 countEvents(const FakeDev &f, UINT32 kind, UINT32 window)
{
    UINT32 n = 0u;

    for (UINT32 i = 0u; i < f.eventCount; i++) {
        if ((f.events[i].kind == kind) && (f.events[i].window == window)) {
            n++;
        }
    }
    return n;
}

/* Returns the offset of the nth write to `window`, or kNoIndex. */
static UINT32 nthWriteOffset(const FakeDev &f, UINT32 window, UINT32 n)
{
    UINT32 seen = 0u;

    for (UINT32 i = 0u; i < f.eventCount; i++) {
        const Event &e = f.events[i];
        if ((e.kind == kEvWrite) && (e.window == window)) {
            if (seen == n) {
                return e.offset;
            }
            seen++;
        }
    }
    return kNoIndex;
}

static UINT32 nthWriteValue(const FakeDev &f, UINT32 window, UINT32 n)
{
    UINT32 seen = 0u;

    for (UINT32 i = 0u; i < f.eventCount; i++) {
        const Event &e = f.events[i];
        if ((e.kind == kEvWrite) && (e.window == window)) {
            if (seen == n) {
                return e.value;
            }
            seen++;
        }
    }
    return 0u;
}

/* ---------------------------------------------------------------------------------------------
 * 1. Board constants.
 */

static VOID PhySequenceTable(VOID)
{
    Section("phy-table");

    CheckU32(ARRAY_SIZE(kDaguWifiPcie0PhySequence), DAGU_WIFI_PHY_SEQ_LEN, "sequence length is 99");
    CheckU32(DAGU_WIFI_PHY_SEQ_LEN, 99u, "DT property really had 99 triplets");

    UINT32 mismatches = 0u;
    for (UINT32 i = 0u; i < DAGU_WIFI_PHY_SEQ_LEN; i++) {
        if ((kDaguWifiPcie0PhySequence[i].offset != kExpectedPhy[i][0]) ||
            (kDaguWifiPcie0PhySequence[i].value != kExpectedPhy[i][1])) {
            mismatches++;
            if (mismatches <= 4u) {
                std::printf("  step %u: have 0x%04x/0x%02x, want 0x%04x/0x%02x\n", (unsigned)i,
                            (unsigned)kDaguWifiPcie0PhySequence[i].offset,
                            (unsigned)kDaguWifiPcie0PhySequence[i].value,
                            (unsigned)kExpectedPhy[i][0], (unsigned)kExpectedPhy[i][1]);
            }
        }
    }
    CheckU32(mismatches, 0u, "sequence matches the independent transcription");

    UINT32 badOffset = 0u;
    UINT32 badDelay = 0u;
    for (UINT32 i = 0u; i < DAGU_WIFI_PHY_SEQ_LEN; i++) {
        const DaguWifiPhyStep &step = kDaguWifiPcie0PhySequence[i];
        if (((step.offset % 4u) != 0u) || ((UINT32)step.offset >= DAGU_WIFI_PHY_SIZE)) {
            badOffset++;
        }
        if (step.delayMs != 0u) {
            badDelay++;
        }
    }
    CheckU32(badOffset, 0u, "every offset is 4-byte aligned and inside the 4 KiB PHY window");
    CheckU32(badDelay, 0u, "every DT delay is 0 (this board's property has no delayed steps)");

    UINT32 duplicates = 0u;
    for (UINT32 i = 0u; i < DAGU_WIFI_PHY_SEQ_LEN; i++) {
        for (UINT32 j = i + 1u; j < DAGU_WIFI_PHY_SEQ_LEN; j++) {
            if (kDaguWifiPcie0PhySequence[i].offset == kDaguWifiPcie0PhySequence[j].offset) {
                duplicates++;
            }
        }
    }
    CheckU32(duplicates, 0u, "no register is written twice");

    CheckU32(kDaguWifiPcie0PhySequence[0].offset, 0x0840u, "step 0 is the power-down control");
    CheckU32(kDaguWifiPcie0PhySequence[0].value, 0x03u, "power-down control value 3");
    CheckU32(kDaguWifiPcie0PhySequence[97].offset, 0x0800u, "step 97 is the SW reset");
    CheckU32(kDaguWifiPcie0PhySequence[97].value, 0x00u, "SW reset value 0");
    CheckU32(kDaguWifiPcie0PhySequence[98].offset, 0x0844u, "step 98 is the start control");
    CheckU32(kDaguWifiPcie0PhySequence[98].value, 0x03u, "start control value 3");

    CheckU32(DAGU_WIFI_PHY_STATUS_OFFSET, 0x0814u, "DT phy-status-offset");
    CheckU32(DAGU_WIFI_PHY_STATUS_BUSY, 1u << 6, "DT phy-status bit 6 is the busy bit");
}

static VOID TlmmAddresses(VOID)
{
    Section("tlmm");

    struct PinExpect {
        UINT32 gpio;
        UINT64 address;
        UINT32 ctl;
        UINT32 pull;
        UINT32 func;
        UINT32 drive;
        UINT32 oe;
    };
    static const PinExpect kPins[4] = {
        {20u, 0x0F914000ULL, 0x000003C3u, 3u, 0u, 7u, 1u},  /* WLAN_EN  */
        {79u, 0x0F94F000ULL, 0x00000201u, 1u, 0u, 0u, 1u},  /* PERST#   */
        {80u, 0x0F950000ULL, 0x00000007u, 3u, 1u, 0u, 0u},  /* CLKREQ#  */
        {81u, 0x0F951000ULL, 0x00000003u, 3u, 0u, 0u, 0u},  /* WAKE#    */
    };

    CheckU32(DAGU_WIFI_TLMM_BASE + DAGU_WIFI_TLMM_NORTH, 0x0F900000u,
             "all four pins live in the TLMM NORTH tile");
    CheckU32(DAGU_WIFI_TLMM_NORTH_SIZE, 0x00100000u, "NORTH tile is 1 MiB");

    for (UINT32 i = 0u; i < 4u; i++) {
        const UINT64 address = DAGU_WIFI_TLMM_BASE + DAGU_WIFI_TLMM_NORTH +
                               (UINT64)kPins[i].gpio * DAGU_WIFI_TLMM_GPIO_STRIDE;
        if (address != kPins[i].address) {
            std::printf("  gpio %u: computed 0x%08llx\n", (unsigned)kPins[i].gpio,
                        (unsigned long long)address);
        }
        CheckU32((UINT32)address, (UINT32)kPins[i].address, "pin register block address");

        const DaguWifiPinPlan *plan = nullptr;
        for (UINT32 j = 0u; j < DAGU_WIFI_PIN_COUNT; j++) {
            if (kDaguWifiPins[j].gpio == kPins[i].gpio) {
                plan = &kDaguWifiPins[j];
            }
        }
        Check(plan != nullptr, "pin is in the plan table");
        if (plan == nullptr) {
            continue;
        }
        CheckU32(plan->ctl, kPins[i].ctl, "pin ctl word");
        /* Field layout is pinctrl-kona.c's: pull[1:0], mux[5:2], drive[8:6], OE[9]. */
        CheckU32(plan->ctl & 0x3u, kPins[i].pull, "pull field");
        CheckU32((plan->ctl >> 2) & 0xFu, kPins[i].func, "mux/function field");
        CheckU32((plan->ctl >> 6) & 0x7u, kPins[i].drive, "drive-strength code (mA/2-1)");
        CheckU32((plan->ctl >> 9) & 0x1u, kPins[i].oe, "output-enable bit");
    }

    CheckU32(DAGU_WIFI_GPIO_WLAN_EN, 20u, "wlan-en-gpio");
    CheckU32(DAGU_WIFI_GPIO_PCIE0_PERST, 79u, "perst-gpio");
    CheckU32(DAGU_WIFI_GPIO_PCIE0_CLKREQ, 80u, "clkreq pin");
    CheckU32(DAGU_WIFI_GPIO_PCIE0_WAKE, 81u, "wake-gpio");

    /* The two pins that must be driven: PERST# starts low, WLAN_EN starts low. */
    UINT32 driven = 0u;
    for (UINT32 i = 0u; i < DAGU_WIFI_PIN_COUNT; i++) {
        if (kDaguWifiPins[i].level >= 0) {
            driven++;
            CheckU32((UINT32)kDaguWifiPins[i].level, DAGU_WIFI_PIN_LEVEL_LOW,
                     "outputs start low");
        }
    }
    CheckU32(driven, 2u, "exactly PERST# and WLAN_EN are outputs at probe time");
}

static VOID BoardWindowsAndClocks(VOID)
{
    Section("board");

    CheckU32((UINT32)DAGU_WIFI_PARF_BASE, 0x01C00000u, "PARF base");
    CheckU32(DAGU_WIFI_PARF_SIZE, 0x3000u, "PARF size");
    CheckU32((UINT32)DAGU_WIFI_PHY_BASE, 0x01C06000u, "PHY base");
    CheckU32(DAGU_WIFI_PHY_SIZE, 0x1000u, "PHY size");
    CheckU32((UINT32)DAGU_WIFI_DBI_BASE, 0x60000000u, "DBI (dm_core) base");
    CheckU32((UINT32)DAGU_WIFI_ELBI_BASE, 0x60000F20u, "ELBI base");
    CheckU32(DAGU_WIFI_ELBI_SIZE, 0xA8u, "ELBI size");
    CheckU32((UINT32)DAGU_WIFI_ATU_BASE, 0x60001000u, "iATU base");
    CheckU32((UINT32)DAGU_WIFI_CFG_BASE, 0x60100000u, "config window base");
    CheckU32(DAGU_WIFI_CFG_SIZE, 0x00100000u, "config window size");
    CheckU32((UINT32)DAGU_WIFI_MEM_BASE, 0x60300000u, "memory window base");
    CheckU32(DAGU_WIFI_MEM_SIZE, 0x03D00000u, "memory window size");
    CheckU32((UINT32)DAGU_WIFI_GCC_BASE, 0x00100000u, "GCC base");
    CheckU32(DAGU_WIFI_GCC_SIZE, 0x1F0000u, "GCC size covers pcie_tbu at 0x9000C");
    Check(DAGU_WIFI_GCC_SIZE > 0x9000Cu, "pcie_tbu_clk CBCR is inside the GCC window");
    CheckU32((UINT32)DAGU_WIFI_GDSC_BASE, 0x0016B004u, "pcie_0_gdsc absolute address");
    CheckU32((UINT32)(DAGU_WIFI_GCC_BASE + DAGU_WIFI_GDSC_GCC_OFFSET),
             (UINT32)DAGU_WIFI_GDSC_BASE, "GDSC == GCC + 0x6B004");
    CheckU32(DAGU_WIFI_GDSC_SW_COLLAPSE, 1u, "SW_COLLAPSE is bit 0");
    CheckU32(DAGU_WIFI_GDSC_PWR_ON, 0x80000000u, "PWR_ON is bit 31");
    CheckU32(DAGU_WIFI_GCC_PCIE0_VOTE_MASK, 0x3Fu, "six branch vote bits");
    CheckU32(DAGU_WIFI_CBCR_REQUIRED_MASK, 0x1Fu, "five branches are required");
    CheckU32(DAGU_WIFI_DBI_BUS_NUMBERS_RC_VALUE, 0x00010100u,
             "primary 0 / secondary 1 / subordinate 1");

    CheckU32(ARRAY_SIZE(kDaguWifiClockBranches), DAGU_WIFI_CBCR_COUNT, "ten CBCR rows");
    static const UINT32 kExpectedCbcr[10] = {0x0006B014u, 0x0006B01Cu, 0x0006B024u,
                                             0x0006B028u, 0x0006B010u, 0x0006F004u,
                                             0x0006F02Cu, 0x0008C004u, 0x0009000Cu,
                                             0x0008D058u};
    UINT32 hwcgCount = 0u;
    for (UINT32 i = 0u; i < DAGU_WIFI_CBCR_COUNT; i++) {
        CheckU32(kDaguWifiClockBranches[i].offset, kExpectedCbcr[i], "CBCR offset");
        if (kDaguWifiClockBranches[i].hwcg) {
            hwcgCount++;
        }
    }
    CheckU32(hwcgCount, 2u, "exactly slv_axi and cfg_ahb are hardware gated");
    Check(kDaguWifiClockBranches[0].hwcg, "slv_axi is hardware gated");
    Check(kDaguWifiClockBranches[2].hwcg, "cfg_ahb is hardware gated");
    Check(!kDaguWifiClockBranches[1].hwcg, "mstr_axi is not hardware gated");

    /* The five named offsets the power sequence uses must be the table rows' own offsets, or the
     * sequence would enable one branch and then wait on a different one. */
    CheckU32(DAGU_WIFI_GCC_PCIE_PHY_AUX_CBCR, kDaguWifiClockBranches[5].offset,
             "pcie_phy_aux named offset");
    CheckU32(DAGU_WIFI_GCC_PCIE0_REFGEN_CBCR, kDaguWifiClockBranches[6].offset,
             "pcie0_refgen named offset");
    CheckU32(DAGU_WIFI_GCC_PCIE_WIFI_CLKREF_EN, kDaguWifiClockBranches[7].offset,
             "pcie_wifi_clkref named offset");
    CheckU32(DAGU_WIFI_GCC_PCIE_TBU_CBCR, kDaguWifiClockBranches[8].offset,
             "pcie_tbu named offset");
    CheckU32(DAGU_WIFI_GCC_DDRSS_PCIE_SF_TBU_CBCR, kDaguWifiClockBranches[9].offset,
             "ddrss_pcie_sf_tbu named offset");
    CheckU32(DAGU_WIFI_PHY_CTRL_PIPE_CBCR, 0x0006B02Cu, "pipe clk CBCR offset");
}

/* ---------------------------------------------------------------------------------------------
 * 2. Decoders.
 */

static VOID LtssmDecoding(VOID)
{
    Section("ltssm");

    CheckU32(DAGU_WIFI_LTSSM_L0, 0x11u, "Synopsys L0 code");
    CheckStr(daguWifiLtssmName(0x11u), "L0", "0x11 is L0");
    Check(daguWifiLtssmIsL0(0x11u), "0x11 passes the L0 test");
    CheckStr(daguWifiLtssmName(0x0Bu), "Config.Complete",
             "0x0B is Config.Complete, not L0 (the spec's numbering would say L0)");
    Check(!daguWifiLtssmIsL0(0x0Bu), "0x0B does not pass the L0 test");
    CheckStr(daguWifiLtssmName(0x00u), "Detect.Quiet", "0x00 name");
    CheckStr(daguWifiLtssmName(0x07u), "Config.Linkwidth.Start", "0x07 name");
    CheckStr(daguWifiLtssmName(0x20u), "Recovery.EQ0", "0x20 name");
    CheckStr(daguWifiLtssmName(0x23u), "Recovery.EQ3", "0x23 name");
    CheckStr(daguWifiLtssmName(0x24u), "?", "out-of-table code answers ?");
    CheckStr(daguWifiLtssmName(0xFFu), "?", "0xFF answers ?");

    CheckU32(daguWifiLtssmState(0xFFFFFFC0u | 0x11u), 0x11u, "field is bits[5:0]");
    CheckU32(daguWifiLtssmState(0x1234u), 0x34u, "upper bits ignored");

    CheckU32(ARRAY_SIZE(kDaguWifiLtssmNames), DAGU_WIFI_LTSSM_NAME_COUNT, "table is 0x24 long");
    UINT32 unique = 0u;
    for (UINT32 i = 0u; i < DAGU_WIFI_LTSSM_NAME_COUNT; i++) {
        const char *name = kDaguWifiLtssmNames[i];
        Check((name != nullptr) && (name[0] != '\0'), "no empty LTSSM name");
        BOOL seen = false;
        for (UINT32 j = 0u; j < i; j++) {
            if (std::strcmp(kDaguWifiLtssmNames[j], name) == 0) {
                seen = true;
            }
        }
        if (!seen) {
            unique++;
        }
    }
    CheckU32(unique, DAGU_WIFI_LTSSM_NAME_COUNT, "every LTSSM name is distinct");
}

static VOID LinkStatusDecoding(VOID)
{
    Section("link-status");
    DaguWifiLinkStatus link;
    char buf[64];

    /* Gen2 x1 arrives as status[3:0] = 2, status[9:4] = 1. */
    daguWifiDecodeLinkStatus16(0x0012u, &link);
    CheckU32(link.speedCode, 2u, "speed code");
    CheckU32(link.widthCode, 1u, "width code");
    CheckU32(link.gen, 2u, "Gen2");
    CheckU32(link.lanes, 1u, "x1");
    daguWifiFormatLinkStatus(&link, buf, sizeof(buf));
    CheckStr(buf, "Gen2 x1", "formatted link");

    /* The same status inside DBI 0x80's high half. */
    daguWifiDecodeLinkCtrlStatusWord(0x00120000u, &link);
    CheckU32(link.gen, 2u, "DBI 0x80 high half is the link status");
    CheckU32(link.lanes, 1u, "DBI 0x80 width");
    daguWifiFormatLinkStatus(&link, buf, sizeof(buf));
    CheckStr(buf, "Gen2 x1", "DBI 0x80 formats as Gen2 x1");

    /* Reading the low half instead would answer Gen1 x1 -- prove the shift is really applied. */
    daguWifiDecodeLinkCtrlStatusWord(0x0012u, &link);
    CheckU32(link.gen, 0u, "a link *control* word decodes as unknown speed");
    CheckStr(buf, buf, "no-op");  /* keep the buffer live for the compiler */

    daguWifiDecodeLinkStatus16(0x0083u, &link); /* speed 3, width 8 */
    CheckU32(link.gen, 3u, "Gen3");
    CheckU32(link.lanes, 8u, "x8");
    daguWifiFormatLinkStatus(&link, buf, sizeof(buf));
    CheckStr(buf, "Gen3 x8", "Gen3 x8 formats");

    daguWifiDecodeLinkStatus16(0x0000u, &link);
    daguWifiFormatLinkStatus(&link, buf, sizeof(buf));
    CheckStr(buf, "Gen? x?", "an unnegotiated link formats as unknown");

    daguWifiDecodeLinkStatus16(0x00F4u, &link); /* speed 4, width 15 */
    CheckU32(link.gen, 4u, "Gen4");
    CheckU32(link.lanes, 0u, "a width code that is not a lane count answers 0");

    daguWifiDecodeLinkCapabilities(0x00000012u, &link);
    CheckU32(link.gen, 2u, "capabilities max speed");
    CheckU32(link.lanes, 1u, "capabilities max width");

    CheckU32(daguWifiSpeedGen(0u), 0u, "speed 0 is reserved");
    CheckU32(daguWifiSpeedGen(6u), 0u, "speed 6 is reserved");
    CheckU32(daguWifiSpeedGen(5u), 5u, "speed 5 is Gen5");
    CheckU32(daguWifiWidthLanes(0u), 0u, "width 0 is reserved");
    CheckU32(daguWifiWidthLanes(3u), 0u, "width 3 is not a lane count");
    CheckU32(daguWifiWidthLanes(16u), 16u, "x16");

    daguWifiFormatLinkStatus(nullptr, buf, sizeof(buf));
    CheckStr(buf, "Gen? x?", "null link status formats safely");
}

static VOID EndpointIdentity(VOID)
{
    Section("endpoint-id");

    const UINT32 id = 0x110117CBu;
    CheckU32(daguWifiVendorId(id), 0x17CBu, "vendor id is the low half");
    CheckU32(daguWifiDeviceId(id), 0x1101u, "device id is the high half");
    Check(daguWifiIsQcaEndpoint(id), "0x110117CB is the QCA6390");
    Check(daguWifiIsQualcommVendor(id), "0x17CB is Qualcomm");
    Check(!daguWifiIsQcaEndpoint(0x110217CBu), "a different QCA device does not pass");
    Check(daguWifiIsQualcommVendor(0x110217CBu), "... but its vendor still does");
    Check(!daguWifiIsQcaEndpoint(0xFFFFFFFFu), "an empty slot does not pass");
    Check(!daguWifiIsQualcommVendor(0xFFFFFFFFu), "... nor does its vendor");
    Check(!daguWifiIsQcaEndpoint(0x000017CBu), "vendor only does not pass");
    Check(!daguWifiIsQcaEndpoint(0x12345678u), "an unrelated device does not pass");

    CheckU32(DAGU_WIFI_QCA_VENDOR_DEVICE, 0x110117CBu, "expected config dword 0");
    CheckU32(DAGU_WIFI_CFG_SUBSYSTEM_IDS, 0x2Cu, "subsystem IDs at dword 11");
}

/* ---------------------------------------------------------------------------------------------
 * 3. iATU layout.
 */

static VOID IatuLayout(VOID)
{
    Section("iatu");
    DaguWifiIatuRegion region;

    CheckU32(DAGU_WIFI_ATU_REGION_STRIDE, 0x200u, "region stride");
    CheckU32(daguWifiIatuRegOffset(0u, DAGU_WIFI_ATU_LOWER_BASE), 0x08u, "region 0 lower base");
    CheckU32(daguWifiIatuRegOffset(0u, DAGU_WIFI_ATU_CR2), 0x04u, "region 0 control 2");
    CheckU32(daguWifiIatuRegOffset(1u, DAGU_WIFI_ATU_LOWER_BASE), 0x208u, "region 1 lower base");
    CheckU32(daguWifiIatuRegOffset(1u, DAGU_WIFI_ATU_CR2), 0x204u, "region 1 control 2");
    CheckU32(daguWifiIatuRegOffset(7u, DAGU_WIFI_ATU_UPPER_LIMIT), 0xE20u, "region 7 upper limit");
    CheckU32(DAGU_WIFI_ATU_REGION_ENABLE, 0x80000000u, "enable is bit 31");

    CheckU32(daguWifiIatuTarget(1u, 0u, 0u), 0x01000000u, "bus 1 dev 0 fn 0");
    CheckU32(daguWifiIatuTarget(0x12u, 0x1Fu, 0x7u), 0x12FF0000u, "bus/dev/fn field packing");
    CheckU32(daguWifiIatuTarget(0x1FFu, 0x3Fu, 0xFu), 0xFFFF0000u, "field widths are masked");

    daguWifiIatuBuildCfg0(&region, DAGU_WIFI_CFG_BASE, DAGU_WIFI_CFG_SIZE, DAGU_WIFI_EP_BUS,
                          DAGU_WIFI_EP_DEV, DAGU_WIFI_EP_FN);
    CheckU32(region.index, 0u, "config region is region 0");
    CheckU32(region.cr1, DAGU_WIFI_ATU_TYPE_CFG0, "type is CFG0");
    CheckU32(region.cr2, DAGU_WIFI_ATU_REGION_ENABLE, "region enabled");
    CheckU32(region.lowerBase, 0x60100000u, "lower base is the config window");
    CheckU32(region.upperBase, 0u, "upper base is zero");
    CheckU32(region.lowerLimit, 0x601FFFFFu, "lower limit is base + 1 MiB - 1");
    CheckU32(region.upperLimit, 0u, "upper limit is zero");
    CheckU32(region.lowerTarget, DAGU_WIFI_ATU_REGION0_TARGET, "target is bus 1/dev 0/fn 0");
    CheckU32(region.upperTarget, 0u, "upper target is zero");

    /* Region 1 is Phase B's memory window; its layout must not collide with region 0's. */
    daguWifiIatuBuildMem(&region, 1u, DAGU_WIFI_MEM_BASE, DAGU_WIFI_MEM_SIZE, DAGU_WIFI_MEM_BASE);
    CheckU32(region.index, 1u, "memory region index");
    CheckU32(region.cr1, DAGU_WIFI_ATU_TYPE_MEM, "memory region type");
    CheckU32(region.lowerBase, 0x60300000u, "memory region base");
    CheckU32(region.lowerLimit, 0x63FFFFFFu, "memory region limit");
    CheckU32(region.lowerTarget, 0x60300000u, "1:1 target");
}

/* ---------------------------------------------------------------------------------------------
 * 4. The real sequence, against the fake device.
 */

struct RunFixture {
    FakeDev     dev;
    DaguWifiHal hal;
    DaguWifiPhaseAResult result;

    BOOL init()
    {
        if (!fakeInit(&dev)) {
            return false;
        }
        fakeHalInit(&hal, &dev);
        daguWifiPhaseAResultReset(&result);
        return true;
    }

    ~RunFixture()
    {
        fakeFree(&dev);
    }

    INT32 run()
    {
        return daguWifiPhaseARun(&hal, &result);
    }
};

/* Shared assertions for every failure path: the endpoint went back into reset, and every window
 * that was mapped was unmapped again. */
static VOID CheckFailSafe(const FakeDev &f, const char *what)
{
    char label[128];

    std::snprintf(label, sizeof(label), "%s: PERST# driven low on the way out", what);
    const INT32 perstLow = findEvent(f, kEvWrite, DAGU_WIFI_WIN_TLMM,
                                     DAGU_WIFI_GPIO_PCIE0_PERST * DAGU_WIFI_TLMM_GPIO_STRIDE +
                                         DAGU_WIFI_TLMM_REG_IO,
                                     true, 0u);
    Check(perstLow >= 0, label);

    std::snprintf(label, sizeof(label), "%s: WLAN_EN driven low on the way out", what);
    const INT32 wlanLow = findEvent(f, kEvWrite, DAGU_WIFI_WIN_TLMM,
                                    DAGU_WIFI_GPIO_WLAN_EN * DAGU_WIFI_TLMM_GPIO_STRIDE +
                                        DAGU_WIFI_TLMM_REG_IO,
                                    true, 0u);
    Check(wlanLow >= 0, label);

    /* The unmap of TLMM must come after the reset writes, or the writes went nowhere. */
    INT32 tlmmUnmap = -1;
    for (UINT32 i = 0u; i < f.eventCount; i++) {
        if ((f.events[i].kind == kEvUnmap) && (f.events[i].window == DAGU_WIFI_WIN_TLMM)) {
            tlmmUnmap = (INT32)i;
        }
    }
    std::snprintf(label, sizeof(label), "%s: TLMM unmapped after the reset writes", what);
    Check((tlmmUnmap >= 0) && (perstLow >= 0) && (tlmmUnmap > perstLow) &&
              (tlmmUnmap > wlanLow),
          label);

    UINT32 maps = 0u;
    UINT32 unmaps = 0u;
    for (UINT32 i = 0u; i < f.eventCount; i++) {
        /* A denied map is recorded too (it is how the fake proves the attempt); only the
         * successful ones must be paired with an unmap. */
        if ((f.events[i].kind == kEvMap) && (f.events[i].window != f.denyWindow)) {
            maps++;
        } else if (f.events[i].kind == kEvUnmap) {
            unmaps++;
        }
    }
    std::snprintf(label, sizeof(label), "%s: every mapped window was unmapped (%u/%u)", what,
                  (unsigned)maps, (unsigned)unmaps);
    Check((maps > 0u) && (maps == unmaps), label);
    BOOL stillMapped = false;
    for (UINT32 i = 0u; i < DAGU_WIFI_WIN_COUNT; i++) {
        if (f.mapped[i]) {
            stillMapped = true;
        }
    }
    std::snprintf(label, sizeof(label), "%s: no window left mapped", what);
    Check(!stillMapped, label);
}

static VOID PhaseAHappyPath(VOID)
{
    Section("phaseA-happy");
    RunFixture fx;
    Check(fx.init(), "fake device allocated");
    if (fx.dev.mem[0] == nullptr) {
        return;
    }

    const INT32 rc = fx.run();
    const DaguWifiPhaseAResult &r = fx.result;

    CheckI32(rc, DAGU_WIFI_ERR_NONE, "returns 0");
    CheckU32(r.stage, DAGU_WIFI_STAGE_DONE, "stage is DONE");
    CheckI32(r.error, DAGU_WIFI_ERR_NONE, "no error recorded");
    Check(r.attempted, "attempted is set");
    Check(r.phyReady, "PHY came ready");
    Check(r.linkUp, "link came up");
    Check(r.epFound, "QCA6390 found");
    CheckU32(r.phyPolls, 3u, "three busy polls before the PHY answered");
    CheckU32(r.phyStatus, 0u, "final PHY status has the busy bit clear");
    CheckU32(r.gdsc, DAGU_WIFI_GDSC_PWR_ON, "GDSC reported PWR_ON");
    CheckU32(r.clocksOffMask, 0u, "all ten branches reported running");
    CheckU32(r.epId, DAGU_WIFI_QCA_VENDOR_DEVICE, "config dword 0");
    CheckU32(r.epClass, 0x02800000u, "config dword 2");
    CheckU32(r.epSubsys, 0x17CB1101u, "config dword 11");
    CheckU32(r.rpId, 0x17CB0100u, "root port id read");
    CheckU32(r.parfLtssm, DAGU_WIFI_PARF_LTSSM_ENABLE, "LTSSM enable bit reads back");
    CheckU32(r.portDebug0, DAGU_WIFI_LTSSM_L0, "PORT_DEBUG0 reports L0");
    CheckU32(r.portDebug1, DAGU_WIFI_DBI_PORT_DEBUG1_LINK_UP, "PORT_DEBUG1 reports link up");
    CheckU32(r.linkMs, 3u, "three milliseconds to L0");

    DaguWifiLinkStatus link;
    daguWifiDecodeLinkCtrlStatusWord(r.linkCtrlStatus, &link);
    CheckU32(link.gen, 2u, "negotiated Gen2");
    CheckU32(link.lanes, 1u, "negotiated x1");

    char line[DAGU_WIFI_STATUS_LINE_MAX];
    daguWifiFormatPhaseAResult(&r, line, sizeof(line));
    Check(std::strstr(line, "link=up Gen2 x1") != nullptr, "status line says link=up Gen2 x1");
    Check(std::strstr(line, "ltssm=0x11(L0)") != nullptr, "status line says ltssm=0x11(L0)");
    Check(std::strstr(line, "ep=0x110117cb") != nullptr, "status line reports the endpoint");

    Check(!fx.dev.overflow, "event log did not overflow");
}

static VOID PhaseASequenceOrder(VOID)
{
    Section("phaseA-order");
    RunFixture fx;
    Check(fx.init(), "fake device allocated");
    if (fx.dev.mem[0] == nullptr) {
        return;
    }
    CheckI32(fx.run(), DAGU_WIFI_ERR_NONE, "probe succeeds");

    const FakeDev &f = fx.dev;

    /* Every window is mapped exactly once, in the order the sequence needs it. */
    CheckU32(f.mapPhys[DAGU_WIFI_WIN_TLMM], 0x0F900000u, "TLMM mapped at the NORTH tile");
    CheckU32(f.mapSize[DAGU_WIFI_WIN_TLMM], 0x00100000u, "TLMM mapped 1 MiB");
    CheckU32((UINT32)f.mapPhys[DAGU_WIFI_WIN_GCC], 0x00100000u, "GCC mapped at 0x00100000");
    CheckU32(f.mapSize[DAGU_WIFI_WIN_GCC], 0x001F0000u, "GCC mapped 0x1F0000");
    CheckU32((UINT32)f.mapPhys[DAGU_WIFI_WIN_PARF], 0x01C00000u, "PARF mapped");
    CheckU32(f.mapSize[DAGU_WIFI_WIN_PARF], 0x3000u, "PARF size");
    CheckU32((UINT32)f.mapPhys[DAGU_WIFI_WIN_DBI], 0x60000000u, "DBI mapped");
    CheckU32((UINT32)f.mapPhys[DAGU_WIFI_WIN_PHY], 0x01C06000u, "PHY mapped");
    CheckU32((UINT32)f.mapPhys[DAGU_WIFI_WIN_ATU], 0x60001000u, "iATU mapped");
    CheckU32((UINT32)f.mapPhys[DAGU_WIFI_WIN_CFG], 0x60100000u, "config window mapped");
    CheckU32(f.mapSize[DAGU_WIFI_WIN_CFG], 0x00100000u, "config window 1 MiB");

    static const UINT32 kExpectedOrder[7] = {DAGU_WIFI_WIN_TLMM, DAGU_WIFI_WIN_GCC,
                                             DAGU_WIFI_WIN_PARF, DAGU_WIFI_WIN_DBI,
                                             DAGU_WIFI_WIN_PHY,  DAGU_WIFI_WIN_ATU,
                                             DAGU_WIFI_WIN_CFG};
    UINT32 mapIndex = 0u;
    for (UINT32 i = 0u; i < f.eventCount; i++) {
        if (f.events[i].kind == kEvMap) {
            if (mapIndex < 7u) {
                CheckU32(f.events[i].window, kExpectedOrder[mapIndex], "window map order");
            }
            mapIndex++;
        }
    }
    CheckU32(mapIndex, 7u, "seven windows mapped");

    /* Pins: the four ctl words, and WLAN_EN raised only after the 150 ms low period. */
    CheckU32(fakeMemRead(const_cast<FakeDev *>(&f), DAGU_WIFI_WIN_TLMM,
                         DAGU_WIFI_GPIO_PCIE0_PERST * DAGU_WIFI_TLMM_GPIO_STRIDE),
             0x201u, "PERST# ctl word written");
    CheckU32(fakeMemRead(const_cast<FakeDev *>(&f), DAGU_WIFI_WIN_TLMM,
                         DAGU_WIFI_GPIO_PCIE0_CLKREQ * DAGU_WIFI_TLMM_GPIO_STRIDE),
             0x007u, "CLKREQ# ctl word written");
    CheckU32(fakeMemRead(const_cast<FakeDev *>(&f), DAGU_WIFI_WIN_TLMM,
                         DAGU_WIFI_GPIO_PCIE0_WAKE * DAGU_WIFI_TLMM_GPIO_STRIDE),
             0x003u, "WAKE# ctl word written");
    CheckU32(fakeMemRead(const_cast<FakeDev *>(&f), DAGU_WIFI_WIN_TLMM,
                         DAGU_WIFI_GPIO_WLAN_EN * DAGU_WIFI_TLMM_GPIO_STRIDE),
             0x3C3u, "WLAN_EN ctl word written");
    Check(fx.dev.perstHigh, "PERST# is released at the end");
    CheckU32(fakeMemRead(&fx.dev, DAGU_WIFI_WIN_TLMM,
                         DAGU_WIFI_GPIO_WLAN_EN * DAGU_WIFI_TLMM_GPIO_STRIDE +
                             DAGU_WIFI_TLMM_REG_IO),
             2u, "WLAN_EN is high at the end");

    const UINT32 perstCtl = DAGU_WIFI_GPIO_PCIE0_PERST * DAGU_WIFI_TLMM_GPIO_STRIDE;
    const UINT32 wlanIo = DAGU_WIFI_GPIO_WLAN_EN * DAGU_WIFI_TLMM_GPIO_STRIDE +
                          DAGU_WIFI_TLMM_REG_IO;
    const INT32 perstSetup = findEvent(f, kEvWrite, DAGU_WIFI_WIN_TLMM, perstCtl, true, 0x201u);
    const INT32 wlanRaise = findEvent(f, kEvWrite, DAGU_WIFI_WIN_TLMM, wlanIo, true, 2u);
    Check((perstSetup >= 0) && (wlanRaise > perstSetup), "PERST# is asserted before WLAN_EN rises");

    /* GDSC and clocks precede the PHY table; the PHY table precedes the DBI bus numbers. */
    const INT32 gdsc = findEvent(f, kEvWrite, DAGU_WIFI_WIN_GCC, DAGU_WIFI_GDSC_GCC_OFFSET,
                                 false, 0u);
    const INT32 firstPhy = findEvent(f, kEvWrite, DAGU_WIFI_WIN_PHY,
                                     kDaguWifiPcie0PhySequence[0].offset, true,
                                     kDaguWifiPcie0PhySequence[0].value);
    const INT32 busNumbers = findEvent(f, kEvWrite, DAGU_WIFI_WIN_DBI,
                                       DAGU_WIFI_DBI_BUS_NUMBERS, true,
                                       DAGU_WIFI_DBI_BUS_NUMBERS_RC_VALUE);
    Check((gdsc >= 0) && (firstPhy > gdsc), "pcie_0_gdsc is powered before the PHY sequence");
    Check((busNumbers >= 0) && (busNumbers > firstPhy), "bus numbers are written after the PHY");

    /* The 99-step table is written in order, exactly once each. */
    UINT32 phyWrites = countEvents(f, kEvWrite, DAGU_WIFI_WIN_PHY);
    CheckU32(phyWrites, DAGU_WIFI_PHY_SEQ_LEN, "99 PHY writes");
    UINT32 badStep = 0u;
    for (UINT32 i = 0u; i < DAGU_WIFI_PHY_SEQ_LEN; i++) {
        if ((nthWriteOffset(f, DAGU_WIFI_WIN_PHY, i) != kDaguWifiPcie0PhySequence[i].offset) ||
            (nthWriteValue(f, DAGU_WIFI_WIN_PHY, i) != kDaguWifiPcie0PhySequence[i].value)) {
            badStep++;
        }
    }
    CheckU32(badStep, 0u, "PHY writes carry the table's offsets and values in order");

    /* PERST# release precedes the LTSSM enable, which precedes the iATU enable, which precedes
     * the first config-space read. */
    const INT32 perstRelease = findEvent(f, kEvWrite, DAGU_WIFI_WIN_TLMM, perstCtl +
                                             DAGU_WIFI_TLMM_REG_IO, true, 2u);
    const INT32 ltssm = findEvent(f, kEvWrite, DAGU_WIFI_WIN_PARF, DAGU_WIFI_PARF_LTSSM,
                                  false, 0u);
    const INT32 atuEnable = findEvent(f, kEvWrite, DAGU_WIFI_WIN_ATU, DAGU_WIFI_ATU_CR2, true,
                                      DAGU_WIFI_ATU_REGION_ENABLE);
    Check((perstRelease >= 0) && (ltssm > perstRelease), "PERST# released before LTSSM enable");
    Check((atuEnable >= 0) && (atuEnable > ltssm), "iATU enabled after LTSSM");

    const INT32 firstCfgRead = findEvent(f, kEvRead, DAGU_WIFI_WIN_CFG,
                                         DAGU_WIFI_CFG_VENDOR_DEVICE, false, 0u);
    Check((firstCfgRead >= 0) && (firstCfgRead > atuEnable),
          "the endpoint is read only after the iATU region is enabled");

    /* iATU region 0 register contents. */
    CheckU32(fakeMemRead(&fx.dev, DAGU_WIFI_WIN_ATU, DAGU_WIFI_ATU_LOWER_BASE), 0x60100000u,
             "iATU lower base");
    CheckU32(fakeMemRead(&fx.dev, DAGU_WIFI_WIN_ATU, DAGU_WIFI_ATU_LOWER_LIMIT), 0x601FFFFFu,
             "iATU lower limit");
    CheckU32(fakeMemRead(&fx.dev, DAGU_WIFI_WIN_ATU, DAGU_WIFI_ATU_LOWER_TARGET), 0x01000000u,
             "iATU target");
    CheckU32(fakeMemRead(&fx.dev, DAGU_WIFI_WIN_ATU, DAGU_WIFI_ATU_CR1), DAGU_WIFI_ATU_TYPE_CFG0,
             "iATU type");
    CheckU32(fakeMemRead(&fx.dev, DAGU_WIFI_WIN_ATU, DAGU_WIFI_ATU_CR2), DAGU_WIFI_ATU_REGION_ENABLE,
             "iATU enable");

    /* PARF programming. */
    CheckU32(fakeMemRead(&fx.dev, DAGU_WIFI_WIN_PARF, DAGU_WIFI_PARF_DEVICE_TYPE),
             DAGU_WIFI_PARF_DEVICE_TYPE_RC, "PARF device type is RC");
    CheckU32(fakeMemRead(&fx.dev, DAGU_WIFI_WIN_PARF, DAGU_WIFI_PARF_DBI_BASE_V2), 0x60000000u,
             "PARF DBI base");
    CheckU32(fakeMemRead(&fx.dev, DAGU_WIFI_WIN_PARF, DAGU_WIFI_PARF_ATU_BASE), 0x60001000u,
             "PARF iATU base");
    CheckU32(fakeMemRead(&fx.dev, DAGU_WIFI_WIN_PARF, DAGU_WIFI_PARF_SLV_SPACE_V2_HI),
             0x80000000u, "PARF slave space high word");
    CheckU32(fakeMemRead(&fx.dev, DAGU_WIFI_WIN_PARF, DAGU_WIFI_PARF_AXI_MSTR_WR_ADDR_HALT2) &
                 DAGU_WIFI_PARF_AXI_HALT2_EN,
             DAGU_WIFI_PARF_AXI_HALT2_EN, "AXI master writes halted");
    CheckU32(fakeMemRead(&fx.dev, DAGU_WIFI_WIN_PARF, DAGU_WIFI_PARF_LTSSM),
             DAGU_WIFI_PARF_LTSSM_ENABLE, "LTSSM enabled");

    /* Nothing SMMU-shaped was written: the BDF->SID table stays untouched. */
    UINT32 sidWrites = 0u;
    for (UINT32 i = 0u; i < f.eventCount; i++) {
        if ((f.events[i].kind == kEvWrite) && (f.events[i].window == DAGU_WIFI_WIN_PARF) &&
            (f.events[i].offset >= DAGU_WIFI_PARF_BDF_TO_SID_TABLE)) {
            sidWrites++;
        }
    }
    CheckU32(sidWrites, 0u, "Phase A never touches the BDF->SID table");

    /* And no config-space write at all (no BAR assignment, no command-register poking). */
    UINT32 cfgWrites = 0u;
    for (UINT32 i = 0u; i < f.eventCount; i++) {
        if ((f.events[i].kind == kEvWrite) && (f.events[i].window == DAGU_WIFI_WIN_CFG)) {
            cfgWrites++;
        }
    }
    CheckU32(cfgWrites, 0u, "Phase A never writes the endpoint's config space");
}

/* F2: the root port's command register (DBI+0x04). It used to be written at the same time as the bus
 * numbers, i.e. *before* PERST# was released and before the LTSSM was enabled -- arming memory
 * forwarding for a link that was still training. It now happens once L0 is up, and it is read back:
 * the same two bits C1-0's global reset later clears, so a write that does not stick has to fail here
 * rather than surface as an AMSS that never boots. */
static VOID PhaseARootPortCommand(VOID)
{
    Section("phaseA-rp-command");

    {
        RunFixture fx;
        Check(fx.init(), "fake device allocated");
        if (fx.dev.mem[0] == nullptr) {
            return;
        }
        CheckI32(fx.run(), DAGU_WIFI_ERR_NONE, "probe succeeds");

        const FakeDev &f = fx.dev;
        const UINT32 perstCtl = DAGU_WIFI_GPIO_PCIE0_PERST * DAGU_WIFI_TLMM_GPIO_STRIDE;
        const INT32 perstRelease =
            findEvent(f, kEvWrite, DAGU_WIFI_WIN_TLMM, perstCtl + DAGU_WIFI_TLMM_REG_IO, true, 2u);
        const INT32 ltssm = findEvent(f, kEvWrite, DAGU_WIFI_WIN_PARF, DAGU_WIFI_PARF_LTSSM,
                                      false, 0u);
        const INT32 rpCmd = findEvent(f, kEvWrite, DAGU_WIFI_WIN_DBI, DAGU_WIFI_DBI_COMMAND,
                                      false, 0u);

        CheckU32(fx.result.stage, DAGU_WIFI_STAGE_DONE, "the probe reports DONE");
        Check(rpCmd >= 0, "the RC command register is written");
        Check((rpCmd > perstRelease) && (rpCmd > ltssm),
              "after PERST# release and the LTSSM enable, not before it");
        CheckU32(fakeMemRead(&fx.dev, DAGU_WIFI_WIN_DBI, DAGU_WIFI_DBI_COMMAND),
                 DAGU_WIFI_DBI_COMMAND_RC_VALUE,
                 "and the readback has MEM_SPACE | BUS_MASTER");
    }

    /* The refusal: the core keeps the old value, so the readback is missing a bit. */
    {
        RunFixture fx;
        Check(fx.init(), "rp-cmd-sticky fixture");
        if (fx.dev.mem[0] == nullptr) {
            return;
        }
        fx.dev.rpCmdSticky = true;
        CheckI32(fx.run(), DAGU_WIFI_ERR_CMD,
                 "a command register that does not read back fails the probe");
        CheckU32(fx.result.stage, DAGU_WIFI_STAGE_DBI, "at the DBI stage");
        CheckFailSafe(fx.dev, "rp-cmd");
        CheckU32(countEvents(fx.dev, kEvMap, DAGU_WIFI_WIN_CFG), 0u,
                 "and no config-space window was even mapped");
    }
}
static VOID PhaseANonRequiredClockOff(VOID)
{
    Section("phaseA-clk-partial");
    RunFixture fx;
    Check(fx.init(), "fake device allocated");
    if (fx.dev.mem[0] == nullptr) {
        return;
    }
    /* index 7 = pcie_wifi_clkref: reported, but not required to reach the controller. */
    fx.dev.forceCbcrOffMask = 1u << 7;

    CheckI32(fx.run(), DAGU_WIFI_ERR_NONE, "a non-required branch that is late does not fail");
    CheckU32(fx.result.clocksOffMask, 1u << 7, "the mask reports exactly that branch");
    CheckU32(fx.result.stage, DAGU_WIFI_STAGE_DONE, "probe still completes");
}

static VOID PhaseAClockFailure(VOID)
{
    Section("phaseA-clk-fail");
    RunFixture fx;
    Check(fx.init(), "fake device allocated");
    if (fx.dev.mem[0] == nullptr) {
        return;
    }
    /* index 0 = pcie0_slv_axi, one of the five the controller cannot be reached without. */
    fx.dev.forceCbcrOffMask = 1u << 0;

    CheckI32(fx.run(), DAGU_WIFI_ERR_CLOCK, "a required branch stuck off fails the probe");
    CheckU32(fx.result.stage, DAGU_WIFI_STAGE_POWER, "stage is POWER");
    CheckU32(fx.result.clocksOffMask, 1u, "mask names the missing branch");
    CheckFailSafe(fx.dev, "clock");
}

static VOID PhaseAGdscFailure(VOID)
{
    Section("phaseA-gdsc-fail");
    RunFixture fx;
    Check(fx.init(), "fake device allocated");
    if (fx.dev.mem[0] == nullptr) {
        return;
    }
    fx.dev.gdscPollDelay = 100000u;  /* never reports PWR_ON inside the poll budget */

    CheckI32(fx.run(), DAGU_WIFI_ERR_GDSC, "a GDSC that never powers fails the probe");
    CheckU32(fx.result.stage, DAGU_WIFI_STAGE_POWER, "stage is POWER");
    Check((fx.result.gdsc & DAGU_WIFI_GDSC_PWR_ON) == 0u, "PWR_ON was never seen");
    CheckFailSafe(fx.dev, "gdsc");
}

static VOID PhaseAPhyTimeout(VOID)
{
    Section("phaseA-phy-timeout");
    RunFixture fx;
    Check(fx.init(), "fake device allocated");
    if (fx.dev.mem[0] == nullptr) {
        return;
    }
    fx.dev.phyBusyReads = 100000u;

    CheckI32(fx.run(), DAGU_WIFI_ERR_PHY, "a PHY that stays busy fails the probe");
    CheckU32(fx.result.stage, DAGU_WIFI_STAGE_PHY, "stage is PHY");
    Check(!fx.result.phyReady, "phyReady stays false");
    CheckU32(fx.result.phyStatus, DAGU_WIFI_PHY_STATUS_BUSY, "the busy bit is what was seen");
    CheckU32(fx.result.phyPolls, DAGU_WIFI_PHY_POLLS - 1u, "the whole poll budget was spent");
    CheckU32(fx.result.epId, 0u, "config space was never read");
    CheckFailSafe(fx.dev, "phy");
}

static VOID PhaseALinkTimeout(VOID)
{
    Section("phaseA-link-timeout");
    RunFixture fx;
    Check(fx.init(), "fake device allocated");
    if (fx.dev.mem[0] == nullptr) {
        return;
    }
    fx.dev.linkDelayUs = 1000000000ULL;  /* never trains */

    CheckI32(fx.run(), DAGU_WIFI_ERR_LINK, "a link that never trains fails the probe");
    CheckU32(fx.result.stage, DAGU_WIFI_STAGE_LINK, "stage is LINK");
    Check(!fx.result.linkUp, "linkUp stays false");
    CheckU32(fx.result.linkMs, DAGU_WIFI_LINK_POLLS - 1u, "the whole L0 budget was spent");
    CheckU32(daguWifiLtssmState(fx.result.portDebug0), 0x07u,
             "PORT_DEBUG0 still reports Config.Linkwidth.Start");
    CheckU32(fx.result.epId, 0u, "config space was never read");
    CheckFailSafe(fx.dev, "link");
}

static VOID PhaseAIatuStuck(VOID)
{
    Section("phaseA-iatu-stuck");
    RunFixture fx;
    Check(fx.init(), "fake device allocated");
    if (fx.dev.mem[0] == nullptr) {
        return;
    }
    fx.dev.iatuSticks = false;

    CheckI32(fx.run(), DAGU_WIFI_ERR_IATU, "an iATU region that never enables fails the probe");
    CheckU32(fx.result.stage, DAGU_WIFI_STAGE_IATU, "stage is IATU");
    Check(!fx.result.epFound, "no endpoint was accepted");
    CheckFailSafe(fx.dev, "iatu");
}

static VOID PhaseABadEndpoint(VOID)
{
    Section("phaseA-bad-endpoint");
    RunFixture fx;
    Check(fx.init(), "fake device allocated");
    if (fx.dev.mem[0] == nullptr) {
        return;
    }
    fx.dev.epId = 0x12345678u;

    CheckI32(fx.run(), DAGU_WIFI_ERR_ENDPOINT, "a wrong config dword 0 fails the probe");
    CheckU32(fx.result.stage, DAGU_WIFI_STAGE_CFG, "stage is CFG");
    Check(!fx.result.epFound, "epFound stays false");
    CheckU32(fx.result.epId, 0x12345678u, "the offending value is recorded");
    Check(fx.result.linkUp, "the link had trained before the read");
    CheckFailSafe(fx.dev, "endpoint");
}

static VOID PhaseAMapFailure(VOID)
{
    Section("phaseA-map-fail");
    RunFixture fx;
    Check(fx.init(), "fake device allocated");
    if (fx.dev.mem[0] == nullptr) {
        return;
    }
    fx.dev.denyWindow = DAGU_WIFI_WIN_PHY;

    CheckI32(fx.run(), DAGU_WIFI_ERR_MAP, "an unavailable window fails the probe");
    CheckU32(fx.result.stage, DAGU_WIFI_STAGE_PHY, "stage is PHY");
    CheckU32(countEvents(fx.dev, kEvWrite, DAGU_WIFI_WIN_PHY), 0u,
             "the denied window was never written");
    CheckFailSafe(fx.dev, "map");
}

static VOID PhaseATlmmMissing(VOID)
{
    Section("phaseA-tlmm-missing");
    RunFixture fx;
    Check(fx.init(), "fake device allocated");
    if (fx.dev.mem[0] == nullptr) {
        return;
    }
    fx.dev.denyWindow = DAGU_WIFI_WIN_TLMM;

    CheckI32(fx.run(), DAGU_WIFI_ERR_MAP, "no TLMM means no probe");
    CheckU32(fx.result.stage, DAGU_WIFI_STAGE_PINS, "stage is PINS");
    /* Nothing else was mapped, so nothing else can be unmapped either. */
    UINT32 maps = 0u;
    UINT32 unmaps = 0u;
    for (UINT32 i = 0u; i < fx.dev.eventCount; i++) {
        if (fx.dev.events[i].kind == kEvMap) {
            maps++;
        } else if (fx.dev.events[i].kind == kEvUnmap) {
            unmaps++;
        }
    }
    CheckU32(maps, 1u, "only the TLMM window was attempted");
    CheckU32(unmaps, 0u, "a window that never mapped is never unmapped");
}

static VOID PhaseAIncompleteHal(VOID)
{
    Section("phaseA-arg");
    FakeDev dev;
    Check(fakeInit(&dev), "fake device allocated");
    if (dev.mem[0] == nullptr) {
        return;
    }
    DaguWifiHal hal;
    fakeHalInit(&hal, &dev);
    DaguWifiPhaseAResult result;
    daguWifiPhaseAResultReset(&result);

    hal.sleepMs = nullptr;
    CheckI32(daguWifiPhaseARun(&hal, &result), DAGU_WIFI_ERR_ARG, "a HAL without sleepMs is refused");
    CheckI32(result.error, DAGU_WIFI_ERR_ARG, "the error is recorded");
    Check(!result.attempted, "nothing is attempted");

    fakeHalInit(&hal, &dev);
    CheckI32(daguWifiPhaseARun(nullptr, &result), DAGU_WIFI_ERR_ARG, "a null HAL is refused");
    CheckI32(daguWifiPhaseARun(&hal, nullptr), DAGU_WIFI_ERR_ARG, "a null result is refused");
    CheckU32(dev.eventCount, 0u, "no register was touched");

    fakeFree(&dev);
}

/* ---------------------------------------------------------------------------------------------
 * 5. Formatters.
 */

static VOID Formatters(VOID)
{
    Section("format");
    DaguWifiPhaseAResult r;
    daguWifiPhaseAResultReset(&r);

    char line[DAGU_WIFI_STATUS_LINE_MAX];

    /* Untouched record: everything zero, stage IDLE. */
    daguWifiFormatPhaseAResult(&r, line, sizeof(line));
    CheckStr(line,
             "stg=0 err=0 en=0 phy=0 st=0x00000000 polls=0 pipe=0x00000000 gdsc=0x00000000 "
             "clk=0x0000 ltssm=0x00(Detect.Quiet) link=down Gen0 x0 ms=0 rp=0x00000000 "
             "ep=0x00000000 cls=0x00000000 sub=0x00000000",
             "zeroed record");

    r.stage = DAGU_WIFI_STAGE_DONE;
    r.error = DAGU_WIFI_ERR_NONE;
    r.enabled = true;
    r.attempted = true;
    r.phyReady = true;
    r.phyPolls = 3u;
    r.pipeCbcr = 1u;
    r.gdsc = DAGU_WIFI_GDSC_PWR_ON;
    r.portDebug0 = DAGU_WIFI_LTSSM_L0;
    r.portDebug1 = DAGU_WIFI_DBI_PORT_DEBUG1_LINK_UP;
    r.linkUp = true;
    r.linkMs = 3u;
    r.rpId = 0x17CB0100u;
    r.linkCtrlStatus = 0x00120000u;
    r.epId = DAGU_WIFI_QCA_VENDOR_DEVICE;
    r.epClass = 0x02800000u;
    r.epSubsys = 0x17CB1101u;

    daguWifiFormatPhaseAResult(&r, line, sizeof(line));
    CheckStr(line,
             "stg=9 err=0 en=1 phy=1 st=0x00000000 polls=3 pipe=0x00000001 gdsc=0x80000000 "
             "clk=0x0000 ltssm=0x11(L0) link=up Gen2 x1 ms=3 rp=0x17cb0100 ep=0x110117cb "
             "cls=0x02800000 sub=0x17cb1101",
             "successful record");

    /* A negative error and an unusable link. */
    r.stage = DAGU_WIFI_STAGE_POWER;
    r.error = DAGU_WIFI_ERR_CLOCK;
    r.clocksOffMask = 0x21u;
    r.linkUp = false;
    daguWifiFormatPhaseAResult(&r, line, sizeof(line));
    CheckStr(line,
             "stg=2 err=-5 en=1 phy=1 st=0x00000000 polls=3 pipe=0x00000001 gdsc=0x80000000 "
             "clk=0x0021 ltssm=0x11(L0) link=down Gen2 x1 ms=3 rp=0x17cb0100 ep=0x110117cb "
             "cls=0x02800000 sub=0x17cb1101",
             "failure record");

    /* Truncated buffer: always NUL-terminated, never past the cap. */
    char tiny[8];
    std::memset(tiny, 'X', sizeof(tiny));
    daguWifiFormatPhaseAResult(&r, tiny, sizeof(tiny));
    Check(tiny[sizeof(tiny) - 1u] == '\0', "a short buffer is NUL-terminated");
    Check(std::strlen(tiny) <= sizeof(tiny) - 1u, "a short buffer is not overrun");
    Check(std::strncmp(tiny, "stg=2 e", 7u) == 0, "a short buffer keeps the prefix");

    /* Zero capacity and null buffer must not crash. */
    daguWifiFormatPhaseAResult(&r, nullptr, 16u);
    daguWifiFormatPhaseAResult(nullptr, tiny, sizeof(tiny));
    Check(tiny[0] == '\0', "a null record clears the buffer");
}
/* ---------------------------------------------------------------------------------------------
 * The `wifi.*` console family: token rules.
 *
 * This is the same function the kernel console calls -- it lives outside the IOKit half of
 * DaguWifiPhaseA.cpp precisely so these cases can run without a kernel. What is being pinned:
 *
 *   * the family token must be exactly `wifi.`, so `wifi` / `wifiX` / `wi-fi` fall through to the
 *     console's own dispatcher instead of being swallowed;
 *   * the sub-command is the whole first token, so `wifi.status2` is *unknown*, not `wifi.status`
 *     (a prefix compare here is the Bluetooth console's `cursor[4]` bug in a different costume);
 *   * a trailing CR/LF or blank does not change the answer.
 *
 * The exact-size heap cases are the off-by-one evidence: each buffer is malloc'd to exactly
 * strlen+1 bytes, so ASan aborts the run if any compare reads a single byte past the NUL. A
 * `cursor[4]`-style compare on the three-character `wif` line would do exactly that.
 */
static const char *CommandName(DaguWifiCommandId id)
{
    switch (id) {
    case DAGU_WIFI_CMD_NOT_OURS: return "not-ours";
    case DAGU_WIFI_CMD_STATUS:   return "status";
    case DAGU_WIFI_CMD_PROBE:    return "probe";
    case DAGU_WIFI_CMD_PHASEB:   return "phaseb";
    case DAGU_WIFI_CMD_PHASEC:   return "phasec";
    case DAGU_WIFI_CMD_PHASEC2:  return "phasec2";
    case DAGU_WIFI_CMD_STACK:    return "stack";
    case DAGU_WIFI_CMD_NET:      return "net";
    case DAGU_WIFI_CMD_SCAN:     return "scan";
    case DAGU_WIFI_CMD_HELP:     return "help";
    case DAGU_WIFI_CMD_UNKNOWN:  return "unknown";
    }
    return "?";
}

static VOID CheckCmd(const char *line, DaguWifiCommandId want, const char *what)
{
    gChecks++;
    const DaguWifiCommandId got = dagu_wifi_classify_command(line);
    if (got != want) {
        std::printf("FAIL [%s] %s: \"%s\" -> %s, want %s\n", gSection, what,
                    (line != nullptr) ? line : "(null)", CommandName(got), CommandName(want));
        gFailures++;
    }
}

static VOID ConsoleFamily(VOID)
{
    Section("console");

    /* Not ours: the console must keep looking. */
    CheckCmd(nullptr, DAGU_WIFI_CMD_NOT_OURS, "a null line is nobody's");
    CheckCmd("", DAGU_WIFI_CMD_NOT_OURS, "an empty line is nobody's");
    CheckCmd("w", DAGU_WIFI_CMD_NOT_OURS, "a one-character line is nobody's");
    CheckCmd("wi", DAGU_WIFI_CMD_NOT_OURS, "a two-character line is nobody's");
    CheckCmd("wif", DAGU_WIFI_CMD_NOT_OURS, "a three-character line is nobody's");
    CheckCmd("wifi", DAGU_WIFI_CMD_NOT_OURS, "`wifi` without the dot is not the family");
    CheckCmd("wifix", DAGU_WIFI_CMD_NOT_OURS, "a longer word is not the family");
    CheckCmd("WIFI.STATUS", DAGU_WIFI_CMD_NOT_OURS, "the family is case-sensitive");
    CheckCmd("wi-fi.status", DAGU_WIFI_CMD_NOT_OURS, "another word is not the family");
    CheckCmd("bt.status", DAGU_WIFI_CMD_NOT_OURS, "the Bluetooth family is not ours");
    CheckCmd("status", DAGU_WIFI_CMD_NOT_OURS, "a bare command is not ours");

    /* Ours, and exactly the three sub-commands. */
    CheckCmd("wifi.status", DAGU_WIFI_CMD_STATUS, "wifi.status");
    CheckCmd("wifi.probe", DAGU_WIFI_CMD_PROBE, "wifi.probe");
    CheckCmd("wifi.phaseb", DAGU_WIFI_CMD_PHASEB, "wifi.phaseb");
    CheckCmd("wifi.help", DAGU_WIFI_CMD_HELP, "wifi.help");

    /* Leading blanks (the console trims them too, but the family owns its own line). */
    CheckCmd(" wifi.status", DAGU_WIFI_CMD_STATUS, "one leading space");
    CheckCmd("  \twifi.probe", DAGU_WIFI_CMD_PROBE, "leading blanks and a tab");
    CheckCmd("\twifi.help", DAGU_WIFI_CMD_HELP, "a leading tab");

    /* Trailing CR/LF and blanks: the console normally strips them, a raw serial line may not. */
    CheckCmd("wifi.status\r\n", DAGU_WIFI_CMD_STATUS, "a CRLF-terminated line");
    CheckCmd("wifi.status\n", DAGU_WIFI_CMD_STATUS, "an LF-terminated line");
    CheckCmd("wifi.status\r", DAGU_WIFI_CMD_STATUS, "a CR-terminated line");
    CheckCmd("wifi.probe\r\n", DAGU_WIFI_CMD_PROBE, "a CRLF-terminated probe");
    CheckCmd("wifi.help\r\n", DAGU_WIFI_CMD_HELP, "a CRLF-terminated help");
    CheckCmd("wifi.status ", DAGU_WIFI_CMD_STATUS, "a trailing space");
    CheckCmd("wifi.status\t", DAGU_WIFI_CMD_STATUS, "a trailing tab");
    CheckCmd("wifi.\r\n", DAGU_WIFI_CMD_UNKNOWN, "the family alone is ours but unknown");

    /* Whole-token rule: a longer sub-command is not a prefix match. */
    CheckCmd("wifi.", DAGU_WIFI_CMD_UNKNOWN, "the family alone is unknown");
    CheckCmd("wifi.status2", DAGU_WIFI_CMD_UNKNOWN, "wifi.status2 is not wifi.status");
    CheckCmd("wifi.stat", DAGU_WIFI_CMD_UNKNOWN, "wifi.stat is not wifi.status");
    CheckCmd("wifi.probes", DAGU_WIFI_CMD_UNKNOWN, "wifi.probes is not wifi.probe");
    CheckCmd("wifi.helper", DAGU_WIFI_CMD_UNKNOWN, "wifi.helper is not wifi.help");
    CheckCmd("wifi.Status", DAGU_WIFI_CMD_UNKNOWN, "a sub-command is case-sensitive");
    CheckCmd("wifi.na", DAGU_WIFI_CMD_UNKNOWN, "an unknown sub-command is still ours");

    /* Arguments after the token are the sub-command's business: the family still claims the line. */
    CheckCmd("wifi.probe noreset", DAGU_WIFI_CMD_PROBE, "wifi.probe with an argument");
    CheckCmd("wifi.status now", DAGU_WIFI_CMD_STATUS, "wifi.status with an argument");
    CheckCmd("wifi.probe\r\n\r\n", DAGU_WIFI_CMD_PROBE, "a probe followed by an extra blank");

    /* Exact-size heap lines: ASan turns one byte past the NUL into a failed run. */
    struct ExactLine {
        const char     *text;
        DaguWifiCommandId want;
    };
    static const ExactLine kExact[] = {
        {"", DAGU_WIFI_CMD_NOT_OURS},          {"w", DAGU_WIFI_CMD_NOT_OURS},
        {"wi", DAGU_WIFI_CMD_NOT_OURS},         {"wif", DAGU_WIFI_CMD_NOT_OURS},
        {"wifi", DAGU_WIFI_CMD_NOT_OURS},       {"wifi.", DAGU_WIFI_CMD_UNKNOWN},
        {"wifi.s", DAGU_WIFI_CMD_UNKNOWN},      {"wifi.st", DAGU_WIFI_CMD_UNKNOWN},
        {"wifi.status", DAGU_WIFI_CMD_STATUS},  {"wifi.probe", DAGU_WIFI_CMD_PROBE},
        {"wifi.phaseb", DAGU_WIFI_CMD_PHASEB},  {"wifi.help", DAGU_WIFI_CMD_HELP},
    };
    for (UINTN i = 0u; i < (sizeof(kExact) / sizeof(kExact[0])); i++) {
        const UINTN size = std::strlen(kExact[i].text) + 1u;
        char *copy = static_cast<char *>(std::malloc(size));
        Check(copy != nullptr, "a malloc'd console line");
        if (copy == nullptr) {
            continue;
        }
        std::memcpy(copy, kExact[i].text, size);
        CheckCmd(copy, kExact[i].want, "exact-size heap line");
        std::free(copy);
    }

    /* No fixed-size buffer in the parser: a long line is still just a token. */
    char longLine[512];
    std::memset(longLine, 'x', sizeof(longLine) - 1u);
    longLine[sizeof(longLine) - 1u] = '\0';
    CheckCmd(longLine, DAGU_WIFI_CMD_NOT_OURS, "a 511-byte line is not ours");

    std::memcpy(longLine, "wifi.", 5u);
    std::memset(longLine + 5, 'z', sizeof(longLine) - 6u);
    longLine[sizeof(longLine) - 1u] = '\0';
    CheckCmd(longLine, DAGU_WIFI_CMD_UNKNOWN, "a 511-byte wifi. line is ours but unknown");

    std::strcpy(longLine, "wifi.status");
    std::memset(longLine + 11, ' ', sizeof(longLine) - 12u);
    longLine[sizeof(longLine) - 1u] = '\0';
    CheckCmd(longLine, DAGU_WIFI_CMD_STATUS, "wifi.status followed by 500 blanks");
}

/* ---------------------------------------------------------------------------------------------
 * 5. Phase B: the decision layer, as pure functions.
 *
 * These pin the numbers phase-b-design.md derives by hand, because every one of them is a place
 * where a plausible-looking constant would still boot the machine and then abort the bus:
 * the CRC8 slot of BDF 0x0100, the SMR/S2CR encoding, which context bank is "free", the BAR0 size
 * arithmetic, and which MHI/BHI readings are pass/fail rather than merely recorded.
 */
static VOID PhaseBDecisionLayer(VOID)
{
    Section("phaseB-decide");

    /* PARF BDF->SID: crc8(be16(0x0100), poly 0x07, MSB first, init 0) == 0x15. */
    CheckU32(daguWifiBdfCrc8(0x0100u), 0x15u, "BDF 0x0100 hashes to slot 0x15");
    CheckU32(daguWifiBdfCrc8(0x0000u), 0x00u, "BDF 0x0000 hashes to slot 0x00");
    CheckU32(daguWifiBdfCrc8(0x0101u), daguWifiBdfCrc8(0x0101u), "hash is deterministic");
    CheckU32(daguWifiBdfSidEntry(0x0100u, 1u), 0x01000100u, "entry is BDF<<16 | sid<<8");
    CheckU32(daguWifiBdfSlotOffset(0x15u), 0x2054u, "slot 0x15 lives at PARF + 0x2054");
    CheckU32(daguWifiBdfSlotClass(0u, 0x0100u), DAGU_WIFI_BDF_SLOT_EMPTY, "all-zero slot is empty");
    CheckU32(daguWifiBdfSlotClass(0x01000100u, 0x0100u), DAGU_WIFI_BDF_SLOT_OURS, "our entry is ours");
    CheckU32(daguWifiBdfSlotClass(0x02000100u, 0x0100u), DAGU_WIFI_BDF_SLOT_FOREIGN,
             "a different BDF in our slot is a residue, not an empty slot");
    CheckStr(daguWifiBdfSlotClassName(DAGU_WIFI_BDF_SLOT_EMPTY), "empty", "slot class name: empty");
    CheckStr(daguWifiBdfSlotClassName(DAGU_WIFI_BDF_SLOT_OURS), "ours", "slot class name: ours");
    CheckStr(daguWifiBdfSlotClassName(DAGU_WIFI_BDF_SLOT_FOREIGN), "foreign",
             "slot class name: foreign");
    CheckStr(daguWifiBdfSlotClassName(0x7Fu), "?", "an unknown slot class names itself as unknown");
    /* The table is 256 crc8-indexed words; the last one ends exactly at CFG - 0x400. */
    CheckU32(DAGU_WIFI_PARF_BDF_TO_SID_SLOTS, 256u, "the table is 256 entries");
    CheckU32(daguWifiBdfSlotOffset(255u), 0x23FCu, "the last slot ends at PARF + 0x2400");
    Check((daguWifiBdfSlotOffset(255u) + 4u) <= DAGU_WIFI_PARF_BDF_TO_SID_CFG,
          "the table does not overlap PARF_BDF_TO_SID_CFG");
    /* The trap the design calls out: BDF 0x0000 and "empty" are the same word. */
    CheckU32(daguWifiBdfSlotClass(daguWifiBdfSidEntry(0x0000u, 0x00u), 0x0000u),
             DAGU_WIFI_BDF_SLOT_EMPTY, "the RC's own zero entry is indistinguishable from empty");

    /* SMMU capability decode: F5's XBL triple. */
    DaguWifiSmmuCaps caps;
    Check(daguWifiSmmuDecodeCaps(0x4C017E57u, 0x6000004Au, 0x00005111u, &caps),
          "the documented apps-SMMU capability triple decodes");
    CheckU32(caps.numSmr, 87u, "87 SMRs");
    CheckU32(caps.numCb, 74u, "74 context banks");
    CheckU32(caps.pages, 128u, "128 global pages");
    CheckU32(caps.cbBaseOff, 0x00080000u, "CB0 sits at SMMU + 0x80000");
    Check(!caps.exids, "EXIDS is clear, so SMR carries VALID");
    Check(caps.stage1Only, "stage-1 only: S2TS is clear");
    Check(!daguWifiSmmuDecodeCaps(0x4C017E57u, 0x6000004Au, 0x00004011u, &caps),
          "no 4 KiB page support is refused");
    Check(!daguWifiSmmuDecodeCaps(0x4C017E57u | BIT(8), 0x6000004Au, 0x00005111u, &caps),
          "EXIDS is refused (the SMR encoding would differ)");
    Check(!daguWifiSmmuDecodeCaps(0x4C017E57u | BIT(29), 0x6000004Au, 0x00005111u, &caps),
          "a stage-2 bank is refused (this IP has none)");
    Check(!daguWifiSmmuDecodeCaps(0x4C017E57u, 0x60000001u, 0x00005111u, &caps),
          "a single-bank SMMU is refused");

    /* Bank selection. The rule the device imposed: the top bank is the shared bypass bank, and a
     * bank is ours only when nothing routes to it, nothing translates through it, no table is
     * installed and no stage-2 owner claimed it -- NOT when its registers read all-zero, because on
     * this block they do not (CBAR 0x00010000 / SCTLR 0xE0 is XBL's handoff shape). That mistake is
     * what produced the on-device `berr=-25` with every bank rejected. */
    DaguWifiSmmuScan scan;
    daguWifiSmmuScanReset(&scan, 87u, 74u);
    daguWifiSmmuScanS2cr(&scan, 0x00000304u);   /* masked DPU stream -> bank 4 */
    daguWifiSmmuScanS2cr(&scan, 0x00000302u);   /* UFS -> bank 2 */
    CheckU32(daguWifiSmmuSelectBank(&scan), 72u,
             "NUMCB-1 is the shared bypass bank and is never handed out");
    CheckU32(daguWifiSmmuBankBusy(&scan, 73u, DAGU_WIFI_SMMU_CBAR_HANDOFF, 0u, 0u),
             DAGU_WIFI_CB_BUSY_RESERVED, "the top bank's only reason is RESERVED");
    CheckU32(daguWifiSmmuBankBusy(&scan, 4u, DAGU_WIFI_SMMU_CBAR_VALUE, 0u, 0u),
             DAGU_WIFI_CB_BUSY_REFERENCED, "a routed bank is REFERENCED and nothing else");

    /* The four real ownership signals, one at a time, plus the two shapes that are *not* one. */
    CheckU32(daguWifiSmmuBankBusy(&scan, 72u, DAGU_WIFI_SMMU_CBAR_HANDOFF,
                                  DAGU_WIFI_SMMU_CBAR_HANDOFF_SCTLR, 0u), 0u,
             "XBL's handoff CBAR/SCTLR shape is not ownership");
    CheckU32(daguWifiSmmuBankBusy(&scan, 72u, DAGU_WIFI_SMMU_CBAR_HANDOFF,
                                  DAGU_WIFI_SMMU_CB_SCTLR_VALUE, 0u),
             DAGU_WIFI_CB_BUSY_SCTLR_M, "SCTLR.M=1 means somebody is translating");
    CheckU32(daguWifiSmmuBankBusy(&scan, 72u, DAGU_WIFI_SMMU_CBAR_HANDOFF, 0u, 0x0000000000010000ULL),
             DAGU_WIFI_CB_BUSY_TTBR0, "an installed table is not takeable");
    CheckU32(daguWifiSmmuBankBusy(&scan, 72u, 0x00010001u, 0u, 0u),
             DAGU_WIFI_CB_BUSY_CBAR_VMID, "a CBAR VMID is a stage-2 owner");
    CheckU32(daguWifiSmmuBankBusy(&scan, 72u, 0x00030000u, 0u, 0u),
             DAGU_WIFI_CB_BUSY_CBAR_TYPE, "a CBAR S2_TRANS type is a stage-2 owner");
    CheckU32(daguWifiSmmuBankBusy(&scan, 72u, 0x00020000u, 0u, 0u),
             DAGU_WIFI_CB_BUSY_CBAR_TYPE, "S1_TRANS_S2_FAULT is not a reset value either");
    CheckU32(daguWifiSmmuBankBusy(&scan, 72u, DAGU_WIFI_SMMU_CBAR_VALUE, 0u, 0u), 0u,
             "the image we are about to write is not 'somebody's' either");
    CheckU32(daguWifiSmmuBankBusy(&scan, 72u, DAGU_WIFI_SMMU_CBAR_HANDOFF, 0u,
                                  0x0002000000000000ULL), 0u,
             "an ASID in TTBR0[63:48] is not an installed table");

    /* Walk the selector down by making the tail unusable one bank at a time. */
    daguWifiSmmuScanBank(&scan, 72u, DAGU_WIFI_SMMU_CBAR_HANDOFF, DAGU_WIFI_SMMU_CB_SCTLR_VALUE, 0u);
    CheckU32(daguWifiSmmuSelectBank(&scan), 71u, "a translating bank is skipped");
    daguWifiSmmuScanBank(&scan, 71u, 0x00030000u, 0u, 0u);
    CheckU32(daguWifiSmmuSelectBank(&scan), 70u, "a stage-2 CBAR is skipped");
    daguWifiSmmuScanBank(&scan, 70u, DAGU_WIFI_SMMU_CBAR_HANDOFF, 0u, 0x0000000000010000ULL);
    CheckU32(daguWifiSmmuSelectBank(&scan), 69u, "an installed TTBR0 is skipped");
    Check(daguWifiBankMaskGet(scan.usedCb, 4u), "bank 4 is marked referenced");
    Check(!daguWifiBankMaskGet(scan.usedCb, 0u), "an untouched bank is not referenced");
    CheckU32(daguWifiBankMaskCount(scan.usedCb), 2u, "two banks are referenced");
    /* Three, not four: this scan never visited NUMCB-1, and selectBank reserves it on the index
     * alone -- which is exactly the property being pinned (the real scan visits all 74 and also
     * records the bit). */
    CheckU32(daguWifiBankMaskCount(scan.busyCb), 3u,
             "three banks are busy by their own registers: 72 (M), 71 (stage-2 CBAR), 70 (TTBR0)");

    /* A TRANSLATE S2CR whose SMR is not VALID yet still names its bank (Linux writes S2CR first). */
    daguWifiSmmuScanReset(&scan, 87u, 74u);
    daguWifiSmmuScanS2crAny(&scan, daguWifiSmmuS2crTranslate(72u));
    Check(daguWifiBankMaskGet(scan.usedCb, 72u), "an S2CR names a bank even with no valid SMR");
    CheckU32(daguWifiSmmuSelectBank(&scan), 71u, "so the selector moves past it");
    CheckU32(scan.validSmrCount, 0u, "S2CR values alone do not count as valid SMRs");
    daguWifiSmmuScanSmr(&scan, 0u, 0x84020820u);
    daguWifiSmmuScanSmr(&scan, 1u, 0u);
    daguWifiSmmuScanSmr(&scan, 5u, 0u);
    CheckU32(scan.freeSmrSlot, 1u, "the first VALID-free SMR slot is where our route goes");
    CheckU32(scan.validSmrCount, 1u, "one valid SMR observed");

    /* Full table: no bank, no slot. */
    daguWifiSmmuScanReset(&scan, 87u, 74u);
    for (UINT32 i = 0u; i < 74u; i++) {
        daguWifiSmmuScanS2cr(&scan, daguWifiSmmuS2crTranslate(i));
    }
    CheckU32(daguWifiSmmuSelectBank(&scan), DAGU_WIFI_SMMU_SLOT_NONE, "all banks referenced -> none");
    for (UINT32 i = 0u; i < 87u; i++) {
        daguWifiSmmuScanSmr(&scan, i, daguWifiSmmuSmrForSid(i));
    }
    CheckU32(scan.freeSmrSlot, DAGU_WIFI_SMMU_SLOT_NONE, "full SMR table -> no free slot");

    /* Encoding. The one value that must never appear is TYPE=BYPASS(1); the design measured that
     * this family reads a BYPASS S2CR back as FAULT. */
    CheckU32(daguWifiSmmuS2crTranslate(7u), 0x00000307u, "S2CR = NSH shareability | cbndx");
    CheckU32(daguWifiSmmuS2crType(daguWifiSmmuS2crTranslate(7u)), DAGU_WIFI_SMMU_S2CR_TYPE_TRANS,
             "the route is TRANSLATE");
    CheckU32(daguWifiSmmuS2crBank(daguWifiSmmuS2crTranslate(0xABu)), 0xABu, "cbndx round-trips");
    CheckU32(daguWifiSmmuSmrForSid(DAGU_WIFI_EP_SID), 0x80001C01u, "SMR = VALID | SID 0x1c01");
    CheckU32(daguWifiSmmuS2crTranslate(0u) & (0x3u << 16), 0u, "no BYPASS bit is ever set");
    CheckU32(daguWifiSmmuCbSctlr(DAGU_WIFI_PHASEB_MODE_IDENTITY), 0x00001167u, "B-2 SCTLR.M=1");
    CheckU32(daguWifiSmmuCbSctlr(DAGU_WIFI_PHASEB_MODE_PASSTHROUGH), 0x00001166u,
             "B-1 clears only SCTLR.M");
    CheckU32(daguWifiSmmuCbSctlr(DAGU_WIFI_PHASEB_MODE_PASSTHROUGH) & DAGU_WIFI_SMMU_CB_SCTLR_M,
             0u, "B-1 has stage-1 translation off");
    CheckU32((UINT32)(daguWifiSmmuTtbr0(0x12345000u, 2u) >> 48), 2u, "ASID 2 lands in TTBR0[63:48]");

    /* Stage-1 geometry (T0SZ=32, 4 KiB granule). */
    CheckU32(daguWifiPtL1Index(0x92345000u), 2u, "L1 index is VA[31:30]");
    CheckU32(daguWifiPtL2Index(0x92345000u), 0x091u, "L2 index is VA[29:21]");
    CheckU32(daguWifiPtL3Index(0x92345000u), 0x145u, "L3 index is VA[20:12]");
    CheckU64(daguWifiPtTableDesc(0x90001000u), 0x90001003u, "table descriptor is pa|0b11");
    /* D2: AP[1] (bit 6) is set, so the leaf is pa|0xE43 and not the privileged-only pa|0xE03. This
     * is the encodings' one difference and the whole point of it: a privileged-only stage-1 leaf
     * fails every unprivileged requester's access with a permission fault that the walker reports
     * through a table that is otherwise perfect (Linux io-pgtable-arm.c:558-566 writes the same bit;
     * A650SmmuPageTable.h:18-24 keeps both encodings). */
    CheckU64(daguWifiPtLeaf(0x92345000u), 0x92345E43u, "leaf is pa|0xE43 (AP[1]=1)");
    CheckU64(DAGU_WIFI_PT_LEAF_BITS & (1ULL << 6u), 1ULL << 6u, "the leaf's AP[1] bit is set");
    CheckU64(DAGU_WIFI_PT_LEAF_BITS & (1ULL << 7u), 0u, "and AP[2] is clear, so it is read/write");
    UINT32 pages = 0u;
    Check(daguWifiPtRangeOk(0x90000000u, DAGU_WIFI_DMA_BYTES, &pages), "an 8 MiB aligned arena maps");
    CheckU32(pages, 2048u, "8 MiB is 2048 pages");
    Check(!daguWifiPtRangeOk(0x90000800u, DAGU_WIFI_DMA_BYTES, nullptr), "a misaligned arena is refused");
    Check(!daguWifiPtRangeOk(0x90000000u, 0u, nullptr), "an empty range is refused");
    /* A range above 4 GiB is *legal* now (36-bit IAS/OAS); what it changes is the geometry, not
     * whether it can be mapped. daguWifiPtRangeOk() answers the physical question only, and the
     * 4 GiB window is daguWifiPtT0szFor()'s business -- see phaseB-geometry. */
    Check(daguWifiPtRangeOk(0x100000000ULL, 0x1000u, nullptr),
          "a page above the 4 GiB VA window is a legal 36-bit physical range");
    CheckU32(daguWifiPtT0szFor(0x100000000ULL, 0x1000u), DAGU_WIFI_PT_T0SZ_28,
             "and it forces the 36-bit geometry instead of being refused");
    Check(!daguWifiPtRangeOk(0x1000000000ULL, 0x1000u, nullptr),
          "a page above the 36-bit OAS is refused: no descriptor could name it");
    Check(daguWifiPtRangeOk(0xFFFFF000ULL, 0x1000u, nullptr), "the last page under 4 GiB maps");
    Check(daguWifiPtRangeOk(0xFFFFF000ULL, 0x2000u, nullptr),
          "a range crossing 4 GiB is physically fine (it is mapped by 36-bit leaves)");
    CheckU32(daguWifiPtT0szFor(0xFFFFF000ULL, 0x2000u), DAGU_WIFI_PT_T0SZ_28,
             "but it needs T0SZ=28, which is exactly the geometry the caller derives");

    /* BAR0 sizing. */
    CheckU32(daguWifiBarSize(0xFF000004u), 0x01000000u, "16 MiB from a 64-bit BAR mask");
    Check(daguWifiBarIs64(0xFF000004u), "bit 2 says the BAR is 64-bit");
    CheckU32(daguWifiBarAssignValue(DAGU_WIFI_BAR0_BASE, 0xFF000004u), 0x61000004u,
             "the design's 0x61000004");
    CheckU32(daguWifiBarSize(0xFF000000u), 0x01000000u, "same size for a 32-bit BAR");
    Check(!daguWifiBarIs64(0xFF000000u), "a 32-bit BAR does not claim bit 2");
    CheckU32(daguWifiBarAssignValue(DAGU_WIFI_BAR0_BASE, 0xFF000000u), 0x61000000u,
             "32-bit assignment keeps the base");
    CheckU32(daguWifiBarSize(0u), 0u, "no decoder -> size 0");
    CheckU32(daguWifiBarSize(0xFFFFFFFFu), 0u, "an all-ones mask has no address bits");
    CheckU32(daguWifiMemBaseLimit(DAGU_WIFI_MEM_BASE, DAGU_WIFI_MEM_SIZE), 0x63F06030u,
             "DBI MEM_BASE_LIMIT = (limit & 0xFFF00000) | ((base >> 16) & 0xFFF0)");

    /* MSI. */
    const UINT32 msiCap64 = DAGU_WIFI_MSI_CAP_ID | (0x50u << 8) | (DAGU_WIFI_MSI_CAP_CONTROL64 << 16);
    Check(daguWifiMsiIs64(msiCap64), "the capability reports 64-bit addressing");
    const UINT32 ctrl = daguWifiMsiControlValue(msiCap64, DAGU_WIFI_MSI_MME_EXPONENT, true);
    CheckU32(ctrl, 0x00A15005u, "MSI control = 64-bit | MME=2 | enable");
    Check(daguWifiMsiControlEnabled(ctrl, DAGU_WIFI_MSI_MME_EXPONENT), "control reads back enabled");
    Check(!daguWifiMsiControlEnabled(ctrl, 1u), "a different MME is not accepted");
    CheckU32((daguWifiMsiControlValue(DAGU_WIFI_MSI_CAP_ID | (0x50u << 8), 2u, false) >> 16) & 1u,
             0u, "MSI Enable is a real bit");

    /* MHI / BHI judgement table. */
    DaguWifiMhiValues mhi;
    mhi.reglen = 0x1000u;
    mhi.ver = 0x00300000u;
    mhi.cfg = 0x00020880u;
    mhi.chdb = 0x0C00u;
    mhi.erdb = 0x0D00u;
    mhi.bhi = 0x0100u;
    mhi.bhie = 0x0224u;
    mhi.ctrl = 0u;
    mhi.status = 0u;
    CheckU32(daguWifiMhiFailMask(&mhi, DAGU_WIFI_BAR0_SIZE), 0u, "the 16 MiB-reservation layout passes");

    /* The shape the chip actually reports (`v67`): REGLEN 0x100, BHI at 0x100, BHIe at 0x224, all
     * inside a 1 MiB BAR0. This is the case `bstg=8 berr=-31` rejected with `bv=0x00000000`, so it
     * is pinned as a *passing* layout: BHI living after the MHI register block is normal. */
    DaguWifiMhiValues qca;
    qca.reglen = 0x0100u;
    qca.ver = 0x00300000u;
    qca.cfg = 0x00020880u;
    qca.chdb = 0x0C00u;
    qca.erdb = 0x0D00u;
    qca.bhi = 0x0100u;
    qca.bhie = 0x0224u;
    qca.ctrl = 0u;
    qca.status = 0u;
    CheckU32(daguWifiMhiFailMask(&qca, 0x00100000u), 0u,
             "the v67 first read (REGLEN 0x100, BHIOFF 0x100, 1 MiB BAR0) is a passing layout");
    Check(daguWifiMhiOffsetOk(0x0100u, 0x00100000u, DAGU_WIFI_BHI_BLOCK_BYTES),
          "an offset equal to REGLEN is inside the aperture and legal");
    Check(!daguWifiMhiOffsetOk(0x0100u, 0x0100u, DAGU_WIFI_BHI_BLOCK_BYTES),
          "but the same offset is refused when that is all the bytes that were mapped");
    Check(!daguWifiMhiOffsetOk(0x00100000u, 0x00100000u, 4u), "an offset at the end of the BAR is refused");
    Check(daguWifiMhiOffsetOk(0x000FFFFCu, 0x00100000u, 4u), "the last 4 bytes of the BAR are readable");
    Check(!daguWifiMhiOffsetOk(0x0000FFFEu, 0x00100000u, 4u), "a misaligned offset is refused");
    Check(!daguWifiMhiOffsetOk(0x00000080u, 0x00100000u, 4u), "an offset inside the MHI block is refused");
    qca.chdb = 0x00100000u;
    Check((daguWifiMhiFailMask(&qca, 0x00100000u) & DAGU_WIFI_MHI_FAIL_CHDB) != 0u,
          "CHDBOFF at the end of the mapped BAR fails");
    qca.chdb = 0x0C00u;
    qca.erdb = 0x00100000u;
    Check((daguWifiMhiFailMask(&qca, 0x00100000u) & DAGU_WIFI_MHI_FAIL_ERDB) != 0u,
          "ERDBOFF at the end of the mapped BAR fails");
    qca.erdb = 0x0D00u;
    qca.bhi = 0x000FFFF0u;
    Check((daguWifiMhiFailMask(&qca, 0x00100000u) & DAGU_WIFI_MHI_FAIL_BHIOFF) != 0u,
          "a BHI block that runs past a 1 MiB BAR fails");
    qca.bhi = 0x0100u;
    qca.bhie = 0x000FFFC0u;
    Check((daguWifiMhiFailMask(&qca, 0x00100000u) & DAGU_WIFI_MHI_FAIL_BHIEOFF) != 0u,
          "a BHIe block that runs past a 1 MiB BAR fails");
    qca.bhie = 0x0224u;
    CheckU32(daguWifiMhiFailMask(&qca, 0x00100000u), 0u, "and the untouched layout passes again");
    /* `daguWifiMhiOffsetOk` is a range rule, so the arithmetic must not wrap on a huge block. */
    Check(!daguWifiMhiOffsetOk(0x0400u, 0x00100000u, 0x00200000u), "a block bigger than the BAR is refused");

    mhi.reglen = 0u;
    Check((daguWifiMhiFailMask(&mhi, DAGU_WIFI_BAR0_SIZE) & DAGU_WIFI_MHI_FAIL_REGLEN) != 0u,
          "REGLEN 0 fails");
    Check((daguWifiMhiFailMask(&mhi, DAGU_WIFI_BAR0_SIZE) & DAGU_WIFI_MHI_FAIL_BHIOFF) != 0u,
          "and the sub-blocks are not judged as valid when REGLEN is not");
    mhi.reglen = 0x1000u;
    mhi.bhi = 0xF0u;
    Check((daguWifiMhiFailMask(&mhi, DAGU_WIFI_BAR0_SIZE) & DAGU_WIFI_MHI_FAIL_BHIOFF) != 0u,
          "BHIOFF below 0x100 fails");
    mhi.bhi = 0x0100u;
    mhi.bhie = 0x0FF0u;
    Check((daguWifiMhiFailMask(&mhi, 0x1000u) & DAGU_WIFI_MHI_FAIL_BHIEOFF) != 0u,
          "a BHIe block that runs past the mapped BAR fails");
    CheckU32(daguWifiMhiFailMask(&mhi, DAGU_WIFI_BAR0_SIZE), 0u,
             "the same BHIe offset is fine when the BAR is really that big");
    mhi.bhie = 0x0224u;
    mhi.status = 0xFFFFFFFFu;
    Check((daguWifiMhiFailMask(&mhi, DAGU_WIFI_BAR0_SIZE) & DAGU_WIFI_MHI_FAIL_STATUS) != 0u,
          "MHISTATUS all-ones means the link is dead");
    mhi.status = 0u;
    mhi.ctrl = DAGU_WIFI_MHI_CTRL_RESET;
    Check((daguWifiMhiFailMask(&mhi, DAGU_WIFI_BAR0_SIZE) & DAGU_WIFI_MHI_FAIL_CTRL) != 0u,
          "MHICTRL.RESET set means the read is meaningless");
    mhi.ctrl = 0u;
    mhi.reglen = 0x0800u;
    Check((daguWifiMhiFailMask(&mhi, 0x400u) & DAGU_WIFI_MHI_FAIL_REGLEN) != 0u,
          "REGLEN beyond the mapped BAR fails");
    CheckU32(daguWifiBhiVerCompose(2u, 1u), 0x00020001u, "BHI_VER = minor<<16 | major");
    Check(daguWifiBhiVerAlive(2u, 1u), "a real BHI version is alive");
    Check(!daguWifiBhiVerAlive(0xFFFFFFFFu, 0xFFFFFFFFu), "all-ones versions mean no BHI");
    CheckU32(daguWifiBhiFailMask(2u, 1u, DAGU_WIFI_BHI_EE_PBL, 0u), 0u, "PBL first read passes");
    Check((daguWifiBhiFailMask(2u, 1u, DAGU_WIFI_BHI_EE_AMSS, 0u) & DAGU_WIFI_MHI_FAIL_EXECENV) != 0u,
          "AMSS would mean firmware already ran");
    Check((daguWifiBhiFailMask(0xFFFFFFFFu, 1u, 0u, 0u) & DAGU_WIFI_MHI_FAIL_VER) != 0u,
          "a dead BHI version fails");
    Check((daguWifiBhiFailMask(2u, 1u, 0u, 3u << 30) & DAGU_WIFI_MHI_FAIL_BHISTAT) != 0u,
          "BHI_STATUS=ERROR fails");

    /* Gate: nothing but a completed Phase A with the QCA6390 passes. */
    DaguWifiPhaseAResult a;
    daguWifiPhaseAResultReset(&a);
    CheckI32(daguWifiPhaseBGateError(nullptr), DAGU_WIFI_B_ERR_ARG, "no Phase A record is an argument error");
    CheckI32(daguWifiPhaseBGateError(&a), DAGU_WIFI_B_ERR_GATE, "an IDLE record is refused");
    a.attempted = true;
    a.stage = DAGU_WIFI_STAGE_DONE;
    a.error = DAGU_WIFI_ERR_NONE;
    a.linkUp = false;
    a.epFound = true;
    a.epId = DAGU_WIFI_QCA_VENDOR_DEVICE;
    CheckI32(daguWifiPhaseBGateError(&a), DAGU_WIFI_B_ERR_GATE, "a down link is refused");
    a.linkUp = true;
    a.epId = 0x12340000u;
    CheckI32(daguWifiPhaseBGateError(&a), DAGU_WIFI_B_ERR_GATE, "another endpoint is refused");
    a.epId = DAGU_WIFI_QCA_VENDOR_DEVICE;
    CheckI32(daguWifiPhaseBGateError(&a), DAGU_WIFI_B_ERR_NONE, "L0 + 0x110117cb passes the gate");
    a.stage = DAGU_WIFI_STAGE_LINK;
    CheckI32(daguWifiPhaseBGateError(&a), DAGU_WIFI_B_ERR_GATE, "a stopped stage is refused");

    /* `wifi.phaseb [b1|b2]` argument parsing. */
    CheckI32(daguWifiPhaseBModeFromCommand(nullptr), DAGU_WIFI_PHASEB_ARG_BAD, "a null line has no mode");
    CheckI32(daguWifiPhaseBModeFromCommand("wifi.phaseb"), DAGU_WIFI_PHASEB_ARG_DEFAULT,
             "bare wifi.phaseb defaults (B-2)");
    CheckI32(daguWifiPhaseBModeFromCommand("wifi.phaseb b2"), DAGU_WIFI_PHASEB_ARG_B2, "b2");
    CheckI32(daguWifiPhaseBModeFromCommand("wifi.phaseb b1"), DAGU_WIFI_PHASEB_ARG_B1, "b1");
    CheckI32(daguWifiPhaseBModeFromCommand("wifi.phaseb identity"), DAGU_WIFI_PHASEB_ARG_B2, "identity");
    CheckI32(daguWifiPhaseBModeFromCommand("wifi.phaseb passthrough"), DAGU_WIFI_PHASEB_ARG_B1,
             "passthrough");
    CheckI32(daguWifiPhaseBModeFromCommand("  wifi.phaseb\tb1\r\n"), DAGU_WIFI_PHASEB_ARG_B1,
             "blanks and a CRLF do not change the mode");
    CheckI32(daguWifiPhaseBModeFromCommand("wifi.phaseb nope"), DAGU_WIFI_PHASEB_ARG_BAD,
             "an unknown argument is refused, never defaulted");
    CheckI32(daguWifiPhaseBModeFromCommand("wifi.phaseb b3"), DAGU_WIFI_PHASEB_ARG_BAD, "b3 is not a mode");
    CheckI32(daguWifiPhaseBModeFromCommand("wifi.phaseb b11"), DAGU_WIFI_PHASEB_ARG_BAD,
             "a longer token is not b1");
    CheckI32(daguWifiPhaseBModeFromCommand("wifi.phaseb b1 extra"), DAGU_WIFI_PHASEB_ARG_B1,
             "trailing words are ignored");

    /* Formatter: exact shape for a zeroed record, and the summary fields for a filled one. */
    DaguWifiPhaseBResult b;
    daguWifiPhaseBResultReset(&b);
    char line[DAGU_WIFI_PHASEB_LINE_MAX];
    daguWifiFormatPhaseBResult(&b, line, sizeof(line));
    CheckStr(line,
             "bstg=0 berr=0 mode=b2 cb=0 slot=0 s2cr=0x00000000 smr=0x00000000 bar0=0x00000000 "
             "barsz=0x00000000 cmd=0x0000 bhioff=0x000 bhieoff=0x000 bv=0x00000000 ee=0 "
             "reglen=0x00000000 gfsr=0x00000000 ncb=0 nsmr=0 parf_cfg=0x00000000 "
             "hash_before=0x00000000 hash_after=0x00000000 tnz=0 tnz_after=0 "
             "arena=0x000000000000/0x00000000 segs=0 t0sz=0 dma=0x0000000000 msi=none",
             "zeroed Phase B record");
    b.stage = DAGU_WIFI_B_STAGE_DONE;
    b.bank = 73u;
    b.smrSlot = 2u;
    b.s2cr = 0x00000349u;
    b.smr = 0x80001C01u;
    b.bar0Assigned = 0x61000004u;
    b.bar0Size = 0x01000000u;
    b.epCommand = 0x0002u;
    b.mhiBhi = 0x0100u;
    b.mhiBhie = 0x0224u;
    b.bhiVer = 0x00020001u;
    b.bhiExecEnv = 0u;
    b.mhiReglen = 0x1000u;
    daguWifiFormatPhaseBResult(&b, line, sizeof(line));
    Check(std::strstr(line, "cb=73") != nullptr, "the line reports the CB number");
    Check(std::strstr(line, "bar0=0x61000004") != nullptr, "the line reports BAR0");
    Check(std::strstr(line, "bhioff=0x100 bhieoff=0x224") != nullptr, "the line reports both BHI offsets");
    Check(std::strstr(line, "bv=0x00020001 ee=0") != nullptr, "the line reports BHI_VER and EE");
    Check(std::strstr(line, "cmd=0x0002") != nullptr, "the line reports the command register");

    /* The bank-scan diagnosis: the exact shape the next `berr=-25` has to be readable from. */
    daguWifiPhaseBResultReset(&b);
    b.stage = DAGU_WIFI_B_STAGE_SMMU;
    b.error = DAGU_WIFI_B_ERR_BANK;
    b.numCb = 74u;
    b.numSmr = 87u;
    b.idr0 = 0x4C017E57u;
    b.idr1 = 0x6000004Au;
    b.idr2 = 0x00005111u;
    b.pages = 128u;
    b.cbBaseOff = 0x00080000u;
    b.referencedBanks = 3u;
    b.busyBanks = 74u;
    b.tailCount = 2u;
    b.tailBank[0] = 73u;
    b.tailCbar[0] = DAGU_WIFI_SMMU_CBAR_HANDOFF;
    b.tailSctlr[0] = DAGU_WIFI_SMMU_CBAR_HANDOFF_SCTLR;
    b.tailTtbr0[0] = 0u;
    b.tailBusy[0] = DAGU_WIFI_CB_BUSY_RESERVED;
    b.tailBank[1] = 72u;
    b.tailCbar[1] = DAGU_WIFI_SMMU_CBAR_HANDOFF;
    b.tailSctlr[1] = DAGU_WIFI_SMMU_CB_SCTLR_VALUE;
    b.tailTtbr0[1] = 0u;
    b.tailBusy[1] = DAGU_WIFI_CB_BUSY_SCTLR_M;
    char bscan[DAGU_WIFI_PHASEB_SCAN_LINE_MAX];
    daguWifiFormatPhaseBBankScan(&b, bscan, sizeof(bscan));
    CheckStr(bscan,
             "bscan ncb=74 nsmr=87 idr0=0x4c017e57 idr1=0x6000004a idr2=0x00005111 "
             "pages=128 cboff=0x00080000 ref=3 busy=74 "
             "[73 cbar=0x00010000 sctlr=0x000000e0 ttbr0=0x0000000000000000 busy=0x20] "
             "[72 cbar=0x00010000 sctlr=0x00001167 ttbr0=0x0000000000000000 busy=0x02]",
             "bank-scan diagnosis line");
    daguWifiFormatPhaseBBankScan(nullptr, bscan, sizeof(bscan));
    Check(bscan[0] == '\0', "a null record clears the scan buffer");
    char tinyScan[8];
    daguWifiFormatPhaseBBankScan(&b, tinyScan, sizeof(tinyScan));
    Check(tinyScan[sizeof(tinyScan) - 1u] == '\0', "a short scan buffer is NUL-terminated");
    char tiny[8];
    daguWifiFormatPhaseBResult(&b, tiny, sizeof(tiny));
    Check(tiny[sizeof(tiny) - 1u] == '\0', "a short buffer is NUL-terminated");
    daguWifiFormatPhaseBResult(nullptr, tiny, sizeof(tiny));
    Check(tiny[0] == '\0', "a null record clears the buffer");
}

/* ---------------------------------------------------------------------------------------------
 * 6. Phase B: the real sequence against the fake SMMU/BAR0.
 */

static UINT32 fakeSmmuWord(const FakeDev &f, UINT32 offset)
{
    return f.mem[DAGU_WIFI_WIN_SMMU][offset / 4u];
}

struct PhaseBFixture {
    FakeDev                  dev;
    DaguWifiHal              hal;
    DaguWifiPhaseAResult     phaseA;
    DaguWifiPhaseBOptions    options;
    DaguWifiPhaseBResult     result;

    BOOL init(UINT32 mode = DAGU_WIFI_PHASEB_MODE_IDENTITY,
              UINT32 arenaRequest = DAGU_WIFI_PHASEB_ARENA_DEFAULT)
    {
        if (!fakeInit(&dev)) {
            return false;
        }
        fakeHalInit(&hal, &dev);
        daguWifiPhaseAResultReset(&phaseA);
        phaseA.attempted = true;
        phaseA.stage = DAGU_WIFI_STAGE_DONE;
        phaseA.error = DAGU_WIFI_ERR_NONE;
        phaseA.linkUp = true;
        phaseA.epFound = true;
        phaseA.epId = DAGU_WIFI_QCA_VENDOR_DEVICE;
        options.mode = mode;
        options.arenaRequest = arenaRequest;
        daguWifiPhaseBResultReset(&result);
        return true;
    }

    ~PhaseBFixture()
    {
        fakeFree(&dev);
    }

    INT32 run()
    {
        return daguWifiPhaseBRun(&hal, &phaseA, &options, &result);
    }
};

/* The pool is page-granular, so a table is found by its *physical* base rather than by an offset
 * into "the pool block": the walker passes each descriptor's base PA and gets the words back. This is
 * also the assertion that matters for the 6 GiB case -- the descriptor must name a page the run
 * actually allocated, not a page it assumed was next door. */
static const UINT32 *poolPageForPa(const FakeDev &f, UINT64 pa)
{
    for (UINT32 i = 0u; i < f.dmaCount; i++) {
        if (f.dmaPa[i] == (pa & ~0xFFFULL)) {
            return static_cast<const UINT32 *>(f.dmaVa[i]);
        }
    }
    return nullptr;
}

/* Walks the table the run built from a *device* address and checks it reaches the physical page the
 * test expects. This is the difference between "the run wrote some registers" and "the walker would
 * find memory", and it is the only assertion in the suite that proves the map is a translation rather
 * than an identity: the input (0xA0000000 + off) and the output (the arena's PA, which on `v72` was
 * 0x156b00000) are different numbers on purpose. Called once per arena page by the tests. */
static BOOL windowLeafOk(const FakeDev &f, UINT64 dma, UINT64 expectPa)
{
    const UINT32 *root = poolPageForPa(f, f.dmaPa[0]);
    if (root == nullptr) {
        return false;
    }
    const UINT32 l1 = daguWifiPtL1Index(dma);
    const UINT64 l2Desc = ((UINT64)root[l1 * 2u + 1u] << 32) | root[l1 * 2u];
    if ((l2Desc & 0x3u) != 0x3u) {
        return false;
    }
    const UINT32 *l2 = poolPageForPa(f, l2Desc);
    if (l2 == nullptr) {
        return false;
    }
    const UINT32 l2i = daguWifiPtL2Index(dma);
    const UINT64 l3Desc = ((UINT64)l2[l2i * 2u + 1u] << 32) | l2[l2i * 2u];
    if ((l3Desc & 0x3u) != 0x3u) {
        return false;
    }
    const UINT32 *l3 = poolPageForPa(f, l3Desc);
    if (l3 == nullptr) {
        return false;
    }
    const UINT32 l3i = daguWifiPtL3Index(dma);
    const UINT64 leaf = ((UINT64)l3[l3i * 2u + 1u] << 32) | l3[l3i * 2u];
    return ((leaf & ~0xFFFULL) == (expectPa & ~0xFFFULL)) &&
           ((leaf & DAGU_WIFI_PT_LEAF_BITS) == DAGU_WIFI_PT_LEAF_BITS);
}

/* Every page of every segment, walked from the window base: IOVA dmaBase + off must reach the physical
 * page the segment list names, for the whole arena and not just its first page. A stale table left
 * over from a rejected allocation shows up here as a leaf pointing at a page the run no longer owns,
 * and an identity map shows up as the arena's own address appearing in the leaf. */
static BOOL windowMapCoversArena(const FakeDev &f, const DaguWifiPhaseBResult &r)
{
    if ((r.arenaSegs == 0u) || (r.arenaPageBytes == 0u) || (r.dmaBase == 0u) ||
        (r.arenaSegs * r.arenaPageBytes != r.arenaBytes)) {
        return false;
    }
    for (UINT32 s = 0u; s < r.arenaSegs; s++) {
        for (UINT32 off = 0u; off < r.arenaPageBytes; off += DAGU_WIFI_PT_PAGE_BYTES) {
            const UINT64 dma = r.dmaBase + (UINT64)s * r.arenaPageBytes + off;
            if (!windowLeafOk(f, dma, r.arenaPa[s] + off)) {
                return false;
            }
        }
    }
    return true;
}

/* The host byte view of arena byte `off` -- per unit, because the ladder's arena is a list of blocks
 * (128 x 512 KiB on v2), not one allocation. Used by the tests that look at what the run wrote into
 * a fixed arena offset (m3.bin at 7 MiB), which used to be `arenaVa[0] + off` only while the whole
 * 64 MiB arrived as unit 0. */
static const UINT8 *arenaByteAt(const DaguWifiPhaseBResult &b, UINT64 off)
{
    if ((b.arenaSegs == 0u) || (b.arenaPageBytes == 0u)) {
        return nullptr;
    }
    const UINT64 unit = off / (UINT64)b.arenaPageBytes;

    if ((unit >= (UINT64)b.arenaSegs) || (b.arenaVa[unit] == nullptr)) {
        return nullptr;
    }
    const UINT8 *base = reinterpret_cast<const UINT8 *>(
        const_cast<UINT32 *>(const_cast<const volatile UINT32 *>(b.arenaVa[unit])));

    return base + (off - (unit * (UINT64)b.arenaPageBytes));
}

static INT32 firstWriteIndex(const FakeDev &f, UINT32 window, UINT32 offset, BOOL matchValue,
                             UINT32 value)
{
    return findEvent(f, kEvWrite, window, offset, matchValue, value);
}

static VOID CheckPhaseBNoForbiddenWrites(const FakeDev &f, const char *what)
{
    char label[160];
    BOOL busMaster = false;
    BOOL bypass = false;
    BOOL scr0 = false;

    for (UINT32 i = 0u; i < f.eventCount; i++) {
        const Event &e = f.events[i];
        if (e.kind != kEvWrite) {
            continue;
        }
        if ((e.window == DAGU_WIFI_WIN_CFG) && (e.offset == DAGU_WIFI_CFG_COMMAND) &&
            ((e.value & DAGU_WIFI_DBI_COMMAND_BUS_MASTER) != 0u)) {
            busMaster = true;
        }
        if ((e.window == DAGU_WIFI_WIN_SMMU) && (e.offset >= DAGU_WIFI_SMMU_S2CR_BASE) &&
            (e.offset < DAGU_WIFI_SMMU_SMR_BASE) &&
            (daguWifiSmmuS2crType(e.value) != DAGU_WIFI_SMMU_S2CR_TYPE_TRANS)) {
            bypass = true;
        }
        if ((e.window == DAGU_WIFI_WIN_SMMU) && (e.offset == DAGU_WIFI_SMMU_SCR0)) {
            scr0 = true;
        }
    }
    std::snprintf(label, sizeof(label), "%s: BUS_MASTER is never written", what);
    Check(!busMaster, label);
    std::snprintf(label, sizeof(label), "%s: every S2CR write is TRANSLATE (never BYPASS/FAULT)", what);
    Check(!bypass, label);
    std::snprintf(label, sizeof(label), "%s: sCR0 is never written", what);
    Check(!scr0, label);
}

static VOID CheckPhaseBRollback(const FakeDev &f, const char *what, BOOL routeWasInstalled)
{
    char label[160];

    if (routeWasInstalled) {
        BOOL smrGone = true;
        for (UINT32 i = 0u; i < DAGU_WIFI_SMMU_MAX_SMR; i++) {
            if (fakeSmmuWord(f, DAGU_WIFI_SMMU_SMR_BASE + 4u * i) ==
                daguWifiSmmuSmrForSid(DAGU_WIFI_EP_SID)) {
                smrGone = false;
            }
        }
        std::snprintf(label, sizeof(label), "%s: SMR route cleared", what);
        Check(smrGone, label);
    }

    const INT32 perstLow = findEvent(f, kEvWrite, DAGU_WIFI_WIN_TLMM,
                                     DAGU_WIFI_GPIO_PCIE0_PERST * DAGU_WIFI_TLMM_GPIO_STRIDE +
                                         DAGU_WIFI_TLMM_REG_IO,
                                     true, 0u);
    const INT32 wlanLow = findEvent(f, kEvWrite, DAGU_WIFI_WIN_TLMM,
                                    DAGU_WIFI_GPIO_WLAN_EN * DAGU_WIFI_TLMM_GPIO_STRIDE +
                                        DAGU_WIFI_TLMM_REG_IO,
                                    true, 0u);
    std::snprintf(label, sizeof(label), "%s: PERST# held low on the way out", what);
    Check(perstLow >= 0, label);
    std::snprintf(label, sizeof(label), "%s: WLAN_EN held low on the way out", what);
    Check(wlanLow >= 0, label);

    if (routeWasInstalled) {
        INT32 lastSmmuWrite = -1;
        for (UINT32 i = 0u; i < f.eventCount; i++) {
            if ((f.events[i].kind == kEvWrite) && (f.events[i].window == DAGU_WIFI_WIN_SMMU)) {
                lastSmmuWrite = (INT32)i;
            }
        }
        std::snprintf(label, sizeof(label), "%s: the route is torn down before PERST# drops", what);
        Check((lastSmmuWrite >= 0) && (perstLow > lastSmmuWrite), label);
    }

    BOOL stillMapped = false;
    for (UINT32 i = 0u; i < DAGU_WIFI_WIN_COUNT; i++) {
        if (f.mapped[i]) {
            stillMapped = true;
        }
    }
    std::snprintf(label, sizeof(label), "%s: no window left mapped", what);
    Check(!stillMapped, label);

    std::snprintf(label, sizeof(label), "%s: every DMA allocation released (%u held)", what,
                  (unsigned)f.dmaCount);
    Check(f.dmaCount == 0u, label);
}

static VOID PhaseBHappyPath(VOID)
{
    Section("phaseB-happy");
    PhaseBFixture fx;
    Check(fx.init(), "fake device allocated");
    if (fx.dev.mem[0] == nullptr) {
        return;
    }

    const INT32 rc = fx.run();
    const DaguWifiPhaseBResult &r = fx.result;

    CheckI32(rc, DAGU_WIFI_B_ERR_NONE, "returns 0");
    CheckU32(r.stage, DAGU_WIFI_B_STAGE_DONE, "stage is DONE");
    Check(r.gateOk, "the Phase A gate passed");
    Check(r.attempted, "attempted is set");
    CheckU32(r.mode, DAGU_WIFI_PHASEB_MODE_IDENTITY, "identity mode");
    /* The map is a *translation* now: device 0xA0000000, memory wherever the allocator put it. These
     * four assertions are the C1-2 fix in one place -- the firmware-visible base is a constant below
     * 4 GiB no matter what the arena's physical address is, and identityMap says so honestly. */
    CheckU64(r.dmaBase, DAGU_WIFI_IOVA_BASE, "the arena is published at the fixed 0xA0000000 window");
    Check(!r.identityMap, "which is a translation, not an identity");
    CheckU32(r.arenaBytes, DAGU_WIFI_DMA_BYTES, "8 MiB arena");
    CheckU32(r.arenaSegs, 1u, "one physically contiguous block was enough (no fallback needed)");
    CheckU32(r.arenaPageBytes, DAGU_WIFI_DMA_BYTES, "the whole arena is one segment");
    Check(r.dmaBase + (UINT64)r.arenaBytes <= DAGU_WIFI_PT_VA_LIMIT_4G,
          "the whole device window is inside 4 GiB");
    CheckU32(r.t0sz, DAGU_WIFI_PT_T0SZ_32, "the window map always runs the GPU's T0SZ=32 geometry");
    CheckU32((UINT32)r.rootPa, (UINT32)fx.dev.dmaPa[0], "TTBR0 points at the pool's root table");

    CheckU32(r.numSmr, 87u, "87 SMRs read back");
    CheckU32(r.numCb, 74u, "74 banks read back");
    CheckU32(r.cbBaseOff, 0x00080000u, "CB0 at +0x80000");
    CheckU32(r.bank, 72u, "private bank is the tail-most takeable one (73 is the bypass bank)");
    CheckU32(r.smrSlot, 2u, "SMR slot 2 is the first VALID-free one");
    CheckU32(r.smr, 0x80001C01u, "SMR reads back VALID | 0x1c01");
    CheckU32(r.s2cr, 0x00000348u, "S2CR reads back TRANSLATE | bank 72");
    CheckU32(r.cbCbar, DAGU_WIFI_SMMU_CBAR_VALUE, "CBAR is S1_TRANS_S2_BYPASS");
    CheckU32(r.cbSctlr, DAGU_WIFI_SMMU_CB_SCTLR_VALUE, "SCTLR is the stage-1 image");
    CheckU32(r.cbTtbr0Lo, (UINT32)(r.rootPa & 0xFFFFFFFFu), "TTBR0 low half");
    /* The bank-scan record, on the success path too: these are the numbers that were missing when
     * the device answered `berr=-25`. */
    CheckU32(r.referencedBanks, 2u, "two banks are routed (the DPU stream and UFS)");
    CheckU32(r.busyBanks, 2u, "only the bypass bank and the translating bank are refused");
    CheckU32(r.tailCount, DAGU_WIFI_PHASEB_TAIL_BANKS, "three tail banks were captured");
    CheckU32(r.tailBank[0], 73u, "tail entry 0 is NUMCB-1");
    CheckU32(r.tailCbar[0], DAGU_WIFI_SMMU_CBAR_HANDOFF, "which still reads XBL's handoff CBAR");
    CheckU32(r.tailSctlr[0], DAGU_WIFI_SMMU_CBAR_HANDOFF_SCTLR,
             "and XBL's SCTLR fault bits with M clear");
    CheckU32(r.tailBusy[0], DAGU_WIFI_CB_BUSY_RESERVED,
             "refused because the storage/display bypass bank owns it");
    CheckU32(r.tailBusy[1], 0u, "the bank actually taken carried no ownership signal");
    CheckU32(r.tailTtbr0[1], 0u, "and no table was installed");
    CheckU32(r.bdfHash, 0x15u, "BDF 0x0100 hashed to 0x15");
    CheckU32(r.bdfEntry, 0x01000100u, "the slot holds BDF<<16 | pcie_sid");
    CheckU32(r.bdfHashBefore, 0u, "the fixture's slot started empty");
    CheckU32(r.bdfHashAfter, 0x01000100u, "and reads back our entry");
    CheckU32(r.bdfSlotClass, DAGU_WIFI_BDF_SLOT_EMPTY, "boot-time slot was classified empty");
    CheckU32(r.bdfTableNonzero, 0u, "the fixture's table started all-zero");
    CheckU32(r.bdfTableDirtyAfter, 0u, "and is still all-zero after the wipe");
    Check(r.bdfTableCleared, "the table was zeroed before the entry was written");
    CheckU32(r.parfCfg, 0u, "PARF_BDF_TO_SID_CFG read as 0");
    CheckU32(r.parfCfgAfter, 0u, "and stays 0: the bypass bit is clear");
    Check(!r.bdfPreexisting, "the slot was empty, so Phase B wrote it");
    /* The bypass bit was already clear, so CFG must not be written at all: its other bits are
     * undocumented here and a pointless read-modify-write is how a bring-up sets a bit nobody
     * understands. */
    Check(firstWriteIndex(fx.dev, DAGU_WIFI_WIN_PARF, DAGU_WIFI_PARF_BDF_TO_SID_CFG, false, 0u) < 0,
          "an already-clear CFG bypass bit is not written back");
    CheckU32(r.bar0Mask, 0xFFF00004u, "sizing mask");
    CheckU32(r.bar0Size, 0x00100000u, "BAR0 decodes the 1 MiB the QCA6390 reports");
    CheckU32(r.bar0Assigned, 0x61000004u, "BAR0 assigned to 0x61000004");
    /* The outbound window is sized by the *decoded* 1 MiB, not by the 16 MiB aperture constant: a
     * 16 MiB region would forward CPU accesses the endpoint does not decode. */
    CheckU32(fakeMemRead(&fx.dev, DAGU_WIFI_WIN_ATU,
                         daguWifiIatuRegOffset(1u, DAGU_WIFI_ATU_LOWER_LIMIT)),
             0x610FFFFFu, "iATU region 1 ends exactly at the end of the decoded BAR0");
    CheckU32(fakeMemRead(&fx.dev, DAGU_WIFI_WIN_ATU,
                         daguWifiIatuRegOffset(1u, DAGU_WIFI_ATU_UPPER_LIMIT)),
             0u, "and its upper limit is 0");
    CheckU32(r.epCommand, DAGU_WIFI_DBI_COMMAND_MEM_SPACE, "only MEM_SPACE is set");
    CheckU32(r.rpMemWin, 0x63F06030u, "DBI MEM_BASE_LIMIT");
    CheckU32(r.atuCr2, DAGU_WIFI_ATU_REGION_ENABLE, "iATU region 1 is enabled");
    CheckU32(r.mhiReglen, 0x00000100u, "MHI REGLEN is the 0x100-byte register block");
    CheckU32(r.mhiBhie, DAGU_WIFI_BHIEOFF_QCA6390, "BHIe offset is the QCA6390 value");
    CheckU32(r.mhiBhi, 0x0100u, "BHI offset");
    CheckU32(r.mhiBhi, r.mhiReglen, "BHIOFF == REGLEN is this chip's layout, not a bus failure");
    Check(r.mhiRecorded, "the BHI block was read (the layout judgement accepted the offsets)");
    CheckU32(r.bhiMinor, 2u, "BHI_BHIVERSION_MINOR read as 2");
    CheckU32(r.bhiMajor, 1u, "BHI_BHIVERSION_MAJOR read as 1");
    CheckU32(r.bhiVer, DAGU_WIFI_BHI_VER_QCA6390, "BHI_VER 0x00020001");
    CheckU32(r.bhiExecEnv, DAGU_WIFI_BHI_EE_PBL, "execution environment is PBL");
    CheckU32(r.mhiFail, 0u, "no MHI judgement failed");
    CheckU32(r.msiFail, DAGU_WIFI_MSI_FAIL_NONE, "MSI configuration stuck");
    CheckU32(r.msiCapOff, 0x40u, "MSI capability at 0x40");
    CheckU32(r.msiData, 0u, "Message Data is 0: the sink is polled, never decoded");
    /* The sink is the last 4 KiB of the arena -- no allocation, and inside the identity map, so the
     * MSI write is translated like any other DMA once BUS_MASTER goes on. */
    CheckU64(r.msiSinkPa, r.arenaPa[0] + (UINT64)r.arenaBytes - DAGU_WIFI_MSI_SINK_BYTES,
             "the MSI sink is the arena's last 4 KiB");
    CheckU32(r.msiMode, DAGU_WIFI_MSI_MODE_ARMED, "and a 64-bit capability can name it");
    /* The capability is armed with the *device* address of the sink, not its physical one: on this
     * board that is 0xA07FF000 while the memory behind it is wherever the arena landed. Getting this
     * pair the wrong way round is the same class of defect as the C1-2 IMGADDR. */
    CheckU64(r.msiSinkDma, DAGU_WIFI_IOVA_BASE + (UINT64)r.arenaBytes - DAGU_WIFI_MSI_SINK_BYTES,
             "the sink's device address is the window tail");
    CheckU32(r.msiAddrLo, (UINT32)(r.msiSinkDma & 0xFFFFFFFFu), "Message Address = sink's device half");
    CheckU32(r.msiAddrHi, (UINT32)(r.msiSinkDma >> 32), "Message Address high half = device high half");
    Check(daguWifiMsiControlEnabled(r.msiControl, DAGU_WIFI_MSI_MME_EXPONENT), "MSI enabled, 4 vectors");
    CheckU32(r.gfsr, 0u, "no global fault at exit");

    /* Order: S2CR first, SMR second (the reverse leaves the SID pointing at cbndx 0 briefly). */
    const INT32 s2crWrite = firstWriteIndex(fx.dev, DAGU_WIFI_WIN_SMMU,
                                            DAGU_WIFI_SMMU_S2CR_BASE + 4u * 2u, false, 0u);
    const INT32 smrWrite = firstWriteIndex(fx.dev, DAGU_WIFI_WIN_SMMU,
                                           DAGU_WIFI_SMMU_SMR_BASE + 4u * 2u, false, 0u);
    Check((s2crWrite >= 0) && (smrWrite >= 0) && (s2crWrite < smrWrite), "S2CR is written before SMR");

    /* Order: the page tables are cleaned before SCTLR.M is set. */
    INT32 flushIndex = -1;
    INT32 sctlrIndex = -1;
    for (UINT32 i = 0u; i < fx.dev.eventCount; i++) {
        const Event &e = fx.dev.events[i];
        if ((e.kind == kEvFlush) && (flushIndex < 0)) {
            flushIndex = (INT32)i;
        }
        if ((e.kind == kEvWrite) && (e.window == DAGU_WIFI_WIN_SMMU) &&
            (e.offset == r.cbBaseOff + r.bank * DAGU_WIFI_PT_PAGE_BYTES + DAGU_WIFI_SMMU_CB_SCTLR) &&
            (sctlrIndex < 0)) {
            sctlrIndex = (INT32)i;
        }
    }
    Check((flushIndex >= 0) && (sctlrIndex >= 0) && (flushIndex < sctlrIndex),
          "the tables are flushed before SCTLR.M");

    /* Order: BAR0 has to exist before the MHI read can see anything. */
    const INT32 barAssign = firstWriteIndex(fx.dev, DAGU_WIFI_WIN_CFG, DAGU_WIFI_CFG_BAR0, true,
                                            0x61000004u);
    INT32 mhiRead = -1;
    for (UINT32 i = 0u; i < fx.dev.eventCount; i++) {
        if ((fx.dev.events[i].kind == kEvRead) && (fx.dev.events[i].window == DAGU_WIFI_WIN_BAR0) &&
            (fx.dev.events[i].offset == DAGU_WIFI_MHI_REGLEN)) {
            mhiRead = (INT32)i;
            break;
        }
    }
    Check((barAssign >= 0) && (mhiRead > barAssign), "BAR0 is assigned before the MHI read");

    /* The identity table really walks to a leaf for *every* page of the arena. */
    Check(windowMapCoversArena(fx.dev, r), "every arena page walks from 0xA0000000 to its own PA");

    /* Allocations: one page per table + the arena + the sink, all deliberately kept for Phase C.
     * The pool is page-granular because the walker addresses tables by physical base -- a contiguous
     * 49-page block is exactly the ask that comes back empty on a fragmented machine. */
    CheckU32(fx.dev.dmaAllocCount, DAGU_WIFI_PT_POOL_TABLES + 1u, "49 pool pages + the arena");
    CheckU32(fx.dev.dmaBytes[0], DAGU_WIFI_PT_PAGE_BYTES, "the pool is allocated one 4 KiB page at a time");
    CheckU32(fx.dev.dmaBytes[DAGU_WIFI_PT_POOL_TABLES], DAGU_WIFI_DMA_BYTES,
             "then the arena, one contiguous 8 MiB block");
    CheckU32(fx.dev.dmaCount, DAGU_WIFI_PT_POOL_TABLES + 1u,
             "and nothing else: the sink is carved out of the arena, not allocated");
    CheckU32(fx.dev.dmaFreeCount, 0u, "nothing is released on success");
    Check(fx.dev.flushCount >= 2u, "the pool and the arena were both cleaned");
    Check(fx.dev.wcMapCount >= 1u, "BAR0 was mapped write-combining");

    CheckPhaseBNoForbiddenWrites(fx.dev, "happy path");

    BOOL stillMapped = false;
    for (UINT32 i = 0u; i < DAGU_WIFI_WIN_COUNT; i++) {
        if (fx.dev.mapped[i]) {
            stillMapped = true;
        }
    }
    Check(!stillMapped, "every window is unmapped on the success path");
    Check(!fx.dev.overflow, "event log did not overflow");

    char line[DAGU_WIFI_PHASEB_LINE_MAX];
    daguWifiFormatPhaseBResult(&r, line, sizeof(line));
    Check(std::strstr(line, "bstg=10 berr=0 mode=b2") != nullptr, "status line stage/mode");
    Check(std::strstr(line, "bv=0x00020001 ee=0") != nullptr, "status line BHI summary");
}

/* ---------------------------------------------------------------------------------------------
 * 5b. `bstg=8 berr=-31`: the MHI/BHI layout judgement.
 *
 * `v67` printed `reglen=0x100 bhioff=0x100 bhieoff=0x224 ee=0` with `bv=0x00000000`. The reads were
 * right and the judgement was wrong: BHIOFF == REGLEN and the BHI block extending past the MHI
 * register block is this chip's normal layout, and the old rule ("the sub-block must fit inside
 * REGLEN") refused exactly that. These cases pin both halves of the fix: the real shape must reach
 * `berr=0` through the MSI stage, and a genuinely out-of-range offset must still fail -- with
 * `rec=0` and the failing bit on the `bmhi` line, so "never asked" can no longer look like
 * "answered zero" in a log.
 */
static VOID PhaseBMhiLayout(VOID)
{
    Section("phaseB-mhi-layout");

    /* 1. The 1 MiB BAR0 and the 0x100-byte MHI block: the exact shape `-31` rejected. */
    {
        PhaseBFixture fx;
        Check(fx.init(), "1 MiB BAR fixture");
        if (fx.dev.mem[0] == nullptr) {
            return;
        }
        const INT32 rc = fx.run();
        const DaguWifiPhaseBResult &r = fx.result;

        CheckI32(rc, DAGU_WIFI_B_ERR_NONE, "a 1 MiB BAR0 with REGLEN 0x100 completes");
        CheckU32(r.stage, DAGU_WIFI_B_STAGE_DONE, "and reaches DONE, past the MSI stage");
        CheckU32(r.mhiFail, 0u, "no MHI field failed");
        CheckU32(r.msiFail, DAGU_WIFI_MSI_FAIL_NONE, "the MSI sink is configured");
        CheckU32(r.bhiVer, DAGU_WIFI_BHI_VER_QCA6390, "BHI_VER is 0x00020001, not zero");
        Check(r.mhiRecorded, "the BHI block was read");

        char line[DAGU_WIFI_PHASEB_BMHI_LINE_MAX];
        daguWifiFormatPhaseBMhi(&r, line, sizeof(line));
        Check(std::strstr(line, "bhi_min=0x0002") != nullptr, "bmhi: minor version");
        Check(std::strstr(line, "bhi_maj=0x0001") != nullptr, "bmhi: major version");
        Check(std::strstr(line, "bhi_ee=0") != nullptr, "bmhi: execution environment is PBL");
        Check(std::strstr(line, "bhi_st=0x00000000") != nullptr, "bmhi: BHI status");
        Check(std::strstr(line, "mhi_fail=0x000") != nullptr, "bmhi: a clean judgement");
        Check(std::strstr(line, "rec=1") != nullptr, "bmhi: the BHI block was read");
        Check(std::strstr(line, "mhiver=0x00300000") != nullptr, "bmhi: MHIVER");
        Check(std::strstr(line, "chdboff=0x00000c00") != nullptr, "bmhi: CHDBOFF");
        Check(std::strstr(line, "erdboff=0x00000d00") != nullptr, "bmhi: ERDBOFF");
        Check(std::strstr(line, "msi_ctrl=0x") != nullptr, "bmhi: the MSI control word");
        Check(std::strstr(line, "msi_addr=0x") != nullptr, "bmhi: the MSI sink address");
        Check(std::strstr(line, "msi_data=0x00000000") != nullptr, "bmhi: Message Data");
        CheckU32(r.msiAddrHi, 0u, "the 64-bit Message Address high half did not stick (sink < 4 GiB)");
    }

    /* 2. A BHIe offset outside the 1 MiB BAR must still fail -- and fail *informatively*. */
    {
        PhaseBFixture fx;
        Check(fx.init(), "out-of-range BHIe fixture");
        if (fx.dev.mem[0] == nullptr) {
            return;
        }
        fx.dev.mhiBhie = 0x001FFFF0u;   /* + 0x7C runs past the 1 MiB BAR0 */

        const INT32 rc = fx.run();
        const DaguWifiPhaseBResult &r = fx.result;

        CheckI32(rc, DAGU_WIFI_B_ERR_MHI, "a BHIe outside the BAR is berr=-31");
        CheckU32(r.stage, DAGU_WIFI_B_STAGE_MHI, "at the MHI stage");
        Check((r.mhiFail & DAGU_WIFI_MHI_FAIL_BHIEOFF) != 0u, "and BHIEOFF is the field that refused");
        Check((r.mhiFail & DAGU_WIFI_MHI_FAIL_BHIOFF) == 0u, "BHIOFF itself was legal");
        Check(!r.mhiRecorded, "the BHI block was never read, so rec=0");
        CheckU32(r.bhiVer, 0u, "bv stays 0 because nothing was read (not because the chip said 0)");

        char line[DAGU_WIFI_PHASEB_BMHI_LINE_MAX];
        daguWifiFormatPhaseBMhi(&r, line, sizeof(line));
        Check(std::strstr(line, "mhi_fail=0x010") != nullptr, "bmhi names BHIEOFF (BIT(4))");
        Check(std::strstr(line, "rec=0") != nullptr, "and says the BHI was not measured");
    }

    /* 3. A BAR0 larger than the reserved aperture is refused before anything is mapped. */
    {
        PhaseBFixture fx;
        Check(fx.init(), "oversized BAR fixture");
        if (fx.dev.mem[0] == nullptr) {
            return;
        }
        fx.dev.bar0Mask = 0xFE000004u;   /* 32 MiB > DAGU_WIFI_BAR0_SIZE */

        const INT32 rc = fx.run();
        CheckI32(rc, DAGU_WIFI_B_ERR_BAR, "a 32 MiB BAR0 is berr=-30");
        CheckU32(fx.result.stage, DAGU_WIFI_B_STAGE_BAR, "at the BAR stage");
        CheckU32(fx.result.bar0Size, 0x02000000u, "the size that was refused is recorded");
        Check(fx.result.mhiReglen == 0u, "and no MHI register was read");
    }

    /* 4. The 16 MiB reservation still works when a part really decodes a 16 MiB BAR. */
    {
        PhaseBFixture fx;
        Check(fx.init(), "16 MiB BAR fixture");
        if (fx.dev.mem[0] == nullptr) {
            return;
        }
        fx.dev.bar0Mask = 0xFF000004u;   /* 16 MiB, the aperture constant */

        const INT32 rc = fx.run();
        CheckI32(rc, DAGU_WIFI_B_ERR_NONE, "a 16 MiB BAR0 still completes");
        CheckU32(fx.result.bar0Size, DAGU_WIFI_BAR0_SIZE, "bar0Size is the 16 MiB it decoded");
        CheckU32(fakeMemRead(&fx.dev, DAGU_WIFI_WIN_ATU,
                             daguWifiIatuRegOffset(1u, DAGU_WIFI_ATU_LOWER_LIMIT)),
                 0x61FFFFFFu, "and the outbound window follows it, not the constant");
    }
}

static VOID PhaseBPassthrough(VOID)
{
    Section("phaseB-b1");
    PhaseBFixture fx;
    Check(fx.init(DAGU_WIFI_PHASEB_MODE_PASSTHROUGH), "fake device allocated");
    if (fx.dev.mem[0] == nullptr) {
        return;
    }
    const INT32 rc = fx.run();
    const DaguWifiPhaseBResult &r = fx.result;

    CheckI32(rc, DAGU_WIFI_B_ERR_NONE, "B-1 also completes");
    CheckU32(r.mode, DAGU_WIFI_PHASEB_MODE_PASSTHROUGH, "mode is B-1");
    Check(!r.identityMap, "no identity table in B-1");
    CheckU32((UINT32)r.rootPa, 0u, "TTBR0 has no root table");
    CheckU32(r.cbSctlr, 0u, "SCTLR.M=0 on QcomAppsSmmu shared bypass bank");
    CheckU32(r.cbTtbr0Lo, 0u, "TTBR0 low half is empty without a root table");
    CheckU32(r.cbTtbr0Hi, 0u, "shared bypass bank leaves TTBR0 high half clear");
    CheckU32(fx.dev.dmaAllocCount, 1u, "only the MSI sink is allocated in B-1");
    /* One clean: the sink page, before the capability is armed. No tables exist to clean in B-1. */
    CheckU32(fx.dev.flushCount, 1u, "only the sink page is cleaned in B-1");
    CheckU32(r.bank, 73u, "QcomAppsSmmu AttachBypass routes B-1 onto the shared bypass bank");
    CheckU32(r.epCommand & DAGU_WIFI_DBI_COMMAND_BUS_MASTER, 0u, "still no BUS_MASTER");
    CheckPhaseBNoForbiddenWrites(fx.dev, "b1");
}

static VOID CheckPhaseBCbDisabled(const PhaseBFixture &fx, const char *what)
{
    const UINT32 cb = fx.result.cbBaseOff + fx.result.bank * DAGU_WIFI_PT_PAGE_BYTES;
    char label[160];

    std::snprintf(label, sizeof(label), "%s: the context bank is disabled again (SCTLR.M=0)", what);
    CheckU32(fakeSmmuWord(fx.dev, cb + DAGU_WIFI_SMMU_CB_SCTLR) & DAGU_WIFI_SMMU_CB_SCTLR_M, 0u,
             label);
    std::snprintf(label, sizeof(label), "%s: and its TTBR0 no longer points at freed tables", what);
    CheckU32(fakeSmmuWord(fx.dev, cb + DAGU_WIFI_SMMU_CB_TTBR0), 0u, label);
}

static VOID PhaseBRollbacks(VOID)
{
    Section("phaseB-rollback");

    /* 1. The Phase A gate: nothing may be touched at all. */
    {
        PhaseBFixture fx;
        Check(fx.init(), "gate fixture");
        fx.phaseA.linkUp = false;
        const INT32 rc = fx.run();
        CheckI32(rc, DAGU_WIFI_B_ERR_GATE, "a down link refuses Phase B");
        CheckU32(fx.result.stage, DAGU_WIFI_B_STAGE_GATE, "refusal happens at the gate stage");
        CheckU32(fx.dev.eventCount, 0u, "not one MMIO access before the gate passes");
        CheckU32(fx.dev.dmaAllocAttempts, 0u, "not even an allocation");
    }

    /* 2. All banks referenced: no bank, and no writes. */
    {
        PhaseBFixture fx;
        Check(fx.init(), "bank fixture");
        for (UINT32 i = 0u; i < 74u; i++) {
            fx.dev.mem[DAGU_WIFI_WIN_SMMU][(DAGU_WIFI_SMMU_S2CR_BASE + 4u * i) / 4u] =
                daguWifiSmmuS2crTranslate(i);
            fx.dev.mem[DAGU_WIFI_WIN_SMMU][(DAGU_WIFI_SMMU_SMR_BASE + 4u * i) / 4u] =
                daguWifiSmmuSmrForSid(i + 1u);
        }
        const INT32 rc = fx.run();
        CheckI32(rc, DAGU_WIFI_B_ERR_BANK, "no free bank is an error, not an overwrite");
        CheckU32(fx.result.stage, DAGU_WIFI_B_STAGE_SMMU, "stopped in the SMMU stage");
        CheckU32(countEvents(fx.dev, kEvWrite, DAGU_WIFI_WIN_SMMU), 0u, "no SMMU write was made");
        CheckPhaseBRollback(fx.dev, "bank", false);
    }

    /* 2b. Every bank handoff-shaped *and* translating: the exact on-device boundary case, now
     *     answerable from the log. The registers below are what XBL actually leaves (CBAR
     *     0x00010000, SCTLR 0xE0); flipping only SCTLR.M makes every one of the 74 banks somebody's,
     *     so the failure is correct -- and the diagnosis has to name the reason and the values. */
    {
        PhaseBFixture fx;
        Check(fx.init(), "handoff bank fixture");
        for (UINT32 i = 0u; i < 74u; i++) {
            fx.dev.mem[DAGU_WIFI_WIN_SMMU][(0x80000u + i * DAGU_WIFI_PT_PAGE_BYTES) / 4u] =
                DAGU_WIFI_SMMU_CB_SCTLR_VALUE;   /* M set: translating */
        }
        const INT32 rc = fx.run();
        CheckI32(rc, DAGU_WIFI_B_ERR_BANK, "74 translating banks leave nothing to take");
        CheckU32(fx.result.stage, DAGU_WIFI_B_STAGE_SMMU, "stopped in the SMMU stage");
        CheckU32(countEvents(fx.dev, kEvWrite, DAGU_WIFI_WIN_SMMU), 0u, "no SMMU write was made");
        CheckU32(fx.result.numCb, 74u, "the diagnosis reports the bank count");
        CheckU32(fx.result.numSmr, 87u, "and the stream-match count");
        CheckU32(fx.result.referencedBanks, 2u, "two banks are routed in this fixture");
        CheckU32(fx.result.busyBanks, 74u, "all 74 banks carry an ownership signal");
        CheckU32(fx.result.tailCount, DAGU_WIFI_PHASEB_TAIL_BANKS, "the whole tail was captured");
        CheckU32(fx.result.tailBank[0], 73u, "tail entry 0 is NUMCB-1");
        CheckU32(fx.result.tailCbar[0], DAGU_WIFI_SMMU_CBAR_HANDOFF,
                 "the top bank reads XBL's handoff CBAR, not zero");
        CheckU32(fx.result.tailSctlr[1], DAGU_WIFI_SMMU_CB_SCTLR_VALUE,
                 "a tail bank reads the SCTLR the scan actually saw");
        CheckU32(fx.result.tailBusy[1], DAGU_WIFI_CB_BUSY_SCTLR_M, "and the reason is SCTLR.M");
        CheckU32(fx.result.tailBusy[0], DAGU_WIFI_CB_BUSY_SCTLR_M | DAGU_WIFI_CB_BUSY_RESERVED,
                 "the top bank carries both reasons");
        char scan[DAGU_WIFI_PHASEB_SCAN_LINE_MAX];
        daguWifiFormatPhaseBBankScan(&fx.result, scan, sizeof(scan));
        Check(std::strstr(scan, "bscan ncb=74 nsmr=87") != nullptr, "the diagnosis names the geometry");
        Check(std::strstr(scan, "pages=128 cboff=0x00080000") != nullptr,
              "and the geometry the scan actually used");
        Check(std::strstr(scan, "cbar=0x00010000") != nullptr, "and the real CBAR value");
        CheckPhaseBRollback(fx.dev, "handoff", false);
    }

    /* 3. BDF->SID table with a dirty boot-time residue: the v64 `bstg=3 berr=-24`.
     *
     * The hardware does not clear the table at power-on, so slot 0x15 (and possibly others) still
     * holds whatever an earlier stage of the boot chain left there. pci-msm.c:4851-4861 and
     * J716fWcnProbe.cpp:1413-1418 both zero all 256 entries and then write the one entry; the old
     * code instead called the residue a collision and refused to continue. This test pins the
     * reference behaviour: the residue is evidence (`bdfHashBefore` / `bdfTableNonzero`), the whole
     * table ends up zero except our slot, and the run continues. */
    {
        PhaseBFixture fx;
        Check(fx.init(), "hash residue fixture");
        const UINT32 slot = daguWifiBdfSlotOffset(0x15u) / 4u;

        fx.dev.mem[DAGU_WIFI_WIN_PARF][slot] = 0x02000100u;      /* another BDF's entry */
        fx.dev.mem[DAGU_WIFI_WIN_PARF][daguWifiBdfSlotOffset(0x05u) / 4u] = 0x01010100u;
        fx.dev.mem[DAGU_WIFI_WIN_PARF][daguWifiBdfSlotOffset(0xFFu) / 4u] = 0xDEADBEEFu;
        fx.dev.mem[DAGU_WIFI_WIN_PARF][DAGU_WIFI_PARF_BDF_TO_SID_CFG / 4u] =
            DAGU_WIFI_PARF_BDF_TO_SID_SLOTS | DAGU_WIFI_PARF_BDF_TO_SID_CFG_BYPASS;

        const INT32 rc = fx.run();
        CheckI32(rc, DAGU_WIFI_B_ERR_NONE, "a dirty table is cleared, not a berr=-24");
        CheckU32(fx.result.stage, DAGU_WIFI_B_STAGE_DONE, "the run reached DONE");

        /* The evidence, so the next `berr=-24` line explains itself. */
        CheckU32(fx.result.bdfHashBefore, 0x02000100u, "hash_before records the residue");
        CheckU32(fx.result.bdfSlotClass, DAGU_WIFI_BDF_SLOT_FOREIGN, "and calls it foreign");
        CheckU32(fx.result.bdfTableNonzero, 3u, "three slots were dirty before the clear");
        CheckU32(fx.result.bdfTableDirtyAfter, 0u, "and the verification pass sees none afterwards");
        Check(fx.result.bdfTableCleared, "the table was cleared");
        CheckU32(fx.result.parfCfg, DAGU_WIFI_PARF_BDF_TO_SID_SLOTS | 1u,
                 "parf_cfg records the bypass bit as found");
        CheckU32(fx.result.parfCfgAfter & DAGU_WIFI_PARF_BDF_TO_SID_CFG_BYPASS, 0u,
                 "and the bypass bit it cleared");
        CheckU32(fx.result.parfCfgAfter & DAGU_WIFI_PARF_BDF_TO_SID_SLOTS,
                 DAGU_WIFI_PARF_BDF_TO_SID_SLOTS, "while the other CFG bits are preserved");
        CheckU32(fx.result.bdfHashAfter, 0x01000100u, "hash_after reads our entry back");
        Check(!fx.result.bdfPreexisting, "the slot was not ours before the run");

        /* The memory itself: our slot exactly, every other slot zero (including the RC's 0x00). */
        CheckU32(fx.dev.mem[DAGU_WIFI_WIN_PARF][slot], 0x01000100u, "our entry is programmed");
        CheckU32(fx.dev.mem[DAGU_WIFI_WIN_PARF][daguWifiBdfSlotOffset(0x05u) / 4u], 0u,
                 "the other residue slot was zeroed");
        CheckU32(fx.dev.mem[DAGU_WIFI_WIN_PARF][daguWifiBdfSlotOffset(0xFFu) / 4u], 0u,
                 "the last slot was zeroed too");
        CheckU32(fx.dev.mem[DAGU_WIFI_WIN_PARF][DAGU_WIFI_PARF_BDF_TO_SID_CFG / 4u],
                 DAGU_WIFI_PARF_BDF_TO_SID_SLOTS, "and CFG no longer asks for the bypass");
        Check(firstWriteIndex(fx.dev, DAGU_WIFI_WIN_PARF, DAGU_WIFI_PARF_BDF_TO_SID_CFG, true,
                              DAGU_WIFI_PARF_BDF_TO_SID_SLOTS) >= 0,
              "the set bypass bit was cleared by a read-modify-write, not by zeroing the register");
        UINT32 nonzero = 0u;
        for (UINT32 i = 0u; i < DAGU_WIFI_PARF_BDF_TO_SID_SLOTS; i++) {
            if (fx.dev.mem[DAGU_WIFI_WIN_PARF][daguWifiBdfSlotOffset(i) / 4u] != 0u) {
                nonzero++;
            }
        }
        CheckU32(nonzero, 1u, "exactly one slot in the whole table is non-zero afterwards");

        /* The console line carries the same numbers. */
        char line[DAGU_WIFI_PHASEB_LINE_MAX];
        daguWifiFormatPhaseBResult(&fx.result, line, sizeof(line));
        Check(std::strstr(line, "parf_cfg=0x00000101") != nullptr,
              "the result line reports parf_cfg");
        Check(std::strstr(line, "hash_before=0x02000100") != nullptr,
              "and hash_before");
        Check(std::strstr(line, "hash_after=0x01000100") != nullptr, "and hash_after");
        Check(std::strstr(line, "tnz=3 tnz_after=0") != nullptr,
              "and how dirty the table was, and that the wipe took");
    }

    /* 3b. The firmware already built exactly our entry: the zero-and-rewrite is idempotent, and
     * the run reports that it found it (`bdfPreexisting`) instead of pretending it created it. */
    {
        PhaseBFixture fx;
        Check(fx.init(), "hash preexisting fixture");
        fx.dev.mem[DAGU_WIFI_WIN_PARF][daguWifiBdfSlotOffset(0x15u) / 4u] = 0x01000100u;
        const INT32 rc = fx.run();
        CheckI32(rc, DAGU_WIFI_B_ERR_NONE, "an entry that is already ours is not an error");
        Check(fx.result.bdfPreexisting, "the run reports that the slot was already ours");
        CheckU32(fx.result.bdfSlotClass, DAGU_WIFI_BDF_SLOT_OURS, "and classifies it as ours");
        CheckU32(fx.result.bdfHashBefore, 0x01000100u, "hash_before is our own entry");
        CheckU32(fx.dev.mem[DAGU_WIFI_WIN_PARF][daguWifiBdfSlotOffset(0x15u) / 4u], 0x01000100u,
                 "and it is still our entry after the rewrite");
    }

    /* 3c. The slot refuses the write: this is the only way berr=-24 can still happen, and the
     * record has to show it (hash_before == hash_after) without claiming a collision. */
    {
        PhaseBFixture fx;
        Check(fx.init(), "hash readback fixture");
        fx.dev.bdfTableSticky = false;
        fx.dev.mem[DAGU_WIFI_WIN_PARF][daguWifiBdfSlotOffset(0x15u) / 4u] = 0x02000100u;
        const INT32 rc = fx.run();
        CheckI32(rc, DAGU_WIFI_B_ERR_HASH, "a slot that does not read back is berr=-24");
        CheckU32(fx.result.stage, DAGU_WIFI_B_STAGE_HASH, "and stops in the hash stage");
        CheckU32(fx.result.bdfHashBefore, 0x02000100u, "hash_before records what was there");
        CheckU32(fx.result.bdfHashAfter, 0x02000100u, "hash_after proves the write was dropped");
        CheckU32(fx.result.bdfEntry, 0x02000100u, "bdfEntry carries the same readback");
        CheckU32(fx.result.bdfTableNonzero, 1u, "the dirty-slot count survives the failure");
        CheckU32(fx.result.bdfTableDirtyAfter, 1u,
                 "and the verification pass proves the table itself refused the write");
        Check(!fx.result.bdfTableCleared, "so the clear is reported as not taken");
        CheckPhaseBRollback(fx.dev, "hash readback", false);
    }

    /* 4. BAR0 assignment that does not read back: the whole step unwinds. */
    {
        PhaseBFixture fx;
        Check(fx.init(), "bar fixture");
        fx.dev.barSticks = false;
        const INT32 rc = fx.run();
        CheckI32(rc, DAGU_WIFI_B_ERR_BAR, "a BAR that does not read back stops Phase B");
        CheckU32(fx.result.stage, DAGU_WIFI_B_STAGE_BAR, "stopped in the BAR stage");
        Check(firstWriteIndex(fx.dev, DAGU_WIFI_WIN_CFG, DAGU_WIFI_CFG_BAR0, true, 0u) >= 0,
              "the rollback zeroes config 0x10");
        BOOL memSpaceEnabled = false;
        for (UINT32 i = 0u; i < fx.dev.eventCount; i++) {
            const Event &e = fx.dev.events[i];
            if ((e.kind == kEvWrite) && (e.window == DAGU_WIFI_WIN_CFG) &&
                (e.offset == DAGU_WIFI_CFG_COMMAND) &&
                ((e.value & DAGU_WIFI_DBI_COMMAND_MEM_SPACE) != 0u)) {
                memSpaceEnabled = true;
            }
        }
        Check(!memSpaceEnabled,
              "MEM_SPACE is never enabled when the BAR assignment did not stick");
        CheckPhaseBNoForbiddenWrites(fx.dev, "bar");
        CheckPhaseBRollback(fx.dev, "bar", true);
        CheckPhaseBCbDisabled(fx, "bar");
        CheckU32(fx.dev.dmaFreeCount, DAGU_WIFI_PT_POOL_TABLES + 1u,
                 "all 49 pool pages and the arena were released");
    }

    /* 5. MHI layout failure: nothing in the BAR is dereferenced after REGLEN lies, and no MHI
     *    register is ever written. */
    {
        PhaseBFixture fx;
        Check(fx.init(), "mhi fixture");
        fx.dev.mhiReglen = 0u;
        const INT32 rc = fx.run();
        CheckI32(rc, DAGU_WIFI_B_ERR_MHI, "REGLEN 0 stops Phase B");
        CheckU32(fx.result.stage, DAGU_WIFI_B_STAGE_MHI, "stopped in the MHI stage");
        Check((fx.result.mhiFail & DAGU_WIFI_MHI_FAIL_REGLEN) != 0u, "the reason is recorded");
        CheckU32(countEvents(fx.dev, kEvWrite, DAGU_WIFI_WIN_BAR0), 0u,
                 "the MHI first read writes nothing");
        Check(firstWriteIndex(fx.dev, DAGU_WIFI_WIN_BAR0, fx.dev.mhiBhi + DAGU_WIFI_BHI_EXECENV,
                              false, 0u) < 0,
              "the BHI block is not even read when REGLEN fails");
        CheckPhaseBRollback(fx.dev, "mhi", true);
    }

    /* 6. SMR that never sticks: the PCIe TBU fallback runs, the TBU is released again, and the
     *    failure still unwinds in the design's order. */
    {
        PhaseBFixture fx;
        Check(fx.init(), "route fixture");
        fx.dev.smrNeverSticks = true;
        const INT32 rc = fx.run();
        CheckI32(rc, DAGU_WIFI_B_ERR_ROUTE, "an SMR that reads back 0 stops Phase B");
        CheckU32(fx.result.stage, DAGU_WIFI_B_STAGE_ROUTE, "stopped in the route stage");
        Check(fx.result.tbuHalted, "the TBU fallback was used");
        Check(fx.dev.tbuHalts >= 1u, "the TBU was halted");
        Check(!fx.dev.tbuHalted, "and released again -- never left halted");
        CheckPhaseBNoForbiddenWrites(fx.dev, "route");
        CheckPhaseBRollback(fx.dev, "route", true);
        CheckPhaseBCbDisabled(fx, "route");
    }

    /* 7. An SMR that sticks on the retry: the fallback works and the phase still succeeds. */
    {
        PhaseBFixture fx;
        Check(fx.init(), "route-retry fixture");
        fx.dev.smrLostWrites = 1u;
        const INT32 rc = fx.run();
        CheckI32(rc, DAGU_WIFI_B_ERR_NONE, "the TBU fallback rescues a lost SMR write");
        Check(fx.result.tbuHalted, "the fallback path was taken");
        Check(!fx.dev.tbuHalted, "and the TBU was released");
        CheckU32(fx.result.smr, 0x80001C01u, "the route is live");
    }

    /* 8. A readback that reports BUS_MASTER: the run must fail, never continue as if it were off. */
    {
        PhaseBFixture fx;
        Check(fx.init(), "busmaster fixture");
        fx.dev.forceBusMaster = true;
        const INT32 rc = fx.run();
        CheckI32(rc, DAGU_WIFI_B_ERR_BAR, "BUS_MASTER set on a readback is a failure");
        Check(firstWriteIndex(fx.dev, DAGU_WIFI_WIN_CFG, DAGU_WIFI_CFG_COMMAND, true,
                              DAGU_WIFI_DBI_COMMAND_MEM_SPACE | DAGU_WIFI_DBI_COMMAND_BUS_MASTER) < 0,
              "and we never wrote it");
        CheckPhaseBNoForbiddenWrites(fx.dev, "busmaster");
    }

    /* 9. No MSI capability: everything else has been set up, so this exercises the full unwind
     *    including the sink allocation. */
    {
        PhaseBFixture fx;
        Check(fx.init(), "msi fixture");
        fx.dev.mem[DAGU_WIFI_WIN_CFG][DAGU_WIFI_CFG_CAPABILITY / 4u] = 0u;
        const INT32 rc = fx.run();
        CheckI32(rc, DAGU_WIFI_B_ERR_MSI, "no MSI capability stops Phase B");
        CheckU32(fx.result.msiFail, DAGU_WIFI_MSI_FAIL_CAP, "the reason is recorded");
        CheckPhaseBRollback(fx.dev, "msi", true);
        CheckPhaseBCbDisabled(fx, "msi");
        CheckU32(fx.dev.dmaFreeCount, DAGU_WIFI_PT_POOL_TABLES + 1u,
                 "nothing is allocated for a capability that does not exist, and what was is released");
    }

    /* 10. ASPM that will not clear. */
    {
        PhaseBFixture fx;
        Check(fx.init(), "aspm fixture");
        fx.dev.aspmSticky = true;
        const INT32 rc = fx.run();
        CheckI32(rc, DAGU_WIFI_B_ERR_MSI, "ASPM L0s/L1 that will not clear stops Phase B");
        Check((fx.result.msiFail & DAGU_WIFI_MSI_FAIL_ASPM) != 0u, "the reason is recorded");
    }

    /* 11. Incomplete HAL. */
    {
        PhaseBFixture fx;
        Check(fx.init(), "hal fixture");
        fx.hal.allocDma = nullptr;
        const INT32 rc = fx.run();
        CheckI32(rc, DAGU_WIFI_B_ERR_ARG, "a HAL without allocDma is refused");
        Check(!fx.result.attempted, "and nothing was attempted");
        CheckU32(fx.dev.eventCount, 0u, "and nothing was touched");
    }

    /* 12. Bad mode. */
    {
        PhaseBFixture fx;
        Check(fx.init(), "mode fixture");
        fx.options.mode = 7u;
        const INT32 rc = fx.run();
        CheckI32(rc, DAGU_WIFI_B_ERR_ARG, "an unknown mode is refused");
        CheckU32(fx.dev.eventCount, 0u, "and nothing was touched");
    }
}

/* ---------------------------------------------------------------------------------------------
 * 6b. Arena geometry, allocation diagnosis and rollback (`bstg=4 berr=-26`).
 *
 * The failure this section exists for: on a 6 GiB machine the 8 MiB / 2 MiB-aligned
 * IOMallocContiguous came back empty, the run retried the same unbounded question four times, and
 * the log line was `bstg=4 berr=-26` and nothing else. What is pinned here is (a) the geometry
 * arithmetic that lets a high arena work at all, (b) the two allocation shapes (one contiguous block
 * and 16 x 512 KiB segments) and the mask order that chooses between them, (c) that a rejected block
 * is released rather than leaked, and (d) that a failure names the allocation, its size and the
 * physical address that was refused.
 */
static VOID PhaseBArenaGeometry(VOID)
{
    Section("phaseB-geometry");

    /* ---- the constants agree with each other ---------------------------------------------- */
    CheckU32(DAGU_WIFI_ARENA_SEG_BYTES * DAGU_WIFI_ARENA_SEG_COUNT, DAGU_WIFI_ARENA_V2_BYTES,
             "128 x 512 KiB is exactly the 64 MiB Phase C-2 lays itself out in");
    CheckU32(DAGU_WIFI_ARENA_V1_BYTES, kV1ArenaSegs * DAGU_WIFI_ARENA_SEG_BYTES,
             "and 16 of those units is still the 8 MiB arena Phase B and C-1 use");
    CheckU32(DAGU_WIFI_PT_POOL_TABLES, 1u + DAGU_WIFI_PT_POOL_L2_MAX + DAGU_WIFI_PT_POOL_L3_MAX,
             "pool budget = root + one L2 per GiB (2) + one L3 per 2 MiB of the 64 MiB window (33)");
    CheckU32(DAGU_WIFI_PT_POOL_L3_MAX, 32u + 1u,
             "33 L3 tables: the window's 32, plus one for a segment that would straddle a boundary");
    Check(DAGU_WIFI_PT_POOL_TABLES < 1u + 3u * DAGU_WIFI_ARENA_SEG_COUNT,
          "the pool is sized by the window now, not by the 128-unit cap");
    CheckU32(DAGU_WIFI_PHASEB_DMA_SLOTS,
             DAGU_WIFI_PT_POOL_TABLES + DAGU_WIFI_ARENA_SEG_COUNT + 1u,
             "the kernel HAL's slot table covers every allocation a run can own");
    Check((DAGU_WIFI_ARENA_SEG_BYTES & (DAGU_WIFI_PT_PAGE_BYTES - 1u)) == 0u,
          "a segment is a whole number of 4 KiB pages");
    Check(DAGU_WIFI_ARENA_SEG_BYTES <= DAGU_WIFI_DMA_BYTES, "a segment is not bigger than the arena");

    /* ---- physical masks: width, not size -------------------------------------------------- */
    CheckU32(daguWifiDmaMaskBits(0x00000000FFFFF000ULL), 32u, "the low mask is a 32-bit address space");
    CheckU32(daguWifiDmaMaskBits(0x0000000FFFFFF000ULL), 36u, "the wide mask is 36-bit (IDR2's IAS/OAS)");
    CheckU32(daguWifiDmaMaskBits(0u), DAGU_WIFI_DMA_MASK_BITS_LOW,
             "a zero mask has no address bits above the page offset");
    Check((0x00000000FFFFF000ULL | 0x0000FFFFFFFFFFFFULL) == 0x0000FFFFFFFFFFFFULL,
          "the low mask really does clear every bit at or above 4 GiB");

    /* ---- T0SZ from one range --------------------------------------------------------------- */
    CheckU32(daguWifiPtT0szFor(0x90000000ULL, DAGU_WIFI_DMA_BYTES), DAGU_WIFI_PT_T0SZ_32,
             "a sub-4 GiB 8 MiB block keeps T0SZ=32");
    CheckU32(daguWifiPtT0szFor(0x100000000ULL - DAGU_WIFI_DMA_BYTES, DAGU_WIFI_DMA_BYTES),
             DAGU_WIFI_PT_T0SZ_32, "a block that *ends* exactly at 4 GiB still fits T0SZ=32");
    CheckU32(daguWifiPtT0szFor(0x100000000ULL - DAGU_WIFI_DMA_BYTES + 0x1000u, DAGU_WIFI_DMA_BYTES),
             DAGU_WIFI_PT_T0SZ_28, "one page past 4 GiB forces T0SZ=28");
    CheckU32(daguWifiPtT0szFor(0x120000000ULL, DAGU_WIFI_DMA_BYTES), DAGU_WIFI_PT_T0SZ_28,
             "a 4.5 GiB block is expressible only at 36-bit");
    CheckU32(daguWifiPtT0szFor(0x1000000000ULL, DAGU_WIFI_DMA_BYTES), 0u,
             "a 64 GiB block is expressible by no geometry (that is a table error, not a mask error)");
    CheckU32(daguWifiPtT0szFor(0x90000001ULL, DAGU_WIFI_DMA_BYTES), 0u, "an unaligned base is refused");
    CheckU32(daguWifiPtT0szFor(0x90000000ULL, 0u), 0u, "an empty range is refused");
    CheckU32(daguWifiPtT0szFor(0x90000000ULL, DAGU_WIFI_DMA_BYTES + 0x800u), 0u,
             "a size that is not a whole number of pages is refused");
    Check(daguWifiPtVaLimit(DAGU_WIFI_PT_T0SZ_32) == 0x100000000ULL, "T0SZ=32 => 4 GiB of VA");
    Check(daguWifiPtVaLimit(DAGU_WIFI_PT_T0SZ_28) == 0x1000000000ULL, "T0SZ=28 => 36-bit VA");
    CheckU32(daguWifiPtL1EntriesForT0sz(DAGU_WIFI_PT_T0SZ_32), 4u, "4 root entries at T0SZ=32");
    CheckU32(daguWifiPtL1EntriesForT0sz(DAGU_WIFI_PT_T0SZ_28), 64u, "64 root entries at T0SZ=28");

    /* ---- T0SZ from the segment list -------------------------------------------------------- */
    UINT64 segs[DAGU_WIFI_ARENA_SEG_COUNT];
    for (UINT32 i = 0u; i < DAGU_WIFI_ARENA_SEG_COUNT; i++) {
        segs[i] = 0x90000000ULL + (UINT64)i * 0x90000ULL;
    }
    CheckU32(daguWifiPtT0szForSegs(segs, 1u, DAGU_WIFI_DMA_BYTES), DAGU_WIFI_PT_T0SZ_32,
             "one low segment behaves like the contiguous case");
    CheckU32(daguWifiPtT0szForSegs(segs, DAGU_WIFI_ARENA_SEG_COUNT, DAGU_WIFI_ARENA_SEG_BYTES),
             DAGU_WIFI_PT_T0SZ_32, "16 low 512 KiB segments need only 32 bits");
    segs[DAGU_WIFI_ARENA_SEG_COUNT - 1u] = 0x120000000ULL;
    CheckU32(daguWifiPtT0szForSegs(segs, DAGU_WIFI_ARENA_SEG_COUNT, DAGU_WIFI_ARENA_SEG_BYTES),
             DAGU_WIFI_PT_T0SZ_28, "one high segment widens the *whole* map (one TTBCR, one geometry)");
    segs[DAGU_WIFI_ARENA_SEG_COUNT - 1u] = 0x1000000000ULL;
    CheckU32(daguWifiPtT0szForSegs(segs, DAGU_WIFI_ARENA_SEG_COUNT, DAGU_WIFI_ARENA_SEG_BYTES),
             0u, "a segment above 36-bit makes the whole map impossible");
    segs[DAGU_WIFI_ARENA_SEG_COUNT - 1u] = 0x120000000ULL;
    CheckU32(daguWifiPtT0szForSegs(segs, 0u, DAGU_WIFI_ARENA_SEG_BYTES), 0u, "no segments is refused");
    CheckU32(daguWifiPtT0szForSegs(nullptr, 1u, DAGU_WIFI_ARENA_SEG_BYTES), 0u,
             "a null segment array is refused");
    CheckU32(daguWifiPtT0szForSegs(segs, DAGU_WIFI_ARENA_SEG_COUNT + 1u, DAGU_WIFI_ARENA_SEG_BYTES),
             0u, "more segments than the array holds is refused");

    /* ---- CBn.TTBCR: T0SZ is the only field the fallback touches ----------------------------- */
    CheckU32(daguWifiSmmuCbTtbcr(DAGU_WIFI_PT_T0SZ_32), DAGU_WIFI_SMMU_CB_TTBCR_VALUE,
             "T0SZ=32 reproduces the value this board already translates with (0x80802020)");
    CheckU32(daguWifiSmmuCbTtbcr(DAGU_WIFI_PT_T0SZ_28),
             (DAGU_WIFI_SMMU_CB_TTBCR_VALUE & ~DAGU_WIFI_SMMU_CB_TTBCR_T0SZ_MASK) | 28u,
             "T0SZ=28 changes TTBCR[5:0] and nothing else (0x8080201c)");
    CheckU32(daguWifiSmmuCbTtbcr(DAGU_WIFI_PT_T0SZ_28) & ~DAGU_WIFI_SMMU_CB_TTBCR_T0SZ_MASK,
             DAGU_WIFI_SMMU_CB_TTBCR_VALUE & ~DAGU_WIFI_SMMU_CB_TTBCR_T0SZ_MASK,
             "IRGN/ORGN/ASID-size bits are preserved by the fallback");
    CheckU32(daguWifiSmmuCbTtbcr(0u), DAGU_WIFI_SMMU_CB_TTBCR_VALUE,
             "a missing geometry (B-1) writes the T0SZ=32 image, never T0SZ=0");
    /* The hardware fact the 36-bit choice rests on: IDR2 = 0x00005111 (PTFS 4 KiB, IAS/OAS 36-bit). */
    CheckU32(daguWifiSmmuCbTtbcr(DAGU_WIFI_PT_T0SZ_28) & DAGU_WIFI_SMMU_CB_TTBCR_T0SZ_MASK, 28u,
             "the wider geometry asks the walker for 36-bit VA, matching IAS=36");
    Check(DAGU_WIFI_PT_MAX_PA <= (1ULL << 36), "no leaf may carry an output address above OAS=36");

    /* ---- a high arena end to end ----------------------------------------------------------- */
    {
        Section("phaseB-arena-high");
        PhaseBFixture fx;
        Check(fx.init(), "high-arena fixture");
        if (fx.dev.mem[0] == nullptr) {
            return;
        }
        /* The machine's free memory starts above 4 GiB: the low mask cannot be satisfied, the 36-bit
         * mask can. That is a working boot, not a failure -- the geometry has to follow the address. */
        fx.dev.dmaNextPa = 0x120000000ULL;
        const INT32 rc = fx.run();
        const DaguWifiPhaseBResult &r = fx.result;

        CheckI32(rc, DAGU_WIFI_B_ERR_NONE, "an arena above 4 GiB is not a failure");
        /* The geometry is a constant now: the *input* side is 0xA0000000, so the walker is always
         * told 32-bit VA even though the output side is 5 GiB. That is the whole fix. */
        CheckU32(r.t0sz, DAGU_WIFI_PT_T0SZ_32, "the window map keeps T0SZ=32");
        CheckU32(r.cbTtbcr & DAGU_WIFI_SMMU_CB_TTBCR_T0SZ_MASK, 32u, "CBn.TTBCR carries T0SZ=32");
        CheckU32(r.cbTtbr0Lo, (UINT32)(r.rootPa & 0xFFFFFFFFu), "TTBR0 still points at the root table");
        Check(r.arenaPa[0] >= 0x100000000ULL, "and the arena really is above 4 GiB");
        CheckU32(r.arenaSegs, 1u, "one contiguous block was enough");
        CheckU64(r.dmaBase, DAGU_WIFI_IOVA_BASE, "the firmware is still handed a 32-bit window");
        Check(windowMapCoversArena(fx.dev, r), "and the table walks 0xA0000000 -> the 64-bit PA");
        /* Every allocation asked the *OAS* window first and was served there: the low 4 GiB request is
         * the one a booted 6 GiB machine refuses, and each refusal is a full DRAM scan (v80's hang).
         * The mask that is asked first is the fix's other half -- this machine's free memory starts
         * above 4 GiB, so the old order paid for a refused 4 GiB attempt before every one of these. */
        UINT32 wideFirst = 0u;
        for (UINT32 i = 0u; i < fx.dev.eventCount; i++) {
            const Event &e = fx.dev.events[i];
            if ((e.kind == kEvAlloc) && (e.value == 36u)) {
                wideFirst++;
            }
        }
        CheckU32(fx.dev.dmaAllocAttempts, fx.dev.dmaAllocCount,
                 "every allocation asked for its block once, and was served first time");
        CheckU32(wideFirst, fx.dev.dmaAllocCount, "and every one of them named the 36-bit mask");
        CheckU32(fx.dev.dmaFreeCount, 0u, "nothing was rejected, so nothing was released");
        Check(!fx.dev.overflow, "event log did not overflow");
    }

    /* ---- the 512 KiB fallback end to end ---------------------------------------------------- */
    {
        Section("phaseB-arena-fragmented");
        PhaseBFixture fx;
        Check(fx.init(), "fragmented fixture");
        if (fx.dev.mem[0] == nullptr) {
            return;
        }
        /* No contiguous run bigger than one BHI segment: exactly the 6 GiB state that produced
         * `bstg=4 berr=-26`. The run must keep going at the finest rung either ladder has -- 16 x
         * 512 KiB for the v1 request, which is what `wifi.phaseb` still defaults to. */
        fx.dev.dmaMaxBlock = DAGU_WIFI_ARENA_SEG_BYTES;
        const INT32 rc = fx.run();
        const DaguWifiPhaseBResult &r = fx.result;

        CheckI32(rc, DAGU_WIFI_B_ERR_NONE, "a machine with no 8 MiB run still boots Phase B");
        CheckU32(r.arenaSegs, kV1ArenaSegs, "16 segments were allocated");
        CheckU32(r.arenaPageBytes, DAGU_WIFI_ARENA_SEG_BYTES, "each one 512 KiB");
        CheckU32(r.arenaBytes, DAGU_WIFI_DMA_BYTES, "the total is still the promised 8 MiB");
        CheckU32(r.t0sz, DAGU_WIFI_PT_T0SZ_32, "all 16 segments are low, so T0SZ stays 32");
        CheckU32(fx.dev.dmaAllocCount, DAGU_WIFI_PT_POOL_TABLES + kV1ArenaSegs,
                 "the pool's pages + 16 segments, and not one more");
        CheckU32(fx.dev.dmaFreeCount, 0u, "the refused 8 MiB attempts left nothing to release");
        Check(windowMapCoversArena(fx.dev, r), "every page of every segment is mapped");
        CheckU64(r.msiSinkPa, r.arenaPa[kV1ArenaSegs - 1u] + DAGU_WIFI_ARENA_SEG_BYTES -
                                  DAGU_WIFI_MSI_SINK_BYTES,
                 "the sink is the last segment's last 4 KiB");
        /* The refused 8 MiB rung was refused by the *allocator*, not by the mask check, and it asked
         * exactly once: with the OAS window already asked for, a tighter mask cannot turn a refusal
         * into a block -- it can only buy a second full DRAM scan (the `v80` hang in slow motion). */
        CheckU32(fx.dev.dmaAllocAttempts, DAGU_WIFI_PT_POOL_TABLES + kV1ArenaSegs + 1u,
                 "one refused 8 MiB attempt before the fallback, not one per mask");

        char line[DAGU_WIFI_PHASEB_LINE_MAX];
        daguWifiFormatPhaseBResult(&r, line, sizeof(line));
        Check(std::strstr(line, "segs=16") != nullptr, "the summary line says the arena is segmented");
        Check(std::strstr(line, "t0sz=32") != nullptr, "and that the geometry stayed at 32");
    }

    /* ---- a HAL that hands back an unusable address is caught by the run --------------------- */
    {
        Section("phaseB-arena-lie");
        PhaseBFixture fx;
        Check(fx.init(), "lying-HAL fixture");
        if (fx.dev.mem[0] == nullptr) {
            return;
        }
        /* The allocator ignores the mask and answers the arena's first attempt with a block above the
         * 36-bit OAS. Nothing may be mapped there: the run judges the address that came *back*, not
         * the mask it asked for, so the block is released and the same rung asks again -- wideFirst
         * means that re-ask uses the OAS mask too, so a *rejected* block costs one extra call while a
         * *refused* one costs none (see `break` in allocate()). Two properties in one test: no page
         * table ever names an address the walker cannot express, and the rejected block is a free()
         * and not a leak. */
        fx.dev.dmaHighFirst = true;
        fx.dev.dmaHighPa = 0x1000000000ULL;
        fx.dev.dmaIgnoreMask = true;
        const INT32 rc = fx.run();
        const DaguWifiPhaseBResult &r = fx.result;

        CheckI32(rc, DAGU_WIFI_B_ERR_NONE, "the run rejects the block and keeps going");
        CheckU32(r.rejectCount, 1u, "one block was thrown away, and the run says so");
        Check(r.rejectPa == 0x1000000000ULL, "the refused address is on the record for the log");
        CheckU32(fx.dev.dmaFreeCount, 1u, "and the refused block was released");
        CheckU32(r.arenaSegs, 1u, "the retry produced one contiguous block");
        Check(r.arenaPa[0] < 0x100000000ULL, "which is in low memory, so T0SZ=32 still applies");
        CheckU32(r.t0sz, DAGU_WIFI_PT_T0SZ_32, "and the geometry stayed at 32");
        Check(windowMapCoversArena(fx.dev, r), "every arena page maps to the page that came back");
        CheckU32(fx.dev.dmaCount, DAGU_WIFI_PT_POOL_TABLES + 1u, "49 pool pages + arena are live");

        /* The balloc line is the one an operator reads next boot: it has to name what failed. */
        DaguWifiPhaseBResult bad = r;
        bad.allocWhich = DAGU_WIFI_ALLOC_ARENA;
        bad.allocBytes = DAGU_WIFI_DMA_BYTES;
        bad.allocTries = DAGU_WIFI_DMA_ALLOC_TRIES;
        bad.allocMask = DAGU_WIFI_DMA_MASK_36BIT;
        bad.allocMaskBits = 36u;
        bad.allocPa = 0x1000000000ULL;
        bad.allocSegs = 0u;
        bad.t0sz = 0u;
        char allocLine[DAGU_WIFI_PHASEB_ALLOC_LINE_MAX];
        daguWifiFormatPhaseBAlloc(&bad, allocLine, sizeof(allocLine));
        Check(std::strstr(allocLine, "balloc which=arena") != nullptr, "the balloc line names the arena");
        Check(std::strstr(allocLine, "sz=0x00800000") != nullptr, "and the size it asked for");
        Check(std::strstr(allocLine, "lastpa=0x1000000000") != nullptr, "and the offending address");
        Check(std::strstr(allocLine, "bits=36") != nullptr, "and the mask width that was in force");
        Check(std::strstr(allocLine, "tries=2/2") != nullptr, "and how many windows were refused");
    }

    /* ---- a pool page fails: partially built pool, full rollback ----------------------------- */
    {
        Section("phaseB-arena-pool-fail");
        PhaseBFixture fx;
        Check(fx.init(), "pool-failure fixture");
        if (fx.dev.mem[0] == nullptr) {
            return;
        }
        fx.dev.dmaFailAfter = 10u;
        const INT32 rc = fx.run();
        const DaguWifiPhaseBResult &r = fx.result;

        CheckI32(rc, DAGU_WIFI_B_ERR_ALLOC, "a pool page that cannot be allocated stops the run");
        CheckU32(r.allocWhich, DAGU_WIFI_ALLOC_PT_POOL, "the line names the pool");
        CheckU32(r.allocBytes, DAGU_WIFI_PT_PAGE_BYTES, "with the 4 KiB it asked for");
        CheckU32(r.allocSegs, 10u, "10 of the pool's pages were already live");
        CheckU32(fx.dev.dmaFreeCount, 10u, "and all 10 were released");
        CheckU32(fx.dev.dmaCount, 0u, "nothing leaked");
        CheckU32(r.rootPa, 0u, "no root table was published");
        Check(!r.identityMap, "and no map was claimed");
    }

    /* ---- a segment fails in the middle of the fallback -------------------------------------- */
    {
        Section("phaseB-arena-seg-fail");
        PhaseBFixture fx;
        Check(fx.init(), "segment-failure fixture");
        if (fx.dev.mem[0] == nullptr) {
            return;
        }
        fx.dev.dmaMaxBlock = DAGU_WIFI_ARENA_SEG_BYTES;
        fx.dev.dmaFailAfter = DAGU_WIFI_PT_POOL_TABLES + 5u;
        const INT32 rc = fx.run();
        const DaguWifiPhaseBResult &r = fx.result;

        CheckI32(rc, DAGU_WIFI_B_ERR_ALLOC, "a segment that cannot be allocated stops the run");
        CheckU32(r.allocWhich, DAGU_WIFI_ALLOC_ARENA, "the line names the arena");
        CheckU32(r.allocBytes, DAGU_WIFI_ARENA_SEG_BYTES, "with the segment size, not the arena size");
        CheckU32(r.allocSegs, 5u, "5 of 16 segments were already live");
        CheckU32(r.arenaSegs, 0u, "and no partial arena was published");
        CheckU32(fx.dev.dmaFreeCount, DAGU_WIFI_PT_POOL_TABLES + 5u,
                 "the 49 pool pages and the 5 live segments were all released");
        CheckU32(fx.dev.dmaCount, 0u, "nothing leaked");

        char allocLine[DAGU_WIFI_PHASEB_ALLOC_LINE_MAX];
        daguWifiFormatPhaseBAlloc(&r, allocLine, sizeof(allocLine));
        Check(std::strstr(allocLine, "segs=5/16") != nullptr,
              "the balloc line says how far the fallback got");
        /* The pool's line counts pages, not segments: same field, different denominator. */
        DaguWifiPhaseBResult poolBad = r;
        poolBad.allocWhich = DAGU_WIFI_ALLOC_PT_POOL;
        poolBad.allocBytes = DAGU_WIFI_PT_PAGE_BYTES;
        poolBad.allocSegs = 10u;
        daguWifiFormatPhaseBAlloc(&poolBad, allocLine, sizeof(allocLine));
        Check(std::strstr(allocLine, "segs=10/36") != nullptr,
              "the pool's units are pages (10 of its 36)");
    }
}

/* ---------------------------------------------------------------------------------------------
 * 7. The `wifi.phaseb` console surface.
 */
static VOID PhaseBConsole(VOID)
{
    Section("phaseB-console");
    Check(dagu_wifi_classify_command("wifi.phaseb") == DAGU_WIFI_CMD_PHASEB, "wifi.phaseb is ours");
    Check(dagu_wifi_classify_command("wifi.phaseb b1") == DAGU_WIFI_CMD_PHASEB,
          "wifi.phaseb with an argument is still one token");
    Check(dagu_wifi_classify_command("wifi.phaseb2") == DAGU_WIFI_CMD_UNKNOWN,
          "wifi.phaseb2 is not wifi.phaseb");
    Check(dagu_wifi_classify_command("wifi.phase") == DAGU_WIFI_CMD_UNKNOWN,
          "wifi.phase is not wifi.phaseb");
    Check(dagu_wifi_classify_command("wifi.phaseb\r\n") == DAGU_WIFI_CMD_PHASEB,
          "a CRLF-terminated phaseb");
}

/* ---------------------------------------------------------------------------------------------
 * 8. `bstg=5 berr=-28`: the context-bank image's readback.
 *
 * v66 wrote the whole image, compared every register word for word against what it had written, and
 * reported -28 without saying which one refused. Two of the eight are documented to answer
 * differently on this IP (SCTLR.S1_ASIDPNE reads 0, TTBCR2.TBI0/TBI1 read 1), which is the failure
 * itself; the rest of this section is the diagnostic that makes the *next* one a log line instead of
 * a bisect, and the write order that Linux and the on-device kit both use.
 */
static VOID PhaseBCtxReadback(VOID)
{
    Section("phaseB-ctx-readback");

    /* ---- the IP's documented deviations must not fail the stage ------------------------------ */
    {
        PhaseBFixture fx;
        Check(fx.init(), "reserved-bit fixture");
        if (fx.dev.mem[0] == nullptr) {
            return;
        }
        /* Three measured facts about the MMU-500 in this phone family, one knob each: ASIDPNE
         * (bit 12) reads 0 although 1 was written, TBI0/TBI1 (0x60) read 1 although 0 was written,
         * and CBAR keeps only its TYPE field because BPSHCFG/S1_MEMATTR are hints. */
        fx.dev.smmuCbSctlrClear = DAGU_WIFI_SMMU_CB_SCTLR_ASIDPNE;
        fx.dev.smmuCbTtbcr2Set = DAGU_WIFI_SMMU_CB_TTBCR2_TBI_MASK;
        fx.dev.smmuCbCbarMask = DAGU_WIFI_SMMU_CBAR_TYPE_FIELD;

        const INT32 rc = fx.run();
        const DaguWifiPhaseBResult &r = fx.result;

        CheckI32(rc, DAGU_WIFI_B_ERR_NONE,
                 "a bank that drops ASIDPNE, raises TBI and keeps only CBAR.TYPE still comes up");
        CheckU32(r.ctxFailReg, DAGU_WIFI_CB_REG_NONE, "no register is recorded as refused");
        Check(r.ctxRecorded, "the readback sweep was recorded");
        CheckU32(r.ctxSctlr, DAGU_WIFI_SMMU_CB_SCTLR_VALUE & ~DAGU_WIFI_SMMU_CB_SCTLR_ASIDPNE,
                 "SCTLR reads back without ASIDPNE (the written image is still 0x1167)");
        CheckU32(r.cbSctlr, r.ctxSctlr, "and cbSctlr is that same readback");
        CheckU32(r.ctxTtbcr2, DAGU_WIFI_SMMU_CB_TTBCR2_VALUE | DAGU_WIFI_SMMU_CB_TTBCR2_TBI_MASK,
                 "TTBCR2 reads back with TBI0/TBI1 set");
        CheckU32(r.ctxTolerated,
                 DAGU_WIFI_SMMU_CB_SCTLR_ASIDPNE | DAGU_WIFI_SMMU_CB_TTBCR2_TBI_MASK,
                 "the tolerated deviations are on the record instead of being silently masked");
        CheckU32(r.ctxCbar, DAGU_WIFI_SMMU_CBAR_VALUE & DAGU_WIFI_SMMU_CBAR_TYPE_FIELD,
                 "CBAR reads back only its TYPE field, and the check ignores the rest");
        CheckU32(r.ctxCba2r, DAGU_WIFI_SMMU_CBA2R_RW64, "CBA2R keeps the 64-bit width bit");
        CheckU32(r.ctxMair0, DAGU_WIFI_SMMU_CB_MAIR0_VALUE, "MAIR0 matched exactly");

        char line[DAGU_WIFI_PHASEB_CTX_LINE_MAX];
        daguWifiFormatPhaseBCtx(&r, line, sizeof(line));
        Check(std::strstr(line, "tol=0x00001060") != nullptr,
              "the bctx line reports the tolerated mask");
        Check(std::strstr(line, "reg=") == nullptr, "and names no register on a pass");
        Check(std::strstr(line, "sctlr=0x00000167") != nullptr, "it prints the raw SCTLR readback");
        Check(std::strstr(line, "ttbcr2=0x00038071") != nullptr, "and the raw TTBCR2 readback");
        Check(std::strstr(line, "bctx bank=72 cb=0x000c8000") != nullptr,
              "with the bank and the absolute CB offset the run wrote to");
    }

    /* ---- a bank that will not enable must name the register ---------------------------------- */
    {
        PhaseBFixture fx;
        Check(fx.init(), "stuck-SCTLR fixture");
        if (fx.dev.mem[0] == nullptr) {
            return;
        }
        fx.dev.smmuCbSctlrStuckM = true;   /* the M-setting write never lands */

        const INT32 rc = fx.run();
        const DaguWifiPhaseBResult &r = fx.result;

        CheckI32(rc, DAGU_WIFI_B_ERR_CTX, "a bank that will not enable is berr=-28");
        CheckU32(r.stage, DAGU_WIFI_B_STAGE_CTX, "and the stage is the context bank");
        CheckU32(r.ctxFailReg, DAGU_WIFI_CB_REG_SCTLR, "the failing register is SCTLR");
        CheckU32(r.ctxFailWrote, DAGU_WIFI_SMMU_CB_SCTLR_VALUE, "with the image that was written");
        CheckU32(r.ctxFailRead, 0u, "and M reading back 0");
        Check(r.ctxRecorded, "the sweep that judged it is on the record");

        char line[DAGU_WIFI_PHASEB_CTX_LINE_MAX];
        daguWifiFormatPhaseBCtx(&r, line, sizeof(line));
        Check(std::strstr(line, "reg=sctlr#6") != nullptr, "the line names sctlr and its slot");
        Check(std::strstr(line, "wrote=0x00001167 read=0x00000000") != nullptr,
              "with wrote and read side by side");
        Check(std::strstr(line, "cbar=0x0001f300") != nullptr,
              "and the whole image, so CBAR can be ruled out from the same line");
        Check(std::strlen(line) < DAGU_WIFI_PHASEB_CTX_LINE_MAX, "the line fits its own buffer");
    }

    /* ---- an ASID that does not stick is reported in the half that differs -------------------- */
    {
        PhaseBFixture fx;
        Check(fx.init(), "RAZ-ASID fixture");
        if (fx.dev.mem[0] == nullptr) {
            return;
        }
        fx.dev.smmuCbTtbr0Mask = 0x0000FFFFFFFFFFFFULL;   /* [63:48] reads 0 */

        const INT32 rc = fx.run();
        const DaguWifiPhaseBResult &r = fx.result;

        CheckI32(rc, DAGU_WIFI_B_ERR_CTX, "a TTBR0 ASID that did not stick fails the stage");
        CheckU32(r.ctxFailReg, DAGU_WIFI_CB_REG_TTBR0, "and names TTBR0");
        CheckU32(r.ctxFailWrote, (UINT32)(DAGU_WIFI_SMMU_ASID << 16),
                 "the failing word is the high half carrying ASID[55:48]");
        CheckU32(r.ctxFailRead, 0u, "which read back as 0");

        char line[DAGU_WIFI_PHASEB_CTX_LINE_MAX];
        daguWifiFormatPhaseBCtx(&r, line, sizeof(line));
        Check(std::strstr(line, "reg=ttbr0#4 wrote=0x00020000 read=0x00000000") != nullptr,
              "the bctx line shows the half that differs, not two identical low words");
        Check(std::strstr(line, "ttbr0=0x") != nullptr, "and the whole 64-bit readback too");
    }

    /* ---- a bank whose invalidate never drains: the other shape of -28 -----------------------
     * The image matches and M is set, so no register refused; a bare `berr=-28` would be
     * indistinguishable from the SCTLR case, which is why the line says `drain=stuck` instead of
     * pretending a register failed. */
    {
        PhaseBFixture fx;
        Check(fx.init(), "stuck-TLB fixture");
        if (fx.dev.mem[0] == nullptr) {
            return;
        }
        fx.dev.smmuCbDrainStuck = true;

        const INT32 rc = fx.run();
        const DaguWifiPhaseBResult &r = fx.result;

        CheckI32(rc, DAGU_WIFI_B_ERR_CTX, "a bank whose TLBI never drains is berr=-28");
        CheckU32(r.stage, DAGU_WIFI_B_STAGE_CTX, "and still the context-bank stage");
        CheckU32(r.ctxFailReg, DAGU_WIFI_CB_REG_NONE, "no register is blamed");
        Check(r.ctxDrainStuck, "the record says the invalidate was what did not settle");
        Check(r.ctxRecorded, "and the image is still on the record");

        char line[DAGU_WIFI_PHASEB_CTX_LINE_MAX];
        daguWifiFormatPhaseBCtx(&r, line, sizeof(line));
        Check(std::strstr(line, "drain=stuck") != nullptr, "the bctx line says so");
        Check(std::strstr(line, "reg=") == nullptr, "and does not invent a failing register");
    }

    /* ---- the order the image is played in --------------------------------------------------- */
    {
        PhaseBFixture fx;
        Check(fx.init(), "write-order fixture");
        if (fx.dev.mem[0] == nullptr) {
            return;
        }
        const INT32 rc = fx.run();
        const DaguWifiPhaseBResult &r = fx.result;

        CheckI32(rc, DAGU_WIFI_B_ERR_NONE, "the order fixture comes up");
        const UINT32 cb = r.cbBaseOff + r.bank * DAGU_WIFI_PT_PAGE_BYTES;
        /* Each step is the *first* write of that shape, so the order is the sequence's and not an
         * artefact of a later rollback write. */
        const INT32 disableSctlr = firstWriteIndex(fx.dev, DAGU_WIFI_WIN_SMMU,
                                                   cb + DAGU_WIFI_SMMU_CB_SCTLR, true, 0u);
        const INT32 cba2r = firstWriteIndex(fx.dev, DAGU_WIFI_WIN_SMMU,
                                            DAGU_WIFI_SMMU_CBA2R_BASE + 4u * r.bank, true,
                                            DAGU_WIFI_SMMU_CBA2R_RW64);
        const INT32 cbar = firstWriteIndex(fx.dev, DAGU_WIFI_WIN_SMMU,
                                           DAGU_WIFI_SMMU_CBAR_BASE + 4u * r.bank, true,
                                           DAGU_WIFI_SMMU_CBAR_VALUE);
        const INT32 ttbcr2 = firstWriteIndex(fx.dev, DAGU_WIFI_WIN_SMMU,
                                             cb + DAGU_WIFI_SMMU_CB_TTBCR2, true,
                                             DAGU_WIFI_SMMU_CB_TTBCR2_VALUE);
        const INT32 ttbr0 = firstWriteIndex(fx.dev, DAGU_WIFI_WIN_SMMU,
                                            cb + DAGU_WIFI_SMMU_CB_TTBR0, true, (UINT32)r.rootPa);
        const INT32 ttbr1Hi = firstWriteIndex(fx.dev, DAGU_WIFI_WIN_SMMU,
                                              cb + DAGU_WIFI_SMMU_CB_TTBR1 + 4u, true,
                                              (UINT32)(DAGU_WIFI_SMMU_ASID << 16));
        const INT32 mair0 = firstWriteIndex(fx.dev, DAGU_WIFI_WIN_SMMU,
                                            cb + DAGU_WIFI_SMMU_CB_S1_MAIR0, true,
                                            DAGU_WIFI_SMMU_CB_MAIR0_VALUE);
        const INT32 enableSctlr = firstWriteIndex(fx.dev, DAGU_WIFI_WIN_SMMU,
                                                  cb + DAGU_WIFI_SMMU_CB_SCTLR, true,
                                                  DAGU_WIFI_SMMU_CB_SCTLR_VALUE);

        Check(disableSctlr >= 0, "SCTLR is cleared before anything else is written");
        Check((disableSctlr < cba2r) && (cba2r < cbar),
              "CBA2R (64-bit width) is programmed before CBAR (TYPE=1)");
        Check((cbar < ttbcr2) && (ttbcr2 < ttbr0),
              "TTBCR2/TTBCR describe the walker before the TTBRs are written");
        Check((ttbr0 < ttbr1Hi) && (ttbr1Hi < mair0), "then TTBR1's ASID, then the MAIRs");
        Check(enableSctlr > mair0, "and SCTLR.M is the last thing set, after the image is complete");
        CheckU32(fakeSmmuWord(fx.dev, cb + DAGU_WIFI_SMMU_CB_SCTLR),
                 DAGU_WIFI_SMMU_CB_SCTLR_VALUE, "SCTLR ends at the stage-1 image");
    }

    /* ---- `wifi.status` must not cut the Phase B record in half -------------------------------
     * v66 logged `arena=0x00013a759000/0x0080` and stopped: the console buffer was still
     * DAGU_WIFI_STATUS_LINE_MAX (320) while the record had grown to DAGU_WIFI_PHASEB_LINE_MAX. The
     * test pins both halves: the record really is longer than the old buffer (so the truncation was
     * structural, not a one-off) and it fits the buffer the console now declares. */
    {
        PhaseBFixture fx;
        Check(fx.init(), "high-arena fixture");
        if (fx.dev.mem[0] == nullptr) {
            return;
        }
        fx.dev.dmaNextPa = 0x13A759000ULL;   /* the v66 arena address: above 4 GiB, below the OAS */

        const INT32 rc = fx.run();
        const DaguWifiPhaseBResult &r = fx.result;

        CheckI32(rc, DAGU_WIFI_B_ERR_NONE, "a 5 GiB arena still comes up");
        Check(r.arenaPa[0] >= 0x100000000ULL, "the arena is above the 4 GiB stage-1 window");
        CheckU32(r.t0sz, DAGU_WIFI_PT_T0SZ_32, "which no longer changes the geometry: 32 is fixed");

        char line[DAGU_WIFI_STATUS_CONSOLE_MAX];
        daguWifiFormatPhaseBResult(&r, line, sizeof(line));
        /* `dma=` is the tail-most field this revision added, so it is also the one that proves the
         * line is not truncated: the v66 log lost exactly such a trailing field. */
        Check(std::strstr(line, "dma=0x00a0000000") != nullptr,
              "the status line keeps its last field (the v66 log lost it)");
        Check(std::strlen(line) < DAGU_WIFI_STATUS_CONSOLE_MAX,
              "the record fits the console buffer wifi.status declares");
        Check(std::strlen(line) >= DAGU_WIFI_STATUS_LINE_MAX,
              "and it does not fit the old 320-byte one, which is what truncated v66");
    }
}
/* ---------------------------------------------------------------------------------------------
 * 5c. The MSI sink: the `v68 berr=-26` fix.
 *
 * The report was `balloc which=msi_sink sz=0x00001000 tries=2/2 mask=0x0000000ffffff000 bits=36
 * lastpa=0x022252a000`. The mask did not reject that block -- it fits 36 bits -- the sink's own
 * 4 GiB limit did, because this chip's MSI capability is a 32-bit one. Those tests pin both halves of
 * the answer: the sink is carved out of the arena (so no allocation can be refused), and when the
 * capability cannot name the arena the endpoint is left *disabled* rather than armed with a
 * truncated address, which would turn every vector into a wild DMA write.
 */
static VOID PhaseBMsiSink(VOID)
{
    Section("phaseB-msi-sink");

    /* 1. A 32-bit capability and an arena above 4 GiB: the exact `v68` geometry. */
    {
        PhaseBFixture fx;
        Check(fx.init(), "high-arena fixture");
        if (fx.dev.mem[0] == nullptr) {
            return;
        }
        fx.dev.dmaNextPa = 0x13A759000ULL;   /* above 4 GiB, inside the SMMU's 36-bit OAS */
        /* Downgrade the capability: 64-bit capable is bit 7 of Message Control. */
        fx.dev.mem[DAGU_WIFI_WIN_CFG][0x40u / 4u] &= ~(DAGU_WIFI_MSI_CAP_CONTROL64 << 16);

        const INT32 rc = fx.run();
        const DaguWifiPhaseBResult &r = fx.result;

        CheckI32(rc, DAGU_WIFI_B_ERR_NONE, "Phase B closes with berr=0 (no -26)");
        CheckU32(r.stage, DAGU_WIFI_B_STAGE_DONE, "stage DONE");
        Check(r.arenaPa[0] >= 0x100000000ULL, "the arena is above 4 GiB");
        CheckU64(r.msiSinkPa, r.arenaPa[0] + (UINT64)r.arenaBytes - DAGU_WIFI_MSI_SINK_BYTES,
                 "the sink is the arena tail, so no allocation had to survive the 4 GiB bound");
        /* The `v68`/`v72` trap, closed: the *memory* is above 4 GiB, the *address the chip is given*
         * is not, so even this board's 32-bit Message Address can name it. This is the test that would
         * have failed before the window map and passes now. */
        CheckU64(r.msiSinkDma, DAGU_WIFI_IOVA_BASE + (UINT64)r.arenaBytes - DAGU_WIFI_MSI_SINK_BYTES,
                 "the sink is published at 0xA07FF000 whatever the arena's PA is");
        Check(r.msiSinkDma < DAGU_WIFI_PT_VA_LIMIT_4G, "which a 32-bit Message Address can carry");
        Check(r.msiSinkPa >= 0x100000000ULL, "while the page it names is still above 4 GiB");
        CheckU32(r.msiMode, DAGU_WIFI_MSI_MODE_ARMED,
                 "so even a 32-bit capability is armed, not polled");
        CheckU32(r.msiFail, DAGU_WIFI_MSI_FAIL_NONE, "and that is not a failure");
        CheckU32(r.msiAddrLo, (UINT32)r.msiSinkDma, "Message Address holds the window address");
        CheckU32(r.msiAddrHi, 0u, "and a 32-bit capability has no high half");
        Check((r.msiControl >> 16) & DAGU_WIFI_MSI_ENABLE, "MSI Enable is set, not truncated");
        CheckU32(fx.dev.dmaAllocCount, DAGU_WIFI_PT_POOL_TABLES + 1u,
                 "49 pool pages + the arena, and no sink allocation at all");
        CheckU32(fx.dev.dmaFreeCount, 0u, "nothing was refused, so nothing was released");
        Check(windowMapCoversArena(fx.dev, r), "the sink's page is inside the window map");

        char line[DAGU_WIFI_PHASEB_LINE_MAX];
        daguWifiFormatPhaseBResult(&r, line, sizeof(line));
        Check(std::strstr(line, "msi=arm") != nullptr, "and the summary line says so");
        char mhiLine[DAGU_WIFI_PHASEB_BMHI_LINE_MAX];
        daguWifiFormatPhaseBMhi(&r, mhiLine, sizeof(mhiLine));
        Check(std::strstr(mhiLine, "msi_mode=arm") != nullptr, "the bmhi line too");
        Check(std::strstr(mhiLine, "msi_sink=0xa07ff000") != nullptr,
              "which prints the device address the capability got");
        Check(std::strlen(mhiLine) < DAGU_WIFI_PHASEB_BMHI_LINE_MAX, "and the line fits its buffer");
    }

    /* 2. The same 32-bit capability with an arena *below* 4 GiB: it arms normally. */
    {
        PhaseBFixture fx;
        Check(fx.init(), "low-arena 32-bit fixture");
        if (fx.dev.mem[0] == nullptr) {
            return;
        }
        fx.dev.mem[DAGU_WIFI_WIN_CFG][0x40u / 4u] &= ~(DAGU_WIFI_MSI_CAP_CONTROL64 << 16);
        const INT32 rc = fx.run();
        const DaguWifiPhaseBResult &r = fx.result;

        CheckI32(rc, DAGU_WIFI_B_ERR_NONE, "a low arena completes");
        CheckU32(r.msiMode, DAGU_WIFI_MSI_MODE_ARMED, "and the capability is armed");
        CheckU32(r.msiAddrLo, (UINT32)(r.msiSinkDma & 0xFFFFFFFFu), "Message Address is the sink");
        CheckU32(r.msiAddrHi, 0u, "a 32-bit capability has no high half");
        CheckU32(r.msiData, 0u, "and Message Data stays 0");
        Check(daguWifiMsiControlEnabled(r.msiControl, DAGU_WIFI_MSI_MME_EXPONENT),
              "4 vectors, enabled");
        /* Data lives at +0x8 for a 32-bit capability, where the high address would be. */
        CheckU32(fakeMemRead(&fx.dev, DAGU_WIFI_WIN_CFG,
                             DAGU_WIFI_CFG_CAPABILITY) & 0xFFu, 0x40u,
                 "the capability is still at 0x40");
    }

    /* 3. No MSI capability at all: still a failure, and the mode stays NONE (never POLL, which would
     *    claim the endpoint was deliberately left interrupt-free). The chain is repointed at a PM
     *    capability, which is what a part without MSI really looks like. */
    {
        PhaseBFixture fx;
        Check(fx.init(), "no-msi fixture");
        if (fx.dev.mem[0] == nullptr) {
            return;
        }
        fx.dev.mem[DAGU_WIFI_WIN_CFG][0x40u / 4u] = 0x00005001u;   /* PM cap, next = 0x50 */
        const INT32 rc = fx.run();

        CheckI32(rc, DAGU_WIFI_B_ERR_MSI, "no MSI capability fails the stage");
        CheckU32(fx.result.msiFail, DAGU_WIFI_MSI_FAIL_CAP, "with the CAP bit");
        CheckU32(fx.result.msiMode, DAGU_WIFI_MSI_MODE_NONE, "and the mode stays NONE");
    }
}

/* ---------------------------------------------------------------------------------------------
 * 6. Phase C-1: the firmware handover.
 *
 * The decision half is arithmetic and is pinned first: the chip-window split, the transfer-state
 * judgement (`0xFFFFFFFF` is "no answer yet", not an error), the BHIe table (4,352,144 B -> 9
 * segments, last one 157,840), the MHI context layout, and the arena plan for both arena shapes.
 * Then the *real* daguWifiPhaseCRun() against the fake endpoint, which is where the ordering
 * properties live: no BUS_MASTER before this run's SMR/S2CR/PARF re-read, no BHIe doorbell before
 * EE == SBL, and no failure path that leaves the endpoint able to master.
 */
static VOID PhaseCDecisionLayer(VOID)
{
    Section("phaseC-decide");

    /* ---- the chip-internal window ------------------------------------------------------- */
    {
        const DaguWifiChipWindow direct = daguWifiChipWindowOf(0x3008u);

        Check(direct.direct, "0x3008 is below the aperture: a direct register");
        CheckU32(direct.offset, 0x3008u, "and its offset is itself");

        const DaguWifiChipWindow reset = daguWifiChipWindowOf(DAGU_WIFI_QCA_REG_PCIE_SOC_RESET);

        Check(!reset.direct, "0x1E081B0 needs a window");
        CheckU32(reset.index, 0x3Cu, "it is window 60");
        CheckU32(reset.offset, 0x881B0u, "and its data offset is 0x80000 + (off & 0x7FFFF)");
        CheckU32(reset.index * DAGU_WIFI_QCA_WINDOW_BYTES + (reset.offset - DAGU_WIFI_QCA_WINDOW_DATA),
                 DAGU_WIFI_QCA_REG_PCIE_SOC_RESET, "the split reconstitutes the register");
        CheckU32(daguWifiChipWindowSelectValue(reset.index), 0x4000003Cu, "select = 0x40000000 | win");
        CheckU32(daguWifiChipWindowSelectValue(0x7Fu), 0x4000003Fu,
                 "the index field is six bits wide");
        CheckU32(daguWifiChipWindowOf(0x1F8060Cu).index, 0x3Fu, "the last register is window 63");
    }

    /* ---- transfer-state judgement -------------------------------------------------------- */
    {
        const UINT32 seq = DAGU_WIFI_C_SEQ_FIRST;

        /* `v72`'s whole C1-2 mystery in four assertions: the same word, 0xFFFFFFFF, is PENDING when
         * the register file is dead and ERROR when it is alive -- and the run that printed
         * `bhi_st=0xffffffff bhi_ec=0xef128100` also printed `mhi_st=0x00000000`, i.e. alive. */
        CheckU32(daguWifiXferVerdict(0xFFFFFFFFu, seq, false), DAGU_WIFI_C_VERDICT_PENDING,
                 "a full-ones status on a dead block is 'nothing answered yet'");
        CheckU32(daguWifiXferVerdict(0xFFFFFFFFu, seq, true), DAGU_WIFI_C_VERDICT_ERROR,
                 "the same word on a live block is state=ERROR with a full-ones sequence");
        Check(daguWifiXferBusAlive(0x00000000u), "MHI_STATUS = 0 proves the aperture answers");
        Check(!daguWifiXferBusAlive(0xFFFFFFFFu), "and MHI_STATUS = all-ones proves it does not");
        CheckU32(daguWifiXferVerdict(0x80000000u | seq, seq, true), DAGU_WIFI_C_VERDICT_SUCCESS,
                 "SUCCESS with our sequence is success");
        CheckU32(daguWifiXferVerdict(0xC0000000u, seq, true), DAGU_WIFI_C_VERDICT_ERROR,
                 "ERROR is error even with a foreign sequence");
        CheckU32(daguWifiXferVerdict(0x80000000u | 0x1234u, seq, true), DAGU_WIFI_C_VERDICT_PENDING,
                 "SUCCESS with somebody else's sequence is still pending");
        CheckU32(daguWifiXferVerdict(0x80000000u, seq, true), DAGU_WIFI_C_VERDICT_SUCCESS,
                 "SUCCESS with sequence 0 is success (this IP does not always echo)");
        CheckU32(daguWifiXferVerdict(0x00000000u, seq, true), DAGU_WIFI_C_VERDICT_PENDING,
                 "state RESET is pending");
        CheckU32(daguWifiXferVerdict(seq, seq, true), DAGU_WIFI_C_VERDICT_PENDING,
                 "sequence bits with no state are pending");
        Check(daguWifiXferSeqEchoed(0x80000000u | seq, seq), "the echo test sees our number");
        Check(!daguWifiXferSeqEchoed(0x80000000u, seq), "and notices when it is missing");
    }

    /* ---- the BHIe vector table: 4,352,144 bytes -> 9 entries, last one short --------------- */
    {
        const UINT32 imageBytes = 4352144u;
        UINT64 addresses[DAGU_WIFI_C_BHIE_SEGS_MAX];
        DaguWifiBhieEntry table[DAGU_WIFI_C_BHIE_SEGS_MAX];

        for (UINT32 i = 0u; i < DAGU_WIFI_C_BHIE_SEGS_MAX; i++) {
            addresses[i] = 0x90000000ULL + (UINT64)i * 0x80000ULL;
        }
        const UINT32 entries = daguWifiBhieEntryBuild(table, DAGU_WIFI_C_BHIE_SEGS_MAX, addresses,
                                                      imageBytes, DAGU_WIFI_C_SBL_BYTES);

        CheckU32(entries, 9u, "amss20.bin is 9 x 512 KiB segments");
        CheckU32(daguWifiBhieTableBytes(entries), 144u, "the vector table is 9 x 16 = 144 bytes");
        CheckU64(table[0].address, addresses[0], "entry 0 is segment 0");
        CheckU64(table[0].size, 0x80000ULL, "and a full 512 KiB");
        CheckU64(table[8].address, addresses[8], "entry 8 is segment 8");
        CheckU64(table[8].size, 157840ULL, "and the short tail: 4,352,144 - 8 x 524,288");
        CheckU64(table[8].size, (UINT64)(imageBytes - 8u * DAGU_WIFI_C_SBL_BYTES),
                 "the last size is the remainder, by construction");
        CheckU32(daguWifiBhieEntryBuild(table, 8u, addresses, imageBytes, DAGU_WIFI_C_SBL_BYTES), 0u,
                 "a table with too few entries is refused, not overrun");
        CheckU32(daguWifiBhieEntryBuild(table, DAGU_WIFI_C_BHIE_SEGS_MAX, addresses, 0u,
                                        DAGU_WIFI_C_SBL_BYTES), 0u,
                 "an empty image is refused");
        /* A short image: one 300 KiB segment, one entry, size = the image. */
        CheckU32(daguWifiBhieEntryBuild(table, DAGU_WIFI_C_BHIE_SEGS_MAX, addresses, 300u * 1024u,
                                        DAGU_WIFI_C_SBL_BYTES), 1u,
                 "an image below one segment is one entry");
        CheckU64(table[0].size, 300ULL * 1024ULL, "whose size is the image, not the segment");
    }

    /* ---- MHI context layout --------------------------------------------------------------- */
    {
        CheckU32(daguWifiMhiCtxEvOff(), 5632u, "128 channel contexts x 44 bytes");
        CheckU32(daguWifiMhiCtxCmdOff(), 5720u, "then two event-ring contexts");
        CheckU32(DAGU_WIFI_MHI_CTX_RINGS_OFF, 8192u, "rings start at the next 4 KiB boundary");
        CheckU32(daguWifiMhiErRingOff(0u), 8192u, "ER0 at +0x2000");
        CheckU32(daguWifiMhiErRingOff(1u), 8192u + 512u, "ER1 after ER0's 32 x 16 bytes");
        CheckU32(daguWifiMhiCmdRingOff(), 8192u + 512u + 4096u, "the command ring after ER1");
        CheckU32(daguWifiMhiErElements(0u), 32u, "ER0 is 32 elements");
        CheckU32(daguWifiMhiErElements(1u), 256u, "ER1 is 256");
        CheckU32(daguWifiMhiErBytes(0u), 512u, "ER0 is 512 bytes");
        CheckU32(daguWifiMhiErBytes(1u), 4096u, "ER1 is 4 KiB");
        CheckU32(daguWifiMhiCtxUsage(), 12928u, "the whole block uses 12,928 of its 32 KiB");
        Check(daguWifiMhiCtxUsage() <= DAGU_WIFI_MHI_CTX_BLOCK_BYTES,
              "and fits the block the plan reserves");
        /* `v77`: MHICFG is composed the way J716fWcnProbe.cpp:1792 composes it, i.e. the whole upper
         * half [31:16] is cleared before NER is written. `v76` preserved NHWER, which was the one
         * difference between this sequence and the reference that boots on the board. */
        CheckU32(daguWifiMhiCfgWithNer(0x00800080u, 2u), 0x00020080u,
                 "NER=2 clears the rest of [31:16], leaves NCH|NHWCH alone");
        CheckU32(daguWifiMhiCfgWithNer(0x00800080u, 2u) & DAGU_WIFI_MHI_CFG_NHWER_MASK, 0u,
                 "NHWER is cleared, not preserved (J716fWcnProbe.cpp:1792)");
        CheckU32(daguWifiMhiCfgWithNer(0x00380000u, 2u), 0x00020000u,
                 "a field the PBL left above NER does not survive the handover");
        CheckU32(daguWifiMhiCfgWithNer(0x00020380u, 2u) & DAGU_WIFI_MHI_CFG_NCH_MASK, 0x80u,
                 "NCH is a chip field and stays");
        CheckU32(daguWifiMhiCfgWithNer(0x00020380u, 2u) & DAGU_WIFI_MHI_CFG_NHWCH_MASK, 0x0300u,
                 "so does NHWCH");
        CheckU32(daguWifiMhiCfgWithNer(0xFFFFFFFFu, 2u), 0x0002FFFFu,
                 "the widest read-modify-write is the reference's expression, bit for bit");
        CheckU32(daguWifiMhiCfgWithNer(0x00800080u, 2u),
                 (0x00800080u & ~0xFFFF0000u) | (2u << 16),
                 "and equals (rd & ~0xFFFF0000u) | (kEvents << 16) verbatim");
    }

    /* ---- the arena plan, both shapes ------------------------------------------------------ */
    {
        DaguWifiPhaseBResult b;
        DaguWifiArenaPlan plan;

        daguWifiPhaseBResultReset(&b);
        b.identityMap = false;
        b.dmaBase = DAGU_WIFI_IOVA_BASE;
        b.arenaSegs = 1u;
        b.arenaPageBytes = DAGU_WIFI_DMA_BYTES;
        b.arenaBytes = DAGU_WIFI_DMA_BYTES;
        b.msiSinkDma = DAGU_WIFI_IOVA_BASE + DAGU_WIFI_DMA_BYTES - DAGU_WIFI_MSI_SINK_BYTES;
        b.arenaPa[0] = 0x90341000ULL;
        static UINT32 arenaWords[DAGU_WIFI_DMA_BYTES / 4u];
        b.arenaVa[0] = arenaWords;

        Check(daguWifiArenaPlanBuild(&b, 4352144u, &plan), "the contiguous shape plans");
        Check(plan.ok, "and is flagged ok");
        CheckU32(plan.segCount, 9u, "9 image segments");
        CheckU64(plan.segPa[0], 0x90341000ULL, "segment 0 is the arena base");
        CheckU64(plan.segPa[8], 0x90341000ULL + 8ULL * 0x80000ULL, "segment 8 is 4 MiB in");
        CheckU64(plan.tablePa, 0x90341000ULL + 0x500000ULL,
                 "the table starts at the first 1 MiB boundary after the image");
        CheckU64(plan.ctxPa, plan.tablePa + DAGU_WIFI_C_META_CTX_OFF, "the context block is 64 KiB in");
        CheckU64(plan.sinkPa, 0x90341000ULL + DAGU_WIFI_DMA_BYTES - DAGU_WIFI_MSI_SINK_BYTES,
                 "the sink is the arena's last 4 KiB");
        Check(plan.contiguous, "the plan says it is the shape-1 layout: the arena is one unit");
        Check(plan.segVa[0] == arenaWords, "the CPU view follows the same offsets");
        /* The pair that makes the C1-2 defect unrepresentable: the same segment has a physical
         * address (0x90341000) and a device address (0xA0000000), and no step may swap them. */
        CheckU64(plan.segDma[0], DAGU_WIFI_IOVA_BASE, "segment 0 is published at the window base");
        CheckU64(plan.segDma[8], DAGU_WIFI_IOVA_BASE + 8ULL * 0x80000ULL,
                 "segment 8 is 4 MiB into the window");
        CheckU64(plan.tableDma, DAGU_WIFI_IOVA_BASE + 0x500000ULL, "the vector table's device address");
        CheckU64(plan.ctxDma, plan.tableDma + DAGU_WIFI_C_META_CTX_OFF, "and the context block's");
        CheckU64(plan.sinkDma, b.msiSinkDma, "the sink's device address is the one Phase B armed");
        Check(plan.sinkDma < DAGU_WIFI_PT_VA_LIMIT_4G, "every published address is below 4 GiB");
        Check(plan.sinkPa >= 0x90341000ULL, "while the memory behind it is where the allocator put it");
        CheckU32((UINT32)(plan.sinkPa - plan.tablePa), 0x2FF000u,
                 "the sink is 3,141,632 bytes past the table");
        Check(plan.tablePa + DAGU_WIFI_C_META_BYTES <= plan.sinkPa,
              "the meta block and the sink cannot overlap");
        /* The v79 ladder's top rung: 8 units of 8 MiB, i.e. the arena is *not* one block and the meta
         * block and the sink are in different host buffers. The C-1 layout still sits inside unit 0
         * (its nine segments end at 4.5 MiB, the meta block starts at 5 MiB), so shape 1 is the right
         * plan -- and the sink's CPU view has to come from unit 7, not from tableVa. */
        {
            static UINT32 lastUnitWords[DAGU_WIFI_ARENA_V1_BYTES / 4u];
            DaguWifiPhaseBResult seg = b;

            daguWifiPhaseBResultReset(&seg);
            seg.identityMap = false;
            seg.dmaBase = DAGU_WIFI_IOVA_BASE;
            seg.arenaSegs = 8u;
            seg.arenaPageBytes = DAGU_WIFI_ARENA_V2_BYTES / 8u;
            seg.arenaBytes = DAGU_WIFI_ARENA_V2_BYTES;
            seg.msiSinkDma =
                DAGU_WIFI_IOVA_BASE + DAGU_WIFI_ARENA_V2_BYTES - DAGU_WIFI_MSI_SINK_BYTES;
            for (UINT32 i = 0u; i < 8u; i++) {
                seg.arenaPa[i] = 0x90000000ULL + (UINT64)i * (UINT64)seg.arenaPageBytes;
                /* Only unit 0 (the layout) and unit 7 (the sink) are ever dereferenced in shape 1. */
                seg.arenaVa[i] = (i == 0u) ? arenaWords : ((i == 7u) ? lastUnitWords : nullptr);
            }
            Check(daguWifiArenaPlanBuild(&seg, 4352144u, &plan), "8 x 8 MiB is a plan too");
            Check(plan.tablePa == seg.arenaPa[0] + 0x500000ULL,
                  "the vector table is 5 MiB into unit 0, as in the contiguous shape");
            Check(plan.segPa[8] == seg.arenaPa[0] + 8ULL * 0x80000ULL,
                  "segment 8 is still unit 0's ninth 512 KiB");
            Check(plan.segDma[8] == DAGU_WIFI_IOVA_BASE + 8ULL * 0x80000ULL,
                  "and is published at the same device address");
            Check(plan.sinkPa == seg.arenaPa[7] + seg.arenaPageBytes - DAGU_WIFI_MSI_SINK_BYTES,
                  "the sink is the last unit's last page");
            Check(daguWifiArenaPlanSinkVa(&plan) ==
                      (lastUnitWords + (DAGU_WIFI_ARENA_V1_BYTES - DAGU_WIFI_MSI_SINK_BYTES) / 4u),
                  "and its CPU view is unit 7's buffer, not the meta block's");
        }

        /* The fragmented shape: the v1 arena's 16 x 512 KiB units, the meta block in the last one. */
        daguWifiPhaseBResultReset(&b);
        b.identityMap = false;
        b.dmaBase = DAGU_WIFI_IOVA_BASE;
        b.msiSinkDma = DAGU_WIFI_IOVA_BASE + DAGU_WIFI_DMA_BYTES - DAGU_WIFI_MSI_SINK_BYTES;
        b.arenaSegs = kV1ArenaSegs;
        b.arenaPageBytes = DAGU_WIFI_ARENA_SEG_BYTES;
        b.arenaBytes = DAGU_WIFI_DMA_BYTES;
        static UINT32 segWords[kV1ArenaSegs][DAGU_WIFI_ARENA_SEG_BYTES / 4u];
        for (UINT32 i = 0u; i < kV1ArenaSegs; i++) {
            b.arenaPa[i] = 0x90000000ULL + (UINT64)i * 0x80000ULL;
            b.arenaVa[i] = segWords[i];
        }
        Check(daguWifiArenaPlanBuild(&b, 4352144u, &plan), "the fragmented shape plans");
        Check(!plan.contiguous, "and is flagged as shape 2 (unit per segment, meta in the last)");
        CheckU64(plan.segPa[2], 0x90000000ULL + 2ULL * 0x80000ULL, "segment 2 is unit 2 verbatim");
        CheckU64(plan.segDma[2], DAGU_WIFI_IOVA_BASE + 2ULL * 0x80000ULL,
                 "and unit 2 is still the window's third 512 KiB");
        CheckU64(plan.tablePa, b.arenaPa[kV1ArenaSegs - 1u],
                 "the meta block lives in the last unit");
        CheckU64(plan.sinkPa, b.arenaPa[kV1ArenaSegs - 1u] + DAGU_WIFI_ARENA_SEG_BYTES -
                                  DAGU_WIFI_MSI_SINK_BYTES,
                 "and the sink is that unit's last 4 KiB");
        Check(plan.tablePa + DAGU_WIFI_C_META_BYTES <= plan.sinkPa, "still no overlap");

        /* Refusals: no map, too few units, an image too big for the segment cap. */
        DaguWifiPhaseBResult bad = b;
        bad.dmaBase = 0u;
        Check(!daguWifiArenaPlanBuild(&bad, 4352144u, &plan), "no device window, no plan");
        bad = b;
        bad.msiSinkDma += 0x1000u;
        Check(!daguWifiArenaPlanBuild(&bad, 4352144u, &plan),
              "a window the plan derives differently from Phase B's sink is refused");
        bad = b;
        bad.arenaSegs = 9u;
        Check(!daguWifiArenaPlanBuild(&bad, 4352144u, &plan),
              "9 units cannot hold 9 image segments *and* a meta block");
        Check(!daguWifiArenaPlanBuild(&b, DAGU_WIFI_C_BHIE_SEGS_MAX * DAGU_WIFI_C_SBL_BYTES + 1u,
                                      &plan),
              "an image one byte past 9 segments is refused");
        Check(daguWifiArenaPlanBuild(&b, DAGU_WIFI_C_BHIE_SEGS_MAX * DAGU_WIFI_C_SBL_BYTES, &plan),
              "exactly 9 segments is accepted");
    }

    /* ---- the gate ------------------------------------------------------------------------ */
    {
        DaguWifiPhaseAResult a;
        DaguWifiPhaseBResult b;

        daguWifiPhaseAResultReset(&a);
        a.attempted = true;
        a.stage = DAGU_WIFI_STAGE_DONE;
        a.error = DAGU_WIFI_ERR_NONE;
        a.linkUp = true;
        a.epFound = true;
        a.epId = DAGU_WIFI_QCA_VENDOR_DEVICE;
        daguWifiPhaseBResultReset(&b);
        b.attempted = true;
        b.mode = DAGU_WIFI_PHASEB_MODE_IDENTITY;
        b.identityMap = false;
        b.dmaBase = DAGU_WIFI_IOVA_BASE;
        b.arenaSegs = 1u;
        b.arenaPageBytes = DAGU_WIFI_DMA_BYTES;
        b.bar0Size = 0x100000u;
        b.bar0Assigned = 0x61000004u;   /* the QCA6390's config dword: 1 MiB, 64-bit, base 0x61000000 */

        CheckI32(daguWifiPhaseCGateError(&a, &b), DAGU_WIFI_C_ERR_NONE, "a clean pair passes");
        DaguWifiPhaseBResult b1 = b;
        b1.mode = DAGU_WIFI_PHASEB_MODE_PASSTHROUGH;
        CheckI32(daguWifiPhaseCGateError(&a, &b1), DAGU_WIFI_C_ERR_GATE,
                 "B-1 has no device window, so C-1 refuses it");
        DaguWifiPhaseBResult noDma = b;
        noDma.dmaBase = 0u;
        CheckI32(daguWifiPhaseCGateError(&a, &noDma), DAGU_WIFI_C_ERR_GATE,
                 "and neither does a B-2 that never built the window");
        DaguWifiPhaseBResult berr = b;
        berr.error = DAGU_WIFI_B_ERR_ALLOC;
        CheckI32(daguWifiPhaseCGateError(&a, &berr), DAGU_WIFI_C_ERR_GATE,
                 "a failed Phase B is refused, not retried blindly");
        DaguWifiPhaseBResult smallBar = b;
        smallBar.bar0Size = 0x80000u;
        CheckI32(daguWifiPhaseCGateError(&a, &smallBar), DAGU_WIFI_C_ERR_GATE,
                 "a BAR0 too small for the window register + the aperture is refused");
        DaguWifiPhaseBResult noBar = b;
        noBar.bar0Assigned = 0u;
        CheckI32(daguWifiPhaseCGateError(&a, &noBar), DAGU_WIFI_C_ERR_GATE,
                 "no assigned BAR0 has no base to map, so no C-1");
        DaguWifiPhaseBResult movedBar = b;
        movedBar.bar0Assigned = 0x61200000u;
        CheckI32(daguWifiPhaseCGateError(&a, &movedBar), DAGU_WIFI_C_ERR_GATE,
                 "a BAR0 base that is not the one Phase B assigns is refused, not mapped");
        /* The config dword carries the 64-bit flag in bit 2; the *base* is what gets masked out of it.
         * Both halves are asserted here because the difference between them is exactly the `v69`
         * failure: mapping 0x61000004 shifts every register four bytes high. */
        CheckU64(daguWifiBarBase(0x61000004u), 0x61000000ULL, "the BAR0 base masks off the flag nibble");
        CheckU64(daguWifiBarBase(0x61000000u), 0x61000000ULL, "a 32-bit BAR is its own base");
        CheckU64(daguWifiBarBase(0x6100000Cu), 0x61000000ULL, "every flag bit is masked, not just bit 2");
        CheckU64(daguWifiBarBase(0xFFFFFFFFu), 0xFFFFFFF0ULL,
                 "an all-ones readback is not silently turned into a usable base");
        Check(daguWifiBarBaseOk(0x61000004u), "the assigned dword names a usable base");
        Check(!daguWifiBarBaseOk(0u), "nothing assigned is not a base");
        Check(!daguWifiBarBaseOk(0x123u), "and a base that is not page aligned is refused");
        DaguWifiPhaseAResult badA = a;
        badA.linkUp = false;
        CheckI32(daguWifiPhaseCGateError(&badA, &b), DAGU_WIFI_C_ERR_GATE,
                 "Phase A without a link is refused");
        CheckI32(daguWifiPhaseCGateError(nullptr, &b), DAGU_WIFI_C_ERR_GATE, "no Phase A is refused");
        CheckI32(daguWifiPhaseCGateError(&a, nullptr), DAGU_WIFI_C_ERR_GATE, "no Phase B is refused");
    }

    /* ---- command parsing and the command-register arithmetic ------------------------------ */
    {
        CheckI32(daguWifiPhaseCArgFromCommand("wifi.phasec"), DAGU_WIFI_C_ARG_DEFAULT,
                 "no argument means C-1");
        CheckI32(daguWifiPhaseCArgFromCommand("wifi.phasec 1"), DAGU_WIFI_C_ARG_C1, "explicit 1");
        CheckI32(daguWifiPhaseCArgFromCommand("wifi.phasec c1"), DAGU_WIFI_C_ARG_C1, "and c1");
        CheckI32(daguWifiPhaseCArgFromCommand("wifi.phasec\t2\r\n"), DAGU_WIFI_C_ARG_C2,
                 "a tab and a CR/LF do not change the token");
        CheckI32(daguWifiPhaseCArgFromCommand("wifi.phasec 3"), DAGU_WIFI_C_ARG_C3, "and 3");
        CheckI32(daguWifiPhaseCArgFromCommand("wifi.phasec 9"), DAGU_WIFI_C_ARG_BAD, "9 is a usage error");
        CheckI32(daguWifiPhaseCArgFromCommand("wifi.phasec b1"), DAGU_WIFI_C_ARG_BAD,
                 "the Phase B form is not a Phase C argument");
        CheckI32(daguWifiPhaseCArgFromCommand(nullptr), DAGU_WIFI_C_ARG_DEFAULT,
                 "a null line falls back to the default");

        CheckU32(daguWifiCommandBusMaster(0x0002u), 0x0006u, "MEM_SPACE | BUS_MASTER");
        CheckU32(daguWifiCommandBusMaster(0x00070002u), 0x0006u,
                 "bits above the 16-bit command register are not written back");
        CheckU32(daguWifiCommandNoMaster(0x0006u), 0x0002u, "the rollback leaves MEM_SPACE alone");
        CheckU32(daguWifiCommandNoMaster(0x0007u), 0x0003u, "and clears only BUS_MASTER");
        Check(daguWifiRouteIntact(0x80001C01u, 0x00000348u, 0x01000100u, 0x80001C01u, 0x00000348u,
                                  0x01000100u),
              "the route check compares all three registers");
        Check(!daguWifiRouteIntact(0u, 0x00000348u, 0x01000100u, 0x80001C01u, 0x00000348u,
                                   0x01000100u),
              "and a cleared SMR fails it");
    }

    /* ---- MSI representability ------------------------------------------------------------ */
    {
        Check(daguWifiMsiAddrFits(0x00800000u, 0x022252A000ULL),
              "a 64-bit capability can name a 36-bit address");
        Check(!daguWifiMsiAddrFits(0x00000000u, 0x022252A000ULL),
              "a 32-bit capability cannot: this is the `v68` sink refusal");
        Check(daguWifiMsiAddrFits(0x00000000u, 0x7FF000ULL), "below 4 GiB it can");
        Check(!daguWifiMsiAddrFits(0x00000000u, 0x100000000ULL), "at exactly 4 GiB it cannot");
    }

    /* ---- C1-0 step 4: the fuse block's two power gates (D3) ------------------------------- */
    {
        /* cnss2/pci.c:1349-1357 clears BIT(2) | BIT(0). Clearing only bit 2 (what this driver did
         * first) leaves the second gate asserted, and a half-powered fuse block answers from what is
         * already latched -- a state that reads like a working register. */
        CheckU32(DAGU_WIFI_QCA_WLAON_QFPROM_PWR_CLEAR, 0x00000005u, "both gates, not just bit 2");
        CheckU32(DAGU_WIFI_QCA_WLAON_QFPROM_PWR_CLEAR & DAGU_WIFI_QCA_WLAON_QFPROM_PWR_BIT,
                 DAGU_WIFI_QCA_WLAON_QFPROM_PWR_BIT, "bit 2 is still in the clear mask");
        CheckU32(DAGU_WIFI_QCA_WLAON_QFPROM_PWR_CLEAR & DAGU_WIFI_QCA_WLAON_QFPROM_PWR_BIT0,
                 DAGU_WIFI_QCA_WLAON_QFPROM_PWR_BIT0, "and bit 0 went in with it");
        /* What the write actually is: the register masked down, both gates dropped. */
        CheckU32(0xFFFFFFFFu & ~DAGU_WIFI_QCA_WLAON_QFPROM_PWR_CLEAR, 0xFFFFFFFAu,
                 "a set register comes back with exactly those two bits cleared");
    }

    /* ---- formatters ---------------------------------------------------------------------- */
    {
        DaguWifiPhaseCResult r;

        daguWifiPhaseCResultReset(&r);
        r.attempted = true;
        r.stage = DAGU_WIFI_C_STAGE_DONE;
        r.execEnv = DAGU_WIFI_BHI_EE_AMSS;
        r.romCtl = 0x111u;
        r.cmdBefore = 0x0002u;
        r.cmdAfter = 0x0006u;
        r.sblSeq = DAGU_WIFI_C_SEQ_FIRST;
        r.bhiStatus = 0x80000000u | DAGU_WIFI_C_SEQ_FIRST;
        r.bhieSeq = DAGU_WIFI_C_SEQ_FIRST + 1u;
        r.bhieStatus = 0x80000000u | (DAGU_WIFI_C_SEQ_FIRST + 1u);
        r.tablePa = 0x90341000ULL + 0x480000ULL;
        r.ctxPa = 0x90341000ULL + 0x490000ULL;
        r.sinkPa = 0x90B40000ULL;
        r.imageBytes = 4352144u;
        r.segCount = 9u;
        r.entries = 9u;
        r.tableBytes = 144u;
        r.mhiStatus = 0x00000201u;
        r.erdb = 0x00D00u;
        r.ms = 455u;

        char line[DAGU_WIFI_PHASEC_LINE_MAX];

        daguWifiFormatPhaseCResult(&r, line, sizeof(line));
        Check(std::strstr(line, "cstg=10 cerr=0") != nullptr, "the summary names the stage and result");
        Check(std::strstr(line, "ee=2") != nullptr, "and the execution environment");
        Check(std::strstr(line, "rom=0x111") != nullptr, "and the chip power-up readback");
        Check(std::strstr(line, "ent=9") != nullptr, "and the vector-table entry count");
        Check(std::strlen(line) < DAGU_WIFI_PHASEC_LINE_MAX,
              "a fully populated record fits its line");
        Check(std::strlen(line) < DAGU_WIFI_STATUS_CONSOLE_MAX,
              "and fits the wifi.status buffer, which is sized by Phase B's longer line");

        /* The failure line only prints when something is flagged, and carries the numbers a
         * `cerr=-67` alone cannot distinguish ("never answered" vs "the PBL rejected the image"). */
        char failLine[DAGU_WIFI_PHASEC_FAIL_LINE_MAX];

        daguWifiFormatPhaseCFail(&r, failLine, sizeof(failLine));
        Check(failLine[0] == '\0', "a clean record prints no failure line");
        r.error = DAGU_WIFI_C_ERR_SBL;
        r.cFail = DAGU_WIFI_C_FAIL_BHI_STATE;
        r.bhiStatus = 0xC0000000u;
        r.bhiErrCode = 0x11u;
        daguWifiFormatPhaseCFail(&r, failLine, sizeof(failLine));
        Check(std::strstr(failLine, "bits=0x002") != nullptr, "the failure line carries the bit");
        Check(std::strstr(failLine, "bhi_ec=0x00000011") != nullptr, "and the endpoint's error code");
        Check(std::strlen(failLine) < DAGU_WIFI_PHASEC_FAIL_LINE_MAX,
              "the failure line fits its buffer");
        Check(std::strcmp(daguWifiExecEnvName(DAGU_WIFI_BHI_EE_AMSS), "amss") == 0,
              "the execution-environment names are the ones the log uses");
        Check(std::strcmp(daguWifiExecEnvName(DAGU_WIFI_BHI_EE_SBL), "sbl") == 0, "sbl too");
    }
}

/* The Phase C fixture: a device that has already completed Phase B, plus the firmware bytes the
 * sequence copies. `run()` drives the real daguWifiPhaseCRun() through the same fake HAL. */
struct PhaseCFixture {
    PhaseBFixture            b;
    DaguWifiFirmwareSet      fw;
    DaguWifiPhaseCResult     result;
    UINT32                  *amss;
    UINT32                   amssBytes;

    BOOL init(UINT32 bytes = 4352144u,
              UINT32 arenaRequest = DAGU_WIFI_PHASEB_ARENA_DEFAULT)
    {
        if (!b.init(DAGU_WIFI_PHASEB_MODE_IDENTITY, arenaRequest)) {
            return false;
        }
        amssBytes = bytes;
        amss = static_cast<UINT32 *>(std::calloc((bytes / 4u) + 2u, 4u));
        if (amss == nullptr) {
            return false;
        }
        /* A recognisable pattern, and a real ELF magic at the front: the sequence must copy it
         * verbatim, so nothing depends on the contents except the comparison the tests make. */
        for (UINT32 i = 0u; i < bytes / 4u; i++) {
            amss[i] = 0x5A000000u | (i & 0xFFFFFFu);
        }
        reinterpret_cast<UINT8 *>(amss)[0] = 0x7Fu;
        reinterpret_cast<UINT8 *>(amss)[1] = 'E';
        reinterpret_cast<UINT8 *>(amss)[2] = 'L';
        reinterpret_cast<UINT8 *>(amss)[3] = 'F';
        fw.amss = reinterpret_cast<const UINT8 *>(amss);
        fw.amssBytes = bytes;
        fw.m3 = fw.amss;
        fw.m3Bytes = 0u;
        fw.bdf = fw.amss;
        fw.bdfBytes = 0u;
        fw.regdb = fw.amss;
        fw.regdbBytes = 0u;
        daguWifiPhaseCResultReset(&result);
        return true;
    }

    ~PhaseCFixture()
    {
        std::free(amss);
        amss = nullptr;
    }

    /* Phase B must succeed first: C-1 writes the image into *its* arena and re-reads *its* route. */
    INT32 phaseB()
    {
        return b.run();
    }

    INT32 run()
    {
        return daguWifiPhaseCRun(&b.hal, &b.phaseA, &b.result, &fw, &result);
    }
};

static VOID PhaseCHappyPath(VOID)
{
    Section("phaseC-happy");
    PhaseCFixture fx;
    Check(fx.init(), "fake device allocated");
    if (fx.b.dev.mem[0] == nullptr) {
        return;
    }
    CheckI32(fx.phaseB(), DAGU_WIFI_B_ERR_NONE, "Phase B completes first");
    const INT32 rc = fx.run();
    const DaguWifiPhaseCResult &r = fx.result;

    CheckI32(rc, DAGU_WIFI_C_ERR_NONE, "C-1 returns 0");
    CheckU32(r.stage, DAGU_WIFI_C_STAGE_DONE, "stage is DONE");
    Check(r.gateOk, "the gate accepted Phase A + Phase B");
    Check(r.firmwareOk, "and the firmware set");
    Check(r.planOk, "the arena plan was built");
    CheckU32(r.segCount, 9u, "9 image segments");
    CheckU32(r.entries, 9u, "9 vector-table entries");
    CheckU32(r.tableBytes, 144u, "144 bytes of vector table");
    CheckU32(r.cFail, DAGU_WIFI_C_FAIL_NONE, "no failure flag");
    CheckU32(r.romCtl, DAGU_WIFI_QCA_REG_PCIE_SOC_RESET_VAL, "the chip took 0x111");
    CheckU32(r.romTries, 1u, "on the first write");
    CheckU32(r.romBhieoff, DAGU_WIFI_BHIEOFF_QCA6390, "BHIEOFF was read live (0x224)");
    Check(!(r.mhiCtrlReset & DAGU_WIFI_MHI_CTRL_RESET), "MHICTRL.RESET self-cleared");
    CheckU32(r.bhiVerAfter, DAGU_WIFI_BHI_VER_QCA6390, "and BHI_VER is readable after the reset");
    Check(r.routeIntact, "this run's SMR/S2CR/PARF re-read matched");
    CheckU32(r.cmdBefore, DAGU_WIFI_DBI_COMMAND_MEM_SPACE, "the command register started at MEM_SPACE");
    CheckU32(r.cmdAfter, DAGU_WIFI_DBI_COMMAND_MEM_SPACE | DAGU_WIFI_DBI_COMMAND_BUS_MASTER,
             "and now has BUS_MASTER as well");
    /* F1: the *root port's* command register, which C1-0's chip-internal reset clears. In this fixture
     * nothing ever wrote it, so it starts at 0 -- exactly what the reset leaves on a real part -- and
     * the run's own repair is the only reason the RC can forward. */
    CheckU32(r.rpCmdBefore, 0u, "the RC command register started at what C1-0's reset left: 0");
    CheckU32(r.rpCmdAfter, DAGU_WIFI_DBI_COMMAND_RC_VALUE,
             "and the run re-armed it with MEM_SPACE | BUS_MASTER");
    CheckU32(fakeMemRead(&fx.b.dev, DAGU_WIFI_WIN_DBI, DAGU_WIFI_DBI_COMMAND) &
                 DAGU_WIFI_DBI_COMMAND_RC_VALUE,
             DAGU_WIFI_DBI_COMMAND_RC_VALUE, "the device agrees the RC can forward memory TLPs");
    CheckU32(r.rpMemWin, 0x63F06030u, "and the forwarding window is the arena's");
    /* C1-1b (`v77`): the endpoint's link/MSI repair, run at the point the reference runs it
     * (J716fWcnProbe.cpp:1938-1939). Phase B armed the MSI capability; C1-0's chip-internal core
     * reset cleared it, so without this step C1-4 would poll a transfer the AMSS never interrupts. */
    Check(r.epLinkDone, "C1-1b walked the capability list");
    CheckU32(r.epMsiCapOff, 0x40u, "the MSI capability is at 0x40 in this fake's chain");
    CheckU32(r.epPcieCapOff, 0x50u, "and the PCIe capability at 0x50");
    Check(daguWifiMsiControlEnabled(r.epMsiAfter, DAGU_WIFI_MSI_MME_EXPONENT),
          "MSI came back enabled with MME=2 after the reset");
    CheckU32(r.epAspmAfter & DAGU_WIFI_PCIE_LINK_CTRL_ASPM_MASK, 0u,
             "and ASPM L0s/L1 are off for the download");
    CheckU32(fakeMemRead(&fx.b.dev, DAGU_WIFI_WIN_CFG, r.epMsiCapOff), r.epMsiAfter,
             "the device agrees with the record's MSI readback");
    CheckU32(fakeMemRead(&fx.b.dev, DAGU_WIFI_WIN_CFG, r.epMsiCapOff + DAGU_WIFI_MSI_CAP_ADDR),
             (UINT32)r.sinkDma, "and the Message Address is the device-visible sink");
    /* `v77`'s DRAM/ring evidence on the healthy path: the vector table really is in DRAM and the
     * sink peek really ran. A zero sink here is the fake's answer (it posts no MSI vector), and the
     * field says the read happened rather than that the page is empty by default. */
    Check(r.tablePeekOk, "the vector table was read back through the uncached peek");
    CheckU32(r.tableWord0, 0xA0000000u, "entry 0's address low half is the window base");
    CheckU32(r.tableWord2, 0x00080000u, "and its size low half is 512 KiB");
    Check(r.sinkPeekOk, "the MSI sink page was read too");
    CheckU32(r.sinkWord0, 0u, "the fake posts no vector, so the page is still zero");
    CheckU32(r.bhieDbAfter,
             fakeMemRead(&fx.b.dev, DAGU_WIFI_WIN_BAR0, fx.b.dev.mhiBhie + DAGU_WIFI_BHIE_TXVECDB),
             "and the doorbell readback is the register's answer, not the value written");
    CheckU32(r.sblSeq, DAGU_WIFI_C_SEQ_FIRST, "the SBL sequence is 0x5EED");
    CheckU32(r.bhiStatus, 0x80000000u | DAGU_WIFI_C_SEQ_FIRST, "BHI reports SUCCESS for it");
    Check(r.sblSeqEchoed, "and echoed the sequence");
    CheckU32(r.bhiErrCode, 0u, "with no error code");
    CheckU32(r.bhieSeq, DAGU_WIFI_C_SEQ_FIRST + 1u, "BHIe uses the next sequence");
    CheckU32(r.bhieStatus, 0x80000000u | (DAGU_WIFI_C_SEQ_FIRST + 1u), "and reports SUCCESS");
    Check(r.bhieSeqEchoed, "and echoed its sequence");
    CheckU32(r.execEnv, DAGU_WIFI_BHI_EE_AMSS, "EE reached AMSS: the firmware is in mission mode");
    CheckU32(r.gfsr, 0u, "with no global SMMU fault");
    CheckU32(r.cbFsr, 0u, "and no context fault");
    CheckU32(r.cbFar, 0u, "and no fault address");
    /* D1: what was really staged, read back *after* the clean and through a mapping that cannot
     * answer from this core's cache. The SBL is an ELF, so the only healthy value is the magic --
     * and this is the field that tells "the flush never reached DRAM" apart from "the PBL refused a
     * good image", two failures that used to look identical from the outside. */
    CheckU32(r.sblWord0, 0x464C457Fu, "D1: segment 0 reads back as an ELF, through the uncached map");
    CheckU32(r.mhiStatus & DAGU_WIFI_MHI_STATUS_READY, DAGU_WIFI_MHI_STATUS_READY,
             "MHI is READY at exit");
    Check(r.erdb != 0u, "the event-ring doorbell offset was read");
    /* C1-3 no longer hands over on the first `EE == SBL` read: the SBL writes that word when it starts
     * executing, and only then arms BHIe (see DAGU_WIFI_C_SBL_SETTLE_POLLS). This fixture posts no EE
     * event, so the settle window is what finishes the handover -- 8 samples, i.e. 7 x 5 ms sleeps. */
    CheckU32(r.sblSettle, DAGU_WIFI_C_SBL_SETTLE_POLLS,
             "the EE==SBL sample had to stand for the whole settle window");
    CheckU32(r.ms, (DAGU_WIFI_C_SBL_SETTLE_POLLS - 1u) * DAGU_WIFI_C_POLL_MS,
             "which is the only wait this fake makes the run sleep through");
    CheckU32(r.erEvents, 0u, "no ER0 event was posted, so none was consumed");
    /* C1-4's evidence: the live BHIe base and the three transfer words as written and read back. */
    CheckU32(r.bhieOff, DAGU_WIFI_BHIEOFF_QCA6390, "BHIe was programmed through the live BHIEOFF");
    CheckU32(r.bhieAddrLo, (UINT32)r.tableDma, "TXVECADDR_LOW is the table's device address");
    CheckU32(r.bhieAddrHi, 0u, "with a zero high half (the table is below 4 GiB)");
    CheckU32(r.bhieSz, 144u, "TXVECSIZE is 9 entries x 16 bytes");
    CheckU32(r.bhieAddrEchoLo, r.bhieAddrLo, "and the chip read the address back unchanged");
    CheckU32(r.bhieAddrEchoHi, r.bhieAddrHi, "both halves");
    CheckU32(r.bhieSzEcho, r.bhieSz, "TXVECSIZE too");
    CheckU32(fx.b.dev.bhieEarlyDoorbells, 0u,
             "and no BHIe doorbell was ever rung at an environment other than the SBL");
    Check(!r.rolledBack, "nothing was rolled back on the success path");

    /* The mapping every register access went through. Phase B records the config *dword* 0x61000004
     * (bit 2 = 64-bit BAR); mapping from that value instead of the base is the `v69` bug: the window
     * select lands on 0x3110, no window is selected, and step 0 reads all ones. Asserted on the HAL's
     * recorded physical base, because that -- not the register values -- is what the fake cannot fake. */
    CheckU32(fx.b.result.bar0Assigned, 0x61000004u, "Phase B recorded the config dword, flags included");
    CheckU64(fx.b.dev.mapPhys[DAGU_WIFI_WIN_BAR0], DAGU_WIFI_BAR0_BASE,
             "BAR0 is mapped at its base, not at the config dword");
    CheckU32(fx.b.dev.mapSize[DAGU_WIFI_WIN_BAR0], fx.b.result.bar0Size,
             "over the size the endpoint decodes");
    CheckU32(r.barPa, 0x61000000u, "and the record says which base that was");

    /* C1-0's own evidence: which step finished, that the window select echoed, and that the aperture
     * then answered. `rom_ms` exists because `ms=0` through C1-0 means "no poll", not "no sleep". */
    CheckU32(r.romStep, 8u, "all nine C1-0 steps ran (the last one is numbered 8)");
    // Step 8 ends by restoring the window the chip itself was on: the last internal access was 0x1F8060C
    // (window 63), so the restore selects 0x3F and the check requires that echo. romMark then names the
    // step's own target, MHICTRL at 0x38 -- a host register below the aperture, i.e. window 0.
    CheckU32(r.romWin, 0u, "the step's own target is a direct host register");
    CheckU32(r.romOff, DAGU_WIFI_MHI_CTRL, "MHICTRL, the register the step 9 criterion watches");
    CheckU32(r.romSel, 0x4000003Fu, "0x310C was restored to the chip's own window, 0x3F");
    CheckU32(r.romEcho, 0x4000003Fu, "and echoed it, so the aperture really is enabled");
    CheckU32(r.romMs, 55u, "C1-0's own sleeps: 5 ms + 2 x 10 + 2 x 10 + 10 ms");
    CheckU32(r.cFail & DAGU_WIFI_C_FAIL_WINDOW, 0u, "no window fault was flagged");

    /* The plan really is the arena Phase B built: the sink is its last page, the table and the
     * context block sit inside the same mapped block. */
    CheckU64(r.sinkPa, fx.b.result.arenaPa[0] + (UINT64)fx.b.result.arenaBytes -
                           DAGU_WIFI_MSI_SINK_BYTES,
             "the sink is the arena tail, not an allocation");
    CheckU64(r.tablePa, fx.b.result.arenaPa[0] + 0x500000ULL, "the table is 5 MiB in");
    CheckU64(r.ctxPa, r.tablePa + DAGU_WIFI_C_META_CTX_OFF, "and the contexts 64 KiB past it");

    /* The bytes the firmware will read: segment 0 holds the first 512 KiB of the image, the last
     * segment holds 157,840 bytes of it and zeros after that. */
    {
        const UINT8 *arena =
            reinterpret_cast<const UINT8 *>(fx.b.dev.dmaVa[DAGU_WIFI_PT_POOL_TABLES]);

        CheckU32(fx.b.dev.dmaBytes[DAGU_WIFI_PT_POOL_TABLES], DAGU_WIFI_DMA_BYTES,
                 "the arena is still the run's 8 MiB block");
        Check(arena[0] == 0x7Fu && arena[1] == 'E' && arena[2] == 'L' && arena[3] == 'F',
              "segment 0 starts with the image's ELF magic");
        Check(std::memcmp(arena, fx.fw.amss, DAGU_WIFI_C_SBL_BYTES) == 0,
              "and all 512 KiB of segment 0 are the image");
        const UINT8 *last = arena + 8u * DAGU_WIFI_C_SBL_BYTES;
        const UINT32 tail = 4352144u - 8u * DAGU_WIFI_C_SBL_BYTES;

        Check(std::memcmp(last, fx.fw.amss + 8u * DAGU_WIFI_C_SBL_BYTES, tail) == 0,
              "segment 8 holds the 157,840-byte tail");
        Check(last[tail] == 0u, "and is zero-filled from the image's end to the segment's end");
        Check(last[DAGU_WIFI_C_SBL_BYTES - 1u] == 0u, "right up to the last byte of the segment");
    }

    /* The vector table itself, as the firmware reads it out of the arena. */
    {
        const UINT8 *arena =
            reinterpret_cast<const UINT8 *>(fx.b.dev.dmaVa[DAGU_WIFI_PT_POOL_TABLES]);
        const UINT64 tableAt = 0x500000ULL;
        UINT64 sizes[9];

        for (UINT32 i = 0u; i < 9u; i++) {
            UINT64 address = 0u;
            UINT64 size = 0u;

            std::memcpy(&address, arena + tableAt + i * 16u, 8u);
            std::memcpy(&size, arena + tableAt + i * 16u + 8u, 8u);
            /* The *device* address, not the physical one: the SBL copies from what this table names,
             * so 0xA0000000 + i*512 KiB is the only value that can work while the memory is at
             * arenaPa[0]. `v72`'s table held the physical address and the copy never completed. */
            CheckU64(address, DAGU_WIFI_IOVA_BASE + (UINT64)i * DAGU_WIFI_C_SBL_BYTES,
                     "a vector table entry names its segment's device address");
            Check(address < DAGU_WIFI_PT_VA_LIMIT_4G, "every entry is inside 32 bits");
            sizes[i] = size;
        }
        CheckU64(sizes[0], DAGU_WIFI_C_SBL_BYTES, "with a full 512 KiB for every full segment");
        CheckU64(sizes[8], 157840ULL, "and the short tail last");
    }

    /* Order: a chip window is selected before the first internal access; BUS_MASTER is written after
     * the SMR/S2CR/PARF reads and before the BHI doorbell; the BHIe doorbell is written only after
     * MHI was put into M0. */
    {
        INT32 windowWrite = -1;
        INT32 internalAccess = -1;
        INT32 bmWrite = -1;
        INT32 bhiDoorbell = -1;
        INT32 mhiCtrlM0 = -1;
        INT32 bhieDoorbell = -1;

        for (UINT32 i = 0u; i < fx.b.dev.eventCount; i++) {
            const Event &e = fx.b.dev.events[i];
            if ((e.kind == kEvWrite) && (e.window == DAGU_WIFI_WIN_BAR0) &&
                (e.offset == DAGU_WIFI_QCA_WINDOW_REG)) {
                if (windowWrite < 0) {
                    windowWrite = (INT32)i;
                }
            }
            if ((e.kind == kEvWrite) && (e.window == DAGU_WIFI_WIN_BAR0) &&
                (e.offset >= DAGU_WIFI_QCA_WINDOW_DATA) && (internalAccess < 0)) {
                internalAccess = (INT32)i;
            }
            if ((e.kind == kEvWrite) && (e.window == DAGU_WIFI_WIN_BAR0) &&
                (e.offset == fx.b.dev.mhiBhi + DAGU_WIFI_BHI_IMGTXDB) && (bhiDoorbell < 0)) {
                bhiDoorbell = (INT32)i;
            }
            /* The *M0* write, not the RESET pulse earlier in C1-0: the state field is what
             * distinguishes them. */
            if ((e.kind == kEvWrite) && (e.window == DAGU_WIFI_WIN_BAR0) &&
                (e.offset == DAGU_WIFI_MHI_CTRL) &&
                ((e.value & DAGU_WIFI_MHI_STATE_MASK) ==
                 (DAGU_WIFI_MHI_STATE_M0 << DAGU_WIFI_MHI_STATE_SHIFT)) &&
                (mhiCtrlM0 < 0)) {
                mhiCtrlM0 = (INT32)i;
            }
            /* The BHIe doorbell, not chipPowerUp's clear of the same register (value 0). */
            if ((e.kind == kEvWrite) && (e.window == DAGU_WIFI_WIN_BAR0) &&
                (e.offset == fx.b.dev.mhiBhie + DAGU_WIFI_BHIE_TXVECDB) && (e.value != 0u) &&
                (bhieDoorbell < 0)) {
                bhieDoorbell = (INT32)i;
            }
        }
        (VOID)bmWrite;
        Check((windowWrite >= 0) && (internalAccess > windowWrite),
              "a chip window is selected before the first internal access");
        Check((mhiCtrlM0 >= 0) && (bhieDoorbell > mhiCtrlM0),
              "the BHIe doorbell comes after M0");
        Check((bhiDoorbell >= 0) && (mhiCtrlM0 > bhiDoorbell),
              "and M0 comes after the SBL doorbell");
        /* F5/U2 from the proof side: the vector table and all nine segments reached DRAM *before* the
         * doorbell named them. The flush hook records the physical address it cleaned, so this is the
         * pair "the memory that was cleaned" / "the address the table hands the SBL" being the same. */
        Check(bhieDoorbell > 0, "the BHIe doorbell was written at all");
        {
            BOOL tableFlushed = false;

            for (INT32 i = 0; i < bhieDoorbell; i++) {
                const Event &e = fx.b.dev.events[i];

                if ((e.kind == kEvFlush) && (e.phys == r.tablePa) && (e.offset >= 144u)) {
                    tableFlushed = true;
                }
            }
            Check(tableFlushed, "the 144-byte vector table was cleaned before the BHIe doorbell");
            for (UINT32 s = 0u; s < 9u; s++) {
                const UINT64 pa = fx.b.result.arenaPa[0] + (UINT64)s * DAGU_WIFI_C_SBL_BYTES;
                BOOL flushed = false;

                for (INT32 i = 0; i < bhieDoorbell; i++) {
                    const Event &e = fx.b.dev.events[i];

                    if ((e.kind == kEvFlush) && (e.phys == pa) &&
                        (e.offset == DAGU_WIFI_C_SBL_BYTES)) {
                        flushed = true;
                    }
                }
                Check(flushed, "every 512 KiB image segment is cleaned before the BHIe doorbell");
            }
        }
    }

    /* The context block the firmware reads: two valid event rings, one command ring. */
    {
        const UINT8 *ctx =
            reinterpret_cast<const UINT8 *>(fx.b.dev.dmaVa[DAGU_WIFI_PT_POOL_TABLES]) +
            0x500000u + DAGU_WIFI_C_META_CTX_OFF;
        const UINT32 evOff = daguWifiMhiCtxEvOff();

        for (UINT32 ring = 0u; ring < 2u; ring++) {
            UINT32 type = 0u;
            UINT64 base = 0u;

            std::memcpy(&type, ctx + evOff + ring * DAGU_WIFI_MHI_CTX_BYTES + 4u, 4u);
            std::memcpy(&base, ctx + evOff + ring * DAGU_WIFI_MHI_CTX_BYTES + 12u, 8u);
            CheckU32(type, DAGU_WIFI_MHI_ER_TYPE_VALID, "the event-ring context is VALID");
            CheckU64(base, r.ctxDma + daguWifiMhiErRingOff(ring),
                     "and points at its ring's device address inside the context block");
        }
        CheckU32(fakeMemRead(&fx.b.dev, DAGU_WIFI_WIN_BAR0, DAGU_WIFI_MHI_CFG) &
                     DAGU_WIFI_MHI_CFG_NER_MASK,
                 DAGU_WIFI_MHI_EV_RINGS << DAGU_WIFI_MHI_CFG_NER_SHIFT, "MHICFG.NER = 2");
        CheckU32(fakeMemRead(&fx.b.dev, DAGU_WIFI_WIN_BAR0, DAGU_WIFI_MHI_CCABAP),
                 (UINT32)r.ctxDma, "CCABAP = the channel-context array's device address");
        CheckU32(fakeMemRead(&fx.b.dev, DAGU_WIFI_WIN_BAR0, DAGU_WIFI_MHI_ECABAP),
                 (UINT32)(r.ctxDma + daguWifiMhiCtxEvOff()), "ECABAP = the event-ring contexts");
        CheckU32(fakeMemRead(&fx.b.dev, DAGU_WIFI_WIN_BAR0, DAGU_WIFI_MHI_CRCBAP),
                 (UINT32)(r.ctxDma + daguWifiMhiCtxCmdOff()), "CRCBAP = the command context");
    }

    /* Every window was unmapped, and the endpoint was left able to master (that is the point). */
    {
        BOOL stillMapped = false;

        for (UINT32 i = 0u; i < DAGU_WIFI_WIN_COUNT; i++) {
            if (fx.b.dev.mapped[i]) {
                stillMapped = true;
            }
        }
        Check(!stillMapped, "every window is unmapped on the success path");
        CheckU32(fx.b.dev.command & DAGU_WIFI_DBI_COMMAND_BUS_MASTER,
                 DAGU_WIFI_DBI_COMMAND_BUS_MASTER, "and BUS_MASTER is left on for mission mode");
        Check(!fx.b.dev.overflow, "the event log did not overflow");
    }

    char line[DAGU_WIFI_PHASEC_LINE_MAX];

    daguWifiFormatPhaseCResult(&r, line, sizeof(line));
    Check(std::strstr(line, "cstg=10 cerr=0") != nullptr, "the summary reports success");
    Check(std::strstr(line, "ee=2") != nullptr, "at EE=2");
    Check(std::strstr(line, "gfsr=0x00000000") != nullptr, "with a clean SMMU");
    /* The staging proof is on the success line too: a `cstg=10` with `sbl0=0x464c457f` is an image
     * the chip can execute, and the same line with any other word is the failure that matters even
     * though the handover reported success. */
    Check(std::strstr(line, "sbl0=0x464c457f") != nullptr, "and the staged ELF magic");
    /* The FSR pair: `cfsr0` is what C1-1 cleared before arming, `cfsr` what it read after. Printing
     * them apart is what makes `v71`'s 0x400 (PTWF, no fault bit) readable as a residue and not as a
     * translation fault. */
    Check(std::strstr(line, "cfsr0=0x00000000 cfsr=0x00000000") != nullptr,
          "and the FSR pair, residue first");
}

/* ---------------------------------------------------------------------------------------------
 * Phase C, C1-3 -> C1-4: the handover is a state, not a single read.
 *
 * `v75` ended at
 *   `cstg=8 cerr=-69 cfail=0x080 ... bhie_seq=0x00005eee bhie_st=0x00000000 ee=1 ...`
 * which says the SBL never touched the BHIe transfer. It does not say whether the doorbell was rung
 * before the SBL was listening for it -- and BHI_EXECENV cannot answer that: the SBL writes 1 there
 * when it starts executing, then finishes arming BHIe. Linux never uses the register as the gate; it
 * waits for the SBL's own EE event on ER0 (mhi_main.c:1260-1290, mhi_boot.c:655-670) and j716f acks
 * that ring on every 5 ms pass (J716fWcnProbe.cpp:1976-1981, :1797-1829). These tests pin the three
 * consequences of that:
 *   1. `EE` still reading PBL after M0 is waited out, and no doorbell is rung in that window.
 *   2. The SBL's EE event is consumed, acknowledged in the context and rung into ERDB, and it ends
 *      the settle immediately instead of after the window.
 *   3. TXVECADDR/SIZE are read back *before* the doorbell; a write the chip refuses stops the run and
 *      the echoed words are on the failure line.
 */
static VOID PhaseCBhieHandover(VOID)
{
    Section("phaseC-bhie-handover");

    /* 0. The two pure pieces the handover is made of. Both are arithmetic on a ring pointer, so they are
     *    tested here instead of being inferred from a register trace on the device. */
    {
        const UINT64 base = 0x0124422000ULL;
        const UINT64 bytes = 512u;

        CheckU64(daguWifiErConsumePointer(base, bytes, base, base), 0u,
                 "a read pointer that has not moved consumes nothing");
        CheckU64(daguWifiErConsumePointer(base, bytes, base + 16u, base), base,
                 "one event publishes the element before it");
        CheckU64(daguWifiErConsumePointer(base, bytes, base + 32u, base + 16u), base + 16u,
                 "the next one publishes the element before that");
        CheckU64(daguWifiErConsumePointer(base, bytes, base, base + 16u), base + bytes - 16u,
                 "a device pointer wrapped to the base publishes the tail");
        CheckU64(daguWifiErConsumePointer(base, bytes, base + bytes, base), 0u,
                 "one past the ring is not a pointer");
        CheckU64(daguWifiErConsumePointer(base, bytes, base - 16u, 0u), 0u,
                 "nor is one below it");
        CheckU64(daguWifiErConsumePointer(0u, bytes, base + 16u, 0u), 0u,
                 "an unprogrammed ring has no consumable pointer");
        CheckU64(daguWifiErConsumePointer(base, 0u, base + 16u, 0u), 0u,
                 "nor does a ring shorter than one element");
        Check(daguWifiErElementIsEeSbl((UINT32)DAGU_WIFI_BHI_EE_SBL << 24,
                                       DAGU_WIFI_MHI_EV_TYPE_EE << 16),
              "an EE event naming SBL is recognized");
        Check(!daguWifiErElementIsEeSbl((UINT32)DAGU_WIFI_BHI_EE_AMSS << 24,
                                        DAGU_WIFI_MHI_EV_TYPE_EE << 16),
              "an EE event naming AMSS is not the SBL's");
        Check(!daguWifiErElementIsEeSbl((UINT32)DAGU_WIFI_BHI_EE_SBL << 24, 0x2u << 16),
              "and a state-change event is not an EE event");
    }

    /* 1. M0 has been handed over, but BHI_EXECENV still answers PBL for the next few reads. That is the
     *    window the old code rung the doorbell in. It must now be waited out -- and the counter proves
     *    the doorbell was never rung while the chip still said PBL. */
    {
        PhaseCFixture fx;
        Check(fx.init(), "ee-late fixture");
        if (fx.b.dev.mem[0] == nullptr) {
            return;
        }
        CheckI32(fx.phaseB(), DAGU_WIFI_B_ERR_NONE, "Phase B completes");
        fx.b.dev.eeSblDelayReads = 3u;
        const INT32 rc = fx.run();
        const DaguWifiPhaseCResult &r = fx.result;

        CheckI32(rc, DAGU_WIFI_C_ERR_NONE, "a few PBL reads after M0 are waited out, not fatal");
        CheckU32(r.stage, DAGU_WIFI_C_STAGE_DONE, "and the run reaches mission mode");
        CheckU32(r.execEnv, DAGU_WIFI_BHI_EE_AMSS, "at EE=2");
        CheckU32(fx.b.dev.bhieEarlyDoorbells, 0u,
                 "the BHIe doorbell was never rung while the chip still said PBL");
        CheckU32(r.sblSettle, DAGU_WIFI_C_SBL_SETTLE_POLLS,
                 "and the settle window ran once EE did say SBL");
    }

    /* 2. The SBL posts its own EE event when it takes over. Consuming it is the reference's signal, so it
     *    has to end the settle on the first sample (no sleep), publish the consumed pointer in the
     *    context, and ring that value into ERDB[0] -- the same pair ackQca6390MhiEvents() writes. */
    {
        PhaseCFixture fx;
        Check(fx.init(), "sbl-ee-event fixture");
        if (fx.b.dev.mem[0] == nullptr) {
            return;
        }
        CheckI32(fx.phaseB(), DAGU_WIFI_B_ERR_NONE, "Phase B completes");
        /* The context block the plan will use: arena + 5 MiB (the meta block) + 64 KiB (the ER contexts).
         * Handing the fake the host view and the device base lets it move the device pointer exactly the
         * way the SBL's DMA would. */
        fx.b.dev.erEventCtxVa = reinterpret_cast<UINT8 *>(fx.b.dev.dmaVa[DAGU_WIFI_PT_POOL_TABLES]) +
                                0x500000u + DAGU_WIFI_C_META_CTX_OFF;
        fx.b.dev.erEventCtxDma = DAGU_WIFI_IOVA_BASE + 0x500000ULL + DAGU_WIFI_C_META_CTX_OFF;
        fx.b.dev.erEventOnM0 = true;
        const INT32 rc = fx.run();
        const DaguWifiPhaseCResult &r = fx.result;

        CheckI32(rc, DAGU_WIFI_C_ERR_NONE, "the run completes with the SBL's EE event");
        CheckU32(r.erEvents, 1u, "one ER0 event was consumed");
        CheckU32(r.erEe, 1u, "and it was the SBL's EE event (type 0x40, EXECENV=1)");
        CheckU32(r.sblSettle, 1u, "so the handover did not need the settle window");
        CheckU32(r.ms, 0u, "and no tick was spent waiting for it");
        CheckU32(r.execEnv, DAGU_WIFI_BHI_EE_AMSS, "mission mode was still reached");
        {
            const UINT64 expected = fx.b.dev.erEventCtxDma + daguWifiMhiErRingOff(0u);
            UINT64 acked = 0u;
            BOOL erdbRung = false;

            std::memcpy(&acked, fx.b.dev.erEventCtxVa + daguWifiMhiCtxEvOff() + 36u, 8u);
            CheckU64(acked, expected, "the consumed pointer was published in the ER0 context");
            for (UINT32 i = 0u; i < fx.b.dev.eventCount; i++) {
                const Event &e = fx.b.dev.events[i];

                if ((e.kind == kEvWrite) && (e.window == DAGU_WIFI_WIN_BAR0) &&
                    (e.offset == fx.b.dev.mhiErdb) && (e.value == (UINT32)expected)) {
                    erdbRung = true;
                }
            }
            Check(erdbRung, "and rung into ERDB[0]");
        }
    }

    /* 3. A transfer register the chip does not store. The doorbell must not be rung, and the failure line
     *    must carry the words as written and as read back -- `bhie_st=0` alone cannot tell this from a
     *    doorbell the SBL ignored. */
    {
        PhaseCFixture fx;
        Check(fx.init(), "bhie-address-sticky fixture");
        if (fx.b.dev.mem[0] == nullptr) {
            return;
        }
        CheckI32(fx.phaseB(), DAGU_WIFI_B_ERR_NONE, "Phase B completes");
        fx.b.dev.bhieAddrSticky = true;
        const INT32 rc = fx.run();
        const DaguWifiPhaseCResult &r = fx.result;

        CheckI32(rc, DAGU_WIFI_C_ERR_BHIE, "a TXVECADDR that will not take stops the run");
        CheckU32(r.stage, DAGU_WIFI_C_STAGE_BHIE, "at stage BHIE");
        Check((r.cFail & DAGU_WIFI_C_FAIL_BHIE_ECHO) != 0u, "with the BHIE_ECHO bit");
        CheckU32(r.bhieAddrEchoLo, 0u, "and the readback says the register is still 0");
        CheckU32(fx.b.dev.bhieEarlyDoorbells, 0u, "no doorbell was rung at a bad address");
        {
            INT32 doorbells = 0;

            for (UINT32 i = 0u; i < fx.b.dev.eventCount; i++) {
                const Event &e = fx.b.dev.events[i];

                if ((e.kind == kEvWrite) && (e.window == DAGU_WIFI_WIN_BAR0) &&
                    (e.offset == fx.b.dev.mhiBhie + DAGU_WIFI_BHIE_TXVECDB) && (e.value != 0u)) {
                    doorbells++;
                }
            }
            CheckI32(doorbells, 0, "and the BHIe doorbell itself was never written");
        }
        Check(r.rolledBack, "with BUS_MASTER cleared");
        {
            char failLine[DAGU_WIFI_PHASEC_FAIL_LINE_MAX];

            daguWifiFormatPhaseCFail(&r, failLine, sizeof(failLine));
            Check(std::strstr(failLine, "bhie_off=0x224") != nullptr, "the line names the BHIe base");
            Check(std::strstr(failLine, "bhie_addr_lo=0xa0500000") != nullptr,
                  "the table address it tried to publish");
            Check(std::strstr(failLine, "bhie_sz=0x00000090") != nullptr, "and TXVECSIZE");
            Check(std::strstr(failLine, " bhie_echo=0x") != nullptr,
                  "and, new, the echoed words when the write did not stick");
        }
    }

    /* 4. The `v75` shape itself: the doorbell is rung and the SBL never answers. The line has to carry the
     *    C1-4 half (`bhie_st`, the three words, the base) and the handover evidence (`sbl_settle`, `er`),
     *    so the next flash says whether the SBL was listening rather than only that it never replied. */
    {
        PhaseCFixture fx;
        Check(fx.init(), "bhie-stuck fixture");
        if (fx.b.dev.mem[0] == nullptr) {
            return;
        }
        CheckI32(fx.phaseB(), DAGU_WIFI_B_ERR_NONE, "Phase B completes");
        fx.b.dev.bhieNeverCompletes = true;
        const INT32 rc = fx.run();
        const DaguWifiPhaseCResult &r = fx.result;

        CheckI32(rc, DAGU_WIFI_C_ERR_BHIE, "a doorbell the SBL never answers is a BHIE failure");
        CheckU32(r.stage, DAGU_WIFI_C_STAGE_BHIE, "at stage BHIE");
        Check((r.cFail & DAGU_WIFI_C_FAIL_BHIE_STUCK) != 0u, "with BHIE_STUCK, the bit v75 earned");
        CheckU32(r.bhieStatus, 0u, "TXVECSTATUS never left RESET");
        CheckU32(r.bhieOff, DAGU_WIFI_BHIEOFF_QCA6390, "the base it polled");
        CheckU32(r.bhieAddrLo, (UINT32)r.tableDma, "and the address it published");
        CheckU32(r.ms, (DAGU_WIFI_C_SBL_SETTLE_POLLS - 1u + DAGU_WIFI_C_TICKS) * DAGU_WIFI_C_POLL_MS,
                 "after the settle window and exactly one full C1-4 budget");
        {
            char failLine[DAGU_WIFI_PHASEC_FAIL_LINE_MAX];

            daguWifiFormatPhaseCFail(&r, failLine, sizeof(failLine));
            Check(std::strstr(failLine, "bhie_st=0x00000000") != nullptr, "the status is on the line");
            Check(std::strstr(failLine, "bhie_addr_lo=0xa0500000") != nullptr,
                  "with the address the doorbell was rung for");
            Check(std::strstr(failLine, "sbl_settle=8") != nullptr,
                  "and how long EE==SBL had to stand before the handover");
            Check(std::strstr(failLine, " er=0/0") != nullptr,
                  "and that no ER0 event was posted: the SBL never announced itself");
        }
    }
}

/* ---------------------------------------------------------------------------------------------
 * Phase C, C1-2: the `v72` signature, end to end.
 *
 * The line that started this was
 *   `cfail stg=6 err=-67 bits=0x001 bhi_st=0xffffffff bhi_ec=0xef128100 bhi_seq=0x00005eed
 *    echo=0 ... mhi_st=0x00000000 mhi_ctrl=0x00000000 core=50`
 * and it left three questions open. These tests pin the answers:
 *   1. `bhi_st=0xffffffff` next to a *live* MHI_STATUS is state=ERROR, not a dead bus -- so the run
 *      must read the ERRCODE and stop, instead of polling for ten seconds and blaming the link.
 *   2. `mhi_st=0x00000000` is a real, fresh answer (the PBL is still running), which is exactly why
 *      question 1 has the answer it has.
 *   3. IMGADDR is the *device* address: 0xA0000000 below 4 GiB, whatever the arena's PA is.
 * The last block is the control: a genuinely dead block still gets recovered, so the new judgement
 * did not turn Exception A off.
 */
static VOID PhaseCBhiOnes(VOID)
{
    Section("phaseC-bhi-ones");

    /* 1. `v72` verbatim: a live chip answering state=ERROR with a full-ones status.
     *    A high arena as well, so this is also the assertion that IMGADDR is not the physical
     *    address -- the exact pair the failing run got wrong. */
    {
        PhaseCFixture fx;
        Check(fx.init(), "v72 fixture");
        if (fx.b.dev.mem[0] == nullptr) {
            return;
        }
        fx.b.dev.dmaNextPa = 0x156b00000ULL;   /* the `v72` arena: 35 bits, above 4 GiB */
        CheckI32(fx.phaseB(), DAGU_WIFI_B_ERR_NONE, "Phase B completes with a 5.4 GiB arena");
        fx.b.dev.bhiOnesReads = 0xFFFFFFFFu;   /* every BHI_STATUS read answers all-ones */
        const INT32 rc = fx.run();
        const DaguWifiPhaseCResult &r = fx.result;

        CheckI32(rc, DAGU_WIFI_C_ERR_SBL, "C1-2 reports its own failure");
        CheckU32(r.stage, DAGU_WIFI_C_STAGE_SBL, "at stage SBL");
        Check(fx.b.result.arenaPa[0] >= 0x100000000ULL, "the arena really is above 4 GiB");
        /* (3) IMGADDR: the window address, not 0x156b00000. */
        CheckU64(r.sblDma, DAGU_WIFI_IOVA_BASE, "the SBL was published at 0xA0000000");
        CheckU32(r.bhiAddrLo, (UINT32)DAGU_WIFI_IOVA_BASE, "so IMGADDR_LO holds 0xA0000000");
        CheckU32(r.bhiAddrHi, 0u, "and IMGADDR_HI is zero");
        CheckU32(r.bhiSz, DAGU_WIFI_C_SBL_BYTES, "IMGSIZE is the 512 KiB of segment 0");
        Check(r.sblDma < DAGU_WIFI_PT_VA_LIMIT_4G, "the whole address fits 32 bits");
        CheckU32(r.bhiAddrEchoLo, r.bhiAddrLo, "and the chip read it back unchanged");
        CheckU32(r.bhiSzEcho, r.bhiSz, "IMGSIZE too");
        /* (1) the judgement: ERROR, immediately, with the code. */
        Check((r.cFail & DAGU_WIFI_C_FAIL_BHI_STATE) != 0u, "BHI_STATE is the flag, not BHI_STUCK");
        Check((r.cFail & DAGU_WIFI_C_FAIL_BHI_STUCK) == 0u, "the run did not mistake it for a stall");
        Check((r.cFail & DAGU_WIFI_C_FAIL_LINK_DOWN) == 0u, "nor for a dead link");
        CheckU32(r.bhiStatus, 0xFFFFFFFFu, "the status it judged is all ones");
        CheckU32(r.bhiErrCode, 0xEF128100u, "and the ERRCODE behind it is a real answer");
        CheckU32(r.coreRefresh, 0u, "no BAR0 re-arm was spent on a chip that was answering");
        /* 40 completed 5 ms waits, decided on the 41st read: 200 ms from doorbell to verdict, against
         * the 10,000 ms the same failure used to burn (and the 50 BAR0 re-arms it burned with it). */
        CheckU32(r.bhiOnes, DAGU_WIFI_C_BHI_ONES_GRACE + 1u, "the verdict waited out the grace");
        CheckU32(r.ms, DAGU_WIFI_C_BHI_ONES_GRACE_MS, "which is 200 ms, not the old 10 s budget");
        /* (2) mhi_st is a live read, and it is what makes the call possible. */
        CheckU32(r.mhiStatus, DAGU_WIFI_MHI_STATUS_READY, "MHI_STATUS answered (live block)");
        Check(daguWifiXferBusAlive(r.mhiStatus), "which is the second opinion the verdict used");

        char failLine[DAGU_WIFI_PHASEC_FAIL_LINE_MAX];

        daguWifiFormatPhaseCFail(&r, failLine, sizeof(failLine));
        Check(std::strstr(failLine, "bhi_st=0xffffffff") != nullptr, "the line carries the status");
        Check(std::strstr(failLine, "bhi_ec=0xef128100") != nullptr, "and the error code");
        Check(std::strstr(failLine, "bhi_addr_lo=0xa0000000") != nullptr,
              "and, new, the exact address written to IMGADDR");
        Check(std::strstr(failLine, "bhi_addr_hi=0x00000000") != nullptr, "and its high half");
        Check(std::strstr(failLine, "bhi_sz=0x00080000") != nullptr, "and IMGSIZE");
        /* F5: this fixture makes every BHI_STATUS read answer all-ones, so the *readback* of the clear is
         * 0xFFFFFFFF -- which is the point of the field: it used to print a hard-wired 0 that said only
         * "we wrote 0". Here the register was already refusing to hold a clean value before the doorbell
         * was rung, and the line now says so. */
        Check(std::strstr(failLine, "bhi_raw=0xffffffff") != nullptr,
              "and what BHI_STATUS actually read back after the clear");
        Check(std::strstr(failLine, "bhi_ones=41") != nullptr, "and how many polls read all-ones");
        Check(std::strstr(failLine, "bits=0x002") != nullptr, "with BHI_STATE in the bit field");
        Check(std::strlen(failLine) < DAGU_WIFI_PHASEC_FAIL_LINE_MAX, "and it fits its buffer");
        /* And with room to spare: the buffer was raised to 768 when the F3/F6 fields went in, so a line
         * that only just fits would mean the next field added silently truncates the last one. (The
         * worst-case measurement itself lives in PhaseCHandoverFixes(), which formats a fully populated
         * ROM-stage record into a 4 KiB buffer.) */
        Check(std::strlen(failLine) + 48u < DAGU_WIFI_PHASEC_FAIL_LINE_MAX,
              "with headroom for the next field");
        /* The endpoint must not be left able to master after a failed handover. */
        CheckU32(fx.b.dev.command & DAGU_WIFI_DBI_COMMAND_BUS_MASTER, 0u, "BUS_MASTER was released");
    }

    /* 2. The control: a block that answers *nothing* still gets Exception A. Both BHI_STATUS and
     *    MHI_STATUS answer all-ones for 41 polls, then the chip comes back and the SBL loads. */
    {
        PhaseCFixture fx;
        Check(fx.init(), "dead-block fixture");
        if (fx.b.dev.mem[0] == nullptr) {
            return;
        }
        CheckI32(fx.phaseB(), DAGU_WIFI_B_ERR_NONE, "Phase B completes");
        fx.b.dev.deadAfterDoorbell = 41u;
        const INT32 rc = fx.run();
        const DaguWifiPhaseCResult &r = fx.result;

        CheckI32(rc, DAGU_WIFI_C_ERR_NONE, "a core reset during the SBL load is survivable");
        Check(r.coreRefresh >= 1u, "because the run re-armed BAR0/COMMAND");
        CheckU32(r.execEnv, DAGU_WIFI_BHI_EE_AMSS, "and reached mission mode afterwards");
        CheckU32(r.cFail, DAGU_WIFI_C_FAIL_NONE, "with no failure flagged");
        Check(r.bhiOnes >= 1u, "the all-ones polls were counted");
        CheckU32(fx.b.dev.cfgBar0, 0x61000004u, "BAR0 was reprogrammed to the same address");
    }
}

static VOID PhaseCRollbacks(VOID)
{
    Section("phaseC-rollback");

    /* 1. A Phase B that did not finish: refuse before any register is touched. */
    {
        PhaseCFixture fx;
        Check(fx.init(), "gate fixture");
        if (fx.b.dev.mem[0] == nullptr) {
            return;
        }
        /* Deliberately do NOT run Phase B. */
        const UINT32 mapsBefore = countKind(fx.b.dev, kEvMap);
        const INT32 rc = fx.run();

        CheckI32(rc, DAGU_WIFI_C_ERR_GATE, "no Phase B means no C-1");
        CheckU32(fx.result.stage, DAGU_WIFI_C_STAGE_GATE, "and the record says it stopped at the gate");
        CheckU32(countKind(fx.b.dev, kEvMap), mapsBefore, "nothing was even mapped");
        CheckU32(countKind(fx.b.dev, kEvWrite), 0u, "and no register was written");
        CheckU32(fx.result.cmdAfter, 0u, "BUS_MASTER was never considered");
    }

    /* 2. No firmware compiled in: refuse, still without touching the endpoint. */
    {
        PhaseCFixture fx;
        Check(fx.init(), "no-firmware fixture");
        if (fx.b.dev.mem[0] == nullptr) {
            return;
        }
        CheckI32(fx.phaseB(), DAGU_WIFI_B_ERR_NONE, "Phase B completes");
        fx.fw.amss = nullptr;
        fx.fw.amssBytes = 0u;
        const INT32 rc = fx.run();

        CheckI32(rc, DAGU_WIFI_C_ERR_FIRMWARE, "an empty firmware set is refused");
        CheckU32(fx.result.stage, DAGU_WIFI_C_STAGE_GATE, "at the gate");
        Check(!fx.result.firmwareOk, "and the record says the firmware was missing");
        CheckU32(fx.b.dev.command & DAGU_WIFI_DBI_COMMAND_BUS_MASTER, 0u, "BUS_MASTER still clear");
    }

    /* 3. A chip that does not answer its window: C1-0 fails, and BUS_MASTER is never set. */
    {
        PhaseCFixture fx;
        Check(fx.init(), "dead-chip fixture");
        if (fx.b.dev.mem[0] == nullptr) {
            return;
        }
        CheckI32(fx.phaseB(), DAGU_WIFI_B_ERR_NONE, "Phase B completes");
        fx.b.dev.chipDead = true;
        const INT32 rc = fx.run();

        CheckI32(rc, DAGU_WIFI_C_ERR_ROM, "a dead chip fails C1-0");
        CheckU32(fx.result.stage, DAGU_WIFI_C_STAGE_ROM, "the stage is the chip power-up");
        CheckU32(fx.result.romCtl, 0xFFFFFFFFu, "and the readback is all ones");
        CheckU32(fx.b.dev.command & DAGU_WIFI_DBI_COMMAND_BUS_MASTER, 0u,
                 "the endpoint was never allowed to master");
        Check(!fx.result.rolledBack, "and there was nothing to roll back");
    }

    /* 4. A stuck MHICTRL.RESET: the chip did not accept its own reset. `v70` died here with
     *    `bits=0x020 rom_step=8 rom_ms=55` because C1-0 called a bit that had not cleared yet
     *    SYSERR after 20 ms. Neither half of that was right:
     *      - the reference writes the bit and sleeps 10 ms *without looking* at it
     *        (J716fWcnProbe.cpp:1710-1711), so a bit still set right after the pulse is not a
     *        verdict. C1-0 has to record it and go on to the SBL;
     *      - the step that genuinely needs it clear is the READY wait, because the reference's
     *        WaitReady requires READY *and* no RESET (J716fMhiBoot.c:139-141), and that wait has a
     *        10 s budget of its own.
     *    So the failure has to surface at C1-3 as MHI_READY, after the whole per-wait budget and with
     *    the SBL transfer itself complete: that is the difference between "the transport is broken"
     *    and "the MHI never came out of reset". */
    {
        PhaseCFixture fx;
        Check(fx.init(), "stuck-reset fixture");
        if (fx.b.dev.mem[0] == nullptr) {
            return;
        }
        CheckI32(fx.phaseB(), DAGU_WIFI_B_ERR_NONE, "Phase B completes");
        fx.b.dev.mhiCtrlStuckReset = true;
        const INT32 rc = fx.run();
        const DaguWifiPhaseCResult &r = fx.result;

        CheckI32(rc, DAGU_WIFI_C_ERR_CTX, "a reset that never clears fails at the READY wait");
        CheckU32(r.stage, DAGU_WIFI_C_STAGE_CTX, "stage CTX is where it is finally judged");
        Check((r.cFail & DAGU_WIFI_C_FAIL_SYSERR) == 0u, "and not as SYSERR: nothing answered all ones");
        Check((r.cFail & DAGU_WIFI_C_FAIL_MHI_READY) != 0u,
              "the bit is MHI_READY: MHI never came out of reset");
        CheckU32(r.romStep, 8u, "C1-0 reached its last step and recorded it");
        CheckU32(r.mhiCtrlReset, DAGU_WIFI_MHI_CTRL_RESET, "with the bit it saw, verbatim");
        CheckU32(r.bhiStatus, 0x80000000u | DAGU_WIFI_C_SEQ_FIRST,
                 "the SBL transfer itself completed: the transport is not the fault");
        CheckU32(r.ms, DAGU_WIFI_C_TICKS * DAGU_WIFI_C_POLL_MS,
                 "after the reference's whole per-wait budget, not 20 ms");
        Check(r.rolledBack, "BUS_MASTER was cleared on the way out");
        CheckU32(fx.b.dev.command & DAGU_WIFI_DBI_COMMAND_BUS_MASTER, 0u,
                 "and the device agrees it is off");
    }

    /* 4b. 0x38 answers all ones while 0x310C echoed: the register file itself is not there. That is
     *     what FAIL_SYSERR's "0xFF state" means, and it must fail without waiting out a budget. */
    {
        PhaseCFixture fx;
        Check(fx.init(), "dead-mhictrl fixture");
        if (fx.b.dev.mem[0] == nullptr) {
            return;
        }
        CheckI32(fx.phaseB(), DAGU_WIFI_B_ERR_NONE, "Phase B completes");
        fx.b.dev.mhiCtrlDead = true;
        const INT32 rc = fx.run();
        const DaguWifiPhaseCResult &r = fx.result;

        CheckI32(rc, DAGU_WIFI_C_ERR_ROM, "an all-ones MHICTRL fails C1-0");
        CheckU32(r.stage, DAGU_WIFI_C_STAGE_ROM, "stage ROM");
        Check((r.cFail & DAGU_WIFI_C_FAIL_SYSERR) != 0u, "with the SYSERR bit");
        Check((r.cFail & DAGU_WIFI_C_FAIL_WINDOW) == 0u,
              "and not WINDOW: the aperture was selected and echoed");
        CheckU32(r.romStep, 8u, "step 8");
        CheckU32(r.romOff, DAGU_WIFI_MHI_CTRL, "against MHICTRL");
        CheckU32(r.romData, 0xFFFFFFFFu, "and rom_data now names the answer it judged");
        CheckU32(r.ms, 0u, "the all-ones verdict costs no poll tick");
        CheckU32(fx.b.dev.command & DAGU_WIFI_DBI_COMMAND_BUS_MASTER, 0u, "BUS_MASTER still clear");
    }

    /* 5. BHI reporting ERROR: the PBL refused the image. BUS_MASTER must come back off. */
    {
        PhaseCFixture fx;
        Check(fx.init(), "bhi-error fixture");
        if (fx.b.dev.mem[0] == nullptr) {
            return;
        }
        CheckI32(fx.phaseB(), DAGU_WIFI_B_ERR_NONE, "Phase B completes");
        fx.b.dev.sblError = true;
        const INT32 rc = fx.run();

        CheckI32(rc, DAGU_WIFI_C_ERR_SBL, "a BHI error stops at C1-2");
        CheckU32(fx.result.stage, DAGU_WIFI_C_STAGE_SBL, "stage SBL");
        Check((fx.result.cFail & DAGU_WIFI_C_FAIL_BHI_STATE) != 0u, "with the BHI_STATE bit");
        CheckU32(fx.result.bhiErrCode, 0x11u, "and the endpoint's error code");
        CheckU32(fx.result.cmdAfter & DAGU_WIFI_DBI_COMMAND_BUS_MASTER,
                 DAGU_WIFI_DBI_COMMAND_BUS_MASTER, "BUS_MASTER was set for the transfer");
        Check(fx.result.rolledBack, "and the rollback cleared it");
        CheckU32(fx.result.rollbackCmd & DAGU_WIFI_DBI_COMMAND_BUS_MASTER, 0u,
                 "the readback proves it");
        CheckU32(fx.b.dev.command & DAGU_WIFI_DBI_COMMAND_BUS_MASTER, 0u,
                 "as does the device's own register");
        CheckU32(fx.b.dev.command & DAGU_WIFI_DBI_COMMAND_MEM_SPACE,
                 DAGU_WIFI_DBI_COMMAND_MEM_SPACE, "MEM_SPACE is left alone");
    }

    /* 6. BHI never completes: the link is the suspect, and the bit says which. */
    {
        PhaseCFixture fx;
        Check(fx.init(), "bhi-stuck fixture");
        if (fx.b.dev.mem[0] == nullptr) {
            return;
        }
        CheckI32(fx.phaseB(), DAGU_WIFI_B_ERR_NONE, "Phase B completes");
        fx.b.dev.sblNeverCompletes = true;
        const INT32 rc = fx.run();

        CheckI32(rc, DAGU_WIFI_C_ERR_SBL, "an SBL that never completes times out");
        Check((fx.result.cFail & DAGU_WIFI_C_FAIL_BHI_STUCK) != 0u, "and the bit says 'stuck'");
        Check(fx.result.rolledBack, "with BUS_MASTER cleared");
        CheckU32(fx.result.sblWord0, 0x464C457Fu,
                 "and D1 says the image was staged before the doorbell it ignored");
    }

    /* 6b. D4: the SMMU fault the endpoint raises *after* C1-1 sampled it must still reach the record.
     *     The fixture latches TF + FAR into the routed bank, and a GFSR bit, at the moment the SBL
     *     doorbell is rung -- strictly after the pre-arm read C1-1 owns -- and then hangs the transfer
     *     so the run exits through fail(). A record that only carried C1-1's sample printed
     *     `gfsr=0 cfsr=0x00000000 far=0x00000000` for a chip whose first fetch faulted, which is the
     *     observability hole that made `cstg=6 cerr=-67` unreadable. The fault stays *evidence*: the
     *     verdict is still BHI_STUCK, because a PBL that never answers and one that faulted are the
     *     same handover failing at the same step. */
    {
        PhaseCFixture fx;
        Check(fx.init(), "post-doorbell-fault fixture");
        if (fx.b.dev.mem[0] == nullptr) {
            return;
        }
        CheckI32(fx.phaseB(), DAGU_WIFI_B_ERR_NONE, "Phase B completes");
        fx.b.dev.sblNeverCompletes = true;
        fx.b.dev.doorbellFault = DAGU_WIFI_SMMU_CB_FSR_TF;
        fx.b.dev.doorbellFar = (UINT32)(DAGU_WIFI_IOVA_BASE + 0x40u);
        fx.b.dev.doorbellGfsr = 0x00000001u;
        const INT32 rc = fx.run();
        const DaguWifiPhaseCResult &r = fx.result;

        CheckI32(rc, DAGU_WIFI_C_ERR_SBL, "the handover still fails as a stuck transfer");
        Check((r.cFail & DAGU_WIFI_C_FAIL_BHI_STUCK) != 0u, "with the bit it earned, not a new one");
        CheckU32(r.cbFsrStale, 0u, "C1-1's pre-arm sample was clean");
        CheckU32(r.cbFsr, DAGU_WIFI_SMMU_CB_FSR_TF, "D4: and the failure-time FSR carries the fault");
        CheckU32(r.cbFar, (UINT32)(DAGU_WIFI_IOVA_BASE + 0x40u), "D4: with the address it faulted on");
        CheckU32(r.gfsr, 0x00000001u, "D4: and the global status the walker set");
        CheckU32(r.sblWord0, 0x464C457Fu, "and the image really was staged (ELF magic)");

        char failLine[DAGU_WIFI_PHASEC_FAIL_LINE_MAX];

        daguWifiFormatPhaseCFail(&r, failLine, sizeof(failLine));
        Check(std::strstr(failLine, "gfsr=0x00000001") != nullptr, "the cfail line carries it");
        Check(std::strstr(failLine, "sbl0=0x464c457f") != nullptr, "and the staging proof");
    }

    /* 7. MHI never becomes READY: C1-3 stops before any context is written. */
    {
        PhaseCFixture fx;
        Check(fx.init(), "never-ready fixture");
        if (fx.b.dev.mem[0] == nullptr) {
            return;
        }
        CheckI32(fx.phaseB(), DAGU_WIFI_B_ERR_NONE, "Phase B completes");
        fx.b.dev.neverReady = true;
        const INT32 rc = fx.run();

        CheckI32(rc, DAGU_WIFI_C_ERR_CTX, "no READY means no contexts");
        CheckU32(fx.result.stage, DAGU_WIFI_C_STAGE_CTX, "stage CTX");
        Check((fx.result.cFail & DAGU_WIFI_C_FAIL_MHI_READY) != 0u, "with the MHI_READY bit");
        Check(fx.result.rolledBack, "and BUS_MASTER cleared");
        CheckU32(fx.result.erdb, 0u, "no doorbell was ever read");
    }

    /* 8. EE never says SBL: the SBL did not take over, so the BHIe doorbell is never written. */
    {
        PhaseCFixture fx;
        Check(fx.init(), "ee-never-sbl fixture");
        if (fx.b.dev.mem[0] == nullptr) {
            return;
        }
        CheckI32(fx.phaseB(), DAGU_WIFI_B_ERR_NONE, "Phase B completes");
        fx.b.dev.eeNeverSbl = true;
        const INT32 rc = fx.run();

        CheckI32(rc, DAGU_WIFI_C_ERR_CTX, "EE stuck below SBL stops C1-3");
        Check((fx.result.cFail & DAGU_WIFI_C_FAIL_EE_SBL) != 0u, "with the EE_SBL bit");
        Check(countKind(fx.b.dev, kEvWrite) > 0u, "registers were written");
        /* No BHIe doorbell: the whole point of the EE check. */
        INT32 bhieDoorbells = 0;
        for (UINT32 i = 0u; i < fx.b.dev.eventCount; i++) {
            const Event &e = fx.b.dev.events[i];
            if ((e.kind == kEvWrite) && (e.window == DAGU_WIFI_WIN_BAR0) &&
                (e.offset == fx.b.dev.mhiBhie + DAGU_WIFI_BHIE_TXVECDB) && (e.value != 0u)) {
                bhieDoorbells++;
            }
        }
        CheckU32((UINT32)bhieDoorbells, 0u, "and the BHIe doorbell was never written");
        Check(fx.result.rolledBack, "with BUS_MASTER cleared");
    }

    /* 9. BHIe reporting ERROR. */
    {
        PhaseCFixture fx;
        Check(fx.init(), "bhie-error fixture");
        if (fx.b.dev.mem[0] == nullptr) {
            return;
        }
        CheckI32(fx.phaseB(), DAGU_WIFI_B_ERR_NONE, "Phase B completes");
        fx.b.dev.bhieError = true;
        const INT32 rc = fx.run();

        CheckI32(rc, DAGU_WIFI_C_ERR_BHIE, "a BHIe error stops at C1-4");
        CheckU32(fx.result.stage, DAGU_WIFI_C_STAGE_BHIE, "stage BHIE");
        Check((fx.result.cFail & DAGU_WIFI_C_FAIL_BHIE_STATE) != 0u, "with the BHIE_STATE bit");
        Check(fx.result.rolledBack, "with BUS_MASTER cleared");
    }

    /* 10. The transfer completes but EE never reaches AMSS: the image ran, the firmware did not. */
    {
        PhaseCFixture fx;
        Check(fx.init(), "ee-never-amss fixture");
        if (fx.b.dev.mem[0] == nullptr) {
            return;
        }
        CheckI32(fx.phaseB(), DAGU_WIFI_B_ERR_NONE, "Phase B completes");
        fx.b.dev.eeNeverAmss = true;
        const INT32 rc = fx.run();

        CheckI32(rc, DAGU_WIFI_C_ERR_MISSION, "never reaching AMSS is a mission-mode timeout");
        CheckU32(fx.result.stage, DAGU_WIFI_C_STAGE_MISSION, "stage MISSION");
        Check((fx.result.cFail & DAGU_WIFI_C_FAIL_EE_AMSS) != 0u, "with the EE_AMSS bit");
        Check(fx.result.bhieSeqEchoed, "the transfer itself completed");
        Check(fx.result.rolledBack, "and BUS_MASTER was cleared");
    }

    /* 11. The route this run re-reads is not the one Phase B built (a cleared SMR). */
    {
        PhaseCFixture fx;
        Check(fx.init(), "route fixture");
        if (fx.b.dev.mem[0] == nullptr) {
            return;
        }
        CheckI32(fx.phaseB(), DAGU_WIFI_B_ERR_NONE, "Phase B completes");
        const UINT32 slot = fx.b.result.smrSlot;

        fakeMemWrite(&fx.b.dev, DAGU_WIFI_WIN_SMMU, DAGU_WIFI_SMMU_SMR_BASE + 4u * slot, 0u);
        const INT32 rc = fx.run();

        CheckI32(rc, DAGU_WIFI_C_ERR_MASTER, "an SMR that no longer matches stops C1-1");
        CheckU32(fx.result.stage, DAGU_WIFI_C_STAGE_MASTER, "stage MASTER");
        Check(!fx.result.routeIntact, "and the record says the route did not hold");
        CheckU32(fx.result.cmdAfter, 0u, "the command register was never written");
        CheckU32(fx.b.dev.command & DAGU_WIFI_DBI_COMMAND_BUS_MASTER, 0u, "BUS_MASTER still clear");
    }

    /* 12. The command write does not stick: BUS_MASTER never took, so there is nothing to roll back
     *     -- but the run must say which register refused. */
    {
        PhaseCFixture fx;
        Check(fx.init(), "cmd-sticky fixture");
        if (fx.b.dev.mem[0] == nullptr) {
            return;
        }
        CheckI32(fx.phaseB(), DAGU_WIFI_B_ERR_NONE, "Phase B completes");
        fx.b.dev.cmdSticky = true;
        const INT32 rc = fx.run();

        CheckI32(rc, DAGU_WIFI_C_ERR_MASTER, "a command write that does not stick fails C1-1");
        Check((fx.result.cFail & DAGU_WIFI_C_FAIL_CMD_ECHO) != 0u, "with the CMD_ECHO bit");
        CheckU32(fx.result.cmdAfter & DAGU_WIFI_DBI_COMMAND_BUS_MASTER, 0u,
                 "the readback has no BUS_MASTER");
        CheckU32(fx.result.stage, DAGU_WIFI_C_STAGE_MASTER, "stage MASTER");
    }

    /* 12b. Exception A: the endpoint resets its own PCIe core mid-transfer (F14). The run must
     *      re-arm the BAR and the command register and keep going, and say that it did. */
    {
        PhaseCFixture fx;
        Check(fx.init(), "core-reset fixture");
        if (fx.b.dev.mem[0] == nullptr) {
            return;
        }
        CheckI32(fx.phaseB(), DAGU_WIFI_B_ERR_NONE, "Phase B completes");
        /* 41 full-ones READY polls: one more than the 40-tick recovery threshold. */
        fx.b.dev.statusDeadReads = 41u;
        const INT32 rc = fx.run();

        CheckI32(rc, DAGU_WIFI_C_ERR_NONE, "the run survives its own core reset");
        Check(fx.result.coreRefresh >= 1u, "and re-armed the endpoint at least once");
        CheckU32(fx.result.execEnv, DAGU_WIFI_BHI_EE_AMSS, "reaching mission mode afterwards");
        CheckU32(fx.b.dev.cfgBar0, 0x61000004u, "with BAR0 reprogrammed to the same address");
        CheckU32(fx.b.dev.command & DAGU_WIFI_DBI_COMMAND_BUS_MASTER,
                 DAGU_WIFI_DBI_COMMAND_BUS_MASTER, "and BUS_MASTER restored");
    }

    /* 13. An FSR record that predates this phase. `v71` read CB72.FSR = 0x400 at C1-1 with sGFSR=0,
     *     BUS_MASTER still clear and not one DMA issued: PTWF (bit 10), a walk-fault *qualifier*, with
     *     TF/AFF/PF/EF/ASF/UUT all zero. FSR is a W1C latch that keeps whatever the pre-OS world left
     *     in it, so C1-1 has to (a) record it, (b) clear the fault mask, (c) arm -- and never judge
     *     "the word is non-zero". Judging that is what turned `v71` into `cstg=5 cerr=-66
     *     cfail=0x800` on a chip that had never written a byte. */
    {
        PhaseCFixture fx;
        Check(fx.init(), "stale-record fixture");
        if (fx.b.dev.mem[0] == nullptr) {
            return;
        }
        CheckI32(fx.phaseB(), DAGU_WIFI_B_ERR_NONE, "Phase B completes");
        const UINT32 cb = fx.b.result.cbBaseOff + fx.b.result.bank * DAGU_WIFI_PT_PAGE_BYTES;

        /* The mask itself, first: it is the whole fix, and it is one constant. */
        CheckU32(0x00000400u & DAGU_WIFI_SMMU_CB_FSR_FAULT, 0u, "PTWF(0x400) is not a fault bit");
        CheckU32(0x00000800u & DAGU_WIFI_SMMU_CB_FSR_FAULT, 0u, "nor is AFR(0x800)");
        CheckU32(0x00000002u & DAGU_WIFI_SMMU_CB_FSR_FAULT, 0x00000002u, "TF(0x2) is");
        CheckU32(0x00000008u & DAGU_WIFI_SMMU_CB_FSR_FAULT, 0x00000008u, "as is PF(0x8)");
        CheckU32(0x80000000u & DAGU_WIFI_SMMU_CB_FSR_FAULT, 0x80000000u, "and MULTI");

        fakeMemWrite(&fx.b.dev, DAGU_WIFI_WIN_SMMU, cb + DAGU_WIFI_SMMU_CB_FSR, 0x00000400u);
        const INT32 rc = fx.run();
        const DaguWifiPhaseCResult &r = fx.result;

        CheckI32(rc, DAGU_WIFI_C_ERR_NONE, "a non-fault record does not refuse BUS_MASTER");
        CheckU32(r.stage, DAGU_WIFI_C_STAGE_DONE, "the phase ran to the end");
        CheckU32(r.cbFsrStale, 0x00000400u, "and the residue it cleared is in the record");
        CheckU32(r.cbFsr & DAGU_WIFI_SMMU_CB_FSR_FAULT, 0u, "with no fault bit after the arming");
        CheckU32(r.cmdAfter, DAGU_WIFI_DBI_COMMAND_MEM_SPACE | DAGU_WIFI_DBI_COMMAND_BUS_MASTER,
                 "BUS_MASTER went on");
        Check(!r.rolledBack, "and nothing was rolled back");
        Check((r.cFail & DAGU_WIFI_C_FAIL_CTX_FAULT) == 0u, "no CTX_FAULT was flagged");
    }

    /* 13b. The other side of the same rule: a fault the *arming* itself causes is caught. The fake
     *      latches TF into the routed bank on the BUS_MASTER write, i.e. after C1-1's clear and
     *      before its readback -- the one moment a real mapping hole becomes visible. */
    {
        PhaseCFixture fx;
        Check(fx.init(), "arming-fault fixture");
        if (fx.b.dev.mem[0] == nullptr) {
            return;
        }
        CheckI32(fx.phaseB(), DAGU_WIFI_B_ERR_NONE, "Phase B completes");
        fx.b.dev.busMasterFault = 0x00000002u;   /* TF */
        const INT32 rc = fx.run();
        const DaguWifiPhaseCResult &r = fx.result;

        CheckI32(rc, DAGU_WIFI_C_ERR_MASTER, "a real translation fault refuses BUS_MASTER");
        Check((r.cFail & DAGU_WIFI_C_FAIL_CTX_FAULT) != 0u, "with the CTX_FAULT bit");
        CheckU32(r.cbFsrStale, 0u, "the pre-arm residue was clean");
        CheckU32(r.cbFsr, 0x00000002u, "and the readback is the fault, verbatim");
        CheckU32(r.rolledBack, 1u, "and BUS_MASTER was cleared again");
    }

    /* 14. Exception A at the BHIe handover: the endpoint resets its own PCIe core while the AMSS
     *     image is being handed over (F14 names this transition). The reference re-arms BAR0 and the
     *     command register from inside its whole boot loop (J716fWcnProbe.cpp:1966-1974); this suite
     *     used to have no case for it outside the READY wait, so a `bhie_st=0xffffffff` timeout was
     *     the only possible answer. The run has to survive it and record that it did. */
    {
        PhaseCFixture fx;
        Check(fx.init(), "bhie-core-reset fixture");
        if (fx.b.dev.mem[0] == nullptr) {
            return;
        }
        CheckI32(fx.phaseB(), DAGU_WIFI_B_ERR_NONE, "Phase B completes");
        fx.b.dev.bhieDeadReads = 41u;   /* 41 full-ones polls: past the 40-tick recovery cadence */
        const INT32 rc = fx.run();
        const DaguWifiPhaseCResult &r = fx.result;

        CheckI32(rc, DAGU_WIFI_C_ERR_NONE, "the BHIe handover survives a core reset mid-transfer");
        Check(r.coreRefresh >= 1u, "and re-armed the endpoint");
        Check((r.cFail & DAGU_WIFI_C_FAIL_BHIE_STUCK) == 0u, "not as BHIE_STUCK");
        Check((r.cFail & DAGU_WIFI_C_FAIL_LINK_DOWN) == 0u, "and not as LINK_DOWN");
        CheckU32(r.execEnv, DAGU_WIFI_BHI_EE_AMSS, "reaching mission mode afterwards");
        CheckU32(fx.b.dev.cfgBar0, 0x61000004u, "with BAR0 reprogrammed to the same address");
        CheckU32(fx.b.dev.command & DAGU_WIFI_DBI_COMMAND_BUS_MASTER,
                 DAGU_WIFI_DBI_COMMAND_BUS_MASTER, "and BUS_MASTER restored");
    }

    /* 14b. The endpoint is already in mission mode *before C1-2 hands over*. The reference treats
     *      `ee == AMSS || ee == WFW` while waiting for SBL as the *end* of the boot
     *      (J716fMhiBoot.c:132-135), not as a failure: the firmware is running, which is what C-1 is
     *      for. Since F4 that is judged before the SBL doorbell, so neither doorbell may be written --
     *      handing a running firmware a second image is the one destructive thing this phase could do --
     *      C1-3/C1-4 are skipped, and C1-5 confirms the state. */
    {
        PhaseCFixture fx;
        Check(fx.init(), "already-mission fixture");
        if (fx.b.dev.mem[0] == nullptr) {
            return;
        }
        CheckI32(fx.phaseB(), DAGU_WIFI_B_ERR_NONE, "Phase B completes");
        fx.b.dev.bhiExecEnv = DAGU_WIFI_BHI_EE_WFW;
        const INT32 rc = fx.run();
        const DaguWifiPhaseCResult &r = fx.result;

        CheckI32(rc, DAGU_WIFI_C_ERR_NONE, "mission mode already reached is a success, not EE_SBL");
        CheckU32(r.stage, DAGU_WIFI_C_STAGE_DONE, "all the way to DONE");
        CheckU32(r.execEnv, DAGU_WIFI_BHI_EE_WFW, "and the record says which mission state it found");
        CheckU32(r.bhieSeq, 0u, "the BHIe sequence was never minted");
        {
            INT32 doorbells = 0;
            for (UINT32 i = 0u; i < fx.b.dev.eventCount; i++) {
                const Event &e = fx.b.dev.events[i];
                if ((e.kind == kEvWrite) && (e.window == DAGU_WIFI_WIN_BAR0) &&
                    ((e.offset == fx.b.dev.mhiBhi + DAGU_WIFI_BHI_IMGTXDB) ||
                     ((e.offset == fx.b.dev.mhiBhie + DAGU_WIFI_BHIE_TXVECDB) && (e.value != 0u)))) {
                    doorbells++;
                }
            }
            CheckU32((UINT32)doorbells, 0u, "and neither doorbell was rung");
        }
        CheckU32(r.sblEeBefore, DAGU_WIFI_BHI_EE_WFW,
                 "F4 recorded the EE it found before the doorbell");
    }

    /* 15. A failure line must carry live numbers, not zero-initialised defaults. `v70` printed
     *     `mhi_st=0x00000000 ee=0` from a record that had never read either register -- the same
     *     defect as omitting them. fail() samples all three at the moment it runs. */
    {
        PhaseCFixture fx;
        Check(fx.init(), "live-sample fixture");
        if (fx.b.dev.mem[0] == nullptr) {
            return;
        }
        CheckI32(fx.phaseB(), DAGU_WIFI_B_ERR_NONE, "Phase B completes");
        /* A value no default could produce, and with SYSERR (bit 2) and MHISTATE 0xFF deliberately
         * clear: this case is about the handover being refused, not about the arm-time SYS_ERR gate
         * (which has its own two cases below). */
        fx.b.dev.mhiStatus = 0x00001230u;
        /* EE says SBL before the doorbell, so since F4 the handover is refused rather than written into
         * a running SBL -- and the failure line still has to carry live device numbers instead of the
         * record's zero-initialised defaults. */
        fx.b.dev.bhiExecEnv = 1u;
        const INT32 rc = fx.run();
        const DaguWifiPhaseCResult &r = fx.result;

        CheckI32(rc, DAGU_WIFI_C_ERR_SBL, "the handover was refused, as the chip's EE said it would be");
        CheckU32(r.mhiStatus, 0x00001230u, "the line's mhi_st is the device's answer, not a default");
        CheckU32(r.execEnv, 1u, "and ee is the chip's, not a default");
    }

    /* 16. `mhi_st=0x0000ff04` at C1-2. That value is MHISTATE=0xFF (SYS_ERR), SYSERR=1 and READY=0:
     *     the block is still executing C1-0's MHICTRL.RESET=0x2, which is what `v71` recorded twenty
     *     milliseconds after writing it. The reference does not arm BHI in that state -- it writes
     *     MHICTRL.RESET and holds the handover until the bit self-clears (J716fMhiBoot.c:70-77,
     *     100-104) -- because a doorbell written into SYS_ERR is never answered. A chip that leaves
     *     SYS_ERR on its own must therefore be *waited out*, not judged. */
    {
        PhaseCFixture fx;
        Check(fx.init(), "syserr-recovers fixture");
        if (fx.b.dev.mem[0] == nullptr) {
            return;
        }
        CheckI32(fx.phaseB(), DAGU_WIFI_B_ERR_NONE, "Phase B completes");
        fx.b.dev.mhiSysErrReads = 6u;   /* 0xFF04 for six polls, then a healthy block */
        const INT32 rc = fx.run();
        const DaguWifiPhaseCResult &r = fx.result;

        CheckI32(rc, DAGU_WIFI_C_ERR_NONE, "the phase waits the chip out of SYS_ERR and finishes");
        CheckU32(r.stage, DAGU_WIFI_C_STAGE_DONE, "all the way to DONE");
        Check(r.ms > 0u, "the wait is visible in ms (5 ms per poll tick)");
        CheckU32(r.sblSeq, DAGU_WIFI_C_SEQ_FIRST, "the SBL was armed afterwards");
        CheckU32(r.bhiStatus, 0x80000000u | DAGU_WIFI_C_SEQ_FIRST, "and completed");
    }

    /* 17. A block that never leaves SYS_ERR. The doorbell must not be written at all: the failure is
     *     "the MHI never came up", reported as SYSERR at C1-2, and not a BHI timeout three steps
     *     later that blames the transport. */
    {
        PhaseCFixture fx;
        Check(fx.init(), "syserr-stuck fixture");
        if (fx.b.dev.mem[0] == nullptr) {
            return;
        }
        CheckI32(fx.phaseB(), DAGU_WIFI_B_ERR_NONE, "Phase B completes");
        fx.b.dev.mhiSysErrReads = 0xFFFFFFFFu;   /* more than the whole poll budget: forever */
        const INT32 rc = fx.run();
        const DaguWifiPhaseCResult &r = fx.result;

        CheckI32(rc, DAGU_WIFI_C_ERR_SBL, "SYS_ERR that never clears fails C1-2");
        CheckU32(r.stage, DAGU_WIFI_C_STAGE_SBL, "stage SBL");
        Check((r.cFail & DAGU_WIFI_C_FAIL_SYSERR) != 0u, "with the SYSERR bit");
        Check((r.cFail & DAGU_WIFI_C_FAIL_BHI_STUCK) == 0u, "and not as BHI_STUCK");
        CheckU32(r.mhiStatus, 0x0000FF04u, "the line says which state it was stuck in");
        CheckU32(r.ms, DAGU_WIFI_C_TICKS * DAGU_WIFI_C_POLL_MS,
                 "after the per-wait budget, not a single poll");
        Check(r.rolledBack, "BUS_MASTER was cleared on the way out");
        {
            INT32 doorbells = 0;
            for (UINT32 i = 0u; i < fx.b.dev.eventCount; i++) {
                const Event &e = fx.b.dev.events[i];
                if ((e.kind == kEvWrite) && (e.window == DAGU_WIFI_WIN_BAR0) &&
                    (e.offset == fx.b.dev.mhiBhi + DAGU_WIFI_BHI_IMGTXDB)) {
                    doorbells++;
                }
            }
            CheckU32((UINT32)doorbells, 0u, "and no BHI doorbell was ever written");
        }
    }
}

/* C1-0's failure evidence, both shapes. `v69` produced `cstg=4 cerr=-65 rom=0xffffffff ms=0`, and
 * that line is ambiguous in the worst possible way: it does not say *which* of the nine steps ran,
 * whether the window select landed, or where the access went. These two cases pin the difference:
 *
 *   A. the window select never lands  -> bits has FAIL_WINDOW, rom_sel != rom_echo, rom_data all ones
 *      (this is the layer a *mapping* bug fails in: BAR0 mapped four bytes high)
 *   B. the chip refuses its own reset -> bits is empty, rom_sel == rom_echo, rom is not 0x111
 *      (this is a real endpoint fault)
 *
 * Case B also pins that the line prints at all: with no cFail bit set, the formatter used to print
 * nothing, which is exactly how `cfail=0x000` left the `v69` ROM failure unexplained. */
static VOID PhaseCDiagnostics(VOID)
{
    Section("phaseC-c1-0-evidence");
    char failLine[DAGU_WIFI_PHASEC_FAIL_LINE_MAX];

    /* A. The window register drops the write, so the aperture is never selected. This is what a BAR0
     *    mapped at the raw config dword looks like to the chip: the select goes to 0x3110. */
    {
        PhaseCFixture fx;

        Check(fx.init(), "window-select-dropped fixture");
        if (fx.b.dev.mem[0] == nullptr) {
            return;
        }
        CheckI32(fx.phaseB(), DAGU_WIFI_B_ERR_NONE, "Phase B completes");
        fx.b.dev.windowSelSticky = false;
        const INT32 rc = fx.run();
        const DaguWifiPhaseCResult &r = fx.result;

        CheckI32(rc, DAGU_WIFI_C_ERR_ROM, "a select that never lands fails C1-0");
        CheckU32(r.stage, DAGU_WIFI_C_STAGE_ROM, "stage ROM");
        Check((r.cFail & DAGU_WIFI_C_FAIL_WINDOW) != 0u, "with the WINDOW bit");
        CheckU32(r.romCtl, 0xFFFFFFFFu, "the readback is all ones");
        CheckU32(r.romStep, 0u, "it gave up in step 0 (the SOC reset control)");
        CheckU32(r.romOff, DAGU_WIFI_QCA_REG_PCIE_SOC_RESET, "against the chip offset the design names");
        CheckU32(r.romWin, 0x3Cu, "window 60");
        CheckU32(r.romAperture, 0x881B0u, "reached at BAR0 + 0x80000 + (off & 0x7FFFF)");
        CheckU32(r.romSel, 0x4000003Cu, "0x310C was written 0x40000000 | 0x3C");
        CheckU32(r.romEcho, 0xFFFFFFFFu, "and did not echo: that is the fault, not the chip");
        CheckU32(r.romData, 0xFFFFFFFFu, "the aperture answers all ones with no window selected");
        CheckU32(r.romTries, DAGU_WIFI_C_ROM_POLLS, "the five writes were attempted");
        CheckU32(r.romMs, DAGU_WIFI_C_ROM_POLLS * DAGU_WIFI_C_ROM_SLEEP_MS,
                 "and 5 x 5 ms of sleep went into them (ms=0 does not mean 'instantly')");
        CheckU32(r.ms, 0u, "no poll tick was consumed, which is all `ms` ever counted");
        CheckU32(r.barPa, 0x61000000u, "the record still names the base this run mapped");
        CheckU32(fx.b.dev.command & DAGU_WIFI_DBI_COMMAND_BUS_MASTER, 0u,
                 "the endpoint was never allowed to master");
        CheckU32(fx.result.rolledBack, 0u, "and there was nothing to roll back");

        daguWifiFormatPhaseCFail(&r, failLine, sizeof(failLine));
        Check(std::strstr(failLine, "rom_step=0") != nullptr, "the failure line names the step");
        Check(std::strstr(failLine, "rom_off=0x1e081b0") != nullptr, "and the chip offset");
        Check(std::strstr(failLine, "rom_win=0x3c") != nullptr, "and the window index");
        Check(std::strstr(failLine, "rom_ap=0x881b0") != nullptr, "and the BAR0 offset");
        Check(std::strstr(failLine, "rom_sel=0x4000003c") != nullptr, "and what was written to 0x310C");
        Check(std::strstr(failLine, "rom_echo=0xffffffff") != nullptr, "and what came back");
        Check(std::strstr(failLine, "rom_data=0xffffffff") != nullptr, "and the aperture's answer");
        Check(std::strstr(failLine, "bits=0x2000") != nullptr, "the WINDOW bit is in the line");
        /* `v70` printed `bits=0x020` with no register that could explain it: MHICTRL.RESET is the
         * bit C1-0's last step judges, and the line did not carry it. */
        Check(std::strstr(failLine, "mhi_ctrl=0x") != nullptr, "and MHICTRL, the bit that decides it");
        Check(std::strlen(failLine) < DAGU_WIFI_PHASEC_FAIL_LINE_MAX, "and it fits its buffer");
    }

    /* B. The window select lands; the chip simply refuses 0x111. No cFail bit is set, and the line
     *    still has to print -- that is the `cfail=0x000` lesson from `v69`. */
    {
        PhaseCFixture fx;

        Check(fx.init(), "rom-refuses fixture");
        if (fx.b.dev.mem[0] == nullptr) {
            return;
        }
        CheckI32(fx.phaseB(), DAGU_WIFI_B_ERR_NONE, "Phase B completes");
        fx.b.dev.romNeverSticks = true;
        const INT32 rc = fx.run();
        const DaguWifiPhaseCResult &r = fx.result;

        CheckI32(rc, DAGU_WIFI_C_ERR_ROM, "a chip that refuses its reset fails C1-0");
        CheckU32(r.stage, DAGU_WIFI_C_STAGE_ROM, "stage ROM");
        CheckU32(r.cFail & DAGU_WIFI_C_FAIL_WINDOW, 0u, "the window select itself was fine");
        CheckU32(r.romSel, 0x4000003Cu, "0x310C was written");
        CheckU32(r.romEcho, 0x4000003Cu, "and echoed, so this is not a mapping fault");
        CheckU32(r.romStep, 0u, "step 0 is where it stopped");
        CheckU32(r.romTries, DAGU_WIFI_C_ROM_POLLS, "all five writes were attempted");
        Check(r.romCtl != DAGU_WIFI_QCA_REG_PCIE_SOC_RESET_VAL, "and none of them stuck");

        daguWifiFormatPhaseCFail(&r, failLine, sizeof(failLine));
        Check(failLine[0] != '\0', "a ROM-stage failure prints its line even with no bit set");
        Check(std::strstr(failLine, "cfail stg=4 err=-65") != nullptr, "naming the stage and the error");
        Check(std::strstr(failLine, "rom_step=0") != nullptr, "and the step");
        Check(std::strstr(failLine, "rom_echo=0x4000003c") != nullptr,
              "and the echo that rules out a mapping");
        Check(std::strlen(failLine) < DAGU_WIFI_PHASEC_FAIL_LINE_MAX, "and it fits its buffer");
    }
}

/* F1/F3/F4/F5/F6: the five handover-layer fixes the `m5-wifi-audit-c1-bhi` audit named, each one on
 * the shape it was written for rather than on a generic fake:
 *
 *   F1  C1-0's chip-internal PCIe core reset clears the RC's DBI+0x04; the run must restore it (with
 *       bus numbers and the forwarding window) before the endpoint is armed, and must stop if it does
 *       not take.
 *   F3  the PBL's three ERRDBG words are read with BHI_ERRCODE and printed in the failure line.
 *   F4  the SBL doorbell is only written to a chip still in PBL: AMSS/WFW means the firmware is already
 *       running (mission early, no doorbell), anything else means refuse.
 *   F5  `bhi_raw` is a real readback of the register -- not the 0 the run wrote.
 *   F6  the failure line carries PARF's interrupt status/core errors and the endpoint's UR bit.
 *
 * The last block measures the worst-case failure line into a 4 KiB buffer: the constant is only
 * correct if the widest record fits it, and "looks big enough" is how the previous truncation got in. */
static VOID PhaseCHandoverFixes(VOID)
{
    Section("phaseC-handover-fixes");

    /* 1. F1: the reset takes the root port's command register away and the run puts it back. */
    {
        PhaseCFixture fx;
        Check(fx.init(), "rp-restore fixture");
        if (fx.b.dev.mem[0] == nullptr) {
            return;
        }
        CheckI32(fx.phaseB(), DAGU_WIFI_B_ERR_NONE, "Phase B completes");
        /* What Phase A left behind, before C1-0's global reset runs. */
        fx.b.dev.mem[DAGU_WIFI_WIN_DBI][DAGU_WIFI_DBI_COMMAND / 4u] =
            DAGU_WIFI_DBI_COMMAND_RC_VALUE;
        fx.b.dev.mem[DAGU_WIFI_WIN_DBI][DAGU_WIFI_DBI_BUS_NUMBERS / 4u] =
            DAGU_WIFI_DBI_BUS_NUMBERS_RC_VALUE;
        fx.b.dev.rpResetClearsCmd = true;
        const INT32 rc = fx.run();
        const DaguWifiPhaseCResult &r = fx.result;

        CheckI32(rc, DAGU_WIFI_C_ERR_NONE, "a reset-cleared RP command register is repaired, not fatal");
        CheckU32(r.stage, DAGU_WIFI_C_STAGE_DONE, "and the run reaches mission mode");
        CheckU32(r.rpCmdBefore, 0u, "the record shows what the reset left: 0");
        CheckU32(r.rpCmdAfter, DAGU_WIFI_DBI_COMMAND_RC_VALUE,
                 "and the repair's readback: MEM_SPACE | BUS_MASTER");
        CheckU32(fakeMemRead(&fx.b.dev, DAGU_WIFI_WIN_DBI, DAGU_WIFI_DBI_COMMAND) &
                     DAGU_WIFI_DBI_COMMAND_RC_VALUE,
                 DAGU_WIFI_DBI_COMMAND_RC_VALUE, "the device agrees the RC can forward again");
        CheckU32(fakeMemRead(&fx.b.dev, DAGU_WIFI_WIN_DBI, DAGU_WIFI_DBI_BUS_NUMBERS),
                 DAGU_WIFI_DBI_BUS_NUMBERS_RC_VALUE, "bus numbers are restored too");
        CheckU32(r.rpMemWin, daguWifiMemBaseLimit(DAGU_WIFI_MEM_BASE, DAGU_WIFI_MEM_SIZE),
                 "and so is the forwarding window");
        CheckU32(fakeMemRead(&fx.b.dev, DAGU_WIFI_WIN_DBI, DAGU_WIFI_DBI_MEM_BASE_LIMIT), r.rpMemWin,
                 "which reads back as programmed");
        CheckU32(r.execEnv, DAGU_WIFI_BHI_EE_AMSS, "with the AMSS up, which is what needed it");

        char line[DAGU_WIFI_PHASEC_LINE_MAX];

        daguWifiFormatPhaseCResult(&r, line, sizeof(line));
        Check(std::strstr(line, "rp_cmd=0x0000->0x0006") != nullptr,
              "and the summary line carries the before -> after pair");
    }

    /* 2. F1 refusal: the DBI command write does not stick. The endpoint must never be armed over a
     *    root port that cannot forward, and the failure must name the register. */
    {
        PhaseCFixture fx;
        Check(fx.init(), "rp-sticky fixture");
        if (fx.b.dev.mem[0] == nullptr) {
            return;
        }
        CheckI32(fx.phaseB(), DAGU_WIFI_B_ERR_NONE, "Phase B completes");
        fx.b.dev.rpResetClearsCmd = true;
        fx.b.dev.rpCmdSticky = true;
        const INT32 rc = fx.run();
        const DaguWifiPhaseCResult &r = fx.result;

        CheckI32(rc, DAGU_WIFI_C_ERR_MASTER, "a RP command register that will not take is ERR_MASTER");
        CheckU32(r.stage, DAGU_WIFI_C_STAGE_MASTER, "at stage MASTER");
        Check((r.cFail & DAGU_WIFI_C_FAIL_RP_CMD) != 0u, "with the RP_CMD bit");
        CheckU32(r.rpCmdAfter & DAGU_WIFI_DBI_COMMAND_RC_VALUE, 0u,
                 "the readback has neither MEM_SPACE nor BUS_MASTER");
        CheckU32(fx.b.dev.command & DAGU_WIFI_DBI_COMMAND_BUS_MASTER, 0u,
                 "and the endpoint's own BUS_MASTER was never set");

        char failLine[DAGU_WIFI_PHASEC_FAIL_LINE_MAX];

        daguWifiFormatPhaseCFail(&r, failLine, sizeof(failLine));
        Check(std::strstr(failLine, "bits=0x4000") != nullptr, "the failure line carries the bit");
        Check(std::strstr(failLine, "rp_cmd=0x0000->0x0000") != nullptr,
              "and the register pair that explains it");
    }

    /* 3. F4: something is already running that is not the PBL. The image is not handed over and the
     *    doorbell stays unwritten -- a doorbell nobody is listening for is a BHI timeout three steps
     *    later with the wrong blame. */
    {
        PhaseCFixture fx;
        Check(fx.init(), "ee-not-pbl fixture");
        if (fx.b.dev.mem[0] == nullptr) {
            return;
        }
        CheckI32(fx.phaseB(), DAGU_WIFI_B_ERR_NONE, "Phase B completes");
        fx.b.dev.bhiExecEnv = DAGU_WIFI_BHI_EE_SBL;
        const INT32 rc = fx.run();
        const DaguWifiPhaseCResult &r = fx.result;

        CheckI32(rc, DAGU_WIFI_C_ERR_SBL, "an EE that is not PBL refuses the handover");
        CheckU32(r.stage, DAGU_WIFI_C_STAGE_SBL, "at stage SBL");
        Check((r.cFail & DAGU_WIFI_C_FAIL_EE_PRE) != 0u, "with the EE_PRE bit");
        CheckU32(r.sblEeBefore, DAGU_WIFI_BHI_EE_SBL, "the record says what it was: SBL");
        {
            INT32 doorbells = 0;
            for (UINT32 i = 0u; i < fx.b.dev.eventCount; i++) {
                const Event &e = fx.b.dev.events[i];
                if ((e.kind == kEvWrite) && (e.window == DAGU_WIFI_WIN_BAR0) &&
                    (e.offset == fx.b.dev.mhiBhi + DAGU_WIFI_BHI_IMGTXDB)) {
                    doorbells++;
                }
            }
            CheckU32((UINT32)doorbells, 0u, "and no BHI doorbell was written");
        }
        CheckU32(r.bhiRaw, 0u, "nor was BHI_STATUS ever cleared");

        char failLine[DAGU_WIFI_PHASEC_FAIL_LINE_MAX];

        daguWifiFormatPhaseCFail(&r, failLine, sizeof(failLine));
        Check(std::strstr(failLine, "ee_pre=1") != nullptr, "the line carries the EE it found");
    }

    /* 3b. F4, the other side: AMSS was already running. That is mission mode, not a failure -- and it
     *     is reached without staging an image or ringing a doorbell. */
    {
        PhaseCFixture fx;
        Check(fx.init(), "already-mission-early fixture");
        if (fx.b.dev.mem[0] == nullptr) {
            return;
        }
        CheckI32(fx.phaseB(), DAGU_WIFI_B_ERR_NONE, "Phase B completes");
        fx.b.dev.bhiExecEnv = DAGU_WIFI_BHI_EE_AMSS;
        const INT32 rc = fx.run();
        const DaguWifiPhaseCResult &r = fx.result;

        CheckI32(rc, DAGU_WIFI_C_ERR_NONE, "AMSS already running is C-1's goal, not a failure");
        CheckU32(r.stage, DAGU_WIFI_C_STAGE_DONE, "the run reports DONE");
        CheckU32(r.execEnv, DAGU_WIFI_BHI_EE_AMSS, "at EE=2");
        CheckU32(r.sblEeBefore, DAGU_WIFI_BHI_EE_AMSS, "which is what C1-2 found");
        CheckU32(r.sblSeq, 0u, "no SBL sequence was minted");
        CheckU32(r.bhieSeq, 0u, "and no BHIe sequence either");
        {
            INT32 doorbells = 0;
            for (UINT32 i = 0u; i < fx.b.dev.eventCount; i++) {
                const Event &e = fx.b.dev.events[i];
                if ((e.kind != kEvWrite) || (e.window != DAGU_WIFI_WIN_BAR0)) {
                    continue;
                }
                if ((e.offset == fx.b.dev.mhiBhi + DAGU_WIFI_BHI_IMGTXDB) ||
                    ((e.offset == fx.b.dev.mhiBhie + DAGU_WIFI_BHIE_TXVECDB) && (e.value != 0u))) {
                    doorbells++;
                }
            }
            CheckU32((UINT32)doorbells, 0u, "and neither doorbell was rung");
        }
        CheckU32(r.ms, 0u, "no poll tick was needed");
    }

    /* 4. F5: the register refuses the clear. `bhi_raw` must print what it actually read back. */
    {
        PhaseCFixture fx;
        Check(fx.init(), "bhi-raw fixture");
        if (fx.b.dev.mem[0] == nullptr) {
            return;
        }
        CheckI32(fx.phaseB(), DAGU_WIFI_B_ERR_NONE, "Phase B completes");
        fx.b.dev.bhiStatusStuck = 0xC0000000u;   /* a previous boot's ERROR verdict, still latched */
        const INT32 rc = fx.run();
        const DaguWifiPhaseCResult &r = fx.result;

        CheckI32(rc, DAGU_WIFI_C_ERR_NONE, "the sequence still completes (the doorbell supersedes it)");
        CheckU32(r.bhiRaw, 0xC0000000u,
                 "bhi_raw is the register's answer, not the value the run wrote");
    }

    /* 5. F3 + F6: the failure line carries the PBL's position and the link's side of the story. */
    {
        PhaseCFixture fx;
        Check(fx.init(), "verdict-evidence fixture");
        if (fx.b.dev.mem[0] == nullptr) {
            return;
        }
        CheckI32(fx.phaseB(), DAGU_WIFI_B_ERR_NONE, "Phase B completes");
        fx.b.dev.sblError = true;
        fx.b.dev.bhiDbg1 = 0x11112222u;
        fx.b.dev.bhiDbg2 = 0x33334444u;
        fx.b.dev.bhiDbg3 = 0x55556666u;
        fakeMemWrite(&fx.b.dev, DAGU_WIFI_WIN_PARF, DAGU_WIFI_PARF_INT_ALL_STATUS, 0x00000100u);
        fakeMemWrite(&fx.b.dev, DAGU_WIFI_WIN_PARF, DAGU_WIFI_PARF_CORE_ERRORS, 0x00000020u);
        fx.b.dev.epDevStatus = DAGU_WIFI_PCIE_DEVSTA_UR_DETECTED;
        const INT32 rc = fx.run();
        const DaguWifiPhaseCResult &r = fx.result;

        CheckI32(rc, DAGU_WIFI_C_ERR_SBL, "the PBL rejected the image");
        CheckU32(r.bhiDbg1, 0x11112222u, "ERRDBG1 is read with the ERRCODE");
        CheckU32(r.bhiDbg2, 0x33334444u, "ERRDBG2 too");
        CheckU32(r.bhiDbg3, 0x55556666u, "ERRDBG3 too");
        CheckU32(r.parfIntStatus, 0x00000100u, "PARF's interrupt status is sampled on failure");
        CheckU32(r.parfCoreErrs, 0x00000020u, "and its core-error latch");
        CheckU32(r.epDevStatus, DAGU_WIFI_PCIE_DEVSTA_UR_DETECTED,
                 "and the endpoint's Device Status, with UR detected");
        Check((r.epDevStatus & DAGU_WIFI_PCIE_DEVSTA_UR_DETECTED) != 0u, "the UR bit is readable");

        char failLine[DAGU_WIFI_PHASEC_FAIL_LINE_MAX];

        daguWifiFormatPhaseCFail(&r, failLine, sizeof(failLine));
        Check(std::strstr(failLine, "dbg=0x11112222/0x33334444/0x55556666") != nullptr,
              "the line carries all three ERRDBG words");
        Check(std::strstr(failLine, "parf=0x00000100/0x00000020") != nullptr,
              "and the controller's two latches");
        Check(std::strstr(failLine, "devsta=0x00000008") != nullptr,
              "and the endpoint's UR-Detected status (bit 3 of the Status half)");
        Check(std::strlen(failLine) < DAGU_WIFI_PHASEC_FAIL_LINE_MAX, "and it fits its buffer");
    }

    /* 6. F6's "did not answer" shape: a config space that never answers must not look like a clean
     *    UR=0 read. The cap walk reports 0xFFFFFFFF, the same value every dead register produces. */
    {
        PhaseCFixture fx;
        Check(fx.init(), "no-cfg-answer fixture");
        if (fx.b.dev.mem[0] == nullptr) {
            return;
        }
        CheckI32(fx.phaseB(), DAGU_WIFI_B_ERR_NONE, "Phase B completes");
        fx.b.dev.sblError = true;
        fx.b.dev.mem[DAGU_WIFI_WIN_CFG][DAGU_WIFI_CFG_CAPABILITY / 4u] = 0xFFFFFFFFu;
        const INT32 rc = fx.run();

        CheckI32(rc, DAGU_WIFI_C_ERR_SBL, "the transfer failed as the fake said");
        CheckU32(fx.result.epDevStatus, 0xFFFFFFFFu,
                 "an endpoint that never answered reports 0xFFFFFFFF, not a clean 0");
    }

    /* 7. The widest failure line the formatter can produce, measured into a buffer far larger than
     *    the constant: ROM stage (which appends its own block) with every field populated. */
    {
        DaguWifiPhaseCResult r;
        char big[4096];

        daguWifiPhaseCResultReset(&r);
        r.stage = DAGU_WIFI_C_STAGE_ROM;
        r.error = DAGU_WIFI_C_ERR_ROM;
        r.cFail = 0xFFFFFFFFu;
        r.bhiStatus = 0xFFFFFFFFu;
        r.bhiErrCode = 0xFFFFFFFFu;
        r.bhiDbg1 = 0xFFFFFFFFu;
        r.bhiDbg2 = 0xFFFFFFFFu;
        r.bhiDbg3 = 0xFFFFFFFFu;
        r.bhiRaw = 0xFFFFFFFFu;
        r.bhiAddrLo = 0xFFFFFFFFu;
        r.bhiAddrHi = 0xFFFFFFFFu;
        r.bhiSz = 0xFFFFFFFFu;
        r.bhiAddrEchoLo = 1u;
        r.bhiAddrEchoHi = 1u;
        r.bhiSzEcho = 1u;
        r.bhiOnes = 0xFFFFFFFFu;
        r.sblSeq = 0xFFFFFFFFu;
        r.sblSeqEchoed = true;
        r.sblEeBefore = 0xFFFFFFFFu;
        r.bhieStatus = 0xFFFFFFFFu;
        r.bhieSeq = 0xFFFFFFFFu;
        r.bhieOff = 0xFFFFFFFFu;
        r.bhieAddrLo = 0xFFFFFFFFu;
        r.bhieAddrHi = 0xFFFFFFFFu;
        r.bhieSz = 0xFFFFFFFFu;
        r.bhieAddrEchoLo = 1u;
        r.bhieAddrEchoHi = 1u;
        r.bhieSzEcho = 1u;
        r.sblSettle = 0xFFFFFFFFu;
        r.erEvents = 0xFFFFFFFFu;
        r.erEe = 0xFFFFFFFFu;
        r.execEnv = 0xFFFFFFFFu;
        r.mhiStatus = 0xFFFFFFFFu;
        r.mhiCtrlReset = 0xFFFFFFFFu;
        r.coreRefresh = 0xFFFFFFFFu;
        r.rolledBack = true;
        r.rollbackCmd = 0xFFFFu;
        r.rpCmdBefore = 0xFFFFu;
        r.rpCmdAfter = 0xFFFFu;
        r.gfsr = 0xFFFFFFFFu;
        r.parfIntStatus = 0xFFFFFFFFu;
        r.parfCoreErrs = 0xFFFFFFFFu;
        r.epDevStatus = 0xFFFFFFFFu;
        r.romCtl = 0xFFFFFFFFu;
        r.romMs = 0xFFFFFFFFu;
        r.romStep = 8u;
        r.romOff = 0xFFFFFFFFu;
        r.romWin = 0x3Fu;
        r.romAperture = 0x7FFFFu;
        r.romSel = 0xFFFFFFFFu;
        r.romEcho = 0xFFFFFFFFu;
        r.romData = 0xFFFFFFFFu;
        r.barPa = 0xFFFFFFFFu;
        r.cmdBefore = 0xFFFFu;
        r.cmdAfter = 0xFFFFu;
        r.cbFsrStale = 0xFFFFFFFFu;
        r.cbFsr = 0xFFFFFFFFu;
        r.cbFar = 0xFFFFFFFFu;
        r.sblWord0 = 0xFFFFFFFFu;
        r.ms = 0xFFFFFFFFu;
        /* `v77`'s four blocks, at their widest: a mismatching table peek, a doorbell pair, the sink
         * word and the capability readbacks. All four are conditional in the formatter, so the widest
         * line is only the widest line if the conditions are met here. */
        r.tablePeekOk = true;
        r.tableWord0 = 0xFFFFFFFFu;
        r.tableWord2 = 0xFFFFFFFFu;
        r.bhieDbAfter = 0xFFFFFFFFu;
        r.bhieDbFail = 0xFFFFFFFFu;
        r.sinkPeekOk = true;
        r.sinkWord0 = 0xFFFFFFFFu;
        r.epLinkDone = true;
        r.epMsiCapOff = 0x40u;
        r.epPcieCapOff = 0x50u;
        r.epMsiAfter = 0xFFFFFFFFu;
        r.epAspmAfter = 0xFFFFFFFFu;

        daguWifiFormatPhaseCFail(&r, big, sizeof(big));
        Check(std::strlen(big) + 1u < DAGU_WIFI_PHASEC_FAIL_LINE_MAX,
              "the widest failure line fits DAGU_WIFI_PHASEC_FAIL_LINE_MAX, NUL included");
        Check(std::strstr(big, "devsta=0x") != nullptr && std::strstr(big, " rom_data=") != nullptr,
              "with its first and last field both present -- nothing was truncated");
        /* D1's field at its widest, on the same line: the failure line has to carry the staging
         * proof, or a `cerr=-67` cannot be told apart from a bad image. */
        Check(std::strstr(big, " sbl0=0xffffffff") != nullptr, "and the staging word among them");
        /* `v77`'s four blocks on the same line, each one wide enough that dropping it would hide the
         * evidence it exists for. */
        Check(std::strstr(big, " tbl0=0xffffffff/0xffffffff") != nullptr,
              "and the DRAM readback of the vector table when it does not match entry 0");
        Check(std::strstr(big, " bhie_db=0xffffffff->0xffffffff") != nullptr,
              "and the doorbell write with its two readbacks");
        Check(std::strstr(big, " sink0=0xffffffff") != nullptr, "and the MSI sink's first word");
        Check(std::strstr(big, " msi=0xffffffff aspm=0xffff") != nullptr,
              "and the endpoint's MSI/ASPM readbacks from C1-1b");
        /* And the summary line, with the field F1 added. */
        r.stage = DAGU_WIFI_C_STAGE_DONE;
        daguWifiFormatPhaseCResult(&r, big, sizeof(big));
        Check(std::strlen(big) + 1u < DAGU_WIFI_PHASEC_LINE_MAX,
              "and the widest summary line fits DAGU_WIFI_PHASEC_LINE_MAX");
        Check(std::strstr(big, " sbl0=0xffffffff") != nullptr, "which now includes the staging word");
    }
}

/* ---------------------------------------------------------------------------------------------
 * `v77`: the C1-1b link/MSI repair, the DRAM readback of the vector table, the doorbell readback and
 * the MSI sink word.
 *
 * The `v76` failure line was `cstg=8 cerr=-69 cfail=0x080` with `bhie_st=0x00000000` for the whole
 * ten-second budget, and it could not distinguish three very different stories: the vector table never
 * reached DRAM, the address the SBL was given is not where the table is, or the doorbell never reached
 * the SBL -- with the endpoint's MSI, armed by Phase B, silently cleared by C1-0's own core reset on
 * top of it. The blocks below pin the arithmetic behind each new field, then drive one fixture end to
 * end and read the fields off the record it produces.
 */
static VOID PhaseCBhieV77(VOID)
{
    Section("phaseC-bhie-v77");

    /* 1. ASPM: Link Control with L0s|L1 cleared and nothing else -- `lc & ~3u`, the reference's own
     *    expression (J716fWcnProbe.cpp:1724). */
    {
        CheckU32(daguWifiEpAspmLinkCtrl(0x00000003u), 0x00000000u, "L0s|L1 both on -> both off");
        CheckU32(daguWifiEpAspmLinkCtrl(0x00000001u), 0x00000000u, "L0s alone -> off");
        CheckU32(daguWifiEpAspmLinkCtrl(0x00000002u), 0x00000000u, "L1 alone -> off");
        CheckU32(daguWifiEpAspmLinkCtrl(0x00000000u), 0x00000000u, "already off stays off");
        CheckU32(daguWifiEpAspmLinkCtrl(0x3FF0FFF8u), 0x3FF0FFF8u,
                 "every other bit of Link Control is preserved");
        CheckU32(daguWifiEpAspmLinkCtrl(0xFFFFFFFFu), 0xFFFFFFFCu, "so the mask is exactly [1:0]");
    }

    /* 2. The MSI Message Control the reference composes (:1735), on a 64-bit and a 32-bit capability,
     *    plus a capability whose MME/enable bits were already set by Phase B. */
    {
        const UINT32 msi64 =
            DAGU_WIFI_MSI_CAP_ID | (0x50u << 8) | (DAGU_WIFI_MSI_CAP_CONTROL64 << 16);
        const UINT32 msi32 = DAGU_WIFI_MSI_CAP_ID;
        const UINT32 msiMme1 =
            DAGU_WIFI_MSI_CAP_ID | (0x50u << 8) | ((1u << DAGU_WIFI_MSI_MME_SHIFT) << 16);

        CheckU32(daguWifiEpMsiControl(msi64), 0x00A15005u,
                 "64-bit cap: MME=2|enable, low half (id/next) and the 64-bit flag preserved");
        CheckU32(daguWifiEpMsiControl(msi64),
                 daguWifiMsiControlValue(msi64, DAGU_WIFI_MSI_MME_EXPONENT, true),
                 "and it is Phase B's own control arithmetic, not a second expression");
        CheckU32(daguWifiEpMsiControl(msi64) & 0xFFFFu, 0x5005u,
                 "the capability's low half never moves");
        CheckU32(daguWifiEpMsiControl(msi32), 0x00210005u,
                 "32-bit cap: still MME=2|enable, and the id is preserved");
        CheckU32(daguWifiEpMsiControl(msiMme1), 0x00215005u,
                 "an old MME=1 is overwritten (the real part may come back with anything)");
        Check(daguWifiMsiControlEnabled(daguWifiEpMsiControl(msi64), DAGU_WIFI_MSI_MME_EXPONENT),
              "and the result passes the Phase B 'armed' test");
    }

    /* 3. The representability rule `v68` paid for: a 32-bit capability may never be handed an address
     *    it cannot name, and the 64-bit one is allowed to carry it. */
    {
        const UINT32 msi32 = DAGU_WIFI_MSI_CAP_ID;
        const UINT32 msi64 = DAGU_WIFI_MSI_CAP_ID | (DAGU_WIFI_MSI_CAP_CONTROL64 << 16);

        Check(daguWifiEpMsiAddrOk(msi32, DAGU_WIFI_IOVA_BASE + 0x7FF000ULL),
              "0xA07FF000 fits a 32-bit Message Address");
        Check(!daguWifiEpMsiAddrOk(msi32, DAGU_WIFI_PT_VA_LIMIT_4G),
              "4 GiB itself does not: the truncation would be a wild DMA write");
        Check(!daguWifiEpMsiAddrOk(msi32, 0x156B00000ULL), "nor does the 36-bit arena `v68` had");
        Check(daguWifiEpMsiAddrOk(msi64, 0x156B00000ULL), "a 64-bit capability can carry it");
    }

    /* 4. What entry 0 of the vector table must look like in DRAM: `{u64 0xA0000000, u64 0x80000}` for
     *    a 4,352,144-byte image, and the image itself for a one-segment one. */
    {
        CheckU32(daguWifiBhieTableWord0(DAGU_WIFI_IOVA_BASE), 0xA0000000u,
                 "entry 0's address low half is the window base");
        CheckU32(daguWifiBhieTableWord2(4352144u), 0x00080000u,
                 "and its size low half is one full 512 KiB segment");
        CheckU32(daguWifiBhieTableWord2(300u * 1024u), 300u * 1024u,
                 "a one-segment image publishes the image size, not the segment size");
        Check(daguWifiBhieTableWordsOk(DAGU_WIFI_IOVA_BASE, 4352144u, 0xA0000000u, 0x00080000u),
              "the healthy pair is recognized as healthy");
        Check(!daguWifiBhieTableWordsOk(DAGU_WIFI_IOVA_BASE, 4352144u, 0u, 0x00080000u),
              "a zero address is not: the table is not where it was published");
        Check(!daguWifiBhieTableWordsOk(DAGU_WIFI_IOVA_BASE, 4352144u, 0xA0000000u, 0u),
              "a zero size is not either: the flush never wrote the entry");
        Check(!daguWifiBhieTableWordsOk(DAGU_WIFI_IOVA_BASE, 4352144u, 0xA0000000u, 0x00040000u),
              "and a half-size entry is a table built from the wrong geometry");
    }

    /* 5. The CPU view of the sink page: the plan's own pointer. It cannot be an offset off tableVa -- in
     *    an arena of several units the sink is in the *last* unit and the meta block in the first. */
    {
        DaguWifiArenaPlan plan;
        static UINT32 words[2048];

        daguWifiArenaPlanReset(&plan);
        Check(daguWifiArenaPlanSinkVa(&plan) == nullptr, "a plan that was never built has no view");
        plan.tablePa = 0x90000000ULL;
        plan.tableVa = words;
        plan.sinkPa = 0x90001000ULL;
        plan.sinkVa = words + 1024u;
        Check(daguWifiArenaPlanSinkVa(&plan) == (words + 1024u),
              "the sink view is the plan's own pointer");
        Check(daguWifiArenaPlanSinkVa(&plan) != plan.tableVa,
              "which in a multi-unit arena is not the meta block's own view");
        plan.sinkVa = nullptr;
        plan.tableVa = nullptr;
        Check(daguWifiArenaPlanSinkVa(&plan) == nullptr, "nor does a plan with no arena behind it");
    }

    /* 6. The failure line's new blocks, record by record: present when there is something to say,
     *    absent when there is not. The formatter is where "one boot, all the evidence" becomes true. */
    {
        DaguWifiPhaseCResult r;
        char line[DAGU_WIFI_PHASEC_FAIL_LINE_MAX];

        daguWifiPhaseCResultReset(&r);
        r.stage = DAGU_WIFI_C_STAGE_BHIE;
        r.error = DAGU_WIFI_C_ERR_BHIE;
        r.cFail = DAGU_WIFI_C_FAIL_BHIE_STUCK;
        r.sblDma = DAGU_WIFI_IOVA_BASE;
        r.imageBytes = 4352144u;
        r.tablePeekOk = true;
        r.tableWord0 = 0u;
        r.tableWord2 = 0u;
        r.bhieSeq = DAGU_WIFI_C_SEQ_FIRST + 1u;
        r.bhieDbAfter = DAGU_WIFI_C_SEQ_FIRST + 1u;
        r.bhieDbFail = 0u;
        r.sinkPeekOk = true;
        r.sinkWord0 = 0x0000002Au;
        r.epLinkDone = true;
        r.epMsiAfter = 0x00A15005u;
        r.epAspmAfter = 0x00000003u;
        daguWifiFormatPhaseCFail(&r, line, sizeof(line));
        Check(std::strstr(line, " tbl0=0x00000000/0x00000000") != nullptr,
              "a table read back as zeros is printed: the flush is the suspect");
        Check(std::strstr(line, " bhie_db=0x00005eee->0x00000000") != nullptr,
              "the doorbell readback is printed with the value it was written");
        Check(std::strstr(line, " sink0=0x0000002a") != nullptr, "the sink word is printed");
        Check(std::strstr(line, " msi=0x00a15005 aspm=0x0003") != nullptr,
              "and so is the endpoint's MSI/ASPM pair, ASPM truncated to its 16 bits");
        Check(std::strlen(line) < DAGU_WIFI_PHASEC_FAIL_LINE_MAX, "and it fits its buffer");

        /* The pair corrected: `tbl0` disappears, because a match is not evidence -- and the line is
         * strictly shorter than the mismatching one, i.e. nothing else moved. */
        r.tableWord0 = 0xA0000000u;
        r.tableWord2 = 0x00080000u;
        daguWifiFormatPhaseCFail(&r, line, sizeof(line));
        Check(std::strstr(line, " tbl0=") == nullptr,
              "a table that matches entry 0 keeps tbl0 off the line");

        /* Nothing rung, nothing repaired: all three blocks vanish rather than printing defaults. */
        r.bhieSeq = 0u;
        r.sinkPeekOk = false;
        r.epLinkDone = false;
        daguWifiFormatPhaseCFail(&r, line, sizeof(line));
        Check(std::strstr(line, " bhie_db=") == nullptr, "no doorbell, no bhie_db");
        Check(std::strstr(line, " sink0=") == nullptr, "no peek, no sink0");
        Check(std::strstr(line, " msi=") == nullptr, "no repair, no msi/aspm");
        Check(std::strstr(line, " bhie_st=") != nullptr, "while the fields that always print still do");
    }

    /* 7. End to end on the `v76` shape: doorbell rung, SBL never answers. One boot has to yield the
     *    table words, the doorbell readback *and* the repaired MSI/ASPM state at the same time. */
    {
        PhaseCFixture fx;

        Check(fx.init(), "v77-stuck fixture");
        if (fx.b.dev.mem[0] == nullptr) {
            return;
        }
        CheckI32(fx.phaseB(), DAGU_WIFI_B_ERR_NONE, "Phase B completes");
        fx.b.dev.bhieNeverCompletes = true;
        const INT32 rc = fx.run();
        const DaguWifiPhaseCResult &r = fx.result;

        CheckI32(rc, DAGU_WIFI_C_ERR_BHIE, "the BHIe transfer still fails as the fake says");
        Check(r.tablePeekOk, "but the record now carries the table's DRAM readback");
        CheckU32(r.tableWord0, 0xA0000000u, "entry 0's address is in DRAM before the doorbell");
        CheckU32(r.tableWord2, 0x00080000u, "and its size too");
        Check(r.epLinkDone, "and C1-1b ran: the capabilities were found and re-armed");
        Check(daguWifiMsiControlEnabled(r.epMsiAfter, DAGU_WIFI_MSI_MME_EXPONENT),
              "MSI is enabled with MME=2, not the disabled state C1-0 left behind");
        CheckU32(r.epAspmAfter & DAGU_WIFI_PCIE_LINK_CTRL_ASPM_MASK, 0u, "with ASPM off");
        Check(r.sinkPeekOk, "the sink page was read");
        CheckU32(r.sinkWord0, 0u, "and is still zero: this fake posts no vector");
        CheckU32(r.bhieDbFail,
                 fakeMemRead(&fx.b.dev, DAGU_WIFI_WIN_BAR0, fx.b.dev.mhiBhie + DAGU_WIFI_BHIE_TXVECDB),
                 "the failure-instant doorbell readback is the register's own answer");
        {
            char failLine[DAGU_WIFI_PHASEC_FAIL_LINE_MAX];

            daguWifiFormatPhaseCFail(&r, failLine, sizeof(failLine));
            Check(std::strstr(failLine, " tbl0=") == nullptr,
                  "the table is healthy, so tbl0 stays off the line");
            Check(std::strstr(failLine, " bhie_db=0x") != nullptr,
                  "while the doorbell pair is on it");
            Check(std::strstr(failLine, " sink0=0x") != nullptr, "and the sink word");
            Check(std::strstr(failLine, " msi=0x00a15005 aspm=0x0000") != nullptr,
                  "and the MSI/ASPM readbacks: the v76 line could not say either");
            Check(std::strlen(failLine) < DAGU_WIFI_PHASEC_FAIL_LINE_MAX, "and it fits its buffer");
        }
    }
}

static VOID PhaseCConsole(VOID)
{
    Section("phaseC-console");

    CheckCmd("wifi.phasec", DAGU_WIFI_CMD_PHASEC, "the family claims wifi.phasec");
    CheckCmd("wifi.phasec 1", DAGU_WIFI_CMD_PHASEC, "with an argument");
    CheckCmd("wifi.phasec 2\r\n", DAGU_WIFI_CMD_PHASEC, "and with a CR/LF tail");
    CheckCmd("wifi.phasec2", DAGU_WIFI_CMD_PHASEC2, "wifi.phasec2 is the QMI handover");
    CheckCmd("wifi.phasec2x", DAGU_WIFI_CMD_UNKNOWN, "a longer token is still unknown");
    CheckCmd("wifi.phase", DAGU_WIFI_CMD_UNKNOWN, "and a truncated one is not swallowed");
}

/* ---------------------------------------------------------------------------------------------
 * Phase C-2: the QMI handover's decision half (DaguWifiPhaseC2.h).
 *
 * Everything C-2 sends or parses is a pure function, so this suite pins the wire byte by byte --
 * against second transcriptions of three references -- without a device: the arena v2 layout and its
 * sequential Q6 allocator, the MHI command/transfer TREs and their two event shapes, QRTR v1/v2
 * framing (including the packet-type enum the design note gets wrong), the QMI WLFW builders and the
 * three parsers that decide what the record says, the BDF chunker whose 4 and 10 chunk counts are the
 * design's own numbers, and the single-line record.
 */
static UINTN C2Tlv(UINT8 *buf, UINTN pos, UINT8 tag, const void *data, UINT16 len)
{
    const UINT8 *bytes = (const UINT8 *)data;

    buf[pos++] = tag;
    daguWifiC2PutLe16(buf + pos, len);
    pos += 2u;
    for (UINT16 i = 0u; i < len; i++) {
        buf[pos++] = bytes[i];
    }
    return pos;
}

static VOID PhaseC2Core(VOID)
{
    /* 1. The v2 layout: every boundary, and the region lookup that keeps a mis-addressed write named. */
    Section("phaseC2-arena");
    {
        CheckU32(DAGU_WIFI_C2_ARENA_BYTES, 0x04000000u, "arena v2 is 64 MiB");
        CheckU32(DAGU_WIFI_C2_ARENA_MIN_BYTES, 0x02000000u, "and its floor is the reference's 32 MiB");
        CheckU32(DAGU_WIFI_C2_SEG_BYTES, 0x00080000u, "one image unit is 512 KiB");
        CheckU32(DAGU_WIFI_C2_IMAGE_UNITS, 16u, "sixteen units are reserved");
        CheckU32(DAGU_WIFI_C2_IMAGE_UNITS_USABLE, 10u, "ten of them end before the meta block");
        CheckU32(DAGU_WIFI_C2_META_OFF, 0x00500000u, "the meta block sits at 5 MiB");
        CheckU32(DAGU_WIFI_C2_META_TABLE_BYTES, 0x00001000u, "its vector table is one page");
        CheckU32(DAGU_WIFI_C2_META_CTX_OFF, 0x00010000u, "the context block is 64 KiB in");
        CheckU32(DAGU_WIFI_C2_META_CTX_BYTES, 0x00008000u, "and is the 32 KiB C-1 already fills");
        CheckU32(DAGU_WIFI_C2_META_SINK_OFF, 0x00020000u, "the MSI sink is 128 KiB in");
        CheckU32(DAGU_WIFI_C2_META_SINK_BYTES, 0x00001000u, "one page");
        CheckU32(DAGU_WIFI_C2_META_BYTES, 0x00021000u, "so the meta block spans 132 KiB");
        CheckU32(DAGU_WIFI_C2_IPCR_OFF, 0x00600000u, "IPCR starts at 6 MiB");
        CheckU32(DAGU_WIFI_C2_IPCR_UL_RING_OFF, 0x00000000u, "UL ring first");
        CheckU32(DAGU_WIFI_C2_IPCR_DL_RING_OFF, 0x00001000u, "DL ring one page in");
        CheckU32(DAGU_WIFI_C2_IPCR_RING_BYTES, 0x00000400u, "each ring is 64 elements of 16 bytes");
        CheckU32(DAGU_WIFI_C2_IPCR_DL_BUFS_OFF, 0x00010000u, "the DL buffers at 64 KiB");
        CheckU32(DAGU_WIFI_C2_IPCR_DL_BUFS, 32u, "32 of them");
        CheckU32(DAGU_WIFI_C2_IPCR_UL_BUFS_OFF, 0x00050000u, "the UL buffers at 320 KiB");
        CheckU32(DAGU_WIFI_C2_IPCR_UL_BUFS, 16u, "16 of them");
        CheckU32(DAGU_WIFI_C2_IPCR_BUF_BYTES, 0x00002000u, "one 8 KiB buffer per packet");
        CheckU32(DAGU_WIFI_C2_IPCR_BYTES, 0x00070000u,
                 "the region spans 448 KiB -- not the design table's 0x61000");
        CheckU32(DAGU_WIFI_C2_M3_OFF, 0x00700000u, "m3.bin at 7 MiB");
        CheckU32(DAGU_WIFI_C2_M3_MAX_BYTES, 0x00100000u, "with 1 MiB reserved");
        CheckU32(DAGU_WIFI_C2_HEAP_OFF, 0x00800000u, "the Q6 heap at 8 MiB");
        CheckU32(DAGU_WIFI_C2_HEAP_BYTES, 0x03800000u, "56 MiB of it");
        CheckU32(DAGU_WIFI_C2_M3_BYTES, 266684u, "m3.bin is 266,684 bytes");
        CheckU32(DAGU_WIFI_C2_REGDB_BYTES, 19348u, "the regdb is 19,348");
        CheckU32(DAGU_WIFI_C2_BDF_ELF_BYTES, 57868u, "the ELF BDF is 57,868");
        Check(DAGU_WIFI_C2_M3_BYTES <= DAGU_WIFI_C2_M3_MAX_BYTES, "m3.bin fits its reservation");

        CheckU32(daguWifiC2RegionOf(0u), DAGU_WIFI_C2_REGION_IMAGE, "arena 0 is image");
        CheckU32(daguWifiC2RegionOf(0x004FFFFFu), DAGU_WIFI_C2_REGION_IMAGE,
                 "the last byte before the meta block");
        CheckU32(daguWifiC2RegionOf(0x00500000u), DAGU_WIFI_C2_REGION_META, "the meta block");
        CheckU32(daguWifiC2RegionOf(0x00520FFFu), DAGU_WIFI_C2_REGION_META, "its last byte");
        CheckU32(daguWifiC2RegionOf(0x00521000u), DAGU_WIFI_C2_REGION_NONE,
                 "one byte past the meta block is a gap: the lookup is exact, not next-base-wins");
        CheckU32(daguWifiC2RegionOf(0x00600000u), DAGU_WIFI_C2_REGION_IPCR, "the IPCR base");
        CheckU32(daguWifiC2RegionOf(0x0066FFFFu), DAGU_WIFI_C2_REGION_IPCR, "its last byte");
        CheckU32(daguWifiC2RegionOf(0x00670000u), DAGU_WIFI_C2_REGION_NONE,
                 "one byte past IPCR is the m3 gap");
        CheckU32(daguWifiC2RegionOf(0x00700000u), DAGU_WIFI_C2_REGION_M3, "the m3 base");
        CheckU32(daguWifiC2RegionOf(0x007FFFFFu), DAGU_WIFI_C2_REGION_M3, "m3's last byte");
        CheckU32(daguWifiC2RegionOf(0x00800000u), DAGU_WIFI_C2_REGION_HEAP, "the heap base");
        CheckU32(daguWifiC2RegionOf(0x03FFFFFFu), DAGU_WIFI_C2_REGION_HEAP, "the arena's last byte");
        CheckU32(daguWifiC2RegionOf(0x04000000u), DAGU_WIFI_C2_REGION_NONE, "and the first outside it");
        CheckStr(daguWifiC2RegionName(DAGU_WIFI_C2_REGION_IPCR), "ipcr", "the region names are stable");
        CheckStr(daguWifiC2RegionName(DAGU_WIFI_C2_REGION_HEAP), "heap", "...");
        CheckStr(daguWifiC2RegionName(99u), "?", "and an unknown one says so");

        /* The meta base is the same 1 MiB rounding the reference does, so the frozen 0x500000 and the
         * arithmetic cannot drift apart: 9 x 512 KiB is 4.5 MiB, which rounds up to 5 MiB. */
        CheckU32(daguWifiC2MetaBaseFor(9u), DAGU_WIFI_C2_META_OFF,
                 "nine segments round to the frozen meta offset");
        CheckU32(daguWifiC2MetaBaseFor(8u), 0x00400000u, "eight segments are already aligned");
        CheckU32(daguWifiC2MetaBaseFor(1u), 0x00100000u, "one segment rounds up to 1 MiB");
        CheckU32(daguWifiC2MetaBaseFor(0u), 0u, "no image, no meta lift");
    }

    /* 2. The Q6 heap: the two allocations the firmware always asks for, both alignments, the refusal
     *    (out of room), and the region that spans arena units *without* being refused. */
    Section("phaseC2-heap");
    {
        DaguWifiC2Q6Heap h;
        UINT64 off = 0u;
        UINT64 dma = 0u;

        CheckU32(daguWifiC2Q6AlignFor(0x00100000u), 0x00100000u, "1 MiB itself takes the 1 MiB alignment");
        CheckU32(daguWifiC2Q6AlignFor(0x000FFFFFu), 0x00010000u, "one byte under it takes 64 KiB");
        CheckU32(daguWifiC2Q6AlignFor(0x00001000u), 0x00010000u, "and so does a page");
        CheckU32(daguWifiC2Q6AlignFor(0x00100001u), 0x00100000u, "one byte over is big again");
        CheckU32(daguWifiC2Q6AlignFor(1u) % 0x00001000u, 0u, "every alignment keeps the 4 KiB floor");
        CheckU32(daguWifiC2Q6AlignFor(0x00100000u) % 0x00001000u, 0u, "...");

        Check(daguWifiC2Q6HeapInit(&h, 1u, 0x02000000u, DAGU_WIFI_IOVA_BASE),
              "one contiguous 32 MiB block initialises");
        Check(h.ok, "and reports itself initialised");
        CheckU64(h.arenaBytes, 0x02000000u, "its ceiling is the arena's size");
        CheckU64(h.cursor, DAGU_WIFI_C2_HEAP_OFF, "the cursor starts at the heap base");

        CheckU32(daguWifiC2Q6Alloc(&h, DAGU_WIFI_C2_QMI_DDR_BYTES, &off, &dma),
                 DAGU_WIFI_C2_ALLOC_OK, "the 6,160,384-byte DDR region is handed out");
        CheckU64(off, 0x00800000u, "at the heap base");
        CheckU64(off % 0x00100000u, 0u, "1 MiB aligned, because it is larger than 1 MiB");
        CheckU64(dma, DAGU_WIFI_IOVA_BASE + 0x00800000u, "the firmware gets IOVA base + offset");
        CheckU32(daguWifiC2Q6UnitsSpanned(&h, off, DAGU_WIFI_C2_QMI_DDR_BYTES), 1u,
                 "one unit in a contiguous arena");

        CheckU32(daguWifiC2Q6Alloc(&h, DAGU_WIFI_C2_QMI_CALDB_BYTES, &off, &dma),
                 DAGU_WIFI_C2_ALLOC_OK, "the 884,736-byte calibration database follows");
        CheckU64(off, 0x00DE0000u, "at 0xDE0000: 0x800000 + 0x5E0000");
        CheckU64(off % 0x00010000u, 0u, "64 KiB aligned (the measured value)");
        CheckU64(off % 0x00001000u, 0u, "and therefore 4 KiB aligned too");
        CheckU64(h.allocated, 7045120u, "7,045,120 bytes outstanding");
        CheckU32(h.allocs, 2u, "two allocations, two regions");
        CheckU64(h.cursor, 0x00EB8000u, "the cursor is past both");

        Check(daguWifiC2Q6Contains(&h, 0x00800000u, DAGU_WIFI_C2_QMI_DDR_BYTES),
              "the DDR region is inside the heap");
        Check(daguWifiC2Q6Contains(&h, 0x01FFF000u, 0x1000u), "and so is the arena's last page");
        Check(!daguWifiC2Q6Contains(&h, 0x01FFF000u, 0x2000u), "but not one that runs past it");
        Check(!daguWifiC2Q6Contains(&h, 0x007FF000u, 0x1000u), "nor anything below the heap base");

        CheckU32(daguWifiC2Q6Alloc(&h, 0x03000000u, &off, &dma), DAGU_WIFI_C2_ALLOC_ERR_ROOM,
                 "48 MiB does not fit what is left");
        CheckU32(h.refusedRoom, 1u, "and the refusal is counted");
        CheckU64(h.cursor, 0x00EB8000u, "a refused allocation does not move the cursor");
        CheckU32(daguWifiC2Q6Alloc(&h, 0u, &off, &dma), DAGU_WIFI_C2_ALLOC_ERR_ARG,
                 "a zero-byte request is an argument error");
        CheckU32(h.refusedArg, 1u, "...");
        CheckStr(daguWifiC2AllocStatusName(DAGU_WIFI_C2_ALLOC_ERR_ROOM), "room",
                 "the status names are stable");
        CheckStr(daguWifiC2AllocStatusName(DAGU_WIFI_C2_ALLOC_OK), "ok", "...");

        /* The contiguous shape C-1 still supports (a unit of at least 8 MiB), as Phase B's v1
         * request produces it. The firmware's 6,160,384-byte DDR region happens to land inside one
         * unit here, but a request is not *required* to: this heap
         * hands out IOVA-contiguous ranges and the SMMU maps whichever physical unit backs them, so a
         * 12 MiB region that crosses the 16 MiB boundary is satisfied rather than refused. The host
         * never writes these bytes (the firmware owns them), which is what makes the crossing safe. */
        Check(daguWifiC2Q6HeapInit(&h, 8u, 0x00800000u, DAGU_WIFI_IOVA_BASE),
              "8 x 8 MiB is the v2 arena's real geometry");
        CheckU64(h.arenaBytes, DAGU_WIFI_C2_ARENA_BYTES, "64 MiB in units");
        CheckU32(daguWifiC2Q6Alloc(&h, 12u << 20, &off, &dma), DAGU_WIFI_C2_ALLOC_OK,
                 "a 12 MiB region crosses an 8 MiB unit boundary and is still handed out");
        CheckU64(off, 0x00800000u, "at the heap base");
        CheckU32(daguWifiC2Q6UnitsSpanned(&h, off, 12u << 20), 2u, "it spans two 8 MiB units");
        CheckU64(dma, DAGU_WIFI_IOVA_BASE + 0x00800000u,
                 "while the firmware sees one contiguous IOVA range for all of it");
        CheckU64(h.cursor, 0x00800000u + (UINT64)(12u << 20), "the cursor is past it");
        CheckU32(daguWifiC2Q6Alloc(&h, DAGU_WIFI_C2_QMI_CALDB_BYTES, &off, &dma),
                 DAGU_WIFI_C2_ALLOC_OK, "and the next region follows it");
        CheckU64(off % 0x00010000u, 0u, "64 KiB aligned, the measured value");

        /* The other shape on the ladder: 64 units of 512 KiB. The 6 MiB DDR region spans twelve of
         * them and is answered all the same -- the device sees dmaBase + offset, and the host CPU
         * never touches the bytes, so a unit boundary is a *host* fact, not a device one. */
        Check(daguWifiC2Q6HeapInit(&h, 64u, 0x00080000u, DAGU_WIFI_IOVA_BASE),
              "64 x 512 KiB is a legal arena too");
        CheckU64(h.arenaBytes, 0x02000000u, "32 MiB in units");
        CheckU32(daguWifiC2Q6UnitsSpanned(&h, 0x00800000u, DAGU_WIFI_C2_QMI_DDR_BYTES), 12u,
                 "the DDR region spans twelve 512 KiB units");
        CheckU32(daguWifiC2Q6Alloc(&h, DAGU_WIFI_C2_QMI_DDR_BYTES, &off, &dma),
                 DAGU_WIFI_C2_ALLOC_OK, "and is handed out anyway: the IOVA range is contiguous");
        CheckU64(off, 0x00800000u, "at the heap base");
        CheckU64(dma, DAGU_WIFI_IOVA_BASE + 0x00800000u, "with one address for the whole region");
        CheckU64(h.cursor, 0x00800000u + (UINT64)DAGU_WIFI_C2_QMI_DDR_BYTES, "the cursor is past it");
        CheckU32(daguWifiC2Q6Alloc(&h, 0x00080000u, &off, &dma), DAGU_WIFI_C2_ALLOC_OK,
                 "and a 512 KiB region after it is handed out too");
        CheckU64(off, 0x00DE0000u, "at 0xDE0000: 0x800000 + 5,849,088, 64 KiB aligned");

        Check(!daguWifiC2Q6HeapInit(&h, 1u, 0x02000000u, 0u), "no DMA base, no heap");
        Check(!daguWifiC2Q6HeapInit(&h, 0u, 0x02000000u, DAGU_WIFI_IOVA_BASE), "no units, no heap");
        Check(!daguWifiC2Q6HeapInit(&h, 1u, 0x01000000u, DAGU_WIFI_IOVA_BASE),
              "16 MiB is under the 32 MiB floor");
        CheckU32(daguWifiC2Q6Alloc(&h, 0x1000u, &off, &dma), DAGU_WIFI_C2_ALLOC_ERR_ARG,
                 "and a heap that never initialised refuses everything");
        CheckU32(daguWifiC2Q6Alloc(nullptr, 0x1000u, &off, &dma), DAGU_WIFI_C2_ALLOC_ERR_ARG,
                 "as does no heap at all");
    }

    /* 3. MHI: the START_CHAN TRE, the transfer TRE, the two event shapes, and the ring/buffer
     *    arithmetic that turns a completion into an index. */
    Section("phaseC2-mhi");
    {
        const DaguWifiC2Tre ul = daguWifiC2StartChanTre(DAGU_WIFI_C2_MHI_CH_UL);
        const DaguWifiC2Tre dl = daguWifiC2StartChanTre(DAGU_WIFI_C2_MHI_CH_DL);
        const DaguWifiC2Tre xfer = daguWifiC2XferTre(0xA0001000u, 8192u, true);
        DaguWifiC2Tre ev;
        UINT64 next = 0u;
        UINT32 index = 0xFFFFFFFFu;

        CheckU32((UINT32)sizeof(DaguWifiC2Tre), 16u, "one ring element is 16 bytes");
        CheckU32(DAGU_WIFI_C2_MHI_CH_UL, 20u, "IPCR UL is channel 20");
        CheckU32(DAGU_WIFI_C2_MHI_CH_DL, 21u, "IPCR DL is channel 21");
        CheckU32(DAGU_WIFI_C2_MHI_CMD_START_CHAN, 18u, "START_CHAN is command 18");
        CheckU32(DAGU_WIFI_C2_MHI_EV_CC_SUCCESS, 1u, "its completion code is 1");
        CheckU64(ul.ptr, 0u, "a command TRE points at nothing");
        CheckU32(ul.dword0, 0u, "and carries no length");
        CheckU32(ul.dword1, 0x14120000u, "Ch20: (20 << 24) | (18 << 16)");
        CheckU32(dl.dword1, 0x15120000u, "Ch21: (21 << 24) | (18 << 16)");
        CheckU32(daguWifiC2TreChid(&dl), 21u, "the channel is the top byte");
        CheckU32(daguWifiC2TreType(&dl), 18u, "the command shares the type slot on a command TRE");

        CheckU64(xfer.ptr, 0xA0001000u, "a transfer TRE carries its buffer address");
        CheckU32(xfer.dword0, 8192u, "its length in the low half");
        CheckU32(xfer.dword1, 0x00020200u, "type 2 in bits 23:16 and IEOT in bit 9");
        CheckU32(daguWifiC2TreType(&xfer), 2u, "a transfer TRE decodes as one");
        CheckU32(daguWifiC2TreLen(&xfer), 8192u, "and its length round-trips");
        Check(daguWifiC2TreIeot(&xfer), "IEOT is set");
        {
            const DaguWifiC2Tre noEot = daguWifiC2XferTre(1u, 1u, false);

            Check(!daguWifiC2TreIeot(&noEot), "and clear when not asked for");
        }
        {
            const DaguWifiC2Tre tooWide = daguWifiC2XferTre(0u, 0x10000u, true);

            CheckU32(tooWide.dword0, 0u,
                     "the length field is 16 bits: 64 KiB cannot be encoded (buffers are 8 KiB)");
        }

        ev.ptr = 0xA0001000u;
        ev.dword0 = 1u << 24;
        ev.dword1 = 0x00210000u;
        Check(daguWifiC2CmdCompleteOk(&ev, 0xA0001000u), "a CCE for our TRE with code 1 is the answer");
        Check(!daguWifiC2CmdCompleteOk(&ev, 0xA0002000u), "an event for another TRE is not");
        Check(!daguWifiC2CmdCompleteOk(&ev, 0xFFFFFFFFu), "...");
        ev.dword0 = 2u << 24;
        Check(!daguWifiC2CmdCompleteOk(&ev, 0xA0001000u), "nor is code 2 (EOT)");
        ev.dword0 = 1u << 24;
        ev.dword1 = (21u << 24) | (0x00200000u);
        Check(!daguWifiC2CmdCompleteOk(&ev, 0xA0001000u), "nor a state-change event");

        ev.dword0 = 0x2A000000u | 0x0123u;
        ev.dword1 = (21u << 24) | (0x00220000u);
        Check(daguWifiC2XferEventOk(&ev, 21u), "a transfer event on Ch21");
        Check(!daguWifiC2XferEventOk(&ev, 20u), "is not a Ch20 event");
        CheckU32(daguWifiC2TreCode(&ev), 0x2Au, "the event code is dword0's top byte");
        CheckU32(daguWifiC2TreLen(&ev), 0x0123u, "and its length is the low half");
        CheckU32(daguWifiC2TreChid(&ev), 21u, "the channel is dword1's top byte");
        CheckU32(daguWifiC2TreType(&ev), 0x22u, "and the type its bits 23:16");
        Check(!daguWifiC2XferEventOk(nullptr, 21u), "no event, no answer");
        CheckU32(daguWifiC2TreType(nullptr), 0xFFFFFFFFu, "and no event decodes to nothing");
        CheckU32(daguWifiC2TreLen(nullptr), 0u, "...");

        Check(daguWifiC2RingNext(0x1000u, 0x40u, 0x1000u, &next) && (next == 0x1010u),
              "the write pointer advances one element");
        Check(daguWifiC2RingNext(0x1000u, 0x40u, 0x1030u, &next) && (next == 0x1000u),
              "and wraps at the ring's end");
        Check(!daguWifiC2RingNext(0x1000u, 0x40u, 0x0FF0u, &next), "a pointer before the ring is refused");
        Check(!daguWifiC2RingNext(0x1000u, 0x40u, 0x1040u, &next), "and one at its end");
        Check(!daguWifiC2RingNext(0x1000u, 0x40u, 0x1001u, &next), "a misaligned pointer is refused too");

        Check(daguWifiC2DlBufIndex(0x90001000u, 0x90001000u, 0x2000u, 32u, &index) && (index == 0u),
              "the first DL buffer is index 0");
        Check(daguWifiC2DlBufIndex(0x90001000u + (5u * 0x2000u), 0x90001000u, 0x2000u, 32u, &index) &&
                  (index == 5u),
              "the sixth is index 5");
        Check(daguWifiC2DlBufIndex(0x90001000u + (31u * 0x2000u), 0x90001000u, 0x2000u, 32u, &index) &&
                  (index == 31u),
              "and the last is 31");
        Check(!daguWifiC2DlBufIndex(0x90001000u + (32u * 0x2000u), 0x90001000u, 0x2000u, 32u, &index),
              "one past the pool is refused");
        Check(!daguWifiC2DlBufIndex(0x90000000u, 0x90001000u, 0x2000u, 32u, &index),
              "and so is an address below it");
        Check(!daguWifiC2DlBufIndex(0x90001000u, 0x90001000u, 0u, 32u, &index),
              "no buffer size, no index");
    }

    /* 4. QRTR: the enum the design note gets wrong, the v1 header's real field order, the control
     *    payload, and the v2 header this driver does not send but must not read as garbage. */
    Section("phaseC2-qrtr");
    {
        UINT8 pkt[128];
        UINT8 ctrl[DAGU_WIFI_C2_QRTR_CTRL_BYTES];
        const UINT8 qmi[5] = {0x00u, 0x01u, 0x00u, 0x20u, 0x00u};
        DaguWifiC2QrtrHeader hdr;
        const UINT8 *payload = nullptr;
        UINTN payloadBytes = 0u;
        UINTN n = 0u;

        CheckU32(DAGU_WIFI_C2_QRTR_HDR_V1_BYTES, 32u, "a v1 header is 32 bytes");
        CheckU32(DAGU_WIFI_C2_QRTR_TYPE_DATA, 1u, "DATA is 1");
        CheckU32(DAGU_WIFI_C2_QRTR_TYPE_HELLO, 2u, "HELLO is 2 -- not the design note's 4");
        CheckU32(DAGU_WIFI_C2_QRTR_TYPE_BYE, 3u, "BYE is 3");
        CheckU32(DAGU_WIFI_C2_QRTR_TYPE_NEW_SERVER, 4u, "NEW_SERVER is 4");
        CheckU32(DAGU_WIFI_C2_QRTR_TYPE_DEL_SERVER, 5u, "DEL_SERVER is 5");
        CheckU32(DAGU_WIFI_C2_QRTR_TYPE_RESUME_TX, 7u, "RESUME_TX is 7");
        CheckU32(DAGU_WIFI_C2_QRTR_WLFW_SERVICE, 0x45u, "the WLFW service id is 0x45");
        CheckU32(DAGU_WIFI_C2_QRTR_PORT_CTRL, 0xFFFFFFFEu, "the control port is 0xFFFFFFFE");
        CheckU32(DAGU_WIFI_C2_QRTR_NODE_BCAST, 0xFFFFFFFFu, "the broadcast node is all ones");
        CheckU32(DAGU_WIFI_C2_QRTR_CLIENT_PORT, 0x4001u, "our client answers on 0x4001");

        n = daguWifiC2QrtrEncodeData(pkt, sizeof(pkt), DAGU_WIFI_C2_QRTR_LOCAL_NODE,
                                     DAGU_WIFI_C2_QRTR_CLIENT_PORT, 5u, 0x1234u, qmi, sizeof(qmi));
        CheckU32((UINT32)n, 40u, "32 header + 5 payload rounded up to 8");
        CheckU32(daguWifiC2GetLe32(pkt + 0u), 1u, "version 1 at byte 0");
        CheckU32(daguWifiC2GetLe32(pkt + 4u), 1u, "type at 4");
        CheckU32(daguWifiC2GetLe32(pkt + 8u), 1u, "src node at 8");
        CheckU32(daguWifiC2GetLe32(pkt + 12u), 0x4001u, "src port at 12");
        CheckU32(daguWifiC2GetLe32(pkt + 16u), 0u, "confirm_rx at 16");
        CheckU32(daguWifiC2GetLe32(pkt + 20u), 5u, "size at 20 -- after confirm_rx, not before");
        CheckU32(daguWifiC2GetLe32(pkt + 24u), 5u, "dst node at 24");
        CheckU32(daguWifiC2GetLe32(pkt + 28u), 0x1234u, "dst port at 28");
        Check((pkt[32] == 0x00u) && (pkt[36] == 0x00u), "the QMI bytes are copied verbatim");
        Check((pkt[37] == 0u) && (pkt[38] == 0u) && (pkt[39] == 0u), "and the padding is zeroed");
        Check(daguWifiC2QrtrDecode(pkt, n, &hdr, &payload, &payloadBytes), "the packet round-trips");
        CheckU32(hdr.version, 1u, "version 1");
        CheckU32(hdr.type, DAGU_WIFI_C2_QRTR_TYPE_DATA, "type DATA");
        CheckU32(hdr.size, 5u, "the size is the payload, not the padded total");
        CheckU32((UINT32)payloadBytes, 5u, "and the caller is told the same");
        Check((payload == (pkt + 32)) && (payload[3] == 0x20u), "the payload points into the packet");

        n = daguWifiC2QrtrEncodeHello(pkt, sizeof(pkt), DAGU_WIFI_C2_QRTR_LOCAL_NODE,
                                      DAGU_WIFI_C2_QRTR_NODE_BCAST);
        CheckU32((UINT32)n, 52u, "32 + a 20-byte control payload");
        CheckU32(daguWifiC2GetLe32(pkt + 4u), DAGU_WIFI_C2_QRTR_TYPE_HELLO, "HELLO's packet type");
        CheckU32(daguWifiC2GetLe32(pkt + 12u), DAGU_WIFI_C2_QRTR_PORT_CTRL, "from the control port");
        CheckU32(daguWifiC2GetLe32(pkt + 20u), 20u, "the control payload is 20 bytes");
        CheckU32(daguWifiC2GetLe32(pkt + 24u), DAGU_WIFI_C2_QRTR_NODE_BCAST, "to the broadcast node");
        CheckU32(daguWifiC2GetLe32(pkt + 28u), DAGU_WIFI_C2_QRTR_PORT_CTRL, "and the control port");
        CheckU32(daguWifiC2GetLe32(pkt + 32u), DAGU_WIFI_C2_QRTR_TYPE_HELLO,
                 "the control payload repeats the type as its command word");
        CheckU32(daguWifiC2GetLe32(pkt + 36u), 0u, "with four zero dwords behind it");
        Check(daguWifiC2QrtrDecode(pkt, n, &hdr, &payload, &payloadBytes) &&
                  (hdr.type == DAGU_WIFI_C2_QRTR_TYPE_HELLO) && (hdr.size == 20u),
              "the HELLO decodes as a 20-byte control packet");

        /* RESUME_TX: the answer to a data packet that arrived with confirm_rx set. Same control shape,
         * and its first two dwords after the command are the *receiving* side's node and port. */
        n = daguWifiC2QrtrEncodeResumeTx(pkt, sizeof(pkt), DAGU_WIFI_C2_QRTR_LOCAL_NODE,
                                         DAGU_WIFI_C2_QRTR_CLIENT_PORT, 5u, 0x6401u);
        CheckU32((UINT32)n, 52u, "RESUME_TX is 32 + 20");
        CheckU32(daguWifiC2GetLe32(pkt + 4u), DAGU_WIFI_C2_QRTR_TYPE_RESUME_TX, "its packet type is 7");
        CheckU32(daguWifiC2GetLe32(pkt + 32u), DAGU_WIFI_C2_QRTR_TYPE_RESUME_TX,
                 "and its control command repeats it");
        CheckU32(daguWifiC2GetLe32(pkt + 36u), DAGU_WIFI_C2_QRTR_LOCAL_NODE, "the confirming node");
        CheckU32(daguWifiC2GetLe32(pkt + 40u), DAGU_WIFI_C2_QRTR_CLIENT_PORT, "and its port");
        CheckU32(daguWifiC2GetLe32(pkt + 24u), 5u, "while the header addresses the endpoint's node");
        CheckU32(daguWifiC2GetLe32(pkt + 28u), 0x6401u, "and its port");

        /* NEW_SERVER, as the endpoint sends it: cmd first, then {service, instance, node, port}. */
        daguWifiC2Zero(ctrl, sizeof(ctrl));
        daguWifiC2PutLe32(ctrl + 0u, DAGU_WIFI_C2_QRTR_TYPE_NEW_SERVER);
        daguWifiC2PutLe32(ctrl + 4u, DAGU_WIFI_C2_QRTR_WLFW_SERVICE);
        daguWifiC2PutLe32(ctrl + 8u, 1u);
        daguWifiC2PutLe32(ctrl + 12u, 5u);
        daguWifiC2PutLe32(ctrl + 16u, 0x6401u);
        n = daguWifiC2QrtrEncodeV1(pkt, sizeof(pkt), DAGU_WIFI_C2_QRTR_TYPE_NEW_SERVER, 5u,
                                   DAGU_WIFI_C2_QRTR_PORT_CTRL, DAGU_WIFI_C2_QRTR_LOCAL_NODE,
                                   DAGU_WIFI_C2_QRTR_CLIENT_PORT, 0u, ctrl, sizeof(ctrl));
        CheckU32((UINT32)n, 52u, "the announcement is 32 + 20");
        Check(daguWifiC2QrtrDecode(pkt, n, &hdr, &payload, &payloadBytes), "it decodes");
        {
            DaguWifiC2QrtrServer srv;

            CheckU32((UINT32)sizeof(DaguWifiC2QrtrServer), 16u, "an announcement is four dwords");
            Check(daguWifiC2QrtrParseNewServer(payload, payloadBytes, &srv),
                  "and parses into the server record");
            CheckU32(srv.service, 0x45u, "the WLFW service");
            CheckU32(srv.instance, 1u, "instance 1");
            CheckU32(srv.node, 5u, "node 5");
            CheckU32(srv.port, 0x6401u, "port 0x6401");
            Check(daguWifiC2QrtrIsWlfw(&srv), "which is WLFW");
            srv.service = 0x46u;
            Check(!daguWifiC2QrtrIsWlfw(&srv), "any other service is not");
            Check(!daguWifiC2QrtrIsWlfw(nullptr), "and neither is no record");
            /* A DEL_SERVER has the same payload shape and a different first word: it must not be read
             * as an announcement, or a service shutdown would open the handshake. */
            daguWifiC2PutLe32(ctrl + 0u, DAGU_WIFI_C2_QRTR_TYPE_DEL_SERVER);
            Check(!daguWifiC2QrtrParseNewServer(ctrl, sizeof(ctrl), &srv), "a DEL_SERVER is not a NEW_SERVER");
            Check(!daguWifiC2QrtrParseNewServer(ctrl, 19u, &srv), "nor is a truncated announcement");
            Check(!daguWifiC2QrtrParseNewServer(nullptr, 20u, &srv), "nor a missing payload");
        }

        Check(!daguWifiC2QrtrDecode(pkt, 3u, &hdr, &payload, &payloadBytes), "three bytes is not a header");
        Check(!daguWifiC2QrtrDecode(pkt, 31u, &hdr, &payload, &payloadBytes), "31 bytes of v1 is a cut header");
        daguWifiC2PutLe32(pkt + DAGU_WIFI_C2_QRTR_OFF_SIZE, 200u);
        Check(!daguWifiC2QrtrDecode(pkt, 52u, &hdr, &payload, &payloadBytes),
              "a size field that runs past the buffer is refused");
        CheckU32(daguWifiC2QrtrVersionOf(pkt, 52u), 1u, "the version helper still names 1");
        CheckU32(daguWifiC2QrtrVersionOf(nullptr, 52u), 0u, "and 0 for no packet");

        CheckU32((UINT32)daguWifiC2QrtrEncodeV1(pkt, 33u, 1u, 1u, 1u, 1u, 1u, 0u, ctrl, 20u), 0u,
                 "no room, no packet");
        CheckU32((UINT32)daguWifiC2QrtrEncodeV1(pkt, sizeof(pkt), 1u, 1u, 1u, 1u, 1u, 0u, nullptr, 4u),
                 0u, "a length without bytes is refused");
        CheckU32((UINT32)daguWifiC2QrtrEncodeV1(nullptr, 40u, 1u, 1u, 1u, 1u, 1u, 0u, ctrl, 20u), 0u,
                 "and so is no buffer");

        /* v2: 16 bytes plus an options area, 16-bit ids, 0xFFFF meaning broadcast/control. We never
         * send it, but a peer that answers version 3 has to be named as such, not read as garbage. */
        daguWifiC2Zero(pkt, 20u);
        pkt[0] = 3u;
        pkt[1] = DAGU_WIFI_C2_QRTR_TYPE_DATA;
        pkt[2] = 1u;
        pkt[3] = 0u;
        daguWifiC2PutLe32(pkt + 4u, 4u);
        daguWifiC2PutLe16(pkt + 8u, 0xFFFFu);
        daguWifiC2PutLe16(pkt + 10u, 0xFFFFu);
        daguWifiC2PutLe16(pkt + 12u, 5u);
        daguWifiC2PutLe16(pkt + 14u, 0x4001u);
        pkt[16] = 0xAAu;
        Check(daguWifiC2QrtrDecode(pkt, 20u, &hdr, &payload, &payloadBytes), "a v2 header decodes");
        CheckU32(hdr.version, DAGU_WIFI_C2_QRTR_VER_2, "version 3");
        CheckU32(hdr.type, DAGU_WIFI_C2_QRTR_TYPE_DATA, "with a one-byte type");
        CheckU32(hdr.confirmRx, 1u, "confirm_rx is bit 0 of byte 2");
        CheckU32(hdr.srcNode, DAGU_WIFI_C2_QRTR_NODE_BCAST, "0xFFFF in an id field is the broadcast node");
        CheckU32(hdr.srcPort, DAGU_WIFI_C2_QRTR_PORT_CTRL, "and the control port");
        CheckU32(hdr.dstNode, 5u, "a real node stays a real node");
        CheckU32(hdr.dstPort, 0x4001u, "and a real port one too");
        CheckU32(hdr.size, 4u, "the size is unchanged");
        Check((payloadBytes == 4u) && (payload[0] == 0xAAu), "the payload starts after the 16-byte header");
        CheckU32(daguWifiC2QrtrVersionOf(pkt, 20u), 3u, "and the version helper names 3");
        pkt[3] = 8u;
        Check(!daguWifiC2QrtrDecode(pkt, 20u, &hdr, &payload, &payloadBytes),
              "an options length past the buffer is refused");
        Check(!daguWifiC2QrtrDecode(pkt, 12u, &hdr, &payload, &payloadBytes), "a 12-byte v2 header is cut");
    }

    Section("phaseC2-qmi");
    {
        UINT8 msg[8192];
        DaguWifiC2QmiHeader hdr;
        const UINT8 *tlvs = nullptr;
        UINTN tlvBytes = 0u;
        DaguWifiC2Tlv tlv;
        UINTN n = 0u;

        CheckU32(DAGU_WIFI_C2_QMI_HEADER_BYTES, 7u, "a QMI header is seven bytes");
        CheckU32(DAGU_WIFI_C2_QMI_MEM_SEGS_MAX, 16u, "the record holds sixteen regions");
        CheckU32(DAGU_WIFI_C2_QMI_MEM_SEGS_WIRE_MAX, 52u, "while the protocol allows 52");
        CheckU32(DAGU_WIFI_C2_QMI_BDF_CHUNK_BYTES, 6144u, "a BDF chunk is 6144 bytes");
        CheckU32(DAGU_WIFI_C2_QMI_BDF_MSG_BYTES, 6189u, "which is a 6189-byte message");
        Check(DAGU_WIFI_C2_QMI_BDF_MSG_BYTES <= DAGU_WIFI_C2_IPCR_BUF_BYTES,
              "and it fits one 8 KiB IPCR buffer");
        CheckU32(DAGU_WIFI_C2_QMI_IND_REGISTER_REQ, 0x0020u, "IND_REGISTER_REQ");
        CheckU32(DAGU_WIFI_C2_QMI_FW_READY_IND, 0x0021u, "FW_READY_IND");
        CheckU32(DAGU_WIFI_C2_QMI_WLAN_MODE_REQ, 0x0022u, "WLAN_MODE_REQ");
        CheckU32(DAGU_WIFI_C2_QMI_CAP_REQ, 0x0024u, "CAP_REQ");
        CheckU32(DAGU_WIFI_C2_QMI_BDF_DOWNLOAD_REQ, 0x0025u, "BDF_DOWNLOAD_REQ");
        CheckU32(DAGU_WIFI_C2_QMI_HOST_CAP_REQ, 0x0034u, "HOST_CAP_REQ");
        CheckU32(DAGU_WIFI_C2_QMI_REQUEST_MEM_IND, 0x0035u, "REQUEST_MEM_IND");
        CheckU32(DAGU_WIFI_C2_QMI_RESPOND_MEM_REQ, 0x0036u, "RESPOND_MEM_REQ");
        CheckU32(DAGU_WIFI_C2_QMI_FW_MEM_READY_IND, 0x0037u, "FW_MEM_READY_IND");
        CheckU32(DAGU_WIFI_C2_QMI_FW_INIT_DONE_IND, 0x0038u, "FW_INIT_DONE_IND");
        CheckU32(DAGU_WIFI_C2_QMI_M3_INFO_REQ, 0x003Cu, "M3_INFO_REQ");
        CheckU32(DAGU_WIFI_C2_QMI_WLFW_CLIENT_ID, 0x4B4E454Cu, "the client id is \"KNEL\"");
        CheckU32(DAGU_WIFI_C2_QMI_MODE_MISSION, 0u, "MISSION is mode 0");
        CheckU32(DAGU_WIFI_C2_QMI_BDF_TYPE_REGDB, 4u, "and the REGDB bdf_type is 4");

        /* IND_REGISTER_REQ: six TLVs, each with the tag the IDL gives it. */
        n = daguWifiC2QmiBuildIndRegisterReq(msg, sizeof(msg), 7u);
        Check(n > 0u, "IND_REGISTER_REQ builds");
        Check(daguWifiC2QmiDecodeHeader(msg, n, &hdr, &tlvs, &tlvBytes), "and its header decodes");
        CheckU32(hdr.cntlFlag, DAGU_WIFI_C2_QMI_TYPE_REQ, "it is a request");
        CheckU32(hdr.txnId, 7u, "with the transaction id it was given");
        CheckU32(hdr.msgId, DAGU_WIFI_C2_QMI_IND_REGISTER_REQ, "and its own message id");
        CheckU32(hdr.msgLen, (UINT32)tlvBytes, "msg_len is the TLV bytes that follow");
        CheckU32((UINT32)n, 7u + (UINT32)tlvBytes, "and the total is header + TLVs");
        Check(daguWifiC2TlvFind(tlvs, tlvBytes, 0x10u, &tlv) && (tlv.len == 1u) && (tlv.data[0] == 1u),
              "fw_ready_enable = 1");
        Check(daguWifiC2TlvFind(tlvs, tlvBytes, 0x15u, &tlv) && (tlv.len == 4u) &&
                  (daguWifiC2GetLe32(tlv.data) == DAGU_WIFI_C2_QMI_WLFW_CLIENT_ID),
              "client_id = 0x4b4e454c");
        Check(daguWifiC2TlvFind(tlvs, tlvBytes, 0x16u, &tlv) && (tlv.data[0] == 1u), "request_mem_enable");
        Check(daguWifiC2TlvFind(tlvs, tlvBytes, 0x17u, &tlv) && (tlv.data[0] == 1u), "fw_mem_ready_enable");
        Check(daguWifiC2TlvFind(tlvs, tlvBytes, 0x18u, &tlv) && (tlv.data[0] == 1u), "fw_init_done_enable");
        Check(daguWifiC2TlvFind(tlvs, tlvBytes, 0x1Bu, &tlv) && (tlv.data[0] == 1u), "cal_done_enable");
        Check(!daguWifiC2TlvFind(tlvs, tlvBytes, 0x11u, &tlv), "and nothing the phase does not want");

        /* HOST_CAP_REQ: m3_support is two TLVs, and only when m3.bin exists. */
        n = daguWifiC2QmiBuildHostCapReq(msg, sizeof(msg), 8u, true);
        Check(daguWifiC2QmiDecodeHeader(msg, n, &hdr, &tlvs, &tlvBytes) &&
                  (hdr.msgId == DAGU_WIFI_C2_QMI_HOST_CAP_REQ),
              "HOST_CAP_REQ builds");
        Check(daguWifiC2TlvFind(tlvs, tlvBytes, 0x10u, &tlv) && (daguWifiC2GetLe32(tlv.data) == 1u),
              "num_clients = 1");
        Check(daguWifiC2TlvFind(tlvs, tlvBytes, 0x14u, &tlv) && (tlv.data[0] == 1u), "bdf_support = 1");
        Check(daguWifiC2TlvFind(tlvs, tlvBytes, 0x16u, &tlv) && (tlv.data[0] == 1u), "m3_support = 1");
        Check(daguWifiC2TlvFind(tlvs, tlvBytes, 0x17u, &tlv) && (tlv.data[0] == 1u), "m3_cache_support = 1");
        Check(daguWifiC2TlvFind(tlvs, tlvBytes, 0x1Au, &tlv) && (tlv.data[0] == 0u), "cal_done = 0");
        Check(daguWifiC2TlvFind(tlvs, tlvBytes, 0x1Cu, &tlv) && (tlv.data[0] == 0u), "mem_cfg_mode = 0");
        n = daguWifiC2QmiBuildHostCapReq(msg, sizeof(msg), 9u, false);
        Check(daguWifiC2QmiDecodeHeader(msg, n, &hdr, &tlvs, &tlvBytes), "without m3 it still builds");
        Check(!daguWifiC2TlvFind(tlvs, tlvBytes, 0x16u, &tlv),
              "but m3_support is absent -- a host that claims it will be sent an image");
        Check(!daguWifiC2TlvFind(tlvs, tlvBytes, 0x17u, &tlv), "and so is its cache flag");
        Check(daguWifiC2TlvFind(tlvs, tlvBytes, 0x14u, &tlv), "while bdf_support stays");

        /* CAP_REQ has no TLVs at all: seven bytes, msg_len 0. */
        n = daguWifiC2QmiBuildCapReq(msg, sizeof(msg), 10u);
        Check(daguWifiC2QmiDecodeHeader(msg, n, &hdr, &tlvs, &tlvBytes) &&
                  (hdr.msgId == DAGU_WIFI_C2_QMI_CAP_REQ) && (hdr.msgLen == 0u),
              "CAP_REQ is a bare seven-byte header");

        /* REQUEST_MEM_IND: one TLV carrying a count, then 9 bytes and 13 per configuration each. */
        {
            DaguWifiC2MemRequest segs[DAGU_WIFI_C2_QMI_MEM_SEGS_MAX];
            UINT32 count = 0u;
            BOOL truncated = true;
            UINTN pos = 0u;

            msg[pos++] = 0x01u;
            const UINTN lenAt = pos;
            pos += 2u;
            const UINTN bodyAt = pos;
            msg[pos++] = 2u;
            daguWifiC2PutLe32(msg + pos, DAGU_WIFI_C2_QMI_DDR_BYTES);
            pos += 4u;
            daguWifiC2PutLe32(msg + pos, 1u);
            pos += 4u;
            msg[pos++] = 1u;
            for (UINT32 i = 0u; i < DAGU_WIFI_C2_QMI_MEM_CFG_WIRE_BYTES; i++) {
                msg[pos++] = 0xAAu;
            }
            daguWifiC2PutLe32(msg + pos, DAGU_WIFI_C2_QMI_CALDB_BYTES);
            pos += 4u;
            daguWifiC2PutLe32(msg + pos, 2u);
            pos += 4u;
            msg[pos++] = 0u;
            daguWifiC2PutLe16(msg + lenAt, (UINT16)(pos - bodyAt));

            Check(daguWifiC2QmiParseRequestMem(msg, pos, segs, DAGU_WIFI_C2_QMI_MEM_SEGS_MAX, &count,
                                               &truncated),
                  "a two-segment REQUEST_MEM_IND parses");
            CheckU32(count, 2u, "two segments");
            Check(!truncated, "and nothing was dropped");
            CheckU32(segs[0].size, DAGU_WIFI_C2_QMI_DDR_BYTES, "the DDR region's size");
            CheckU32(segs[0].type, 1u, "its type");
            CheckU32(segs[0].cfgCount, 1u, "and its one configuration entry, whose 13 bytes were skipped");
            CheckU32(segs[1].size, DAGU_WIFI_C2_QMI_CALDB_BYTES, "the CALDB region's size");
            CheckU32(segs[1].type, 2u, "its own type");
            CheckU32(segs[1].cfgCount, 0u, "and no configuration");

            Check(daguWifiC2QmiParseRequestMem(msg, pos, segs, 1u, &count, &truncated),
                  "a record that holds one still parses the message");
            CheckU32(count, 1u, "storing one");
            Check(truncated, "and saying the wire carried more");
            Check(!daguWifiC2QmiParseRequestMem(msg, pos - 5u, segs, DAGU_WIFI_C2_QMI_MEM_SEGS_MAX, &count,
                                                &truncated),
                  "a cut configuration array is refused, not half-read");
            Check(!daguWifiC2QmiParseRequestMem(msg, pos, nullptr, DAGU_WIFI_C2_QMI_MEM_SEGS_MAX, &count,
                                                &truncated),
                  "and so is no record");
            Check(!daguWifiC2QmiParseRequestMem(nullptr, pos, segs, DAGU_WIFI_C2_QMI_MEM_SEGS_MAX, &count,
                                                &truncated),
                  "and no TLVs");
        }

        /* RESPOND_MEM_REQ: our answer, and the round trip back through the decoder's own eyes. */
        {
            DaguWifiC2MemResponse resp[2];
            UINTN respLen = 0u;

            daguWifiC2Zero((UINT8 *)resp, sizeof(resp));
            resp[0].dma = DAGU_WIFI_IOVA_BASE + 0x00800000u;
            resp[0].size = DAGU_WIFI_C2_QMI_DDR_BYTES;
            resp[0].type = 1u;
            resp[0].restore = 0u;
            resp[1].dma = DAGU_WIFI_IOVA_BASE + 0x00DE0000u;
            resp[1].size = DAGU_WIFI_C2_QMI_CALDB_BYTES;
            resp[1].type = 2u;
            resp[1].restore = 0u;
            respLen = daguWifiC2QmiBuildRespondMemReq(msg, sizeof(msg), 11u, resp, 2u);
            CheckU32((UINT32)respLen, 7u + 3u + 1u + (2u * 17u), "7 header + TLV header + count + 2 x 17");
            Check(daguWifiC2QmiDecodeHeader(msg, respLen, &hdr, &tlvs, &tlvBytes) &&
                      (hdr.msgId == DAGU_WIFI_C2_QMI_RESPOND_MEM_REQ),
                  "RESPOND_MEM_REQ builds");
            Check(daguWifiC2TlvFind(tlvs, tlvBytes, 0x01u, &tlv), "its one TLV is 0x01");
            CheckU32(tlv.len, 35u, "1 + 2 x 17 bytes");
            CheckU32(tlv.data[0], 2u, "the segment count comes first");
            CheckU64(daguWifiC2GetLe64(tlv.data + 1u), resp[0].dma, "then the first device address");
            CheckU32(daguWifiC2GetLe32(tlv.data + 9u), resp[0].size, "its size");
            CheckU32(daguWifiC2GetLe32(tlv.data + 13u), resp[0].type, "its type");
            CheckU32(tlv.data[17], 0u, "and restore = 0");
            CheckU64(daguWifiC2GetLe64(tlv.data + 18u), resp[1].dma, "the second segment follows at +18");
            CheckU32(tlv.data[34], 0u, "and its restore byte ends the TLV at +34");

            CheckU32((UINT32)daguWifiC2QmiBuildRespondMemReq(msg, sizeof(msg), 1u, resp, 0u), 0u,
                     "no segments, no message");
            CheckU32((UINT32)daguWifiC2QmiBuildRespondMemReq(msg, sizeof(msg), 1u, nullptr, 2u), 0u,
                     "and no record, no message");
            CheckU32((UINT32)daguWifiC2QmiBuildRespondMemReq(msg, 44u, 1u, resp, 2u), 0u,
                     "a buffer one byte short returns 0, not a cut message");
        }

        /* CAP_RESP: the six numbers C-2 records, with the QMI strings' length prefixes. */
        {
            DaguWifiC2CapInfo cap;
            UINT8 blob[192];
            /* 32 bytes: the longest value built here is the 18-byte build id behind its length prefix. */
            UINT8 value[32];
            UINTN pos = 0u;
            static const UINT8 kResult0[4] = {0x00u, 0x00u, 0x00u, 0x00u};
            static const UINT8 kResultFail[4] = {0x01u, 0x00u, 0x2Au, 0x00u};
            static const char kStamp[] = "2023-01-01";
            static const char kBuild[] = "WLAN.HSP.1.1-03003";

            daguWifiC2PutLe32(value, 0x1234u);
            daguWifiC2PutLe32(value + 4u, 0x0Au);
            pos = C2Tlv(blob, pos, 0x02u, kResult0, 4u);
            pos = C2Tlv(blob, pos, 0x10u, value, 8u);
            daguWifiC2PutLe32(value, 0xFFu);
            pos = C2Tlv(blob, pos, 0x11u, value, 4u);
            daguWifiC2PutLe32(value, 0x1u);
            pos = C2Tlv(blob, pos, 0x12u, value, 4u);
            daguWifiC2PutLe32(value, DAGU_WIFI_C2_FW_VERSION_EXPECTED);
            value[4] = (UINT8)(sizeof(kStamp) - 1u);
            for (UINTN i = 0u; i < (sizeof(kStamp) - 1u); i++) {
                value[5u + i] = (UINT8)kStamp[i];
            }
            pos = C2Tlv(blob, pos, 0x13u, value, (UINT16)(5u + sizeof(kStamp) - 1u));
            value[0] = (UINT8)(sizeof(kBuild) - 1u);
            for (UINTN i = 0u; i < (sizeof(kBuild) - 1u); i++) {
                value[1u + i] = (UINT8)kBuild[i];
            }
            pos = C2Tlv(blob, pos, 0x14u, value, (UINT16)(1u + sizeof(kBuild) - 1u));
            value[0] = 2u;
            pos = C2Tlv(blob, pos, 0x15u, value, 1u);

            CheckU32((UINT32)sizeof(DaguWifiC2CapInfo), 196u,
                     "the capability record is 196 bytes (seven flags, six dwords, two strings)");
            Check(daguWifiC2QmiParseCapResp(blob, pos, &cap), "a full CAP_RESP parses");
            Check(cap.valid, "and is marked valid");
            Check(cap.hasChip && cap.hasBoard && cap.hasSoc && cap.hasFwVer && cap.hasBuildId &&
                      cap.hasNumMacs,
                  "with every optional TLV present");
            CheckU32(cap.chipId, 0x1234u, "chip id");
            CheckU32(cap.chipFamily, 0x0Au, "chip family");
            CheckU32(cap.boardId, 0xFFu, "board id");
            CheckU32(cap.socId, 0x1u, "soc id");
            CheckU32(cap.fwVersion, DAGU_WIFI_C2_FW_VERSION_EXPECTED, "the board's fw version");
            CheckStr(cap.fwTimestamp, kStamp, "the timestamp with its length prefix stripped");
            CheckStr(cap.fwBuildId, kBuild, "and the build id likewise");
            CheckU32(cap.numMacs, 2u, "two MACs");
            Check(daguWifiC2CapFwVersionIsBoard(&cap), "0x1016846e is this board's firmware");
            cap.fwVersion = 0xDEADBEEFu;
            Check(!daguWifiC2CapFwVersionIsBoard(&cap), "and anything else is not");
            Check(!daguWifiC2CapFwVersionIsBoard(nullptr), "nor is no record");

            /* A non-zero result is not a capability answer, however many TLVs follow it. */
            blob[3] = 1u;
            Check(!daguWifiC2QmiParseCapResp(blob, pos, &cap), "result != 0 is refused");
            /* result is the 16-bit field at 3..4 and error at 5..6, so a stray *error* is byte 5. */
            daguWifiC2PutLe16(blob + 3u, 0u);
            daguWifiC2PutLe16(blob + 5u, 0x002Au);
            /* ... while a non-zero *error* beside result 0 is not a refusal: cnss2 judges result alone
             * (cnss2/qmi.c:797-800), and a firmware that sets both would otherwise fail a phase that is
             * working. The error code is what a caller would log, not what stops the handshake. */
            Check(daguWifiC2QmiParseCapResp(blob, pos, &cap), "result 0 with a stray error code still parses");
            Check(cap.valid && cap.hasFwVer, "and keeps the fields it could read");
            /* Every TLV optional: a result-only answer is valid but records nothing. */
            daguWifiC2PutLe32(blob + 3u, 0u);
            Check(daguWifiC2QmiParseCapResp(blob, 7u, &cap), "a result-only answer parses");
            Check(cap.valid && !cap.hasChip && !cap.hasFwVer && !cap.hasNumMacs,
                  "with every has* false: zero is a legal value, absence is not");

            /* A truncated TLV ends the walk, and the parse must say so rather than return half a record. */
            pos = C2Tlv(blob, 0u, 0x02u, kResult0, 4u);
            blob[pos++] = 0x10u;
            daguWifiC2PutLe16(blob + pos, 8u);
            pos += 2u;
            daguWifiC2PutLe32(blob + pos, 0x1234u);
            pos += 4u;
            Check(!daguWifiC2QmiParseCapResp(blob, pos, &cap),
                  "a chip_info TLV that stops after four of its eight bytes is refused");

            /* Failure result codes, in the same place the wire puts them. */
            blob[0] = 0x02u;
            daguWifiC2PutLe16(blob + 1u, 4u);
            for (UINTN i = 0u; i < 4u; i++) {
                blob[3u + i] = kResultFail[i];
            }
            Check(!daguWifiC2QmiParseCapResp(blob, 7u, &cap), "result 1 (failure) is refused");
        }
    }

    /* 5. BDF: the chunker's own arithmetic (the design's 4 and 10), and the request it builds. */
    Section("phaseC2-bdf");
    {
        DaguWifiC2BdfChunk chunk;
        UINT8 data[DAGU_WIFI_C2_QMI_BDF_CHUNK_BYTES];
        UINT8 msg[8192];
        UINT32 off = 0u;
        UINT32 chunks = 0u;
        UINT32 sum = 0u;
        UINT32 lastLen = 0u;
        UINT32 ends = 0u;
        UINTN n = 0u;

        CheckU32(daguWifiC2BdfChunkCount(DAGU_WIFI_C2_REGDB_BYTES), 4u,
                 "19,348 bytes is four chunks: 6144 x 3 + 916");
        CheckU32(daguWifiC2BdfChunkCount(DAGU_WIFI_C2_BDF_ELF_BYTES), 10u,
                 "57,868 bytes is ten: 6144 x 9 + 2572");
        CheckU32(daguWifiC2BdfChunkCount(6144u), 1u, "exactly one chunk is one chunk");
        CheckU32(daguWifiC2BdfChunkCount(6145u), 2u, "one byte over is two");
        CheckU32(daguWifiC2BdfChunkCount(1u), 1u, "a one-byte file is still one");
        CheckU32(daguWifiC2BdfChunkCount(0u), 0u, "and an empty file is none");

        while (daguWifiC2BdfChunkAt(DAGU_WIFI_C2_REGDB_BYTES, off, DAGU_WIFI_C2_QMI_BDF_TYPE_REGDB,
                                   false, &chunk)) {
            if (chunks == 0u) {
                CheckU32(chunk.off, 0u, "the first chunk starts at 0");
                CheckU32(chunk.len, 6144u, "and is full");
                Check(!chunk.isEnd, "and is not the end");
            }
            if (chunks == 3u) {
                CheckU32(chunk.off, 18432u, "the last chunk starts at 18,432");
                CheckU32(chunk.len, 916u, "and is 916 bytes");
                Check(chunk.isEnd, "and is the end");
            }
            CheckU32(chunk.segId, chunks, "the segment id is the chunk index");
            CheckU32(chunk.totalSize, DAGU_WIFI_C2_REGDB_BYTES,
                     "total_size is the file length (the measured spelling)");
            CheckU32(chunk.bdfType, DAGU_WIFI_C2_QMI_BDF_TYPE_REGDB, "and the type is REGDB");
            if (chunk.isEnd) {
                ends++;
            }
            sum += chunk.len;
            lastLen = chunk.len;
            chunks++;
            off += chunk.len;
        }
        CheckU32(chunks, 4u, "the walk produces four chunks");
        CheckU32(sum, DAGU_WIFI_C2_REGDB_BYTES, "whose lengths add up to the file");
        CheckU32(lastLen, 916u, "with a 916-byte tail");
        CheckU32(ends, 1u, "and exactly one end flag");

        /* The second spelling of total_size: the remaining length, cnss2's. */
        Check(daguWifiC2BdfChunkAt(DAGU_WIFI_C2_REGDB_BYTES, 0u, DAGU_WIFI_C2_QMI_BDF_TYPE_REGDB, true,
                                   &chunk),
              "the remaining-length variant works too");
        CheckU32(chunk.totalSize, DAGU_WIFI_C2_REGDB_BYTES, "at offset 0 it is the same number");
        Check(daguWifiC2BdfChunkAt(DAGU_WIFI_C2_REGDB_BYTES, 12288u, DAGU_WIFI_C2_QMI_BDF_TYPE_REGDB,
                                   true, &chunk),
              "and at 12,288 ...");
        CheckU32(chunk.totalSize, 7060u, "... it is what is left: 19,348 - 12,288");
        CheckU32(chunk.len, 6144u, "while the chunk itself is still full");
        Check(daguWifiC2BdfChunkAt(DAGU_WIFI_C2_REGDB_BYTES, 18432u, DAGU_WIFI_C2_QMI_BDF_TYPE_REGDB,
                                   true, &chunk),
              "the last one");
        CheckU32(chunk.totalSize, 916u, "reports 916 remaining");
        Check(chunk.isEnd, "and is the end");

        /* The ELF BDF: ten chunks, the last 2572 bytes, and every chunk's type is ELF. */
        off = 0u;
        chunks = 0u;
        sum = 0u;
        if (daguWifiC2BdfChunkAt(DAGU_WIFI_C2_BDF_ELF_BYTES, 0u, DAGU_WIFI_C2_QMI_BDF_TYPE_ELF, false,
                                 &chunk)) {
            CheckU32(chunk.bdfType, DAGU_WIFI_C2_QMI_BDF_TYPE_ELF, "the ELF type is 1");
            CheckU32(chunk.totalSize, DAGU_WIFI_C2_BDF_ELF_BYTES, "and total_size is 57,868");
        }
        while ((chunks < 16u) &&
               daguWifiC2BdfChunkAt(DAGU_WIFI_C2_BDF_ELF_BYTES, off, DAGU_WIFI_C2_QMI_BDF_TYPE_ELF, false,
                                    &chunk)) {
            sum += chunk.len;
            lastLen = chunk.len;
            CheckU32(chunk.segId, chunks, "chunk indices are dense from zero");
            chunks++;
            off += chunk.len;
        }
        CheckU32(chunks, 10u, "the ELF walk produces ten chunks");
        CheckU32(sum, DAGU_WIFI_C2_BDF_ELF_BYTES, "that add up to the file");
        CheckU32(lastLen, 2572u, "with a 2572-byte tail; the reference measured ten chunks err=0");

        Check(!daguWifiC2BdfChunkAt(0u, 0u, 0u, false, &chunk), "no file, no chunk");
        Check(!daguWifiC2BdfChunkAt(100u, 100u, 0u, false, &chunk), "and no chunk past its end");
        Check(!daguWifiC2BdfChunkAt(100u, 0u, 0u, false, nullptr), "and none without a record");

        /* The request itself: 6144 bytes of payload in the 0x13 TLV, the rest one TLV each. */
        for (UINTN i = 0u; i < sizeof(data); i++) {
            data[i] = 0x5Au;
        }
        n = daguWifiC2QmiBuildBdfDownloadReq(msg, sizeof(msg), 12u, 0u, 3u, DAGU_WIFI_C2_REGDB_BYTES, data,
                                             6144u, false, DAGU_WIFI_C2_QMI_BDF_TYPE_REGDB);
        CheckU32((UINT32)n, DAGU_WIFI_C2_QMI_BDF_MSG_BYTES, "a full chunk message is 6189 bytes");
        {
            DaguWifiC2QmiHeader hdr;
            const UINT8 *tlvs = nullptr;
            UINTN tlvBytes = 0u;
            DaguWifiC2Tlv tlv;

            Check(daguWifiC2QmiDecodeHeader(msg, n, &hdr, &tlvs, &tlvBytes) &&
                      (hdr.msgId == DAGU_WIFI_C2_QMI_BDF_DOWNLOAD_REQ) && (hdr.txnId == 12u),
                  "and it is a BDF_DOWNLOAD_REQ with the transaction id it was given");
            Check(daguWifiC2TlvFind(tlvs, tlvBytes, 0x01u, &tlv) && (tlv.len == 1u) && (tlv.data[0] == 1u),
                  "valid = 1");
            Check(daguWifiC2TlvFind(tlvs, tlvBytes, 0x10u, &tlv) && (tlv.len == 4u) &&
                      (daguWifiC2GetLe32(tlv.data) == 0u),
                  "file_id = 0 (the measured ELF spelling)");
            Check(daguWifiC2TlvFind(tlvs, tlvBytes, 0x11u, &tlv) &&
                      (daguWifiC2GetLe32(tlv.data) == DAGU_WIFI_C2_REGDB_BYTES),
                  "total_size = the file length");
            Check(daguWifiC2TlvFind(tlvs, tlvBytes, 0x12u, &tlv) && (daguWifiC2GetLe32(tlv.data) == 3u),
                  "seg_id = 3");
            Check(daguWifiC2TlvFind(tlvs, tlvBytes, 0x13u, &tlv), "the data TLV is there");
            CheckU32(tlv.len, 2u + 6144u, "its length is the 16-bit data_len plus the payload");
            CheckU32(daguWifiC2GetLe16(tlv.data), 6144u, "data_len = 6144");
            Check((tlv.data[2] == 0x5Au) && (tlv.data[6145] == 0x5Au), "and the payload is verbatim");
            Check(daguWifiC2TlvFind(tlvs, tlvBytes, 0x14u, &tlv) && (tlv.len == 1u) && (tlv.data[0] == 0u),
                  "end = 0 on a middle chunk");
            Check(daguWifiC2TlvFind(tlvs, tlvBytes, 0x15u, &tlv) && (tlv.data[0] == 4u),
                  "bdf_type = 4 (REGDB)");
        }

        n = daguWifiC2QmiBuildBdfDownloadReq(msg, sizeof(msg), 13u, 0xFFu, 3u, DAGU_WIFI_C2_REGDB_BYTES,
                                             data, 916u, true, DAGU_WIFI_C2_QMI_BDF_TYPE_REGDB);
        CheckU32((UINT32)n, DAGU_WIFI_C2_QMI_BDF_MSG_BYTES - (6144u - 916u),
                 "a 916-byte tail chunk is 961 bytes");
        {
            DaguWifiC2QmiHeader hdr;
            const UINT8 *tlvs = nullptr;
            UINTN tlvBytes = 0u;
            DaguWifiC2Tlv tlv;

            Check(daguWifiC2QmiDecodeHeader(msg, n, &hdr, &tlvs, &tlvBytes), "it decodes");
            Check(daguWifiC2TlvFind(tlvs, tlvBytes, 0x14u, &tlv) && (tlv.data[0] == 1u),
                  "end = 1 on the last chunk");
            Check(daguWifiC2TlvFind(tlvs, tlvBytes, 0x10u, &tlv) && (daguWifiC2GetLe32(tlv.data) == 0xFFu),
                  "and file_id is whatever the caller passed (the cnss2 spelling)");
            Check(daguWifiC2TlvFind(tlvs, tlvBytes, 0x13u, &tlv) &&
                      (daguWifiC2GetLe16(tlv.data) == 916u),
                  "data_len = 916");
        }

        /* Type sniffing: the extension is not the evidence, the bytes are. */
        {
            UINT8 head[8] = {0x7Fu, 'E', 'L', 'F', 1u, 1u, 1u, 1u};

            CheckU32(daguWifiC2BdfTypeOf(head, 8u), DAGU_WIFI_C2_QMI_BDF_TYPE_ELF, "\\x7fELF is an ELF");
            daguWifiC2PutLe32(head, DAGU_WIFI_C2_REGDB_MAGIC);
            CheckU32(daguWifiC2BdfTypeOf(head, 8u), DAGU_WIFI_C2_QMI_BDF_TYPE_REGDB,
                     "the regulatory magic is a REGDB");
            head[0] = 0x00u;
            CheckU32(daguWifiC2BdfTypeOf(head, 8u), DAGU_WIFI_C2_QMI_BDF_TYPE_BIN,
                     "anything else is a plain binary");
            CheckU32(daguWifiC2BdfTypeOf(head, 2u), DAGU_WIFI_C2_QMI_BDF_TYPE_BIN,
                     "and a two-byte file is not sniffable");
            CheckU32(daguWifiC2BdfTypeOf(nullptr, 8u), DAGU_WIFI_C2_QMI_BDF_TYPE_BIN, "no bytes, no type");
        }

        CheckU32((UINT32)daguWifiC2QmiBuildBdfDownloadReq(msg, sizeof(msg), 1u, 0u, 0u, 1u, data, 6145u, true,
                                                          4u),
                 0u, "a 6145-byte chunk is not a chunk");
        CheckU32((UINT32)daguWifiC2QmiBuildBdfDownloadReq(msg, sizeof(msg), 1u, 0u, 0u, 1u, nullptr, 16u, true,
                                                          4u),
                 0u, "and a length without bytes is refused");
        CheckU32((UINT32)daguWifiC2QmiBuildBdfDownloadReq(msg, 100u, 1u, 0u, 0u, 1u, data, 6144u, true, 4u),
                 0u, "as is a buffer that cannot hold it");
    }

    /* 6. M3 and the mission request: the two messages that end the phase. */
    Section("phaseC2-m3-mode");
    {
        UINT8 msg[128];
        DaguWifiC2QmiHeader hdr;
        const UINT8 *tlvs = nullptr;
        UINTN tlvBytes = 0u;
        DaguWifiC2Tlv tlv;
        UINTN n = daguWifiC2QmiBuildM3InfoReq(msg, sizeof(msg), 20u, DAGU_WIFI_IOVA_BASE + 0x00700000u,
                                              DAGU_WIFI_C2_M3_BYTES);

        CheckU32((UINT32)n, 7u + (3u + 8u) + (3u + 4u), "M3_INFO_REQ is 25 bytes");
        Check(daguWifiC2QmiDecodeHeader(msg, n, &hdr, &tlvs, &tlvBytes) &&
                  (hdr.msgId == DAGU_WIFI_C2_QMI_M3_INFO_REQ),
              "and carries the M3 message id");
        Check(daguWifiC2TlvFind(tlvs, tlvBytes, 0x01u, &tlv) && (tlv.len == 8u) &&
                  (daguWifiC2GetLe64(tlv.data) == (DAGU_WIFI_IOVA_BASE + 0x00700000u)),
              "addr = arena + 0x700000, in the device view");
        Check(daguWifiC2TlvFind(tlvs, tlvBytes, 0x02u, &tlv) && (tlv.len == 4u) &&
                  (daguWifiC2GetLe32(tlv.data) == DAGU_WIFI_C2_M3_BYTES),
              "size = 266,684");

        n = daguWifiC2QmiBuildWlanModeReq(msg, sizeof(msg), 21u, DAGU_WIFI_C2_QMI_MODE_MISSION);
        CheckU32((UINT32)n, 7u + 3u + 4u, "WLAN_MODE_REQ is 14 bytes");
        Check(daguWifiC2QmiDecodeHeader(msg, n, &hdr, &tlvs, &tlvBytes) &&
                  (hdr.msgId == DAGU_WIFI_C2_QMI_WLAN_MODE_REQ),
              "with the WLAN_MODE message id");
        Check(daguWifiC2TlvFind(tlvs, tlvBytes, 0x01u, &tlv) && (tlv.len == 4u) &&
                  (daguWifiC2GetLe32(tlv.data) == 0u),
              "mode is a four-byte enum, and MISSION is 0");
    }

    /* 7. The TLV walker's three outcomes, and the result-code TLV every response carries. */
    Section("phaseC2-tlv");
    {
        UINT8 blob[64];
        DaguWifiC2Tlv tlv;
        UINTN pos = 0u;
        UINTN cursor = 0u;
        UINT16 result = 0xFFFFu;
        UINT16 error = 0xFFFFu;
        static const UINT8 kOk[4] = {0x00u, 0x00u, 0x2Au, 0x00u};
        static const UINT8 kShort[3] = {0x00u, 0x00u, 0x00u};

        CheckU32((UINT32)sizeof(DaguWifiC2Tlv), 16u, "a decoded TLV is 16 bytes");
        pos = C2Tlv(blob, pos, 0x02u, kOk, 4u);
        pos = C2Tlv(blob, pos, 0x10u, kOk, 1u);
        CheckU32(daguWifiC2TlvNext(blob, pos, &cursor, &tlv), DAGU_WIFI_C2_TLV_OK, "the first TLV walks");
        CheckU32(tlv.tag, 0x02u, "tag 2");
        CheckU32(tlv.len, 4u, "four bytes");
        CheckU32(daguWifiC2TlvNext(blob, pos, &cursor, &tlv), DAGU_WIFI_C2_TLV_OK, "then the second");
        CheckU32(tlv.tag, 0x10u, "tag 0x10");
        CheckU32(daguWifiC2TlvNext(blob, pos, &cursor, &tlv), DAGU_WIFI_C2_TLV_END,
                 "and the end of the buffer is END, not an error");

        blob[0] = 0x10u;
        daguWifiC2PutLe16(blob + 1u, 9u);
        blob[3] = 0x00u;
        cursor = 0u;
        CheckU32(daguWifiC2TlvNext(blob, 4u, &cursor, &tlv), DAGU_WIFI_C2_TLV_BAD,
                 "a length past the buffer is BAD");
        cursor = 0u;
        CheckU32(daguWifiC2TlvNext(blob, 2u, &cursor, &tlv), DAGU_WIFI_C2_TLV_BAD,
                 "and so is a tag with no length");
        cursor = 0u;
        CheckU32(daguWifiC2TlvNext(nullptr, 4u, &cursor, &tlv), DAGU_WIFI_C2_TLV_BAD, "no TLVs is BAD...");
        cursor = 0u;
        CheckU32(daguWifiC2TlvNext(blob, 4u, nullptr, &tlv), DAGU_WIFI_C2_TLV_BAD, "...or no cursor");

        pos = C2Tlv(blob, 0u, 0x02u, kOk, 4u);
        Check(daguWifiC2QmiParseResult(blob, pos, &result, &error), "the result TLV parses");
        CheckU32(result, 0u, "result 0");
        CheckU32(error, 0x2Au, "with its error code");
        pos = C2Tlv(blob, 0u, 0x02u, kShort, 3u);
        Check(!daguWifiC2QmiParseResult(blob, pos, &result, &error),
              "a three-byte result TLV is refused");
        pos = C2Tlv(blob, 0u, 0x10u, kOk, 4u);
        Check(!daguWifiC2QmiParseResult(blob, pos, &result, &error), "and a message with no result TLV");
        Check(!daguWifiC2QmiParseResult(nullptr, 0u, &result, &error), "and no TLVs");
    }

    /* 8. The record: reset, the judgement (FW_INIT_DONE, not the mission ack), and the one line. */
    Section("phaseC2-record");
    {
        DaguWifiC2Result r;
        char line[DAGU_WIFI_C2_LINE_MAX];
        char tiny[40];

        CheckU32(DAGU_WIFI_C2_STEP_IDLE, 0u, "a zeroed record has never run");
        CheckU32(DAGU_WIFI_C2_STEP_MISSION, 14u, "the mission request is step 14");
        CheckU32(DAGU_WIFI_C2_STEP_DONE, 15u, "and one past it is done");
        CheckStr(daguWifiC2StepName(DAGU_WIFI_C2_STEP_START_CHANS), "start_chan", "the step names are stable");
        CheckStr(daguWifiC2StepName(DAGU_WIFI_C2_STEP_REGDB), "regdb", "...");
        CheckStr(daguWifiC2StepName(DAGU_WIFI_C2_STEP_FW_INIT), "fw_init", "...");
        CheckStr(daguWifiC2StepName(DAGU_WIFI_C2_STEP_DONE), "done", "...");
        CheckStr(daguWifiC2StepName(99u), "?", "and an unknown step says so");
        CheckI32(DAGU_WIFI_C2_ERR_NONE, 0, "no error is 0");
        CheckI32(DAGU_WIFI_C2_ERR_QMI, -85, "the error range is C-2's own (-80..-90)");
        CheckI32(DAGU_WIFI_C2_ERR_TIMEOUT, -90, "...");

        daguWifiC2ResultReset(&r);
        CheckU32(r.stage, DAGU_WIFI_C2_STEP_IDLE, "a reset record is at idle");
        CheckI32(r.error, DAGU_WIFI_C2_ERR_NONE, "with no error");
        Check(!r.attempted && !r.arenaOk && !r.heapOk, "and nothing attempted");
        Check(!r.capOk && !r.fwInitDone && !r.missionAck && !r.m3Done, "no criterion met");
        CheckU32(r.memSegCount, 0u, "no segments");
        CheckU32((UINT32)sizeof(DaguWifiC2Result) % 8u, 0u, "the record stays 8-byte aligned");
        CheckU32((UINT32)sizeof(DaguWifiC2MemResponse), 40u, "a memory response record is 40 bytes");
        CheckU32((UINT32)sizeof(DaguWifiC2MemRequest), 12u, "a memory request record is 12 bytes");
        CheckU32((UINT32)sizeof(DaguWifiC2QmiHeader), 8u,
                 "the QMI header record is 8 bytes over a 7-byte wire");
        CheckU32((UINT32)sizeof(DaguWifiC2QrtrHeader), 32u, "the QRTR header record is 32 bytes");
        Check(!daguWifiC2Succeeded(&r), "a fresh record has not succeeded");
        Check(!daguWifiC2Succeeded(nullptr), "and neither has no record");

        r.stage = DAGU_WIFI_C2_STEP_MISSION;
        r.attempted = true;
        r.arenaOk = true;
        r.heapOk = true;
        r.arenaSegs = 1u;
        r.arenaSegBytes = 0x02000000u;
        r.cmd20 = 1u;
        r.cmd21 = 1u;
        r.qrtrHello = 1u;
        r.qrtrNode = 5u;
        r.qrtrPort = 0x6401u;
        r.qrtrInstance = 1u;
        r.qmiRx = 12u;
        r.qmiTx = 20u;
        r.memSegCount = 2u;
        r.memTotalBytes = DAGU_WIFI_C2_QMI_DDR_BYTES + DAGU_WIFI_C2_QMI_CALDB_BYTES;
        r.memSegs[0].dma = DAGU_WIFI_IOVA_BASE + 0x00800000u;
        r.memSegs[0].size = DAGU_WIFI_C2_QMI_DDR_BYTES;
        r.memSegs[0].type = 1u;
        r.memSegs[1].dma = DAGU_WIFI_IOVA_BASE + 0x00DE0000u;
        r.memSegs[1].size = DAGU_WIFI_C2_QMI_CALDB_BYTES;
        r.memSegs[1].type = 2u;
        r.capOk = true;
        r.fwVer = DAGU_WIFI_C2_FW_VERSION_EXPECTED;
        r.chipId = 0x1234u;
        r.chipFamily = 0x0Au;
        r.boardId = 0xFFu;
        r.socId = 0x1u;
        r.numMacs = 2u;
        std::strcpy(r.fwBuild, "WLAN.HSP.1.1");
        r.regdbChunks = 4u;
        r.bdfChunks = 10u;
        r.fwMemReady = true;
        r.fwInitDone = true;
        r.missionAck = true;
        r.m3Done = true;
        r.ms = 105u;

        daguWifiFormatPhaseC2Result(&r, line, sizeof(line));
        Check(std::strstr(line, "c2stg=14") != nullptr, "the line starts with the stage");
        Check(std::strstr(line, "c2err=0") != nullptr, "and the error");
        Check(std::strstr(line, "arena=1x32768K") != nullptr, "the arena shape is units x KiB");
        Check(std::strstr(line, "qrtr=5:25601") != nullptr, "the WLFW node:port, in decimal");
        Check(std::strstr(line, "hello=1") != nullptr, "the HELLO answer");
        Check(std::strstr(line, "rx=12 tx=20") != nullptr, "the packet counters");
        Check(std::strstr(line, "mem=2/7045120B") != nullptr, "the region count and its total");
        Check(std::strstr(line, "cap=1") != nullptr, "the capability step");
        Check(std::strstr(line, "fw=0x1016846e") != nullptr, "the firmware version, zero-padded to eight");
        Check(std::strstr(line, "chip=0x1234/0xa") != nullptr, "chip id and family");
        Check(std::strstr(line, "board=0xff soc=0x1 macs=2") != nullptr, "board, soc and MAC count");
        Check(std::strstr(line, "rgdb=4 bdf=10") != nullptr, "the chunk counts");
        Check(std::strstr(line, "berr=0x0") != nullptr, "and no BDF error");
        Check(std::strstr(line, "m3=1 init=1 mode=1") != nullptr, "the three completion flags");
        Check(std::strstr(line, "ms=105") != nullptr, "and the elapsed time");
        Check(std::strlen(line) < (size_t)DAGU_WIFI_C2_LINE_MAX, "the line fits its buffer");
        Check(daguWifiC2Succeeded(&r), "FW_INIT_DONE with no error is success");

        r.missionAck = false;
        Check(daguWifiC2Succeeded(&r), "and the mission ack is not part of it");
        daguWifiFormatPhaseC2Result(&r, line, sizeof(line));
        Check(std::strstr(line, "mode=0") != nullptr, "though its absence is printed");

        r.error = DAGU_WIFI_C2_ERR_MEM;
        r.fwInitDone = false;
        r.stage = DAGU_WIFI_C2_STEP_REQ_MEM;
        daguWifiFormatPhaseC2Result(&r, line, sizeof(line));
        Check(std::strstr(line, "c2stg=6") != nullptr, "a failure names the step it stopped at");
        Check(std::strstr(line, "c2err=-86") != nullptr, "and the reason");
        Check(std::strstr(line, "init=0") != nullptr, "with init=0");
        Check(!daguWifiC2Succeeded(&r), "and is not a success");

        daguWifiFormatPhaseC2Result(&r, tiny, sizeof(tiny));
        Check(std::strlen(tiny) < sizeof(tiny), "a short buffer is truncated but NUL-terminated");
        daguWifiFormatPhaseC2Result(nullptr, line, sizeof(line));
        CheckStr(line, "", "no record, no line");
    }
}

/* ---------------------------------------------------------------------------------------------
 * 12. Arena v2 and the Phase C-2 sequence.
 *
 * Two subjects, one fixture family. The first is the 64 MiB ladder: Phase B has to be able to ask a
 * booted machine for 64 MiB without ever asking for more than one 512 KiB physically-contiguous run --
 * 128 x 512 KiB, then 64 x 512 KiB against the 32 MiB floor -- and still land on its old 8 MiB arena
 * when the machine is small (which is what keeps Phase B and C-1's own tests, and their own boots,
 * exactly as they were). There is no 4 MiB rung and no 8 MiB one: a 4 MiB unit satisfies neither of
 * C-1's two shapes, and an 8 MiB run is the ask a booted 6 GiB machine no longer serves -- together
 * they are the traps this ladder was fixed to stop walking into.
 *
 * The second is the conversation itself: the fake device above plays the running firmware, and the
 * tests below drive the real daguWifiPhaseC2Run() through it. What they pin is not "it returned 0" --
 * it is the wire: which channels were started and in what order, that the Q6 heap handed the firmware
 * the arena's own bytes at 1 MiB alignment, that the regdb went out as bdf_type 4 and the ELF as
 * bdf_type 1, that m3.bin reached arena+0x700000 with its real length, and that FW_INIT_DONE -- not
 * the mission ack -- is what turns the phase green.
 */
struct PhaseC2Fixture {
    PhaseCFixture       c;      /* Phase B (v2 arena) + Phase C-1 */
    DaguWifiFirmwareSet fw;
    UINT8              *m3;
    UINT8              *bdf;
    UINT8              *regdb;
    DaguWifiC2Result    result;

    BOOL init(UINT32 arenaRequest = DAGU_WIFI_PHASEB_ARENA_V2)
    {
        if (!c.init(4352144u, arenaRequest)) {
            return false;
        }
        m3 = static_cast<UINT8 *>(std::calloc(DAGU_WIFI_C2_M3_BYTES + 16u, 1u));
        bdf = static_cast<UINT8 *>(std::calloc(DAGU_WIFI_C2_BDF_ELF_BYTES + 16u, 1u));
        regdb = static_cast<UINT8 *>(std::calloc(DAGU_WIFI_C2_REGDB_BYTES + 16u, 1u));
        if ((m3 == nullptr) || (bdf == nullptr) || (regdb == nullptr)) {
            return false;
        }
        for (UINT32 i = 0u; i < DAGU_WIFI_C2_M3_BYTES; i++) {
            m3[i] = (UINT8)(0x5Au ^ (i & 0xFFu));
        }
        /* A real ELF magic: bdf_type is sniffed from the bytes, not from the name. */
        bdf[0] = 0x7Fu;
        bdf[1] = 'E';
        bdf[2] = 'L';
        bdf[3] = 'F';
        for (UINT32 i = 4u; i < DAGU_WIFI_C2_BDF_ELF_BYTES; i++) {
            bdf[i] = (UINT8)(i & 0xFFu);
        }
        /* And the regulatory database's own magic (0x52476442, "BDgR" little-endian). */
        regdb[0] = 0x42u;
        regdb[1] = 0x64u;
        regdb[2] = 0x47u;
        regdb[3] = 0x52u;
        for (UINT32 i = 4u; i < DAGU_WIFI_C2_REGDB_BYTES; i++) {
            regdb[i] = (UINT8)(0xA5u ^ (i & 0x3Fu));
        }
        fw = c.fw;
        fw.m3 = m3;
        fw.m3Bytes = DAGU_WIFI_C2_M3_BYTES;
        fw.bdf = bdf;
        fw.bdfBytes = DAGU_WIFI_C2_BDF_ELF_BYTES;
        fw.regdb = regdb;
        fw.regdbBytes = DAGU_WIFI_C2_REGDB_BYTES;
        daguWifiC2ResultReset(&result);
        return true;
    }

    ~PhaseC2Fixture()
    {
        std::free(m3);
        std::free(bdf);
        std::free(regdb);
        m3 = bdf = regdb = nullptr;
    }

    INT32 phaseB()
    {
        return c.b.run();
    }

    INT32 phaseC1()
    {
        return daguWifiPhaseCRun(&c.b.hal, &c.b.phaseA, &c.b.result, &fw, &c.result);
    }

    /* Phase B's record, plus the one translation the old code did implicitly: an arena offset is
     * "which unit * unitBytes + where inside it", not "pa - arenaPa[0]". */
    UINT64 arenaOff(UINT64 pa) const
    {
        const DaguWifiPhaseBResult &b = c.b.result;

        for (UINT32 i = 0u; i < b.arenaSegs; i++) {
            if ((pa >= b.arenaPa[i]) && (pa < (b.arenaPa[i] + (UINT64)b.arenaPageBytes))) {
                return ((UINT64)i * b.arenaPageBytes) + (pa - b.arenaPa[i]);
            }
        }
        return 0u;
    }

    /* Hand the fake the three addresses C-2 will use, taken from the records rather than recomputed:
     * if the phase's own derivation disagreed with Phase B/C-1's, the model would be answering a
     * different endpoint and every assertion below would be about the test, not the driver. */
    VOID arm()
    {
        FakeDev &d = c.b.dev;

        /* The arena is host memory here: the volatile qualifier is the driver's promise to the device,
         * not the test's, and dropping it is what lets the fake play the endpoint. One entry per unit,
         * because the ladder's arena is not one contiguous block any more. */
        d.c2ArenaVa = c.b.result.arenaVa;
        d.c2ArenaCount = c.b.result.arenaSegs;
        d.c2ArenaSegBytes = c.b.result.arenaPageBytes;
        d.c2Base = c.b.result.dmaBase;
        /* Which unit holds C-1's context block, and where inside it: on the contiguous shape the
         * block is 5 MiB into unit 0, on the fragmented one it *is* the last unit's start. Subtracting
         * arenaPa[0] from ctxPa would only be an arena offset in the first case -- the units are not
         * adjacent in physical memory. */
        const UINT64 ctxOff = arenaOff(c.result.ctxPa);

        d.c2Ctx = c2ArenaHost(&d, ctxOff);
        d.c2CtxDma = d.c2Base + ctxOff;
        d.c2Armed = true;
        d.c2DlSlot = 0u;
        if (d.c2MemSegsAsked == 0u) {
            d.c2MemSegsAsked = 2u;
        }
        if (d.c2MemRequestBytes == 0u) {
            /* The firmware's own numbers, unless a test asked for a different request first. */
            d.c2MemRequestBytes = DAGU_WIFI_C2_QMI_DDR_BYTES;
        }
    }

    INT32 run()
    {
        arm();
        return daguWifiPhaseC2Run(&c.b.hal, &c.b.result, &c.result, &fw, &result);
    }
};

static VOID PhaseBArenaV2(VOID)
{
    /* ---- 128 x 512 KiB: the only shape the ladder asks for (and never a block above 512 KiB) -- */
    {
        /* The rung the ladder has to reach for first, and the invariant behind it: no rung may ask
         * XNU for a physically contiguous run bigger than 512 KiB. On the booted 6 GiB machine even an
         * 8 MiB (2048-page) run is gone, and every refused attempt is three DRAM passes plus up to two
         * `zone_gc()`s under the global lock -- that is `wifi.phasec2`'s hang, not a slow boot. */
        const UINT32 kTopSegs = DAGU_WIFI_ARENA_SEG_COUNT;
        const UINT32 kTopSegBytes = DAGU_WIFI_ARENA_SEG_BYTES;

        Section("phaseB-arena-v2");
        PhaseBFixture fx;

        CheckU32(kTopSegBytes, 0x00080000u, "the top rung's block is the 512 KiB window unit");
        CheckU32(kTopSegs * kTopSegBytes, DAGU_WIFI_ARENA_V2_BYTES,
                 "and 128 of them are the whole 64 MiB window");
        Check(kTopSegBytes < DAGU_WIFI_ARENA_V1_BYTES,
              "no rung asks for an 8 MiB run any more: that is the ask that never returns");
        Check(fx.init(DAGU_WIFI_PHASEB_MODE_IDENTITY, DAGU_WIFI_PHASEB_ARENA_V2), "v2 fixture");
        const INT32 rc = fx.run();
        const DaguWifiPhaseBResult &r = fx.result;

        CheckI32(rc, DAGU_WIFI_B_ERR_NONE, "a 64 MiB request succeeds on a fresh machine");
        CheckU32(r.arenaRequested, DAGU_WIFI_PHASEB_ARENA_V2, "and the record says which ladder ran");
        CheckU32(r.arenaSegs, kTopSegs, "128 physically contiguous 512 KiB blocks");
        CheckU32(r.arenaPageBytes, kTopSegBytes, "of 512 KiB each -- the block size the machine serves");
        CheckU32(r.arenaBytes, DAGU_WIFI_ARENA_V2_BYTES, "so the arena is the whole window");
        CheckU32(r.arenaRungSegs, kTopSegs, "the rung was the 128 x 512 KiB one");
        CheckU32(r.t0sz, DAGU_WIFI_PT_T0SZ_32, "0xA0000000 + 64 MiB is still below 4 GiB");
        CheckU32(fx.dev.dmaAllocCount, DAGU_WIFI_PT_POOL_TABLES + kTopSegs,
                 "the pool's pages plus one block per unit, and nothing else");
        CheckU64(r.dmaBase, DAGU_WIFI_IOVA_BASE, "the device window is still 0xA0000000");
        CheckU64(r.msiSinkPa,
                 r.arenaPa[kTopSegs - 1u] + kTopSegBytes - DAGU_WIFI_MSI_SINK_BYTES,
                 "the MSI sink is the last unit's last page");
        /* The map has to reach the last page, not just the first: 64 MiB is 32 L3 tables over 128
         * separate 512 KiB runs, and a builder that stopped after the v1 arena's four -- or that
         * assumed the units were adjacent -- would pass every earlier test. */
        Check(windowLeafOk(fx.dev, DAGU_WIFI_IOVA_BASE, r.arenaPa[0]),
              "the window's first page translates to the arena's first page");
        Check(windowLeafOk(fx.dev,
                           DAGU_WIFI_IOVA_BASE + DAGU_WIFI_ARENA_V2_BYTES - DAGU_WIFI_PT_PAGE_BYTES,
                           r.arenaPa[kTopSegs - 1u] + kTopSegBytes - DAGU_WIFI_PT_PAGE_BYTES),
              "and its 64 MiB mark translates to the last unit's, so the whole window is mapped");
        Check(windowMapCoversArena(fx.dev, r),
              "every page of every unit is mapped to the physical page behind it");
    }

    /* ---- Phase C-1 inside the 64 MiB arena: the fragmented shape, 128 x 512 KiB ------------- */
    {
        Section("phaseB-arena-v2-phasec");
        PhaseC2Fixture fx;

        Check(fx.init(), "C-1 on v2 fixture");
        if (fx.c.b.dev.mem[0] == nullptr) {
            return;
        }
        CheckI32(fx.phaseB(), DAGU_WIFI_B_ERR_NONE, "the v2 arena is a Phase B success");
        CheckI32(fx.phaseC1(), DAGU_WIFI_C_ERR_NONE, "and Phase C-1 still completes inside it");
        const DaguWifiPhaseCResult &c = fx.c.result;
        const DaguWifiPhaseBResult &b = fx.c.b.result;

        CheckU32(c.stage, DAGU_WIFI_C_STAGE_DONE, "C-1 reached its last stage");
        CheckU32(c.segCount, 9u, "the image is still nine 512 KiB segments");
        CheckU32(c.execEnv, DAGU_WIFI_BHI_EE_AMSS, "and the SBL booted AMSS");
        /* The 512 KiB shape is C-1's *second* shape: the image takes units 0..8 verbatim and the meta
         * block takes the last unit (unit 127), not byte 5 MiB of unit 0. */
        CheckU32(b.arenaPageBytes, DAGU_WIFI_ARENA_SEG_BYTES, "the arena is 512 KiB units");
        CheckU64(c.tablePa, b.arenaPa[b.arenaSegs - 1u],
                 "the BHIe vector table is the last unit's start: the fragmented shape C-1 has for 512 KiB");
        CheckU64(c.ctxPa, c.tablePa + DAGU_WIFI_C_META_CTX_OFF, "with the context block 64 KiB past it");
        CheckU64(c.sinkPa,
                 b.arenaPa[b.arenaSegs - 1u] + b.arenaPageBytes - DAGU_WIFI_MSI_SINK_BYTES,
                 "and the MSI sink is the arena's last page, as Phase B armed it");
    }

    /* ---- the ladder: every rung the machine can still serve -------------------------------- */
    {
        /* Every rung asks for the same 512 KiB block; only how *many* it asks for changes. So what the
         * machine's free memory decides is how many units the run may keep live at once:
         *   128 -> the top rung, a complete 64 MiB arena
         *    64 -> the 32 MiB floor rung (C-2's own DAGU_WIFI_C2_ARENA_MIN_BYTES)
         *    16 -> the v1 tail: Phase B and C-1 still work, and it is C-2 that refuses afterwards
         * The live-block knob is the one that makes a rung fail *after* getting partway, which is the
         * release-then-retry path the ladder depends on. */
        static const UINT32 kLive[] = {DAGU_WIFI_PT_POOL_TABLES + DAGU_WIFI_ARENA_SEG_COUNT,
                                      DAGU_WIFI_PT_POOL_TABLES + 64u,
                                      DAGU_WIFI_PT_POOL_TABLES + 16u};
        static const UINT32 kSegs[] = {DAGU_WIFI_ARENA_SEG_COUNT, 64u, 16u};
        static const UINT32 kBytes[] = {DAGU_WIFI_ARENA_V2_BYTES, DAGU_WIFI_ARENA_V2_MIN_BYTES,
                                        DAGU_WIFI_ARENA_V1_BYTES};

        Section("phaseB-arena-v2-ladder");
        for (UINT32 i = 0u; i < 3u; i++) {
            PhaseBFixture fx;
            char what[112];

            Check(fx.init(DAGU_WIFI_PHASEB_MODE_IDENTITY, DAGU_WIFI_PHASEB_ARENA_V2), "ladder fixture");
            if (fx.dev.mem[0] == nullptr) {
                return;
            }
            fx.dev.dmaMaxLive = kLive[i];
            const INT32 rc = fx.run();

            std::snprintf(what, sizeof(what),
                          "a machine that can hold %u units still finishes Phase B",
                          (unsigned)kSegs[i]);
            CheckI32(rc, DAGU_WIFI_B_ERR_NONE, what);
            CheckU32(fx.result.arenaSegs, kSegs[i], "on the rung the machine can serve");
            CheckU32(fx.result.arenaPageBytes, DAGU_WIFI_ARENA_SEG_BYTES, "always 512 KiB blocks");
            CheckU32(fx.result.arenaBytes, kBytes[i], "and the total that rung promises");
            CheckU32(fx.result.arenaRungSegs, kSegs[i], "the balloc line's denominator is that rung");
        }
    }

    /* ---- 128 x 512 KiB: the v2 ladder's top (and only) block size ------------------------- */
    {
        Section("phaseB-arena-v2-units");
        PhaseBFixture fx;

        Check(fx.init(DAGU_WIFI_PHASEB_MODE_IDENTITY, DAGU_WIFI_PHASEB_ARENA_V2), "unit fixture");
        fx.dev.dmaMaxBlock = DAGU_WIFI_ARENA_SEG_BYTES;
        const INT32 rc = fx.run();
        const DaguWifiPhaseBResult &r = fx.result;

        CheckI32(rc, DAGU_WIFI_B_ERR_NONE, "128 x 512 KiB is a 64 MiB arena too");
        CheckU32(r.arenaSegs, DAGU_WIFI_ARENA_SEG_COUNT, "all 128 units");
        CheckU32(r.arenaPageBytes, DAGU_WIFI_ARENA_SEG_BYTES, "512 KiB each");
        CheckU32(r.arenaBytes, DAGU_WIFI_ARENA_V2_BYTES, "64 MiB in total");
        CheckU32(fx.dev.dmaAllocCount, DAGU_WIFI_PT_POOL_TABLES + DAGU_WIFI_ARENA_SEG_COUNT,
                 "the pool's pages plus 128 units");
    }

    /* ---- the tail: a machine that can only serve the old 8 MiB ----------------------------- */
    {
        Section("phaseB-arena-v2-tail");
        PhaseBFixture fx;

        Check(fx.init(DAGU_WIFI_PHASEB_MODE_IDENTITY, DAGU_WIFI_PHASEB_ARENA_V2), "small fixture");
        fx.dev.dmaMaxBlock = DAGU_WIFI_ARENA_SEG_BYTES;
        fx.dev.dmaMaxLive = DAGU_WIFI_PT_POOL_TABLES + kV1ArenaSegs;
        const INT32 rc = fx.run();
        const DaguWifiPhaseBResult &r = fx.result;

        CheckI32(rc, DAGU_WIFI_B_ERR_NONE,
                 "a 64 MiB request on an 8 MiB machine still finishes Phase B");
        CheckU32(r.arenaSegs, kV1ArenaSegs, "on the v1 arena: 16 x 512 KiB");
        CheckU32(r.arenaBytes, DAGU_WIFI_ARENA_V1_BYTES, "8 MiB in total");
        CheckU32(r.arenaRequested, DAGU_WIFI_PHASEB_ARENA_V2,
                 "even though the request was v2: the record keeps the two apart");
        CheckU32(r.arenaRungSegs, kV1ArenaSegs, "and the balloc line's denominator is that rung");
        /* C-1 must still be able to plan in it -- that is the whole point of the tail. */
        DaguWifiArenaPlan plan;

        Check(daguWifiArenaPlanBuild(&r, 4352144u, &plan), "and Phase C-1 can still plan in it");
    }

    /* ---- the 8 MiB default is untouched ---------------------------------------------------- */
    {
        Section("phaseB-arena-v1-default");
        PhaseBFixture fx;

        Check(fx.init(), "default fixture");
        const INT32 rc = fx.run();

        CheckI32(rc, DAGU_WIFI_B_ERR_NONE, "no request means the v1 arena, and it still works");
        CheckU32(fx.result.arenaRequested, DAGU_WIFI_PHASEB_ARENA_DEFAULT, "which the record names");
        CheckU32(fx.result.arenaPageBytes, DAGU_WIFI_DMA_BYTES, "one 8 MiB block");
        CheckU32(fx.result.arenaSegs, 1u, "as one segment");
    }

    /* ---- the console argument --------------------------------------------------------------- */
    {
        Section("phaseB-arena-arg");
        CheckU32(daguWifiPhaseBArenaFromCommand("wifi.phaseb"), DAGU_WIFI_PHASEB_ARENA_DEFAULT,
                 "a bare command keeps the 8 MiB arena");
        CheckU32(daguWifiPhaseBArenaFromCommand("wifi.phaseb b2"), DAGU_WIFI_PHASEB_ARENA_DEFAULT,
                 "and so does the mode alone: v2 is never inferred");
        CheckU32(daguWifiPhaseBArenaFromCommand("wifi.phaseb b2 v2"), DAGU_WIFI_PHASEB_ARENA_V2,
                 "the third token asks for 64 MiB");
        CheckU32(daguWifiPhaseBArenaFromCommand("wifi.phaseb v2 b2"), DAGU_WIFI_PHASEB_ARENA_V2,
                 "in any position");
        CheckU32(daguWifiPhaseBArenaFromCommand("wifi.phaseb b2 64m"), DAGU_WIFI_PHASEB_ARENA_V2,
                 "and spelled either way");
        CheckU32(daguWifiPhaseBArenaFromCommand("wifi.phaseb b2 64mb"), DAGU_WIFI_PHASEB_ARENA_DEFAULT,
                 "a token that merely starts with one is not it");
        CheckU32(daguWifiPhaseBArenaFromCommand(nullptr), DAGU_WIFI_PHASEB_ARENA_DEFAULT,
                 "no line, no request");
    }
}

static VOID PhaseC2Decide(VOID)
{
    Section("phaseC2-decide");

    PhaseC2Fixture fx;

    Check(fx.init(), "C-2 decision fixture");
    if (fx.c.b.dev.mem[0] == nullptr) {
        return;
    }
    CheckI32(fx.phaseB(), DAGU_WIFI_B_ERR_NONE, "Phase B (v2 arena) first");
    CheckU32(fx.c.b.result.arenaSegs, DAGU_WIFI_ARENA_SEG_COUNT,
             "with the 64 MiB arena as 128 x 512 KiB");
    CheckI32(fx.phaseC1(), DAGU_WIFI_C_ERR_NONE, "then Phase C-1");
    CheckU32(fx.c.result.execEnv, DAGU_WIFI_BHI_EE_AMSS, "the firmware is at AMSS");

    /* Nulls and an incomplete HAL: the argument contract, before anything else. */
    CheckI32(daguWifiPhaseC2Run(nullptr, &fx.c.b.result, &fx.c.result, &fx.fw, &fx.result),
             DAGU_WIFI_C2_ERR_ARG, "no HAL is -80");
    CheckI32(daguWifiPhaseC2Run(&fx.c.b.hal, nullptr, &fx.c.result, &fx.fw, &fx.result),
             DAGU_WIFI_C2_ERR_ARG, "no Phase B record is -80");
    CheckI32(daguWifiPhaseC2Run(&fx.c.b.hal, &fx.c.b.result, nullptr, &fx.fw, &fx.result),
             DAGU_WIFI_C2_ERR_ARG, "no Phase C-1 record is -80");
    CheckI32(daguWifiPhaseC2Run(&fx.c.b.hal, &fx.c.b.result, &fx.c.result, nullptr, &fx.result),
             DAGU_WIFI_C2_ERR_ARG, "no firmware set is -80");
    CheckI32(daguWifiPhaseC2Run(&fx.c.b.hal, &fx.c.b.result, &fx.c.result, &fx.fw, nullptr),
             DAGU_WIFI_C2_ERR_ARG, "no record is -80");

    /* The gate: C-1's record is the only permission C-2 has. */
    {
        DaguWifiPhaseCResult c = fx.c.result;

        c.attempted = false;
        CheckI32(daguWifiPhaseC2Run(&fx.c.b.hal, &fx.c.b.result, &c, &fx.fw, &fx.result),
                 DAGU_WIFI_C2_ERR_GATE, "C-1 never ran: -81");
        c = fx.c.result;
        c.error = DAGU_WIFI_C_ERR_BHIE;
        CheckI32(daguWifiPhaseC2Run(&fx.c.b.hal, &fx.c.b.result, &c, &fx.fw, &fx.result),
                 DAGU_WIFI_C2_ERR_GATE, "C-1 failed: -81");
        c = fx.c.result;
        c.execEnv = DAGU_WIFI_BHI_EE_SBL;
        CheckI32(daguWifiPhaseC2Run(&fx.c.b.hal, &fx.c.b.result, &c, &fx.fw, &fx.result),
                 DAGU_WIFI_C2_ERR_GATE, "and a firmware still in the SBL is -81");
        CheckU32(fx.result.stage, DAGU_WIFI_C2_STEP_IDLE, "a gate refusal touches no step");
        Check(!fx.result.arenaOk, "and does not claim the arena");
    }

    /* A C-1 record whose context block disagrees with the plan is refused: C-2 writes *into* that
     * block, so the two derivations have to be the same arithmetic. */
    {
        DaguWifiPhaseCResult c = fx.c.result;

        c.ctxPa += 0x1000u;
        CheckI32(daguWifiPhaseC2Run(&fx.c.b.hal, &fx.c.b.result, &c, &fx.fw, &fx.result),
                 DAGU_WIFI_C2_ERR_ARENA, "a context block the plan does not derive is -82");
        CheckU32(fx.c.b.dev.c2CmdCompletions, 0u, "and no doorbell was rung for it");
    }

    /* An 8 MiB arena is the shape Phase B and C-1 have always used and C-2 cannot live in. */
    {
        PhaseC2Fixture small;

        Check(small.init(DAGU_WIFI_PHASEB_ARENA_DEFAULT), "8 MiB fixture");
        if (small.c.b.dev.mem[0] == nullptr) {
            return;
        }
        CheckI32(small.phaseB(), DAGU_WIFI_B_ERR_NONE, "Phase B on the v1 arena");
        CheckI32(small.phaseC1(), DAGU_WIFI_C_ERR_NONE, "Phase C-1 on it too, as before");
        const INT32 rc = small.run();

        CheckI32(rc, DAGU_WIFI_C2_ERR_ARENA, "C-2 refuses an 8 MiB arena with -82");
        CheckU32(small.result.arenaSegs, 1u, "the record still says what it was given");
        CheckU32(small.result.arenaSegBytes, DAGU_WIFI_ARENA_V1_BYTES, "8 MiB");
        Check(!small.result.arenaOk, "and that the arena was not accepted");
        CheckU32(small.c.b.dev.c2CmdCompletions, 0u, "not one doorbell was rung");
    }

    /* The heap's own refusals, as a unit: the two regions this board asks for fit, a third does not. */
    {
        DaguWifiC2Q6Heap heap;
        UINT64 off = 0u;
        UINT64 dma = 0u;

        Check(daguWifiC2Q6HeapInit(&heap, 1u, DAGU_WIFI_C2_ARENA_BYTES, DAGU_WIFI_IOVA_BASE),
              "a 64 MiB Q6 heap initialises");
        CheckU32(daguWifiC2Q6Alloc(&heap, DAGU_WIFI_C2_QMI_DDR_BYTES, &off, &dma),
                 DAGU_WIFI_C2_ALLOC_OK, "the DDR region allocates");
        CheckU64(off, DAGU_WIFI_C2_HEAP_OFF, "at the heap's base, 8 MiB into the arena");
        CheckU64(dma, DAGU_WIFI_IOVA_BASE + DAGU_WIFI_C2_HEAP_OFF, "which the firmware sees as 0xA0800000");
        CheckU32(off % DAGU_WIFI_C2_ALLOC_BIG_ALIGN, 0u, "1 MiB aligned");
        CheckU32(daguWifiC2Q6Alloc(&heap, DAGU_WIFI_C2_QMI_CALDB_BYTES, &off, &dma),
                 DAGU_WIFI_C2_ALLOC_OK, "then the CALDB region");
        CheckU32(off % DAGU_WIFI_C2_ALLOC_SMALL_ALIGN, 0u, "64 KiB aligned, the measured small value");
        CheckU64(heap.allocated, (UINT64)DAGU_WIFI_C2_QMI_DDR_BYTES + DAGU_WIFI_C2_QMI_CALDB_BYTES,
                 "and the cursor moved by exactly the two sizes");
        CheckU32(daguWifiC2Q6Alloc(&heap, DAGU_WIFI_C2_HEAP_BYTES, &off, &dma),
                 DAGU_WIFI_C2_ALLOC_ERR_ROOM, "a request past the arena is refused, not truncated");
    }
}

static VOID PhaseC2HappyPath(VOID)
{
    Section("phaseC2-happy");

    PhaseC2Fixture fx;

    Check(fx.init(), "C-2 happy fixture");
    if (fx.c.b.dev.mem[0] == nullptr) {
        return;
    }
    CheckI32(fx.phaseB(), DAGU_WIFI_B_ERR_NONE, "Phase B with the 64 MiB arena");
    CheckI32(fx.phaseC1(), DAGU_WIFI_C_ERR_NONE, "Phase C-1");
    /* Dirty the memory the firmware is about to be given, before C-2 runs. This is the only way to test
     * step 7's zeroing: Phase B zeroes the arena, so on a fresh boot a driver that forgot to do it would
     * still read back zero and pass. The bytes are *not* zero after a warm hand-off, which is exactly the
     * case the reference's memset exists for (J716fWcnProbe.cpp:2727-2731). */
    {
        const DaguWifiPhaseBResult &b = fx.c.b.result;
        const UINT64 segBytes = (UINT64)b.arenaPageBytes;
        const UINT64 start[2] = { (UINT64)DAGU_WIFI_C2_HEAP_OFF,
                                  (UINT64)DAGU_WIFI_C2_HEAP_OFF + DAGU_WIFI_C2_QMI_DDR_BYTES };
        const UINT32 size[2] = { DAGU_WIFI_C2_QMI_DDR_BYTES, DAGU_WIFI_C2_QMI_CALDB_BYTES };

        for (UINT32 k = 0u; k < 2u; k++) {
            UINT64 at = start[k];
            const UINT64 end = start[k] + size[k];

            while (at < end) {
                const UINT64 unit = at / segBytes;
                const UINT64 unitEnd = (unit + 1u) * segBytes;
                const UINT64 stop = (end < unitEnd) ? end : unitEnd;
                UINT8 *bytes = reinterpret_cast<UINT8 *>(
                    const_cast<UINT32 *>(const_cast<const volatile UINT32 *>(b.arenaVa[unit])));
                UINT8 *inUnit = bytes + (at - (unit * segBytes));

                for (UINT64 i = 0u; i < (stop - at); i++) {
                    inUnit[i] = 0xA5u;
                }
                at = stop;
            }
        }
        CheckU32(*arenaByteAt(fx.c.b.result, DAGU_WIFI_C2_HEAP_OFF), 0xA5u,
                 "the Q6 DDR was dirtied before the hand-over");
        CheckU32(*arenaByteAt(fx.c.b.result,
                              DAGU_WIFI_C2_HEAP_OFF + DAGU_WIFI_C2_QMI_DDR_BYTES + 12345u),
                 0xA5u, "and so was the CALDB region");
    }
    const INT32 rc = fx.run();
    const DaguWifiC2Result &r = fx.result;

    CheckI32(rc, DAGU_WIFI_C2_ERR_NONE, "C-2 returns 0");
    CheckU32(r.stage, DAGU_WIFI_C2_STEP_DONE, "the stage is done");
    Check(r.attempted, "the run was attempted");
    Check(r.arenaOk, "the arena is the v2 shape");
    Check(r.heapOk, "the Q6 heap initialised");
    Check(r.fwInitDone, "FW_INIT_DONE arrived: the C-2 criterion");
    Check(r.missionAck, "and the mission request was acked (the bonus)");
    Check(r.fwMemReady, "FW_MEM_READY_IND arrived before the CAP");
    Check(daguWifiC2Succeeded(&r), "which makes the record a success");

    /* Step 1: both IPCR channels were started, and the completions came off ER0. */
    CheckU32(r.cmd20, DAGU_WIFI_C2_MHI_EV_CC_SUCCESS, "START_CHAN on Ch20 completed with CC_SUCCESS");
    CheckU32(r.cmd21, DAGU_WIFI_C2_MHI_EV_CC_SUCCESS, "and so did Ch21");
    CheckU32(fx.c.b.dev.c2CmdCompletions, 2u, "the endpoint answered exactly two commands");

    /* Step 3: the QRTR server. */
    CheckU32(r.qrtrNode, C2_QLFW_NODE, "the WLFW server announced node 2");
    CheckU32(r.qrtrPort, C2_QLFW_PORT, "and port 0x1000");
    CheckU32(r.qrtrInstance, 0u, "instance 0");
    CheckU32(r.qrtrHello, 1u, "the endpoint's HELLO was answered exactly once");
    Check(r.qmiTx > 5u, "several QRTR packets went out");
    Check(r.qmiRx > 5u, "and several arrived");

    /* Steps 6/7: the Q6 heap answered with the arena's own bytes. */
    CheckU32(r.memSegCount, 2u, "the firmware asked for two regions");
    CheckU64(r.memTotalBytes,
             (UINT64)DAGU_WIFI_C2_QMI_DDR_BYTES + DAGU_WIFI_C2_QMI_CALDB_BYTES,
             "and the total is the two sizes the design measured");
    CheckU32(fx.c.b.dev.c2MemCount, 2u, "both addresses reached the wire");
    CheckU64(fx.c.b.dev.c2MemAddr[0], DAGU_WIFI_IOVA_BASE + DAGU_WIFI_C2_HEAP_OFF,
             "the DDR region is the arena's byte 8 MiB");
    CheckU64(r.memSegs[0].off, DAGU_WIFI_C2_HEAP_OFF, "and the record says so in arena bytes");
    CheckU64(r.memSegs[1].off, DAGU_WIFI_C2_HEAP_OFF + DAGU_WIFI_C2_QMI_DDR_BYTES,
             "the CALDB region follows it");
    CheckU32(r.memSegs[0].type, 0u, "type 0 is the DDR region");
    CheckU32(r.memSegs[1].type, 1u, "type 1 is the calibration database");
    /* Step 7's last duty: the two regions were handed over zeroed and cleaned, not left as the host found
     * them. `memZeroed` is the driver's own evidence that it walked both regions -- and the byte scan is
     * the assertion that cannot be satisfied by a counter going up. */
    CheckU64((UINT64)r.memZeroed,
             (UINT64)DAGU_WIFI_C2_QMI_DDR_BYTES + DAGU_WIFI_C2_QMI_CALDB_BYTES,
             "C-2 zeroed and cleaned every byte of both regions at hand-out");
    {
        const DaguWifiPhaseBResult &b = fx.c.b.result;
        const UINT64 segBytes = (UINT64)b.arenaPageBytes;
        const UINT64 start[2] = { (UINT64)DAGU_WIFI_C2_HEAP_OFF,
                                  (UINT64)DAGU_WIFI_C2_HEAP_OFF + DAGU_WIFI_C2_QMI_DDR_BYTES };
        const UINT32 size[2] = { DAGU_WIFI_C2_QMI_DDR_BYTES, DAGU_WIFI_C2_QMI_CALDB_BYTES };
        UINT64 dirty = 0u;

        for (UINT32 k = 0u; k < 2u; k++) {
            UINT64 at = start[k];
            const UINT64 end = start[k] + size[k];

            while (at < end) {
                const UINT64 unit = at / segBytes;
                const UINT64 unitEnd = (unit + 1u) * segBytes;
                const UINT64 stop = (end < unitEnd) ? end : unitEnd;
                const UINT8 *inUnit = arenaByteAt(b, at);

                if (inUnit == nullptr) {
                    ++dirty;
                } else {
                    for (UINT64 i = 0u; i < (stop - at); i++) {
                        if (inUnit[i] != 0u) {
                            ++dirty;
                        }
                    }
                }
                at = stop;
            }
        }
        CheckU64(dirty, 0u, "and the firmware's DDR really reads back zero, byte for byte");
    }
    /* The counters that make a stalled console line readable. */
    CheckU32(r.confirmRx, 0u, "the modelled endpoint never asked for a RESUME_TX");
    CheckU32(r.resumeTx, 0u, "so none was sent");
    Check(r.qrtrRx > r.qmiRx, "qrx counts the QRTR packets rx does not: HELLO and NEW_SERVER at least");
    CheckU32(r.qrtrRx, fx.c.b.dev.c2TxEvents,
             "and it counts every packet the endpoint posted -- a shortfall is a packet this driver lost");
    CheckU32(r.qrtrTx, r.qmiTx + 2u, "qtx counts the HELLO and its reply, which tx does not");
    CheckU32(r.respMsg, DAGU_WIFI_C2_QMI_WLAN_MODE_REQ,
             "rmsg names the last message the firmware sent: the mission-mode answer");

    /* Step 9: the CAP numbers. */
    Check(r.capOk, "CAP_RESP parsed");
    CheckU32(r.fwVer, DAGU_WIFI_C2_FW_VERSION_EXPECTED, "fw_version is this board's");
    CheckU32(r.chipId, 0x00100100u, "chip_id");
    CheckU32(r.chipFamily, 2u, "chip_family");
    CheckU32(r.boardId, 0xFFu, "board_id");
    CheckU32(r.socId, 0x123u, "soc_id");
    CheckU32(r.numMacs, 2u, "num_macs");
    Check(std::strcmp(r.fwBuild, "DAGU-C2-TEST") == 0, "and the build id came through as a QMI string");

    /* Steps 10/11: regdb first (bdf_type 4), then the ELF (bdf_type 1). */
    CheckU32(r.regdbChunks, DAGU_WIFI_C2_REGDB_BYTES / DAGU_WIFI_C2_QMI_BDF_CHUNK_BYTES + 1u,
             "the regdb is four chunks");
    CheckU32(r.bdfChunks, (DAGU_WIFI_C2_BDF_ELF_BYTES + DAGU_WIFI_C2_QMI_BDF_CHUNK_BYTES - 1u) /
                              DAGU_WIFI_C2_QMI_BDF_CHUNK_BYTES,
             "and the BDF is ten");
    CheckU32(r.bdfErr, 0u, "no chunk was refused");
    CheckU32(fx.c.b.dev.c2BdfTypeSeen[0], DAGU_WIFI_C2_QMI_BDF_TYPE_ELF,
             "the first file went out as bdf_type 1 (ELF)");
    CheckU32(fx.c.b.dev.c2BdfTypeSeen[1], DAGU_WIFI_C2_QMI_BDF_TYPE_REGDB,
             "and the second as bdf_type 4 (REGDB)");
    CheckU32(fx.c.b.dev.c2BdfChunks, r.regdbChunks + r.bdfChunks, "the endpoint saw every chunk");

    /* Step 9 of the header's order (12 in the design's): m3.bin at arena+0x700000. */
    Check(r.m3Done, "the m3 message was built and sent");
    Check(!r.m3Done || (r.m3Err == 0u), "with no refusal");
    CheckU64(fx.c.b.dev.c2M3Addr, DAGU_WIFI_IOVA_BASE + DAGU_WIFI_C2_M3_OFF,
             "m3.bin's device address is the arena's byte 7 MiB");
    CheckU32(fx.c.b.dev.c2M3Bytes, DAGU_WIFI_C2_M3_BYTES, "with the image's real length");
    {
        const DaguWifiPhaseBResult &b = fx.c.b.result;
        /* 7 MiB is unit 14 of the 512 KiB shape, so the host view has to come from that unit -- this
         * is the assertion the old `arenaVa[0] + 0x700000` made only while the whole arena was unit 0. */
        const UINT8 *m3 = arenaByteAt(b, DAGU_WIFI_C2_M3_OFF);

        Check(m3 != nullptr, "the arena is still mapped");
        if (m3 != nullptr) {
            CheckU32(m3[0], 0x5Au, "and m3.bin's first byte is really there");
            CheckU32(m3[DAGU_WIFI_C2_M3_BYTES - 1u],
                     (UINT8)(0x5Au ^ ((DAGU_WIFI_C2_M3_BYTES - 1u) & 0xFFu)),
                     "and its last, so the copy is the image and not a prefix");
        }
    }

    /* Step 14: the mission request. */
    CheckU32(fx.c.b.dev.c2Mode, DAGU_WIFI_C2_QMI_MODE_MISSION, "WLAN_MODE_REQ asked for MISSION (0)");
    CheckU32(r.missionErr, 0u, "and the firmware did not refuse it");
    CheckU32(fx.c.b.dev.c2MemSegsAsked, 2u, "the endpoint asked for two regions, as modelled");

    /* The line, and the two numbers a console reader takes from it. */
    {
        char line[DAGU_WIFI_C2_LINE_MAX];

        daguWifiFormatPhaseC2Result(&r, line, sizeof(line));
        Check(std::strstr(line, "c2stg=15") != nullptr, "the line names the final step");
        Check(std::strstr(line, "c2err=0") != nullptr, "and no error");
        Check(std::strstr(line, "init=1") != nullptr, "init=1 is the criterion");
        Check(std::strstr(line, "mode=1") != nullptr, "mode=1 is the bonus");
        Check(std::strstr(line, "qrtr=2:4096") != nullptr, "the server is on the line");
        Check(std::strstr(line, "rgdb=4") != nullptr, "with the regdb chunk count");
        Check(std::strstr(line, "bdf=10") != nullptr, "and the BDF's");
        Check(strlen(line) < DAGU_WIFI_C2_LINE_MAX, "and it fits its buffer");
    }
    /* The elapsed time is the HAL's own tick count: a run that never slept would report 0 ms, which on
     * a real boot would mean the loop never ran. */
    Check(r.ms > 0u, "the phase really spent time in its 5 ms loop");
    Check(!fx.c.b.dev.overflow, "the event log did not overflow");
}

/* Steps 7 and 9's two wire-level duties that the happy path cannot show, because the modelled endpoint
 * never exercises them: the Q6 regions have to be handed over zeroed (dirtied here first), and *every*
 * confirm_rx DATA packet has to be acked -- including one addressed to a port this driver does not own. */
static VOID PhaseC2Handover(VOID)
{
    /* ---- flow control: a confirm_rx packet to somebody else is still owed a RESUME_TX ---------- */
    {
        Section("phaseC2-confirm-rx");
        PhaseC2Fixture fx;

        Check(fx.init(), "flow-control fixture");
        if (fx.c.b.dev.mem[0] == nullptr) {
            return;
        }
        CheckI32(fx.phaseB(), DAGU_WIFI_B_ERR_NONE, "Phase B");
        CheckI32(fx.phaseC1(), DAGU_WIFI_C_ERR_NONE, "Phase C-1");
        fx.c.b.dev.c2ForeignConfirmRx = true;
        const INT32 rc = fx.run();
        const DaguWifiC2Result &r = fx.result;

        CheckI32(rc, DAGU_WIFI_C2_ERR_NONE,
                 "the handshake still completes with a confirm_rx packet for another client");
        CheckU32(r.confirmRx, 1u, "one DATA packet arrived with confirm_rx set");
        CheckU32(r.resumeTx, 1u, "and exactly one RESUME_TX went back");
        Check(r.confirmRx == r.resumeTx,
              "no TX credit was leaked: the endpoint asked once and was acked once");
        CheckU32(fx.c.b.dev.c2ResumeTxCount, 1u, "the endpoint saw the ack on Ch20");
        CheckU32(fx.c.b.dev.c2ResumeSrcPort, 0x4002u,
                 "its source is the port the packet was addressed to, which is the port that owed the ack");
        CheckU32(fx.c.b.dev.c2ResumeDstPort, C2_QLFW_PORT,
                 "and it is addressed back to the sender, not to the driver's own port");
    }

    /* ---- CAP_RESP's build id, in the reference's unprefixed spelling --------------------------- */
    {
        Section("phaseC2-buildid-raw");
        PhaseC2Fixture fx;

        Check(fx.init(), "raw-build-id fixture");
        if (fx.c.b.dev.mem[0] == nullptr) {
            return;
        }
        CheckI32(fx.phaseB(), DAGU_WIFI_B_ERR_NONE, "Phase B");
        CheckI32(fx.phaseC1(), DAGU_WIFI_C_ERR_NONE, "Phase C-1");
        fx.c.b.dev.c2RawBuildId = true;
        const INT32 rc = fx.run();
        const DaguWifiC2Result &r = fx.result;

        CheckI32(rc, DAGU_WIFI_C2_ERR_NONE, "C-2 returns 0");
        Check(r.capOk, "CAP_RESP parsed");
        Check(std::strcmp(r.fwBuild, "DAGU-C2-TEST") == 0,
              "a build id with no QMI_STRING prefix reads the same as one with it");
        CheckU32(r.fwVer, DAGU_WIFI_C2_FW_VERSION_EXPECTED,
                 "and the rest of CAP_RESP is unaffected by the spelling");
    }
}

static VOID PhaseC2Refusals(VOID)
{
    /* ---- no HELLO answer: the QRTR timeout ------------------------------------------------ */
    {
        Section("phaseC2-no-hello");
        PhaseC2Fixture fx;

        Check(fx.init(), "no-hello fixture");
        if (fx.c.b.dev.mem[0] == nullptr) {
            return;
        }
        CheckI32(fx.phaseB(), DAGU_WIFI_B_ERR_NONE, "Phase B");
        CheckI32(fx.phaseC1(), DAGU_WIFI_C_ERR_NONE, "Phase C-1");
        fx.c.b.dev.c2NoHello = true;
        const INT32 rc = fx.run();

        CheckI32(rc, DAGU_WIFI_C2_ERR_QRTR, "an endpoint that never answers HELLO is -84");
        CheckU32(fx.result.stage, DAGU_WIFI_C2_STEP_HELLO, "at the HELLO step");
        CheckU32(fx.result.cmd20, DAGU_WIFI_C2_MHI_EV_CC_SUCCESS, "after both channels started");
        CheckU32(fx.result.cmd21, DAGU_WIFI_C2_MHI_EV_CC_SUCCESS, "so the failure is QRTR, not MHI");
        CheckU32(fx.result.qrtrPort, 0u, "no server was ever announced");
        Check(!fx.result.fwInitDone, "and nothing claimed init");
    }

    /* ---- HELLO answered, no WLFW server: the other QRTR timeout --------------------------- */
    {
        Section("phaseC2-no-server");
        PhaseC2Fixture fx;

        Check(fx.init(), "no-server fixture");
        if (fx.c.b.dev.mem[0] == nullptr) {
            return;
        }
        CheckI32(fx.phaseB(), DAGU_WIFI_B_ERR_NONE, "Phase B");
        CheckI32(fx.phaseC1(), DAGU_WIFI_C_ERR_NONE, "Phase C-1");
        fx.c.b.dev.c2NoNewServer = true;
        const INT32 rc = fx.run();

        CheckI32(rc, DAGU_WIFI_C2_ERR_QRTR, "a HELLO with no service 0x45 is -84 too");
        CheckU32(fx.result.qrtrHello, 1u, "the HELLO was answered");
        CheckU32(fx.result.qrtrPort, 0u, "but no server");
        CheckU32(fx.result.stage, DAGU_WIFI_C2_STEP_HELLO, "so the stage stays at the HELLO handshake");
    }

    /* ---- a refused IND_REGISTER ----------------------------------------------------------- */
    {
        Section("phaseC2-ind-reg-refused");
        PhaseC2Fixture fx;

        Check(fx.init(), "refusal fixture");
        if (fx.c.b.dev.mem[0] == nullptr) {
            return;
        }
        CheckI32(fx.phaseB(), DAGU_WIFI_B_ERR_NONE, "Phase B");
        CheckI32(fx.phaseC1(), DAGU_WIFI_C_ERR_NONE, "Phase C-1");
        fx.c.b.dev.c2QmiRefuseIndReg = true;
        const INT32 rc = fx.run();

        CheckI32(rc, DAGU_WIFI_C2_ERR_QMI, "a refused IND_REGISTER is -85");
        CheckU32(fx.result.stage, DAGU_WIFI_C2_STEP_IND_REG, "at the IND_REGISTER step");
        CheckU32(fx.result.qrtrPort, C2_QLFW_PORT, "after the server was found");
    }

    /* ---- a refused BDF chunk --------------------------------------------------------------- */
    {
        Section("phaseC2-bdf-refused");
        PhaseC2Fixture fx;

        Check(fx.init(), "bdf-refusal fixture");
        if (fx.c.b.dev.mem[0] == nullptr) {
            return;
        }
        CheckI32(fx.phaseB(), DAGU_WIFI_B_ERR_NONE, "Phase B");
        CheckI32(fx.phaseC1(), DAGU_WIFI_C_ERR_NONE, "Phase C-1");
        fx.c.b.dev.c2QmiRefuseBdf = true;
        const INT32 rc = fx.run();

        CheckI32(rc, DAGU_WIFI_C2_ERR_BDF, "a refused chunk is -88");
        CheckU32(fx.result.stage, DAGU_WIFI_C2_STEP_BDF, "at the bdf step (ELF is sent first)");
        CheckU32(fx.result.bdfErr, (1u << 16) | 0x10u, "with result 1 / error 0x10 in the record");
        CheckU32(fx.result.bdfChunks, 1u, "one chunk was on the wire when it was refused");
        CheckU32(fx.result.regdbChunks, 0u, "and the REGDB was never started");
    }

    /* ---- FW_INIT_DONE without a mission ack: the phase is still a success ------------------- */
    {
        Section("phaseC2-no-mission-ack");
        PhaseC2Fixture fx;

        Check(fx.init(), "mission fixture");
        if (fx.c.b.dev.mem[0] == nullptr) {
            return;
        }
        CheckI32(fx.phaseB(), DAGU_WIFI_B_ERR_NONE, "Phase B");
        CheckI32(fx.phaseC1(), DAGU_WIFI_C_ERR_NONE, "Phase C-1");
        fx.c.b.dev.c2NoMissionAck = true;
        const INT32 rc = fx.run();

        CheckI32(rc, DAGU_WIFI_C2_ERR_NONE, "an unanswered WLAN_MODE_REQ is not a failure");
        Check(fx.result.fwInitDone, "because FW_INIT_DONE is the criterion");
        Check(!fx.result.missionAck, "and the bonus was not acked");
        CheckU32(fx.result.missionErr, 0u, "with no refusal recorded either");
        CheckU32(fx.result.stage, DAGU_WIFI_C2_STEP_DONE, "the stage still finishes");
        Check(daguWifiC2Succeeded(&fx.result), "the record is a success");
        char line[DAGU_WIFI_C2_LINE_MAX];

        daguWifiFormatPhaseC2Result(&fx.result, line, sizeof(line));
        Check(std::strstr(line, "init=1") != nullptr, "init=1 on the line");
        Check(std::strstr(line, "mode=0") != nullptr, "and mode=0 next to it, which is the whole point");
    }

    /* ---- a memory request the heap cannot satisfy ------------------------------------------ */
    {
        Section("phaseC2-mem-room");
        PhaseC2Fixture fx;

        Check(fx.init(), "room fixture");
        if (fx.c.b.dev.mem[0] == nullptr) {
            return;
        }
        CheckI32(fx.phaseB(), DAGU_WIFI_B_ERR_NONE, "Phase B");
        CheckI32(fx.phaseC1(), DAGU_WIFI_C_ERR_NONE, "Phase C-1");
        /* 60 MiB into a 56 MiB heap: the firmware's own DDR region is 6 MiB, so this is the shape of a
         * firmware that asks for more than this boot's arena can give. */
        fx.c.b.dev.c2MemRequestBytes = 60u << 20;
        const INT32 rc = fx.run();

        CheckI32(rc, DAGU_WIFI_C2_ERR_MEM, "a request past the heap is -86");
        CheckU32(fx.result.stage, DAGU_WIFI_C2_STEP_REQ_MEM, "at the REQUEST_MEM step");
        CheckU32(fx.result.memSegCount, 2u, "with the request's shape recorded");
        CheckU64(fx.result.memTotalBytes, 0u, "and no address handed out");
        Check(fx.result.heapOk, "the heap itself was fine: it is the request that did not fit");
    }

    /* ---- FW_MEM_READY never arrives -------------------------------------------------------- */
    {
        Section("phaseC2-no-mem-ready");
        PhaseC2Fixture fx;

        Check(fx.init(), "mem-ready fixture");
        if (fx.c.b.dev.mem[0] == nullptr) {
            return;
        }
        CheckI32(fx.phaseB(), DAGU_WIFI_B_ERR_NONE, "Phase B");
        CheckI32(fx.phaseC1(), DAGU_WIFI_C_ERR_NONE, "Phase C-1");
        fx.c.b.dev.c2NoMemReady = true;
        const INT32 rc = fx.run();

        CheckI32(rc, DAGU_WIFI_C2_ERR_TIMEOUT, "a missing FW_MEM_READY is the phase's timeout");
        CheckU32(fx.result.stage, DAGU_WIFI_C2_STEP_RESP_MEM, "and the stage names where it stopped");
        Check(!fx.result.fwMemReady, "the indication never arrived");
        CheckU32(fx.result.memSegCount, 2u, "although the memory had already been answered");
        CheckU32(fx.result.capOk, 0u, "so the CAP request was never sent");
    }

    /* ---- a firmware set with no m3.bin: that is not an arena failure ------------------------ */
    {
        /* The minor trap the 512 KiB shape exposed: m3.bin's reservation is 1 MiB at arena byte
         * 7 MiB, which is unit 14 of a 128 x 512 KiB arena. Probing the whole reservation with
         * arenaLocate() would cross into unit 15 and be refused, so a build that simply has no
         * m3.bin would have died with DAGU_WIFI_C2_ERR_ARENA before the m3 step could say it had
         * nothing to send. The locate length is now one unit; this is the assertion that keeps it. */
        Section("phaseC2-no-m3");
        PhaseC2Fixture fx;

        Check(fx.init(), "no-m3 fixture");
        if (fx.c.b.dev.mem[0] == nullptr) {
            return;
        }
        fx.fw.m3 = nullptr;
        fx.fw.m3Bytes = 0u;
        CheckI32(fx.phaseB(), DAGU_WIFI_B_ERR_NONE, "Phase B on the 128 x 512 KiB arena");
        CheckU32(fx.c.b.result.arenaPageBytes, DAGU_WIFI_ARENA_SEG_BYTES,
                 "whose units are the 512 KiB the m3 probe has to fit in");
        CheckI32(fx.phaseC1(), DAGU_WIFI_C_ERR_NONE, "then Phase C-1");
        const INT32 rc = fx.run();

        Check(rc != DAGU_WIFI_C2_ERR_ARENA, "an absent m3.bin is not an arena refusal");
        Check(fx.result.arenaOk, "the arena was accepted");
        Check(!fx.result.m3Done, "and nothing was sent as m3");
        /* The model posts FW_INIT_DONE in answer to M3_INFO_REQ only, so a no-m3 run has nothing to
         * answer: it times out at the FW_INIT step. That is the phase's own honest outcome, and it
         * proves the run got past the arena -- which is all this test is about. */
        CheckI32(rc, DAGU_WIFI_C2_ERR_TIMEOUT, "so the run ends waiting for FW_INIT_DONE");
        CheckU32(fx.result.stage, DAGU_WIFI_C2_STEP_M3, "instead of being refused at the arena gate");
    }
}


int main()
{
    BoardWindowsAndClocks();
    PhySequenceTable();
    TlmmAddresses();
    LtssmDecoding();
    LinkStatusDecoding();
    EndpointIdentity();
    IatuLayout();
    Formatters();
    ConsoleFamily();

    PhaseAHappyPath();
    PhaseASequenceOrder();
    PhaseARootPortCommand();
    PhaseANonRequiredClockOff();
    PhaseAClockFailure();
    PhaseAGdscFailure();
    PhaseAPhyTimeout();
    PhaseALinkTimeout();
    PhaseAIatuStuck();
    PhaseABadEndpoint();
    PhaseAMapFailure();
    PhaseATlmmMissing();
    PhaseAIncompleteHal();

    PhaseBDecisionLayer();
    PhaseBHappyPath();
    PhaseBMhiLayout();
    PhaseBMsiSink();
    PhaseBPassthrough();
    PhaseBRollbacks();
    PhaseBArenaGeometry();
    PhaseBConsole();
    PhaseBCtxReadback();

    PhaseCDecisionLayer();
    PhaseCHappyPath();
    PhaseCBhieHandover();
    PhaseCBhiOnes();
    PhaseCRollbacks();
    PhaseCDiagnostics();
    PhaseCHandoverFixes();
    PhaseCBhieV77();
    PhaseCConsole();

    PhaseC2Core();
    PhaseBArenaV2();
    PhaseC2Decide();
    PhaseC2HappyPath();
    PhaseC2Handover();
    PhaseC2Refusals();

    if (gFailures != 0u) {
        std::printf("%u failure(s) out of %u checks\n", (unsigned)gFailures, (unsigned)gChecks);
        return 1;
    }
    std::printf("%u checks, 0 failed\n", (unsigned)gChecks);
    return 0;
}

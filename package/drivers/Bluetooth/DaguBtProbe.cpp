/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* SM8250 Bluetooth Phase A probe for dagu (Xiaomi Pad 5 Pro 12.4).
 *
 * This file is the half that has hardware in it: two mappings of its own (GCC and SE6), the QUPv3
 * wrap0 vote, SE6's reset generator, the GENI UART programming and the HCI exchange. The pads are
 * not a mapping of its own any more either: package/_Qcom/pinctrl owns them. The one hardware half
 * it does NOT own is RPMh: the
 * five module rails go through package/_Qcom/rpmh (dagu_qcom::QueryResource + SendActive), which is
 * the tree's single authority for the AOP command database and for DRV-2's two leased Active TCS.
 * Every decision -- which clock row, which divider, which bytes, whether an answer is the right
 * answer -- lives in DaguBtCore.h, which has no IOKit in it and is covered by
 * package/Bluetooth/tests. Keeping the split there is what makes the host test meaningful: a wrong
 * frame or a wrong TLMM address fails on the host, not on a boot.
 *
 * The sequence, in the order the stop-loss probe wants it (each step logged, each step able to
 * end the run with its own outcome code):
 *
 *   1. map the windows                       no-window
 *   2. mux the six pads, and drive BT_EN low    (logged; a pad readback mismatch is a warning)
 *      before any rail is voted, so the module
 *      gets a real power-on reset instead of a
 *      pulse that arrives after its supplies
 *   3. vote the wrap0 fabric, force-enable SE6's  clk-fail
 *      RCG root, program CFG/M/N/D, latch with
 *      CMD_UPDATE, drop the force enable, vote SE6's
 *      branch, wait for it to unhalt, decode the
 *      readback and derive the divider
 *   4. read GENI_FW_REVISION_RO / FIFO_*      no-fw  (the firmware must be the UART image)
 *   4. vote the module's five RPMh rails      no-power  (smpa4 1800, smpa6 950, smpa5 2000,
 *      through the AOP command database and             smpc8 1350, ldoa16 3024 -- see §5 of
 *      DRV-2's Active TCS 1, then let them settle       DaguBtCore.h for the DT provenance)
 *   5. release bt-reset (GPIO 21) high,     (logged; `dagu-bt-reset=0` skips it)
 *   6. read the SW_CTRL strap (GPIO 124)      (logged; it is a strap, not a gate)
 *   7. reset both sequencers, program FIFO   (logged; a mismatch is no-fw)
 *      mode, TX 4 x 8 / RX 1 x 8 packing, the
 *      RX watermark + RFR watermark, 115200 8N1
 *      and S_CLK_CFG 0x41, then start RX
 *   8. send EDL_PATCH_VER_REQ `01 00 fc 01 19`  tx-fail / rx-timeout / bad-event
 *      and decode struct rome_version out of
 *      either answer shape. A pass here is
 *      `outcome=rom-alive`: the transport works.
 *   9. send HCI_Reset, read the H4 event      ok when it also sees
 *                                             04 0e 04 01 03 0c 00
 *
 * Phase B (`bt.phaseb [slow]`, manual only) continues from there with stages 10..17: check the
 * two firmware blobs, carry the 3.2 Mbit/s switch (0xFC48 + SE6 RCG 51.2 MHz + divider 1), verify
 * the module still answers at the new rate, stream htbtfw20.tlv and htnv20.bin through
 * EDL_PATCH_TLV_REQ, HCI_Reset, re-read the version tuple (it must have moved), read the BD_ADDR
 * and run a 3 s passive BLE scan. Its pure half lives in DaguBtPhaseB.h; nothing here runs it at
 * boot.
 *
 * Safety posture: no vote register is ever written whole. The QUP branches go through
 * qcomGccVoteSet() (package/_Qcom/clk), which read-modify-writes the shared enable register and so
 * preserves the bits the audio/touch/backlight votes already own -- and has no clear path at all;
 * the pads go through qcomTlmmConfig() (package/_Qcom/pinctrl), an in-lock RMW of ctl[9:0]; the
 * RPMh rail votes are one leased Active TCS
 * transaction each, so they preserve whatever UsbDagu, the ADSP proxy vote or IRIS2 has in flight),
 * no clock is ever gated off, no rail is ever *disabled* -- the five
 * votes only ask for a supply the module needs at a voltage this board's own DT already lists -- and
 * every poll is bounded. A failure leaves the SE where it was found as closely as the hardware
 * allows and never halts the boot.
 *
 * Zero global non-trivial constructors: every file-scope object is a POD aggregate that lives in
 * .bss with no initialiser, so this archive adds no __DATA,__mod_init_func entry.
 */
/* IOKit first, then the board headers: the same order DaguKeyStoreProbe.cpp spells, and for the
 * same reason -- these declare their own width types and macros, so they have to be parsed before
 * `types.h` starts reusing those names. Only the identity publication (DaguBtSkCore.h §9.1) needs
 * them; every register path below stays IOKit-free.
 */
#include <IOKit/IODeviceTreeSupport.h> /* gIODTPlane, IORegistryEntry::fromPath */
#include <IOKit/IOService.h>           /* IOService: setName/setProperty/attach/registerService */
#include <libkern/c++/OSData.h>        /* the `unique-chip-id` seed */

#include "types.h"
#include "DaguBtProbe.h"

#include "DaguBtCore.h"
#include "DaguBtHciTrace.h"
#include "soc/Qcom/clk/QcomClk.h"     /* qcomGccVoteSet: the one owner of the shared vote register */
#include "soc/Qcom/pinctrl/QcomTlmm.h" /* qcomTlmmConfig/SetOut/ReadIn: the one owner of a pad */
#include "debug/DebugUtil.h"

#include "DaguBtPhaseB.h"
#include "DaguBtFirmware.h"
#include "DaguBtTransportCore.h"
#include "DaguBtSkCore.h"

#include <IOKit/IOMemoryDescriptor.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>

/* XNU services whose declared type is XNU's own. UINT32/UINT64 are the same arm64 types the
 * kernel headers use, so these are the ABI-identical extern "C" signatures D-019 allows. */
extern "C" {
INT32 snprintf(CHAR8 *out, UINTN size, const CHAR8 *format, ...) __printflike(3, 4);
VOID IOSleep(UINT32 milliseconds);
VOID IODelay(UINT32 microseconds);
UINT64 mach_absolute_time(VOID);
VOID absolutetime_to_nanoseconds(UINT64 abstime, UINT64 *result);
}

namespace {

/* ---------------------------------------------------------------------------------------------
 * Windows. One mapping per register block, uncached, kept for the life of the kernel (the same
 * reason DaguEpss and DaguHall keep theirs: nothing on this board can unmap them safely later).
 * ------------------------------------------------------------------------------------------- */
struct BtWindow {
    IOMemoryMap      *mapping;
    volatile UINT32  *va;
};

/* The six pads this bring-up touches, each with the block address DaguBtCore.h pins for it. There
 * is no index-by-role table any more: the pin controller takes (tile, gpio) and a role, so a role
 * cannot point at another pad's window. These two arrays exist for one reason -- to prove the pin
 * map still agrees with package/_Qcom/pinctrl before the first write -- and the host suite checks
 * the same numbers independently. */
constexpr UINT32 kPadCount = 6u;
constexpr UINT32 kPadGpio[kPadCount] = {DAGU_BT_GPIO_UART_TX, DAGU_BT_GPIO_UART_RX,
                                        DAGU_BT_GPIO_UART_CTS, DAGU_BT_GPIO_UART_RTS,
                                        DAGU_BT_GPIO_RESET, DAGU_BT_GPIO_SW_CTRL};
/* The physical block each pad must resolve to, asserted against the mapping the probe makes. */
constexpr UINT64 kPadPhys[kPadCount] = {
    DAGU_BT_TLMM_GPIO18_PHYS, DAGU_BT_TLMM_GPIO19_PHYS, DAGU_BT_TLMM_GPIO16_PHYS,
    DAGU_BT_TLMM_GPIO17_PHYS, DAGU_BT_TLMM_GPIO21_PHYS, DAGU_BT_TLMM_GPIO124_PHYS};

BtWindow gGcc;
BtWindow gSe6;
/* No per-pad window and no pad mapping: package/_Qcom/pinctrl owns the 4 KiB page of every pad it
 * programs (one mapping per page, kept for the life of the kext), which is also what makes the
 * ctl read-modify-write single-owner. The block addresses below are still pinned here so a wrong
 * pin row is caught before the first write. */
/* Deliberately no RPMh windows here: the rail vote goes through package/_Qcom/rpmh, which owns the
 * one map of DRV-2 (0x18220000) and of the AOP database (0x80860000). */

/* The whole module state. POD on purpose; `bt.status` reads it, nothing else does. */
struct BtState {
    UINT32 mode;          /* `dagu-bt` as parsed (0/1) */
    BOOL   resetEnabled;  /* `dagu-bt-reset` (default true) */
    BOOL   attempted;     /* the probe ran at least once */
    BOOL   bootRun;       /* the last run was the boot call site's */
    UINT32 stage;         /* last stage that completed, 1..9 */
    UINT32 outcome;       /* DAGU_BT_PROBE_* */
    UINT32 parseStatus;   /* DAGU_BT_PARSE_* for the last event */

    UINT32 voteBefore;
    UINT32 voteFabric;   /* the vote register after the wrap0 fabric bits, before SE6's own */
    UINT32 voteReadback; /* read back right after that write */
    UINT32 voteAfter;
    UINT32 haltStatus;
    UINT32 gpll0Mode;
    UINT32 gpll0Enable;
    UINT32 rcgCmdBefore;      /* CMD_RCGR as found; bit 31 = root off */
    UINT32 rcgCmdRootEnabled; /* after CMD_ROOT_EN + the ROOT_OFF wait */
    UINT32 rcgCmdAfterUpdate; /* after the CMD_UPDATE latch (bit 0 must be 0) */
    UINT32 rcgCmdAfterRelease;
    UINT32 rcgCfgBefore;
    UINT32 rcgMBefore;
    UINT32 rcgNBefore;
    UINT32 rcgDBefore;
    UINT32 rcgCfgAfter;
    UINT32 rcgMAfter;
    UINT32 rcgNAfter;
    UINT32 rcgDAfter;
    UINT32 serHz;
    UINT32 serClkCfg;
    UINT32 serSClkCfg;    /* SER_S_CLK_CFG as read back -- the secondary sequencer's copy */
    UINT32 clkSel;        /* GENI_CLK_SEL bits 2:0, expected 0 (the SE's own domain) */
    UINT32 baudActual;

    UINT32 fwRevision;
    UINT32 fifoDisable;
    UINT32 hwParam0;
    UINT32 hwParam1;
    UINT32 fwProtocol;
    UINT32 fwVersion;

    UINT32 resetPulsed;
    UINT32 resetCtl;
    UINT32 resetIo;
    UINT32 swCtrlCtl;
    UINT32 swCtrlIo;
    UINT32 swCtrlLevel;

    /* RPMh: what the command database answered for each rail and what the vote returned.
     * `railRc[i]` is 0 when DRV-2 acknowledged the request, DAGU_BT_CMDDB_* when the resource was
     * not in the database, and a negative value for a map/poll failure. `railAddr[i]` is the RPMh
     * register address the vote wrote, so a wrong resource name is visible in the log rather than
     * inferred. `railsVoted` counts the rails that completed. */
    UINT32 railRc[DAGU_BT_RAIL_COUNT];
    UINT32 railAddr[DAGU_BT_RAIL_COUNT];
    UINT32 railsVoted;
    UINT32 cmdDbStatus;   /* DaguBtCmdDbStatus of the first failing lookup, 0 when all were found */
    UINT32 rscDrvId;      /* the DRV id register, for scale-of-the-window sanity */

    /* The GENI sequencer's own state as each half was armed: `sCmdWord` is what was written to
     * S_CMD0 and `sStatusArmed` is GENI_STATUS right after, so `S_GENI_CMD_ACTIVE` being 0 at the
     * end (which uartStopRx() makes true by construction) can never be mistaken for "the RX
     * sequencer never ran". */
    UINT32 sCmdWord;
    UINT32 sStatusArmed;
    UINT32 iosAfterArm;   /* SE_GENI_IOS once the RX sequencer is armed and before TX */
    UINT32 iosAfterTx;    /* and once the command is out */

    /* The QCA handshake. `qcaVerOk` is the whole point of stage 8: bytes came back from the module
     * and they decoded as struct rome_version. */
    UINT8  qcaVerOk;
    UINT8  qcaVerEvent;   /* 0x0E Command Complete or 0xFF vendor event */
    UINT32 qcaProductId;
    UINT32 qcaPatchVer;
    UINT32 qcaRomVersion;
    UINT32 qcaSocId;
    UINT32 qcaParseStatus; /* DAGU_BT_PARSE_* of the version answer */
    UINT32 hciResetOk;

    UINT32 txLen;
    UINT32 txIrq;
    UINT32 rxLen;
    UINT32 hciStatus;
    UINT32 padCfgBad; /* pad ctl readbacks that did not match what was written */

    /* `bt.probe loopback`: the SE-internal TX->RX short and what came back through it. Kept apart
     * from the HCI fields above so a loopback run can never look like a controller exchange. */
    UINT32 loopbackStatus;      /* DaguBtLoopbackStatus */
    UINT32 loopbackGot;
    UINT32 loopbackCfgReadback; /* SE_UART_LOOPBACK_CFG after the restore; 0 is what must be there */
    UINT8  loopbackTx[DAGU_BT_LOOPBACK_BYTES];
    UINT8  loopbackRx[DAGU_BT_LOOPBACK_BYTES];

    /* GENI diagnostics: the state of the sequencer, its two interrupt status words and its FIFOs.
     * `bt.status` prints one line of these so a failed run names its own cause instead of needing
     * another boot. `uartStatusEntry` is the status word as stage 6 found it (bit 0 set there means
     * a previous owner left the primary sequencer active). */
    UINT32 uartStatusEntry;
    UINT32 uartStatusAfter;
    UINT32 mIrq;
    UINT32 sIrq;
    UINT32 txFifoStatus;
    UINT32 rxFifoStatus;
    UINT32 ios;
    UINT32 pack0;          /* TX_PACKING_CFG0/1 as read back */
    UINT32 pack1;
    UINT32 rxWatermark;
    UINT32 rxRfrWatermark;
    UINT8  rx[DAGU_BT_HCI_MAX_FRAME];

    /* What the RX FIFO still held when a read gave up. The cancel in uartStopRx() is exactly what
     * flushes the sequencer's partial entry into the FIFO (RX_LAST + RX_LAST_BYTE_VALID appear only
     * then), so these bytes exist *after* the read that was waiting for them returned: on v64 the
     * FIFO held one byte and `bt.status` printed rx=0 because nothing read it. Kept apart from
     * `rx` -- a tail byte is evidence, not a frame, and must not be fed to the parsers. */
    UINT8  rxTail[DAGU_BT_HCI_MAX_FRAME];
    UINT32 rxTailLen;

    /* QCA IBS on the polled path, since boot (uartIbsAbsorb). The controller asks to be woken with
     * 0xFD and waits for the host's 0xFC before it transmits; v72 read 50 x 0xFD and answered none
     * of them. `ibsAck` counts the 0xFC this path actually wrote, so `wake` without `ack` is the
     * signature of a link that asked and was ignored. The interrupt engine keeps its own counters
     * (DaguBtIrqSnapshot) and `bt.status` prints both blocks. */
    UINT32 ibsWake;   /* 0xFD WAKE_IND absorbed */
    UINT32 ibsSleep;  /* 0xFE SLEEP_IND absorbed */
    UINT32 ibsAck;    /* 0xFC WAKE_ACK written in answer */
    UINT32 ibsAckRx;  /* 0xFC received (the controller answered a WAKE_IND we sent) */
    UINT32 ibsWakeTx; /* 0xFD sent to wake a controller that announced sleep (0xFE) */
    UINT32 ibsAsleep; /* 1 = the controller's last IBS word was 0xFE, so it needs 0xFD first */

    /* Per-exchange bookkeeping. `txLen`/`rxLen` belong to whichever exchange ran last, so a run that
     * stopped in the QCA version handshake used to print its 5-byte request under the "hci reset"
     * label. `qcaAttempted`/`hciAttempted` and the QCA exchange's own counters keep the two apart. */
    UINT32 qcaTxLen;
    UINT32 qcaRxLen;
    UINT32 qcaAttempted;
    UINT32 hciAttempted;

    /* ---------------------------------------------------------------------------------------
     * Phase B. One block instead of a second state object: `bt.status` answers for the whole
     * bring-up, and a run that stopped in Phase A leaves every Phase B field at its reset value.
     * Nothing here is read by the Phase A path, so a Phase A-only boot is unchanged.
     * ------------------------------------------------------------------------------------- */
    UINT32 phaseBArg;        /* DaguBtPhaseBArg (fast/slow) of the last run */
    UINT32 phaseBOutcome;    /* DaguBtPhaseBOutcome */
    UINT32 phaseBStage;      /* DAGU_BT_PHASEB_STAGE_*, 0 = not attempted */
    UINT32 phaseBAttempted;
    UINT32 fwPresent;        /* 1 when the archive carries real blobs */
    UINT32 fwTlvBytes;
    UINT32 fwNvmBytes;
    UINT32 fwTlvShaOk;       /* 1 when the runtime digest equals the pinned one */
    UINT32 fwNvmShaOk;
    UINT32 fwTlvType;        /* DaguBtTlvStatus of the patch header */
    UINT32 fwNvmType;        /* DaguBtTlvStatus of the NVM header */
    UINT8  fwDownloadMode;   /* download_mode read from the TLV blob, offset 14 */
    UINT32 baudTarget;       /* 3 200 000 on the fast path, 115 200 on the slow one */
    UINT32 baudSwitched;     /* 1 once the RCG/divider actually moved */
    UINT32 baudRcgHz;        /* RCG readback decoded after the switch */
    UINT32 baudRcgCfg;
    UINT32 baudRcgM;
    UINT32 baudRcgN;
    UINT32 baudRcgCfgBefore;
    UINT32 baudSwitchStatus; /* DaguBtBaudSwitch: ok / clk / ack */
    UINT32 baudBpsActual;    /* the baud SER_M_CLK_CFG really produces */
    UINT32 verifyStatus;     /* DaguBtParseStatus of the post-switch 0xFC00/0x19 */
    UINT32 verifySoc;
    UINT32 verifyRom;
    UINT32 tlvSegments;
    UINT32 tlvSegmentsExpected;
    UINT32 nvmSegments;
    UINT32 nvmSegmentsExpected;
    UINT32 nvmPatched;
    UINT32 nvmTagCount;
    UINT32 nvmHciOffset;
    UINT32 nvmSleepOffset;
    UINT8  nvmBaudAt1;
    UINT8  nvmBaudAt2;
    /* The enable bytes as htnv20.bin shipped them (DaguBtNvmPatch): tag 17 data[0] (bit 7 = IBS),
     * tag 27 data[0..1] (bit 0 of [0] = DeepSleep). Stock values 0x15 / 0x01 / 0x01 are what make
     * "IBS was already off, so v72's 0xFD flood is not an NVM bug" a printed fact. */
    UINT8  nvmHciFlags;
    UINT8  nvmSleepAt0;
    UINT8  nvmSleepAt1;
    /* NVM tag 2 (BD_ADDR), the address that survives the stage's HCI_Reset: the offset it was
     * written at (0 = the blob has no six-byte tag 2), whether it was written (0/1), and the six
     * bytes the blob shipped before the write (`ad 5a 00 00 00 00` on stock htnv20.bin). This is
     * what makes "did the controller keep this board's address?" a `bt.status` fact instead of a
     * log grep -- the question the v82 pairing failure was about. */
    UINT32 nvmBdAddrOffset;
    UINT32 nvmBdAddrWritten;
    UINT8  nvmBdAddrShipped[6];
    UINT32 downloadMs;
    UINT32 diagLogStatus;    /* 0xFC17 status byte, 0xff when it never answered */
    UINT32 resetOk;          /* HCI_Reset after the download */
    UINT32 localBeforeParse; /* DaguBtParseStatus of the pre-download 0x1001 */
    UINT32 localAfterParse;
    UINT32 localChanged;     /* the five-field tuple moved: the patch is live */
    DaguBtLocalVersion localBefore;
    DaguBtLocalVersion localAfter;
    UINT32 bdAddrStatus;
    UINT8  bdAddr[6];
    UINT32 scanSetup;        /* 0 = never armed, 1 = params+enable accepted */
    UINT32 scanMs;           /* how long the receive window ran */
    DaguBtLeAdvTable advs;

    /* ---------------------------------------------------------------------------------------
     * Phase C-1, `bt.irqtest`: SE6's GIC SPI 607 (INTID 639) as a real interrupt. Its own block
     * for the same reason Phase B has one -- a Phase A/B boot must read without these numbers,
     * and a run that never attached leaves every field at its reset value.
     * ------------------------------------------------------------------------------------- */
    UINT32 irqAttempted;
    UINT32 irqOutcome;        /* DaguBtIrqtestOutcome */
    UINT32 irqSpi;            /* 607 */
    UINT32 irqIntId;          /* 639 */
    UINT32 irqAttachStatus;   /* armcpu_spi_attach()'s IOReturn as an unsigned word */
    UINT32 irqAttachReadback; /* the word armcpu reports back for the line */
    UINT32 irqAttachRouterLo;
    UINT32 irqRxWatermark;    /* RX_WATERMARK_REG the engine chose (must be under the RFR level) */
    UINT32 irqAttachRouterHi;
    UINT32 irqBaud;           /* the rate the two commands were sent at */
    UINT32 irqCount;          /* GIC entries, i.e. how often SPI 607 really fired */
    UINT32 irqWakes;          /* thread_wakeup broadcasts from the handler */
    UINT32 irqRxBytes;        /* bytes the handler pulled out of the RX FIFO */
    UINT32 irqRxFrames;       /* complete H4 frames the handler's parser produced */
    UINT32 irqTxBytes;
    UINT32 irqTxFrames;
    UINT32 irqRxDrops;        /* bytes/frames the parser refused, or ring overflow */
    UINT32 irqPollFallback;   /* bytes collected outside the handler: must be 0 */
    UINT32 irqErrors;
    UINT32 irqRearm;          /* read commands re-armed from the handler */
    UINT32 irqMasked;         /* the storm guard masked the line */
    UINT32 irqSpurious;
    UINT32 irqLastM;
    UINT32 irqLastS;
    UINT32 irqRearmBlocked;   /* RX_FIFO_LAST taken while the read command was still active */
    /* QCA IBS as the handler saw it (DaguBtIrqSnapshot). `irqIbsWake` without `irqIbsAck` is a
     * controller waiting for a WAKE_ACK that never went out; the two are the first thing to read
     * on a run whose line fires perfectly and still produces no frame. */
    UINT32 irqIbsWake;        /* 0xFD WAKE_IND the handler recognised */
    UINT32 irqIbsSleep;       /* 0xFE SLEEP_IND */
    UINT32 irqIbsAck;         /* 0xFC the engine wrote back */
    UINT32 irqIbsAckRx;       /* 0xFC received */
    UINT32 irqIbsWakeTx;      /* 0xFD the engine sent to a sleeping controller */
    UINT32 irqSampleLen;      /* how many of irqSample[] the handler filled */
    UINT8  irqSample[DAGU_BT_IRQ_RX_SAMPLE_BYTES]; /* the first bytes it actually read */
    UINT32 irqVersionOk;      /* 1 = 0x1001 answered a clean Command Complete */
    UINT32 irqVersionParse;   /* DaguBtParseStatus of that answer */
    UINT32 irqBdAddrOk;       /* 1 = 0x1009 answered a clean Command Complete */
    UINT32 irqBdAddrStatus;   /* DaguBtParseStatus of that answer */
    DaguBtLocalVersion irqVersion;
    UINT8  irqBdAddr[6];

    /* ---------------------------------------------------------------------------------------
     * Phase C-1 hand-off (`dagu_bt_sk_backend_power()`, DaguBtSkCore.h §12): the last two things
     * the polled path does before the handler owns the line. Both are evidence, not state the
     * machine branches on -- `bt.status` prints them so a run can tell "reset accepted and address
     * written" from "hand-off ran but the controller refused".
     * ------------------------------------------------------------------------------------- */
    UINT32 skResetOk;      /* 1 = the hand-off HCI_Reset answered 04 0e 04 01 03 0c 00 */
    UINT32 skAddrWritten;  /* 1 = QCA 0xFC14 accepted; 0 = refused or identity unpublished */
};

BtState gState;
DaguBtHciTrace gTrace;

/* 0 = not attempted, 1 = claimed. Set before anything else so the boot call site and a console
 * command cannot both initialise (the byte-arg parse and the mask setup are idempotent, but the
 * lazy probe below is not something to run twice concurrently). */
UINT32 gInitClaim;
UINT32 gBusy;

constexpr UINT32 kSe6WindowBytes = DAGU_BT_SE6_WINDOW_BYTES;
constexpr UINT32 kGccWindowBytes = DAGU_GCC_SIZE;

/* ---------------------------------------------------------------------------------------------
 * MMIO and small helpers.
 * ------------------------------------------------------------------------------------------- */
BOOL mapWindow(BtWindow *window, UINT64 base, UINT64 bytes)
{
    if (window->mapping != nullptr) {
        window->mapping->release();
        window->mapping = nullptr;
    }
    window->va = nullptr;

    IOMemoryDescriptor *memory = IOMemoryDescriptor::withPhysicalAddress(
        (IOPhysicalAddress)base, (IOByteCount)bytes, kIODirectionNone);
    if (memory == nullptr) {
        return false;
    }
    window->mapping = memory->map(kIOMapAnywhere | kIOMapInhibitCache);
    memory->release();
    if (window->mapping == nullptr) {
        return false;
    }
    window->va = reinterpret_cast<volatile UINT32 *>(window->mapping->getVirtualAddress());
    return window->va != nullptr;
}

/* True when `window` can be dereferenced. Every stage that programs a block checks this first, so
 * a mapping that never happened becomes a logged refusal instead of a null dereference. */
BOOL windowMapped(const BtWindow &window)
{
    return window.va != nullptr;
}
UINT32 rd(const BtWindow &window, UINT32 reg)
{
    /* An unmapped window is answerable, never fatal: `bt.probe loopback` can run before the boot
     * probe has mapped anything, and dereferencing a null `va` here is a kernel panic. All-ones is
     * what an absent block reads as on this bus, so a caller testing for 0xffffffff still learns
     * the truth instead of a silent zero. */
    if (window.va == nullptr) {
        return 0xffffffffu;
    }
    return window.va[reg / 4u];
}

VOID wr(const BtWindow &window, UINT32 reg, UINT32 value)
{
    /* Same rule as rd(): drop a write to a window nothing mapped rather than dereference null. */
    if (window.va == nullptr) {
        return;
    }
    window.va[reg / 4u] = value;
    /* Device registers: the next access must not reach the block before this one landed. */
    __asm__ volatile("dsb sy" ::: "memory");
}

/* Poll `reg` until (value & mask) == want, one microsecond per try. Returns true on success and
 * always leaves the last word read in *last (when non-null) so a caller can log why it failed. */
BOOL waitBits(const BtWindow &window, UINT32 reg, UINT32 mask, UINT32 want, UINT32 tries,
              UINT32 *last)
{
    for (UINT32 i = 0u; i < tries; i++) {
        const UINT32 value = rd(window, reg);
        if (last != nullptr) {
            *last = value;
        }
        if ((value & mask) == want) {
            return true;
        }
        IODelay(1u);
    }
    return false;
}

UINT64 nowNs(VOID)
{
    UINT64 ns = 0u;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns;
}

const CHAR8 *triggerName(BOOL fromBoot)
{
    return fromBoot ? "boot" : "console";
}

/* ---------------------------------------------------------------------------------------------
 * Stage 2: pads.
 * ------------------------------------------------------------------------------------------- */
BOOL verifyPadMap(VOID)
{
    for (UINT32 i = 0u; i < kPadCount; i++) {
        const UINT64 phys = daguBtGpioPhys(kPadGpio[i]);
        if (phys != kPadPhys[i]) {
            /* The constant and the shared helper disagree: trust neither, refuse the pad. This is
             * the one failure that would mean the pin map in DaguBtCore.h needs a fix, so it is
             * loud instead of silent. */
            LOG_ERROR(TAG_BLUETOOTH, BT_CORE,
                      "gpio%u address disagrees: core 0x%llx, helper 0x%llx\n", (unsigned)kPadGpio[i],
                      (unsigned long long)kPadPhys[i], (unsigned long long)phys);
            return false;
        }
        /* Reach the pad once through the pin controller: this is what maps its 4 KiB page, and a
         * page that cannot be reached is the same refusal the probe used to make when it mapped
         * the blocks itself (stage 0, outcome=no-window). Read-only: nothing is written here. */
        UINT32 ctl = 0u;
        if (!qcomTlmmReadCtl(QCOM_TLMM_NORTH, kPadGpio[i], &ctl)) {
            LOG_ERROR(TAG_BLUETOOTH, BT_CORE, "gpio%u pad 0x%llx not mapped\n",
                      (unsigned)kPadGpio[i], (unsigned long long)phys);
            return false;
        }
    }
    return true;
}

/* Program one pad through package/_Qcom/pinctrl (an in-lock read-modify-write of ctl[9:0], so the
 * egpio/reserved bits above bit 9 survive) and count a readback that does not agree with the word
 * DaguBtCore.h's pin table asks for. A muxed pad that reads back another function is the clearest
 * possible sign that the pin is owned by something else. `expected` is that encoded word; only the
 * writable field is compared, because the high bits are not ours to decide. */
VOID applyPad(UINT32 gpio, UINT32 func, UINT32 pull, UINT32 driveCode, BOOL output, UINT32 expected,
              const CHAR8 *what)
{
    if (!qcomTlmmConfig(QCOM_TLMM_NORTH, gpio, func, pull, driveCode, output)) {
        gState.padCfgBad++;
        LOG_WARN(TAG_BLUETOOTH, BT_CORE, "gpio%u %s ctl not programmed\n", (unsigned)gpio, what);
        return;
    }
    UINT32 readback = 0u;
    if (!qcomTlmmReadCtl(QCOM_TLMM_NORTH, gpio, &readback) ||
        (readback & QCOM_TLMM_CFG_MASK) != (expected & QCOM_TLMM_CFG_MASK)) {
        gState.padCfgBad++;
        LOG_WARN(TAG_BLUETOOTH, BT_CORE, "gpio%u %s ctl wrote 0x%08x read 0x%08x\n", (unsigned)gpio,
                 what, (unsigned)expected, (unsigned)readback);
    }
}

VOID configureUartPads(VOID)
{
    /* One bias per pad, the reference's (DaguBtCore.h §4): CTS(gpio16) pull-down, RTS(gpio17) no
     * pull, TX(gpio18) no pull, RX(gpio19) pull-up. The CTS pull is what makes SE_GENI_IOS bit 1 a
     * readable fact, and the RX pull is what keeps GENI_IOS bit 0 at mark while the module is quiet. */
    const UINT32 txCfg = daguBtPinCfgUartTx();
    const UINT32 rxCfg = daguBtPinCfgUartRx();
    const UINT32 ctsCfg = daguBtPinCfgUartCts();
    const UINT32 rtsCfg = daguBtPinCfgUartRts();
    applyPad(DAGU_BT_GPIO_UART_TX, DAGU_BT_PIN_FUNC_QUP6, QCOM_TLMM_PULL_NONE, 0u, false, txCfg,
             "uart-tx");
    applyPad(DAGU_BT_GPIO_UART_RX, DAGU_BT_PIN_FUNC_QUP6, QCOM_TLMM_PULL_UP, 0u, false, rxCfg,
             "uart-rx");
    applyPad(DAGU_BT_GPIO_UART_CTS, DAGU_BT_PIN_FUNC_QUP6, QCOM_TLMM_PULL_DOWN, 0u, false, ctsCfg,
             "uart-cts");
    applyPad(DAGU_BT_GPIO_UART_RTS, DAGU_BT_PIN_FUNC_QUP6, QCOM_TLMM_PULL_NONE, 0u, false, rtsCfg,
             "uart-rts");
    LOG_DEBUG(TAG_BLUETOOTH, BT_CORE,
              "uart pads cts/rts/tx/rx %u/%u/%u/%u -> qup6 func %u "
              "ctl=0x%08x/0x%08x/0x%08x/0x%08x\n",
              (unsigned)DAGU_BT_GPIO_UART_CTS, (unsigned)DAGU_BT_GPIO_UART_RTS,
              (unsigned)DAGU_BT_GPIO_UART_TX, (unsigned)DAGU_BT_GPIO_UART_RX,
              (unsigned)DAGU_BT_PIN_FUNC_QUP6, (unsigned)ctsCfg, (unsigned)rtsCfg,
              (unsigned)txCfg, (unsigned)rxCfg);
}


/* Stage 1 (before any rail): hold BT_EN low and make it a driven output.
 *
 * bluetooth-power.c never lets this line float: the device's `pinctrl-0 = <&bt_en_sleep>` state is
 * applied at probe, i.e. *before* vdd_io/vdd_aon/vdd_dig are enabled, and bt_en_sleep
 * (kona-pinctrl.dtsi:3478-3490) is `output-low` + `bias-pull-down` on gpio21. The probe used to
 * leave gpio21 as the boot chain had it until stage 5, so the module saw its rails come up with
 * BT_EN in an unknown state and was then *re*-reset -- a pulse that arrives after the supply ramp
 * is not the power-on reset the QCA6390's ROM wants. Driving it low first makes the stage 5 pulse
 * a clean low -> high transition relative to the rails.
 *
 * The IO word is written before the ctl word enables the output driver, so the pad cannot glitch
 * high while the module is meant to be held in reset (the same order pulseReset() relies on). */
VOID holdBtResetLow(VOID)
{
    /* The latch first, then the output driver: qcomTlmmSetOut() writes IO bit 1 while the pad is
     * still an input, so it cannot glitch high when qcomTlmmConfig() raises OE. */
    if (!qcomTlmmSetOut(QCOM_TLMM_NORTH, DAGU_BT_GPIO_RESET, false)) {
        gState.padCfgBad++;
        LOG_WARN(TAG_BLUETOOTH, BT_CORE, "gpio%u bt-reset-hold latch not driven\n",
                 (unsigned)DAGU_BT_GPIO_RESET);
    }
    applyPad(DAGU_BT_GPIO_RESET, DAGU_BT_PIN_FUNC_GPIO, QCOM_TLMM_PULL_NONE, 0u, true,
             daguBtPinCfgReset(), "bt-reset-hold");
    LOG_INFO(TAG_BLUETOOTH, BT_CORE, "bt-reset gpio%u held low from before the rail vote\n",
             (unsigned)DAGU_BT_GPIO_RESET);
}

VOID configureSwCtrlPad(VOID)
{
    applyPad(DAGU_BT_GPIO_SW_CTRL, DAGU_BT_PIN_FUNC_GPIO, QCOM_TLMM_PULL_NONE, 0u, false,
             daguBtPinCfgSwCtrl(), "sw-ctrl");
    gState.swCtrlCtl = 0u;
    (void)qcomTlmmReadCtl(QCOM_TLMM_NORTH, DAGU_BT_GPIO_SW_CTRL, &gState.swCtrlCtl);
    BOOL high = true;
    gState.swCtrlIo = qcomTlmmReadIn(QCOM_TLMM_NORTH, DAGU_BT_GPIO_SW_CTRL, &high)
                          ? (high ? QCOM_TLMM_IO_IN : 0u)
                          : 0u;
    gState.swCtrlLevel = daguBtGpioLevel(gState.swCtrlIo);
}
/* Stage 5: release the QCA6390 from reset. The line is already a driven output held low since stage
 * 1 (holdBtResetLow()), so this pulse's low phase extends that hold and the transition the module
 * sees is rails-good -> BT_EN high with nothing in between. The IO word is written before the ctl
 * word enables the output driver, so the pad never glitches high while the module is meant to be
 * held in reset. bluetooth-power.c's own sequence is the same shape: rails, then EN low 150 ms, then
 * EN high and 50 ms before anything reads the chip (bluetooth-power.c:367-394), and hci_qca waits
 * 150 ms after EN high before its first command (hci_qca.c:509-513). This probe waits 160 ms. */
VOID pulseReset(VOID)
{
    if (!qcomTlmmSetOut(QCOM_TLMM_NORTH, DAGU_BT_GPIO_RESET, false)) {
        gState.padCfgBad++;
        LOG_WARN(TAG_BLUETOOTH, BT_CORE, "gpio%u bt-reset latch low not driven\n",
                 (unsigned)DAGU_BT_GPIO_RESET);
    }
    applyPad(DAGU_BT_GPIO_RESET, DAGU_BT_PIN_FUNC_GPIO, QCOM_TLMM_PULL_NONE, 0u, true,
             daguBtPinCfgReset(), "bt-reset");
    IOSleep(DAGU_BT_RESET_LOW_MS);

    if (!qcomTlmmSetOut(QCOM_TLMM_NORTH, DAGU_BT_GPIO_RESET, true)) {
        gState.padCfgBad++;
        LOG_WARN(TAG_BLUETOOTH, BT_CORE, "gpio%u bt-reset latch high not driven\n",
                 (unsigned)DAGU_BT_GPIO_RESET);
    }
    IOSleep(DAGU_BT_RESET_SETTLE_MS);

    gState.resetCtl = 0u;
    (void)qcomTlmmReadCtl(QCOM_TLMM_NORTH, DAGU_BT_GPIO_RESET, &gState.resetCtl);
    BOOL resetHigh = true;
    gState.resetIo = qcomTlmmReadIn(QCOM_TLMM_NORTH, DAGU_BT_GPIO_RESET, &resetHigh)
                         ? (resetHigh ? QCOM_TLMM_IO_IN : 0u)
                         : 0u;
    gState.resetPulsed = 1u;
    LOG_INFO(TAG_BLUETOOTH, BT_CORE,
             "bt-reset gpio%u low +%u ms, high, settle %u ms (ctl=0x%08x)\n",
             (unsigned)DAGU_BT_GPIO_RESET, (unsigned)DAGU_BT_RESET_LOW_MS,
             (unsigned)DAGU_BT_RESET_SETTLE_MS, (unsigned)gState.resetCtl);
}

/* ---------------------------------------------------------------------------------------------
 * Stage 4: the module's supplies, over RPMh.
 *
 * This is the step that was missing. Before 2026-12-10 the probe pulsed BT_EN on a module whose
 * VDD_AON / VDD_DIG / VDDIO were never voted by anything on this boot, and then reported
 * `outcome=rx-timeout` when the RX FIFO stayed empty -- which is exactly what an unpowered UART
 * looks like. bluetooth-power.c:455-604 (the shipping driver) enables the rails *first* and only
 * then runs its GPIO sequence, and refs/.../J716fWcnProbe.cpp:355-400 votes the same rail set over
 * RPMh before touching BT_EN.
 *
 * The vote is a sequence of RPMh Active-set transactions, the same ones
 * package/UsbDagu/DaguUsbCdc.cpp:700-760 and package/Audio/dsp/DaguRpmhVote.cpp:268-331 already
 * run on this board -- through the shared module, so this probe no longer maps
 * 0x18220000/0x80860000 or claims TCS 1. The rail list and voltages stay in DaguBtCore.h §5/§5b.
 * ------------------------------------------------------------------------------------------- */

/* There is no private RSC window and no private database mirror here any more. The shared module
 * (package/_Qcom/rpmh/DaguRpmh.h) owns the one map of DRV-2 (0x18220000) and of the AOP database
 * (0x80860000), leases one of the two Active TCS per transaction under its own lock, and writes
 * max(all clients) per ARC rail. This probe asks it two questions per rail: "what is smpa6's RPMh
 * address?" (dagu_qcom::QueryResource) and "put these three words on the wire"
 * (dagu_qcom::SendActive). Nothing below names a TCS, a register stride or a poll budget -- that is
 * the point of the move: three drivers each owning one pinned slot was the bug, not the design.
 */

/* Ask for one rail: mode, voltage, enable -- in that order, exactly as rpmh-regulator.c does and as
 * refs/.../J716fWcnProbe.cpp:326-352 votes the same resources. The return value keeps v150's
 * semantics because `bt.status` prints it: 0 on success, a DAGU_BT_CMDDB_* code when the resource
 * is not in the database, and (UINT32)(-rc) for a transaction failure (-16 both Active TCS busy,
 * -110 the completion latch never rose, -22 a refused argument). */
UINT32 voteRail(UINT32 rail)
{
    dagu_qcom::RpmhResource resource;
    const INT32 found = dagu_qcom::QueryResource(daguBtRailName(rail), &resource);
    if (found != dagu_qcom::kRpmhOk || resource.addr == 0u) {
        const UINT32 status = daguBtCmdDbStatusForRpmh(found);
        gState.railAddr[rail] = 0u;
        if (gState.cmdDbStatus == DAGU_BT_CMDDB_OK) {
            gState.cmdDbStatus = status;
        }
        LOG_WARN(TAG_BLUETOOTH, BT_CORE, "rail %s: no RPMh address (cmd-db status %u)\n",
                 daguBtRailName(rail), (unsigned)status);
        return status;
    }
    gState.railAddr[rail] = resource.addr;

    UINT32 addrs[3];
    UINT32 vals[3];
    daguBtRailVoteWords(resource.addr, daguBtRailMillivolts(rail), addrs, vals);
    /* One Active TCS transaction; the array order is the order the words reach the hardware. */
    const dagu_qcom::RpmhCmd cmds[3] = {
        dagu_qcom::RpmhCmd(addrs[0], vals[0], TRUE),
        dagu_qcom::RpmhCmd(addrs[1], vals[1], TRUE),
        dagu_qcom::RpmhCmd(addrs[2], vals[2], TRUE),
    };
    const INT32 rc = dagu_qcom::SendActive(cmds, 3u);
    if (rc != 0) {
        LOG_WARN(TAG_BLUETOOTH, BT_CORE, "rail %s (0x%08x, %u mV): vote failed rc=%d\n",
                 daguBtRailName(rail), (unsigned)resource.addr,
                 (unsigned)daguBtRailMillivolts(rail), (int)rc);
        return (UINT32)(-rc);
    }
    LOG_DEBUG(TAG_BLUETOOTH, BT_CORE, "rail %s (0x%08x) = %u mV, HPM, enabled\n",
              daguBtRailName(rail), (unsigned)resource.addr,
              (unsigned)daguBtRailMillivolts(rail));
    return 0u;
}

/* True when at least one rail came up, which is the weakest state the rest of the probe can still
 * learn something from. `bt.status` prints every rail's return code either way. */
BOOL powerModule(VOID)
{
    for (UINT32 i = 0u; i < DAGU_BT_RAIL_COUNT; i++) {
        gState.railRc[i] = 0xffu;
        gState.railAddr[i] = 0u;
    }
    gState.railsVoted = 0u;
    gState.cmdDbStatus = DAGU_BT_CMDDB_OK;
    gState.rscDrvId = 0u;

    /* One shared module, one set of windows. Init() maps DRV-2 (and the cmd-db, lazily) once and
     * keeps the maps in .bss; GetStats() reports what it actually got, which is exactly what this
     * probe used to discover by mapping the same two blocks a second time. */
    const INT32 initRc = dagu_qcom::Init();
    dagu_qcom::RpmhStats stats;
    dagu_qcom::GetStats(&stats);
    if (initRc != dagu_qcom::kRpmhOk || !stats.rscReady) {
        LOG_WARN(TAG_BLUETOOTH, BT_CORE,
                 "RSC drv window 0x%llx not mapped (init=%d), no rail vote\n",
                 (unsigned long long)dagu_qcom::kAppsRscDrv2Phys, (int)initRc);
        return false;
    }
    if (!stats.cmdDbReady) {
        LOG_WARN(TAG_BLUETOOTH, BT_CORE, "AOP command database 0x%llx not mapped\n",
                 (unsigned long long)dagu_qcom::kCmdDbPhys);
        return false;
    }
    gState.rscDrvId = stats.rscDrvId;

    /* The transaction geometry is the shared module's now (one layout for the whole tree), but the
     * DRV id is still worth reporting and still worth refusing on: rpmh-rsc.c uses a 20-byte
     * command stride and wait/control/enable at 0x10/0x14/0x1c for DRV ids below 3, and a 24-byte
     * stride with 0x20/0x24/0x28 for the rest. This board's rsc@18200000 drv-2 reports 2; an id
     * this tree has never been validated on is refused instead of guessed at. */
    const UINT32 drvIdField = (gState.rscDrvId >> 16) & 0xffu;
    if (drvIdField >= 3u) {
        LOG_ERROR(TAG_BLUETOOTH, BT_CORE,
                  "RSC drv id %u has a different TCS layout than this code writes; refusing to vote\n",
                  (unsigned)drvIdField);
        return false;
    }

    for (UINT32 rail = 0u; rail < DAGU_BT_RAIL_COUNT; rail++) {
        gState.railRc[rail] = voteRail(rail);
        if (gState.railRc[rail] == 0u) {
            gState.railsVoted++;
        }
    }

    LOG_INFO(TAG_BLUETOOTH, BT_CORE,
             "rails %u/%u up: smpa4=%u smpa6=%u smpa5=%u smpc8=%u ldoa16=%u (cmd-db %u, drv=0x%08x)\n",
             (unsigned)gState.railsVoted, (unsigned)DAGU_BT_RAIL_COUNT,
             (unsigned)gState.railRc[DAGU_BT_RAIL_VDDIO], (unsigned)gState.railRc[DAGU_BT_RAIL_AON],
             (unsigned)gState.railRc[DAGU_BT_RAIL_RFA1], (unsigned)gState.railRc[DAGU_BT_RAIL_RFA2],
             (unsigned)gState.railRc[DAGU_BT_RAIL_ASD], (unsigned)gState.cmdDbStatus,
             (unsigned)gState.rscDrvId);

    /* Give the PMICs time to slew before the module is released: bluetooth-power.c never needs an
     * explicit wait because the regulator framework's own enable() blocks until the RPMh ack, which
     * the vote above already waited for; this is only the reference's 25 ms settle
     * (J716fWcnProbe.cpp:398). */
    IOSleep(DAGU_BT_RAIL_SETTLE_MS);
    return gState.railsVoted != 0u;
}

/* ---------------------------------------------------------------------------------------------
 * Stage 3: clocks, in the order the kernel's own drivers enable them. First the QUPv3 wrap0
 * fabric (geni_se_clks_on() enables the wrapper's AHB clocks before se->clk), then SE6's RCG --
 * force-enable its root, program it, latch it, drop the force enable -- and only then SE6's own
 * branch. Every vote is a read-modify-write so the bits the audio/touch/fingerprint votes already
 * own survive, and SE0/SE1/SE3/SE4 are never touched.
 * ------------------------------------------------------------------------------------------- */
BOOL programSe6Clock(VOID)
{
    /* Entry guard: every read below is through gGcc, so a caller that never mapped it must be
     * refused here rather than at the first dereference (v66: runLoopback() mapped only gSe6 and
     * panicked inside this function). */
    if (!windowMapped(gGcc)) {
        LOG_ERROR(TAG_BLUETOOTH, BT_CORE, "GCC window not mapped; SE6 clock not programmed\n");
        return false;
    }

    /* The RCG row below divides GPLL0's even output. Check it rather than assume it: an unlocked
     * GPLL0 would make every clock number after this point a fiction. */
    gState.gpll0Mode = rd(gGcc, DAGU_BT_GCC_GPLL0_MODE_REG);
    gState.gpll0Enable = rd(gGcc, DAGU_BT_GCC_GPLL0_ENABLE_REG);
    if ((gState.gpll0Enable & DAGU_BT_GCC_GPLL0_ENABLE_BIT) == 0u ||
        (gState.gpll0Mode & DAGU_BT_GCC_GPLL0_LOCK) == 0u) {
        LOG_ERROR(TAG_BLUETOOTH, BT_CORE, "GPLL0 not running: enable=0x%08x mode=0x%08x\n",
                  (unsigned)gState.gpll0Enable, (unsigned)gState.gpll0Mode);
        return false;
    }

    /* The wrapper's own clocks first, SE6's branch later: qcom-geni-se's geni_se_clks_on()
     * (drivers/soc/qcom/qcom-geni-se.c:461) enables the wrap0 AHB clocks and only then se->clk,
     * which is the clock whose prepare/enable programs this RCG. Voting the fabric first means the
     * RCG is never poked while the wrapper it belongs to has no fabric clock.
     *
     * One vote for the four fabric bits, a second one for SE6's branch so the branch is enabled
     * only after the RCG holds its new rate. Both go through qcomGccVoteSet() (package/_Qcom/clk):
     * one owner of the read-modify-write, a post-write readback that is part of the sequence, and
     * no clear path at all -- the register is shared with the audio, touch and Wi-Fi votes. */
    gState.voteBefore = rd(gGcc, DAGU_BT_GCC_SE6_CLK_EN_REG);
    gState.voteFabric = gState.voteBefore | DAGU_BT_GCC_WRAP0_FABRIC_VOTE;
    const BOOL fabricVoted =
        qcomGccVoteSet(QCOM_GCC_APCS_CLOCK_BRANCH_ENA_VOTE, DAGU_BT_GCC_WRAP0_FABRIC_VOTE,
                       &gState.voteReadback);
    if (!fabricVoted) {
        LOG_WARN(TAG_BLUETOOTH, BT_CORE, "wrap0 fabric vote did not land: 0x%08x -> 0x%08x\n",
                 (unsigned)gState.voteBefore, (unsigned)gState.voteReadback);
    }

    /* Read the four RCG words before touching them, and the command register with them: bit 31 of
     * CMD_RCGR (CMD_ROOT_OFF) is the fact that decides whether an update can latch at all. */
    gState.rcgCmdBefore = rd(gGcc, DAGU_BT_GCC_RCG_SE6 + DAGU_BT_RCG_CMD_REG);
    gState.rcgCfgBefore = rd(gGcc, DAGU_BT_GCC_RCG_SE6 + DAGU_BT_RCG_CFG_REG);
    gState.rcgMBefore = rd(gGcc, DAGU_BT_GCC_RCG_SE6 + DAGU_BT_RCG_M_REG);
    gState.rcgNBefore = rd(gGcc, DAGU_BT_GCC_RCG_SE6 + DAGU_BT_RCG_N_REG);
    gState.rcgDBefore = rd(gGcc, DAGU_BT_GCC_RCG_SE6 + DAGU_BT_RCG_D_REG);

    /* Step 1, the one this probe used to skip: force-enable the root, exactly as
     * clk_rcg2_set_force_enable() does. This row carries enable_safe_config = true
     * (gcc-kona.c:695), so its root is parked off until something downstream enables it, and an
     * RCG whose root is off never completes CMD_UPDATE -- the commit handshake runs on the root
     * clock, so bit 0 stays set and every wait below would time out. That is precisely the
     * `stage=2 outcome=clk-fail` the device reported. */
    wr(gGcc, DAGU_BT_GCC_RCG_SE6 + DAGU_BT_RCG_CMD_REG,
       daguBtRcgCmdForceEnable(gState.rcgCmdBefore));
    if (!waitBits(gGcc, DAGU_BT_GCC_RCG_SE6 + DAGU_BT_RCG_CMD_REG, DAGU_BT_RCG_CMD_ROOT_OFF, 0u,
                  DAGU_BT_RCG_ROOT_TRIES, &gState.rcgCmdRootEnabled)) {
        LOG_ERROR(TAG_BLUETOOTH, BT_CORE,
                  "SE6 RCG root never came up (cmd 0x%08x root_off=1, cfg=0x%08x)\n",
                  (unsigned)gState.rcgCmdRootEnabled, (unsigned)gState.rcgCfgBefore);
        return false;
    }

    /* Step 2: the four words __clk_rcg2_configure() writes -- M, N = ~(n - m), D = ~n, then CFG
     * as a read-modify-write of the fields clk-rcg2 owns (which keeps HW_CLK_CTRL_MODE, bit 20,
     * set without the probe having to assume it). */
    const DaguBtRcgImage target = daguBtRcgTargetImage();
    wr(gGcc, DAGU_BT_GCC_RCG_SE6 + DAGU_BT_RCG_M_REG, target.m);
    wr(gGcc, DAGU_BT_GCC_RCG_SE6 + DAGU_BT_RCG_N_REG, target.n);
    wr(gGcc, DAGU_BT_GCC_RCG_SE6 + DAGU_BT_RCG_D_REG, target.d);
    wr(gGcc, DAGU_BT_GCC_RCG_SE6 + DAGU_BT_RCG_CFG_REG,
       daguBtRcgMergeCfg(gState.rcgCfgBefore, target.cfg));

    /* Step 3: latch it. A read-modify-write of CMD_UPDATE, not a plain write of 0x1: the plain
     * write also cleared CMD_ROOT_EN, undoing step 1 in the same cycle that asked for the commit
     * (clk-rcg2.c:105 update_config latches with regmap_update_bits at :112). */
    wr(gGcc, DAGU_BT_GCC_RCG_SE6 + DAGU_BT_RCG_CMD_REG,
       daguBtRcgCmdWithUpdate(rd(gGcc, DAGU_BT_GCC_RCG_SE6 + DAGU_BT_RCG_CMD_REG)));
    if (!waitBits(gGcc, DAGU_BT_GCC_RCG_SE6 + DAGU_BT_RCG_CMD_REG, DAGU_BT_RCG_CMD_UPDATE, 0u,
                  DAGU_BT_RCG_UPDATE_TRIES, &gState.rcgCmdAfterUpdate)) {
        LOG_ERROR(TAG_BLUETOOTH, BT_CORE,
                  "SE6 RCG update did not latch: cmd 0x%08x -> 0x%08x cfg 0x%08x -> 0x%08x "
                  "m 0x%x n 0x%x d 0x%x\n",
                  (unsigned)gState.rcgCmdBefore, (unsigned)gState.rcgCmdAfterUpdate,
                  (unsigned)gState.rcgCfgBefore,
                  (unsigned)rd(gGcc, DAGU_BT_GCC_RCG_SE6 + DAGU_BT_RCG_CFG_REG),
                  (unsigned)rd(gGcc, DAGU_BT_GCC_RCG_SE6 + DAGU_BT_RCG_M_REG),
                  (unsigned)rd(gGcc, DAGU_BT_GCC_RCG_SE6 + DAGU_BT_RCG_N_REG),
                  (unsigned)rd(gGcc, DAGU_BT_GCC_RCG_SE6 + DAGU_BT_RCG_D_REG));
        return false;
    }

    /* Step 4: drop the force enable again, as clk_rcg2_enable() does right after the configure
     * (clk-rcg2.c:765, the clear inside clk_rcg2_enable). From here on, what keeps SE6's root
     * running is its own branch, so the vote below is what actually starts the clock. */
    wr(gGcc, DAGU_BT_GCC_RCG_SE6 + DAGU_BT_RCG_CMD_REG,
       daguBtRcgCmdClearForceEnable(rd(gGcc, DAGU_BT_GCC_RCG_SE6 + DAGU_BT_RCG_CMD_REG)));

    /* Step 5: SE6's own branch, bit 16 of the same vote register -- the same entry point as the
     * fabric vote, so the register has one owner and this write cannot drop a neighbour's bit. */
    const BOOL se6Voted = qcomGccVoteSet(QCOM_GCC_APCS_CLOCK_BRANCH_ENA_VOTE,
                                        DAGU_BT_GCC_WRAP0_S6_CLK_EN, &gState.voteAfter);
    if (!se6Voted) {
        gState.voteAfter = gState.voteReadback | DAGU_BT_GCC_WRAP0_S6_CLK_EN;
        LOG_WARN(TAG_BLUETOOTH, BT_CORE, "SE6 branch vote did not land: 0x%08x\n",
                 (unsigned)gState.voteAfter);
    }

    /* Branch halt: bit 31 of the halt register reads 1 while SE6's branch is off. */
    if (!waitBits(gGcc, DAGU_BT_GCC_SE6_HALT_REG, DAGU_BT_BRANCH_CLK_OFF, 0u,
                  DAGU_BT_BRANCH_HALT_TRIES, &gState.haltStatus)) {
        LOG_ERROR(TAG_BLUETOOTH, BT_CORE,
                  "SE6 branch still halted: vote 0x%08x -> 0x%08x halt=0x%08x\n",
                  (unsigned)gState.voteBefore, (unsigned)gState.voteAfter,
                  (unsigned)gState.haltStatus);
        return false;
    }

    /* The command word once the branch is on: bit 1 must read 0 (the force enable was dropped) and
     * bit 31 should read 0 too, because the branch that consumes this clock is now enabled. If it
     * is still set the clock below is one nothing is running on -- a warning, not a failure: the
     * RCG word decodes either way and the HCI exchange is the real proof of life. */
    gState.rcgCmdAfterRelease = rd(gGcc, DAGU_BT_GCC_RCG_SE6 + DAGU_BT_RCG_CMD_REG);
    if (daguBtRcgRootOff(gState.rcgCmdAfterRelease)) {
        LOG_WARN(TAG_BLUETOOTH, BT_CORE,
                 "SE6 RCG root still off after the branch vote (cmd=0x%08x halt=0x%08x)\n",
                 (unsigned)gState.rcgCmdAfterRelease, (unsigned)gState.haltStatus);
    }

    gState.rcgCfgAfter = rd(gGcc, DAGU_BT_GCC_RCG_SE6 + DAGU_BT_RCG_CFG_REG);
    gState.rcgMAfter = rd(gGcc, DAGU_BT_GCC_RCG_SE6 + DAGU_BT_RCG_M_REG);
    gState.rcgNAfter = rd(gGcc, DAGU_BT_GCC_RCG_SE6 + DAGU_BT_RCG_N_REG);
    gState.rcgDAfter = rd(gGcc, DAGU_BT_GCC_RCG_SE6 + DAGU_BT_RCG_D_REG);

    DaguBtRcgImage readback;
    readback.cfg = gState.rcgCfgAfter;
    readback.m = gState.rcgMAfter;
    readback.n = gState.rcgNAfter;
    readback.d = gState.rcgDAfter;
    gState.serHz = daguBtRcgDecodeHz(readback);
    if (gState.serHz == 0u) {
        LOG_ERROR(TAG_BLUETOOTH, BT_CORE, "SE6 RCG readback not decodable: cfg=0x%08x m=0x%x n=0x%x\n",
                  (unsigned)readback.cfg, (unsigned)readback.m, (unsigned)readback.n);
        return false;
    }
    if (gState.serHz != DAGU_BT_RCG_TARGET_HZ) {
        /* Not fatal: the divider below is derived from what the hardware really runs. But it is
         * worth a warning, because 115200 from a clock other than 7.3728 MHz has a baud error. */
        LOG_WARN(TAG_BLUETOOTH, BT_CORE, "SE6 clock %u Hz, expected %u Hz (cfg=0x%08x m=%u n=0x%x)\n",
                 (unsigned)gState.serHz, (unsigned)DAGU_BT_RCG_TARGET_HZ,
                 (unsigned)readback.cfg, (unsigned)readback.m, (unsigned)readback.n);
    }

    gState.serClkCfg = daguBtSerClkCfg(gState.serHz, 115200u);
    if (gState.serClkCfg == 0u) {
        LOG_ERROR(TAG_BLUETOOTH, BT_CORE, "no legal divider for 115200 from %u Hz\n",
                  (unsigned)gState.serHz);
        return false;
    }
    gState.baudActual = daguBtSerBaud(gState.serHz, gState.serClkCfg);

    LOG_INFO(TAG_BLUETOOTH, BT_CORE,
             "SE6 clk %u Hz div %u -> %u baud (rcg=%u/%u/%u before %u/%u/%u, vote 0x%08x)\n",
             (unsigned)gState.serHz, (unsigned)daguBtSerClkDiv(gState.serClkCfg),
             (unsigned)gState.baudActual, (unsigned)gState.rcgCfgAfter,
             (unsigned)gState.rcgMAfter, (unsigned)gState.rcgNAfter, (unsigned)gState.rcgCfgBefore,
             (unsigned)gState.rcgMBefore, (unsigned)gState.rcgNBefore,
             (unsigned)gState.voteAfter);
    LOG_INFO(TAG_BLUETOOTH, BT_CORE,
             "SE6 rcg cmd 0x%08x -> root 0x%08x -> update 0x%08x -> release 0x%08x, "
             "cfg 0x%08x, d 0x%04x -> 0x%04x\n",
             (unsigned)gState.rcgCmdBefore, (unsigned)gState.rcgCmdRootEnabled,
             (unsigned)gState.rcgCmdAfterUpdate, (unsigned)gState.rcgCmdAfterRelease,
             (unsigned)gState.rcgCfgAfter, (unsigned)gState.rcgDBefore,
             (unsigned)gState.rcgDAfter);
    return true;
}

/* ---------------------------------------------------------------------------------------------
 * Stage 4: is there a UART firmware in the sequencer? A bootloader that enabled qpv3_se6_i2c
 * leaves the I2C image there, and every UART register write below would then be meaningless.
 * ------------------------------------------------------------------------------------------- */
BOOL readGeniIdentity(VOID)
{
    if (!windowMapped(gSe6)) {
        LOG_ERROR(TAG_BLUETOOTH, BT_CORE, "SE6 window not mapped; identity not read\n");
        return false;
    }

    gState.fwRevision = rd(gSe6, DAGU_BT_GENI_FW_REVISION_RO);
    gState.fifoDisable = rd(gSe6, DAGU_BT_GENI_IF_FIFO_DISABLE_RO);
    gState.hwParam0 = rd(gSe6, DAGU_BT_GENI_HW_PARAM_0);
    gState.hwParam1 = rd(gSe6, DAGU_BT_GENI_HW_PARAM_1);
    gState.fwProtocol =
        (gState.fwRevision >> DAGU_BT_FW_PROTOCOL_SHIFT) & DAGU_BT_FW_PROTOCOL_MASK;
    gState.fwVersion = gState.fwRevision & DAGU_BT_FW_VERSION_MASK;

    LOG_DEBUG(TAG_BLUETOOTH, BT_CORE,
              "GENI fw=0x%08x protocol=%u version=%u fifo_disable=0x%x hw0=0x%08x hw1=0x%08x\n",
              (unsigned)gState.fwRevision, (unsigned)gState.fwProtocol,
              (unsigned)gState.fwVersion, (unsigned)gState.fifoDisable,
              (unsigned)gState.hwParam0, (unsigned)gState.hwParam1);

    if (gState.fwRevision == 0u || gState.fwRevision == 0xffffffffu) {
        LOG_ERROR(TAG_BLUETOOTH, BT_CORE, "SEQ5 readable but no firmware (REVISION_RO=0x%08x)\n",
                  (unsigned)gState.fwRevision);
        return false;
    }
    if (gState.fwProtocol != DAGU_BT_FW_PROTOCOL_UART) {
        LOG_ERROR(TAG_BLUETOOTH, BT_CORE,
                  "SE6 firmware is protocol %u, not UART (2); nothing here can talk HCI\n",
                  (unsigned)gState.fwProtocol);
        return false;
    }
    if ((gState.fifoDisable & DAGU_BT_FIFO_IF_DISABLE) != 0u) {
        LOG_ERROR(TAG_BLUETOOTH, BT_CORE, "SE6 FIFO interface disabled (IF_FIFO_DISABLE=0x%x)\n",
                  (unsigned)gState.fifoDisable);
        return false;
    }
    return true;
}

/* ---------------------------------------------------------------------------------------------
 * Stage 6/7: bring SE6's UART up as 115200 8N1 with no flow control, and make its FIFOs mean what
 * this driver assumes. Every step, and every value, is copied from a port that runs on this class
 * of SoC (or from the kernel driver for this exact SoC):
 *
 *   1. cancel whatever command a previous owner left running. geni_se_select_fifo_mode() does not
 *      touch the sequencer, but both FIFO-polling ports reset it first (J716fWcnProbe.cpp
 *      cancelActiveSequencers(); and the kernel's console path: "Make an unconditional cancel on
 *      the main sequencer to reset it else we could end up in data loss scenarios",
 *      msm_geni_serial_port_setup()). While M_GENI_CMD_ACTIVE is set, the M_CMD0 below is dropped
 *      on the floor -- and then the command this driver waits on never existed, which is exactly
 *      `stage=7 outcome=tx-fail` on a FIFO that looks perfectly healthy.
 *   2. geni_se_io_init(): every CGC bit, the four DMA CGC bits, the default output mask, and
 *      GENI_FORCE_DEFAULT.
 *   3. FIFO mode (not DMA), with the top-level SE interrupt left at 0 because this probe polls.
 *   4. FIFO packing: TX 4 x 8 bits, RX 1 x 8 bits. This is what makes one FIFO write equal the four
 *      bytes UART_TX_TRANS_LEN announces, and one received byte equal one RX FIFO entry.
 *   5. 8N1, one stop bit, CTS masked: the link is two-wire and the controller's CTS is not
 *      trustworthy while it boots (the kernel's early console masks it for the same reason).
 *   6. the RX watermark pair: RX_WM at one entry, RX_RFR_WM at depth - 2. RFR is what
 *      START_READ's UART_PARAM_RFR_OPEN opens; left at zero the controller is never told it may
 *      send and every byte stays inside it.
 *   7. S_CLK_CFG = SER_CLK_EN | 4 << 4 (0x41) on both sequencers: 7.3728 MHz / (4 x 16) = 115200.
 * ------------------------------------------------------------------------------------------- */

/* Cancel a running command on one sequencer and, if the cancel does not take, abort it. Progress is
 * observed on GENI_STATUS (the sequencer's own busy bit) rather than on an interrupt status bit, for
 * the same reason the transmit path below does: the top-level SE interrupt stays masked here. */
BOOL resetSequencer(BOOL secondary)
{
    const UINT32 active = secondary ? DAGU_BT_S_GENI_CMD_ACTIVE : DAGU_BT_M_GENI_CMD_ACTIVE;
    const UINT32 ctrlReg = secondary ? DAGU_BT_GENI_S_CMD_CTRL_REG : DAGU_BT_GENI_M_CMD_CTRL_REG;

    if ((rd(gSe6, DAGU_BT_GENI_STATUS) & active) == 0u) {
        return true;
    }
    LOG_WARN(TAG_BLUETOOTH, BT_CORE, "%s sequencer busy at entry (status=0x%08x), cancelling\n",
             secondary ? "secondary" : "primary", (unsigned)rd(gSe6, DAGU_BT_GENI_STATUS));

    wr(gSe6, ctrlReg, DAGU_BT_GENI_CMD_CANCEL);
    if (waitBits(gSe6, DAGU_BT_GENI_STATUS, active, 0u, DAGU_BT_TX_DONE_TIMEOUT_US, nullptr)) {
        return true;
    }

    wr(gSe6, ctrlReg, DAGU_BT_GENI_CMD_ABORT);
    if (waitBits(gSe6, DAGU_BT_GENI_STATUS, active, 0u, DAGU_BT_TX_DONE_TIMEOUT_US, nullptr)) {
        return true;
    }
    LOG_ERROR(TAG_BLUETOOTH, BT_CORE, "%s sequencer will not stop (status=0x%08x)\n",
              secondary ? "secondary" : "primary", (unsigned)rd(gSe6, DAGU_BT_GENI_STATUS));
    return false;
}

/* Take the SE out of DMA mode: a previous owner (a debug console, the bootloader) may have left it
 * in DMA, in which case a FIFO write goes nowhere. geni_se_select_fifo_mode()
 * (drivers/soc/qcom/qcom-geni-se.c:247) does this plus an SE_IRQ_EN = 0xffffffff; this probe is the
 * one caller that must NOT do that last part, because it polls and no handler is attached to the
 * SE's SPI -- an unmasked level-triggered GENI line with nobody to clear it is a storm. The
 * per-source enables are still written, because the RX watermark/last bits are also what make the
 * secondary sequencer re-arm them between polls (J716fWcnProbe.cpp initUart6Common()). */
VOID selectFifoMode(VOID)
{
    wr(gSe6, DAGU_BT_GENI_GSI_EVENT_EN, 0u);
    wr(gSe6, DAGU_BT_GENI_M_IRQ_CLEAR, 0xffffffffu);
    wr(gSe6, DAGU_BT_GENI_S_IRQ_CLEAR, 0xffffffffu);
    wr(gSe6, DAGU_BT_GENI_SE_IRQ_EN, 0u);

    const UINT32 dmaMode = rd(gSe6, DAGU_BT_GENI_DMA_MODE_EN);
    wr(gSe6, DAGU_BT_GENI_DMA_MODE_EN, dmaMode & ~DAGU_BT_GENI_DMA_MODE_EN_BIT);

    wr(gSe6, DAGU_BT_GENI_M_IRQ_EN, DAGU_BT_M_CMD_DONE | DAGU_BT_M_TX_FIFO_WATERMARK);
    wr(gSe6, DAGU_BT_GENI_S_IRQ_EN, DAGU_BT_S_RX_FIFO_WATERMARK | DAGU_BT_S_RX_FIFO_LAST);

    LOG_DEBUG(TAG_BLUETOOTH, BT_CORE,
              "fifo mode: dma_mode_en 0x%08x -> 0x%08x, se_irq_en=0x%08x m=%08x s=%08x\n",
              (unsigned)dmaMode, (unsigned)rd(gSe6, DAGU_BT_GENI_DMA_MODE_EN),
              (unsigned)rd(gSe6, DAGU_BT_GENI_SE_IRQ_EN),
              (unsigned)rd(gSe6, DAGU_BT_GENI_M_IRQ_EN),
              (unsigned)rd(gSe6, DAGU_BT_GENI_S_IRQ_EN));
}

BOOL configureUart(VOID)
{
    if (!windowMapped(gSe6)) {
        LOG_ERROR(TAG_BLUETOOTH, BT_CORE, "SE6 window not mapped; UART not configured\n");
        return false;
    }

    BOOL ok = true;

    gState.uartStatusEntry = rd(gSe6, DAGU_BT_GENI_STATUS);
    if (!resetSequencer(false) || !resetSequencer(true)) {
        /* Keep going: the transmit path reports its own failure with the registers that explain it,
         * and calling this a firmware problem would send the next reader to the wrong place. */
        LOG_WARN(TAG_BLUETOOTH, BT_CORE, "sequencer reset incomplete, continuing\n");
    }

    /* geni_se_io_init() (drivers/soc/qcom/qcom-geni-se.c:203-217). */
    wr(gSe6, DAGU_BT_GENI_CGC_CTRL,
       rd(gSe6, DAGU_BT_GENI_CGC_CTRL) | DAGU_BT_GENI_CGC_DEFAULT_EN);
    wr(gSe6, DAGU_BT_GENI_DMA_GENERAL_CFG,
       rd(gSe6, DAGU_BT_GENI_DMA_GENERAL_CFG) | DAGU_BT_GENI_DMA_CFG_DEFAULT);
    wr(gSe6, DAGU_BT_GENI_OUTPUT_CTRL, DAGU_BT_GENI_OUTPUT_CTRL_DEFAULT);
    wr(gSe6, DAGU_BT_GENI_FORCE_DEFAULT_REG, 1u); /* GENI_FORCE_DEFAULT */
    selectFifoMode();

    /* Packing before anything is written: the FIFO entry shape and UART_TX_TRANS_LEN have to agree,
     * and neither may be inherited from whoever used this SE last. */
    const DaguBtPackingImage txPack =
        daguBtPackingConfig(DAGU_BT_DATA_BITS_8, DAGU_BT_TX_FIFO_BYTES_DEF, false);
    const DaguBtPackingImage rxPack = daguBtPackingConfig(DAGU_BT_DATA_BITS_8, 1u, false);
    if (txPack.cfg0 == 0u || rxPack.cfg0 == 0u) {
        LOG_ERROR(TAG_BLUETOOTH, BT_CORE, "no packing word for 4x8 TX / 1x8 RX\n");
        return false;
    }
    wr(gSe6, DAGU_BT_GENI_TX_PACKING_CFG0, txPack.cfg0);
    wr(gSe6, DAGU_BT_GENI_TX_PACKING_CFG1, txPack.cfg1);
    wr(gSe6, DAGU_BT_GENI_RX_PACKING_CFG0, rxPack.cfg0);
    wr(gSe6, DAGU_BT_GENI_RX_PACKING_CFG1, rxPack.cfg1);
    wr(gSe6, DAGU_BT_GENI_BYTE_GRAN, 0u); /* 4 x 8: geni_se_config_packing() writes bpw / 16 */

    wr(gSe6, DAGU_BT_UART_LOOPBACK_CFG, 0u);
    /* No parity (TX_PAR_EN clear), CTS masked: this link is two-wire, the pads' RTS/CTS stay muxed
     * to qup6 but the sequencer must not wait on a line the module only drives once it is awake. */
    wr(gSe6, DAGU_BT_UART_TX_TRANS_CFG, DAGU_BT_UART_CTS_MASK);
    wr(gSe6, DAGU_BT_UART_TX_PARITY_CFG, 0u);
    wr(gSe6, DAGU_BT_UART_RX_TRANS_CFG, 0u);
    wr(gSe6, DAGU_BT_UART_RX_PARITY_CFG, 0u);
    wr(gSe6, DAGU_BT_UART_TX_WORD_LEN, DAGU_BT_DATA_BITS_8);
    wr(gSe6, DAGU_BT_UART_RX_WORD_LEN, DAGU_BT_DATA_BITS_8);
    wr(gSe6, DAGU_BT_UART_TX_STOP_BIT_LEN, DAGU_BT_TX_STOP_BIT_LEN_1);
    wr(gSe6, DAGU_BT_UART_RX_STALE_CNT, DAGU_BT_UART_RX_STALE_BITS);

    /* RX watermarks. Seeding both from the RX FIFO depth the SE reports (SE_HW_PARAM_1 bits 21:16)
     * is what msm_geni_serial.c:2289 set_rfr_wm() and J716fWcnProbe.cpp both do. */
    gState.rxWatermark = 1u;
    gState.rxRfrWatermark = daguBtRxRfrWatermark(daguBtFifoDepth(gState.hwParam1));
    wr(gSe6, DAGU_BT_GENI_RX_WATERMARK_REG, gState.rxWatermark);
    wr(gSe6, DAGU_BT_GENI_RX_RFR_WATERMARK_REG, gState.rxRfrWatermark);

    /* Hand RFR back to the hardware. A bootloader that wanted the controller to stay quiet leaves
     * UART_MANUAL_RFR at UART_MANUAL_RFR_EN | UART_RFR_NOT_READY (0x80000002 -- what the reference's
     * uart6SetFlow(false) writes), and if that word survives, no RX_RFR_WATERMARK can ever open the
     * line: the module is told "flow off" forever and answers nothing. Zero is the word both proven
     * initialisers write (J716fWcnProbe.cpp initUart6Common(); msm_geni_serial_set_termios() for the
     * hardware-flow-control case). */
    wr(gSe6, DAGU_BT_UART_MANUAL_RFR, 0u);

    wr(gSe6, DAGU_BT_GENI_SER_M_CLK_CFG, gState.serClkCfg);
    wr(gSe6, DAGU_BT_GENI_SER_S_CLK_CFG, gState.serClkCfg);
    /* GENI_CLK_SEL = 0 (CLK_SEL bits 2:0, qcom-geni-se.h:169-170): the SE's own clock domain. Written
     * explicitly because the divider in SER_M/S_CLK_CFG only means something inside that domain, so a
     * bootloader that left this SE on another select would turn 0x41 into a baud nobody programmed.
     * The port that runs on this SoC writes the same 0 at the same point (J716fWcnProbe.cpp:513). */
    wr(gSe6, DAGU_BT_GENI_CLK_SEL, DAGU_BT_GENI_CLK_SEL_SE);

    const UINT32 clkCfg = rd(gSe6, DAGU_BT_GENI_SER_M_CLK_CFG);
    gState.serSClkCfg = rd(gSe6, DAGU_BT_GENI_SER_S_CLK_CFG);
    gState.clkSel = rd(gSe6, DAGU_BT_GENI_CLK_SEL) & DAGU_BT_GENI_CLK_SEL_MASK;
    const UINT32 wordLen = rd(gSe6, DAGU_BT_UART_TX_WORD_LEN);
    const UINT32 stopLen = rd(gSe6, DAGU_BT_UART_TX_STOP_BIT_LEN);
    const UINT32 transCfg = rd(gSe6, DAGU_BT_UART_TX_TRANS_CFG);
    gState.pack0 = rd(gSe6, DAGU_BT_GENI_TX_PACKING_CFG0);
    gState.pack1 = rd(gSe6, DAGU_BT_GENI_TX_PACKING_CFG1);
    const UINT32 rxPack0 = rd(gSe6, DAGU_BT_GENI_RX_PACKING_CFG0);
    const UINT32 rfrWm = rd(gSe6, DAGU_BT_GENI_RX_RFR_WATERMARK_REG) & DAGU_BT_FIFO_DEPTH_MASK;
    const UINT32 manualRfr = rd(gSe6, DAGU_BT_UART_MANUAL_RFR);
    if (clkCfg != gState.serClkCfg || gState.serSClkCfg != gState.serClkCfg ||
        gState.clkSel != DAGU_BT_GENI_CLK_SEL_SE || wordLen != DAGU_BT_DATA_BITS_8 ||
        stopLen != DAGU_BT_TX_STOP_BIT_LEN_1 || transCfg != DAGU_BT_UART_CTS_MASK ||
        gState.pack0 != txPack.cfg0 || gState.pack1 != txPack.cfg1 ||
        rxPack0 != rxPack.cfg0 || rfrWm != gState.rxRfrWatermark || manualRfr != 0u) {
        ok = false;
        LOG_ERROR(TAG_BLUETOOTH, BT_CORE,
                  "UART readback mismatch: clk=0x%x s_clk=0x%x clk_sel=%u words=%u stop=%u "
                  "trans=0x%x pack=0x%x/0x%x rxpack=0x%x rfr_wm=%u manual_rfr=0x%x\n",
                  (unsigned)clkCfg, (unsigned)gState.serSClkCfg, (unsigned)gState.clkSel,
                  (unsigned)wordLen, (unsigned)stopLen, (unsigned)transCfg,
                  (unsigned)gState.pack0, (unsigned)gState.pack1, (unsigned)rxPack0,
                  (unsigned)rfrWm, (unsigned)manualRfr);
    }
    LOG_DEBUG(TAG_BLUETOOTH, BT_CORE,
              "uart 8N1 clk=0x%08x s_clk=0x%08x clk_sel=%u words=%u stop=%u trans=0x%08x "
              "pack=0x%08x/0x%08x rxpack=0x%x wm=%u rfr_wm=%u manual_rfr=0x%x\n",
              (unsigned)clkCfg, (unsigned)gState.serSClkCfg, (unsigned)gState.clkSel,
              (unsigned)wordLen, (unsigned)stopLen, (unsigned)transCfg,
              (unsigned)gState.pack0, (unsigned)gState.pack1, (unsigned)rxPack0,
              (unsigned)gState.rxWatermark, (unsigned)gState.rxRfrWatermark,
              (unsigned)manualRfr);
    return ok;
}

/* ---------------------------------------------------------------------------------------------
 * Stage 8a: one HCI command into the TX FIFO.
 *
 * The order is the console writer's (__msm_geni_serial_console_write): announce the length, start
 * the sequencer, then push entries. What is different from the console -- and what this driver now
 * does -- is how progress is observed. Completion is read from GENI_STATUS (M_GENI_CMD_ACTIVE) plus
 * TX_FIFO_STATUS (the FIFO drained), the two registers that always reflect the sequencer, and not
 * from M_CMD_DONE: the top-level SE interrupt is kept at 0 here (no handler could clear a
 * level-triggered line), and the FIFO-mode port that is proven on this hardware polls exactly those
 * two registers with the same top-level enable (J716fWcnProbe.cpp uart6SendFifo()). M_IRQ_STATUS is
 * still read, but only to explain a failure.
 * ------------------------------------------------------------------------------------------- */

/* One more FIFO entry has to fit before it is written; polling the FIFO level is what the proven
 * port does before every push and it cannot be fooled by a status bit nobody forwarded. */
BOOL waitTxFifoSpace(VOID)
{
    const UINT32 depth = daguBtFifoDepth(gState.hwParam0);
    const UINT32 limit = (depth > 1u) ? (depth - 1u) : 1u;

    for (UINT32 i = 0u; i < DAGU_BT_TX_DONE_TIMEOUT_US; i++) {
        if ((rd(gSe6, DAGU_BT_GENI_TX_FIFO_STATUS) & DAGU_BT_TX_FIFO_WC_MASK) < limit) {
            return true;
        }
        IODelay(1u);
    }
    return false;
}

/* Snapshot the registers that explain a GENI failure, so `bt.status` can print them whatever the
 * run ended with (success included: the same line is what a later regression is compared against). */
VOID captureGeniDiagnostics(VOID)
{
    gState.uartStatusAfter = rd(gSe6, DAGU_BT_GENI_STATUS);
    gState.mIrq = rd(gSe6, DAGU_BT_GENI_M_IRQ_STATUS);
    gState.sIrq = rd(gSe6, DAGU_BT_GENI_S_IRQ_STATUS);
    gState.txFifoStatus = rd(gSe6, DAGU_BT_GENI_TX_FIFO_STATUS);
    gState.rxFifoStatus = rd(gSe6, DAGU_BT_GENI_RX_FIFO_STATUS);
    gState.ios = rd(gSe6, DAGU_BT_GENI_IOS);
}

/* `tries` is the busy-wait budget in microseconds, not a constant: a 249-byte TLV segment takes
 * 21.6 ms on a 115200 UART, which is *longer* than DAGU_BT_TX_DONE_TIMEOUT_US (20 ms). Phase A's
 * four- and five-byte frames never hit that, phase B's segment download hits it on every single
 * one -- a fixed budget would report `tx-fail` on a perfectly healthy slow link. */
BOOL uartSendFrameTimed(const UINT8 *frame, UINT32 length, UINT32 tries)
{
    gState.txLen = length;

    /* A sequencer still busy from a previous owner swallows the M_CMD0 below. */
    UINT32 status = 0u;
    if (!waitBits(gSe6, DAGU_BT_GENI_STATUS, DAGU_BT_M_GENI_CMD_ACTIVE, 0u,
                  tries, &status)) {
        LOG_WARN(TAG_BLUETOOTH, BT_CORE, "TX sequencer busy before start (status=0x%08x)\n",
                 (unsigned)status);
        if (!resetSequencer(false)) {
            gState.txIrq = rd(gSe6, DAGU_BT_GENI_M_IRQ_STATUS);
            return false;
        }
    }

    wr(gSe6, DAGU_BT_GENI_M_IRQ_CLEAR, 0xffffffffu);
    wr(gSe6, DAGU_BT_GENI_TX_WATERMARK_REG, DAGU_BT_TX_WATERMARK_WORDS);
    wr(gSe6, DAGU_BT_UART_TX_TRANS_LEN, length);
    wr(gSe6, DAGU_BT_GENI_M_CMD0, (DAGU_BT_UART_START_TX << DAGU_BT_CMD_OPCODE_SHIFT));

    /* Four bytes per FIFO entry, little endian: that is what TX_PACKING_CFG0/1 were just programmed
     * for, and the entry count has to satisfy the byte count UART_TX_TRANS_LEN announced. */
    for (UINT32 i = 0u; i < length; i += DAGU_BT_TX_FIFO_BYTES_DEF) {
        UINT32 word = 0u;
        for (UINT32 b = 0u; b < DAGU_BT_TX_FIFO_BYTES_DEF; b++) {
            if (i + b < length) {
                word |= (UINT32)frame[i + b] << (8u * b);
            }
        }
        if (!waitTxFifoSpace()) {
            LOG_ERROR(TAG_BLUETOOTH, BT_CORE, "TX FIFO never had room (status=0x%08x)\n",
                      (unsigned)rd(gSe6, DAGU_BT_GENI_TX_FIFO_STATUS));
            (void)resetSequencer(false);
            return false;
        }
        wr(gSe6, DAGU_BT_GENI_TX_FIFOn, word);
    }

    /* Two phases, because "the sequencer is idle" is also true for the few cycles between writing
     * M_CMD0 and the command being armed: accept completion only after the command was seen to run,
     * otherwise a dropped START_TX would be reported as a completed transfer. */
    BOOL started = false;
    BOOL complete = false;
    for (UINT32 i = 0u; i < tries; i++) {
        const UINT32 seqStatus = rd(gSe6, DAGU_BT_GENI_STATUS);
        const UINT32 fifo = rd(gSe6, DAGU_BT_GENI_TX_FIFO_STATUS) & DAGU_BT_TX_FIFO_WC_MASK;
        if ((seqStatus & DAGU_BT_M_GENI_CMD_ACTIVE) != 0u || fifo != 0u) {
            started = true;
            IODelay(1u);
            continue;
        }
        if (started) {
            complete = true;
            break;
        }
        IODelay(1u);
    }

    gState.txIrq = rd(gSe6, DAGU_BT_GENI_M_IRQ_STATUS);
    if (!complete) {
        LOG_ERROR(TAG_BLUETOOTH, BT_CORE,
                  "TX command did not complete (status=0x%08x tx_fifo=0x%08x irq=0x%08x)\n",
                  (unsigned)rd(gSe6, DAGU_BT_GENI_STATUS),
                  (unsigned)rd(gSe6, DAGU_BT_GENI_TX_FIFO_STATUS),
                  (unsigned)gState.txIrq);
        /* Cancel then abort, so a stuck sequencer does not stay stuck and hold the SE for the next
         * run (the console's own fallback). */
        (void)resetSequencer(false);
        return false;
    }

    wr(gSe6, DAGU_BT_GENI_M_IRQ_CLEAR, rd(gSe6, DAGU_BT_GENI_M_IRQ_STATUS));
    LOG_DEBUG(TAG_BLUETOOTH, BT_CORE, "tx %u bytes, irq=0x%08x status=0x%08x\n", (unsigned)length,
              (unsigned)gState.txIrq, (unsigned)rd(gSe6, DAGU_BT_GENI_STATUS));
    return true;
}

/* The phase A budget: every frame it sends is four or five bytes, so 20 ms is four orders of
 * magnitude of headroom. Phase B calls uartSendFrameTimed() with its own budget instead. */
BOOL uartSendFrame(const UINT8 *frame, UINT32 length)
{
    return uartSendFrameTimed(frame, length, DAGU_BT_TX_DONE_TIMEOUT_US);
}

/* Stage 8b: start the secondary (RX) sequencer so incoming bytes land in the FIFO while the
 * command is still going out. UART_PARAM_RFR_OPEN asks the SE to drive RFR, which is only meaningful
 * because configureUart() programmed RX_RFR_WATERMARK_REG first. */
VOID uartStartRx(VOID)
{
    gState.sCmdWord = daguBtStartReadWord();
    wr(gSe6, DAGU_BT_GENI_S_CMD0, gState.sCmdWord);
    __asm__ volatile("dsb sy" ::: "memory");
    /* Read the sequencer back immediately: `S_GENI_CMD_ACTIVE` being set here is the only proof
     * that the read was armed. It is 0 again by the time the run ends (uartStopRx cancels it), so
     * a `st=0x00000000` at the end of a failed run says nothing on its own -- this does. */
    gState.sStatusArmed = rd(gSe6, DAGU_BT_GENI_STATUS);
    gState.iosAfterArm = rd(gSe6, DAGU_BT_GENI_IOS);
}

/* Stop the RX sequencer the same way the TX path recovers from a stuck command: cancel, then abort,
 * watching GENI_STATUS. Waiting on S_CMD_CANCEL instead would never be satisfied here, because the
 * secondary sequencer's enable only carries the RX FIFO watermark/last bits (see selectFifoMode()). */
VOID uartStopRx(VOID)
{
    (void)resetSequencer(true);
    wr(gSe6, DAGU_BT_GENI_S_IRQ_CLEAR, rd(gSe6, DAGU_BT_GENI_S_IRQ_STATUS));
}

/* Collect whatever the RX FIFO holds right now into `gState.rxTail`, and say how many bytes that was.
 *
 * This exists because of the v64 run: `rx_fifo=0x90000001` (one entry, RX_LAST and
 * RX_LAST_BYTE_VALID set) while `bt.status` said `rx=0 data=-`. The byte was not lost by the SE --
 * uartReadBytes() gave up first, and the *cancel* in uartStopRx() is what makes the sequencer hand
 * its partial entry to the FIFO. A probe that stops at that point throws away the only bytes the
 * wire ever carried, which is exactly the evidence needed to tell "the module is silent" from "the
 * module answered and the read was one poll too early".
 *
 * RX packing is 1 x 8, so one entry is one byte (see uartReadBytes). The loop is bounded by
 * DAGU_BT_RX_TAIL_TRIES so a FIFO status word that never settles cannot hold the boot. */
UINT32 collectRxTail(VOID)
{
    UINT32 added = 0u;
    for (UINT32 round = 0u; round < DAGU_BT_RX_TAIL_TRIES; round++) {
        const UINT32 words = rd(gSe6, DAGU_BT_GENI_RX_FIFO_STATUS) & DAGU_BT_RX_FIFO_WC_MASK;
        if (words == 0u) {
            break;
        }
        for (UINT32 w = 0u; w < words; w++) {
            const UINT8 byte = (UINT8)(rd(gSe6, DAGU_BT_GENI_RX_FIFOn) & 0xffu);
            if (gState.rxTailLen < sizeof(gState.rxTail)) {
                gState.rxTail[gState.rxTailLen++] = byte;
                added++;
            }
        }
    }
    const UINT32 sirq = rd(gSe6, DAGU_BT_GENI_S_IRQ_STATUS);
    if (sirq != 0u) {
        wr(gSe6, DAGU_BT_GENI_S_IRQ_CLEAR, sirq);
    }
    if (added != 0u) {
        (void)daguBtHciRecordFrame(&gTrace, nowNs(), 0u,
                                   gState.rxTail + (gState.rxTailLen - added), added);
        LOG_WARN(TAG_BLUETOOTH, BT_CORE,
                 "RX FIFO still held %u byte(s) when the read stopped; kept as rx_tail\n",
                 (unsigned)added);
    }
    return added;
}

/* Every exit from an exchange goes through here: stop the RX sequencer, then keep what it flushed.
 * Splitting these is what the v64 log needed -- uartStopRx() alone drops the tail on the floor. */
VOID uartFinishRx(VOID)
{
    uartStopRx();
    (void)collectRxTail();
}

/* Declared here because the drain below is defined before the absorber and both are internal. */
VOID uartIbsAbsorb(UINT8 byte);

/* Discard anything already sitting in the RX FIFO before a run: the controller may have emitted
 * ROM boot noise before it was reset, and a stale byte would frame the first event wrongly. Bounded
 * so a wedged FIFO status cannot spin here. The secondary sequencer's status bits are cleared as we
 * go, which is what re-arms them for the run that follows (J716fWcnProbe.cpp uart6DrainRx()).
 *
 * The three QCA IBS control codes are *not* rubbish to be dropped. 0xFE says the controller has
 * gone to sleep (the next frame needs a 0xFD first), 0xFD is a WAKE_IND owed a 0xFC, and 0xFC is
 * the acknowledgement of a wake we sent. v81 threw them away here and then wrote HCI_Reset into a
 * sleeping UART -- the exact hand-off this function is part of, so the codes go through the same
 * absorber the polled reader uses (uartIbsAbsorb) and keep `gState.ibsAsleep` honest. */
VOID uartDrainRx(VOID)
{
    for (UINT32 i = 0u; i < 64u; i++) {
        const UINT32 sirq = rd(gSe6, DAGU_BT_GENI_S_IRQ_STATUS);
        if ((rd(gSe6, DAGU_BT_GENI_RX_FIFO_STATUS) & DAGU_BT_RX_FIFO_WC_MASK) == 0u) {
            if (sirq != 0u) {
                wr(gSe6, DAGU_BT_GENI_S_IRQ_CLEAR, sirq);
            }
            return;
        }
        const UINT8 byte = (UINT8)(rd(gSe6, DAGU_BT_GENI_RX_FIFOn) & 0xffu);
        if (daguBtH4IsIbsCode(byte)) {
            uartIbsAbsorb(byte);
        }
        if (sirq != 0u) {
            wr(gSe6, DAGU_BT_GENI_S_IRQ_CLEAR, sirq);
        }
    }
}

/* QCA IBS on the polled path. The interrupt engine recognises these three codes in HUNT
 * (DaguBtTransportCore.h §3); this half has to do the same, because Phase B's 3 s scan, the
 * post-download read-backs and `bt.probe` all read the FIFO themselves and never attach SPI 607.
 * Measured on v72: 50 one-byte reads, all 0xFD, all refused as noise by the polled framing, exactly
 * as the interrupt engine refused them. A WAKE_IND is answered with one 0xFC here and nowhere else;
 * 0xFE/0xFC are absorbed and counted.
 *
 * The two counters are the polled path's own (`bt.irqtest`'s engine has its own); `bt.status`
 * prints both, which is how a run can tell "the controller asked to wake and nobody answered" from
 * "it never asked". */
VOID uartIbsAbsorb(UINT8 byte)
{
    if (byte == DAGU_BT_IBS_WAKE_IND) {
        gState.ibsWake++;
        gState.ibsAsleep = 0u;
        const UINT8 ack[1] = {DAGU_BT_IBS_WAKE_ACK};
        if (uartSendFrameTimed(ack, 1u, DAGU_BT_TX_DONE_TIMEOUT_US)) {
            gState.ibsAck++;
        }
        return;
    }
    if (byte == DAGU_BT_IBS_SLEEP_IND) {
        gState.ibsSleep++;
        gState.ibsAsleep = 1u;
        return;
    }
    gState.ibsAckRx++; /* 0xFC: the controller acknowledged a WAKE_IND we sent */
    gState.ibsAsleep = 0u;
}

/* The polled half of "wake before you send". If the controller's last IBS word was SLEEP_IND, do
 * what the reference port does before its command: one 0xFD, a 20 ms settle, then the frame
 * (J716fWcnProbe.cpp:1183-1190 sends WAKE_IND, IOSleep(20), drains and retries). Best effort -- the
 * command is written either way, because a controller that ignores the handshake should cost a
 * frame's latency, not the command. */
VOID uartWakeIfAsleep(VOID)
{
    if (gState.ibsAsleep == 0u) {
        return;
    }
    const UINT8 ind[1] = {DAGU_BT_IBS_WAKE_IND};
    if (!uartSendFrameTimed(ind, 1u, DAGU_BT_TX_DONE_TIMEOUT_US)) {
        return;
    }
    gState.ibsWakeTx++;
    for (UINT32 ms = 0u; ms < DAGU_BT_IBS_WAKE_WAIT_MS; ms++) {
        IODelay(1000u);
    }
    gState.ibsAsleep = 0u;
}

/* Read exactly `want` bytes out of the RX FIFO. RX packing is 1 x 8 bits (configureUart), so every
 * RX FIFO entry holds exactly one byte in its low 8 bits -- the same convention the FIFO-polling port
 * uses (`rd32(RX_FIFO) & 0xFF` per entry). The old reader took four bytes out of every entry and
 * leaned on RX_LAST/RX_LAST_BYTE_VALID to trim the tail, which is right for 4 x 8 packing and wrong
 * for this one: it would have read three bytes of a following entry per entry, i.e. three quarters
 * of the answer would have been garbage even with the FIFO working.
 *
 * `atFrameStart` says the first byte of this read is a frame boundary, so an IBS control code in
 * front of it is absorbed instead of being handed to the caller as an H4 byte. Payload reads pass
 * false: inside a frame a 0xFD byte is data (an LE advertising report can carry any byte). */
BOOL uartReadBytes(UINT8 *out, UINT32 want, UINT32 *got, BOOL atFrameStart)
{
    UINT32 have = 0u;
    for (UINT32 elapsedMs = 0u; elapsedMs <= DAGU_BT_RX_TIMEOUT_MS && have < want; elapsedMs++) {
        const UINT32 words = rd(gSe6, DAGU_BT_GENI_RX_FIFO_STATUS) & DAGU_BT_RX_FIFO_WC_MASK;
        if (words == 0u) {
            IODelay(1000u);
            continue;
        }
        for (UINT32 w = 0u; w < words && have < want; w++) {
            const UINT8 byte = (UINT8)(rd(gSe6, DAGU_BT_GENI_RX_FIFOn) & 0xffu);
            if (have == 0u && atFrameStart && daguBtH4IsIbsCode(byte)) {
                uartIbsAbsorb(byte);
                continue;
            }
            out[have++] = byte;
        }
        const UINT32 sirq = rd(gSe6, DAGU_BT_GENI_S_IRQ_STATUS);
        if (sirq != 0u) {
            wr(gSe6, DAGU_BT_GENI_S_IRQ_CLEAR, sirq);
        }
    }
    *got = have;
    return have >= want;
}

/* Stage 8: the exchange. The H4 event header is read first (3 bytes), then exactly the parameter
 * length it announces, so a controller that answers with a longer or different event is reported
 * instead of being mis-framed. */
BOOL exchangeHciReset(VOID)
{
    UINT8 frame[DAGU_BT_HCI_MAX_FRAME];
    const UINTN frameLen = daguBtBuildHciReset(frame, sizeof(frame));
    if (frameLen != DAGU_BT_HCI_RESET_FRAME_LEN) {
        LOG_ERROR(TAG_BLUETOOTH, BT_CORE, "HCI_Reset frame built as %u bytes\n",
                  (unsigned)frameLen);
        gState.outcome = DAGU_BT_PROBE_TX_FAIL;
        return false;
    }

    gState.hciAttempted = 1u;
    uartDrainRx();
    uartStartRx();
    const BOOL sent = uartSendFrame(frame, (UINT32)frameLen);
    (void)daguBtHciRecordFrame(&gTrace, nowNs(), 1u, frame, (UINT32)frameLen);
    if (!sent) {
        gState.outcome = DAGU_BT_PROBE_TX_FAIL;
        uartFinishRx();
        return false;
    }

    UINT8 header[DAGU_BT_HCI_EVT_HDR_LEN];
    UINT32 got = 0u;
    if (!uartReadBytes(header, DAGU_BT_HCI_EVT_HDR_LEN, &got, true)) {
        /* Keep every byte that did arrive, including the ones the cancel flushes: this is the run
         * whose whole diagnostic value is those bytes. */
        for (UINT32 i = 0u; i < got; i++) {
            gState.rx[i] = header[i];
        }
        gState.rxLen = got;
        if (got != 0u) {
            (void)daguBtHciRecordFrame(&gTrace, nowNs(), 0u, header, got);
        }
        uartFinishRx();
        LOG_WARN(TAG_BLUETOOTH, BT_CORE,
                 "no H4 event within %u ms (%u of 3 header bytes, %u more in the FIFO)\n",
                 (unsigned)DAGU_BT_RX_TIMEOUT_MS, (unsigned)got, (unsigned)gState.rxTailLen);
        gState.outcome = DAGU_BT_PROBE_RX_TIMEOUT;
        return false;
    }

    /* A first byte that is not the H4 event indicator means the bytes are not an HCI event at all
     * (module boot noise, a MISO line on the wrong pad, or the wrong baud). Do not read a payload
     * length out of a frame whose type is unknown -- report the three bytes and stop. */
    if (header[0] != DAGU_BT_H4_EVENT) {
        for (UINT32 i = 0u; i < DAGU_BT_HCI_EVT_HDR_LEN; i++) {
            gState.rx[i] = header[i];
        }
        gState.rxLen = DAGU_BT_HCI_EVT_HDR_LEN;
        (void)daguBtHciRecordFrame(&gTrace, nowNs(), 0u, header, DAGU_BT_HCI_EVT_HDR_LEN);
        LOG_WARN(TAG_BLUETOOTH, BT_CORE, "first RX byte 0x%02x is not an H4 event (0x04)\n",
                 (unsigned)header[0]);
        gState.parseStatus = DAGU_BT_PARSE_NOT_EVENT;
        gState.outcome = DAGU_BT_PROBE_BAD_EVENT;
        uartFinishRx();
        return false;
    }

    /* Keep the header, then the payload it announces; `rx` is the one place the console reads the
     * exchange from. */
    for (UINT32 i = 0u; i < DAGU_BT_HCI_EVT_HDR_LEN; i++) {
        gState.rx[i] = header[i];
    }
    const UINT32 paramLen = header[2];
    UINT32 total = DAGU_BT_HCI_EVT_HDR_LEN;
    if (DAGU_BT_HCI_EVT_HDR_LEN + paramLen <= sizeof(gState.rx)) {
        UINT32 payload = 0u;
        if (paramLen != 0u) {
            (void)uartReadBytes(gState.rx + DAGU_BT_HCI_EVT_HDR_LEN, paramLen, &payload, false);
        }
        total = DAGU_BT_HCI_EVT_HDR_LEN + payload;
    } else {
        LOG_WARN(TAG_BLUETOOTH, BT_CORE, "event announces %u parameters, buffer is %u\n",
                 (unsigned)paramLen, (unsigned)(sizeof(gState.rx) - DAGU_BT_HCI_EVT_HDR_LEN));
    }
    gState.rxLen = total;
    (void)daguBtHciRecordFrame(&gTrace, nowNs(), 0u, gState.rx, total);
    uartFinishRx();

    if (total < DAGU_BT_HCI_EVT_HDR_LEN + paramLen || total < DAGU_BT_HCI_RESET_EVENT_LEN) {
        LOG_WARN(TAG_BLUETOOTH, BT_CORE, "incomplete event: %u of %u bytes\n", (unsigned)total,
                 (unsigned)(DAGU_BT_HCI_EVT_HDR_LEN + paramLen));
        gState.outcome = DAGU_BT_PROBE_RX_TIMEOUT;
        return false;
    }

    UINT8 status = 0xffu;
    gState.parseStatus = daguBtMatchCommandComplete(gState.rx, total, DAGU_BT_HCI_OP_RESET, &status);
    gState.hciStatus = status;
    if (gState.parseStatus == DAGU_BT_PARSE_STATUS) {
        LOG_WARN(TAG_BLUETOOTH, BT_CORE, "HCI_Reset answered status 0x%02x\n", (unsigned)status);
        gState.outcome = DAGU_BT_PROBE_STATUS_NONZERO;
        return false;
    }
    if (gState.parseStatus != DAGU_BT_PARSE_OK) {
        LOG_WARN(TAG_BLUETOOTH, BT_CORE, "event is not the HCI_Reset Command Complete (%s)\n",
                 daguBtParseStatusName(gState.parseStatus));
        gState.outcome = DAGU_BT_PROBE_BAD_EVENT;
        return false;
    }
    gState.hciResetOk = 1u;
    return true;
}

/* ---------------------------------------------------------------------------------------------
 * Stage 8: the handshake the module will actually answer.
 *
 * A QCA6390 that has just been released from reset is in its ROM boot stage. That stage does not
 * implement the HCI command interpreter, so `01 03 0C 00` is a frame it has no reason to answer --
 * which is precisely what `outcome=rx-timeout` with `rx_fifo=0x00000000 s_irq=0x00000000 ios=0x7`
 * said on 2026-12-10. What it *does* answer is EDL_PATCH_VER_REQ: opcode 0xFC00 with one parameter
 * byte 0x19, i.e. `01 00 FC 01 19` (btqca.c:40-42, btqca.h:21-24). Every reference that has this
 * part working sends that first -- drivers/bluetooth/hci_qca.c:1166-1181 for "ROME setup", and
 * refs/.../J716fWcnProbe.cpp:1041-1046 on the board this bring-up is modelled on. HCI_Reset only
 * appears at btqca.c:385, inside qca_uart_setup(), *after* the TLV patch download.
 *
 * The answer carries struct rome_version, so a pass here proves the three things the RX timeout
 * could not distinguish: the pads are muxed right, the SE is clocked right, and the module is
 * powered and out of reset.
 * ------------------------------------------------------------------------------------------- */
BOOL exchangeQcaVersion(VOID)
{
    UINT8 frame[DAGU_BT_HCI_MAX_FRAME];
    const UINTN frameLen = daguBtBuildQcaEdlGetVersion(frame, sizeof(frame));
    if (frameLen != DAGU_BT_QCA_VER_FRAME_LEN) {
        LOG_ERROR(TAG_BLUETOOTH, BT_CORE, "EDL_PATCH_VER_REQ built as %u bytes\n",
                  (unsigned)frameLen);
        return false;
    }

    gState.qcaAttempted = 1u;
    gState.qcaTxLen = (UINT32)frameLen;
    uartDrainRx();
    uartStartRx();
    const BOOL sent = uartSendFrame(frame, (UINT32)frameLen);
    (void)daguBtHciRecordFrame(&gTrace, nowNs(), 1u, frame, (UINT32)frameLen);
    gState.iosAfterTx = rd(gSe6, DAGU_BT_GENI_IOS);
    if (!sent) {
        gState.outcome = DAGU_BT_PROBE_TX_FAIL;
        uartFinishRx();
        return false;
    }

    UINT8 header[DAGU_BT_HCI_EVT_HDR_LEN];
    UINT32 got = 0u;
    if (!uartReadBytes(header, DAGU_BT_HCI_EVT_HDR_LEN, &got, true)) {
        for (UINT32 i = 0u; i < got; i++) {
            gState.rx[i] = header[i];
        }
        gState.rxLen = got;
        if (got != 0u) {
            (void)daguBtHciRecordFrame(&gTrace, nowNs(), 0u, header, got);
        }
        uartFinishRx();
        gState.qcaRxLen = got + gState.rxTailLen;
        LOG_WARN(TAG_BLUETOOTH, BT_CORE,
                 "no answer to EDL_PATCH_VER_REQ within %u ms (%u of 3 header bytes, %u more in "
                 "the FIFO)\n",
                 (unsigned)DAGU_BT_RX_TIMEOUT_MS, (unsigned)got, (unsigned)gState.rxTailLen);
        gState.outcome = DAGU_BT_PROBE_RX_TIMEOUT;
        return false;
    }
    for (UINT32 i = 0u; i < DAGU_BT_HCI_EVT_HDR_LEN; i++) {
        gState.rx[i] = header[i];
    }

    const UINT32 paramLen = header[2];
    UINT32 total = DAGU_BT_HCI_EVT_HDR_LEN;
    if (DAGU_BT_HCI_EVT_HDR_LEN + paramLen <= sizeof(gState.rx)) {
        UINT32 payload = 0u;
        if (paramLen != 0u) {
            (void)uartReadBytes(gState.rx + DAGU_BT_HCI_EVT_HDR_LEN, paramLen, &payload, false);
        }
        total = DAGU_BT_HCI_EVT_HDR_LEN + payload;
    }
    gState.rxLen = total;
    gState.qcaRxLen = total;
    (void)daguBtHciRecordFrame(&gTrace, nowNs(), 0u, gState.rx, total);
    uartFinishRx();

    DaguBtQcaVersion version = {0u, 0u, 0u, 0u, 0u};
    gState.qcaParseStatus = daguBtParseQcaVersion(gState.rx, total, &version);
    if (gState.qcaParseStatus != DAGU_BT_PARSE_OK) {
        LOG_WARN(TAG_BLUETOOTH, BT_CORE, "version answer (%u bytes) did not decode: %s\n",
                 (unsigned)total, daguBtParseStatusName(gState.qcaParseStatus));
        gState.outcome = DAGU_BT_PROBE_BAD_EVENT;
        return false;
    }

    gState.qcaVerOk = 1u;
    gState.qcaVerEvent = version.eventCode;
    gState.qcaProductId = version.productId;
    gState.qcaPatchVer = version.patchVer;
    gState.qcaRomVersion = version.romVersion;
    gState.qcaSocId = version.socId;
    LOG_INFO(TAG_BLUETOOTH, BT_CORE,
             "QCA version via 0x%02x: product=0x%08x patch=0x%04x rom=0x%04x soc=0x%08x\n",
             (unsigned)version.eventCode, (unsigned)version.productId,
             (unsigned)version.patchVer, (unsigned)version.romVersion, (unsigned)version.socId);
    return true;
}

/* ---------------------------------------------------------------------------------------------
 * `bt.probe loopback`: prove the SE itself before blaming the module.
 *
 * SE_UART_LOOPBACK_CFG = 1 (SE_UART_LOOPBACK_CFG, msm_geni_serial.c:43-47 TX_RX_LOOPBACK) shorts the
 * sequencer's TX back into its own RX, so the five-byte pattern goes out through the packing, the
 * divider and the UART protocol block and comes back without touching a pad, a rail or the QCA6390.
 * That is the measurement that separates "this UART works and the module is silent" from "this UART
 * never worked" -- which no amount of RX-FIFO diagnostics on a quiet wire can tell apart.
 *
 * The short is dropped again on *every* exit, failures included: a loopback left enabled would make
 * the next HCI exchange read its own request back as the answer, which looks exactly like a working
 * link and is the worst possible result for a diagnostic.
 * ------------------------------------------------------------------------------------------- */
VOID runLoopback(VOID)
{
    UINT8 pattern[DAGU_BT_LOOPBACK_BYTES];
    UINT32 got = 0u;
    UINT32 status = DAGU_BT_LOOPBACK_NOT_RUN;

    if (__atomic_exchange_n(&gBusy, 1u, __ATOMIC_ACQ_REL) != 0u) {
        LOG_WARN(TAG_BLUETOOTH, BT_CORE, "probe already running; loopback not started\n");
        return;
    }

    gState.attempted = true;
    gState.bootRun = false;
    gState.txLen = 0u;
    gState.loopbackGot = 0u;
    gState.loopbackStatus = DAGU_BT_LOOPBACK_NOT_RUN;
    gState.loopbackCfgReadback = 0xffffffffu;
    for (UINT32 i = 0u; i < DAGU_BT_LOOPBACK_BYTES; i++) {
        pattern[i] = daguBtLoopbackByte(i);
        gState.loopbackTx[i] = pattern[i];
        gState.loopbackRx[i] = 0u;
    }

    /* Both windows, unconditionally: programSe6Clock() reads GCC before it touches SE6, so a
     * loopback that mapped only the SE would take exactly the null dereference this path exists to
     * avoid. Each window is mapped only if it is not already live, and both must be live before
     * anything dereferences them. */
    const BOOL gccReady = windowMapped(gGcc) ||
                          mapWindow(&gGcc, (UINT64)DAGU_GCC_BASE, (UINT64)kGccWindowBytes);
    const BOOL se6Ready = windowMapped(gSe6) ||
                          mapWindow(&gSe6, DAGU_BT_SE6_BASE_PHYS, (UINT64)kSe6WindowBytes);

    if (!gccReady || !se6Ready || !windowMapped(gGcc) || !windowMapped(gSe6)) {
        LOG_ERROR(TAG_BLUETOOTH, BT_CORE,
                  "loopback needs both windows (gcc=%s se6=%s); nothing programmed\n",
                  windowMapped(gGcc) ? "mapped" : "unmapped",
                  windowMapped(gSe6) ? "mapped" : "unmapped");
        status = DAGU_BT_LOOPBACK_NO_WINDOW;
    } else if (!programSe6Clock()) {
        status = DAGU_BT_LOOPBACK_CLK_FAIL;
    } else if (!readGeniIdentity()) {
        status = DAGU_BT_LOOPBACK_NO_FW;
    } else if (!configureUart()) {
        status = DAGU_BT_LOOPBACK_NO_FW;
    } else {
        wr(gSe6, DAGU_BT_UART_LOOPBACK_CFG, DAGU_BT_UART_LOOPBACK_TX_RX);
        uartDrainRx();
        uartStartRx();
        if (!uartSendFrame(pattern, DAGU_BT_LOOPBACK_BYTES)) {
            status = DAGU_BT_LOOPBACK_TX_FAIL;
        } else if (!uartReadBytes(gState.loopbackRx, DAGU_BT_LOOPBACK_BYTES, &got, false)) {
            status = (got == 0u) ? DAGU_BT_LOOPBACK_RX_TIMEOUT : DAGU_BT_LOOPBACK_MISMATCH;
        } else {
            status = daguBtLoopbackMatches(gState.loopbackRx, got) ? DAGU_BT_LOOPBACK_OK
                                                                  : DAGU_BT_LOOPBACK_MISMATCH;
        }
        uartFinishRx();
        /* Unconditional: every path out of the transfer drops the short again. */
        wr(gSe6, DAGU_BT_UART_LOOPBACK_CFG, DAGU_BT_UART_LOOPBACK_OFF);
        gState.loopbackCfgReadback = rd(gSe6, DAGU_BT_UART_LOOPBACK_CFG);
    }

    gState.loopbackGot = got;
    gState.loopbackStatus = status;
    LOG_INFO(TAG_BLUETOOTH, BT_CORE,
             "loopback %s: got %u of %u bytes (loopback_cfg=0x%x after restore)\n",
             daguBtLoopbackStatusName(status), (unsigned)got, (unsigned)DAGU_BT_LOOPBACK_BYTES,
             (unsigned)gState.loopbackCfgReadback);
    __atomic_store_n(&gBusy, 0u, __ATOMIC_RELEASE);
}

/* ---------------------------------------------------------------------------------------------
 * The run itself.
 * ------------------------------------------------------------------------------------------- */
VOID runProbe(BOOL fromBoot)
{
    if (__atomic_exchange_n(&gBusy, 1u, __ATOMIC_ACQ_REL) != 0u) {
        gState.outcome = DAGU_BT_PROBE_BUSY;
        LOG_WARN(TAG_BLUETOOTH, BT_CORE, "probe already running\n");
        return;
    }

    gState.attempted = true;
    gState.bootRun = fromBoot;
    gState.stage = 0u;
    gState.outcome = DAGU_BT_PROBE_IDLE;
    gState.padCfgBad = 0u;
    gState.rxLen = 0u;
    gState.rxTailLen = 0u;
    gState.qcaTxLen = 0u;
    gState.qcaRxLen = 0u;
    gState.qcaAttempted = 0u;
    gState.hciAttempted = 0u;
    gState.hciStatus = 0xffffffffu;
    gState.parseStatus = DAGU_BT_PARSE_OK;
    gState.uartStatusEntry = 0u;
    gState.uartStatusAfter = 0u;
    gState.mIrq = 0u;
    gState.sIrq = 0u;
    gState.txFifoStatus = 0u;
    gState.rxFifoStatus = 0u;
    gState.ios = 0xffffffffu;
    gState.pack0 = 0u;
    gState.pack1 = 0u;
    gState.rxWatermark = 0u;
    gState.rxRfrWatermark = 0u;
    gState.railsVoted = 0u;
    gState.cmdDbStatus = DAGU_BT_CMDDB_OK;
    gState.rscDrvId = 0u;
    gState.sCmdWord = 0u;
    gState.sStatusArmed = 0u;
    gState.iosAfterArm = 0xffffffffu;
    gState.iosAfterTx = 0xffffffffu;
    gState.qcaVerOk = 0u;
    gState.qcaVerEvent = 0u;
    gState.qcaProductId = 0u;
    gState.qcaPatchVer = 0u;
    gState.qcaRomVersion = 0u;
    gState.qcaSocId = 0u;
    gState.qcaParseStatus = DAGU_BT_PARSE_OK;
    gState.hciResetOk = 0u;
    for (UINT32 rail = 0u; rail < DAGU_BT_RAIL_COUNT; rail++) {
        gState.railRc[rail] = 0xffu;
        gState.railAddr[rail] = 0u;
    }

    LOG_INFO(TAG_BLUETOOTH, BT_CORE, "phase A start (trigger=%s se6=0x%llx rails=%s/%s/%s/%s/%s)\n",
             triggerName(fromBoot), (unsigned long long)DAGU_BT_SE6_BASE_PHYS,
             daguBtRailName(DAGU_BT_RAIL_VDDIO), daguBtRailName(DAGU_BT_RAIL_AON),
             daguBtRailName(DAGU_BT_RAIL_RFA1), daguBtRailName(DAGU_BT_RAIL_RFA2),
             daguBtRailName(DAGU_BT_RAIL_ASD));

    if (!mapWindow(&gGcc, (UINT64)DAGU_GCC_BASE, (UINT64)kGccWindowBytes)) {
        gState.outcome = DAGU_BT_PROBE_NO_WINDOW;
        LOG_ERROR(TAG_BLUETOOTH, BT_CORE, "GCC window 0x%llx not mapped\n",
                  (unsigned long long)DAGU_GCC_BASE);
    } else if (!mapWindow(&gSe6, DAGU_BT_SE6_BASE_PHYS, (UINT64)kSe6WindowBytes)) {
        gState.outcome = DAGU_BT_PROBE_NO_WINDOW;
        LOG_ERROR(TAG_BLUETOOTH, BT_CORE, "SE6 window 0x%llx not mapped\n",
                  (unsigned long long)DAGU_BT_SE6_BASE_PHYS);
    } else if (!verifyPadMap()) {
        gState.outcome = DAGU_BT_PROBE_NO_WINDOW;
    } else {
        gState.stage = 1u;
        /* Pads first: the module's UART lines must be connected to qup6 before it leaves reset, and
         * BT_EN is driven low here -- before any rail is voted -- so the module sees a real power-on
         * reset instead of a pulse that arrives after its supplies (see holdBtResetLow()). */
        configureUartPads();
        holdBtResetLow();
        configureSwCtrlPad();
        gState.stage = 2u;

        if (!programSe6Clock()) {
            gState.outcome = DAGU_BT_PROBE_CLK_FAIL;
        } else {
            gState.stage = 3u;
            if (!readGeniIdentity()) {
                gState.outcome = DAGU_BT_PROBE_NO_FW;
            } else {
                /* Power before reset: bluetooth-power.c:455-604 enables every rail and only then
                 * runs its GPIO sequence, and the reference votes the rails at
                 * J716fWcnProbe.cpp:1023-1039 before configureBtPinsAndReset(). */
                gState.stage = 4u;
                if (!powerModule()) {
                    gState.outcome = DAGU_BT_PROBE_NO_POWER;
                    LOG_ERROR(TAG_BLUETOOTH, BT_CORE,
                              "no QCA6390 rail came up; the module cannot answer, not probing\n");
                } else {
                    gState.stage = 5u;
                    if (gState.resetEnabled) {
                        pulseReset();
                    } else {
                        LOG_INFO(TAG_BLUETOOTH, BT_CORE,
                                 "bt-reset pulse skipped (dagu-bt-reset=0), gpio%u not driven\n",
                                 (unsigned)DAGU_BT_GPIO_RESET);
                    }
                    gState.stage = 6u;

                    /* Re-read the strap after the pulse: that is the state the module is actually
                     * in when the first command goes out. */
                    configureSwCtrlPad();
                    LOG_INFO(TAG_BLUETOOTH, BT_CORE, "SW_CTRL gpio%u = %u\n",
                             (unsigned)DAGU_BT_GPIO_SW_CTRL, (unsigned)gState.swCtrlLevel);
                    gState.stage = 7u;

                    if (!configureUart()) {
                        gState.outcome = DAGU_BT_PROBE_NO_FW;
                    } else {
                        /* The ROM's own handshake, then the HCI one it cannot answer yet. */
                        if (exchangeQcaVersion()) {
                            gState.stage = 8u;
                            gState.outcome = DAGU_BT_PROBE_ROM_ALIVE;
                            if (exchangeHciReset()) {
                                gState.stage = 9u;
                                gState.outcome = DAGU_BT_PROBE_OK;
                            }
                        }
                    }
                }
            }
        }
    }

    if (gSe6.va != nullptr) {
        captureGeniDiagnostics();
    }

    if (gState.outcome == DAGU_BT_PROBE_OK) {
        LOG_INFO(TAG_BLUETOOTH, BT_CORE,
                 "phase A ok: EDL version + HCI_Reset both answered (sw_ctrl=%u pads_bad=%u)\n",
                 (unsigned)gState.swCtrlLevel, (unsigned)gState.padCfgBad);
    } else if (gState.outcome == DAGU_BT_PROBE_ROM_ALIVE) {
        /* The transport is proven and the module is talking; it just does not answer HCI_Reset
         * yet, which is what the ROM boot stage looks like on this part. */
        LOG_INFO(TAG_BLUETOOTH, BT_CORE,
                 "phase A rom-alive: QCA6390 answered EDL_PATCH_VER_REQ (soc=0x%08x rom=0x%04x), "
                 "HCI_Reset silent as expected in the ROM stage\n",
                 (unsigned)gState.qcaSocId, (unsigned)gState.qcaRomVersion);
    } else {
        LOG_INFO(TAG_BLUETOOTH, BT_CORE, "phase A %s at stage %u (trace head=%llu)\n",
                 daguBtProbeOutcomeName(gState.outcome), (unsigned)gState.stage,
                 (unsigned long long)daguBtHciHead(&gTrace));
    }

    __atomic_store_n(&gBusy, 0u, __ATOMIC_RELEASE);
}

/* ---------------------------------------------------------------------------------------------
 * Phase B: firmware download, the 3.2 Mbit/s switch and the post-patch bring-up.
 *
 * The whole run is manual -- `bt.phaseb` never runs at boot, because it replaces the controller's
 * RAM image and a boot that does that on every power-on cannot be diagnosed from a Phase A result.
 * The sequence is phase-b-design.md's stage 10..17, and each stage writes its number into
 * `gState.phaseBStage` before it starts so a run that stops says where:
 *
 *   10 firmware   the two blobs are present, in range, and hash to the pinned digests
 *   11 switch     flow control off -> 0xFC48 -> stop RX -> RCG 51.2 MHz -> divider 1 -> flow on
 *   12 verify     EDL_PATCH_VER_REQ answers *at the new rate* with soc 0x400a0200 / rom 0x0200
 *   13 TLV        htbtfw20.tlv, 243-byte EDL_PATCH_TLV_REQ segments, mode from file offset 14
 *   14 NVM        htnv20.bin patched on a copy (tag 17 baud code + IBS off, tag 27 DeepSleep off)
 *   15 reset      0xFC17/0x14/0x00 (optional) then HCI_Reset (required)
 *   16 version    0x1001 must answer with a tuple that differs from the ROM's, mfg 29
 *   17 scan       0x1009 BD_ADDR, both event masks, passive LE scan for 3 s, then scan off
 *
 * Failures are outcomes, never panics: a run that dies in stage 11 leaves the controller in ROM
 * with its RAM image untouched, and `bt.probe` (or a GPIO 21 pulse) puts it back where Phase A
 * found it. Nothing here writes persistent storage.
 * ------------------------------------------------------------------------------------------- */

/* How the 11/12 pair ended. Separate from DaguBtPhaseBOutcome because `clk-fail` and
 * `baud-fell-back` are the two diseases the `rcg=`/`verify=` columns exist to tell apart:
 * the first is our clock, the second is the module's answer. */
enum DaguBtBaudSwitch : UINT32 {
    DAGU_BT_BAUD_SWITCH_OK = 0,   /* RCG decoded to the row and the CC arrived at the new rate */
    DAGU_BT_BAUD_SWITCH_CLK = 1,  /* the RCG/divider did not program or did not read back */
    DAGU_BT_BAUD_SWITCH_ACK = 2,  /* clock is right, the controller never answered at the new rate */
};

/* The NVM staging copy: the blob is const in __TEXT and the design patches a copy only (btqca.c's
 * qca_tlv_check_data() does the same in place on fw->data). A fixed .bss scratch instead of
 * IOMallocData keeps this probe free of an allocator dependency and keeps the copy's lifetime
 * obvious; 64 KiB is the documented upper bound of the tag list (DAGU_BT_NVM_MAX_BLOB_BYTES). */
UINT8 gNvmCopy[DAGU_BT_NVM_MAX_BLOB_BYTES];

/* The status byte of the last command/ack this module read, for the log lines that only want to
 * say "refused with 0x..". POD in .bss like everything else here. */
UINT8 gLastStatus;

/* Hardware flow control, one call for the two registers that implement it. `enabled` means "the
 * controller may hold us off with CTS" and "the SE drives RFR itself" -- both are needed for the
 * 3.2 Mbit/s link, and both are unwanted while the rate is being changed (hci_qca.c:969-974). */
VOID uartSetFlow(BOOL enabled)
{
    const UINT32 cfg = rd(gSe6, DAGU_BT_UART_TX_TRANS_CFG);
    wr(gSe6, DAGU_BT_UART_TX_TRANS_CFG, daguBtFlowControlWord(cfg, enabled));
    wr(gSe6, DAGU_BT_UART_MANUAL_RFR, daguBtManualRfrWord(enabled));
}

/* One complete H4 event, or nothing. The header budget is the caller's; once three bytes are in,
 * the payload gets its own 50 ms so a slow (115200) frame is not cut in half by a nearly spent
 * budget -- losing the tail of an event would desynchronise every frame after it.
 *
 * RX packing is 1 x 8, so one FIFO entry is one byte (see uartReadBytes). GENI's RFR watermark is
 * what keeps the controller from overrunning this: the poll loop does not have to keep up with the
 * line rate, it only has to keep draining. */
BOOL readHciEvent(UINT8 *out, UINT32 capacity, UINT32 headerTimeoutMs, UINT32 *got)
{
    if (got != nullptr) {
        *got = 0u;
    }
    if (out == nullptr || capacity < DAGU_BT_HCI_EVT_HDR_LEN || gSe6.va == nullptr) {
        return false;
    }

    UINT32 have = 0u;
    for (UINT32 ms = 0u; ms <= headerTimeoutMs; ms++) {
        while (have < DAGU_BT_HCI_EVT_HDR_LEN) {
            const UINT32 words = rd(gSe6, DAGU_BT_GENI_RX_FIFO_STATUS) & DAGU_BT_RX_FIFO_WC_MASK;
            if (words == 0u) {
                break;
            }
            for (UINT32 w = 0u; w < words && have < DAGU_BT_HCI_EVT_HDR_LEN; w++) {
                const UINT8 byte = (UINT8)(rd(gSe6, DAGU_BT_GENI_RX_FIFOn) & 0xffu);
                /* Nothing of this event has been read yet, so this is a frame boundary: a QCA IBS
                 * control code in front of the event is absorbed (and a WAKE_IND answered) rather
                 * than being taken as the event's type byte. */
                if (have == 0u && daguBtH4IsIbsCode(byte)) {
                    uartIbsAbsorb(byte);
                    continue;
                }
                out[have++] = byte;
            }
        }

        if (have >= DAGU_BT_HCI_EVT_HDR_LEN) {
            const UINT32 total = DAGU_BT_HCI_EVT_HDR_LEN + (UINT32)out[2];
            if (total > capacity) {
                /* The announced event cannot fit: report what was read and let the caller decide.
                 * The payload stays in the FIFO, so the next read starts mid-frame -- which is
                 * exactly why every caller's capacity is DAGU_BT_HCI_MAX_FRAME (260 > 255 + 3). */
                if (got != nullptr) {
                    *got = have;
                }
                return false;
            }
            for (UINT32 spin = 0u; have < total && spin < 500u; spin++) {
                const UINT32 words = rd(gSe6, DAGU_BT_GENI_RX_FIFO_STATUS) & DAGU_BT_RX_FIFO_WC_MASK;
                if (words == 0u) {
                    IODelay(100u);
                    continue;
                }
                for (UINT32 w = 0u; w < words && have < total; w++) {
                    out[have++] = (UINT8)(rd(gSe6, DAGU_BT_GENI_RX_FIFOn) & 0xffu);
                }
            }
            if (have >= total) {
                if (got != nullptr) {
                    *got = total;
                }
                return true;
            }
        }
        IODelay(1000u);
    }

    if (got != nullptr) {
        *got = have;
    }
    return false;
}

/* How long one transfer may take, from the frame length and the link rate, plus the phase A
 * headroom. At 115200 a 249-byte segment needs 21.6 ms, i.e. more than the fixed 20 ms budget. */
UINT32 txBudgetUsec(UINT32 length)
{
    const UINT32 baud = (gState.baudBpsActual != 0u) ? gState.baudBpsActual : DAGU_BT_RATE_115200;
    const UINT64 wire = ((UINT64)length * 10u * 1000000ULL) / (UINT64)baud;
    const UINT32 budget = DAGU_BT_TX_DONE_TIMEOUT_US + (UINT32)wire + 2000u;
    return (budget < DAGU_BT_TX_DONE_TIMEOUT_US) ? DAGU_BT_TX_DONE_TIMEOUT_US : budget;
}

/* Send one command and wait for its Command Complete, skipping any other event on the way.
 * Returns true only for a matching CC with status 0; the frame itself is copied to `out` either
 * way, so a caller that wants to decode a non-zero status still can. Assumes the RX sequencer is
 * stopped at entry and leaves it stopped. */
BOOL hciCommandSync(UINT16 opcode, const UINT8 *params, UINT8 paramLen, UINT32 timeoutMs,
                    UINT8 *out, UINT32 capacity, UINT32 *outLen)
{
    UINT8 frame[DAGU_BT_HCI_MAX_FRAME];
    const UINTN length = daguBtBuildCommand(frame, sizeof(frame), opcode, params, paramLen);
    if (outLen != nullptr) {
        *outLen = 0u;
    }
    if (length == 0u) {
        LOG_ERROR(TAG_BLUETOOTH, BT_CORE, "command 0x%04x does not fit a %u-byte frame\n",
                  (unsigned)opcode, (unsigned)sizeof(frame));
        return false;
    }

    uartDrainRx();
    uartStartRx();
    /* A controller whose last word was SLEEP_IND would not read this frame at all. */
    uartWakeIfAsleep();
    if (!uartSendFrameTimed(frame, (UINT32)length, txBudgetUsec((UINT32)length))) {
        uartFinishRx();
        return false;
    }
    (void)daguBtHciRecordFrame(&gTrace, nowNs(), 1u, frame, (UINT32)length);

    const UINT64 start = nowNs();
    while (((nowNs() - start) / 1000000ULL) < (UINT64)timeoutMs) {
        const UINT64 elapsed = (nowNs() - start) / 1000000ULL;
        const UINT32 left = (elapsed >= (UINT64)timeoutMs) ? 0u : (UINT32)((UINT64)timeoutMs - elapsed);
        UINT32 got = 0u;
        const BOOL complete = readHciEvent(frame, sizeof(frame), left, &got);
        if (got != 0u) {
            (void)daguBtHciRecordFrame(&gTrace, nowNs(), 0u, frame, got);
        }
        if (!complete) {
            if (got == 0u) {
                break; /* the budget was spent with nothing on the wire */
            }
            LOG_WARN(TAG_BLUETOOTH, BT_CORE, "partial event while waiting for 0x%04x (%u bytes)\n",
                     (unsigned)opcode, (unsigned)got);
            break;
        }

        UINT8 status = 0xffu;
        const DaguBtParseStatus parsed = daguBtMatchCommandComplete(frame, got, opcode, &status);
        if (parsed == DAGU_BT_PARSE_OK || parsed == DAGU_BT_PARSE_STATUS) {
            gLastStatus = status;
            if (out != nullptr && capacity >= got) {
                for (UINT32 i = 0u; i < got; i++) {
                    out[i] = frame[i];
                }
            }
            if (outLen != nullptr) {
                *outLen = got;
            }
            uartFinishRx();
            if (parsed == DAGU_BT_PARSE_STATUS) {
                LOG_WARN(TAG_BLUETOOTH, BT_CORE, "command 0x%04x answered status 0x%02x\n",
                         (unsigned)opcode, (unsigned)status);
                return false;
            }
            return true;
        }
        LOG_VERBOSE(TAG_BLUETOOTH, BT_CORE, "skipping event 0x%02x while waiting for 0x%04x\n",
                    (unsigned)frame[1], (unsigned)opcode);
    }

    uartFinishRx();
    LOG_WARN(TAG_BLUETOOTH, BT_CORE, "no Command Complete for 0x%04x within %u ms\n",
             (unsigned)opcode, (unsigned)timeoutMs);
    return false;
}

/* 0xFC48's own Command Complete, whose only arrival proof is that it came back *after* the RCG and
 * the divider moved. The RX sequencer must already be re-armed; this stops it on every exit. */
BOOL waitBaudSwitchComplete(UINT32 timeoutMs)
{
    const UINT64 start = nowNs();
    UINT8 frame[DAGU_BT_HCI_MAX_FRAME];
    while (((nowNs() - start) / 1000000ULL) < (UINT64)timeoutMs) {
        const UINT64 elapsed = (nowNs() - start) / 1000000ULL;
        const UINT32 left = (elapsed >= (UINT64)timeoutMs) ? 0u : (UINT32)((UINT64)timeoutMs - elapsed);
        UINT32 got = 0u;
        if (!readHciEvent(frame, sizeof(frame), left, &got)) {
            if (got == 0u) {
                break;
            }
            break;
        }
        (void)daguBtHciRecordFrame(&gTrace, nowNs(), 0u, frame, got);
        UINT8 status = 0xffu;
        const DaguBtParseStatus parsed =
            daguBtMatchCommandComplete(frame, got, DAGU_BT_HCI_OP_QCA_SET_BAUD, &status);
        if (parsed == DAGU_BT_PARSE_OK || parsed == DAGU_BT_PARSE_STATUS) {
            gLastStatus = status;
            if (parsed == DAGU_BT_PARSE_STATUS) {
                LOG_WARN(TAG_BLUETOOTH, BT_CORE, "0xFC48 answered status 0x%02x at the new rate\n",
                         (unsigned)status);
                uartFinishRx();
                return false;
            }
            uartFinishRx();
            return true;
        }
    }
    uartFinishRx();
    return false;
}

/* Stage 11: move both ends to `baud`. The RCG is programmed directly rather than through
 * clk_set_rate() -- 51.2 MHz is not in kona's S6 FTBL, so the clock framework could never select
 * it (gcc-kona.c:590-604), and this probe already writes the four words itself (programSe6Clock).
 *
 * Order matters and is copied from the one live-backed reference (J716fWcnProbe.cpp:732-780):
 * flow control off, send the switch, sleep 2 ms so the byte leaves the shifter, stop the RX
 * sequencer, move the RCG, rewrite the dividers, reset/re-arm RX, flow control on, then wait for
 * the CC at the new rate. */
UINT32 switchSe6Baud(UINT32 baud)
{
    DaguBtRateRow row;
    DaguBtRcgImage image;
    if (!daguBtRateRowFor(baud, &row) || !daguBtRcgImageForBaud(baud, &image)) {
        LOG_ERROR(TAG_BLUETOOTH, BT_CORE, "no verified clock row for %u baud\n", (unsigned)baud);
        return DAGU_BT_BAUD_SWITCH_CLK;
    }
    if (!windowMapped(gGcc) || !windowMapped(gSe6)) {
        LOG_ERROR(TAG_BLUETOOTH, BT_CORE, "baud switch needs the GCC and SE6 windows\n");
        return DAGU_BT_BAUD_SWITCH_CLK;
    }

    UINT8 frame[8];
    const UINTN length = daguBtBuildQcaSetBaud(frame, sizeof(frame), row.code);
    if (length != DAGU_BT_QCA_SET_BAUD_FRAME_LEN) {
        LOG_ERROR(TAG_BLUETOOTH, BT_CORE, "0xFC48 built as %u bytes\n", (unsigned)length);
        return DAGU_BT_BAUD_SWITCH_CLK;
    }

    uartSetFlow(false);
    if (!uartSendFrameTimed(frame, (UINT32)length, txBudgetUsec((UINT32)length))) {
        uartSetFlow(true);
        LOG_ERROR(TAG_BLUETOOTH, BT_CORE, "0xFC48 never left the TX FIFO\n");
        return DAGU_BT_BAUD_SWITCH_CLK;
    }
    (void)daguBtHciRecordFrame(&gTrace, nowNs(), 1u, frame, (UINT32)length);

    /* The controller changes its own UART only after it has received the whole command, so the
     * old rate still owns the shifter for one byte time. Two milliseconds covers 5 bytes at
     * 115200 with room to spare (the reference sleeps the same 2 ms). */
    IOSleep(2);

    if (!resetSequencer(true)) {
        uartSetFlow(true);
        LOG_ERROR(TAG_BLUETOOTH, BT_CORE, "RX sequencer would not stop for the rate change\n");
        return DAGU_BT_BAUD_SWITCH_CLK;
    }

    gState.baudRcgCfgBefore = rd(gGcc, DAGU_BT_GCC_RCG_SE6 + DAGU_BT_RCG_CFG_REG);
    wr(gGcc, DAGU_BT_GCC_RCG_SE6 + DAGU_BT_RCG_M_REG, image.m);
    wr(gGcc, DAGU_BT_GCC_RCG_SE6 + DAGU_BT_RCG_N_REG, image.n);
    wr(gGcc, DAGU_BT_GCC_RCG_SE6 + DAGU_BT_RCG_D_REG, image.d);
    wr(gGcc, DAGU_BT_GCC_RCG_SE6 + DAGU_BT_RCG_CFG_REG,
       daguBtRcgMergeCfg(gState.baudRcgCfgBefore, image.cfg));
    wr(gGcc, DAGU_BT_GCC_RCG_SE6 + DAGU_BT_RCG_CMD_REG,
       daguBtRcgCmdWithUpdate(rd(gGcc, DAGU_BT_GCC_RCG_SE6 + DAGU_BT_RCG_CMD_REG)));
    if (!waitBits(gGcc, DAGU_BT_GCC_RCG_SE6 + DAGU_BT_RCG_CMD_REG, DAGU_BT_RCG_CMD_UPDATE, 0u,
                  DAGU_BT_RCG_UPDATE_TRIES, nullptr)) {
        /* The branch already runs this RCG (phase A voted it), so a root that stays parked is
         * the one case where the update cannot latch: force the root on, retry the commit once,
         * then drop the force enable again exactly as clk_rcg2_set_rate() does. */
        wr(gGcc, DAGU_BT_GCC_RCG_SE6 + DAGU_BT_RCG_CMD_REG,
           daguBtRcgCmdForceEnable(rd(gGcc, DAGU_BT_GCC_RCG_SE6 + DAGU_BT_RCG_CMD_REG)));
        if (!waitBits(gGcc, DAGU_BT_GCC_RCG_SE6 + DAGU_BT_RCG_CMD_REG, DAGU_BT_RCG_CMD_ROOT_OFF,
                      0u, DAGU_BT_RCG_ROOT_TRIES, nullptr)) {
            LOG_ERROR(TAG_BLUETOOTH, BT_CORE, "SE6 RCG root parked during the rate change\n");
            return DAGU_BT_BAUD_SWITCH_CLK;
        }
        wr(gGcc, DAGU_BT_GCC_RCG_SE6 + DAGU_BT_RCG_CMD_REG,
           daguBtRcgCmdWithUpdate(rd(gGcc, DAGU_BT_GCC_RCG_SE6 + DAGU_BT_RCG_CMD_REG)));
        if (!waitBits(gGcc, DAGU_BT_GCC_RCG_SE6 + DAGU_BT_RCG_CMD_REG, DAGU_BT_RCG_CMD_UPDATE, 0u,
                      DAGU_BT_RCG_UPDATE_TRIES, nullptr)) {
            LOG_ERROR(TAG_BLUETOOTH, BT_CORE,
                      "SE6 RCG %u Hz did not latch (cfg 0x%08x m 0x%x n 0x%x d 0x%x)\n",
                      (unsigned)row.serHz, (unsigned)image.cfg, (unsigned)image.m,
                      (unsigned)image.n, (unsigned)image.d);
            return DAGU_BT_BAUD_SWITCH_CLK;
        }
        wr(gGcc, DAGU_BT_GCC_RCG_SE6 + DAGU_BT_RCG_CMD_REG,
           daguBtRcgCmdClearForceEnable(rd(gGcc, DAGU_BT_GCC_RCG_SE6 + DAGU_BT_RCG_CMD_REG)));
    }

    DaguBtRcgImage readback;
    readback.cfg = rd(gGcc, DAGU_BT_GCC_RCG_SE6 + DAGU_BT_RCG_CFG_REG);
    readback.m = rd(gGcc, DAGU_BT_GCC_RCG_SE6 + DAGU_BT_RCG_M_REG);
    readback.n = rd(gGcc, DAGU_BT_GCC_RCG_SE6 + DAGU_BT_RCG_N_REG);
    readback.d = rd(gGcc, DAGU_BT_GCC_RCG_SE6 + DAGU_BT_RCG_D_REG);
    gState.baudRcgCfg = readback.cfg;
    gState.baudRcgM = readback.m;
    gState.baudRcgN = readback.n;
    gState.baudRcgHz = daguBtRcgDecodeHz(readback);
    if (gState.baudRcgHz != row.serHz) {
        LOG_ERROR(TAG_BLUETOOTH, BT_CORE, "rate change read back %u Hz, wanted %u Hz\n",
                  (unsigned)gState.baudRcgHz, (unsigned)row.serHz);
        return DAGU_BT_BAUD_SWITCH_CLK;
    }

    const UINT32 serCfg = daguBtSerClkCfg(gState.baudRcgHz, baud);
    if (serCfg == 0u) {
        LOG_ERROR(TAG_BLUETOOTH, BT_CORE, "no legal divider for %u baud from %u Hz\n",
                  (unsigned)baud, (unsigned)gState.baudRcgHz);
        return DAGU_BT_BAUD_SWITCH_CLK;
    }
    wr(gSe6, DAGU_BT_GENI_SER_M_CLK_CFG, serCfg);
    wr(gSe6, DAGU_BT_GENI_SER_S_CLK_CFG, serCfg);
    wr(gSe6, DAGU_BT_GENI_CLK_SEL, DAGU_BT_GENI_CLK_SEL_SE);
    gState.serClkCfg = serCfg;
    gState.serSClkCfg = serCfg;
    gState.serHz = gState.baudRcgHz;
    gState.baudBpsActual = daguBtSerBaud(gState.baudRcgHz, serCfg);
    gState.baudActual = gState.baudBpsActual;

    /* Re-arm the RX read: its old command was cancelled against the old clock, and the SE's
     * partial entry has to be dropped before the next frame is parsed. */
    wr(gSe6, DAGU_BT_GENI_S_IRQ_CLEAR, 0xffffffffu);
    wr(gSe6, DAGU_BT_GENI_S_CMD0, daguBtStartReadWord());
    IODelay(200u);
    uartSetFlow(true);

    const BOOL acked = waitBaudSwitchComplete(300u);
    IOSleep(25);
    uartDrainRx();

    LOG_INFO(TAG_BLUETOOTH, BT_CORE,
             "baud %u -> %u Hz div %u cfg 0x%x (rcg cfg 0x%08x -> 0x%08x) fc=1 switch=%s\n",
             (unsigned)DAGU_BT_RATE_115200, (unsigned)gState.baudRcgHz,
             (unsigned)daguBtSerClkDiv(serCfg), (unsigned)serCfg,
             (unsigned)gState.baudRcgCfgBefore, (unsigned)gState.baudRcgCfg, acked ? "ok" : "no-cc");
    return acked ? DAGU_BT_BAUD_SWITCH_OK : DAGU_BT_BAUD_SWITCH_ACK;
}

/* Stage 12: the same ROM question Phase A asked, but at the new rate. `soc`/`rom` are the values
 * the ROM must still report -- if it answers, the SE and the module really are both at 3.2 Mbit/s. */
BOOL verifyQcaVersion(UINT32 *soc, UINT32 *rom, UINT32 *parseStatus)
{
    UINT8 param = DAGU_BT_QCA_SUBOP_EDL_VER;
    UINT8 frame[DAGU_BT_HCI_MAX_FRAME];
    UINT32 got = 0u;
    if (parseStatus != nullptr) {
        *parseStatus = DAGU_BT_PARSE_SHORT;
    }
    if (!hciCommandSync(DAGU_BT_HCI_OP_QCA_EDL_VER, &param, 1u, 500u, frame, sizeof(frame), &got)) {
        return false;
    }

    DaguBtQcaVersion version;
    const DaguBtParseStatus parsed = daguBtParseQcaVersion(frame, got, &version);
    if (parseStatus != nullptr) {
        *parseStatus = parsed;
    }
    if (parsed != DAGU_BT_PARSE_OK) {
        return false;
    }
    if (soc != nullptr) {
        *soc = version.socId;
    }
    if (rom != nullptr) {
        *rom = version.romVersion;
    }
    return true;
}

/* The ack of one TLV segment. `result` is the controller's own result byte; the return value
 * separates "acked and accepted" from "acked and refused" from "nothing came" so a caller can
 * stop on the first refusal instead of pushing the remaining segments into a wedged controller. */
DaguBtParseStatus waitTlvAck(UINT32 timeoutMs, UINT8 *result)
{
    UINT8 frame[DAGU_BT_HCI_MAX_FRAME];
    const UINT64 start = nowNs();
    while (((nowNs() - start) / 1000000ULL) < (UINT64)timeoutMs) {
        const UINT64 elapsed = (nowNs() - start) / 1000000ULL;
        const UINT32 left = (elapsed >= (UINT64)timeoutMs) ? 0u : (UINT32)((UINT64)timeoutMs - elapsed);
        UINT32 got = 0u;
        if (!readHciEvent(frame, sizeof(frame), left, &got)) {
            return (got == 0u) ? DAGU_BT_PARSE_SHORT : DAGU_BT_PARSE_BAD_LENGTH;
        }
        (void)daguBtHciRecordFrame(&gTrace, nowNs(), 0u, frame, got);
        const DaguBtParseStatus parsed = daguBtParseTlvAck(frame, got, result);
        if (parsed == DAGU_BT_PARSE_OK || parsed == DAGU_BT_PARSE_STATUS) {
            gLastStatus = (result != nullptr) ? *result : 0xffu;
            return parsed;
        }
        /* Anything else is another event (a 0xFC17 debug record, a stale answer): keep waiting. */
    }
    return DAGU_BT_PARSE_SHORT;
}

/* Stages 13/14: stream one blob. The RX sequencer stays armed for the whole download and the
 * skipped acks are drained as they arrive -- at 243 bytes per segment the FIFO would otherwise
 * hold events nobody reads. The last segment is always acked, whatever download_mode says. */
BOOL downloadBlob(const UINT8 *data, UINT32 size, UINT8 downloadMode, UINT32 *segments)
{
    UINT8 frame[DAGU_BT_HCI_CMD_HDR_LEN + DAGU_BT_TLV_SEGMENT_HDR + DAGU_BT_TLV_SEGMENT_MAX];
    UINT32 offset = 0u;
    UINT32 sent = 0u;
    gLastStatus = 0xffu;
    if (segments != nullptr) {
        *segments = 0u;
    }

    uartDrainRx();
    uartStartRx();
    while (offset < size) {
        UINT32 segment = 0u;
        const UINTN length = daguBtTlvSegmentFrame(frame, sizeof(frame), data, size, offset, &segment);
        if (length == 0u || segment == 0u) {
            LOG_ERROR(TAG_BLUETOOTH, BT_CORE, "segment %u of %u does not fit\n", (unsigned)sent,
                      (unsigned)daguBtTlvSegmentCount(size));
            uartFinishRx();
            return false;
        }
        const BOOL isLast = (offset + segment >= size);
        if (!uartSendFrameTimed(frame, (UINT32)length, txBudgetUsec((UINT32)length))) {
            uartFinishRx();
            return false;
        }
        (void)daguBtHciRecordFrame(&gTrace, nowNs(), 1u, frame, (UINT32)length);
        sent++;
        offset += segment;

        if (daguBtTlvSegmentAwaitsAck(downloadMode, isLast)) {
            UINT8 result = 0xffu;
            const DaguBtParseStatus acked = waitTlvAck(isLast ? 2000u : 500u, &result);
            if (acked != DAGU_BT_PARSE_OK) {
                if (segments != nullptr) {
                    *segments = sent;
                }
                uartFinishRx();
                LOG_WARN(TAG_BLUETOOTH, BT_CORE,
                         "segment %u/%u: ack %s result 0x%02x\n", (unsigned)sent,
                         (unsigned)daguBtTlvSegmentCount(size), daguBtParseStatusName(acked),
                         (unsigned)result);
                return false;
            }
        } else {
            uartDrainRx();
        }
    }
    uartFinishRx();
    if (segments != nullptr) {
        *segments = sent;
    }
    return true;
}

/* Stages 10: both blobs present, in range, the right TLV type, and hashing to the pinned digest.
 * The digest is computed here rather than trusted: `out/` may hold a blob from another product and
 * a mismatched patch is exactly the `fw-not-live` this phase is trying to rule out. */
BOOL loadFirmware(VOID)
{
    gState.fwPresent = (dagu_bt_firmware_present != 0u) ? 1u : 0u;
    gState.fwTlvBytes = dagu_bt_tlv_firmware_bytes;
    gState.fwNvmBytes = dagu_bt_nvm_firmware_bytes;

    if (gState.fwPresent == 0u) {
        LOG_WARN(TAG_BLUETOOTH, BT_CORE,
                 "no firmware blob in this build (looked for %s and %s)\n",
                 DAGU_BT_FIRMWARE_TLV_PATH, DAGU_BT_FIRMWARE_NVM_PATH);
        return false;
    }
    if (!daguBtFirmwareLooksValid(DAGU_BT_TLV_TYPE_PATCH, dagu_bt_tlv_firmware,
                                  dagu_bt_tlv_firmware_bytes) ||
        !daguBtFirmwareLooksValid(DAGU_BT_TLV_TYPE_NVM, dagu_bt_nvm_firmware,
                                  dagu_bt_nvm_firmware_bytes)) {
        LOG_ERROR(TAG_BLUETOOTH, BT_CORE, "firmware blob out of range (tlv=%u nvm=%u bytes)\n",
                  (unsigned)gState.fwTlvBytes, (unsigned)gState.fwNvmBytes);
        return false;
    }

    UINT8 digest[DAGU_BT_SHA256_BYTES];
    daguBtSha256(dagu_bt_tlv_firmware, (UINTN)dagu_bt_tlv_firmware_bytes, digest);
    gState.fwTlvShaOk = daguBtDigestMatches(dagu_bt_tlv_firmware_sha, digest) ? 1u : 0u;
    daguBtSha256(dagu_bt_nvm_firmware, (UINTN)dagu_bt_nvm_firmware_bytes, digest);
    gState.fwNvmShaOk = daguBtDigestMatches(dagu_bt_nvm_firmware_sha, digest) ? 1u : 0u;

    DaguBtTlvHeader header;
    gState.fwTlvType = daguBtParseTlvHeader(dagu_bt_tlv_firmware, (UINTN)dagu_bt_tlv_firmware_bytes,
                                            DAGU_BT_TLV_TYPE_PATCH, &header);
    gState.fwDownloadMode = (gState.fwTlvType == DAGU_BT_TLV_OK) ? header.downloadMode : 0u;
    gState.fwNvmType = daguBtParseTlvHeader(dagu_bt_nvm_firmware, (UINTN)dagu_bt_nvm_firmware_bytes,
                                            DAGU_BT_TLV_TYPE_NVM, &header);

    LOG_INFO(TAG_BLUETOOTH, BT_CORE,
             "firmware tlv=%u B sha=%u mode=%u (%s), nvm=%u B sha=%u (%s)\n",
             (unsigned)gState.fwTlvBytes, (unsigned)gState.fwTlvShaOk,
             (unsigned)gState.fwDownloadMode, daguBtTlvStatusName(gState.fwTlvType),
             (unsigned)gState.fwNvmBytes, (unsigned)gState.fwNvmShaOk,
             daguBtTlvStatusName(gState.fwNvmType));

    return gState.fwTlvShaOk != 0u && gState.fwNvmShaOk != 0u &&
           gState.fwTlvType == DAGU_BT_TLV_OK && gState.fwNvmType == DAGU_BT_TLV_OK;
}

/* Stage 16's read, kept separate from Phase A's rome_version read because it answers a different
 * question: which firmware generation is running *now*. */
BOOL readLocalVersion(DaguBtLocalVersion *version, UINT32 *parseStatus)
{
    UINT8 frame[DAGU_BT_HCI_MAX_FRAME];
    UINT32 got = 0u;
    if (parseStatus != nullptr) {
        *parseStatus = DAGU_BT_PARSE_SHORT;
    }
    if (!hciCommandSync(DAGU_BT_HCI_OP_READ_LOCAL_VERSION, nullptr, 0u, 500u, frame, sizeof(frame),
                        &got)) {
        /* A non-zero status still leaves the frame in `frame`/`got`, so it is decoded below. */
        if (got == 0u) {
            return false;
        }
    }
    const DaguBtParseStatus parsed = daguBtParseLocalVersion(frame, got, version);
    if (parseStatus != nullptr) {
        *parseStatus = parsed;
    }
    return parsed == DAGU_BT_PARSE_OK;
}

/* Stage 17a: the controller's own address, least significant byte first on the wire. */
BOOL readBdAddr(UINT8 addr[6], UINT32 *parseStatus)
{
    UINT8 frame[DAGU_BT_HCI_MAX_FRAME];
    UINT32 got = 0u;
    if (parseStatus != nullptr) {
        *parseStatus = DAGU_BT_PARSE_SHORT;
    }
    if (!hciCommandSync(DAGU_BT_HCI_OP_READ_BD_ADDR, nullptr, 0u, 500u, frame, sizeof(frame), &got)) {
        if (got == 0u) {
            return false;
        }
    }
    const DaguBtParseStatus parsed = daguBtParseBdAddr(frame, got, addr);
    if (parseStatus != nullptr) {
        *parseStatus = parsed;
    }
    return parsed == DAGU_BT_PARSE_OK;
}

/* Stage 17b: passive LE scan for DAGU_BT_SCAN_MS, one report at a time. The receive window is
 * polled continuously (1 ms granularity inside readHciEvent) -- a 3 s buffer-then-read would lose
 * every report the FIFO cannot hold, and the FIFO holds a handful of entries. */
VOID scanLe(VOID)
{
    UINT8 frame[DAGU_BT_HCI_MAX_FRAME];
    UINT8 params[DAGU_BT_EVENT_MASK_BYTES];
    UINTN length = 0u;
    UINT32 got = 0u;

    gState.scanSetup = 0u;
    gState.scanMs = 0u;
    daguBtLeAdvTableClear(&gState.advs);

    /* Command Complete delivery and the LE Meta event both have to be unmasked first: the first
     * for HCI itself to answer, the second for an advertising report to exist at all. */
    length = daguBtBuildSetEventMask(frame, sizeof(frame));
    if (length == 0u) {
        return;
    }
    for (UINTN i = 0u; i < sizeof(params); i++) {
        params[i] = frame[4u + i];
    }
    if (!hciCommandSync(DAGU_BT_HCI_OP_SET_EVENT_MASK, params, (UINT8)sizeof(params), 500u, nullptr,
                        0u, &got)) {
        LOG_WARN(TAG_BLUETOOTH, BT_CORE, "Set_Event_Mask refused (status 0x%02x)\n",
                 (unsigned)gLastStatus);
    }

    length = daguBtBuildLeSetEventMask(frame, sizeof(frame));
    if (length == 0u) {
        return;
    }
    for (UINTN i = 0u; i < sizeof(params); i++) {
        params[i] = frame[4u + i];
    }
    if (!hciCommandSync(DAGU_BT_HCI_OP_LE_SET_EVENT_MASK, params, (UINT8)sizeof(params), 500u,
                        nullptr, 0u, &got)) {
        LOG_WARN(TAG_BLUETOOTH, BT_CORE, "LE_Set_Event_Mask refused (status 0x%02x)\n",
                 (unsigned)gLastStatus);
    }

    length = daguBtBuildLeSetScanParams(frame, sizeof(frame));
    if (length == 0u) {
        return;
    }
    for (UINTN i = 0u; i < DAGU_BT_LE_SCAN_PARAM_BYTES; i++) {
        params[i] = frame[4u + i];
    }
    if (!hciCommandSync(DAGU_BT_HCI_OP_LE_SET_SCAN_PARAMS, params, DAGU_BT_LE_SCAN_PARAM_BYTES,
                        500u, nullptr, 0u, &got)) {
        LOG_WARN(TAG_BLUETOOTH, BT_CORE, "LE_Set_Scan_Parameters refused (status 0x%02x)\n",
                 (unsigned)gLastStatus);
        return;
    }

    params[0] = 0x01u;
    params[1] = 0x00u;
    if (!hciCommandSync(DAGU_BT_HCI_OP_LE_SET_SCAN_ENABLE, params, DAGU_BT_LE_SCAN_ENABLE_BYTES,
                        500u, nullptr, 0u, &got)) {
        LOG_WARN(TAG_BLUETOOTH, BT_CORE, "LE_Set_Scan_Enable(1) refused (status 0x%02x)\n",
                 (unsigned)gLastStatus);
        return;
    }
    gState.scanSetup = 1u;

    uartDrainRx();
    uartStartRx();
    const UINT64 start = nowNs();
    while (((nowNs() - start) / 1000000ULL) < (UINT64)DAGU_BT_SCAN_MS) {
        UINT32 reportLen = 0u;
        if (!readHciEvent(frame, sizeof(frame), 50u, &reportLen)) {
            continue; /* nothing in this window; the deadline above ends the loop */
        }
        (void)daguBtHciRecordFrame(&gTrace, nowNs(), 0u, frame, reportLen);
        DaguBtLeAdv adv;
        if (daguBtParseLeAdv(frame, reportLen, &adv) == DAGU_BT_PARSE_OK) {
            (void)daguBtLeAdvAccept(&gState.advs, adv);
        }
    }
    gState.scanMs = DAGU_BT_SCAN_MS;
    uartFinishRx();

    params[0] = 0x00u;
    params[1] = 0x00u;
    if (!hciCommandSync(DAGU_BT_HCI_OP_LE_SET_SCAN_ENABLE, params, DAGU_BT_LE_SCAN_ENABLE_BYTES,
                        500u, nullptr, 0u, &got)) {
        LOG_WARN(TAG_BLUETOOTH, BT_CORE, "LE_Set_Scan_Enable(0) refused (status 0x%02x)\n",
                 (unsigned)gLastStatus);
    }
}

/* Reset just the Phase B accounting. Called before Phase A is (re)run so a failed Phase A leaves
 * no stale Phase B numbers behind. */
VOID resetPhaseBState(VOID)
{
    gState.phaseBArg = DAGU_BT_PHASEB_ARG_FAST;
    gState.phaseBOutcome = DAGU_BT_PHASEB_IDLE;
    gState.phaseBStage = 0u;
    gState.phaseBAttempted = 0u;
    gState.fwPresent = 0u;
    gState.fwTlvBytes = 0u;
    gState.fwNvmBytes = 0u;
    gState.fwTlvShaOk = 0u;
    gState.fwNvmShaOk = 0u;
    gState.fwTlvType = DAGU_BT_TLV_SHORT;
    gState.fwNvmType = DAGU_BT_TLV_SHORT;
    gState.fwDownloadMode = 0u;
    gState.baudTarget = 0u;
    gState.baudSwitched = 0u;
    gState.baudRcgHz = 0u;
    gState.baudRcgCfg = 0u;
    gState.baudRcgM = 0u;
    gState.baudRcgN = 0u;
    gState.baudRcgCfgBefore = 0u;
    gState.baudSwitchStatus = DAGU_BT_BAUD_SWITCH_OK;
    gState.baudBpsActual = 0u;
    gState.verifyStatus = DAGU_BT_PARSE_SHORT;
    gState.verifySoc = 0u;
    gState.verifyRom = 0u;
    gState.tlvSegments = 0u;
    gState.tlvSegmentsExpected = 0u;
    gState.nvmSegments = 0u;
    gState.nvmSegmentsExpected = 0u;
    gState.nvmPatched = 0u;
    gState.nvmTagCount = 0u;
    gState.nvmHciOffset = 0u;
    gState.nvmSleepOffset = 0u;
    gState.nvmBaudAt1 = 0u;
    gState.nvmBaudAt2 = 0u;
    gState.nvmBdAddrOffset = 0u;
    gState.nvmBdAddrWritten = 0u;
    for (UINT32 i = 0u; i < 6u; i++) {
        gState.nvmBdAddrShipped[i] = 0u;
    }
    gState.downloadMs = 0u;
    gState.diagLogStatus = 0xffu;
    gState.resetOk = 0u;
    gState.localBeforeParse = DAGU_BT_PARSE_SHORT;
    gState.localAfterParse = DAGU_BT_PARSE_SHORT;
    gState.localChanged = 0u;
    daguBtLocalVersionClear(&gState.localBefore);
    daguBtLocalVersionClear(&gState.localAfter);
    gState.bdAddrStatus = DAGU_BT_PARSE_SHORT;
    for (UINT32 i = 0u; i < 6u; i++) {
        gState.bdAddr[i] = 0u;
    }
    gState.scanSetup = 0u;
    gState.scanMs = 0u;
    daguBtLeAdvTableClear(&gState.advs);
    gLastStatus = 0xffu;
}

/* Stages 11..17. Called with the probe's busy flag already held (runPhaseB() below does the
 * firmware check and the phase A auto-run first, because runProbe() takes that same flag and a
 * nested acquire would report `busy` against itself).
 *
 * `runScan` is stage 17's only variable: `bt.phaseb` passes TRUE and keeps the original diagnostic
 * behaviour (read the address, then run the 3 s passive LE scan that proves RF), while the Phase
 * C-1 hand-off (`dagu_bt_sk_backend_power()`) passes FALSE. The hand-off is not a diagnostic: a
 * scan there costs three seconds and leaves advertising reports queued in the FIFO in front of
 * `bluetoothd`'s first HCI_Reset, which is exactly the kind of stale byte that mis-frames the
 * handler's first reassembly. The address is still read either way, so `bt.status` can show what
 * the controller believes. */
VOID runPhaseBStages(BOOL runScan)
{
    /* Stage 11: the rate change. The slow path deliberately skips it (that is its whole point: a
     * 115200 download proves the firmware even when 51.2 MHz will not take). */
    gState.phaseBStage = DAGU_BT_PHASEB_STAGE_SWITCH;
    if (gState.baudTarget != DAGU_BT_RATE_115200) {
        gState.baudSwitchStatus = switchSe6Baud(gState.baudTarget);
        if (gState.baudSwitchStatus == DAGU_BT_BAUD_SWITCH_CLK) {
            gState.phaseBOutcome = DAGU_BT_PHASEB_CLK_FAIL;
            LOG_WARN(TAG_BLUETOOTH, BT_CORE, "phase B clk-fail at the %u baud switch\n",
                     (unsigned)gState.baudTarget);
            return;
        }
        gState.baudSwitched = 1u;
    } else {
        gState.baudBpsActual = 115200u;
        LOG_INFO(TAG_BLUETOOTH, BT_CORE, "phase B slow path: staying at 115200 for the download\n");
    }

    /* Stage 12: prove the new rate before streaming 188 KiB into it. In the slow path this is an
     * observation, not a gate -- the download is supposed to work at 115200.
     */
    gState.phaseBStage = DAGU_BT_PHASEB_STAGE_VERIFY;
    const BOOL verified = verifyQcaVersion(&gState.verifySoc, &gState.verifyRom, &gState.verifyStatus);
    if (!verified || gState.verifySoc != 0x400a0200u || gState.verifyRom != 0x0200u) {
        if (gState.baudSwitched != 0u) {
            /* The RCG read back correctly (stage 11 passed) and the module still did not answer on
             * the new rate: the module never changed, or it changed and we did not. Either way the
             * stop-loss is the 115200 download, not a guess. */
            gState.phaseBOutcome = DAGU_BT_PHASEB_BAUD_FELL_BACK;
            LOG_WARN(TAG_BLUETOOTH, BT_CORE,
                     "phase B baud-fell-back: verify at %u baud -> %s soc=0x%08x rom=0x%04x; "
                     "run `bt.phaseb slow` to download at 115200\n",
                     (unsigned)gState.baudTarget, daguBtParseStatusName(gState.verifyStatus),
                     (unsigned)gState.verifySoc, (unsigned)gState.verifyRom);
            return;
        }
        LOG_WARN(TAG_BLUETOOTH, BT_CORE, "phase B: version re-read at 115200 failed (%s)\n",
                 daguBtParseStatusName(gState.verifyStatus));
    }

    /* The "before" half of the version judgement: read once through the ROM so stage 16 can prove
     * the tuple moved. A ROM that does not answer 0x1001 leaves `valid` false, and stage 16 then
     * reports that it could not prove a change instead of inventing one. */
    gState.localBeforeParse = DAGU_BT_PARSE_SHORT;
    (void)readLocalVersion(&gState.localBefore, &gState.localBeforeParse);

    /* Stage 13: the patch. */
    gState.phaseBStage = DAGU_BT_PHASEB_STAGE_TLV;
    const UINT64 downloadStart = nowNs();
    gState.tlvSegmentsExpected = daguBtTlvSegmentCount(gState.fwTlvBytes);
    if (!downloadBlob(dagu_bt_tlv_firmware, gState.fwTlvBytes, gState.fwDownloadMode,
                      &gState.tlvSegments)) {
        gState.phaseBOutcome = DAGU_BT_PHASEB_TLV_FAIL;
        LOG_WARN(TAG_BLUETOOTH, BT_CORE, "phase B tlv-fail after %u of %u segments\n",
                 (unsigned)gState.tlvSegments, (unsigned)gState.tlvSegmentsExpected);
        return;
    }
    IOSleep(10);

    /* Stage 14: the NVM, patched on a copy. `gNvmCopy` is the only writable view of the blob and
     * the const original is never modified, so a failed run cannot poison a retry. */
    gState.phaseBStage = DAGU_BT_PHASEB_STAGE_NVM;
    const UINT32 nvmBytes = gState.fwNvmBytes;
    for (UINT32 i = 0u; i < nvmBytes && i < (UINT32)sizeof(gNvmCopy); i++) {
        gNvmCopy[i] = dagu_bt_nvm_firmware[i];
    }
    DaguBtNvmPatch patch;
    const UINT32 patchBaud = (gState.baudTarget == DAGU_BT_RATE_115200) ? DAGU_BT_RATE_115200
                                                                      : gState.baudTarget;
    /* The address this board publishes, so the NVM carries it across the HCI_Reset at the end of
     * this stage. 0xFC14 in the hand-off writes the *running* controller only; a controller that
     * reloads its NVM image after the reset comes back as the Qualcomm default (`ad 5a 00 00 00 00`
     * in tag 2), and a controller that introduces itself with somebody else's address is the one
     * the stack then refuses to pair -- the v82 failure. `dagu_bt_publish_identity()` is idempotent
     * (the probe caches the derived address), so calling it here, before `bluetoothd` exists, is
     * the same value the hand-off and the DT publish; failure is not fatal, tag 2 simply keeps the
     * blob's address and the runtime 0xFC14 write still runs.
     */
    UINT8 identityMac[DAGU_BT_SK_MAC_BYTES];
    for (UINT32 i = 0u; i < DAGU_BT_SK_MAC_BYTES; i++) {
        identityMac[i] = 0u;
    }
    const BOOL identityKnown = dagu_bt_publish_identity(identityMac);
    gState.nvmPatched = daguBtPatchNvm(gNvmCopy, (UINTN)nvmBytes,
                                       daguBtRateCode(patchBaud),
                                       /* enableIbs */ false,
                                       /* enableDeepSleep */ false, &patch,
                                       identityKnown ? identityMac : nullptr);
    gState.nvmTagCount = patch.tagCount;
    gState.nvmHciOffset = patch.hciDataOffset;
    gState.nvmSleepOffset = patch.sleepDataOffset;
    gState.nvmBaudAt1 = patch.baudAt1;
    gState.nvmBaudAt2 = patch.baudAt2;
    gState.nvmHciFlags = patch.hciFlags;
    gState.nvmSleepAt0 = patch.sleepAt0;
    gState.nvmSleepAt1 = patch.sleepAt1;
    gState.nvmBdAddrOffset = patch.bdAddrDataOffset;
    gState.nvmBdAddrWritten = patch.wroteBdAddr ? 1u : 0u;
    for (UINT32 i = 0u; i < 6u; i++) {
        gState.nvmBdAddrShipped[i] = patch.bdAddr[i];
    }
    LOG_INFO(TAG_BLUETOOTH, BT_CORE,
             "nvm patched %u tags (%u seen) hci@0x%x sleep@0x%x baud +1=0x%02x +2=0x%02x "
             "shipped hci[0]=0x%02x sleep=[0x%02x 0x%02x] bd_addr@0x%x written=%u "
             "shipped=%02x:%02x:%02x:%02x:%02x:%02x\n",
             (unsigned)gState.nvmPatched, (unsigned)gState.nvmTagCount,
             (unsigned)gState.nvmHciOffset, (unsigned)gState.nvmSleepOffset,
             (unsigned)gState.nvmBaudAt1, (unsigned)gState.nvmBaudAt2,
             (unsigned)gState.nvmHciFlags, (unsigned)gState.nvmSleepAt0,
             (unsigned)gState.nvmSleepAt1, (unsigned)patch.bdAddrDataOffset,
             (unsigned)(patch.wroteBdAddr ? 1u : 0u), (unsigned)patch.bdAddr[0],
             (unsigned)patch.bdAddr[1], (unsigned)patch.bdAddr[2], (unsigned)patch.bdAddr[3],
             (unsigned)patch.bdAddr[4], (unsigned)patch.bdAddr[5]);

    gState.nvmSegmentsExpected = daguBtTlvSegmentCount(nvmBytes);
    if (!downloadBlob(gNvmCopy, nvmBytes, 0u, &gState.nvmSegments)) {
        gState.phaseBOutcome = DAGU_BT_PHASEB_NVM_FAIL;
        LOG_WARN(TAG_BLUETOOTH, BT_CORE, "phase B nvm-fail after %u of %u segments\n",
                 (unsigned)gState.nvmSegments, (unsigned)gState.nvmSegmentsExpected);
        return;
    }
    gState.downloadMs = (UINT32)((nowNs() - downloadStart) / 1000000ULL);
    LOG_INFO(TAG_BLUETOOTH, BT_CORE, "download done: tlv %u/%u + nvm %u/%u segs in %u ms\n",
             (unsigned)gState.tlvSegments, (unsigned)gState.tlvSegmentsExpected,
             (unsigned)gState.nvmSegments, (unsigned)gState.nvmSegmentsExpected,
             (unsigned)gState.downloadMs);

    /* Stage 15: quiet the debug log (optional), then reset so the patch takes over. */
    gState.phaseBStage = DAGU_BT_PHASEB_STAGE_RESET;
    {
        UINT8 frame[DAGU_BT_HCI_MAX_FRAME];
        UINT32 got = 0u;
        const UINTN length = daguBtBuildQcaDebugLogOff(frame, sizeof(frame));
        if (length == 0u || !hciCommandSync(DAGU_BT_HCI_OP_QCA_DEBUG_LOG,
                                             frame + 4u, (UINT8)(length - 4u), 500u,
                                             nullptr, 0u, &got)) {
            LOG_WARN(TAG_BLUETOOTH, BT_CORE, "0xFC17 debug-log off refused (status 0x%02x)\n",
                     (unsigned)gLastStatus);
        } else {
            gState.diagLogStatus = gLastStatus;
        }
    }
    {
        UINT8 frame[DAGU_BT_HCI_MAX_FRAME];
        UINT32 got = 0u;
        if (!hciCommandSync(DAGU_BT_HCI_OP_RESET, nullptr, 0u, 2000u, frame, sizeof(frame), &got) ||
            !daguBtIsHciResetComplete(frame, got)) {
            gState.phaseBOutcome = DAGU_BT_PHASEB_STATUS_NONZERO;
            LOG_WARN(TAG_BLUETOOTH, BT_CORE, "phase B: HCI_Reset after the download failed\n");
            return;
        }
        gState.resetOk = 1u;
    }
    IOSleep(25);

    /* Stage 16: the version tuple must have moved. "Changed" is the judgement, not "equals a
     * constant": this machine has no reference firmware to compare against (design §2.2). */
    gState.phaseBStage = DAGU_BT_PHASEB_STAGE_VERSION;
    if (!readLocalVersion(&gState.localAfter, &gState.localAfterParse)) {
        gState.phaseBOutcome = DAGU_BT_PHASEB_FW_NOT_LIVE;
        LOG_WARN(TAG_BLUETOOTH, BT_CORE, "phase B fw-not-live: 0x1001 did not answer (%s)\n",
                 daguBtParseStatusName(gState.localAfterParse));
        return;
    }
    gState.localChanged = daguBtLocalVersionChanged(gState.localBefore, gState.localAfter) ? 1u : 0u;
    if (gState.localAfter.manufacturer != DAGU_BT_MFG_QUALCOMM) {
        gState.phaseBOutcome = DAGU_BT_PHASEB_FW_NOT_LIVE;
        LOG_WARN(TAG_BLUETOOTH, BT_CORE, "phase B fw-not-live: mfg %u is not Qualcomm (29)\n",
                 (unsigned)gState.localAfter.manufacturer);
        return;
    }
    if (gState.localBefore.valid && gState.localChanged == 0u) {
        gState.phaseBOutcome = DAGU_BT_PHASEB_FW_NOT_LIVE;
        LOG_WARN(TAG_BLUETOOTH, BT_CORE,
                 "phase B fw-not-live: version tuple unchanged (hci %u/%u lmp %u/%u mfg %u)\n",
                 (unsigned)gState.localBefore.hciVersion,
                 (unsigned)gState.localBefore.hciRevision,
                 (unsigned)gState.localBefore.lmpVersion,
                 (unsigned)gState.localBefore.lmpSubversion,
                 (unsigned)gState.localBefore.manufacturer);
        return;
    }

    /* Stage 17: address, and -- on the console path -- the scan that proves RF. */
    gState.phaseBStage = DAGU_BT_PHASEB_STAGE_SCAN;
    (void)readBdAddr(gState.bdAddr, &gState.bdAddrStatus);
    if (!runScan) {
        /* Nothing to fail here: the scan is the only thing this stage can refuse, and the caller
         * asked for it to be skipped. `scanSetup`/`scanMs` stay 0, which `bt.status` prints as
         * `armed=0 ... 0 ms` -- the honest reading for a run that never scanned. */
        gState.scanSetup = 0u;
        gState.scanMs = 0u;
        gState.phaseBOutcome = DAGU_BT_PHASEB_OK;
        LOG_INFO(TAG_BLUETOOTH, BT_CORE,
                 "phase B ok (scan skipped: sk hand-off) baud=%u addr=%02x:%02x:%02x:%02x:%02x:%02x"
                 " addr_parse=%s local hci %u/%u mfg %u changed=%u\n",
                 (unsigned)gState.baudBpsActual, (unsigned)gState.bdAddr[5],
                 (unsigned)gState.bdAddr[4], (unsigned)gState.bdAddr[3],
                 (unsigned)gState.bdAddr[2], (unsigned)gState.bdAddr[1],
                 (unsigned)gState.bdAddr[0], daguBtParseStatusName(gState.bdAddrStatus),
                 (unsigned)gState.localAfter.hciVersion,
                 (unsigned)gState.localAfter.hciRevision,
                 (unsigned)gState.localAfter.manufacturer, (unsigned)gState.localChanged);
        return;
    }
    scanLe();

    if (gState.scanSetup == 0u || gState.advs.reports == 0u) {
        gState.phaseBOutcome = DAGU_BT_PHASEB_SCAN_FAIL;
        LOG_WARN(TAG_BLUETOOTH, BT_CORE,
                 "phase B scan-fail: armed=%u reports=%u devices=%u\n",
                 (unsigned)gState.scanSetup, (unsigned)gState.advs.reports,
                 (unsigned)gState.advs.count);
        return;
    }

    gState.phaseBOutcome = DAGU_BT_PHASEB_OK;
    LOG_INFO(TAG_BLUETOOTH, BT_CORE,
             "phase B ok: baud=%u local hci %u/%u lmp %u/%u mfg %u sub 0x%04x changed=%u "
             "ble %u reports / %u devices in %u ms\n",
             (unsigned)gState.baudBpsActual, (unsigned)gState.localAfter.hciVersion,
             (unsigned)gState.localAfter.hciRevision, (unsigned)gState.localAfter.lmpVersion,
             (unsigned)gState.localAfter.lmpSubversion, (unsigned)gState.localAfter.manufacturer,
             (unsigned)gState.localAfter.lmpSubversion, (unsigned)gState.localChanged,
             (unsigned)gState.advs.reports, (unsigned)gState.advs.count,
             (unsigned)gState.scanMs);
}

/* `bt.phaseb [slow]`. Two halves on purpose:
 *
 *   1. firmware + phase A, *without* the busy flag -- runProbe() takes that flag itself, so a
 *      nested acquire would make a fresh `bt.phaseb` report `busy` against its own phase A;
 *   2. stages 11..17 under the flag, so a second run (or a `bt.probe` on another core) cannot
 *      interleave with a download.
 *
 * `runScan` is forwarded to runPhaseBStages(); TRUE is the console behaviour, FALSE is the
 * `dagu_bt_sk_backend_power()` hand-off. See runPhaseBStages() for why the hand-off skips it.
 *
 * The boot path never calls this: a boot that reflashed the controller's RAM on every power-on
 * would leave a Phase A failure indistinguishable from a Phase B one. */
VOID runPhaseB(UINT32 arg, BOOL runScan)
{
    resetPhaseBState();
    gState.phaseBAttempted = 1u;
    gState.phaseBArg = arg;
    gState.baudTarget = daguBtPhaseBRateForArg(arg);

    LOG_INFO(TAG_BLUETOOTH, BT_CORE, "phase B start (baud=%u path=%s)\n",
             (unsigned)gState.baudTarget, (arg == DAGU_BT_PHASEB_ARG_SLOW) ? "slow" : "fast");

    /* Stage 10a: firmware. A missing blob is a build fact, not a boot failure, so this is the
     * first check and the cheapest one to act on. */
    gState.phaseBStage = DAGU_BT_PHASEB_STAGE_FIRMWARE;
    if (!loadFirmware()) {
        gState.phaseBOutcome = DAGU_BT_PHASEB_NO_FIRMWARE;
        LOG_WARN(TAG_BLUETOOTH, BT_CORE, "phase B no-firmware; nothing sent to the controller\n");
        return;
    }

    /* Stage 10b: the ROM has to be talking before a patch can be pushed into it, and the SE has to
     * be back at 115200 with a known divider. Phase A is therefore run **unconditionally**, not
     * only on a fresh boot:
     *
     *   - a previous `bt.phaseb` that failed in stage 11/12 leaves SE6 at 3.2 Mbit/s (or leaves the
     *     module at 115200 against a 3.2 Mbit/s SE), and retrying a download from that state would
     *     frame every command against the wrong clock;
     *   - the RAM image is not persistent, so the only way to be sure the module is in a known
     *     state is the reset pulse + `EDL_PATCH_VER_REQ` handshake Phase A performs.
     *
     * `dagu-bt-reset=0` is overridden here on purpose: a phase B run that skips the pulse could
     * stream a patch into a controller that never came out of its previous state. The cost is one
     * reset and ~200 ms. */
    const BOOL savedReset = gState.resetEnabled;
    gState.resetEnabled = true;
    LOG_INFO(TAG_BLUETOOTH, BT_CORE, "phase B runs phase A first (previous outcome=%s)\n",
             daguBtProbeOutcomeName(gState.outcome));
    runProbe(false);
    /* Put the boot setting back: a later `bt.probe` must still honour `dagu-bt-reset=0`. */
    gState.resetEnabled = savedReset;
    if (gState.outcome != DAGU_BT_PROBE_ROM_ALIVE && gState.outcome != DAGU_BT_PROBE_OK) {
        gState.phaseBOutcome = DAGU_BT_PHASEB_NO_PHASE_A;
        LOG_WARN(TAG_BLUETOOTH, BT_CORE, "phase B no-phase-a: the ROM did not answer (%s)\n",
                 daguBtProbeOutcomeName(gState.outcome));
        return;
    }

    if (__atomic_exchange_n(&gBusy, 1u, __ATOMIC_ACQ_REL) != 0u) {
        LOG_WARN(TAG_BLUETOOTH, BT_CORE, "probe already running; phase B not started\n");
        gState.phaseBOutcome = DAGU_BT_PHASEB_BUSY;
        return;
    }
    runPhaseBStages(runScan);
    __atomic_store_n(&gBusy, 0u, __ATOMIC_RELEASE);
}



/* ---------------------------------------------------------------------------------------------
 * Console output. One reply sink, the same shape the cpu.* family uses.
 * ------------------------------------------------------------------------------------------- */
struct BtOut {
    VOID (*emit)(VOID *, const CHAR8 *);
    VOID *ctx;

    VOID line(const CHAR8 *text) const
    {
        if (emit != nullptr && text != nullptr) {
            emit(ctx, text);
        }
    }
};

/* Render up to `len` bytes as "aa bb cc ". An empty run renders as "-", so a console line never ends
 * in `data=` with nothing after it. Bounded by `capacity` and by one byte per three characters plus a
 * terminator, so a full 260-byte frame fits the 781-byte buffers the callers declare. */
VOID formatHex(CHAR8 *out, UINTN capacity, const UINT8 *bytes, UINT32 len)
{
    UINTN used = 0u;
    if (out == nullptr || capacity < 2u) {
        return;
    }
    out[0] = '\0';
    for (UINT32 i = 0u; i < len && bytes != nullptr && used + 4u < capacity; i++) {
        snprintf(out + used, capacity - used, "%02x ", (unsigned)bytes[i]);
        used += 3u;
    }
    if (used == 0u) {
        out[0] = '-';
        out[1] = '\0';
    }
}

/* A BD_ADDR in the order a person reads it. HCI carries the six bytes least significant first
 * (Read_BD_ADDR's return parameter, Core v5.2 Vol 4 Part E 7.4.6), so the printed form walks them
 * backwards -- the same reversal every stack does, and the reason a raw `addr=..` dump must not be
 * compared against a phone's settings screen without it.
 *
 * The body is DaguBtPhaseB.h §4a's daguBtFormatBdAddr(), not a second spelling here: the v83 bug was
 * the NVM/0xFC14 writers each owning a reversal, and the printer is the one place the host suite can
 * pin the whole loop against (`mac -> wire -> 0x1009 -> print == mac`). One implementation, so the
 * console and the test cannot disagree. */
VOID formatBdAddr(CHAR8 *out, UINTN capacity, const UINT8 addr[6])
{
    daguBtFormatBdAddr(out, capacity, addr);
}

/* ---------------------------------------------------------------------------------------------
 * Phase C-1: `bt.irqtest [slow]` -- SE6's GIC SPI 607 (INTID 639) as a real interrupt.
 *
 * The proof this command has to produce is narrow on purpose: two parameterless HCI commands
 * (`HCI_Read_Local_Version` 0x1001, `HCI_Read_BD_ADDR` 0x1009) sent by the TX path Phase A/B
 * already proved on hardware, with the *answers* reassembled by the interrupt handler and handed
 * over only after a `thread_wakeup`. So `ok=1` means all of:
 *
 *   irq_count > 0            the GIC really delivered SPI 607 (not another line, not a stray),
 *   poll_fallback == 0       no byte ever sat in the RX FIFO unreported by the line,
 *   rx_frames > 0            the H4 parser completed whole frames *inside* the handler,
 *   tx_frames > 0            the commands went out through the engine's TX accounting,
 *   version_ok && bdaddr_ok  the frames were the answers asked for, with status 0.
 *
 * Manual by construction, like `bt.phaseb`: the boot call site never starts it, so a boot never
 * leaves an interrupt attached behind a command that has already returned. `slow` moves the link
 * back to 115200 first (the documented stop-loss when the rate switch did not take); the bare
 * verb uses whatever rate Phase A/B left.
 * ------------------------------------------------------------------------------------------- */

/* The engine's TX backend: the probe's own FIFO writer, budgeted from the live rate. A second
 * writer inside the engine would be a second thing to keep right, and this one is the one that
 * has carried every byte since Phase A. */
BOOL irqPortSend(const UINT8 *frame, UINT32 length)
{
    return uartSendFrameTimed(frame, length, txBudgetUsec(length));
}

/* One HCI command over the interrupt path. Returns DAGU_BT_IRQ_CMD_*: its Command Complete
 * arrived (the caller still decodes it), it never left the FIFO, or nothing matching came back in
 * the budget.
 *
 * The frame wait is repeated until the Command Complete for `opcode` shows up, exactly as the
 * polling `hciCommandSync()` skips non-matching events: the controller is allowed to emit a vendor
 * or LE event first, and reporting `bad-event` for a reply that did arrive would blame the
 * interrupt for a frame the parser handled correctly. Every frame the handler produced -- skipped
 * ones included -- is already in `rx_frames` and in `bt.trace`. */
#define DAGU_BT_IRQ_CMD_OK      0u
#define DAGU_BT_IRQ_CMD_TX      1u
#define DAGU_BT_IRQ_CMD_TIMEOUT 2u

UINT32 irqCommand(UINT16 opcode, UINT8 *frame, UINT32 capacity, UINT32 *got)
{
    UINT8 request[DAGU_BT_HCI_MAX_FRAME];
    const UINTN length = daguBtBuildCommand(request, sizeof(request), opcode, nullptr, 0u);

    if (got != nullptr) {
        *got = 0u;
    }
    if (length == 0u || !dagu_bt_irq_send(request, (UINT32)length)) {
        return DAGU_BT_IRQ_CMD_TX;
    }
    (void)daguBtHciRecordFrame(&gTrace, nowNs(), 1u, request, (UINT32)length);

    const UINT64 start = nowNs();
    for (;;) {
        const UINT64 elapsedMs = (nowNs() - start) / 1000000ULL;
        if (elapsedMs >= (UINT64)DAGU_BT_IRQ_DEFAULT_TIMEOUT_MS) {
            return DAGU_BT_IRQ_CMD_TIMEOUT;
        }
        const UINT32 left = (UINT32)((UINT64)DAGU_BT_IRQ_DEFAULT_TIMEOUT_MS - elapsedMs);
        UINT32 gotFrame = 0u;
        if (!dagu_bt_irq_wait_frame(left, frame, capacity, &gotFrame)) {
            return DAGU_BT_IRQ_CMD_TIMEOUT;
        }
        (void)daguBtHciRecordFrame(&gTrace, nowNs(), 0u, frame, gotFrame);

        UINT8 status = 0xffu;
        const DaguBtParseStatus parsed =
            daguBtMatchCommandComplete(frame, gotFrame, opcode, &status);
        if (parsed == DAGU_BT_PARSE_OK || parsed == DAGU_BT_PARSE_STATUS) {
            if (got != nullptr) {
                *got = gotFrame;
            }
            return DAGU_BT_IRQ_CMD_OK;
        }
        LOG_VERBOSE(TAG_BLUETOOTH, BT_CORE,
                    "irqtest: skipping event 0x%02x while waiting for 0x%04x\n",
                    (unsigned)(gotFrame > 1u ? frame[1] : 0u), (unsigned)opcode);
    }
}

/* Bring the link (Phase A, then Phase B's RAM patch if it has not run) to "HCI answers", then run
 * the two reads with the RX path owned by the handler. Every exit leaves the line detached and
 * the polling path's enables restored, so a failure never strands an enabled interrupt. */
VOID runIrqtest(UINT32 arg)
{
    gState.irqAttempted = 1u;
    gState.irqOutcome = DAGU_BT_IRQTEST_IDLE;
    gState.irqSpi = DAGU_BT_SE6_SPI;
    gState.irqIntId = DAGU_BT_SE6_INTID;
    gState.irqAttachStatus = 0xffffffffu;
    gState.irqAttachReadback = 0u;
    gState.irqAttachRouterLo = 0xffffffffu;
    gState.irqAttachRouterHi = 0xffffffffu;
    gState.irqRxWatermark = 0u;
    gState.irqBaud = 0u;
    gState.irqCount = 0u;
    gState.irqWakes = 0u;
    gState.irqRxBytes = 0u;
    gState.irqRxFrames = 0u;
    gState.irqTxBytes = 0u;
    gState.irqTxFrames = 0u;
    gState.irqRxDrops = 0u;
    gState.irqPollFallback = 0u;
    gState.irqErrors = 0u;
    gState.irqRearm = 0u;
    gState.irqMasked = 0u;
    gState.irqSpurious = 0u;
    gState.irqLastM = 0u;
    gState.irqLastS = 0u;
    gState.irqRearmBlocked = 0u;
    gState.irqIbsWake = 0u;
    gState.irqIbsSleep = 0u;
    gState.irqIbsAck = 0u;
    gState.irqIbsAckRx = 0u;
    gState.irqIbsWakeTx = 0u;
    gState.irqSampleLen = 0u;
    for (UINT32 i = 0u; i < DAGU_BT_IRQ_RX_SAMPLE_BYTES; i++) {
        gState.irqSample[i] = 0u;
    }
    gState.irqVersionOk = 0u;
    gState.irqVersionParse = DAGU_BT_PARSE_SHORT;
    gState.irqBdAddrOk = 0u;
    gState.irqBdAddrStatus = DAGU_BT_PARSE_SHORT;
    daguBtLocalVersionClear(&gState.irqVersion);
    for (UINT32 i = 0u; i < 6u; i++) {
        gState.irqBdAddr[i] = 0u;
    }

    /* 1. A controller that never answered Phase A cannot answer an HCI command either. */
    if (!gState.attempted) {
        runProbe(false);
    }
    if (gState.outcome != DAGU_BT_PROBE_OK && gState.outcome != DAGU_BT_PROBE_ROM_ALIVE) {
        gState.irqOutcome = DAGU_BT_IRQTEST_NO_LINK;
        LOG_WARN(TAG_BLUETOOTH, BT_CORE, "irqtest: no link (phase A outcome=%s)\n",
                 daguBtProbeOutcomeName(gState.outcome));
        return;
    }

    /* 2. HCI is only live after the RAM patch, so a first run drives Phase B -- the same manual
     *    order `bt.phaseb` documents. A link that already ran it is not re-downloaded: 927 ms of
     *    TLV plus a controller reset are not worth re-proving numbers this command can reuse. */
    if (gState.phaseBAttempted == 0u && dagu_bt_firmware_present != 0u) {
        LOG_INFO(TAG_BLUETOOTH, BT_CORE, "irqtest: phase B not run yet; running it first\n");
        runPhaseB(arg == DAGU_BT_IRQTEST_ARG_SLOW ? DAGU_BT_PHASEB_ARG_SLOW
                                                  : DAGU_BT_PHASEB_ARG_FAST,
                  /* A console diagnostic: keep the scan, exactly like `bt.phaseb`. */
                  true);
    }

    /* 3. `slow`: put the link back at 115200 before anything is attached. The switch itself is
     *    Phase B's proven routine -- re-driving the RCG here would be a second copy of it. */
    if (arg == DAGU_BT_IRQTEST_ARG_SLOW && gState.baudBpsActual > DAGU_BT_RATE_115200) {
        const UINT32 switched = switchSe6Baud(DAGU_BT_RATE_115200);
        if (switched != DAGU_BT_BAUD_SWITCH_OK) {
            gState.irqOutcome = DAGU_BT_IRQTEST_NO_LINK;
            LOG_ERROR(TAG_BLUETOOTH, BT_CORE, "irqtest: 115200 switch refused (status=%u)\n",
                      (unsigned)switched);
            return;
        }
    }
    gState.irqBaud = (gState.baudBpsActual != 0u) ? gState.baudBpsActual : DAGU_BT_RATE_115200;

    if (!windowMapped(gSe6)) {
        gState.irqOutcome = DAGU_BT_IRQTEST_NO_WINDOW;
        LOG_ERROR(TAG_BLUETOOTH, BT_CORE, "irqtest: SE6 window not mapped\n");
        return;
    }

    /* 4. Attach. Anything already in the RX FIFO (ROM noise, the tail of a previous exchange) is
     *    dropped with the polling path's own drain *before* the line exists -- housekeeping, not a
     *    fallback, so it is deliberately not counted in poll_fallback. */
    DaguBtIrqPort port;
    port.se6 = gSe6.va;
    port.baud = gState.irqBaud;
    port.send = irqPortSend;

    uartDrainRx();

    DaguBtIrqAttachInfo info;
    info.status = 0xffffffffu;
    info.readback = 0u;
    info.routerLo = 0xffffffffu;
    info.routerHi = 0xffffffffu;
    info.rxWatermark = 0u;
    if (!dagu_bt_irq_attach(port, &info)) {
        gState.irqAttachStatus = info.status;
        gState.irqAttachReadback = info.readback;
        gState.irqAttachRouterLo = info.routerLo;
        gState.irqAttachRouterHi = info.routerHi;
        gState.irqRxWatermark = info.rxWatermark;
        /* No fallback: the whole point of this command is the line. `irq-unavailable` is the
         * honest answer, and C-1's gate stays closed until the GIC accepts INTID 639. */
        gState.irqOutcome = DAGU_BT_IRQTEST_IRQ_UNAVAILABLE;
        return;
    }
    gState.irqAttachStatus = info.status;
    gState.irqAttachReadback = info.readback;
    gState.irqAttachRouterLo = info.routerLo;
    gState.irqAttachRouterHi = info.routerHi;
    gState.irqRxWatermark = info.rxWatermark;

    if (!dagu_bt_irq_arm_rx()) {
        /* The read command was refused: an interrupt could only report transmit completion, which
         * cannot produce an answer. Tear down instead of claiming a working RX path. */
        dagu_bt_irq_stop_rx();
        dagu_bt_irq_detach();
        uartFinishRx();
        gState.irqOutcome = DAGU_BT_IRQTEST_RX_TIMEOUT;
        LOG_ERROR(TAG_BLUETOOTH, BT_CORE, "irqtest: RX read command not armed; line detached\n");
        return;
    }

    /* 5. The two questions. Both answers are parsed before the next command is sent, because the
     *    reply buffer is reused. Sized to a whole H4 frame (1029 B) rather than a command's 260: the
     *    two answers are small, but anything else the controller sends meanwhile -- an ACL packet
     *    from the stack that just attached -- would not fit a 260-byte buffer and the ring would
     *    skip it. `bt.irqtest` should see the same frames the runtime path does. */
    UINT8 frame[DAGU_BT_H4_MAX_FRAME];
    UINT32 got = 0u;
    const UINT32 versionStep = irqCommand(DAGU_BT_HCI_OP_READ_LOCAL_VERSION, frame, sizeof(frame),
                                          &got);
    if (versionStep == DAGU_BT_IRQ_CMD_OK && got != 0u) {
        gState.irqVersionParse = daguBtParseLocalVersion(frame, got, &gState.irqVersion);
        gState.irqVersionOk =
            (gState.irqVersionParse == DAGU_BT_PARSE_OK) ? 1u : 0u;
    }

    got = 0u;
    const UINT32 addrStep =
        irqCommand(DAGU_BT_HCI_OP_READ_BD_ADDR, frame, sizeof(frame), &got);
    if (addrStep == DAGU_BT_IRQ_CMD_OK && got != 0u) {
        gState.irqBdAddrStatus = daguBtParseBdAddr(frame, got, gState.irqBdAddr);
        gState.irqBdAddrOk = (gState.irqBdAddrStatus == DAGU_BT_PARSE_OK) ? 1u : 0u;
    }

    /* 6. Teardown, in the reverse order of the attach: stop the re-arm, close the sources, mask
     *    the GIC line, restore the polling path, and only then cancel the RX sequencer -- a
     *    cancel the handler would otherwise race back on. */
    dagu_bt_irq_stop_rx();
    dagu_bt_irq_detach();
    uartFinishRx();

    DaguBtIrqSnapshot snapshot;
    dagu_bt_irq_snapshot(&snapshot);
    gState.irqCount = snapshot.irq_count;
    gState.irqWakes = snapshot.wakes;
    gState.irqRxBytes = snapshot.rx_bytes;
    gState.irqRxFrames = snapshot.rx_frames;
    gState.irqTxBytes = snapshot.tx_bytes;
    gState.irqTxFrames = snapshot.tx_frames;
    gState.irqRxDrops = snapshot.rx_drops;
    gState.irqPollFallback = snapshot.poll_fallback;
    gState.irqErrors = snapshot.errors;
    gState.irqRearm = snapshot.rearm;
    gState.irqMasked = snapshot.masked;
    gState.irqSpurious = snapshot.spurious;
    gState.irqLastM = snapshot.last_m_irq;
    gState.irqLastS = snapshot.last_s_irq;
    gState.irqRearmBlocked = snapshot.rearm_blocked;
    gState.irqIbsWake = snapshot.ibs_wake;
    gState.irqIbsSleep = snapshot.ibs_sleep;
    gState.irqIbsAck = snapshot.ibs_ack;
    gState.irqIbsAckRx = snapshot.ibs_ack_rx;
    gState.irqIbsWakeTx = snapshot.ibs_wake_tx;
    gState.irqSampleLen = snapshot.rx_sample_len;
    for (UINT32 i = 0u; i < DAGU_BT_IRQ_RX_SAMPLE_BYTES; i++) {
        gState.irqSample[i] = (i < snapshot.rx_sample_len) ? snapshot.rx_sample[i] : 0u;
    }

    if (versionStep == DAGU_BT_IRQ_CMD_TX || addrStep == DAGU_BT_IRQ_CMD_TX) {
        gState.irqOutcome = DAGU_BT_IRQTEST_TX_FAIL;
    } else if (versionStep == DAGU_BT_IRQ_CMD_TIMEOUT || addrStep == DAGU_BT_IRQ_CMD_TIMEOUT) {
        /* A budget that expired with no frame at all is the line's failure; one that expired
         * after frames arrived is a wrong answer, and saying `rx-timeout` for it would send the
         * next reader looking at the interrupt instead of the controller. */
        gState.irqOutcome = (gState.irqRxFrames == 0u) ? DAGU_BT_IRQTEST_RX_TIMEOUT
                                                       : DAGU_BT_IRQTEST_BAD_EVENT;
    } else if (gState.irqVersionParse == DAGU_BT_PARSE_STATUS ||
               gState.irqBdAddrStatus == DAGU_BT_PARSE_STATUS) {
        gState.irqOutcome = DAGU_BT_IRQTEST_STATUS_NONZERO;
    } else if (gState.irqCount == 0u) {
        /* Frames arrived (the parses above succeeded) with zero GIC entries: impossible unless a
         * second reader took the bytes, which is exactly what must never be hidden. */
        gState.irqOutcome = DAGU_BT_IRQTEST_NO_IRQ;
    } else if (gState.irqPollFallback != 0u) {
        gState.irqOutcome = DAGU_BT_IRQTEST_POLLED;
    } else if (!daguBtIrqTestPassed(snapshot) || gState.irqVersionOk == 0u ||
               gState.irqBdAddrOk == 0u) {
        gState.irqOutcome = DAGU_BT_IRQTEST_BAD_EVENT;
    } else {
        gState.irqOutcome = DAGU_BT_IRQTEST_OK;
    }

    LOG_INFO(TAG_BLUETOOTH, BT_CORE,
             "irqtest: spi=%u intid=%u count=%u wakes=%u rx=%u/%u tx=%u/%u poll_fallback=%u "
             "outcome=%s\n",
             (unsigned)gState.irqSpi, (unsigned)gState.irqIntId, (unsigned)gState.irqCount,
             (unsigned)gState.irqWakes, (unsigned)gState.irqRxBytes,
             (unsigned)gState.irqRxFrames, (unsigned)gState.irqTxBytes,
             (unsigned)gState.irqTxFrames, (unsigned)gState.irqPollFallback,
             daguBtIrqtestOutcomeName(gState.irqOutcome));
}

/* The Phase C-1 half of `bt.status`, and the whole reply of `bt.irqtest`. The first line is the
 * acceptance line in `_work/modules/bluetooth/phase-c-design.md` §5.1's field order, verbatim:
 * `spi / intid / count / wakes / rx_bytes / rx_frames / poll_fallback / ok`. Everything else is
 * the evidence behind it. */
VOID printIrqtest(const BtOut &out, BOOL announce)
{
    CHAR8 line[224];
    CHAR8 mac[20];

    if (gState.irqAttempted == 0u) {
        if (announce) {
            out.line("[bt] irqtest not run; `bt.irqtest` attaches SPI 607 and asks two HCI "
                     "questions\r\n");
        }
        return;
    }

    snprintf(line, sizeof(line),
             "[bt] irq spi=%u intid=%u count=%u wakes=%u rx_bytes=%u rx_frames=%u "
             "poll_fallback=%u ok=%u\r\n",
             (unsigned)gState.irqSpi, (unsigned)gState.irqIntId, (unsigned)gState.irqCount,
             (unsigned)gState.irqWakes, (unsigned)gState.irqRxBytes,
             (unsigned)gState.irqRxFrames, (unsigned)gState.irqPollFallback,
             (gState.irqOutcome == DAGU_BT_IRQTEST_OK) ? 1u : 0u);
    out.line(line);

    snprintf(line, sizeof(line),
             "[bt] irq tx_bytes=%u tx_frames=%u rx_drops=%u errors=%u rearm=%u masked=%u "
             "spurious=%u rearm_blocked=%u last_m=0x%08x last_s=0x%08x\r\n",
             (unsigned)gState.irqTxBytes, (unsigned)gState.irqTxFrames,
             (unsigned)gState.irqRxDrops, (unsigned)gState.irqErrors, (unsigned)gState.irqRearm,
             (unsigned)gState.irqMasked, (unsigned)gState.irqSpurious,
             (unsigned)gState.irqRearmBlocked,
             (unsigned)gState.irqLastM, (unsigned)gState.irqLastS);
    out.line(line);

    /* QCA IBS: the control codes the handler recognised instead of dropping. `ibs_wake` without
     * `ibs_ack` means the controller asked to be woken and the 0xFC never went out (that is v72);
     * `ibs_wake` equal to `ibs_ack` with `rx_frames` still 0 moves the search past this handshake. */
    snprintf(line, sizeof(line),
             "[bt] irq ibs_wake=%u ibs_sleep=%u ibs_ack=%u ibs_ack_rx=%u ibs_wake_tx=%u\r\n",
             (unsigned)gState.irqIbsWake, (unsigned)gState.irqIbsSleep,
             (unsigned)gState.irqIbsAck, (unsigned)gState.irqIbsAckRx,
             (unsigned)gState.irqIbsWakeTx);
    out.line(line);

    /* What the handler actually read, verbatim. A run whose numbers cannot be true -- `rx_bytes`
     * equal to `rx_drops` with `rx_frames` at 0 -- is decided by this line: bytes that are not H4
     * frames show up here as they were read, and a run that read nothing at all leaves the row of
     * zeros with `len=0` (v71's shape, where the tail rule threw every byte away before the
     * reassembler saw it). Sixteen bytes is enough to tell the two apart at a glance. */
    CHAR8 sample[DAGU_BT_IRQ_RX_SAMPLE_BYTES * 2u + 1u];
    const CHAR8 *const hex = "0123456789abcdef";
    for (UINT32 i = 0u; i < DAGU_BT_IRQ_RX_SAMPLE_BYTES; i++) {
        const UINT32 value = (i < gState.irqSampleLen) ? (UINT32)gState.irqSample[i] : 0u;
        sample[i * 2u] = hex[(value >> 4) & 0x0fu];
        sample[i * 2u + 1u] = hex[value & 0x0fu];
    }
    sample[DAGU_BT_IRQ_RX_SAMPLE_BYTES * 2u] = '\0';
    snprintf(line, sizeof(line), "[bt] irq rx_sample=%s len=%u\r\n", sample,
             (unsigned)gState.irqSampleLen);
    out.line(line);

    snprintf(line, sizeof(line),
             "[bt] irq attach=0x%x readback=0x%x router=0x%x%08x baud=%u outcome=%s "
             "version_ok=%u bdaddr_ok=%u\r\n",
             (unsigned)gState.irqAttachStatus, (unsigned)gState.irqAttachReadback,
             (unsigned)gState.irqAttachRouterHi, (unsigned)gState.irqAttachRouterLo,
             (unsigned)gState.irqBaud, daguBtIrqtestOutcomeName(gState.irqOutcome),
             (unsigned)gState.irqVersionOk, (unsigned)gState.irqBdAddrOk);
    out.line(line);
    snprintf(line, sizeof(line), "[bt] irq rx_wm=%u\r\n", (unsigned)gState.irqRxWatermark);
    out.line(line);

    formatBdAddr(mac, sizeof(mac), gState.irqBdAddr);
    snprintf(line, sizeof(line),
             "[bt] irq hci version=%u:%u lmp=%u:%u mfg=%u addr=%s version_parse=%s "
             "addr_parse=%s\r\n",
             (unsigned)gState.irqVersion.hciVersion,
             (unsigned)gState.irqVersion.hciRevision,
             (unsigned)gState.irqVersion.lmpVersion,
             (unsigned)gState.irqVersion.lmpSubversion,
             (unsigned)gState.irqVersion.manufacturer, mac,
             daguBtParseStatusName(gState.irqVersionParse),
             daguBtParseStatusName(gState.irqBdAddrStatus));
    out.line(line);
}

/* `bt.irqtest [slow]`: run it, then print the block above. No `printStatus` here -- the irqtest
 * block is self-contained and the status dump is 40 lines of Phase A/B state that did not move. */
VOID handleIrqtest(const BtOut &out, const CHAR8 *rest)
{
    runIrqtest(daguBtIrqtestArg(rest));
    printIrqtest(out, true);
}

/* `bt.sk`: the Skywalk transport's console mouth (DaguBtSkCore.h §12). Always prints the block --
 * after `start` or `stop` the point of the command is what the transition left behind, and a
 * `status` that printed nothing would be the one verb nobody could check. */
VOID printSk(const BtOut &out)
{
    DaguBtSkSnapshot snapshot;
    /* 640, not 320: the worst legal line is a 63-byte firmware label and every counter at
     * UINT32_MAX, plus the Phase C-2 `pub=`/`mac=` tail and the two ISR counters v85 appended to
     * the end (` irq_drops=4294967295 masked=4294967295`, 40 bytes). The worst case is ~470 bytes,
     * so 640 leaves margin; a buffer that fits only the common case prints nothing at all in the
     * case worth reading. */
    CHAR8 line[640];
    dagu_bt_sk_snapshot(&snapshot);
    if (daguBtSkFormat(line, sizeof(line), snapshot) == 0u) {
        out.line("[bt sk] cannot format the status line\r\n");
        return;
    }
    out.line(line);
    out.line("\r\n");
}

VOID handleSk(const BtOut &out, const CHAR8 *rest)
{
    /* A bare `bt.sk` reads: the default must never start a power sequence by accident, which is
     * why `daguBtSkArg()` answers STATUS for an unknown word as well. */
    switch (daguBtSkArg(rest)) {
    case DAGU_BT_SK_ARG_START:
        dagu_bt_sk_start();
        break;
    case DAGU_BT_SK_ARG_STOP:
        dagu_bt_sk_stop();
        break;
    case DAGU_BT_SK_ARG_STATUS:
    default:
        break;
    }
    printSk(out);
}

/* The Phase B half of `bt.status`. Every line is a fact the run cannot prove from the Phase A
 * block: which blobs went in, whether the rate moved, how many segments the controller accepted,
 * what the version tuple did, and who was heard on the air. */
VOID printPhaseB(const BtOut &out)
{
    CHAR8 line[224];
    CHAR8 mac[20];

    if (gState.phaseBAttempted == 0u) {
        out.line("[bt] phaseb not run; `bt.phaseb` (3.2 Mbit/s) or `bt.phaseb slow` (115200)\r\n");
        return;
    }

    snprintf(line, sizeof(line),
             "[bt] phaseb stage=%u(%s) outcome=%s path=%s target=%u actual=%u switched=%u "
             "switch=%u rcg=%u Hz cfg=0x%x m/n=0x%x/0x%x\r\n",
             (unsigned)gState.phaseBStage, daguBtPhaseBStageName(gState.phaseBStage),
             daguBtPhaseBOutcomeName(gState.phaseBOutcome),
             (gState.phaseBArg == DAGU_BT_PHASEB_ARG_SLOW) ? "slow" : "fast",
             (unsigned)gState.baudTarget, (unsigned)gState.baudBpsActual,
             (unsigned)gState.baudSwitched, (unsigned)gState.baudSwitchStatus,
             (unsigned)gState.baudRcgHz, (unsigned)gState.baudRcgCfg, (unsigned)gState.baudRcgN,
             (unsigned)gState.baudRcgM);
    out.line(line);

    snprintf(line, sizeof(line),
             "[bt] firmware present=%u tlv=%u B %s sha=%u mode=%u | nvm=%u B %s sha=%u\r\n",
             (unsigned)gState.fwPresent, (unsigned)gState.fwTlvBytes,
             daguBtTlvStatusName(gState.fwTlvType), (unsigned)gState.fwTlvShaOk,
             (unsigned)gState.fwDownloadMode, (unsigned)gState.fwNvmBytes,
             daguBtTlvStatusName(gState.fwNvmType), (unsigned)gState.fwNvmShaOk);
    out.line(line);

    snprintf(line, sizeof(line),
             "[bt] download tlv=%u/%u nvm=%u/%u segs patched=%u/%u tags hci@0x%x sleep@0x%x "
             "baud +1=0x%02x +2=0x%02x shipped hci[0]=0x%02x sleep=[0x%02x 0x%02x] "
             "bd_addr@0x%x written=%u shipped=%02x:%02x:%02x:%02x:%02x:%02x ms=%u\r\n",
             (unsigned)gState.tlvSegments, (unsigned)gState.tlvSegmentsExpected,
             (unsigned)gState.nvmSegments, (unsigned)gState.nvmSegmentsExpected,
             (unsigned)gState.nvmPatched, (unsigned)gState.nvmTagCount,
             (unsigned)gState.nvmHciOffset, (unsigned)gState.nvmSleepOffset,
             (unsigned)gState.nvmBaudAt1, (unsigned)gState.nvmBaudAt2,
             (unsigned)gState.nvmHciFlags, (unsigned)gState.nvmSleepAt0,
             (unsigned)gState.nvmSleepAt1, (unsigned)gState.nvmBdAddrOffset,
             (unsigned)gState.nvmBdAddrWritten, (unsigned)gState.nvmBdAddrShipped[0],
             (unsigned)gState.nvmBdAddrShipped[1], (unsigned)gState.nvmBdAddrShipped[2],
             (unsigned)gState.nvmBdAddrShipped[3], (unsigned)gState.nvmBdAddrShipped[4],
             (unsigned)gState.nvmBdAddrShipped[5], (unsigned)gState.downloadMs);
    out.line(line);

    snprintf(line, sizeof(line),
             "[bt] verify soc=0x%08x rom=0x%04x parse=%s reset=%u diag=0x%02x\r\n",
             (unsigned)gState.verifySoc, (unsigned)gState.verifyRom,
             daguBtParseStatusName(gState.verifyStatus), (unsigned)gState.resetOk,
             (unsigned)gState.diagLogStatus);
    out.line(line);

    /* before/after side by side: the line that makes "the firmware is live" checkable instead of
     * asserted. `--` means that half never answered 0x1001. */
    snprintf(line, sizeof(line),
             "[bt] version before %s %u/%u lmp %u/%u mfg %u | after %s %u/%u lmp %u/%u mfg %u "
             "changed=%u\r\n",
             gState.localBefore.valid ? "ok" : "--", (unsigned)gState.localBefore.hciVersion,
             (unsigned)gState.localBefore.hciRevision, (unsigned)gState.localBefore.lmpVersion,
             (unsigned)gState.localBefore.lmpSubversion, (unsigned)gState.localBefore.manufacturer,
             gState.localAfter.valid ? "ok" : "--", (unsigned)gState.localAfter.hciVersion,
             (unsigned)gState.localAfter.hciRevision, (unsigned)gState.localAfter.lmpVersion,
             (unsigned)gState.localAfter.lmpSubversion, (unsigned)gState.localAfter.manufacturer,
             (unsigned)gState.localChanged);
    out.line(line);

    formatBdAddr(mac, sizeof(mac), gState.bdAddr);
    snprintf(line, sizeof(line),
             "[bt] bd_addr=%s status=%s scan armed=%u ms=%u reports=%u devices=%u overflow=%u\r\n",
             (gState.bdAddrStatus == DAGU_BT_PARSE_OK) ? mac : "--",
             daguBtParseStatusName(gState.bdAddrStatus), (unsigned)gState.scanSetup,
             (unsigned)gState.scanMs, (unsigned)gState.advs.reports, (unsigned)gState.advs.count,
             (unsigned)gState.advs.overflow);
    out.line(line);

    /* The Phase C-1 hand-off: the reset the handler inherits the line from, and whether the
     * controller took the published address. `reset=0` with `outcome=ok` means the hand-off never
     * ran (a console `bt.phaseb` run), not a failure. */
    snprintf(line, sizeof(line), "[bt] sk hand-off reset=%u addr_written=%u\r\n",
             (unsigned)gState.skResetOk, (unsigned)gState.skAddrWritten);
    out.line(line);

    /* The first five neighbours, which is what "the radio works" looks like from a console. */
    for (UINT32 i = 0u; i < gState.advs.count && i < 5u; i++) {
        formatBdAddr(mac, sizeof(mac), gState.advs.slots[i].addr);
        snprintf(line, sizeof(line), "[bt] adv %u %s type=%u rssi=%d name=%s\r\n", (unsigned)i, mac,
                 (unsigned)gState.advs.slots[i].addrType, (int)gState.advs.slots[i].rssi,
                 (gState.advs.slots[i].name[0] != '\0') ? gState.advs.slots[i].name : "-");
        out.line(line);
    }
}

VOID printStatus(const BtOut &out)
{
    CHAR8 line[224];
    snprintf(line, sizeof(line), "[bt] mode=%u (%s) reset=%u outcome=%s stage=%u trace=%llu/%llu\r\n",
             (unsigned)gState.mode, gState.mode == 1u ? "phase-a" : "off",
             (unsigned)(gState.resetEnabled ? 1u : 0u),
             daguBtProbeOutcomeName(gState.outcome), (unsigned)gState.stage,
             (unsigned long long)daguBtHciHead(&gTrace),
             (unsigned long long)gTrace.dropped);
    out.line(line);

    if (!gState.attempted) {
        out.line("[bt] not probed yet; `bt.probe` runs phase A now\r\n");
        return;
    }

    /* The two facts a bring-up reader needs first: which SE this probe drives, and which pads the
     * four UART roles resolved to. They are printed unconditionally -- including right after a
     * `bt.probe loopback` -- because "the wrong SE" and "the wrong pad" are the two failures that
     * look like a dead module from every other line. */
    snprintf(line, sizeof(line),
             "[bt] se6=0x%llx uart gpio cts/rts/tx/rx=%u/%u/%u/%u func=qup%d\r\n",
             (unsigned long long)DAGU_BT_SE6_BASE_PHYS, (unsigned)DAGU_BT_GPIO_UART_CTS,
             (unsigned)DAGU_BT_GPIO_UART_RTS, (unsigned)DAGU_BT_GPIO_UART_TX,
             (unsigned)DAGU_BT_GPIO_UART_RX, DAGU_BT_SE6_INDEX);
    out.line(line);

    snprintf(line, sizeof(line),
             "[bt] se6 fw=0x%08x protocol=%u version=%u fifo_disable=0x%x\r\n",
             (unsigned)gState.fwRevision, (unsigned)gState.fwProtocol,
             (unsigned)gState.fwVersion, (unsigned)gState.fifoDisable);
    out.line(line);

    /* The SE self-test, once it has been asked for. `ok=1` means all five pattern bytes left the TX
     * FIFO and came back through the RX FIFO unchanged with no pad, no rail and no module in the
     * path, so this is the line that decides whether a silent wire is the module's fault at all --
     * and `status` names the step that stopped instead of leaving it to be guessed. */
    if (gState.loopbackStatus != DAGU_BT_LOOPBACK_NOT_RUN) {
        CHAR8 lbTx[3u * DAGU_BT_LOOPBACK_BYTES + 1u];
        CHAR8 lbRx[3u * DAGU_BT_LOOPBACK_BYTES + 1u];
        formatHex(lbTx, sizeof(lbTx), gState.loopbackTx, DAGU_BT_LOOPBACK_BYTES);
        formatHex(lbRx, sizeof(lbRx), gState.loopbackRx, gState.loopbackGot);
        snprintf(line, sizeof(line),
                 "[bt] loopback ok=%u got=%u/%u status=%s loopback_cfg=0x%x tx=%s rx=%s\r\n",
                 (gState.loopbackStatus == DAGU_BT_LOOPBACK_OK) ? 1u : 0u,
                 (unsigned)gState.loopbackGot, (unsigned)DAGU_BT_LOOPBACK_BYTES,
                 daguBtLoopbackStatusName(gState.loopbackStatus),
                 (unsigned)gState.loopbackCfgReadback, lbTx, lbRx);
        out.line(line);
    }

    snprintf(line, sizeof(line),
             "[bt] clk=%u Hz div=%u baud=%u ser_cfg=0x%x rcg cfg/m/n=%u/%u/%u was %u/%u/%u\r\n",
             (unsigned)gState.serHz, (unsigned)daguBtSerClkDiv(gState.serClkCfg),
             (unsigned)gState.baudActual, (unsigned)gState.serClkCfg, (unsigned)gState.rcgCfgAfter,
             (unsigned)gState.rcgMAfter, (unsigned)gState.rcgNAfter, (unsigned)gState.rcgCfgBefore,
             (unsigned)gState.rcgMBefore, (unsigned)gState.rcgNBefore);
    out.line(line);

    /* The RCG's command register, before and after each step: bit 31 of the first word is the fact
     * that decides whether an update can ever latch, and the last word shows the force enable was
     * dropped again. This is the line to read when stage 2 fails. */
    snprintf(line, sizeof(line),
             "[bt] rcg cmd 0x%08x -> root 0x%08x -> upd 0x%08x -> rel 0x%08x root_off=%u\r\n",
             (unsigned)gState.rcgCmdBefore, (unsigned)gState.rcgCmdRootEnabled,
             (unsigned)gState.rcgCmdAfterUpdate, (unsigned)gState.rcgCmdAfterRelease,
             daguBtRcgRootOff(gState.rcgCmdBefore) ? 1u : 0u);
    out.line(line);

    snprintf(line, sizeof(line),
             "[bt] rcg d/m/n 0x%04x/%u/0x%04x -> 0x%04x/%u/0x%04x cfg 0x%08x -> 0x%08x\r\n",
             (unsigned)(gState.rcgDBefore & DAGU_BT_RCG_MND_MASK),
             (unsigned)(gState.rcgMBefore & DAGU_BT_RCG_MND_MASK),
             (unsigned)(gState.rcgNBefore & DAGU_BT_RCG_MND_MASK),
             (unsigned)(gState.rcgDAfter & DAGU_BT_RCG_MND_MASK),
             (unsigned)(gState.rcgMAfter & DAGU_BT_RCG_MND_MASK),
             (unsigned)(gState.rcgNAfter & DAGU_BT_RCG_MND_MASK), (unsigned)gState.rcgCfgBefore,
             (unsigned)gState.rcgCfgAfter);
    out.line(line);

    snprintf(line, sizeof(line),
             "[bt] vote 0x%08x -> 0x%08x halt=0x%08x gpll0=0x%08x/0x%08x pads_bad=%u fabric=0x%08x\r\n",
             (unsigned)gState.voteBefore, (unsigned)gState.voteAfter, (unsigned)gState.haltStatus,
             (unsigned)gState.gpll0Mode, (unsigned)gState.gpll0Enable, (unsigned)gState.padCfgBad,
             (unsigned)gState.voteFabric);
    out.line(line);

    /* The supplies. Read this line first when the outcome is `no-power` or when the exchange
     * produced nothing at all: a module whose VDDIO/VDD_AON/VDD_DIG are off cannot drive its UART,
     * and no amount of GENI programming will produce a byte. `rc` is 0 for a completed RPMh request,
     * 1-4 for a command-database refusal (see DaguBtCmdDbStatus) and >=0x64 for a failed poll. */
    snprintf(line, sizeof(line),
             "[bt] rails up=%u/%u rc smpa4=%u smpa6=%u smpa5=%u smpc8=%u ldoa16=%u cmd_db=%u "
             "drv=0x%08x\r\n",
             (unsigned)gState.railsVoted, (unsigned)DAGU_BT_RAIL_COUNT,
             (unsigned)gState.railRc[DAGU_BT_RAIL_VDDIO], (unsigned)gState.railRc[DAGU_BT_RAIL_AON],
             (unsigned)gState.railRc[DAGU_BT_RAIL_RFA1], (unsigned)gState.railRc[DAGU_BT_RAIL_RFA2],
             (unsigned)gState.railRc[DAGU_BT_RAIL_ASD], (unsigned)gState.cmdDbStatus,
             (unsigned)gState.rscDrvId);
    out.line(line);

    snprintf(line, sizeof(line),
             "[bt] rail addr 0x%08x/0x%08x/0x%08x/0x%08x/0x%08x mV 1800/950/2000/1350/3024\r\n",
             (unsigned)gState.railAddr[DAGU_BT_RAIL_VDDIO],
             (unsigned)gState.railAddr[DAGU_BT_RAIL_AON],
             (unsigned)gState.railAddr[DAGU_BT_RAIL_RFA1],
             (unsigned)gState.railAddr[DAGU_BT_RAIL_RFA2],
             (unsigned)gState.railAddr[DAGU_BT_RAIL_ASD]);
    out.line(line);

    /* Both straps, read back from the TLMM after the pulse. `gpio21 io` bit 1 is the level the probe
     * is driving (1 = module released from reset), bit 0 is what the pad actually reads.
     * `gpio124 io` bit 0 is the module's SW_CTRL: high = asserted/out of reset, low = the module did
     * not come up (bluetooth-power.c:396-403 treats "no SW_CTRL" as a failure worth a debug pin).
     * `ctl` is there so a pad owned by somebody else is visible instead of inferred. */
    snprintf(line, sizeof(line),
             "[bt] reset=%s gpio%u ctl=0x%08x io=0x%08x | sw_ctrl=gpio%u ctl=0x%08x io=0x%08x "
             "level=%u\r\n",
             gState.resetPulsed != 0u ? "pulsed" : "skipped", (unsigned)DAGU_BT_GPIO_RESET,
             (unsigned)gState.resetCtl, (unsigned)gState.resetIo, (unsigned)DAGU_BT_GPIO_SW_CTRL,
             (unsigned)gState.swCtrlCtl, (unsigned)gState.swCtrlIo, (unsigned)gState.swCtrlLevel);
    out.line(line);

    /* The two exchanges, byte for byte: this is the line the bring-up notes quote.
     *
     * `attempted` is printed instead of a silent zero, and each exchange has its own TX/RX counters,
     * because `txLen`/`rxLen` belong to whichever exchange ran last: a v64 run that stopped inside
     * the EDL handshake printed that 5-byte request as "hci reset tx=5", i.e. it named an exchange
     * that never happened. `rx_tail` is the FIFO residue collectRxTail() rescued -- on v64 that was
     * the only byte on the wire and it was the whole diagnosis. */
    CHAR8 hex[3u * DAGU_BT_HCI_MAX_FRAME + 1u];
    CHAR8 tailHex[3u * DAGU_BT_HCI_MAX_FRAME + 1u];
    formatHex(hex, sizeof(hex), gState.rx, gState.rxLen);
    formatHex(tailHex, sizeof(tailHex), gState.rxTail, gState.rxTailLen);
    /* `parse` only means something when bytes came back: a run that timed out must not print the
     * stale "ok" of a previous one. */
    const CHAR8 *parseName =
        (gState.rxLen == 0u) ? "--" : daguBtParseStatusName(gState.parseStatus);
    if (gState.hciAttempted != 0u) {
        snprintf(line, sizeof(line),
                 "[bt] hci reset tx=%u rx=%u status=0x%02x parse=%s data=%s rx_tail=%s\r\n",
                 (unsigned)gState.txLen, (unsigned)gState.rxLen,
                 (gState.hciStatus == 0xffffffffu) ? 0xffu : (unsigned)gState.hciStatus, parseName,
                 hex, tailHex);
    } else {
        snprintf(line, sizeof(line),
                 "[bt] hci reset not attempted (stage %u stopped first) data=%s rx_tail=%s\r\n",
                 (unsigned)gState.stage, hex, tailHex);
    }
    out.line(line);

    /* The EDL version request, same shape: `qca req` is what went out and what the FIFO yielded for
     * it, whether or not it decoded. */
    snprintf(line, sizeof(line), "[bt] qca req tx=%u rx=%u state=%s\r\n",
             (unsigned)gState.qcaTxLen, (unsigned)gState.qcaRxLen,
             (gState.qcaAttempted != 0u) ? "sent" : "not-sent");
    out.line(line);

    /* The handshake that decides whether the transport is alive. `ok=0` with `parse=ok` means the
     * EDL version frame was never attempted (the run stopped earlier); `ok=1` means bytes came back
     * from the module and they decoded as struct rome_version. `via` is the event code they arrived
     * in: 0x0e Command Complete (what this part's ROM uses) or 0xff vendor event. */
    snprintf(line, sizeof(line),
             "[bt] qca ver ok=%u via=0x%02x product=0x%08x patch=0x%04x rom=0x%04x soc=0x%08x "
             "parse=%s hci_reset=%u\r\n",
             (unsigned)gState.qcaVerOk, (unsigned)gState.qcaVerEvent,
             (unsigned)gState.qcaProductId, (unsigned)gState.qcaPatchVer,
             (unsigned)gState.qcaRomVersion, (unsigned)gState.qcaSocId,
             daguBtParseStatusName(gState.qcaParseStatus), (unsigned)gState.hciResetOk);
    out.line(line);

    /* The RX sequencer as it was armed, not as it was left. This is the line that separates "the
     * module said nothing" from "the probe never listened": `active=1` means outseq 1 is running
     * with RFR_OPEN, so an empty rx_fifo afterwards is the module's silence, not the SE's. */
    if (gState.sCmdWord == 0u) {
        out.line("[bt] s_cmd not armed (stage 7 never ran)\r\n");
    } else {
        snprintf(line, sizeof(line),
                 "[bt] s_cmd 0x%08x armed_st=0x%08x active=%u ios_arm=0x%08x ios_tx=0x%08x cts=%u "
                 "rx_data=%u\r\n",
                 (unsigned)gState.sCmdWord, (unsigned)gState.sStatusArmed,
                 (gState.sStatusArmed & DAGU_BT_S_GENI_CMD_ACTIVE) != 0u ? 1u : 0u,
                 (unsigned)gState.iosAfterArm, (unsigned)gState.iosAfterTx,
                 (unsigned)daguBtIosCtsAsserted(gState.iosAfterArm),
                 (unsigned)daguBtIosRxDataIn(gState.iosAfterArm));
        out.line(line);
    }

    /* The GENI state behind that exchange. Read this line first when stage 7 or 8 fails:
     *   entry  GENI_STATUS as stage 6 found it -- bit 0 set means a sequencer a previous owner left
     *          running (a TX start would have been dropped, and the command never existed);
     *   st     GENI_STATUS at the end of the run (bit 0 = primary busy, bit 12 = secondary busy);
     *   m_irq  GENI_M_IRQ_STATUS: bit 0 CMD_DONE, bit 3 CMD_FAILURE, bit 4 CMD_CANCEL, bit 30 TX WM;
     *   s_irq  GENI_S_IRQ_STATUS: bit 3 CMD_FAILURE there means the RX read command was refused;
     *   tx_fifo / rx_fifo  FIFO word counts (0x0fff_ffff is the count mask): a TX that "completed"
     *          with words still in tx_fifo never drained, and a non-zero rx_fifo is an answer that
     *          arrived and was not read;
     *   ios    GENI_IOS: bit 0 is RX_DATA_IN (idle-high = 1) and bit 1 is IO2_DATA_IN, i.e. the CTS
     *          pad -- both at 1 means the module is driving its lines and simply did not answer;
     *   pack   TX_PACKING_CFG0/1 as read back (4 x 8 bits is 0x0004380e / 0x000c3e0e);
     *   wm     RX watermark / RFR watermark in FIFO words. */

    /* Phase B has its own state and its own success criteria; it prints before the GENI block
     * because that block returns early on a run that never reached stage 6 (a `bt.phaseb` that
     * stopped at no-firmware) and the Phase B answer must not disappear with it. */
    printPhaseB(out);

    /* Phase C-1 keeps its own numbers for the same reason, and prints only once `bt.irqtest` has
     * actually attached the line -- an untouched boot says nothing about SPI 607. */
    printIrqtest(out, false);

    /* The polled path's own QCA IBS counters (uartIbsAbsorb), printed even when stage 6 never ran:
     * `bt.phaseb`'s 3 s scan reads the FIFO itself and never attaches SPI 607, so a controller that
     * started asking to be woken there shows up on this line and nowhere else. */
    snprintf(line, sizeof(line),
             "[bt] ibs wake=%u sleep=%u ack=%u ack_rx=%u wake_tx=%u asleep=%u (polled path)\r\n",
             (unsigned)gState.ibsWake, (unsigned)gState.ibsSleep, (unsigned)gState.ibsAck,
             (unsigned)gState.ibsAckRx, (unsigned)gState.ibsWakeTx, (unsigned)gState.ibsAsleep);
    out.line(line);

    if (gState.pack0 == 0u) {
        /* Stage 6 never programmed the FIFOs (the run stopped earlier), so there is no GENI state to
         * describe: an all-zero line would read as "the sequencers are idle and the FIFOs are empty"
         * when in fact nothing was ever set up. */
        return;
    }
    snprintf(line, sizeof(line),
             "[bt] geni entry=0x%08x st=0x%08x m_irq=0x%08x s_irq=0x%08x tx_fifo=0x%08x "
             "rx_fifo=0x%08x ios=0x%08x pack=0x%x/0x%x wm=%u/%u\r\n",
             (unsigned)gState.uartStatusEntry, (unsigned)gState.uartStatusAfter,
             (unsigned)gState.mIrq, (unsigned)gState.sIrq, (unsigned)gState.txFifoStatus,
             (unsigned)gState.rxFifoStatus, (unsigned)gState.ios, (unsigned)gState.pack0,
             (unsigned)gState.pack1, (unsigned)gState.rxWatermark,
             (unsigned)gState.rxRfrWatermark);
    out.line(line);
}

VOID printHelp(const BtOut &out)
{
    out.line("[bt] commands: bt.status | bt.probe [noreset|loopback] | bt.phaseb [slow] | "
             "bt.irqtest [slow] | bt.sk [status|start|stop] | bt.trace [all|clear] | bt.help\r\n");
    out.line("[bt] bt.status            the last phase A result: clock, firmware identity, vote, "
             "reset, SW_CTRL and the HCI exchange\r\n");
    out.line("[bt] bt.probe             run phase A now (works with dagu-bt=0); `noreset` skips the "
             "GPIO 21 pulse\r\n");
    out.line("[bt] bt.probe loopback    short TX back into RX inside SE6 and push five pattern bytes "
             "through it; no module, rail or pad needed\r\n");
    out.line("[bt] bt.trace             follow the HCI capture ring from the last cursor\r\n");
    out.line("[bt] bt.trace all         from the oldest retained frame (the ring holds 256)\r\n");
    out.line("[bt] bt.trace clear       empty the ring and reset the cursor\r\n");
    out.line("[bt] bt.phaseb            run phase B now: firmware download, 3.2 Mbit/s switch, "
             "HCI_Reset, version re-read and a 3 s passive BLE scan (never runs at boot)\r\n");
    out.line("[bt] bt.phaseb slow       same download but stay at 115200 -- the stop-loss path when "
             "the rate switch will not take\r\n");
    out.line("[bt] bt.irqtest           attach SE6's GIC SPI 607 (intid 639) as a real interrupt, "
             "send HCI_Read_Local_Version + HCI_Read_BD_ADDR and require both answers to arrive "
             "through the handler (irq_count>0, poll_fallback=0); never runs at boot\r\n");
    out.line("[bt] bt.irqtest slow      same, but put the link back at 115200 first -- the stop-loss "
             "when the 3.2 Mbit/s switch will not take\r\n");
    out.line("[bt] bt.sk                print the Skywalk transport block: state, boot, client, "
             "slot geometry, counters (never powers anything)\r\n");
    out.line("[bt] bt.sk start          power the controller (Phase A + firmware + 3.2 Mbit/s + "
             "SPI 607) and register com.apple.uart.sk.bluetooth + the three kern.qbt_* sysctls\r\n");
    out.line("[bt] bt.sk stop           deregister the ctl, tear the kernel-pipe nexus down and "
             "detach the line (idempotent)\r\n");
    out.line("[bt] phase A is `rom-alive` when EDL_PATCH_VER_REQ (01 00 fc 01 19) on SE6 "
             "(0x998000, GPIO 16-19 qup6, 115200 8N1) returns struct rome_version, and `ok` when "
             "HCI_Reset then "
             "also answers 04 0e 04 01 03 0c 00\r\n");
}

VOID handleTrace(const BtOut &out, const CHAR8 *rest)
{
    static UINT64 cursor; /* 0 = from the oldest retained record */

    while (*rest == ' ' || *rest == '\t') {
        rest++;
    }
    if (rest[0] == 'c' && rest[1] == 'l' && rest[2] == 'e' && rest[3] == 'a') {
        daguBtHciReset(&gTrace);
        cursor = 0u;
        out.line("[bt] trace cleared\r\n");
        return;
    }

    const BOOL all = (rest[0] == 'a' && rest[1] == 'l' && rest[2] == 'l');
    if (all) {
        cursor = 0u;
    } else if (cursor == 0u) {
        cursor = UINT64_MAX; /* first timed call: a snapshot of the newest frames */
    }

    /* The dump is bounded by this buffer, so a follow-up call resumes where the previous one
     * stopped. `bt.trace all` on a full 256-record ring therefore prints in a few chunks; each
     * chunk repeats the head/next header, which is also the cursor a reader needs to resume. The
     * loop is capped so one command can never flood the console reply for minutes. */
    CHAR8 buffer[2048];
    UINTN wrote = daguBtHciDump(&gTrace, buffer, sizeof(buffer), &cursor);
    if (wrote == 0u) {
        out.line("[bt] trace empty\r\n");
        return;
    }
    out.line(buffer);
    for (UINT32 chunk = 0u; chunk < 16u; chunk++) {
        const UINT64 before = cursor;
        wrote = daguBtHciDump(&gTrace, buffer, sizeof(buffer), &cursor);
        if (wrote == 0u || cursor == before) {
            break;
        }
        out.line(buffer);
    }
}

VOID handleProbe(const BtOut &out, const CHAR8 *rest, BOOL alreadyRan)
{
    const UINT32 arg = daguBtProbeArg(rest);

    if (arg == DAGU_BT_PROBE_ARG_LOOPBACK) {
        /* The loopback votes nothing and muxes nothing -- it programs the SE's own UART block and
         * drops the short again -- so it is safe even when the lazy init's boot probe already ran
         * inside this same command. */
        runLoopback();
        printStatus(out);
        return;
    }

    /* An explicit `bt.probe` re-asserts the reset unless told otherwise, because that is the only
     * way the QCA6390 gets a clean slate after a failed run. */
    gState.resetEnabled = (arg != DAGU_BT_PROBE_ARG_NORESET);
    if (alreadyRan) {
        /* The lazy init of THIS command already ran the boot probe; running again would reset the
         * module a second time inside one command. */
        out.line("[bt] probe ran from the lazy init; reporting that run\r\n");
        printStatus(out);
        return;
    }
    runProbe(false);
    printStatus(out);
}

} // namespace

/* ---------------------------------------------------------------------------------------------
 * The runtime trace mouth (DaguBtProbe.h): DaguBtSkywalk.cpp's TX drain and RX pump record into
 * the same ring `bt.trace` reads, so a v84/v85 pairing attempt is visible frame by frame.
 *
 * This is the *only* entry point the transport calls: `gTrace` and `nowNs()` stay in the anonymous
 * namespace above, and the ring stays a .bss aggregate (no constructor, no __mod_init_func). The
 * append lock lives in DaguBtHciTrace.h and covers all three writers (probe, RX pump, TX drain);
 * a frame taller than one slot is recorded truncated, never refused. `frame` is the whole H4
 * frame, indicator first, which is the shape both call sites already hold.
 * ------------------------------------------------------------------------------------------- */
extern "C" VOID dagu_bt_trace_record(BOOL tx, const UINT8 *frame, UINT32 length)
{
    if (frame == nullptr || length == 0u) {
        return; /* nothing on the wire: not a drop, just no record */
    }
    (void)daguBtHciRecordFrame(&gTrace, nowNs(), (tx != false) ? 1u : 0u, frame, length);
}

/* ---------------------------------------------------------------------------------------------
 * Phase C-1's hardware seam (DaguBtSkCore.h §12), implemented where the proven path lives.
 *
 * `dagu_bt_sk_backend_power(TRUE)` is Phase A + Phase B + the SPI 607 attach `bt.irqtest` proved,
 * in that order, and leaves the line attached: the Skywalk half needs a live frame path, not a
 * test that tears itself down. Every failure reports an errno, because `kern.qbt_boot` returns it
 * to `BlueTool` verbatim and "which step failed" is the only actionable part of that answer.
 *
 * Nothing here re-implements a step: runProbe() is Phase A, runPhaseB() is the TLV/NVM download
 * and the 0xFC48 rate switch, and the attach is DaguBtIrqTransport.cpp's own. A second copy of
 * any of them is how a bring-up ends up with two opinions about the same silicon.
 * ------------------------------------------------------------------------------------------- */

/* `kern.qbt_firmware`'s label: the blob the transport is actually running plus the ROM patch
 * version Phase B read back, so two boots differ in one readable field. Hand-rolled formatting:
 * the kernel's snprintf is not worth dragging into a path that only ever writes this string. */
static VOID skFirmwareLabel(CHAR8 *out, UINTN capacity)
{
    if (out == nullptr || capacity == 0u) {
        return;
    }
    UINTN at = 0u;
    const CHAR8 *name = "htbtfw20.tlv";
    for (UINTN i = 0u; name[i] != '\0' && at + 1u < capacity; i++) {
        out[at++] = name[i];
    }
    if (at + 1u >= capacity) {
        out[capacity - 1u] = '\0';
        return;
    }
    out[at++] = '@';
    CHAR8 digits[8];
    UINT32 count = 0u;
    UINT32 value = gState.fwVersion;
    do {
        digits[count++] = "0123456789abcdef"[value & 0xfu];
        value >>= 4;
    } while (value != 0u && count < (UINT32)sizeof(digits));
    while (count > 0u && at + 1u < capacity) {
        out[at++] = digits[--count];
    }
    out[at] = '\0';
}

BOOL dagu_bt_sk_backend_power(BOOL enable, CHAR8 *firmware, UINTN capacity, INT32 *error)
{
    if (error != nullptr) {
        *error = 0;
    }
    if (firmware != nullptr && capacity > 0u) {
        firmware[0] = '\0';
    }
    if (!enable) {
        return true; /* the stop half is dagu_bt_sk_backend_stop() */
    }

    /* Fresh evidence for this attempt: a retry must not inherit the previous run's "reset ok /
     * address written" (or its stderr-style 0) and report it as this run's result. */
    gState.skResetOk = 0u;
    gState.skAddrWritten = 0u;

    /* 1. Phase A. A controller that never answered the ROM probe cannot answer HCI either. The
     *    gate asks whether a pass *succeeded*, not whether one ever ran: `attempted` is set before
     *    the first exchange (DaguBtProbe.cpp:1830) and never cleared, so gating on it turned one
     *    failure into a permanent one -- every later `bt.sk start` skipped the retry entirely and
     *    returned ENODEV from the guard below. Both terminal successes count, exactly as that guard
     *    spells them: OK when HCI_Reset completed, ROM_ALIVE when the QCA answered its own EDL
     *    probe (the honest end of Phase A on this part), so a ROM-alive module is not reset again. */
    if (gState.outcome != DAGU_BT_PROBE_OK && gState.outcome != DAGU_BT_PROBE_ROM_ALIVE) {
        runProbe(false);
    }
    if (gState.outcome != DAGU_BT_PROBE_OK && gState.outcome != DAGU_BT_PROBE_ROM_ALIVE) {
        if (error != nullptr) {
            *error = ENODEV;
        }
        LOG_ERROR(TAG_BLUETOOTH, BT_CORE, "sk: backend phase A outcome=%s\n",
                  daguBtProbeOutcomeName(gState.outcome));
        return false;
    }

    /* 2. Phase B: HCI is only live after the RAM patch, and the download is what proves the
     *    firmware. A build without blobs can never reach 3.2 Mbit/s, so it says so here instead of
     *    attaching a line that will only ever time out. */
    if (dagu_bt_firmware_present == 0u) {
        if (error != nullptr) {
            *error = ENODEV;
        }
        LOG_ERROR(TAG_BLUETOOTH, BT_CORE, "sk: no firmware blob in this build\n");
        return false;
    }
    /* Same rule as Phase A: re-download unless a previous pass succeeded. `phaseBAttempted` is
     *    latched by runPhaseB() before the first byte moves (DaguBtProbe.cpp:2905), so a single
     *    failed attempt made the retry skip the download and return EIO forever. A retry that does
     *    run is safe: runPhaseB() re-runs Phase A first (reset pulse, 115200), which is what puts
     *    the SE back to a known rate after a failure at stage 11/12. */
    if (gState.phaseBOutcome != DAGU_BT_PHASEB_OK) {
        /* runScan = FALSE: the hand-off below is the thing this run exists for, and a 3 s passive
         * LE scan would only delay it and leave advertising reports in front of bluetoothd's first
         * command. `bt.phaseb` still scans (see runPhaseBStages). */
        runPhaseB(DAGU_BT_PHASEB_ARG_FAST, /* runScan */ false);
    }
    if (gState.phaseBOutcome != DAGU_BT_PHASEB_OK) {
        if (error != nullptr) {
            *error = EIO;
        }
        LOG_ERROR(TAG_BLUETOOTH, BT_CORE, "sk: backend phase B outcome=%u\n",
                  (unsigned)gState.phaseBOutcome);
        return false;
    }

    if (!windowMapped(gSe6)) {
        if (error != nullptr) {
            *error = ENXIO;
        }
        LOG_ERROR(TAG_BLUETOOTH, BT_CORE, "sk: SE6 window not mapped\n");
        return false;
    }

    /* 3. The hand-off: leave the controller in the state `bluetoothd` expects to find it in, then
     *    give the line to the IRQ engine. Three steps, in this order, the same order the reference
     *    uses before it arms its runtime worker (J716fWcnProbe.cpp:2192-2206):
     *
     *    a. One HCI_Reset on the polled path, with the 04 0e 04 01 03 0c 00 answer checked. The
     *       download left the controller mid-session (stage 15 resets too, but a run that failed
     *       after it can leave a command pending, and this path also runs after a `bt.probe` that
     *       never reached stage 15). This is the clean slate the handler's H4 parser starts from --
     *       v81's `rx=8/176` with `tx=18/72` is what a parser handed a stale half-frame reads as.
     *    b. The 25 ms settle stage 15 also uses, so the reset has taken effect before the next
     *       command is written.
     *    c. QCA 0xFC14: write the published BD_ADDR into the controller so Read_BD_ADDR (0x1009)
     *       and the DT/IORegistry identity agree. The ROM image carries a Qualcomm default; without
     *       this the stack opens a controller that introduces itself as somebody else. 0xFC14's six
     *       parameter bytes are the display-order array verbatim -- MSB first, the opposite of tag 2
     *       and of 0x1009 (DaguBtPhaseB.h §4a/§4b). Reversing them here is v83's
     *       `[bt] bd_addr=53:5B:02:D3:28:A6` against `mac=a6:28:d3:02:5b:53`.
     *
     *    A refused HCI_Reset is fatal for the hand-off: `kern.qbt_boot` reporting 0 and then a
     *    controller that ignores the daemon's own reset is worse than an errno, because the stack
     *    stops retrying. A refused 0xFC14 is not (the controller still answers HCI; the mismatch is
     *    printed) and neither is an unpublished identity (the DT is the stack's own fallback).
     */
    {
        UINT8 frame[DAGU_BT_HCI_MAX_FRAME];
        UINT32 got = 0u;
        BOOL resetOk = hciCommandSync(DAGU_BT_HCI_OP_RESET, nullptr, 0u, 2000u, frame,
                                     sizeof(frame), &got);
        if (resetOk && !daguBtIsHciResetComplete(frame, got)) {
            resetOk = false;
        }
        if (!resetOk) {
            gState.skResetOk = 0u;
            if (error != nullptr) {
                *error = EIO;
            }
            LOG_ERROR(TAG_BLUETOOTH, BT_CORE,
                      "sk: hand-off HCI_Reset refused (got=%u status=0x%02x); line not attached\n",
                      (unsigned)got, (unsigned)gLastStatus);
            return false;
        }
        gState.skResetOk = 1u;
        IOSleep(25);

        UINT8 mac[DAGU_BT_SK_MAC_BYTES];
        for (UINT32 i = 0u; i < DAGU_BT_SK_MAC_BYTES; i++) {
            mac[i] = 0u;
        }
        const BOOL published = dagu_bt_publish_identity(mac);
        BOOL addrOk = false;
        const UINTN length = published ? daguBtBuildQcaWriteBdAddr(frame, sizeof(frame), mac) : 0u;
        if (length == DAGU_BT_QCA_BD_ADDR_FRAME_LEN) {
            /* hciCommandSync() frames its argument itself, so the parameter block the builder just
             * produced is what goes out -- the tested bytes, not a second construction. */
            addrOk = hciCommandSync(DAGU_BT_HCI_OP_QCA_WRITE_BD_ADDR,
                                    frame + DAGU_BT_HCI_CMD_HDR_LEN,
                                    (UINT8)(length - (UINTN)DAGU_BT_HCI_CMD_HDR_LEN), 500u,
                                    nullptr, 0u, &got);
        }
        gState.skAddrWritten = addrOk ? 1u : 0u;
        if (!addrOk) {
            /* Not fatal: a controller that refuses the vendor write still answers HCI, and the
             * mismatch is visible in `bt.status` (addr_written=0) and in the log line below. */
            LOG_WARN(TAG_BLUETOOTH, BT_CORE,
                     "sk: BD_ADDR write (0xFC14) refused%s status=0x%02x; Read_BD_ADDR keeps the "
                     "controller default\n",
                     published ? "" : " (identity not published)", (unsigned)gLastStatus);
        } else {
            LOG_INFO(TAG_BLUETOOTH, BT_CORE,
                     "sk: bd_addr written %02x:%02x:%02x:%02x:%02x:%02x\n", (unsigned)mac[0],
                     (unsigned)mac[1], (unsigned)mac[2], (unsigned)mac[3], (unsigned)mac[4],
                     (unsigned)mac[5]);
        }
        /* Read it back into the status block: the next `bt.status` shows what the controller
         * actually holds, which is the only way to tell a refused write from a wrong byte order. */
        (void)readBdAddr(gState.bdAddr, &gState.bdAddrStatus);

        /* Polled reader off, FIFO empty, before the handler owns the line: a byte left here would
         * frame the handler's very first reassembly. */
        uartFinishRx();
        uartDrainRx();
    }

    /* 4. The real interrupt, exactly as `bt.irqtest` attaches it -- minus the teardown. */
    DaguBtIrqPort port;
    port.se6 = gSe6.va;
    port.baud = (gState.baudBpsActual != 0u) ? gState.baudBpsActual : DAGU_BT_RATE_115200;
    port.send = irqPortSend;

    dagu_bt_irq_reset();
    uartDrainRx();

    DaguBtIrqAttachInfo info;
    info.status = 0xffffffffu;
    info.readback = 0u;
    info.routerLo = 0xffffffffu;
    info.routerHi = 0xffffffffu;
    info.rxWatermark = 0u;
    if (!dagu_bt_irq_attach(port, &info)) {
        gState.irqAttachStatus = info.status;
        gState.irqAttachReadback = info.readback;
        gState.irqAttachRouterLo = info.routerLo;
        gState.irqAttachRouterHi = info.routerHi;
        gState.irqRxWatermark = info.rxWatermark;
        if (error != nullptr) {
            *error = ENXIO;
        }
        LOG_ERROR(TAG_BLUETOOTH, BT_CORE, "sk: SPI 607 attach refused status=%u\n",
                  (unsigned)info.status);
        return false;
    }
    gState.irqAttachStatus = info.status;
    gState.irqAttachReadback = info.readback;
    gState.irqAttachRouterLo = info.routerLo;
    gState.irqAttachRouterHi = info.routerHi;
    gState.irqRxWatermark = info.rxWatermark;

    if (!dagu_bt_irq_arm_rx()) {
        /* A line that cannot arm a read can only report transmit completion: tear it down rather
         * than hand `bluetoothd` a mouth nothing will ever come out of. */
        dagu_bt_irq_stop_rx();
        dagu_bt_irq_detach();
        uartFinishRx();
        if (error != nullptr) {
            *error = EIO;
        }
        LOG_ERROR(TAG_BLUETOOTH, BT_CORE, "sk: RX sequencer not armed; line detached\n");
        return false;
    }

    skFirmwareLabel(firmware, capacity);
    LOG_INFO(TAG_BLUETOOTH, BT_CORE, "sk: backend up spi=607 intid=%u baud=%u fw=%s\n",
             (unsigned)DAGU_BT_SE6_INTID, (unsigned)port.baud,
             (firmware != nullptr) ? firmware : "");
    return true;
}

VOID dagu_bt_sk_backend_stop(VOID)
{
    if (!dagu_bt_irq_attached()) {
        return; /* idempotent: every failed start and every stop calls it unconditionally */
    }
    dagu_bt_irq_stop_rx();
    dagu_bt_irq_detach();
    uartFinishRx();
    LOG_INFO(TAG_BLUETOOTH, BT_CORE, "sk: backend line detached\n");
}

/* ---------------------------------------------------------------------------------------------
 * The identity userland looks up before it will show a controller (DaguBtSkCore.h §9.1).
 *
 * v78's reading -- `bt.sk state=running`, no Bluetooth entry in Settings, `ctl_connects=0` -- is
 * this function's absence: `bluetoothd` was up and the transport was up, but nothing had ever
 * published what the stack enumerates. `bluetoothd` does not invent a controller; it reads
 * `/chosen`'s `mac-address-bluetooth0`, the `local-mac-address` on the DT node, and an `IOService`
 * named "bluetooth" under the platform service carrying its `device_type`/`transport-*`
 * properties. The reference publishes exactly those three in `publishBtAddress()`
 * (`refs/other/SM8150_UniXNU-j716f-Denis0x00/package/wireless/J716fWcnProbe.cpp:2099-2152`), and
 * this is the same sequence against this board's own chip id.
 *
 * Called from `dagu_bt_sk_init()` before the power sequence -- i.e. before `launchd` ever spawns
 * `bluetoothd` -- and again, idempotently, from `dagu_bt_sk_start()` for the console path. The
 * address is derived (DaguBtSkCore.h §9.1), so the second call cannot produce a second value and
 * the service is only ever created once.
 * ------------------------------------------------------------------------------------------- */
namespace {
/* Write-once per boot, then read-only. `done` is what "idempotent" means here: a call that got
 * nothing out (no `/chosen`, no platform service) leaves it FALSE so the next `bt.sk start` tries
 * again, while a call that published anything must never repeat -- the `IOService` it registered
 * owns its own lifetime, and a second `new IOService` would be a second `bluetooth` in the tree.
 * POD with no initialiser: this archive is force-loaded and may add no static constructor.
 */
struct BtIdentityState {
    BOOL  done;
    UINT8 mac[DAGU_BT_SK_MAC_BYTES];
};
BtIdentityState gIdentity;
} // namespace

BOOL dagu_bt_publish_identity(UINT8 outMac[6])
{
    if (gIdentity.done) {
        /* Every later call is this branch: the cache is the whole point of "idempotent". */
        if (outMac != nullptr) {
            for (UINT32 i = 0u; i < DAGU_BT_SK_MAC_BYTES; i++) {
                outMac[i] = gIdentity.mac[i];
            }
        }
        return true;
    }

    /* 1. Derive. The seed is the platform's own chip id -- the same property the reference reads
     *    (`:2107`) and the same one DaguKeyStoreProbe.cpp keys its software wrapping with, so the
     *    address cannot move when a firmware blob or a DT label changes. */
    IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
    const UINT8 *seed = nullptr;
    UINT32 seedLen = 0u;
    if (chosen != nullptr) {
        OSData *chipId = OSDynamicCast(OSData, chosen->getProperty(DAGU_BT_SK_CHIP_ID_PROPERTY));
        if (chipId != nullptr) {
            const UINTN length = (UINTN)chipId->getLength();
            /* >= 4 because a shorter "chip id" is a DT bug, not an identity. The UINT32 cast is
             * safe precisely because a chip id is a handful of bytes, and daguBtDeriveLocalMac()
             * takes the length it is given. */
            if (length >= 4u) {
                seed = (const UINT8 *)chipId->getBytesNoCopy();
                seedLen = (UINT32)length;
            }
        }
    }
    UINT8 mac[DAGU_BT_SK_MAC_BYTES];
    daguBtDeriveLocalMac(seed, seedLen, mac);

    /* 2. The two DT properties. `dt=` counts them, so dt=0 says "no DT at all", dt=1 says "one of
     *    the two is missing" (the `/arm-io/bluetooth` node is board-dependent) and dt=2 is the
     *    full publication -- the number a boot log is compared against. */
    UINT32 dt = 0u;
    if (chosen != nullptr &&
        chosen->setProperty(DAGU_BT_SK_CHOSEN_MAC, mac, DAGU_BT_SK_MAC_BYTES)) {
        dt++;
    }
    IORegistryEntry *node = IORegistryEntry::fromPath(DAGU_BT_SK_DT_NODE, gIODTPlane);
    if (node != nullptr && node->setProperty(DAGU_BT_SK_DT_NODE_MAC, mac, DAGU_BT_SK_MAC_BYTES)) {
        dt++;
    }

    /* 3. The service. `registerService()` only after a successful attach: a service that is
     *    published but not parented is not enumerable, and the settings UI walks the tree, not the
     *    object. `transport-speed` is the line rate the transport actually runs (§2) rather than a
     *    second literal that can drift from it. */
    BOOL svc = false;
    /* `IOService::getPlatform()` is declared as returning `IOPlatformExpert *` (IOService.h:1293).
     * IOService.h only forward-declares that class, so the implicit upcast to `IOService *` does not
     * compile unless <IOKit/IOPlatformExpert.h> is pulled in -- and pulling it in would need a host
     * stub for the same header. The cast is exact rather than convenient: IOPlatformExpert derives
     * from IOService as its only base (IOPlatformExpert.h:218), so the pointer value does not move;
     * the host stub returns IOService* already and the cast is the identity there. */
    IOService *platform = (IOService *)IOService::getPlatform();
    if (platform != nullptr) {
        IOService *radio = new IOService;
        if (radio != nullptr) {
            if (radio->init()) {
                UINT32 encoding = DAGU_BT_SK_TRANSPORT_ENCODING;
                UINT32 speed = DAGU_BT_SK_BAUD_DEFAULT;
                (void)radio->setName(DAGU_BT_SK_SERVICE_NAME);
                (void)radio->setProperty("device_type", DAGU_BT_SK_DEVICE_TYPE);
                (void)radio->setProperty("transport-encoding", &encoding, sizeof(encoding));
                (void)radio->setProperty("transport-speed", &speed, sizeof(speed));
                (void)radio->setProperty(DAGU_BT_SK_DT_NODE_MAC, mac, DAGU_BT_SK_MAC_BYTES);
                if (radio->attach(platform)) {
                    radio->registerService();
                    svc = true;
                } else {
                    radio->release(); /* attach refused: nothing of it is in the tree */
                }
            } else {
                radio->release();
            }
        }
    }

    if (node != nullptr) {
        node->release();
    }
    if (chosen != nullptr) {
        chosen->release();
    }

    for (UINT32 i = 0u; i < DAGU_BT_SK_MAC_BYTES; i++) {
        gIdentity.mac[i] = mac[i];
    }
    /* Anything published is final. Nothing published is not: that is an early-boot or
     * memory-exhaustion reading, and the next `bt.sk start` is the retry. */
    gIdentity.done = ((dt != 0u) || svc) ? true : false;

    LOG_INFO(TAG_BLUETOOTH, BT_CORE,
             "[bt] identity published mac=%02x:%02x:%02x:%02x:%02x:%02x dt=%u svc=%u\n",
             (unsigned)mac[0], (unsigned)mac[1], (unsigned)mac[2], (unsigned)mac[3],
             (unsigned)mac[4], (unsigned)mac[5], (unsigned)dt, (unsigned)(svc ? 1u : 0u));

    if (outMac != nullptr) {
        for (UINT32 i = 0u; i < DAGU_BT_SK_MAC_BYTES; i++) {
            outMac[i] = mac[i];
        }
    }
    return gIdentity.done;
}

/* ---------------------------------------------------------------------------------------------
 * Exports.
 * ------------------------------------------------------------------------------------------- */

extern "C" VOID dagu_bt_probe_init(VOID)
{
    if (__atomic_exchange_n(&gInitClaim, 1u, __ATOMIC_ACQ_REL) != 0u) {
        return; /* already claimed: the argument was parsed and the probe ran (or did not) */
    }

    /* Open this module's own I/W/E bits for TAG_BLUETOOTH::BT_CORE without disturbing a sibling
     * sub-module, then let dagu-log-bt-{v,d,i,w,e} override per level. */
    {
        constexpr UINT64 kOwn = DEBUGUTIL_SUB_BIT(BT_CORE);
        constexpr UINT32 kLevels = MASK_I | MASK_W | MASK_E;
        for (UINT32 lvl = LVL_V; lvl < LVL_COUNT; lvl++) {
            if ((kLevels & (1u << lvl)) == 0u) {
                continue;
            }
            const LevelIdx level = static_cast<LevelIdx>(lvl);
            DebugUtil::SetMask(TAG_BLUETOOTH, level, DebugUtil::GetMask(TAG_BLUETOOTH, level) | kOwn);
        }
        DebugUtil::ApplyBootArgs(TAG_BLUETOOTH, MASK_ALL);
    }

    /* `dagu-bt`: absent, unparsed or out of range means 0, which is the board default and the
     * reason this archive can be linked into every build without touching a pin. */
    UINT32 mode = 0u;
    if (!PE_parse_boot_argn(DAGU_BT_BOOTARG, &mode, sizeof(mode)) || mode > 1u) {
        mode = 0u;
    }
    gState.mode = mode;

    /* `dagu-bt-reset`: default on, and only meaningful together with mode 1. */
    UINT32 reset = 1u;
    if (!PE_parse_boot_argn(DAGU_BT_RESET_BOOTARG, &reset, sizeof(reset))) {
        reset = 1u;
    }
    gState.resetEnabled = (reset != 0u);

    LOG_INFO(TAG_BLUETOOTH, BT_CORE, "init: %s=%u reset=%u\n", DAGU_BT_BOOTARG, (unsigned)mode,
             (unsigned)(gState.resetEnabled ? 1u : 0u));

    if (mode == 1u) {
        runProbe(true);
    }

    /* `dagu-bt-sk` is its own argument (DaguBtSkCore.h §1): with it off this is a no-op, so a
     * build that links the archive still behaves exactly like Phase B's on-demand `bt.phaseb`. */
    (void)dagu_bt_sk_init();
}

extern "C" BOOL dagu_bt_handle_command(const CHAR8 *cmd, VOID (*emit)(VOID *, const CHAR8 *),
                                       VOID *ctx)
{
    if (cmd == nullptr || emit == nullptr) {
        return false;
    }

    /* Which line is ours, and which verb it names, is DaguBtCore.h's job (daguBtParseCommandLine).
     * It used to be inline here with `cursor[4] == 'p'` on a cursor pointing at the 'b' of "bt.",
     * so every verb was read one character to the right and all four answered `unknown bt
     * command`. NONE means "not a bt.* line": the console keeps it. */
    const DaguBtCommandLine line = daguBtParseCommandLine(cmd);
    if (line.command == DAGU_BT_COMMAND_NONE) {
        return false;
    }

    /* The archive can be reached from the console before the boot call site got there (a build
     * whose board glue does not call the init yet, for instance). Initialising lazily keeps
     * `bt.*` answerable either way; the init itself is idempotent. */
    const BOOL hadRun = gState.attempted;
    if (__atomic_load_n(&gInitClaim, __ATOMIC_ACQUIRE) == 0u) {
        dagu_bt_probe_init();
    }
    const BOOL initProbed = (!hadRun && gState.attempted && gState.bootRun) ? true : false;

    BtOut out = {emit, ctx};

    switch (line.command) {
    case DAGU_BT_COMMAND_STATUS:
        printStatus(out);
        return true;
    case DAGU_BT_COMMAND_PROBE:
        handleProbe(out, line.rest, initProbed);
        return true;
    case DAGU_BT_COMMAND_PHASEB:
        /* Manual by design: phase B replaces the controller's RAM image, so it is never on the
         * boot path. `slow` is the documented stop-loss when the rate switch does not take. */
        runPhaseB(daguBtPhaseBArg(line.rest), /* runScan */ true);
        printStatus(out);
        return true;
    case DAGU_BT_COMMAND_IRQTEST:
        /* Manual for the same reason, and one more: attaching a level-triggered line and leaving
         * the console is not something a boot may do. `slow` keeps 115200. */
        handleIrqtest(out, line.rest);
        return true;
    case DAGU_BT_COMMAND_SK:
        /* Manual like `bt.irqtest`: with `dagu-bt-sk=0` -- the board default -- nothing on the
         * boot path touches the transport, so this verb is the only way in. */
        handleSk(out, line.rest);
        return true;
    case DAGU_BT_COMMAND_TRACE:
        handleTrace(out, line.rest);
        return true;
    case DAGU_BT_COMMAND_HELP:
        printHelp(out);
        return true;
    case DAGU_BT_COMMAND_UNKNOWN:
    default:
        break;
    }

    out.line("[bt] unknown bt command; try bt.help\r\n");
    return true;
}

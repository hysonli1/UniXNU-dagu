// SPDX-License-Identifier: BSD-2-Clause-Patent
// dagu QCA6390 Wi-Fi stack: the runtime that hands a *link-up, SMMU-ready* chip to the Linux
// ath11k/mac80211/cfg80211 library (libDaguAth11kWifi.a) and then publishes en0.
//
// One sentence is the whole design:
//
//   the board brings the chip to PCIe L0 with a private stage-1 context and a 64 MiB DMA window,
//   and from that point on every register write, MHI ring, BHI image and QMI message belongs to
//   ath11k -- which loads its own firmware.
//
// That last clause is the load-bearing one and it decides the startup sequence, so it is stated
// where the code can check it (daguWifiStackC1Conflict() below): a boot that already ran Phase C-1
// has AMSS in mission mode and a boot that ran C-2 has a WLFW QRTR client, and ath11k can do
// neither *again* -- its BHI has nothing to load and its WLFW handshake would collide with the QMI
// client that is already talking. The two paths are therefore mutually exclusive per boot, and the
// stack refuses rather than producing a half-configured chip.
//
// What this header owns is the decision half: the stage/error vocabulary, the boot arguments, the
// DMA budget rule, the console command grammar, the record and its one-line formatter. The register
// access, the thread, the mappings and the kern_ctl channel are DaguWifiStack.cpp.
//
// Interfaces it codes against (authoritative copies live in the build tree, written by the ath11k
// build script -- `build/dagu-wifi/include/nw_abi.h` and friends):
//   nw_wifi_start/platform/step/stop/...    the athlete stack's whole surface
//   nw_wifi_control_*                       org.unixnu.wifi.control (wpa_supplicant's channel)
//   nw_wifi_events                          scan/connect/link/rx callbacks, called from the worker
#ifndef DAGU_WIFI_STACK_H
#define DAGU_WIFI_STACK_H

#include "types.h"

#include "DaguWifiPhaseB.h"

// ---------------------------------------------------------------------------------------------
// Boot arguments. Three words, deliberately separate from `dagu-wifi` (which is Phase A's *hardware*
// switch): a boot can power the link (dagu-wifi=1) without starting a network stack, and that is the
// shape every bring-up boot until now used.
//
//   dagu-wifi-auto=1   start the stack in a background thread at boot (default: off -- `wifi.stack
//                      start` is a console decision, because the first boot that enables this is a
//                      boot nobody can type into if it hangs)
//   dagu-wifi-poll=1   never arm the MSI, drive MHI by polling. The escape hatch for a machine whose
//                      SPI is not ours to take; slower, and the only way to tell an interrupt bug
//                      from a firmware one.
//   log-wifi=1         ath11k's own debug mask on (the library reads it through nw_board.diagnostics)
#define DAGU_WIFI_STACK_BOOTARG_AUTO   "dagu-wifi-auto"
#define DAGU_WIFI_STACK_BOOTARG_POLL   "dagu-wifi-poll"
#define DAGU_WIFI_STACK_BOOTARG_LOG    "log-wifi"

// The PCIe0 DW integrated MSI controller (DBI+0x820..0x830) routes Bank 0 (vectors 0..31) to
// SM8250 pcie@1c00000 `msi0` = GIC SPI 141 (0x8D), i.e. INTID 32 + 141 = 173 (fdt.dts:10809 has
// int_global_int=0x8C, followed by the 8 DW MSI SPIs 0x8D..0x94, then int_a..int_d=0x95..0x98).
// Note: fdt.dts `pcie0_msi` (0x300..0x31F) is for GICv3 GICD_SETSPI_NSR @ 0x17A10040, NOT DBI MSI!
#define DAGU_WIFI_STACK_MSI_DT_BASE    ((UINT32)141u)
#define DAGU_WIFI_STACK_MSI_INTID_BASE (DAGU_WIFI_STACK_MSI_DT_BASE + 32u)
// Phase B programs Message Control with MME = 2, i.e. four vectors (MHI needs 0..2), and the sink is
// one 4 KiB page addressed by the Message Data, so the vector index is the bit in DBI MSI_STATUS
// (0x830) that the interrupt handler drains.
#define DAGU_WIFI_STACK_MSI_VECTORS    ((UINT32)4u)

// Where the library's own software IRQ router lives (nw_wifi_irq_pending() maps a pending MSI bit to
// the vector it was registered under). 1000 keeps our numbers clear of the GIC's and is what the
// reference board passes.
#define DAGU_WIFI_STACK_IRQ_BASE       ((UINT32)1000u)

// BAR0's mapped window. The endpoint's BAR is 16 MiB; the reference maps 2 MiB and the MHI/BHI
// register block lives in the first 2 KiB, so 2 MiB is the whole of what any code path reads while
// staying inside one IODeviceMemory range.
#define DAGU_WIFI_STACK_BAR_BYTES      ((UINT32)0x00200000u)

// ---------------------------------------------------------------------------------------------
// DMA budget. ath11k asks for three kinds of memory and the sums are what decides whether the Phase B
// arena can host the whole driver:
//
//   Q6 firmware DDR      ~7 MiB   (QMI REQUEST_MEM_IND: the firmware's own heap)
//   DP RX/TX rings       ~10 MiB  (QCA6390: 4 RX rings of 2 KiB entries + 2 TX rings + the per-peer
//                                  TID rings; the reference's "-26 arena full" line appears below
//                                  ~20 MiB of live allocations)
//   MHI + HTC + scan     ~2 MiB   (event/command rings, the 32-dword command array, beacon buffers)
//
// The reference board hands ath11k a 64 MiB arena and never comes close to it. 32 MiB is Phase B's
// own v2 floor (DAGU_WIFI_ARENA_V2_MIN_BYTES), i.e. the smallest arena a successful `wifi.phaseb b2`
// can hand over, so the rule below is "the smallest arena Phase B promises is enough" rather than a
// second number that could drift away from it.
#define DAGU_WIFI_STACK_DMA_MIN_BYTES  DAGU_WIFI_ARENA_V2_MIN_BYTES

// ---------------------------------------------------------------------------------------------
// The stack's own stage ladder. A failure line names the stage it stopped in, so "did the chip come
// up" and "did the network come up" are never read off the same number.
#define DAGU_WIFI_STACK_STAGE_OFF      0u   // never started
#define DAGU_WIFI_STACK_STAGE_INIT     1u   // boot args, MAC, mappings, DMA heap
#define DAGU_WIFI_STACK_STAGE_GATE     2u   // Phase A/B records inspected; nothing handed over yet
#define DAGU_WIFI_STACK_STAGE_CHIP     3u   // nw_wifi_start() in flight (MHI/BHI/AMSS/QMI)
#define DAGU_WIFI_STACK_STAGE_RADIO    4u   // the library reported WMI ready (scan/join possible)
#define DAGU_WIFI_STACK_STAGE_NET      5u   // en0 published (DaguWifiNet)
#define DAGU_WIFI_STACK_STAGE_DONE     6u

#define DAGU_WIFI_STACK_ERR_NONE        (0)
#define DAGU_WIFI_STACK_ERR_ARG         (-40)  // null argument, or a HAL that cannot be driven
#define DAGU_WIFI_STACK_ERR_MAP         (-41)  // DBI/config/BAR0 could not be mapped
#define DAGU_WIFI_STACK_ERR_GATE        (-42)  // Phase A/B did not end where this needs them
#define DAGU_WIFI_STACK_ERR_ARENA       (-43)  // the Phase B arena is not the v2 shape/size
#define DAGU_WIFI_STACK_ERR_C1_DONE     (-44)  // Phase C-1/C-2 already ran: AMSS/QMI is live
#define DAGU_WIFI_STACK_ERR_ABI         (-45)  // libDaguAth11kWifi.a is not linked into this kernel
#define DAGU_WIFI_STACK_ERR_NO_FW       (-46)  // the four firmware images are not compiled in
#define DAGU_WIFI_STACK_ERR_START       (-47)  // nw_wifi_start() refused
#define DAGU_WIFI_STACK_ERR_THREAD      (-48)  // kernel_thread_start() refused
#define DAGU_WIFI_STACK_ERR_CTL         (-49)  // org.unixnu.wifi.control could not be registered
#define DAGU_WIFI_STACK_ERR_BUSY        (-50)  // already running

// ---------------------------------------------------------------------------------------------
// Why the stack refuses to start on a boot that already ran the handover phases.
//
// `wifi.phasec` leaves AMSS in mission mode (ee == 2) and `wifi.phasec2` leaves a WLFW QMI client on
// MHI channels 20/21. ath11k then (a) writes its own BHI image -- which the running AMSS owns, and
// the chip answers with a BHI error rather than accepting it -- and (b) registers itself on QRTR
// service 0x45, which C-2's client is already using. Both are *silent* in the sense that the chip
// keeps answering config space; the failure only shows as "no WMI_READY". So the sequence is
// checked before any register is touched, and the operator gets told which command to reboot
// without.
//
// This is also the answer to "which phases does the stack run": Phase A and Phase B, and nothing
// after. Everything from BAR0's MHI registers up belongs to the library.
static inline BOOL daguWifiStackC1Conflict(BOOL phaseC1Done, BOOL phaseC2Done)
{
    // The caller translates its records into these two flags, so this header needs neither phase's
    // record type -- and the rule stays a single testable sentence.
    return phaseC1Done || phaseC2Done;
}

// ---------------------------------------------------------------------------------------------
// The gate: what a successful Phase A + Phase B must have established before ath11k is loaded.
//
// Phase A: stage DONE, no error, link up at L0, endpoint 0x110117CB. Phase B: stage DONE, no error,
// the *translating* level (SCTLR.M=1, mode B-2) -- a pass-through bank would give the library a
// device-visible address equal to the physical one, which is exactly the 36-bit-IOVA failure that
// `v72` measured; the arena at least the v2 floor, because a smaller one cannot host the Q6 DDR; and
// the device-visible base non-zero, because every address the library hands the chip comes from it.
static inline INT32 daguWifiStackGateError(const DaguWifiPhaseAResult *phaseA,
                                           const DaguWifiPhaseBResult *phaseB)
{
    if ((phaseA == nullptr) || (phaseB == nullptr)) {
        return DAGU_WIFI_STACK_ERR_ARG;
    }
    if ((phaseA->stage != DAGU_WIFI_STAGE_DONE) || (phaseA->error != DAGU_WIFI_ERR_NONE) ||
        !phaseA->linkUp || !phaseA->epFound) {
        return DAGU_WIFI_STACK_ERR_GATE;
    }
    if ((phaseB->stage != DAGU_WIFI_B_STAGE_DONE) || (phaseB->error != DAGU_WIFI_B_ERR_NONE) ||
        (phaseB->mode != DAGU_WIFI_PHASEB_MODE_IDENTITY) || (phaseB->dmaBase == 0u)) {
        return DAGU_WIFI_STACK_ERR_GATE;
    }
    if ((phaseB->arenaSegs == 0u) || (phaseB->arenaBytes < DAGU_WIFI_STACK_DMA_MIN_BYTES)) {
        return DAGU_WIFI_STACK_ERR_ARENA;
    }
    return DAGU_WIFI_STACK_ERR_NONE;
}

static inline BOOL daguWifiStackDmaFits(UINT32 arenaBytes)
{
    return arenaBytes >= DAGU_WIFI_STACK_DMA_MIN_BYTES;
}

// ---------------------------------------------------------------------------------------------
// Console grammar. `wifi.stack` is the whole lifecycle (a bare call reports, never starts, because a
// console command that changes state on a typo is a console command that cannot be used while
// debugging); `wifi.net` reports en0 and `wifi.scan` runs one scan and prints what it found.
#define DAGU_WIFI_STACK_CMD_ARG_REPORT  0
#define DAGU_WIFI_STACK_CMD_ARG_START   1
#define DAGU_WIFI_STACK_CMD_ARG_STOP    2
#define DAGU_WIFI_STACK_CMD_ARG_BAD     (-1)

static inline const CHAR8 *daguWifiStackSkipSpaces(const CHAR8 *p)
{
    while ((p != nullptr) && ((*p == ' ') || (*p == '\t'))) {
        p++;
    }
    return p;
}

static inline BOOL daguWifiStackTokenIs(const CHAR8 *at, UINTN len, const CHAR8 *want)
{
    UINTN i = 0u;
    if ((at == nullptr) || (want == nullptr)) {
        return false;
    }
    while (want[i] != '\0') {
        if ((i >= len) || (at[i] != want[i])) {
            return false;
        }
        i++;
    }
    return (len == i);
}

// The argument of `wifi.stack ...`: REPORT for a bare call or trailing blanks, START/STOP for the two
// verbs, BAD for anything else. Both verbs are compared as whole tokens so `startx` and `stopnow`
// are usage errors rather than silent no-ops.
static inline INT32 daguWifiStackCommandArg(const CHAR8 *cmd)
{
    // Skip the command token itself (the classifier has already established it is "wifi.stack").
    const CHAR8 *p = daguWifiStackSkipSpaces(cmd);
    if (p == nullptr) {
        return DAGU_WIFI_STACK_CMD_ARG_BAD;
    }
    while ((*p != '\0') && (*p != ' ') && (*p != '\t') && (*p != '\r') && (*p != '\n')) {
        p++;
    }
    p = daguWifiStackSkipSpaces(p);
    const CHAR8 *end = p;
    while ((*end != '\0') && (*end != ' ') && (*end != '\t') && (*end != '\r') && (*end != '\n')) {
        end++;
    }
    const UINTN len = (UINTN)(end - p);
    if (len == 0u) {
        return DAGU_WIFI_STACK_CMD_ARG_REPORT;
    }
    if (daguWifiStackTokenIs(p, len, "start")) {
        return DAGU_WIFI_STACK_CMD_ARG_START;
    }
    if (daguWifiStackTokenIs(p, len, "stop")) {
        return DAGU_WIFI_STACK_CMD_ARG_STOP;
    }
    return DAGU_WIFI_STACK_CMD_ARG_BAD;
}

// The first token after `wifi.scan` (a purpose-built helper so `wifi.scan ssid "x"` cannot be
// mistaken for a network name this phase does not implement yet): empty means "every network".
static inline BOOL daguWifiStackScanHasArgument(const CHAR8 *cmd)
{
    const CHAR8 *p = daguWifiStackSkipSpaces(cmd);
    if (p == nullptr) {
        return false;
    }
    while ((*p != '\0') && (*p != ' ') && (*p != '\t') && (*p != '\r') && (*p != '\n')) {
        p++;
    }
    p = daguWifiStackSkipSpaces(p);
    return (*p != '\0') && (*p != '\r') && (*p != '\n');
}

// ---------------------------------------------------------------------------------------------
// Boot-argument interpretation as one pure function: each word is "present and equal to 1" or off,
// the same rule Phase A applies to `dagu-wifi` (a typo can never arm a rail).
typedef struct DaguWifiStackBootArgs {
    BOOL autoStart;
    BOOL pollOnly;
    BOOL verbose;
} DaguWifiStackBootArgs;

static inline DaguWifiStackBootArgs daguWifiStackBootArgsFrom(UINT32 autoWord, UINT32 pollWord,
                                                              UINT32 logWord)
{
    DaguWifiStackBootArgs args;
    args.autoStart = (autoWord == 1u);
    args.pollOnly = (pollWord == 1u);
    args.verbose = (logWord == 1u);
    return args;
}

// ---------------------------------------------------------------------------------------------
// The record. Plain .bss PODs in the .cpp (no constructor): every field is set by hand.
typedef struct DaguWifiStackRecord {
    UINT32 stage;        // DAGU_WIFI_STACK_STAGE_*
    INT32  error;        // DAGU_WIFI_STACK_ERR_*
    UINT32 started;      // a worker owns the library (0/1)
    UINT32 stopping;     // stop requested (0/1)
    UINT32 abiLinked;    // nw_wifi_start() resolved: libDaguAth11kWifi.a is in this kernel
    UINT32 autoStart;    // boot args that were in force
    UINT32 pollOnly;
    UINT32 verbose;

    // What the library reports about itself (nw_wifi_stats + nw_wifi_status when it is linked).
    UINT32 nwStage;
    INT32  nwLastError;
    UINT32 nwScans;
    UINT32 nwBss;
    UINT32 nwFrames;
    UINT32 nwBeacons;
    UINT32 staState;
    UINT8  mac[6];

    // What this runtime did around it.
    UINT32 msiAttached;
    UINT32 msiMode;       // DAGU_WIFI_MSI_MODE_* as Phase B left it
    UINT32 msiVectors;
    UINT32 irqCount;
    UINT32 irqBits;       // the OR of every MSI status word seen
    UINT32 dmaUsed;
    UINT32 dmaPeak;
    UINT32 dmaBlocks;
    UINT32 dmaFailures;
    UINT32 ctlRegistered;
    UINT32 ctlConnects;
    UINT32 dtChosenMac;
    UINT32 dtWlanMac;
    UINT32 netRegistered;
    UINT32 barBytes;
    UINT32 epCommand;     // the endpoint's config 0x04 as this runtime left it (MEM_SPACE|BUS_MASTER)
    UINT64 barBase;
    UINT64 dmaBase;       // Phase B's device-visible window base (IOVA)
    UINT32 arenaBytes;
    UINT32 startupMs;
} DaguWifiStackRecord;

static inline VOID daguWifiStackRecordReset(DaguWifiStackRecord *r)
{
    if (r == nullptr) {
        return;
    }
    UINT8 *at = (UINT8 *)r;
    for (UINTN i = 0u; i < sizeof(DaguWifiStackRecord); i++) {
        at[i] = 0u;
    }
    r->stage = DAGU_WIFI_STACK_STAGE_OFF;
    r->error = DAGU_WIFI_STACK_ERR_NONE;
}

static inline const CHAR8 *daguWifiStackStageName(UINT32 stage)
{
    switch (stage) {
    case DAGU_WIFI_STACK_STAGE_OFF:   return "off";
    case DAGU_WIFI_STACK_STAGE_INIT:  return "init";
    case DAGU_WIFI_STACK_STAGE_GATE:  return "gate";
    case DAGU_WIFI_STACK_STAGE_CHIP:  return "chip";
    case DAGU_WIFI_STACK_STAGE_RADIO: return "radio";
    case DAGU_WIFI_STACK_STAGE_NET:   return "net";
    case DAGU_WIFI_STACK_STAGE_DONE:  return "done";
    default:                          return "?";
    }
}

static inline const CHAR8 *daguWifiStackErrorName(INT32 error)
{
    switch (error) {
    case DAGU_WIFI_STACK_ERR_NONE:    return "none";
    case DAGU_WIFI_STACK_ERR_ARG:     return "arg";
    case DAGU_WIFI_STACK_ERR_MAP:     return "map";
    case DAGU_WIFI_STACK_ERR_GATE:    return "gate";
    case DAGU_WIFI_STACK_ERR_ARENA:   return "arena";
    case DAGU_WIFI_STACK_ERR_C1_DONE: return "c1-done";
    case DAGU_WIFI_STACK_ERR_ABI:     return "no-abi";
    case DAGU_WIFI_STACK_ERR_NO_FW:   return "no-fw";
    case DAGU_WIFI_STACK_ERR_START:   return "start";
    case DAGU_WIFI_STACK_ERR_THREAD:  return "thread";
    case DAGU_WIFI_STACK_ERR_CTL:     return "ctl";
    case DAGU_WIFI_STACK_ERR_BUSY:    return "busy";
    default:                          return "?";
    }
}

// `[wifi.stack] stage=chip err=none ...` -- one line, every field an operator needed by name in the
// bring-up logs: which stage, which error, whether the library is even in this kernel, what its own
// stage is, how the interrupt landed, how much of the arena is in use, and the MAC Settings shows.
// Built from DaguWifiCore.h's primitives (the kernel TU has no snprintf, and the host test wants
// byte-exact output).
#define DAGU_WIFI_STACK_LINE_MAX 384u

static inline VOID daguWifiFormatStack(const DaguWifiStackRecord *r, CHAR8 *out, UINTN cap)
{
    DaguWifiText t;
    if ((r == nullptr) || (out == nullptr) || (cap == 0u)) {
        return;
    }
    daguWifiTextReset(&t, out, cap);
    daguWifiTextAppend(&t, "[wifi.stack] stage=");
    daguWifiTextAppend(&t, daguWifiStackStageName(r->stage));
    daguWifiTextAppend(&t, " err=");
    daguWifiTextAppend(&t, daguWifiStackErrorName(r->error));
    daguWifiTextAppend(&t, " abi=");
    daguWifiTextAppendUint(&t, r->abiLinked, 1u);
    daguWifiTextAppend(&t, " nw=");
    daguWifiTextAppendUint(&t, r->nwStage, 1u);
    daguWifiTextAppend(&t, "(lerr=");
    daguWifiTextAppendInt(&t, r->nwLastError);
    daguWifiTextAppend(&t, ") sta=");
    daguWifiTextAppendUint(&t, r->staState, 1u);
    daguWifiTextAppend(&t, " msi=");
    daguWifiTextAppendUint(&t, r->msiMode, 1u);
    daguWifiTextAppend(&t, "/");
    daguWifiTextAppendUint(&t, r->msiAttached, 1u);
    daguWifiTextAppend(&t, "(n=");
    daguWifiTextAppendUint(&t, r->irqCount, 1u);
    daguWifiTextAppend(&t, " bits=");
    daguWifiTextAppendHex(&t, r->irqBits, 8u);
    daguWifiTextAppend(&t, ") dma=");
    daguWifiTextAppendUint(&t, r->dmaUsed / 1024u, 1u);
    daguWifiTextAppend(&t, "K/");
    daguWifiTextAppendUint(&t, r->dmaPeak / 1024u, 1u);
    daguWifiTextAppend(&t, "K blk=");
    daguWifiTextAppendUint(&t, r->dmaBlocks, 1u);
    daguWifiTextAppend(&t, " fail=");
    daguWifiTextAppendUint(&t, r->dmaFailures, 1u);
    daguWifiTextAppend(&t, " arena=");
    daguWifiTextAppendUint(&t, r->arenaBytes / 1024u, 1u);
    daguWifiTextAppend(&t, "K iova=0x");
    daguWifiTextAppendHex(&t, (UINT32)r->dmaBase, 8u);
    daguWifiTextAppend(&t, " bar=0x");
    daguWifiTextAppendHex(&t, (UINT32)r->barBase, 8u);
    daguWifiTextAppend(&t, " cmd=0x");
    daguWifiTextAppendHex(&t, r->epCommand, 2u);
    daguWifiTextAppend(&t, " dt=");
    daguWifiTextAppendUint(&t, r->dtChosenMac, 1u);
    daguWifiTextAppend(&t, "/");
    daguWifiTextAppendUint(&t, r->dtWlanMac, 1u);
    daguWifiTextAppend(&t, " en0=");
    daguWifiTextAppendUint(&t, r->netRegistered, 1u);
    daguWifiTextAppend(&t, " ctl=");
    daguWifiTextAppendUint(&t, r->ctlRegistered, 1u);
    daguWifiTextAppend(&t, "/");
    daguWifiTextAppendUint(&t, r->ctlConnects, 1u);
    daguWifiTextAppend(&t, " mac=");
    for (UINT32 i = 0u; i < 6u; i++) {
        if (i != 0u) {
            daguWifiTextAppendChar(&t, ':');
        }
        daguWifiTextAppendHex(&t, (UINT32)r->mac[i], 2u);
    }
    daguWifiTextAppend(&t, " ms=");
    daguWifiTextAppendUint(&t, r->startupMs, 1u);
}

// The one line `wifi.stack start` prints when the start was refused. Kept next to the stage names so a
// reader can map "no-abi" back to the archive that was not in this kernel, and "c1-done" back to the
// console command that has to be skipped on the next boot.
static inline VOID daguWifiFormatStartFailure(INT32 error, CHAR8 *out, UINTN cap)
{
    DaguWifiText t;
    if ((out == nullptr) || (cap == 0u)) {
        return;
    }
    daguWifiTextReset(&t, out, cap);
    if (error == DAGU_WIFI_STACK_ERR_NONE) {
        daguWifiTextAppend(&t, "[wifi] stack start ok");
        return;
    }
    daguWifiTextAppend(&t, "[wifi] stack start refused: ");
    daguWifiTextAppend(&t, daguWifiStackErrorName(error));
    daguWifiTextAppend(&t, " (");
    daguWifiTextAppendInt(&t, error);
    daguWifiTextAppend(&t, ")");
    if (error == DAGU_WIFI_STACK_ERR_C1_DONE) {
        daguWifiTextAppend(&t, " -- reboot without wifi.phasec/wifi.phasec2");
    } else if (error == DAGU_WIFI_STACK_ERR_ABI) {
        daguWifiTextAppend(&t, " -- libDaguAth11kWifi.a is not linked");
    } else if (error == DAGU_WIFI_STACK_ERR_ARENA) {
        daguWifiTextAppend(&t, " -- Phase B needs the 64 MiB (or 32 MiB) v2 arena");
    }
}

#endif /* DAGU_WIFI_STACK_H */

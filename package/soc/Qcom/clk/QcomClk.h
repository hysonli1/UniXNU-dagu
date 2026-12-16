/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* QcomClk: the ONE place in this tree that writes a GCC vote register, enables a clock branch,
 * or walks a GDSC through its power sequence.
 *
 * Scope, stated as a subtraction, because that is where the risk is: this is NOT a clk_core
 * port. There is no clock tree, no refcount, no parent/child propagation, no rate negotiation,
 * no prepare/enable split, and none of gdsc.c's fifteen flag bits. What it does is the three
 * register sequences a driver needs when it has to bring up a block *before* the OS clock
 * framework exists -- which is the situation in this kext at boot:
 *
 *   qcomGccVoteSet()        rd | bits -> wr -> readback, on a shared, SET-ONLY vote register.
 *                           Legal for 0x52008 (QUP branches) and 0x52000 (GPLL0).
 *   qcomClkEnableBranch()   write CLK_ENABLE, then wait for the branch to stop reporting halt
 *                           (clk-branch.c:58-67), with the hardware-gated and NOC-FSM escape
 *                           hatches that otherwise make a working branch look dead.
 *   qcomGdscSet()           SW_COLLAPSE + PWR_ON only (gdsc.c's core), no flags, no clamp, no
 *                           retain, no hardware-control mode.
 *
 * Two red lines, both structural rather than documented-and-hoped:
 *
 *   R2a. There is no interface that clears a bit in a vote register. qcomGccVoteSet() ORs and
 *        never ANDs, so a driver physically cannot stop a neighbour's branch. This is not
 *        politeness: 0x52008 is the single enable register of every QUP serial engine on the
 *        SoC, so a clear there stops the touch controller, the fuel gauge and the Bluetooth UART
 *        at once.
 *   R2b. There is no MDSS/display row in KonaClkTable.h and therefore no way to collapse a
 *        display branch or its GDSC through this unit. The display stack owns its own power
 *        collapse; a Wi-Fi or touch probe that could turn it off would black the panel.
 *
 * Window ownership. One 0x1F0000-byte mapping of 0x100000, mapped lazily on first use by
 * daguMmioMapOnce() and kept forever, shared by every caller through qcomGccWindow(). One
 * 0x52008 is one register in one controller: two mappings of it would be two owners of the same
 * lock-free read-modify-write, which is the race the DaguMmioLock below exists to remove.
 *
 * HAL-hosted callers. package/Wifi's Phase A owns a DaguWifiHal -- mapping, reads, writes and
 * delays all behind function pointers -- because its host test replays the real sequence against
 * a fake device that models halt bits, GDSC power and link state. That window cannot be handed
 * to daguMmioMapOnce (the HAL's fake "VA" is not memory the MMIO layer may bind), so the same
 * cores are exposed one level down, over a QcomRegIo of read/write function pointers:
 * qcomGccVoteSetIo(), qcomClkEnableBranchIo(), qcomGdscSetIo(). They are NOT a second
 * implementation: the window-based entry points above are thin wrappers that build a QcomRegIo
 * around a DaguMmioWindow and call exactly these. The read-modify-write, the NOC predicate and
 * the poll budget exist once, here.
 *
 * Zero static constructors: the .cpp's only file-scope objects are the GCC window, the host
 * override pointer and two one-byte TAS locks -- all zero-initialised .bss PODs.
 */
#ifndef QCOM_CLK_H
#define QCOM_CLK_H

#include "types.h"
#include "mmio/DaguMmio.h"
/* Same directory, so this resolves without package/soc/Qcom/clk having to be on -I: every consumer
 * already has package/core/Common (types.h) and package on its include path, and nothing else. */
#include "KonaClkTable.h"

#ifndef TRUE
#define TRUE ((BOOL)1)
#endif
#ifndef FALSE
#define FALSE ((BOOL)0)
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================================
 * 1. A register backend, so the three sequences run over any window implementation
 *
 * `ctx` is opaque to this unit. `rd32`/`wr32` take a byte offset inside the caller's window and
 * must preserve device semantics (no caching, no batching): both are called from a poll loop.
 * ============================================================================================ */
typedef struct QcomRegIo {
    VOID *ctx;
    UINT32 (*rd32)(VOID *ctx, UINT32 offset);
    VOID (*wr32)(VOID *ctx, UINT32 offset, UINT32 value);
    /* Optional. A caller whose delays are themselves virtualised (package/Wifi's HAL does this so
     * its host test can advance a fake clock) installs its sleeping here; a caller whose delay is
     * a plain kernel IODelay passes udelayFn to the sequence instead and leaves this NULL. Both
     * NULL means "poll without sleeping", which is what a host test wants. */
    VOID (*udelay)(VOID *ctx, UINT32 microseconds);
} QcomRegIo;

/* ============================================================================================
 * 2. The vote register (0x52008, 0x52000)
 * ============================================================================================ */

/* Set `bits` in the GCC vote register at `voteRegOff`, leaving every other bit alone.
 *
 * Monotonic: there is no clear path anywhere in this unit (R2a). `bits == 0` is refused rather
 * than treated as a no-op -- a zero vote is a caller bug, and a silent no-op is how it would go
 * unnoticed.
 *
 * `outReadback` (optional) receives the value read back after the write: the post-write read is
 * part of the sequence, not a diagnostic, because a vote register that is clock-gated off reads
 * back 0 and a caller that does not look will believe the branch was voted.
 *
 * Returns TRUE only when the readback contains every requested bit. */
BOOL qcomGccVoteSet(UINT32 voteRegOff, UINT32 bits, UINT32 *outReadback);

/* The same, over a caller-owned register backend. */
BOOL qcomGccVoteSetIo(const QcomRegIo *io, UINT32 voteRegOff, UINT32 bits, UINT32 *outReadback);

/* The shared GCC window (0x100000, QCOM_GCC_WINDOW_BYTES), mapped on first call. NULL when the
 * mapping failed. Callers that need a branch enable or a GDSC write in the same controller take
 * this and hand it to qcomClkEnableBranch()/qcomGdscSet(), so there is exactly one mapping of
 * one controller in the process. */
DaguMmioWindow *qcomGccWindow(VOID);

/* ============================================================================================
 * 3. Clock branches (clk-branch.c)
 * ============================================================================================ */

/* Enable the branch whose CBCR is `cbcrOff` in `win`, then wait for it to run.
 *
 * The wait is clk_branch2_check_halt's predicate (clk-branch.c:51-70): mask the word to bits
 * 31:28, and the branch is running when CLK_OFF (bit 31) is clear OR the masked nibble is exactly
 * BRANCH_NOC_FSM_STATUS_ON (0x2) -- the second arm is what makes a branch readable when its halt
 * register is the NOC's own status word rather than a CBCR (bit 31 is not CLK_OFF there, and
 * 0x2 in bits 30:28 is the only "on" the hardware publishes).
 *
 * `hwcgOk` is clk_branch_wait's BRANCH_HALT_SKIP/hwcg case: when TRUE and the branch reports a
 * hardware-gate acknowledge (bit 1), the branch is clocked by hardware and the halt bit is not
 * meaningful -- the call succeeds without waiting.
 *
 * `timeoutUs` is the total budget in microseconds and `pollUs` the delay between reads, so the
 * read count is timeoutUs/pollUs (at least one). A poll interval of 1 is the clk-branch.c shape
 * (200 x udelay(1)); gdsc.c's is also 1. `udelayFn` may be NULL, and so may the backend's own
 * `udelay`: then the loop polls as fast as it can, which is what a host test wants. Returns FALSE
 * on exhaustion, having written nothing else.
 *
 * Enable only: this unit exposes no "disable branch" path. A shared branch is not a driver's to
 * gate off (R2a), and a display branch in particular is not (R2b). */
BOOL qcomClkEnableBranch(const DaguMmioWindow *win, UINT32 cbcrOff, BOOL hwcgOk, UINT32 timeoutUs,
                         VOID (*udelayFn)(UINT32));

BOOL qcomClkEnableBranchIo(const QcomRegIo *io, UINT32 cbcrOff, BOOL hwcgOk, UINT32 timeoutUs,
                           UINT32 pollUs, VOID (*udelayFn)(UINT32));

/* The halt predicate on its own, for a caller that already read the word (or wants to log why a
 * branch is stuck): TRUE when the branch is running. `hwcgOk` as above. */
BOOL qcomClkBranchRunning(UINT32 cbcrValue, BOOL hwcgOk);

/* ============================================================================================ *
 * 4. GDSC (gdsc.c, minus the flags)
 * ============================================================================================ */

/* Power a domain up (`enable` TRUE: clear SW_COLLAPSE, wait PWR_ON) or down (set SW_COLLAPSE,
 * wait PWR_ON clear), with a `timeoutUs` budget.
 *
 * Only SW_COLLAPSE (bit 0) is ever written and only PWR_ON (bit 31) is ever waited on -- that is
 * gdsc.c's gdsc_enable/gdsc_disable core with every optional behaviour (HW_CONTROL, SW_OVERRIDE,
 * clamp, retain, the enable/disable delays) deliberately left out. A domain whose DT node needs
 * one of those is not a domain a driver should be collapsing by hand.
 *
 * `outLast` (optional) receives the last value read: "wanted 0x80000000, last 0x0" is a
 * diagnosis, "timeout" is not. */
BOOL qcomGdscSet(const DaguMmioWindow *win, UINT32 gdscrOff, BOOL enable, UINT32 timeoutUs,
                 VOID (*udelayFn)(UINT32));

BOOL qcomGdscSetIo(const QcomRegIo *io, UINT32 gdscrOff, BOOL enable, UINT32 timeoutUs,
                   UINT32 pollUs, VOID (*udelayFn)(UINT32), UINT32 *outLast);

#if defined(DAGU_MMIO_HOST)
/* Host-test binding: make `win` the GCC window this unit uses, instead of mapping hardware.
 * The window must already be READY (daguMmioBindHostWindow does that). NULL restores the real
 * mapping path. Not available in a kernel build. */
BOOL qcomClkBindHostWindow(DaguMmioWindow *win);
#endif

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* QCOM_CLK_H */

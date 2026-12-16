/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* QcomClk: the three GCC register sequences, once, over two backends.
 *
 * Everything in this file is either a pure predicate or one of the three sequences described in
 * QcomClk.h. The window-based entry points are four lines each: build a QcomRegIo around the
 * mapping and call the Io variant. There is no second copy of the read-modify-write, of the halt
 * predicate or of the poll budget.
 *
 * Locking. Two one-byte TAS locks, both in .bss:
 *
 *   gVoteLock   covers the vote register's read-modify-write AND its readback. The register is
 *               shared by every QUP client on the SoC, so an unlocked RMW there loses a
 *               neighbour's bit -- a fault that shows up once a week and never in a test.
 *   gRegLock    covers the single-word RMWs of a branch's CBCR and a GDSC's control word. The
 *               *poll* is deliberately outside the lock: it can take a millisecond, and holding
 *               a register lock across a millisecond is how a probe thread deadlocks a boot.
 *
 * Neither lock is ever held across a mapping, and the mapping path (daguMmioMapOnce) has its own
 * internal state machine, so the two never nest.
 *
 * Zero static constructors: gGccWin, gGccOverride, gVoteLock and gRegLock are zero-initialised
 * .bss. `nm QcomClk.o` must show no __GLOBAL__sub_I_* and otool no __DATA,__mod_init_func slot.
 */
#include "QcomClk.h"

namespace {

/* The shared mapping. A DaguMmioWindow is a POD of {phys, bytes, flags, desc, map, va, state};
 * all-zero is UNMAPPED, which is what .bss already holds. */
DaguMmioWindow gGccWin;
DaguMmioLock gVoteLock = DAGU_MMIO_LOCK_INIT;
DaguMmioLock gRegLock = DAGU_MMIO_LOCK_INIT;

#if defined(DAGU_MMIO_HOST)
/* Host tests install their own register file here (qcomClkBindHostWindow). A pointer, not a
 * copy: the caller keeps ownership of the window and of the buffer behind it. */
DaguMmioWindow *gGccOverride = nullptr;
#endif

/* ---- the DaguMmio backend ---------------------------------------------------------------- */

UINT32 mmioRd32(VOID *ctx, UINT32 offset)
{
    return daguMmioRd32Raw(static_cast<const DaguMmioWindow *>(ctx), offset);
}

VOID mmioWr32(VOID *ctx, UINT32 offset, UINT32 value)
{
    /* Barriered on purpose: this is a device write, and the next thing the caller does is often
     * a poll of a different register in the same controller. */
    daguMmioWr32(static_cast<const DaguMmioWindow *>(ctx), offset, value);
}

BOOL ioOk(const QcomRegIo *io)
{
    if (io == NULL || io->rd32 == NULL || io->wr32 == NULL) return FALSE;
    return TRUE;
}

/* The delay between two poll reads: the caller's explicit udelayFn first (that is the window API's
 * shape), then the backend's own (a caller whose sleeping is virtualised), then none. */
VOID pollDelay(const QcomRegIo *io, VOID (*udelayFn)(UINT32), UINT32 microseconds)
{
    if (udelayFn != NULL) {
        udelayFn(microseconds);
    } else if (io->udelay != NULL) {
        io->udelay(io->ctx, microseconds);
    }
}

/* How many reads a (timeoutUs, pollUs) budget buys. Zero is not a valid poll: a caller that asks
 * for no budget still gets the one read that answers "is it already there?". */
UINT32 pollTries(UINT32 timeoutUs, UINT32 pollUs)
{
    if (pollUs == 0u) return (timeoutUs == 0u) ? 1u : timeoutUs;
    if (timeoutUs < pollUs) return 1u;
    return timeoutUs / pollUs;
}

/* A window is usable only when it is READY and the word we are about to touch is inside it.
 * Without this, DaguMmio's own contract ("an access outside the window reads 0 and drops the
 * write") would turn a wrong offset -- a VideoCC register handed to a GCC window, say -- into a
 * *successful* branch enable: CLK_OFF reads 0, so the branch looks running. */
BOOL winOk(const DaguMmioWindow *win, UINT32 offset)
{
    if (win == NULL) return FALSE;
    if (daguMmioIsReady(win) == FALSE) return FALSE;
    return daguMmioAccessOk(win, offset, 4u);
}

/* One register RMW under gRegLock: `mask` cleared, `value & mask` set. Returns the value written
 * (the caller's own verification, if any, does not need the read to be inside the lock). */
UINT32 rmwLocked(const QcomRegIo *io, UINT32 offset, UINT32 mask, UINT32 value)
{
    UINT32 next;

    daguMmioLockAcquire(&gRegLock);
    next = (io->rd32(io->ctx, offset) & ~mask) | (value & mask);
    io->wr32(io->ctx, offset, next);
    daguMmioBarrierFull();
    daguMmioLockRelease(&gRegLock);
    return next;
}

} /* namespace */

/* ============================================================================================
 * 1. Vote registers
 * ============================================================================================ */

BOOL qcomGccVoteSetIo(const QcomRegIo *io, UINT32 voteRegOff, UINT32 bits, UINT32 *outReadback)
{
    UINT32 readback;

    if (outReadback != NULL) *outReadback = 0u;
    if (ioOk(io) == FALSE) return FALSE;
    /* A zero vote is a caller bug. Refusing it keeps "the branch is voted" from being a silent
     * lie, which is what a no-op would produce. */
    if (bits == 0u) return FALSE;

    daguMmioLockAcquire(&gVoteLock);
    readback = io->rd32(io->ctx, voteRegOff) | bits;
    io->wr32(io->ctx, voteRegOff, readback);
    daguMmioBarrierFull();
    /* The post-write read is part of the sequence: a vote register whose clock is off reads back
     * 0, and a caller that never looks would report a branch it does not have. */
    readback = io->rd32(io->ctx, voteRegOff);
    daguMmioLockRelease(&gVoteLock);

    if (outReadback != NULL) *outReadback = readback;
    return ((readback & bits) == bits) ? TRUE : FALSE;
}

BOOL qcomGccVoteSet(UINT32 voteRegOff, UINT32 bits, UINT32 *outReadback)
{
    DaguMmioWindow *win = qcomGccWindow();
    QcomRegIo io;

    if (win == nullptr) return FALSE;
    io.ctx = win;
    io.rd32 = mmioRd32;
    io.wr32 = mmioWr32;
    return qcomGccVoteSetIo(&io, voteRegOff, bits, outReadback);
}

DaguMmioWindow *qcomGccWindow(VOID)
{
#if defined(DAGU_MMIO_HOST)
    if (gGccOverride != nullptr) return gGccOverride;
#endif
    if (daguMmioIsReady(&gGccWin) != FALSE) return &gGccWin;
    if (daguMmioMapOnce(&gGccWin, QCOM_GCC_BASE, QCOM_GCC_WINDOW_BYTES, DAGU_MMIO_CACHE_INHIBIT) !=
        FALSE) {
        return &gGccWin;
    }
    return nullptr; /* a failed map leaves the window UNMAPPED, so a later retry is legal */
}

/* ============================================================================================
 * 2. Clock branches
 * ============================================================================================ */

BOOL qcomClkBranchRunning(UINT32 cbcrValue, BOOL hwcgOk)
{
    /* clk_branch2_check_halt, verbatim: mask to bits 31:28, then "CLK_OFF clear, or the whole
     * masked nibble is exactly NOC FSM ON". Both arms are needed because the word the caller
     * reads is not always a CBCR: for a branch whose halt register is the NOC's own status word,
     * bit 31 is not CLK_OFF and the FSM field (0x2 = on) is the only thing that means "running".
     * The second arm can never fire when bit 31 is set -- that is true of the reference too, and
     * it is why a halt-forced branch stays halted no matter what its FSM field says. */
    const UINT32 masked =
        cbcrValue & ((QCOM_CBCR_NOC_FSM_STATUS_MASK << QCOM_CBCR_NOC_FSM_STATUS_SHIFT) |
                     QCOM_CBCR_CLK_OFF);

    if ((masked & QCOM_CBCR_CLK_OFF) == 0u) return TRUE;
    if (masked == QCOM_CBCR_NOC_FSM_STATUS_ON) return TRUE;
    /* clk_branch_in_hwcg_mode + BRANCH_HALT_SKIP: when the branch is hardware clock-gated, its
     * halt bit is not software's to read as "off" -- the gate ack is the answer instead. */
    if ((hwcgOk != FALSE) && ((cbcrValue & QCOM_CBCR_HWCG_ACK) != 0u)) return TRUE;
    return FALSE;
}

BOOL qcomClkEnableBranchIo(const QcomRegIo *io, UINT32 cbcrOff, BOOL hwcgOk, UINT32 timeoutUs,
                           UINT32 pollUs, VOID (*udelayFn)(UINT32))
{
    UINT32 tries;
    UINT32 i;

    if (ioOk(io) == FALSE) return FALSE;

    /* CLK_ENABLE. A branch that is already enabled reads back the same value; writing it again is
     * harmless and keeps this path branch-free. */
    (VOID)rmwLocked(io, cbcrOff, QCOM_CBCR_ENABLE, QCOM_CBCR_ENABLE);

    /* Hardware-gated mode short-circuits the wait (clk_branch_wait's first test). */
    if (qcomClkBranchRunning(io->rd32(io->ctx, cbcrOff), hwcgOk) != FALSE) return TRUE;

    tries = pollTries(timeoutUs, pollUs);
    for (i = 0u; i < tries; i++) {
        if (qcomClkBranchRunning(io->rd32(io->ctx, cbcrOff), hwcgOk) != FALSE) return TRUE;
        if ((i + 1u) < tries) pollDelay(io, udelayFn, (pollUs == 0u) ? 1u : pollUs);
    }
    return FALSE;
}

BOOL qcomClkEnableBranch(const DaguMmioWindow *win, UINT32 cbcrOff, BOOL hwcgOk, UINT32 timeoutUs,
                         VOID (*udelayFn)(UINT32))
{
    QcomRegIo io;

    if (winOk(win, cbcrOff) == FALSE) return FALSE;
    io.ctx = const_cast<DaguMmioWindow *>(win);
    io.rd32 = mmioRd32;
    io.wr32 = mmioWr32;
    io.udelay = NULL;
    /* The window API's budget is in microseconds with a 1 us poll -- the clk-branch.c shape. */
    return qcomClkEnableBranchIo(&io, cbcrOff, hwcgOk, timeoutUs, 1u, udelayFn);
}

/* ============================================================================================
 * 3. GDSC
 * ============================================================================================ */

BOOL qcomGdscSetIo(const QcomRegIo *io, UINT32 gdscrOff, BOOL enable, UINT32 timeoutUs,
                   UINT32 pollUs, VOID (*udelayFn)(UINT32), UINT32 *outLast)
{
    const UINT32 want = (enable != FALSE) ? QCOM_GDSC_PWR_ON : 0u;
    UINT32 tries;
    UINT32 i;
    UINT32 last;

    if (outLast != NULL) *outLast = 0u;
    if (ioOk(io) == FALSE) return FALSE;

    /* SW_COLLAPSE is the only bit written. Everything else in the word (the wait-cycle fields
     * and the retain bits some domains carry) is read back and preserved. */
    (VOID)rmwLocked(io, gdscrOff, QCOM_GDSC_SW_COLLAPSE,
                    (enable != FALSE) ? 0u : QCOM_GDSC_SW_COLLAPSE);

    tries = pollTries(timeoutUs, pollUs);
    last = io->rd32(io->ctx, gdscrOff);
    for (i = 0u; i < tries; i++) {
        if ((last & QCOM_GDSC_PWR_ON) == want) {
            if (outLast != NULL) *outLast = last;
            return TRUE;
        }
        if ((i + 1u) >= tries) break;
        pollDelay(io, udelayFn, (pollUs == 0u) ? 1u : pollUs);
        last = io->rd32(io->ctx, gdscrOff);
    }
    if (outLast != NULL) *outLast = last;
    return FALSE;
}

BOOL qcomGdscSet(const DaguMmioWindow *win, UINT32 gdscrOff, BOOL enable, UINT32 timeoutUs,
                 VOID (*udelayFn)(UINT32))
{
    QcomRegIo io;

    if (winOk(win, gdscrOff) == FALSE) return FALSE;
    io.ctx = const_cast<DaguMmioWindow *>(win);
    io.rd32 = mmioRd32;
    io.wr32 = mmioWr32;
    io.udelay = NULL;
    /* gdsc.c's own poll is 500 x udelay(1); the window API keeps that 1 us interval. */
    return qcomGdscSetIo(&io, gdscrOff, enable, timeoutUs, 1u, udelayFn, NULL);
}

#if defined(DAGU_MMIO_HOST)
BOOL qcomClkBindHostWindow(DaguMmioWindow *win)
{
    if (win == nullptr) {
        gGccOverride = nullptr;
        return TRUE;
    }
    if (daguMmioIsReady(win) == FALSE) return FALSE;
    gGccOverride = win;
    return TRUE;
}
#endif /* DAGU_MMIO_HOST */

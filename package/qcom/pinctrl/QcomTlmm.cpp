/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* SM8250 TLMM: the implementation of the pad window table, the locks and the RMW.
 *
 * Shape (see QcomTlmm.h for the hardware facts and the red lines):
 *
 *   gPages[]  a fixed table of 4 KiB DaguMmioWindow mappings, one per pad page touched so far,
 *             plus the (tile, gpio) key each one was opened for. Entries are never released:
 *             a pad's page lives as long as the kext, so a lookup that returns a pointer keeps
 *             it valid after the table lock is dropped.
 *   gPagesLock / gRegLock   two one-byte TAS locks from DaguMmio. The first serialises "who
 *             maps this page", the second every register RMW. They are never held together.
 *
 * Why a per-page window instead of one 16 MiB mapping: the controller window is 16 MiB and a
 * driver pins two or three pads. Mapping the whole thing would cost 16 MiB of uncached kernel VA
 * (and 4096 page-table entries) to reach three 4 KiB blocks. One window per page also means a
 * driver that only ever touches NORTH can never accidentally read a SOUTH pad's register as if
 * it were its own.
 *
 * Why the table is fixed-size: a bounded, static table is a .bss object, i.e. no allocation on a
 * probe path and no static constructor. qcomTlmmTableFull() is not a public API because a driver
 * that runs out of slots has a bug (it is pinning more distinct pages than the table holds);
 * the failure surfaces as "could not map" and the caller reports it.
 *
 * Zero static constructors: QCOM_TLMM_PAGE_SLOTS windows, two locks, one count -- all
 * zero-initialised .bss, all POD. Nothing here may run before the kernel is up.
 */
#include "QcomTlmm.h"

namespace {

/* Sixteen pages is more than every driver in this tree asks for together (Touch: pads 8..11 plus
 * 100 on NORTH and 39 on SOUTH = five pages; Wifi: four NORTH pads; Hall: two NORTH pads), and the
 * table is one small .bss array. It is a ceiling, not a resource: a probe that runs out of slots
 * has pinned more distinct pages than this board has pads in use, which is a bug -- and it surfaces
 * as "could not map" rather than as a second window onto a page someone else already owns. */
constexpr UINT32 kPageSlots = 16u;

struct PageEntry {
    DaguMmioWindow win;   /* win.state == READY once usable; .phys is the key */
    UINT32         tile;
    UINT32         gpio;
    BOOL           used;
};

/* Everything below is zero-initialised .bss: no constructor, no boot-order dependency. */
PageEntry gPages[kPageSlots];
DaguMmioLock gPagesLock = DAGU_MMIO_LOCK_INIT;
DaguMmioLock gRegLock = DAGU_MMIO_LOCK_INIT;

/* Argument check shared by every entry point. A pad page is 0x1000 and a tile is 0x100000, so
 * `gpio` must be below QCOM_TLMM_GPIOS_PER_TILE -- a larger value would address the *next*
 * tile's pad, which is the kind of silent aliasing this unit exists to stop. */
BOOL argsOk(UINT32 tile, UINT32 gpio)
{
    if (qcomTlmmTileValid(tile) == FALSE) return FALSE;
    return (gpio < QCOM_TLMM_GPIOS_PER_TILE) ? TRUE : FALSE;
}

/* The window for one pad page, mapped on first use. Returns NULL when the page cannot be
 * mapped. The returned pointer stays valid forever (entries are never recycled). */
DaguMmioWindow *pageWindow(UINT32 tile, UINT32 gpio)
{
    const UINT64 phys = qcomTlmmPinBase(tile, gpio);
    DaguMmioWindow *result = nullptr;
    UINT32 slot = kPageSlots;
    UINT32 i;

    daguMmioLockAcquire(&gPagesLock);

    for (i = 0u; i < kPageSlots; i++) {
        if ((gPages[i].used != FALSE) && (gPages[i].win.phys == phys)) {
            result = (daguMmioIsReady(&gPages[i].win) != FALSE) ? &gPages[i].win : nullptr;
            daguMmioLockRelease(&gPagesLock);
            return result;
        }
        if ((gPages[i].used == FALSE) && (slot == kPageSlots)) slot = i;
    }

    if (slot == kPageSlots) {
        daguMmioLockRelease(&gPagesLock);
        return nullptr; /* table full: the caller sees "could not map" and reports it */
    }

    /* daguMmioMapOnce is itself concurrency-safe (UNMAPPED -> MAPPING -> READY), so the table
     * lock only has to make "claim a slot + finish the map" atomic against another pad's slot
     * allocation, not against another thread mapping the same page. */
    gPages[slot].tile = tile;
    gPages[slot].gpio = gpio;
    gPages[slot].used = TRUE;
    if (daguMmioMapOnce(&gPages[slot].win, phys, QCOM_TLMM_STRIDE, DAGU_MMIO_CACHE_INHIBIT) !=
        FALSE) {
        result = &gPages[slot].win;
    } else {
        /* Give the slot back: a failed map must not consume a slot forever. */
        gPages[slot].used = FALSE;
    }

    daguMmioLockRelease(&gPagesLock);
    return result;
}

/* One register read, no lock: callers either hold gRegLock or are reading a word whose update
 * has no read-modify-write (a plain read of IO/ctl for a report). */
UINT32 rdReg(const DaguMmioWindow *win, UINT32 off)
{
    return daguMmioRd32Raw(win, off);
}

/* Read-modify-write under gRegLock. `mask`/`value` follow daguMmioUpdateField32's contract:
 * clear `mask`, then set `value & mask`; every bit outside `mask` is preserved. The barrier is
 * inside the critical section so the store has landed before the next holder reads.
 *
 * The verification is masked, not whole-word, and that is not a detail: the IO word's bit 0 is the
 * pad's *live input level*, which the hardware keeps updating. Writing bit 1 (the output latch)
 * and comparing the whole word would report a failure every time the input happened to change
 * between the write and the read-back -- a false failure on a working pad. Only the bits the
 * caller asked to change are compared. */
BOOL rmwReg(const DaguMmioWindow *win, UINT32 off, UINT32 mask, UINT32 value)
{
    UINT32 next;

    daguMmioLockAcquire(&gRegLock);
    next = (daguMmioRd32Raw(win, off) & ~mask) | (value & mask);
    daguMmioWr32Raw(win, off, next);
    daguMmioBarrierFull();
    daguMmioLockRelease(&gRegLock);
    return ((daguMmioRd32Raw(win, off) & mask) == (value & mask)) ? TRUE : FALSE;
}

} /* namespace */

/* ============================================================================================
 * The four register operations
 * ============================================================================================ */

BOOL qcomTlmmConfig(UINT32 tile, UINT32 gpio, UINT32 func, UINT32 pull, UINT32 drvCode, BOOL oe)
{
    DaguMmioWindow *win;

    if (argsOk(tile, gpio) == FALSE) return FALSE;
    if ((func > QCOM_TLMM_FUNC_MAX) || (pull > QCOM_TLMM_PULL_UP) ||
        (drvCode > QCOM_TLMM_DRV_CODE_MAX)) {
        return FALSE;
    }
    win = pageWindow(tile, gpio);
    if (win == nullptr) return FALSE;

    /* QCOM_TLMM_CFG_MASK and nothing else: bits 31:10 (egpio present/enable on pads that have
     * it, reserved state on the rest) are read back by the RMW and written unchanged. */
    return rmwReg(win, QCOM_TLMM_CTL, QCOM_TLMM_CFG_MASK,
                  qcomTlmmEncodeCtl(func, pull, drvCode, oe));
}

BOOL qcomTlmmSetOut(UINT32 tile, UINT32 gpio, BOOL high)
{
    DaguMmioWindow *win;

    if (argsOk(tile, gpio) == FALSE) return FALSE;
    win = pageWindow(tile, gpio);
    if (win == nullptr) return FALSE;

    /* Only bit 1: the IO word's other bits are the pad's input level and reserved state. */
    return rmwReg(win, QCOM_TLMM_IO, QCOM_TLMM_IO_OUT, (high != FALSE) ? QCOM_TLMM_IO_OUT : 0u);
}

BOOL qcomTlmmReadIn(UINT32 tile, UINT32 gpio, BOOL *outHigh)
{
    DaguMmioWindow *win;
    UINT32 io;

    if ((outHigh == nullptr) || (argsOk(tile, gpio) == FALSE)) return FALSE;
    win = pageWindow(tile, gpio);
    if (win == nullptr) return FALSE;

    io = rdReg(win, QCOM_TLMM_IO);
    *outHigh = ((io & QCOM_TLMM_IO_IN) != 0u) ? TRUE : FALSE;
    return TRUE;
}

BOOL qcomTlmmReadCtl(UINT32 tile, UINT32 gpio, UINT32 *outCtl)
{
    DaguMmioWindow *win;

    if ((outCtl == nullptr) || (argsOk(tile, gpio) == FALSE)) return FALSE;
    win = pageWindow(tile, gpio);
    if (win == nullptr) return FALSE;

    *outCtl = rdReg(win, QCOM_TLMM_CTL);
    return TRUE;
}

#if defined(DAGU_MMIO_HOST)
/* Host-test binding. A page bound here counts as READY for the rest of the process, so the
 * suite can exercise the RMW without a mapper (and without the kernel half's IOMemoryDescriptor).
 * The (tile, gpio) key is the *page* the pad lives on, so binding page (tile, gpio) serves every
 * pad in that 4 KiB block -- exactly like the kernel path. */
BOOL qcomTlmmBindHostPage(UINT32 tile, UINT32 gpio, VOID *page)
{
    const UINT64 phys = qcomTlmmPinBase(tile, gpio);
    UINT32 slot = kPageSlots;
    UINT32 i;
    BOOL ok = FALSE;

    if (argsOk(tile, gpio) == FALSE) return FALSE;

    daguMmioLockAcquire(&gPagesLock);
    for (i = 0u; i < kPageSlots; i++) {
        if ((gPages[i].used != FALSE) && (gPages[i].win.phys == phys)) {
            slot = i;
            break;
        }
        if ((gPages[i].used == FALSE) && (slot == kPageSlots)) slot = i;
    }
    if (slot != kPageSlots) {
        if (page == nullptr) {
            gPages[slot].used = FALSE;
            ok = TRUE;
        } else {
            daguMmioUnmap(&gPages[slot].win);
            gPages[slot].tile = tile;
            gPages[slot].gpio = gpio;
            gPages[slot].used = TRUE;
            ok = daguMmioBindHostWindow(&gPages[slot].win, phys, page, QCOM_TLMM_STRIDE);
            if (ok == FALSE) gPages[slot].used = FALSE;
        }
    }
    daguMmioLockRelease(&gPagesLock);
    return ok;
}
#endif /* DAGU_MMIO_HOST */

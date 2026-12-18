/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* dagu common MMIO base: the one place that turns a physical register window into typed
 * 32/64-bit accesses, and the one place that owns the "which cache mode" decision.
 *
 * Why it exists. Every driver in this tree that touches a device register repeats the same
 * four things by hand: a physical->virtual map, a `volatile UINT32 *` cast, a barrier, and a
 * read-modify-write that is only safe because the caller happens to already hold a lock. The
 * repeated part is not the arithmetic, it is the *silent* part: a window mapped with the
 * default cache mode instead of kIOMapInhibitCache still works on most reads and returns stale
 * data only under load, and a RMW without a lock loses a bit once a week. Both look like
 * driver bugs and are board-level faults. This unit makes the safe choice the default
 * (cache-inhibit, full barrier after every write) and the fast choice explicit
 * (daguMmioWr32Raw, one barrier at the end of a batch).
 *
 * Three design points are load-bearing:
 *
 *   1. DAGU_MMIO_CACHE_INHIBIT is 0, which is also the value an all-zero DaguMmioWindow
 *      already holds. A caller who never sets `flags` therefore maps DEVICE memory as device
 *      memory. There is no "0 means default cache" trap: the enum is inverted on purpose, so
 *      that the forgotten-field case is the safe one. An out-of-range mode is treated as
 *      CACHE_INHIBIT too, for the same reason.
 *
 *   2. Every access is bounds- and alignment-checked against the window it is given
 *      (offset + width <= win->bytes, and offset aligned to the access width). A read outside
 *      the window returns 0 and a write is dropped, instead of touching a neighbouring
 *      register block that belongs to another driver. daguMmioAccessOk() is exported so a
 *      caller can tell "0 because the register reads 0" from "0 because the access was
 *      rejected" -- the accessor deliberately has no error channel to keep the hot path one
 *      load.
 *
 *   3. daguMmioMapOnce() is a three-state (UNMAPPED / MAPPING / READY) idempotent map. Two
 *      probe threads racing on one window produce ONE IOMemoryMap: the loser spins on MAPPING
 *      and then observes READY. The old one-shot "if (va == NULL) map()" pattern leaks the
 *      second map forever, which for a register page is a whole page of kernel VA per race.
 *      A failed map puts the window back to UNMAPPED, so a retry after the descriptor or the
 *      clock came up is legal and costs nothing.
 *
 * Locking. DaguMmioLock is a one-byte TAS lock (__atomic_test_and_set / __atomic_clear) with a
 * `yield`/`pause` spin hint. It exists because the RMW helpers below are called from probe
 * threads that run before any IOWorkLoop exists (UsbDagu's earliest bring-up, the pre-boot
 * video console). No IOLockAlloc(), no static constructor, no boot-order dependency: a
 * DaguMmioLock at file scope is zero-initialised .bss and DAGU_MMIO_LOCK_INIT is `{ 0 }`.
 * The acquire has no timeout on purpose -- it wraps a few-cycle register RMW, so a caller that
 * needs a timeout is holding it across something it must not hold a register lock across.
 *
 * C and C++. The whole surface is extern "C" with plain structs, so a `.c` unit (and the host
 * test's C11 probe) calls exactly the functions the kernel C++ does. Every accessor is
 * `static inline` here: no link dependency, and the barrier reaches the compiler as a barrier
 * instead of as a call. Only the mapping half lives in DaguMmio.cpp.
 *
 * Zero static constructors in DaguMmio.cpp: its only file-scope object is a zero-initialised
 * mapper override. `nm -a DaguMmio.o` must show no __GLOBAL__sub_I_* and otool must show no
 * __DATA,__mod_init_func slot.
 *
 * Build (macOS host tests):
 *   clang++ -std=c++20 -fno-exceptions -fno-rtti -Wall -Wextra -Werror \
 *       -Wl,-adhoc_codesign -I package/core/Common -I package/core/Common/mmio \
 *       package/core/Common/mmio/tests/mmio_test.cpp package/core/Common/mmio/DaguMmio.cpp \
 *       -o /tmp/test_mmio
 */
#ifndef DAGU_MMIO_H
#define DAGU_MMIO_H

#include "types.h"

/* types.h defines BOOL but deliberately not TRUE/FALSE, because EDK2 and IOKit both bring
 * their own. The guards keep whatever the including unit already has -- the same pattern as
 * DaguSpmiV5.h and DaguRpmh.h, so a kernel unit and a host test compile the same header. */
#ifndef TRUE
#define TRUE ((BOOL)1)
#endif
#ifndef FALSE
#define FALSE ((BOOL)0)
#endif

/* The XNU record always carries -DKERNEL; the host test does not. One derived switch keeps the
 * .cpp readable and lets a non-XNU build ask for the hardware half explicitly. The HOST_TEST
 * define is what the suite uses to make sure a host TU cannot accidentally pull in IOKit. */
#if defined(KERNEL) && !defined(DAGU_MMIO_HOST_TEST) && !defined(DAGU_MMIO_KERNEL)
#define DAGU_MMIO_KERNEL 1
#endif
#if !defined(DAGU_MMIO_KERNEL) && !defined(DAGU_MMIO_HOST)
#define DAGU_MMIO_HOST 1
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================================
 * 1. The one-byte lock
 *
 * `locked` is volatile so that a plain read in a debugger (or a caller's bookkeeping) sees the
 * current byte; all transitions go through the __atomic builtins, so the qualifier is only
 * there to stop the compiler caching the byte across the spin.
 * ============================================================================================ */
typedef struct DaguMmioLock {
    volatile UINT8 locked;
} DaguMmioLock;

/* A file-scope DaguMmioLock therefore needs no constructor: it is zero-initialised .bss and
 * `{ 0 }` says the same thing explicitly for an automatic or a struct-member instance. */
#define DAGU_MMIO_LOCK_INIT { 0 }

static inline VOID daguMmioSpinHint(VOID)
{
#if defined(__aarch64__) || defined(__arm64__)
    __asm__ __volatile__("yield" ::: "memory");
#elif defined(__x86_64__) || defined(__i386__)
    __asm__ __volatile__("pause" ::: "memory");
#endif
}

/* Test-and-set acquire. Returns with the lock held; there is no failure path and no timeout
 * (see the header comment: this wraps a register RMW, never anything that can block). */
static inline VOID daguMmioLockAcquire(DaguMmioLock *lock)
{
    while (__atomic_test_and_set(&lock->locked, __ATOMIC_ACQUIRE) != 0) {
        daguMmioSpinHint();
    }
}

static inline VOID daguMmioLockRelease(DaguMmioLock *lock)
{
    __atomic_clear(&lock->locked, __ATOMIC_RELEASE);
}

/* Probe-only: a caller that wants "try, else take another path" instead of blocking. */
static inline BOOL daguMmioLockTryAcquire(DaguMmioLock *lock)
{
    return (__atomic_test_and_set(&lock->locked, __ATOMIC_ACQUIRE) == 0) ? TRUE : FALSE;
}

static inline BOOL daguMmioLockHeld(const DaguMmioLock *lock)
{
    return (__atomic_load_n(&lock->locked, __ATOMIC_RELAXED) != 0u) ? TRUE : FALSE;
}

/* ============================================================================================
 * 2. Cache modes and window state
 *
 * Plain macros, not an enum: the values have to be usable from a C11 unit, from an inline
 * asm-adjacent constant expression, and as a 32-bit `flags`/`cacheMode` argument without a
 * cast in every call site.
 * ============================================================================================ */

/* Device registers. This is the default and the value zero means. */
#define DAGU_MMIO_CACHE_INHIBIT 0u
/* Write-combining, for firmware carveouts / framebuffers the CPU writes in bursts and never
 * reads back in a dependent way (kIOMapWriteCombineCache). Never for a register block: a
 * posted write to a status register breaks poll loops. */
#define DAGU_MMIO_CACHE_WC 1u
/* Whatever the platform maps by default (kIOMapDefaultCache); ordinary RAM, not registers. */
#define DAGU_MMIO_CACHE_DEFAULT 2u

/* DaguMmioWindow.state. UNMAPPED is 0 because that is what .bss already is. */
#define DAGU_MMIO_STATE_UNMAPPED 0u
#define DAGU_MMIO_STATE_MAPPING 1u
#define DAGU_MMIO_STATE_READY 2u

/* ============================================================================================
 * 3. The window
 *
 * `phys`/`bytes` are what was asked for, `va` is what was mapped, `desc`/`map` are the IOKit
 * objects that keep the mapping alive (typed as VOID * so this header stays free of IOKit and
 * compiles as plain C). `state` is the only field touched atomically.
 *
 * An all-zero instance is a valid UNMAPPED window; DAGU_MMIO_WINDOW_INIT spells that out for
 * a file-scope definition, where it is a constant initialiser and therefore not a static
 * constructor.
 * ============================================================================================ */
typedef struct DaguMmioWindow {
    UINT64 phys;              /* physical base the caller asked for */
    UINT32 bytes;             /* window length in bytes */
    UINT32 flags;             /* DAGU_MMIO_CACHE_* */
    VOID *desc;               /* IOMemoryDescriptor * in a kernel build, NULL on the host */
    VOID *map;                /* IOMemoryMap * in a kernel build, NULL on the host */
    volatile UINT8 *va;       /* mapped bytes; NULL until READY */
    volatile UINT32 state;    /* DAGU_MMIO_STATE_* */
} DaguMmioWindow;

#define DAGU_MMIO_WINDOW_INIT { 0u, 0u, DAGU_MMIO_CACHE_INHIBIT, NULL, NULL, NULL, 0u }

/* ============================================================================================
 * 4. Barriers
 *
 * Full: every load and store issued before it completes before any issued after it. This is
 * what a device write needs (dsb sy on arm64; a SEQ_CST fence on the host, which is as close as
 * user space gets and is enough for the host test's ordering assertions).
 *
 * Write: orders stores only (dsb st). Use it when a burst of register writes must land in
 * program order but the following reads may proceed -- a command doorbell sequence, for
 * instance.
 *
 * A kernel build on a non-arm64 arch falls back to the host fences: the tree's target is
 * arm64, and a wrong-arch fence is better than a missing one.
 * ============================================================================================ */
static inline VOID daguMmioBarrierFull(VOID)
{
#if defined(DAGU_MMIO_KERNEL) && (defined(__aarch64__) || defined(__arm64__))
    __asm__ __volatile__("dsb sy" ::: "memory");
#else
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
}

static inline VOID daguMmioBarrierWrite(VOID)
{
#if defined(DAGU_MMIO_KERNEL) && (defined(__aarch64__) || defined(__arm64__))
    __asm__ __volatile__("dsb st" ::: "memory");
#else
    __atomic_thread_fence(__ATOMIC_RELEASE);
#endif
}

/* Clean and invalidate [va, va + bytes) to the point of coherency, then a full barrier.
 * Required before a remote processor or secure world (PAS/FastRPC/DMA) reads memory through
 * its own uncached/bypass mapping. Cache line size comes from CTR_EL0.DminLine. */
static inline VOID daguMmioCleanToPoc(const VOID *va, UINTN bytes)
{
    if (va == NULL || bytes == 0u) return;
#if defined(DAGU_MMIO_KERNEL) && (defined(__aarch64__) || defined(__arm64__))
    {
        UINT64 ctr = 0u;
        UINTN line;
        ADDRESS start;
        ADDRESS end;
        ADDRESS at;

        __asm__ __volatile__("mrs %0, ctr_el0" : "=r"(ctr));
        line = (UINTN)4u << ((UINT32)(ctr >> 16) & 15u);
        start = PTR_TO_ADDR(va) & ~(ADDRESS)(line - 1u);
        end = PTR_TO_ADDR(va) + bytes;
        for (at = start; at < end; at += line) {
            __asm__ __volatile__("dc civac, %0" ::"r"(at) : "memory");
        }
        __asm__ __volatile__("dsb sy" ::: "memory");
    }
#else
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
}

/* ============================================================================================
 * 5. Window predicates
 *
 * Bounds are written as a subtraction, not as `offset + width <= bytes`: the addition can wrap
 * for a hostile offset (0xFFFFFFF8 + 8) and would then pass a check it must fail.
 * ============================================================================================ */
static inline BOOL daguMmioIsReady(const DaguMmioWindow *win)
{
    return (win != NULL &&
            __atomic_load_n(&win->state, __ATOMIC_ACQUIRE) == DAGU_MMIO_STATE_READY)
               ? TRUE
               : FALSE;
}

/* offset .. offset+width inside the window, and va mapped. Width 0 is not an access.
 *
 * The precondition is a non-NULL `va`, not state == READY: `state` is about who owns the map
 * (daguMmioMapOnce / daguMmioUnmap), while `va` is the thing an access needs. A caller that
 * already holds a valid kernel VA -- a driver that inherited a window from its parent, or the
 * host probe that binds a fake register file by hand -- can fill `va` and use the accessors
 * without ever going through the mapper. */
static inline BOOL daguMmioBoundsOk(const DaguMmioWindow *win, UINT32 offset, UINT32 width)
{
    if (win == NULL || win->va == NULL || width == 0u) return FALSE;
    if (offset > win->bytes) return FALSE;
    return ((win->bytes - offset) >= width) ? TRUE : FALSE;
}

/* offset aligned to a power-of-two width. A 4-byte access needs 4, an 8-byte one needs 8: an
 * unaligned 32-bit device access traps on arm64, and an unaligned 64-bit one is split by the
 * compiler into two accesses that a device register will not thank you for. */
static inline BOOL daguMmioAligned(UINT32 offset, UINT32 width)
{
    if (width == 0u || (width & (width - 1u)) != 0u) return FALSE;
    return ((offset & (width - 1u)) == 0u) ? TRUE : FALSE;
}

/* Both checks, which is what every accessor below gates on. Exported so a caller can ask
 * before it calls (and so the host test can assert the guard itself, not only its effect). */
static inline BOOL daguMmioAccessOk(const DaguMmioWindow *win, UINT32 offset, UINT32 width)
{
    if (daguMmioAligned(offset, width) == FALSE) return FALSE;
    return daguMmioBoundsOk(win, offset, width);
}

/* ============================================================================================
 * 6. Raw accesses: no barrier of their own
 *
 * These are the batch path. A caller that writes a command block of N registers issues N raw
 * writes and ONE daguMmioBarrierFull() at the end; that is the only correct reason to use
 * them. Everything else wants the barriered pair below.
 *
 * The cast is a C-style cast on purpose: this header is compiled as C11 as well as C++20, and
 * a `reinterpret_cast` would be a syntax error in half the translation units that include it.
 * The alignment was just checked, so the cast is well-defined for the target.
 * ============================================================================================ */
static inline UINT32 daguMmioRd32Raw(const DaguMmioWindow *win, UINT32 offset)
{
    if (daguMmioAccessOk(win, offset, 4u) == FALSE) return 0u;
    return *(volatile UINT32 *)(win->va + offset);
}

static inline VOID daguMmioWr32Raw(const DaguMmioWindow *win, UINT32 offset, UINT32 value)
{
    if (daguMmioAccessOk(win, offset, 4u) == FALSE) return;
    *(volatile UINT32 *)(win->va + offset) = value;
}

static inline UINT64 daguMmioRd64Raw(const DaguMmioWindow *win, UINT32 offset)
{
    if (daguMmioAccessOk(win, offset, 8u) == FALSE) return 0u;
    return *(volatile UINT64 *)(win->va + offset);
}

static inline VOID daguMmioWr64Raw(const DaguMmioWindow *win, UINT32 offset, UINT64 value)
{
    if (daguMmioAccessOk(win, offset, 8u) == FALSE) return;
    *(volatile UINT64 *)(win->va + offset) = value;
}

/* Raw-VA 32-bit helpers for drivers holding an already-bounds-checked virtual base pointer
 * (e.g. a sub-block mapped by a parent controller). Prefer DaguMmioWindow accessors for any
 * new code. */
static inline UINT32 daguMmioVaRd32(const volatile UINT8 *base, UINT32 offset)
{
    return *(const volatile UINT32 *)(base + offset);
}

static inline VOID daguMmioVaWr32(volatile UINT8 *base, UINT32 offset, UINT32 value)
{
    *(volatile UINT32 *)(base + offset) = value;
}

/* ============================================================================================
 * 7. Barriered accesses: the default
 *
 * Read: no trailing barrier. The value is consumed by the caller's next instruction and a
 * read cannot be reordered after a dependent use; a read that must be ordered before a
 * subsequent write is covered by that write's barrier.
 *
 * Write: full barrier after the store, unconditionally. A device write that has not completed
 * when the next register is written is the classic "two writes merged / reordered" fault, and
 * a register write is never hot enough for the fence to matter.
 * ============================================================================================ */
static inline UINT32 daguMmioRd32(const DaguMmioWindow *win, UINT32 offset)
{
    return daguMmioRd32Raw(win, offset);
}

static inline VOID daguMmioWr32(const DaguMmioWindow *win, UINT32 offset, UINT32 value)
{
    if (daguMmioAccessOk(win, offset, 4u) == FALSE) return;
    daguMmioWr32Raw(win, offset, value);
    daguMmioBarrierFull();
}

static inline UINT64 daguMmioRd64(const DaguMmioWindow *win, UINT32 offset)
{
    return daguMmioRd64Raw(win, offset);
}

static inline VOID daguMmioWr64(const DaguMmioWindow *win, UINT32 offset, UINT64 value)
{
    if (daguMmioAccessOk(win, offset, 8u) == FALSE) return;
    daguMmioWr64Raw(win, offset, value);
    daguMmioBarrierFull();
}

/* ============================================================================================
 * 8. Read-modify-write
 *
 * All three take an OPTIONAL lock. Two threads doing an unlocked RMW of two different bits in
 * one register lose one of them -- that is not a race you can test for, it is a race you
 * either prevent or ship. Pass NULL only when the register is genuinely single-owner (one
 * probe thread, one device instance).
 *
 * The barrier is inside the critical section: the write must have completed before the lock is
 * released, or the next holder reads the old value.
 *
 * Return value is the value written, or 0 when the access was rejected. Use
 * daguMmioAccessOk() first if a caller must distinguish (see the header comment).
 * ============================================================================================ */
static inline UINT32 daguMmioSetBits32(const DaguMmioWindow *win, UINT32 offset, UINT32 bits,
                                       DaguMmioLock *optLock)
{
    UINT32 value;

    if (daguMmioAccessOk(win, offset, 4u) == FALSE) return 0u;
    if (optLock != NULL) daguMmioLockAcquire(optLock);
    value = daguMmioRd32Raw(win, offset) | bits;
    daguMmioWr32Raw(win, offset, value);
    daguMmioBarrierFull();
    if (optLock != NULL) daguMmioLockRelease(optLock);
    return value;
}

static inline UINT32 daguMmioClearBits32(const DaguMmioWindow *win, UINT32 offset, UINT32 bits,
                                         DaguMmioLock *optLock)
{
    UINT32 value;

    if (daguMmioAccessOk(win, offset, 4u) == FALSE) return 0u;
    if (optLock != NULL) daguMmioLockAcquire(optLock);
    value = daguMmioRd32Raw(win, offset) & ~bits;
    daguMmioWr32Raw(win, offset, value);
    daguMmioBarrierFull();
    if (optLock != NULL) daguMmioLockRelease(optLock);
    return value;
}

/* Clear `mask` then set `value & mask`. This is the TLMM `ctl` shape (a 2-bit field in a
 * register full of unrelated fields), and doing it as two plain stores would drop the other
 * fields between them. Bits outside `mask` are preserved exactly. */
static inline UINT32 daguMmioUpdateField32(const DaguMmioWindow *win, UINT32 offset, UINT32 mask,
                                           UINT32 value, DaguMmioLock *optLock)
{
    UINT32 next;

    if (daguMmioAccessOk(win, offset, 4u) == FALSE) return 0u;
    if (optLock != NULL) daguMmioLockAcquire(optLock);
    next = (daguMmioRd32Raw(win, offset) & ~mask) | (value & mask);
    daguMmioWr32Raw(win, offset, next);
    daguMmioBarrierFull();
    if (optLock != NULL) daguMmioLockRelease(optLock);
    return next;
}

/* ============================================================================================
 * 9. Bounded polling
 *
 * `expected` is compared against the MASKED value, so it must already lie inside `mask`:
 *   (read & mask) == expected
 * A caller that passes an expected with bits outside the mask gets a guaranteed timeout, by
 * design -- masking it silently would turn a caller bug into a slow success.
 *
 * `tries` is a count of READS, not of delays: tries == 1 is exactly one read, tries == 0
 * reads nothing and returns FALSE with *outLast == 0. The delay is issued after a miss and
 * only when another read follows, so a poll that hits on try N waits N-1 times.
 *
 * `udelayFn` may be NULL (then delayUs is ignored) -- a host test usually passes a counter, and
 * a caller that polls a register which is clocked by the read itself wants no delay at all.
 *
 * Returns TRUE on a hit, FALSE on exhaustion. `outLast` (optional) receives the last value
 * read, which is what a timeout message should print: "wanted 0x1, last 0x0" is a diagnosis,
 * "timeout" is not.
 * ============================================================================================ */
static inline BOOL daguMmioPoll32(const DaguMmioWindow *win, UINT32 offset, UINT32 mask,
                                  UINT32 expected, UINT32 tries, UINT32 delayUs,
                                  VOID (*udelayFn)(UINT32), UINT32 *outLast)
{
    UINT32 i;
    UINT32 value;

    if (outLast != NULL) *outLast = 0u;
    if (tries == 0u || daguMmioAccessOk(win, offset, 4u) == FALSE) return FALSE;

    for (i = 0u; i < tries; ++i) {
        value = daguMmioRd32Raw(win, offset);
        if ((value & mask) == expected) {
            if (outLast != NULL) *outLast = value;
            return TRUE;
        }
        if (outLast != NULL) *outLast = value;
        if ((i + 1u) < tries && delayUs != 0u && udelayFn != NULL) udelayFn(delayUs);
    }
    return FALSE;
}

/* ============================================================================================
 * 10. Mapping (implemented in DaguMmio.cpp)
 * ============================================================================================ */

/* A mapper turns (phys, bytes, cacheMode) into win->va/desc/map. The kernel build installs a
 * default one (IOMemoryDescriptor::withPhysicalAddress + createMappingInTask(kernel_task, ...)
 * with the cache mode from `cacheMode`); a host build has NONE, so a host test either injects
 * one here or binds a fake register file with daguMmioBindHostWindow().
 *
 * Returns TRUE only when it set a non-NULL win->va. Returning TRUE with a NULL va is treated
 * as a failure too (daguMmioMapOnce() checks, so a broken mapper cannot make a READY window
 * whose every access is silently dropped). */
typedef BOOL (*DaguMmioMapperFn)(DaguMmioWindow *win, UINT64 phys, UINT32 bytes,
                                 UINT32 cacheMode);

/* Maps the window once. Idempotent and concurrency-safe:
 *   UNMAPPED -> (one thread wins the CAS) -> MAPPING -> READY
 *   a second caller on READY with the same (phys, bytes) gets TRUE and no second map
 *   a second caller on READY with a DIFFERENT (phys, bytes) gets FALSE: a window is one range
 *     for its lifetime, and silently remapping would free the VA its users are reading
 *   a second caller on MAPPING spins and then observes READY
 *   a failed map leaves state UNMAPPED, so a retry is legal
 * bytes == 0, a NULL window, or no mapper available all return FALSE without touching state.
 */
BOOL daguMmioMapOnce(DaguMmioWindow *win, UINT64 phys, UINT32 bytes, UINT32 cacheMode);

/* Releases the map/descriptor and returns the window to UNMAPPED. Temporary mappings only: a
 * window whose VA outlives this call is exactly the use-after-free this unit exists to stop.
 * The caller must own the window exclusively (no concurrent daguMmioMapOnce()); the state
 * transition happens before the release, so a racing mapOnce sees UNMAPPED and remaps into a
 * fresh set of pointers rather than into the ones being freed. */
VOID daguMmioUnmap(DaguMmioWindow *win);

/* Installs a mapper override. NULL restores the platform default (kernel mapper in a kernel
 * build, "none" on the host). Atomic so a test can swap it while a window is live. */
VOID daguMmioSetMapper(DaguMmioMapperFn mapper);

#if defined(DAGU_MMIO_HOST)
/* Host-test binding: points the window at caller-owned memory and marks it READY. No IOKit, no
 * allocation, no second owner -- the buffer must outlive every access. This is how the suite
 * exercises the whole accessor surface over a fake register file, and how a host-side caller
 * (a console command replaying a capture) reads a register dump. Not available in a kernel
 * build: binding an arbitrary kernel VA to a device window is not a thing a driver may do. */
BOOL daguMmioBindHostWindow(DaguMmioWindow *win, UINT64 phys, VOID *buf, UINT32 bytes);
#endif

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* DAGU_MMIO_H */

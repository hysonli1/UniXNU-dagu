/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Implementation of the mapping half of DaguMmio.h (the accessors, barriers and the one-byte
 * lock are `static inline` in the header and cost nothing at link time).
 *
 *   daguMmioMapOnce()        the three-state, concurrency-safe, idempotent map
 *   daguMmioUnmap()          release map+descriptor, back to UNMAPPED
 *   daguMmioSetMapper()      install/remove a mapper override (host test, alternative platform)
 *   daguMmioBindHostWindow() host only: point a window at caller-owned fake registers
 *
 * Two halves, one flag. Under DAGU_MMIO_KERNEL (which the XNU record's -DKERNEL derives) this
 * file is the only IOKit in the unit: an IOMemoryDescriptor per window plus a mapping into
 * kernel_task with the cache mode the caller asked for. Without it the file is pure C-compatible
 * logic with NO default mapper at all -- a host build must inject one or bind fake registers,
 * which is exactly what makes every accessor path testable on the Mac without a device.
 *
 * The mapping rule a driver keeps getting wrong, made structural here: the map is kept for the
 * window's whole life. A mapping that dies with a probe stack frame means the next register
 * access touches freed kernel VA, and the fault shows up in a different driver. The descriptor
 * is kept too (win->desc) rather than released after the map: IOMemoryMap retains it, but
 * keeping both is what lets daguMmioUnmap() be symmetric and lets a caller hand the descriptor
 * to IOKit code that wants it. One descriptor per register window is not a resource worth
 * optimising.
 *
 * There is no logging here on purpose, same reasoning as DaguRpmh.cpp: this is the shared
 * hardware layer, its callers own the log lines (they know which device and which stream), and
 * staying free of DebugUtil keeps the unit compilable by nothing but clang -- which is what the
 * host test relies on.
 *
 * Zero static constructors: the only file-scope object is g_mapper, a zero-initialised pointer.
 * `nm -a DaguMmio.o` must show no __GLOBAL__sub_I_* and otool must show no
 * __DATA,__mod_init_func slot; package/core/Common/mmio/tests/run-host-tests.sh gates both. */
#include "DaguMmio.h"

#if defined(DAGU_MMIO_KERNEL)
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/task.h> /* kernel_task, for createMappingInTask */
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================================
 * Module state
 * ============================================================================================ */

/* Mapper override installed by daguMmioSetMapper(); NULL means "use the platform default".
 * A single pointer, zero-initialised, so there is no constructor and no boot-order dependency:
 * UsbDagu's earliest probe thread can call daguMmioMapOnce() before any IOKit class exists. */
static DaguMmioMapperFn g_mapper;

/* How long a second caller waits for the thread that won the MAPPING CAS. A real map is a
 * descriptor allocation plus a page-table walk -- microseconds. The bound exists so a mapper
 * that hangs (or a window whose winner was preempted at a very bad moment in a single-CPU
 * bring-up) degrades to "FALSE, try again later" instead of spinning a probe thread forever.
 * 1 M `yield`s is far longer than any real mapping and far shorter than a hang. */
#define DAGU_MMIO_MAP_SPINS 0x100000u

#if defined(DAGU_MMIO_KERNEL)

/* ============================================================================================
 * Kernel mapping: the only IOKit in this unit
 * ============================================================================================ */

/* Cache mode -> IOKit map option. The `default` arm returns INHIBIT, not 0: an out-of-range
 * cacheMode (a caller passing a raw flag word) must still describe device memory. Mapping a
 * register block as cacheable is the fault this unit exists to prevent, so the fallback is the
 * same safe one the enum's zero value already gives. */
static IOOptionBits daguMmioCacheOptions(UINT32 cacheMode)
{
    switch (cacheMode) {
    case DAGU_MMIO_CACHE_WC:
        return static_cast<IOOptionBits>(kIOMapWriteCombineCache);
    case DAGU_MMIO_CACHE_DEFAULT:
        return static_cast<IOOptionBits>(kIOMapDefaultCache);
    case DAGU_MMIO_CACHE_INHIBIT:
    default:
        return static_cast<IOOptionBits>(kIOMapInhibitCache);
    }
}

/* phys -> kernel VA with the requested cache mode. On success win->va/desc/map are set and the
 * descriptor+map are owned by the window (daguMmioUnmap releases them). On failure nothing is
 * left allocated and every field stays NULL. */
static BOOL daguMmioKernelMap(DaguMmioWindow *win, UINT64 phys, UINT32 bytes, UINT32 cacheMode)
{
    IOMemoryDescriptor *desc;
    IOMemoryMap *map;
    volatile UINT8 *va;
    IOOptionBits options;

    /* kIODirectionNone: a register window is not a DMA buffer. Preparing it for a direction
     * would put it through the IOMapper and fail on a device physical address. */
    desc = IOMemoryDescriptor::withPhysicalAddress(static_cast<IOPhysicalAddress>(phys),
                                                   static_cast<IOByteCount>(bytes),
                                                   kIODirectionNone);
    if (desc == nullptr) return FALSE;

    options = static_cast<IOOptionBits>(kIOMapAnywhere | daguMmioCacheOptions(cacheMode));
    map = desc->createMappingInTask(kernel_task, 0, options);
    if (map == nullptr) {
        desc->release();
        return FALSE;
    }

    va = reinterpret_cast<volatile UINT8 *>(map->getVirtualAddress());
    if (va == nullptr) {
        map->release();
        desc->release();
        return FALSE;
    }

    win->desc = reinterpret_cast<VOID *>(desc);
    win->map = reinterpret_cast<VOID *>(map);
    win->va = va;
    return TRUE;
}

#endif /* DAGU_MMIO_KERNEL */

/* The platform default mapper: the kernel one where there is a kernel, otherwise none (a host
 * build must inject a mapper or bind fake registers -- there is no physical address space to
 * map). A function pointer rather than a conditional expression at each use so the state
 * machine below has exactly one shape on both builds. */
static DaguMmioMapperFn daguMmioDefaultMapper(VOID)
{
#if defined(DAGU_MMIO_KERNEL)
    return &daguMmioKernelMap;
#else
    return nullptr;
#endif
}

/* ============================================================================================
 * Public mapping API
 * ============================================================================================ */

VOID daguMmioSetMapper(DaguMmioMapperFn mapper)
{
    /* Release so that a window mapped after this call is guaranteed to see the new mapper; the
     * acquire side is the load in daguMmioMapOnce(). */
    __atomic_store_n(&g_mapper, mapper, __ATOMIC_RELEASE);
}

BOOL daguMmioMapOnce(DaguMmioWindow *win, UINT64 phys, UINT32 bytes, UINT32 cacheMode)
{
    DaguMmioMapperFn mapper;
    UINT32 expected;
    UINT32 spins;
    UINT32 state;

    if (win == nullptr || bytes == 0u) return FALSE;

    for (spins = 0u;; ++spins) {
        state = __atomic_load_n(&win->state, __ATOMIC_ACQUIRE);

        if (state == DAGU_MMIO_STATE_READY) {
            /* Already mapped. Same range: this is the idempotent success path (no second map,
             * no second descriptor). Different range: refuse -- a window is one range for its
             * lifetime, and silently remapping would free the VA every existing user holds. */
            if (win->phys == phys && win->bytes == bytes) return TRUE;
            return FALSE;
        }

        if (state == DAGU_MMIO_STATE_MAPPING) {
            /* Another thread is inside the mapper. Wait for it to publish READY; a bounded spin
             * so a wedged mapper cannot park this thread forever. */
            if (spins >= DAGU_MMIO_MAP_SPINS) return FALSE;
            daguMmioSpinHint();
            continue;
        }

        /* state == UNMAPPED: race to become the one mapper. A lost CAS loops and re-reads the
         * state, which is now either MAPPING (we wait) or READY (we return its result). */
        expected = DAGU_MMIO_STATE_UNMAPPED;
        if (__atomic_compare_exchange_n(&win->state, &expected, DAGU_MMIO_STATE_MAPPING, FALSE,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE) == FALSE) {
            continue;
        }

        /* We are the winner. Clear the outputs first: a mapper that fails halfway must not
         * leave a mixture of its own pointers behind for the next attempt to trip over. */
        win->va = nullptr;
        win->map = nullptr;
        win->desc = nullptr;

        mapper = __atomic_load_n(&g_mapper, __ATOMIC_ACQUIRE);
        if (mapper == nullptr) mapper = daguMmioDefaultMapper();

        if (mapper == nullptr) {
            /* Host build with no mapper installed: not an error to punish, just "cannot map". */
            __atomic_store_n(&win->state, DAGU_MMIO_STATE_UNMAPPED, __ATOMIC_RELEASE);
            return FALSE;
        }

        /* A mapper returning TRUE without setting va is a broken mapper, and accepting it would
         * produce a READY window whose every access is silently dropped by the bounds check.
         * Treat it as the failure it is, and free whatever it did leave behind. */
        if (mapper(win, phys, bytes, cacheMode) == FALSE || win->va == nullptr) {
            win->va = nullptr;
            win->map = nullptr;
            win->desc = nullptr;
            __atomic_store_n(&win->state, DAGU_MMIO_STATE_UNMAPPED, __ATOMIC_RELEASE);
            return FALSE;
        }

        /* Publish the geometry before READY: a reader that observes READY must also observe the
         * fields it is about to use (release store below orders them). */
        win->phys = phys;
        win->bytes = bytes;
        win->flags = cacheMode;
        __atomic_store_n(&win->state, DAGU_MMIO_STATE_READY, __ATOMIC_RELEASE);
        return TRUE;
    }
}

VOID daguMmioUnmap(DaguMmioWindow *win)
{
    VOID *map;
    VOID *desc;
    UINT32 expected;

    if (win == nullptr) return;

    /* Transition first, then release: a racing daguMmioMapOnce() will see UNMAPPED and create a
     * fresh map rather than reuse the pointers this call is about to free. We captured our own
     * pointers before the CAS, so we can never free the racer's. */
    expected = DAGU_MMIO_STATE_READY;
    if (__atomic_compare_exchange_n(&win->state, &expected, DAGU_MMIO_STATE_UNMAPPED, FALSE,
                                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE) == FALSE) {
        return; /* not READY: nothing to release (already unmapped, or never mapped) */
    }

    map = win->map;
    desc = win->desc;

    win->va = nullptr;
    win->map = nullptr;
    win->desc = nullptr;
    win->phys = 0u;
    win->bytes = 0u;
    win->flags = DAGU_MMIO_CACHE_INHIBIT;

#if defined(DAGU_MMIO_KERNEL)
    /* Map first: the map is what owns the VA. The descriptor is independent, so the order does
     * not matter for correctness, but releasing the mapping before the thing it maps keeps a
     * debugger's object graph sane. */
    if (map != nullptr) reinterpret_cast<IOMemoryMap *>(map)->release();
    if (desc != nullptr) reinterpret_cast<IOMemoryDescriptor *>(desc)->release();
#else
    (void)map;
    (void)desc;
#endif
}

#if defined(DAGU_MMIO_HOST)
BOOL daguMmioBindHostWindow(DaguMmioWindow *win, UINT64 phys, VOID *buf, UINT32 bytes)
{
    UINT32 expected;

    if (win == nullptr || buf == nullptr || bytes == 0u) return FALSE;

    /* Same three-state transition as a real map, so a test can bind a window, unmap it and bind
     * it again; and so binding an already-READY window is refused instead of quietly changing
     * the registers underneath its users. */
    expected = DAGU_MMIO_STATE_UNMAPPED;
    if (__atomic_compare_exchange_n(&win->state, &expected, DAGU_MMIO_STATE_MAPPING, FALSE,
                                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE) == FALSE) {
        return FALSE;
    }

    win->phys = phys;
    win->bytes = bytes;
    win->flags = DAGU_MMIO_CACHE_INHIBIT;
    win->desc = nullptr;
    win->map = nullptr;
    win->va = reinterpret_cast<volatile UINT8 *>(buf);
    __atomic_store_n(&win->state, DAGU_MMIO_STATE_READY, __ATOMIC_RELEASE);
    return TRUE;
}
#endif /* DAGU_MMIO_HOST */

#ifdef __cplusplus
} /* extern "C" */
#endif

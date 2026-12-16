/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* The one shared SPMI PMIC arbiter v5 bus for dagu (Xiaomi Pad 5 Pro 12.4, SM8250-AC "kona").
 *
 * Why it exists. Every PMIC consumer in this tree used to map the arbiter itself: Buttons
 * mapped core+cnfg+obsrvr, Sensors/qcom/DaguPmicPower mapped core+cnfg+obsrvr a second time,
 * Power/charging mapped core+cnfg+obsrvr+chnls a third time, Power/rtc mapped core+cnfg+obsrvr
 * a fourth, and UsbDagu mapped a fresh 4 KiB page out of core/cnfg/the observer channel on
 * every single transfer. Four private copies of the same address arithmetic, two private
 * PPID->APID searches, and -- the part that actually showed up on the board -- four readers
 * arming transactions on the same arbiter with no mutual exclusion at all. The observer
 * channel of an APID is shared state: when two of them overlap, one reader's STATUS/DATA
 * belongs to the other reader's command, which is the `perr=4` Buttons and the smb5 mirror
 * produced together. One mapping, one lock, one search removes the whole class.
 *
 * The four windows come from this board's device tree (fdt.dts:4143-4145) and the layout from
 * drivers/spmi/spmi-pmic-arb.c; both are documented, with the cross-check that makes each
 * number load-bearing, in DaguSpmiV5.h. This file adds nothing to that arithmetic -- it
 * contains only the bring-up (package/core/Common/mmio's DaguMmioWindow, one permanent map per
 * window) and the serialisation (one DaguMmioLock, a TAS byte in .bss).
 *
 * Two properties are load-bearing and are gated by tests/run-host-tests.sh:
 *
 *   1. ZERO static constructors. This bus is brought up from UsbDagu's earliest probe thread
 *      and from drivers that run before any IOKit class exists, so a __mod_init_func slot (or
 *      a __GLOBAL__sub_I_*) would be a boot-order bug and not a style issue. Every file-scope
 *      object here is a POD with a constant initialiser: g_bus (zeroed), g_state (zeroed),
 *      g_version (zeroed), g_lock (DAGU_MMIO_LOCK_INIT, i.e. { 0 }) and the four
 *      DaguMmioWindow records (DAGU_MMIO_WINDOW_INIT, all-zero).
 *
 *   2. NO IOKit in this file. The mapping lives in package/core/Common/mmio/DaguMmio.cpp, which is
 *      the one place in this tree that owns "how do I turn a physical window into a VA"; this
 *      file calls daguMmioMapOnce() and declares the two kernel primitives it needs (IODelay,
 *      OSSynchronizeIO) instead of including IOKit. That keeps the unit compilable by nothing
 *      but clang -- which is what lets the host suite link the REAL object and drive it with a
 *      fake register file.
 *
 * Lifetime. The four mappings live for the boot and are never released: the drivers that call
 * this are probed once and poll forever, and a window that is unmapped while a poll thread
 * still holds its base is the kind of fault that shows up in an unrelated driver. A failed
 * bring-up leaves the shared state at ABSENT, so a retry does not re-map half a bus, and a
 * caller gets NULL instead of a partially filled DaguSpmiV5Bus.
 */
#include "DaguSpmiV5.h"

/* Relative include so this unit compiles with the include lists every consumer script already
 * passes (-I package/core/Common); DaguMmio.h itself pulls in "types.h" the same way. */
#include "mmio/DaguMmio.h"

#if defined(DAGU_SPMI_V5_KERNEL)
/* The two kernel primitives this file uses, declared rather than included: including
 * <IOKit/IOLib.h> here would put IOKit in the bottom layer for two calls, and the file has no
 * other kernel-only dependency (the mapping half is DaguMmio.cpp's). Signatures are IOKit's. */
extern "C" {
VOID IODelay(UINT32 microseconds);
VOID OSSynchronizeIO(VOID);
}
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================================
 * Shared state
 * ============================================================================================ */

/* The one bus. POD, zero-initialised by the loader: no constructor, no boot-order dependency. */
static DaguSpmiV5Bus g_bus;

/* 0 IDLE -> 1 CLAIMING -> 2 READY, or 3 ABSENT when the bring-up refused. The claim CAS is what
 * makes a second caller (another CPU, or the console racing the board glue) wait for the first
 * one's verdict instead of repeating the four maps. */
#define DAGU_SPMI_V5_SHARED_IDLE 0u
#define DAGU_SPMI_V5_SHARED_CLAIMING 1u
#define DAGU_SPMI_V5_SHARED_READY 2u
#define DAGU_SPMI_V5_SHARED_ABSENT 3u

/* How long a loser waits for the winner's verdict. A real bring-up is four descriptor
 * allocations, so this bound only exists so a wedged mapper degrades to "no bus yet" instead
 * of parking a probe thread forever. */
#define DAGU_SPMI_V5_SHARED_SPINS 0x100000u

static volatile UINT32 g_state; /* DAGU_SPMI_V5_SHARED_* */
static UINT32 g_version;        /* arbiter version the bring-up read, 0 until READY */

/* The bus's transaction lock. One byte of .bss, no IOLockAlloc: this is taken from threads that
 * run before the IOWorkLoop exists, and it only ever wraps a register transaction (arm, poll,
 * read), so a spin is the right shape. */
static DaguMmioLock g_lock = DAGU_MMIO_LOCK_INIT;

#if defined(DAGU_SPMI_V5_KERNEL)
/* The four windows. DaguMmioWindow is a POD whose all-zero value is a valid UNMAPPED window, so
 * DAGU_MMIO_WINDOW_INIT is a constant initialiser and not a static constructor. */
static DaguMmioWindow g_coreWindow = DAGU_MMIO_WINDOW_INIT;
static DaguMmioWindow g_chnlsWindow = DAGU_MMIO_WINDOW_INIT;
static DaguMmioWindow g_obsrvrWindow = DAGU_MMIO_WINDOW_INIT;
static DaguMmioWindow g_cnfgWindow = DAGU_MMIO_WINDOW_INIT;
#endif /* DAGU_SPMI_V5_KERNEL */

/* ============================================================================================
 * MMIO + lock callbacks
 *
 * The lock pair is built for both halves: the kernel's shared bus installs it, and a host test
 * can install the very same pair on a fake bus to prove the balance is right without a kernel.
 * ============================================================================================ */

static VOID daguSpmiV5SharedLock(VOID *context)
{
    (VOID)context;
    daguMmioLockAcquire(&g_lock);
}

static VOID daguSpmiV5SharedUnlock(VOID *context)
{
    (VOID)context;
    daguMmioLockRelease(&g_lock);
}

#if defined(DAGU_SPMI_V5_KERNEL)

/* The windows are mapped kIOMapInhibitCache, so a plain volatile access IS the register access:
 * the compiler must not fold two STATUS polls into one, and a read must not be served from a
 * cache line left over from a previous transaction. */
static UINT32 daguSpmiV5SharedRead32(VOID *context, ADDRESS address)
{
    (VOID)context;
    return *ADDR_TO_PTR(address, volatile UINT32);
}

static VOID daguSpmiV5SharedWrite32(VOID *context, ADDRESS address, UINT32 value)
{
    (VOID)context;
    *ADDR_TO_PTR(address, volatile UINT32) = value;
}

static VOID daguSpmiV5SharedUDelay(VOID *context, UINT32 microseconds)
{
    (VOID)context;
    IODelay(microseconds);
}

/* Called after the command write (and, for a write, after the data hits the FIFO) so the posted
 * register write is visible to the arbiter before the first STATUS poll -- exactly where the
 * kernel's arbiter driver puts OSSynchronizeIO(). */
static VOID daguSpmiV5SharedFence(VOID *context)
{
    (VOID)context;
    OSSynchronizeIO();
}

/* Map core, obsrvr, cnfg and chnls, once, permanently, and validate the arbiter.
 *
 * core and obsrvr are required: without them there is nothing to read. cnfg is optional (it only
 * sharpens which of several APIDs for one PPID this EE owns) and chnls is optional too (a
 * read-only board still gets every observer read; a write is refused later by the header's
 * gate, which is a better failure than a missing mapping). Both remain mapped for the boot, so
 * the only cost of a failed optional window is a degraded capability, not a retry path. */
static BOOL daguSpmiV5SharedBringUp(VOID)
{
    BOOL haveChnls;
    BOOL ok;

    if (!daguMmioMapOnce(&g_coreWindow, DAGU_SPMI_V5_CORE_BASE, (UINT32)DAGU_SPMI_V5_CORE_BYTES,
                         DAGU_MMIO_CACHE_INHIBIT)) {
        return FALSE;
    }
    if (!daguMmioMapOnce(&g_obsrvrWindow, DAGU_SPMI_V5_OBSRVR_BASE,
                         (UINT32)DAGU_SPMI_V5_OBSRVR_BYTES, DAGU_MMIO_CACHE_INHIBIT)) {
        return FALSE;
    }
    (VOID)daguMmioMapOnce(&g_cnfgWindow, DAGU_SPMI_V5_CNFG_BASE, (UINT32)DAGU_SPMI_V5_CNFG_BYTES,
                          DAGU_MMIO_CACHE_INHIBIT);
    haveChnls = daguMmioMapOnce(&g_chnlsWindow, DAGU_SPMI_V5_CHNLS_BASE,
                                (UINT32)DAGU_SPMI_V5_CHNLS_BYTES, DAGU_MMIO_CACHE_INHIBIT);

    daguSpmiV5BusReset(&g_bus);
    g_bus.core = PTR_TO_ADDR(g_coreWindow.va);
    g_bus.obsrvr = PTR_TO_ADDR(g_obsrvrWindow.va);
    g_bus.cnfg = daguMmioIsReady(&g_cnfgWindow) ? PTR_TO_ADDR(g_cnfgWindow.va) : (ADDRESS)0;
    g_bus.chnls = haveChnls ? PTR_TO_ADDR(g_chnlsWindow.va) : (ADDRESS)0;
    g_bus.read32 = daguSpmiV5SharedRead32;
    g_bus.write32 = daguSpmiV5SharedWrite32;
    g_bus.udelay = daguSpmiV5SharedUDelay;
    g_bus.fence = daguSpmiV5SharedFence;
    /* Every command path on this bus takes the pair, so the four PMIC consumers that share it
     * can no longer interleave a command with somebody else's STATUS poll. */
    g_bus.lock = daguSpmiV5SharedLock;
    g_bus.unlock = daguSpmiV5SharedUnlock;
    g_bus.ee = DAGU_SPMI_V5_EE_AP;

    /* The header refuses a non-v5 arbiter (its offsets and 27-bit command only hold for v5) and a
     * mapped-APID count it cannot walk. A bus that fails either is never published: a caller
     * gets NULL, not a struct whose every read would be refused. */
    ok = daguSpmiV5ReadVersion(&g_bus, &g_version);
    if (ok) {
        ok = daguSpmiV5RefreshApidCount(&g_bus);
    }
    if (!ok) {
        g_version = 0U;
        daguSpmiV5BusReset(&g_bus);
        return FALSE;
    }
    return TRUE;
}

#endif /* DAGU_SPMI_V5_KERNEL */

/* ============================================================================================
 * Public API
 * ============================================================================================ */

DaguSpmiV5Bus *daguSpmiV5SharedBus(VOID)
{
    UINT32 state = __atomic_load_n(&g_state, __ATOMIC_ACQUIRE);

    if (state == DAGU_SPMI_V5_SHARED_READY) {
        return &g_bus;
    }

#if defined(DAGU_SPMI_V5_KERNEL)
    if (state == DAGU_SPMI_V5_SHARED_ABSENT) {
        return NULL;
    }

    {
        UINT32 expected = (UINT32)DAGU_SPMI_V5_SHARED_IDLE;
        UINT32 spins;

        if (__atomic_compare_exchange_n(&g_state, &expected, (UINT32)DAGU_SPMI_V5_SHARED_CLAIMING,
                                        FALSE, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE) == FALSE) {
            /* Another thread is inside the bring-up (or it already finished between the load
             * above and here). Wait for its verdict instead of repeating four mappings. */
            for (spins = 0U; spins < (UINT32)DAGU_SPMI_V5_SHARED_SPINS; spins++) {
                state = __atomic_load_n(&g_state, __ATOMIC_ACQUIRE);
                if (state == DAGU_SPMI_V5_SHARED_READY) {
                    return &g_bus;
                }
                if (state == DAGU_SPMI_V5_SHARED_ABSENT) {
                    return NULL;
                }
                daguMmioSpinHint();
            }
            return NULL;
        }
    }

    if (daguSpmiV5SharedBringUp()) {
        __atomic_store_n(&g_state, (UINT32)DAGU_SPMI_V5_SHARED_READY, __ATOMIC_RELEASE);
        return &g_bus;
    }
    __atomic_store_n(&g_state, (UINT32)DAGU_SPMI_V5_SHARED_ABSENT, __ATOMIC_RELEASE);
    return NULL;
#else
    /* Host build: there is no physical address space to map and no default mapper, so the only
     * way in is daguSpmiV5SharedBindHost() below. That is what lets the suite drive this exact
     * object -- including the real lock pair -- against a fake register file. */
    return NULL;
#endif
}

BOOL daguSpmiV5SharedReady(VOID)
{
    return (__atomic_load_n(&g_state, __ATOMIC_ACQUIRE) == (UINT32)DAGU_SPMI_V5_SHARED_READY)
               ? TRUE
               : FALSE;
}

UINT32 daguSpmiV5SharedVersion(VOID)
{
    /* Deliberately does not trigger the bring-up: a caller that only wants to put the number in
     * a log line must not be the one that starts mapping windows. */
    return daguSpmiV5SharedReady() ? g_version : 0U;
}

UINT32 daguSpmiV5SharedApidCount(VOID)
{
    return daguSpmiV5SharedReady() ? g_bus.apidCount : 0U;
}

BOOL daguSpmiV5SharedFindApid(UINT32 ppid, UINT32 *apid, UINT32 *ownerEe)
{
    DaguSpmiV5Bus *bus = daguSpmiV5SharedBus();

    if (apid != NULL) {
        *apid = 0U;
    }
    if (ownerEe != NULL) {
        *ownerEe = DAGU_SPMI_V5_OWNER_UNKNOWN;
    }
    if (bus == NULL) {
        return FALSE;
    }
    return daguSpmiV5FindApid(bus, ppid, apid, ownerEe);
}

#if defined(DAGU_SPMI_V5_HOST)
/* Test-only injection, the same shape package/core/Common/mmio gives a host build: install the bus a
 * test built (fake register file, fake lock) as the shared one and let every accessor above see
 * it. Refused when a bus is already installed, so a test cannot silently replace one mid-run. */
BOOL daguSpmiV5SharedBindHost(DaguSpmiV5Bus *bus)
{
    UINT32 expected = (UINT32)DAGU_SPMI_V5_SHARED_IDLE;

    if (bus == NULL) {
        return FALSE;
    }
    if (__atomic_compare_exchange_n(&g_state, &expected, (UINT32)DAGU_SPMI_V5_SHARED_CLAIMING,
                                    FALSE, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE) == FALSE) {
        return FALSE;
    }
    g_bus = *bus;
    /* The shared bus always carries the transaction lock: a test that supplied its own pair (to
     * count the calls) keeps it, and one that did not gets the board's real pair, so the balance
     * this file promises is the one being exercised. */
    if ((g_bus.lock == NULL) && (g_bus.unlock == NULL)) {
        g_bus.lock = daguSpmiV5SharedLock;
        g_bus.unlock = daguSpmiV5SharedUnlock;
    }
    /* Record the arbiter version and the APID count the same way the kernel bring-up does, so the
     * accessors above answer with what the injected register file actually says. Neither is
     * fatal: a test that only wants the lock balance does not have to fill in "core". */
    {
        UINT32 version = 0U;

        (VOID)daguSpmiV5ReadVersion(&g_bus, &version);
        g_version = version;
        (VOID)daguSpmiV5RefreshApidCount(&g_bus);
    }
    __atomic_store_n(&g_state, (UINT32)DAGU_SPMI_V5_SHARED_READY, __ATOMIC_RELEASE);
    return TRUE;
}

VOID daguSpmiV5SharedBindHostReset(VOID)
{
    daguSpmiV5BusReset(&g_bus);
    g_version = 0U;
    __atomic_store_n(&g_state, (UINT32)DAGU_SPMI_V5_SHARED_IDLE, __ATOMIC_RELEASE);
}
#endif /* DAGU_SPMI_V5_HOST */

#ifdef __cplusplus
} /* extern "C" */
#endif

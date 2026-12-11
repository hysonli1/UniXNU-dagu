// SPDX-License-Identifier: BSD-2-Clause-Patent
// dagu QCA6390 Wi-Fi: the runtime that hands the chip to libDaguAth11kWifi.a.
//
// The decision half (stages, errors, boot arguments, the DMA budget, the console grammar and the
// record) is DaguWifiStack.h; the DMA heap over the Phase B arena is DaguWifiDma.h. This file is the
// order things happen in, and the order is the safety property.
//
//   1. gate      Phase A's and Phase B's *records* must say what ath11k needs: L0 with 0x110117CB,
//                and a private translating stage-1 bank whose window starts at 0xA0000000 with at
//                least 32 MiB behind it. Nothing is mapped or written before that.
//   2. refuse    a boot that already ran `wifi.phasec` (AMSS in mission mode) or `wifi.phasec2`
//                (WLFW QMI client on channels 20/21). ath11k loads its own firmware and registers
//                its own QRTR client; doing either twice produces a chip that answers config space
//                and never reports WMI_READY. The two paths are exclusive per boot.
//   3. maps      DBI (0x60000000, 4 KiB) for the MSI status register, config space (0x60100000, the
//                iATU region 0 target the endpoint answers on) and BAR0 (0x61000000, 2 MiB) for
//                MHI/BHI/DP. All three uncached.
//   4. heap      the Phase B arena minus its last 4 KiB (Phase B's MSI sink) becomes ath11k's DMA
//                heap. Every `dma_alloc` returns an IOVA inside 0xA0000000.. and a CPU pointer into
//                the matching segment; every `dma_sync` turns an IOVA back into a *physical* address
//                and sweeps `dc civac` over it, because the stage-1 map is not the identity map.
//   5. platform  the seventeen callbacks of `struct lx_platform` (see nw_abi.h), then the ten fields
//                of `struct nw_board`: BAR0, device id, MSI capability offset, the config-space
//                accessors, and the MSI target (Phase B's sink, addressed by IOVA).
//   6. control   org.unixnu.wifi.control is registered before the library starts, so a boot that
//                starts the stack automatically is still reachable by the supplicant.
//   7. start     `nw_wifi_start()` -- the library does MHI, BHI, AMSS, QMI WLFW, WMI. From here on
//                no register in this file is written except the MSI status read/clear.
//   8. run       one worker thread owns the library: step, poll, wait. When the library reports a
//                MAC, en0 is published (DaguWifiNet.cpp) and Settings can see the interface.
//
// The one hardware detail that is easy to get wrong and fatal: `dc civac` takes a *physical* address.
// The chip's addresses are IOVAs and the CPU's pointers are kernel virtual, so this file keeps the
// mapping in one place (DaguWifiDmaHeap: segPa[], segVa[], dmaBase) and every cache operation goes
// segPa -> phystokv -> dc civac, page aligned, exactly as Phase B and Phase C-2 already do.
#include "DaguWifiStack.h"

// The DesignWare MSI registers inside the endpoint's BAR0. Only the status register is read on an
// interrupt (the vector number is the bit; the write back clears it), the other four are the master
// side of the same interface and are armed once, at start.
#define DAGU_WIFI_STACK_MSI_ADDR_LO   ((UINT32)0x0820u)
#define DAGU_WIFI_STACK_MSI_ADDR_HI   ((UINT32)0x0824u)
#define DAGU_WIFI_STACK_MSI_ENABLE    ((UINT32)0x0828u)
#define DAGU_WIFI_STACK_MSI_MASK      ((UINT32)0x082Cu)
#define DAGU_WIFI_STACK_MSI_STATUS    ((UINT32)0x0830u)

// The endpoint's config-space command register. `BUS_MASTER` is the one bit nobody else will set on
// this path: Phase B deliberately leaves it clear (it is Phase C-1's C1-1 that opens it, and the
// runtime never runs C-1), while the library's `pci_set_master()`/`pci_enable_device()` are no-ops in
// its shim. A handover that forgot this bit is the `v73` signature exactly -- `bhi_st=0xffffffff`
// with config space still answering -- because the PBL may write its doorbell but not fetch the SBL
// image. So this runtime owns the gate: it opens it once before the handover and re-asserts it on
// every command-register write the library makes (its own reset clears the register, and the shim's
// no-op `pci_set_master()` would never put the bit back).
#define DAGU_WIFI_STACK_CFG_COMMAND   ((UINT32)0x0004u)
#define DAGU_WIFI_STACK_CMD_MEM_SPACE BIT(1)
#define DAGU_WIFI_STACK_CMD_BUS_MASTER BIT(2)
#define DAGU_WIFI_STACK_CMD_REQUIRED \
    (DAGU_WIFI_STACK_CMD_MEM_SPACE | DAGU_WIFI_STACK_CMD_BUS_MASTER)

#if !defined(DAGU_WIFI_HOSTED)

#include "DebugUtil/DebugUtil.h"

#include "DaguWifiAbi.h"
#include "DaguWifiBoard.h"
#include "DaguWifiDma.h"
#include "DaguWifiFirmware.h"
#include "DaguWifiPhaseA.h"
#include "DaguWifiPhaseC.h"
#include "DaguWifiPhaseC2.h"

#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IORegistryEntry.h>
#include <libkern/c++/OSData.h>
#include <pexpert/pexpert.h>
#include <string.h>
#include <sys/errno.h>
#include <sys/kern_control.h>
#include <sys/kpi_mbuf.h>
#include <sys/socket.h>

// The two preemption hooks are XNU exports without a header the kernel build exposes to a kext, so
// they are declared here (package/Bluetooth and DaguWifiPhaseA.cpp do the same); weak, because a
// kernel built without them must refuse the callback rather than panic in it.
extern "C" INTN _disable_preemption(VOID) __attribute__((weak_import));
extern "C" VOID _enable_preemption(VOID) __attribute__((weak_import));

// XNU pmap symbols: phystokv() is the kernel's linear alias of [gPhysBase, gPhysBase + gPhysSize),
// and outside that range there is no alias to clean (the page is device memory, mapped uncached).
extern "C" UINTN phystokv(UINT64 pa);
extern "C" UINT64 gPhysBase;
extern "C" UINT64 gPhysSize;

// Two kernel services this file needs: `clear_wait` pairs with the assert/block sequence in
// stackWait(), and the yield keeps a busy slice from starving the rest of the machine. The
// declaration below must match the kernel's own prototype exactly -- kern_return_t, two arguments
// (sched_prim.h:599), not the VOID spelling the reference board's wrapper used:
//   * the real kernel build sees sched_prim.h through the IOKit headers, and a redeclaration with a
//     different return type is a hard error ("differ only in their return type cannot be overloaded");
//   * the host XNU-header type check does not pull sched_prim.h in, so dropping the declaration
//     entirely leaves clear_wait undeclared there.
// An identical redeclaration satisfies both. `thread_yield_to_preemption` has no prototype in any
// header, so it is declared here in its only spelling.
extern "C" kern_return_t clear_wait(thread_t thread, wait_result_t result);
extern "C" VOID thread_yield_to_preemption(VOID);

// armcpu's SPI wiring (the same declaration package/Bluetooth/DaguBtIrqTransport.cpp uses for SE6):
// weak, so a kernel built without the helper refuses the attach instead of panicking, and `false` is
// level-high, which is what a PCIe MSI line is.
extern "C" IOReturn armcpu_spi_attach(UINT32 intid, bool edge, VOID (*handler)(VOID *),
                                      VOID *context, UINT32 *readback, UINT64 *router)
    __attribute__((weak_import));

// DaguWifiNet.cpp. Weak for the same reason as the library's entry points: a build that leaves the
// network half out must still boot and still answer `wifi.stack` -- with en0=0.
extern "C" VOID dagu_wifi_net_start(const UINT8 mac[6]) __attribute__((weak_import));
extern "C" VOID dagu_wifi_net_publish_identity(VOID) __attribute__((weak_import));

namespace {

// ---------------------------------------------------------------------------------------------
// State. One struct in .bss: no constructor, no allocation, nothing that can fail before the gate.

constexpr UINT32 kLogRing = 32u;
constexpr UINT32 kLogLine = 128u;

struct StackState {
    DaguWifiStackRecord rec;
    DaguWifiDmaHeap heap;
    IOMemoryMap *dbiMap;
    IOMemoryMap *cfgMap;
    IOMemoryMap *barMap;
    IOMemoryMap *arenaWcMap[DAGU_WIFI_ARENA_SEG_COUNT];
    volatile UINT32 *dbi;      // DBI window (MSI status/enable)
    volatile UINT32 *cfg;      // endpoint config space
    volatile UINT32 *bar;      // BAR0 (MHI/BHI/DP; the library reads it, this file only publishes it)
    // `nw_board.map_phys` exists because the shim's `lx_ioremap()` has to answer *some* mapping for a
    // physical range; without it the shim falls back to using the physical address as a pointer, which
    // on this board is a fault rather than a mapping. Nothing on the QCA6390 path needs it (BAR0 comes
    // through `pci_iomap`, and no ath11k PCI/core path calls ioremap), so the table is small and a
    // request beyond it answers nullptr -- a probe that fails loudly instead of a wild pointer.
    struct PassMap { UINT64 pa; UINT32 bytes; IOMemoryMap *map; } passMap[4];
    UINT32 passMaps;
    UINT32 cfgLen;
    UINT32 barLen;
    UINT32 pcieCap;
    UINT32 msiCap;
    UINT32 msiSinkDma;
    UINT32 startMs;
    UINT32 firstLogMs;
    volatile UINT32 logCount;
    CHAR8 logs[kLogRing][kLogLine];
    volatile UINT32 wake;
    volatile UINT32 pending;
    volatile UINT32 msiSeen;
    thread_t worker;
};

StackState gStack;

// The control channel's single client: a pointer plus an IOLock, because the transport callbacks may
// run on any thread and the client is replaced only on connect/disconnect.
struct ControlClient {
    UINT64 session;
    UINT32 unit;
};

kern_ctl_ref gControlRef;
IOLock *gControlLock;
ControlClient *gControlClient;

// ---------------------------------------------------------------------------------------------
// Small helpers. No snprintf anywhere on the interrupt path: `stackLog` formats by hand so a log call
// can never be the thing that faults inside a handler.

UINT64 nowNs(VOID)
{
    UINT64 ns = 0u;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns;
}

UINT64 bootNs(VOID)
{
    UINT64 ns = 0u;
    absolutetime_to_nanoseconds(mach_continuous_time(), &ns);
    return ns;
}

UINT64 nowMs(VOID)
{
    return nowNs() / 1000000ULL;
}

BOOL streq(const CHAR8 *a, const CHAR8 *b)
{
    if ((a == nullptr) || (b == nullptr)) {
        return false;
    }
    UINTN i = 0u;
    while (b[i] != '\0') {
        if (a[i] != b[i]) {
            return false;
        }
        i++;
    }
    return a[i] == '\0';
}

VOID copyText(CHAR8 *out, UINTN cap, const CHAR8 *text)
{
    if ((out == nullptr) || (cap == 0u)) {
        return;
    }
    UINTN i = 0u;
    while ((text != nullptr) && (text[i] != '\0') && (i + 1u < cap)) {
        out[i] = text[i];
        i++;
    }
    out[i] = '\0';
}

VOID openStackLogBits(VOID)
{
    constexpr UINT64 kOwn = DEBUGUTIL_SUB_BIT(WIFI_CORE);
    constexpr UINT32 kLevels = MASK_I | MASK_W | MASK_E;
    for (UINT32 lvl = LVL_V; lvl < LVL_COUNT; lvl++) {
        if ((kLevels & (1u << lvl)) == 0u) {
            continue;
        }
        const LevelIdx level = static_cast<LevelIdx>(lvl);
        DebugUtil::SetMask(TAG_WIFI, level, DebugUtil::GetMask(TAG_WIFI, level) | kOwn);
    }
    DebugUtil::ApplyBootArgs(TAG_WIFI, MASK_ALL);
}

// The `pLog` callback of the platform table. Levels 0..6 are the library's own grading (0 fatal ..
// 6 trace); the ring keeps the last 32 lines for `wifi.stack`, and the console gets the level.
VOID stackLog(int level, const CHAR8 *line)
{
    if ((line == nullptr) || (line[0] == '\0')) {
        return;
    }
    const UINT32 now = (UINT32)nowMs();
    if (gStack.firstLogMs == 0u) {
        gStack.firstLogMs = now;
    }
    const UINT32 idx = __atomic_fetch_add(&gStack.logCount, 1u, __ATOMIC_RELAXED) % kLogRing;
    CHAR8 *slot = gStack.logs[idx];
    UINT32 at = 0u;
    slot[at++] = '[';
    CHAR8 digits[12];
    UINT32 n = 0u;
    UINT32 v = now - gStack.firstLogMs;
    do {
        digits[n] = (CHAR8)('0' + (v % 10u));
        v /= 10u;
        n++;
    } while ((v != 0u) && (n < sizeof(digits)));
    while ((n > 0u) && (at + 3u < kLogLine)) {
        n--;
        slot[at++] = digits[n];
    }
    if (at + 3u < kLogLine) {
        slot[at++] = ']';
        slot[at++] = ' ';
        slot[at++] = (level >= 0 && level <= 9) ? (CHAR8)('0' + level) : (CHAR8)'?';
    }
    if (at + 1u < kLogLine) {
        slot[at++] = ' ';
    }
    for (const CHAR8 *c = line; (*c != '\0') && (at + 1u < kLogLine); c++) {
        slot[at++] = *c;
    }
    slot[at] = '\0';

    if (level <= 3) {
        LOG_ERROR(TAG_WIFI, WIFI_CORE, "ath11k %s\n", slot);
    } else if (level <= 5) {
        LOG_INFO(TAG_WIFI, WIFI_CORE, "ath11k %s\n", slot);
    } else {
        LOG_DEBUG(TAG_WIFI, WIFI_CORE, "ath11k %s\n", slot);
    }
}

VOID stackHalt(VOID)
{
    for (;;) {
        IOSleep(1000);
    }
}

VOID stackSleepMs(unsigned ms)
{
    IOSleep(ms);
}

VOID stackBusyDelayUs(unsigned us)
{
    IODelay(us);
}

VOID stackPreemptDisable(VOID)
{
    if (&_disable_preemption) {
        (void)_disable_preemption();
    }
}

VOID stackPreemptEnable(VOID)
{
    if (&_enable_preemption) {
        _enable_preemption();
    }
}

// ---------------------------------------------------------------------------------------------
// MMIO. Idempotent: a retried start reuses the mapping rather than leaking one.

BOOL mapWindow(IOMemoryMap **token, volatile UINT32 **base, UINT64 pa, UINT32 len)
{
    if ((token == nullptr) || (base == nullptr) || (len == 0u)) {
        return false;
    }
    if (*token != nullptr) {
        return *base != nullptr;
    }
    IODeviceMemory *mem = IODeviceMemory::withRange((IOPhysicalAddress)pa, (IOByteCount)len);
    if (mem == nullptr) {
        return false;
    }
    IOMemoryMap *mapping = mem->map(kIOMapAnywhere | kIOMapInhibitCache);
    mem->release();
    if (mapping == nullptr) {
        return false;
    }
    volatile UINT32 *va = (volatile UINT32 *)mapping->getVirtualAddress();
    if (va == nullptr) {
        mapping->release();
        return false;
    }
    *token = mapping;
    *base = va;
    return true;
}

// The `map_phys` callback: uncached, bounded, idempotent. Returning the same mapping for a repeated
// (pa, bytes) keeps a retried probe from leaking an IOMemoryMap.
VOID *platformMapPhys(UINT64 pa, size_t n)
{
    if ((pa == 0u) || (n == 0u) || (n > 0xFFFFFFFFu)) {
        return nullptr;
    }
    for (UINT32 i = 0u; i < gStack.passMaps; i++) {
        if ((gStack.passMap[i].pa == pa) && (gStack.passMap[i].bytes == (UINT32)n)) {
            return (VOID *)gStack.passMap[i].map->getVirtualAddress();
        }
    }
    if (gStack.passMaps >= (UINT32)(sizeof(gStack.passMap) / sizeof(gStack.passMap[0]))) {
        LOG_ERROR(TAG_WIFI, WIFI_CORE, "wifi: map_phys table full at 0x%llx/%u\n",
                  (unsigned long long)pa, (UINT32)n);
        return nullptr;
    }
    IOMemoryMap **token = &gStack.passMap[gStack.passMaps].map;
    volatile UINT32 *va = nullptr;
    if (!mapWindow(token, &va, pa, (UINT32)n)) {
        return nullptr;
    }
    gStack.passMap[gStack.passMaps].pa = pa;
    gStack.passMap[gStack.passMaps].bytes = (UINT32)n;
    gStack.passMaps++;
    return (VOID *)va;
}

inline UINT32 regRead(volatile UINT32 *base, UINT32 offset)
{
    return (base == nullptr) ? 0u : base[offset / 4u];
}

inline VOID regWrite(volatile UINT32 *base, UINT32 offset, UINT32 value)
{
    if (base != nullptr) {
        base[offset / 4u] = value;
    }
}

// ---------------------------------------------------------------------------------------------
// Endpoint config space. Offsets with bit 31 set are inside the PCIe capability -- the same
// convention j716f's pCfgRead uses, so a capability-relative read is spelled the same on both boards
// and the library's `nw_board.cfg_read(0x80000000 | rel, ...)` means what it says.

INT32 cfgRead(int off, int size, UINT32 *out)
{
    if ((out == nullptr) || (gStack.cfg == nullptr)) {
        return -1;
    }
    UINT32 o = (UINT32)off;
    if ((o & 0x80000000u) != 0u) {
        if (gStack.pcieCap == 0u) {
            return -1;
        }
        o = gStack.pcieCap + (o & 0x7FFFFFFFu);
    }
    if ((o + 4u) > gStack.cfgLen) {
        return -1;
    }
    UINT32 word = gStack.cfg[(o & ~3u) / 4u];
    if ((o == DAGU_WIFI_STACK_CFG_COMMAND) && (size == 4)) {
        // What the endpoint will actually answer: the guard below keeps these two bits set, so a
        // reader (the library's own `pci_read_config_dword(PCI_COMMAND)` after its reset) must not be
        // told otherwise and then conclude it is not the bus master.
        word |= DAGU_WIFI_STACK_CMD_REQUIRED;
    }
    switch (size) {
    case 4:
        *out = word;
        break;
    case 2:
        *out = (word >> ((o & 2u) * 8u)) & 0xFFFFu;
        break;
    case 1:
        *out = (word >> ((o & 3u) * 8u)) & 0xFFu;
        break;
    default:
        return -1;
    }
    return 0;
}

INT32 cfgWrite(int off, int size, UINT32 value)
{
    if (gStack.cfg == nullptr) {
        return -1;
    }
    UINT32 o = (UINT32)off;
    if ((o & 0x80000000u) != 0u) {
        if (gStack.pcieCap == 0u) {
            return -1;
        }
        o = gStack.pcieCap + (o & 0x7FFFFFFFu);
    }
    if ((o + 4u) > gStack.cfgLen) {
        return -1;
    }
    if ((o == DAGU_WIFI_STACK_CFG_COMMAND) && (size == 4)) {
        // The one write this layer edits. Everything the library does to the command register (its
        // reset handler clearing MEM_SPACE, a probe writing back what it read) leaves the endpoint
        // able to master afterwards; without this the handover would succeed and every DMA would be a
        // silent drop.
        value |= DAGU_WIFI_STACK_CMD_REQUIRED;
        gStack.cfg[o / 4u] = value;
        gStack.rec.epCommand = value & 0xFFFFu;
        return 0;
    }
    if (size == 4) {
        gStack.cfg[o / 4u] = value;
        return 0;
    }
    const UINT32 shift = (size == 2) ? ((o & 2u) * 8u) : ((o & 3u) * 8u);
    const UINT32 mask = ((size == 2) ? 0xFFFFu : 0xFFu) << shift;
    volatile UINT32 *slot = &gStack.cfg[(o & ~3u) / 4u];
    *slot = (*slot & ~mask) | ((value << shift) & mask);
    return 0;
}

// One walk of the capability chain: the PCIe capability (whose ASPM control the library turns off
// after the chip's own reset) and the MSI capability (whose offset and vector count it programs).
BOOL findCaps(VOID)
{
    UINT32 cap = 0u;
    if (cfgRead(0x34, 1, &cap)) {
        return false;
    }
    cap &= 0xFFu;
    for (UINT32 guard = 0u; (cap >= DAGU_WIFI_CFG_FIRST_CAP) && (guard < DAGU_WIFI_MSI_CAP_WALK_GUARD);
         guard++) {
        UINT32 word = 0u;
        if (cfgRead((int)cap, 4, &word)) {
            return false;
        }
        const UINT32 id = word & 0xFFu;
        if (id == DAGU_WIFI_PCIE_CAP_ID) {
            gStack.pcieCap = cap;
        } else if (id == DAGU_WIFI_MSI_CAP_ID) {
            gStack.msiCap = cap;
        }
        cap = (word >> 8) & 0xFFu;
    }
    return gStack.msiCap != 0u;
}

// ---------------------------------------------------------------------------------------------
// MSI. Phase B pointed the endpoint's capability at the arena's last 4 KiB; the library re-arms it
// itself after its global reset through msi_target(), and the vector it raises is the bit this
// handler drains out of the core's status register.

INT32 msiTarget(UINT32 *lo, UINT32 *hi, UINT32 *data)
{
    if ((lo == nullptr) || (hi == nullptr) || (data == nullptr)) {
        return -1;
    }
    *lo = (UINT32)(gStack.msiSinkDma & 0xFFFFFFFFu);
    *hi = 0u;   // the sink is inside the 32-bit window Phase B chose
    *data = 0u;
    return 0;
}

VOID stackWake(VOID)
{
    __atomic_store_n(&gStack.wake, 1u, __ATOMIC_RELEASE);
    thread_wakeup((event_t)&gStack.wake);
}

VOID msiIsr(VOID *)
{
    volatile UINT32 *dbi = gStack.dbi;
    if (dbi == nullptr) {
        return;
    }
    const UINT32 status = regRead(dbi, DAGU_WIFI_STACK_MSI_STATUS);
    if (status != 0u) {
        regWrite(dbi, DAGU_WIFI_STACK_MSI_STATUS, status);   // write one to clear
    }
    static UINT32 emptyCount = 0u;
    emptyCount = (status != 0u) ? 0u : (emptyCount + 1u);
    if (emptyCount > 100000u) {
        regWrite(dbi, DAGU_WIFI_STACK_MSI_ENABLE, 0u);
        gStack.rec.msiAttached = 0u;
    }
    __atomic_fetch_add(&gStack.msiSeen, 1u, __ATOMIC_RELAXED);
    __atomic_fetch_or(&gStack.rec.irqBits, status, __ATOMIC_RELAXED);
    __atomic_fetch_or(&gStack.pending, status, __ATOMIC_RELEASE);
    __atomic_fetch_add(&gStack.rec.irqCount, 1u, __ATOMIC_RELAXED);
    stackWake();
}

INT32 msiAttach(VOID)
{
    if (gStack.rec.pollOnly != 0u) {
        return -1;
    }
    if (!&armcpu_spi_attach || (gStack.dbi == nullptr)) {
        return -1;
    }
    regWrite(gStack.dbi, DAGU_WIFI_STACK_MSI_ADDR_LO, gStack.msiSinkDma);
    regWrite(gStack.dbi, DAGU_WIFI_STACK_MSI_ADDR_HI, 0u);
    regWrite(gStack.dbi, DAGU_WIFI_STACK_MSI_MASK, 0u);
    regWrite(gStack.dbi, DAGU_WIFI_STACK_MSI_ENABLE, 0xFFFFFFFFu);
    __asm__ volatile("dsb sy" ::: "memory");
    UINT32 readback = 0u;
    UINT64 router = 0u;
    const IOReturn rc = armcpu_spi_attach(DAGU_WIFI_STACK_MSI_INTID_BASE, false, msiIsr, nullptr,
                                          &readback, &router);
    if (rc != kIOReturnSuccess) {
        gStack.rec.msiAttached = 0u;
        LOG_ERROR(TAG_WIFI, WIFI_CORE,
                  "wifi: MSI attach refused rc=0x%x; polling instead\n", (UINT32)rc);
        return -1;
    }
    gStack.rec.msiAttached = 1u;
    return 0;
}

// The board poll the library calls from inside its own waits: hand it the vectors the handler
// latched, then let it dispatch.
VOID stackPoll(VOID)
{
    nw_wifi_irq_mode((gStack.rec.msiAttached != 0u) ? 1 : 0);
    const UINT32 pending = __atomic_exchange_n(&gStack.pending, 0u, __ATOMIC_ACQ_REL);
    if (pending != 0u) {
        nw_wifi_irq_pending(pending);
    }
    nw_wifi_poll();
}

// ---------------------------------------------------------------------------------------------
// DMA.

// `dc civac` over one physically contiguous, page aligned range -- the sequence DaguWifiPhaseB.cpp's
// kernelFlush() documents (and the one the phase-C-1 bring-up proved on this chip).
VOID flushRange(UINT64 pa, UINT32 bytes)
{
    if ((pa == 0u) || (bytes == 0u) || ((pa & (UINT64)(DAGU_WIFI_PT_PAGE_BYTES - 1u)) != 0u)) {
        return;
    }
    UINT64 ctr = 0u;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const UINTN line = (UINTN)4u << ((UINT32)(ctr >> 16) & 15u);
    if ((line == 0u) || (line > (UINTN)DAGU_WIFI_PT_PAGE_BYTES)) {
        return;
    }
    for (UINT64 off = 0u; off < (UINT64)bytes; off += (UINT64)DAGU_WIFI_PT_PAGE_BYTES) {
        const UINT64 page = pa + off;
        if ((page < gPhysBase) || ((page - gPhysBase) >= gPhysSize)) {
            continue;
        }
        const ADDRESS alias = (ADDRESS)phystokv(page);
        if (alias == 0u) {
            continue;
        }
        for (ADDRESS at = alias; at < alias + (ADDRESS)DAGU_WIFI_PT_PAGE_BYTES; at += line) {
            __asm__ volatile("dc civac, %0" ::"r"(at) : "memory");
        }
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

// Zero a block through its own segments: a spanning block has no single pointer, and the firmware DDR
// pieces ath11k asks for are exactly the ones that span.
VOID heapZero(UINT32 off, UINT32 bytes)
{
    UINT32 at = off;
    const UINT32 end = off + bytes;
    while (at < end) {
        const UINT32 seg = daguWifiDmaSegOf(&gStack.heap, at);
        const UINT32 segStart = seg * gStack.heap.segBytes;
        const UINT32 segEnd = segStart + gStack.heap.segBytes;
        const UINT32 pieceEnd = (end < segEnd) ? end : segEnd;
        volatile UINT32 *base = gStack.heap.segVa[seg];
        if (base != nullptr) {
            volatile UINT8 *p = (volatile UINT8 *)base + (at - segStart);
            for (UINT32 i = 0u; i < (pieceEnd - at); i++) {
                p[i] = 0u;
            }
        }
        at = pieceEnd;
    }
}

// The library's small allocator (its skb/buffer pool). A 16-byte header carries the size IOFreeData
// needs, which is the same shape j716f's hAlloc uses.
VOID *platformAlloc(size_t n)
{
    if (n == 0u) {
        return nullptr;
    }
    UINT8 *raw = (UINT8 *)IOMallocData(n + 16u);
    if (raw == nullptr) {
        return nullptr;
    }
    *((size_t *)raw) = n + 16u;
    return raw + 16u;
}

VOID platformFree(VOID *p)
{
    if (p == nullptr) {
        return;
    }
    UINT8 *raw = (UINT8 *)p - 16u;
    IOFreeData(raw, *((size_t *)raw));
}

VOID *platformDmaAlloc(size_t n, UINT64 *bus)
{
    if ((n == 0u) || (n > 0xFFFFFFFFu)) {
        return nullptr;
    }
    const UINT32 off = daguWifiDmaAlloc(&gStack.heap, (UINT32)n, 0u);
    if (off == DAGU_WIFI_DMA_OFF_NONE) {
        gStack.rec.dmaFailures = gStack.heap.failures;
        if ((gStack.heap.failures <= 5u) || ((gStack.heap.failures % 1000u) == 0u)) {
            LOG_ERROR(TAG_WIFI, WIFI_CORE,
                      "wifi: dma alloc %u bytes refused (used %uK peak %uK longest %uK blk=%u fail=%u)\n",
                      (UINT32)n, gStack.heap.used / 1024u, gStack.heap.peak / 1024u,
                      gStack.heap.largest / 1024u, gStack.heap.count, gStack.heap.failures);
        }
        return nullptr;
    }
    heapZero(off, (UINT32)n);
    __asm__ volatile("dsb sy" ::: "memory");
    gStack.rec.dmaUsed = gStack.heap.used;
    gStack.rec.dmaPeak = gStack.heap.peak;
    gStack.rec.dmaBlocks = gStack.heap.allocations;
    if (bus != nullptr) {
        *bus = daguWifiDmaIova(&gStack.heap, off);
    }
    return (VOID *)daguWifiDmaVa(&gStack.heap, off);
}

VOID platformDmaFree(size_t n, VOID *p, UINT64 bus)
{
    (VOID)n;
    UINT32 off = daguWifiDmaOffsetOf(&gStack.heap, bus);
    if (off == DAGU_WIFI_DMA_OFF_NONE) {
        // A library cleanup path may free by pointer; translate it back through the segments.
        const UINT8 *raw = (const UINT8 *)p;
        for (UINT32 seg = 0u; (seg < gStack.heap.segs) && (off == DAGU_WIFI_DMA_OFF_NONE); seg++) {
            const UINT8 *base = (const UINT8 *)gStack.heap.segVa[seg];
            if ((base != nullptr) && (raw >= base) && (raw < base + gStack.heap.segBytes)) {
                off = seg * gStack.heap.segBytes + (UINT32)(raw - base);
            }
        }
    }
    if (off == DAGU_WIFI_DMA_OFF_NONE) {
        return;
    }
    (void)daguWifiDmaFree(&gStack.heap, off);
    gStack.rec.dmaUsed = gStack.heap.used;
    gStack.rec.dmaBlocks = gStack.heap.allocations;
}

UINT64 platformDmaMap(VOID *p, size_t n, int dir)
{
    (VOID)dir;
    const UINT8 *raw = (const UINT8 *)p;
    for (UINT32 seg = 0u; seg < gStack.heap.segs; seg++) {
        const UINT8 *base = (const UINT8 *)gStack.heap.segVa[seg];
        if ((base == nullptr) || (raw < base) || (raw >= base + gStack.heap.segBytes)) {
            continue;
        }
        const UINT32 off = seg * gStack.heap.segBytes + (UINT32)(raw - base);
        if (((UINT64)off + (UINT64)n) > (UINT64)gStack.heap.arenaBytes) {
            return 0u;
        }
        return daguWifiDmaIova(&gStack.heap, off);
    }
    return 0u;
}

// The one callback that must *not* use the address it is given: `bus` is an IOVA, and `dc civac`
// needs the physical pages behind it. The heap answers both from the same offset.
VOID platformDmaSync(UINT64 bus, size_t n, int dir)
{
    (VOID)dir;
    const UINT32 off = daguWifiDmaOffsetOf(&gStack.heap, bus);
    if ((off == DAGU_WIFI_DMA_OFF_NONE) || (n == 0u) || (n > 0xFFFFFFFFu)) {
        return;
    }
    DaguWifiDmaRange ranges[DAGU_WIFI_DMA_RANGES_MAX];
    const UINT32 count = daguWifiDmaSyncRanges(&gStack.heap, off, (UINT32)n, ranges,
                                               DAGU_WIFI_DMA_RANGES_MAX);
    for (UINT32 i = 0u; i < count; i++) {
        flushRange(ranges[i].pa, ranges[i].bytes);
    }
}

// ---------------------------------------------------------------------------------------------
// Firmware. ath11k asks by file name; this board answers from the four images the archive already
// embeds -- the same bytes Phase C-1/C-2 load, so a boot that switched to the library cannot be
// running a different vendor drop.
//
//   amss.bin     -> amss20.bin    the PBL/SBL/AMSS image ath11k's BHI/BHIe handover loads
//   m3.bin       -> m3.bin
//   board.bin    -> bd_l81a.elf   the board data file (cnss picks _l81a for board_id 0xFF)
//   wlan_mac.bin -> generated     one `address=xxxxxxxxxxxx` line from our own derived MAC
//   regdb.bin    -> regdb.bin     (offered for completeness; ath11k carries its own regdb)
INT32 platformFwGet(const CHAR8 *name, const UINT8 **data, size_t *size)
{
    if ((name == nullptr) || (data == nullptr) || (size == nullptr)) {
        return -1;
    }
    const CHAR8 *base = name;
    for (const CHAR8 *c = name; *c != '\0'; c++) {
        if (*c == '/') {
            base = c + 1;
        }
    }
    if (streq(base, "wlan_mac.bin")) {
        // 37 characters: `address=` + 12 hex digits + '\n'. Static so the pointer the library holds
        // stays valid; the MAC is the one already published to the device tree.
        static CHAR8 text[40];
        static size_t len;
        if (len == 0u) {
            static const CHAR8 kHex[] = "0123456789abcdef";
            static const CHAR8 kPrefix[] = "address=";
            UINT32 at = 0u;
            for (UINT32 i = 0u; kPrefix[i] != '\0'; i++) {
                text[at++] = kPrefix[i];
            }
            for (UINT32 i = 0u; i < 6u; i++) {
                text[at++] = kHex[(gStack.rec.mac[i] >> 4) & 0xFu];
                text[at++] = kHex[gStack.rec.mac[i] & 0xFu];
            }
            text[at++] = '\n';
            text[at] = '\0';
            len = at;
        }
        *data = (const UINT8 *)text;
        *size = len;
        return 0;
    }
    if (streq(base, "amss.bin") && (dagu_wifi_fw_amss_size >= 524288u)) {
        *data = dagu_wifi_fw_amss;
        *size = dagu_wifi_fw_amss_size;
        return 0;
    }
    if (streq(base, "m3.bin") && (dagu_wifi_fw_m3_size >= 4096u)) {
        *data = dagu_wifi_fw_m3;
        *size = dagu_wifi_fw_m3_size;
        return 0;
    }
    if (streq(base, "board.bin") && (dagu_wifi_fw_bdf_size >= 4096u)) {
        *data = dagu_wifi_fw_bdf;
        *size = dagu_wifi_fw_bdf_size;
        return 0;
    }
    if (streq(base, "regdb.bin") && (dagu_wifi_fw_regdb_size >= 4096u)) {
        *data = dagu_wifi_fw_regdb;
        *size = dagu_wifi_fw_regdb_size;
        return 0;
    }
    // A miss is normal and is *not* an error: ath11k probes `board-2.bin` (the API-2 container) before
    // `board.bin` (the single image), and on this board only the latter exists -- cnss2 picks
    // `bd_l81a.elf` for board_id 0xFF, which is what `board.bin` is mapped to above. The shim turns a
    // -1 into -ENOENT (`lx_request_firmware`), which is exactly what that fallback expects. Each
    // distinct name is logged once, so an operator can see the whole search without a log flood.
    {
        static CHAR8 seen[16][16];
        static UINT32 seenCount;
        BOOL known = false;
        for (UINT32 i = 0u; i < seenCount; i++) {
            BOOL same = true;
            for (UINT32 k = 0u; k < 15u; k++) {
                if (seen[i][k] != base[k]) {
                    same = false;
                    break;
                }
                if (base[k] == '\0') {
                    break;
                }
            }
            known = known || same;
        }
        if (!known && (seenCount < (UINT32)(sizeof(seen) / sizeof(seen[0])))) {
            for (UINT32 k = 0u; k < 15u; k++) {
                seen[seenCount][k] = base[k];
                if (base[k] == '\0') {
                    break;
                }
            }
            seenCount++;
            LOG_DEBUG(TAG_WIFI, WIFI_CORE, "wifi: firmware \"%s\" is not embedded (fallback expected)\n",
                      base);
        }
    }
    return -1;
}

// ---------------------------------------------------------------------------------------------
// The wait: one event, one flag. The MSI handler and the control thread both set it.

VOID stackWait(unsigned ms)
{
    if (__atomic_exchange_n(&gStack.wake, 0u, __ATOMIC_ACQ_REL) != 0u) {
        return;
    }
    if (ms == 0u) {
        ms = 1u;
    }
    /* The exported prototype takes uint32_t interval and uint32_t scale_factor (sched_prim.h:772),
     * so the millisecond count goes through as-is: the caller's `unsigned` is already that width. */
    (void)assert_wait_timeout((event_t)&gStack.wake, THREAD_UNINT, (UINT32)ms,
                              (UINT32)NSEC_PER_MSEC);
    if (__atomic_exchange_n(&gStack.wake, 0u, __ATOMIC_ACQ_REL) != 0u) {
        (void)clear_wait(current_thread(), THREAD_AWAKENED);
        return;
    }
    (void)thread_block(THREAD_CONTINUE_NULL);
    __atomic_store_n(&gStack.wake, 0u, __ATOMIC_RELEASE);
}

// ---------------------------------------------------------------------------------------------
// org.unixnu.wifi.control. The framing is nw_control.h's; this half is the kern_ctl endpoint the
// supplicant opens. Everything that touches the library runs on the worker, so these callbacks only
// copy bytes and wake it.

errno_t controlErrorFrom(int status)
{
    switch (status) {
    case NW_CONTROL_OK:          return 0;
    case NW_CONTROL_INVALID:     return EINVAL;
    case NW_CONTROL_BUSY:        return EWOULDBLOCK;
    case NW_CONTROL_NOT_READY:   return ENXIO;
    case NW_CONTROL_AUTH_FAILED: return EACCES;
    case NW_CONTROL_TIMED_OUT:   return ETIMEDOUT;
    case NW_CONTROL_UNSUPPORTED: return EOPNOTSUPP;
    case NW_CONTROL_NO_MEMORY:   return ENOBUFS;
    case NW_CONTROL_NOT_FOUND:   return ENOENT;
    case NW_CONTROL_STALE:       return ESTALE;
    default:                     return EIO;
    }
}

errno_t controlConnect(kern_ctl_ref, struct sockaddr_ctl *address, void **info)
{
    ControlClient *client = (ControlClient *)IOMallocData(sizeof(ControlClient));
    if (client == nullptr) {
        return ENOMEM;
    }
    client->session = 0u;
    client->unit = (address != nullptr) ? address->sc_unit : 0u;
    const int status = nw_wifi_control_attach(&client->session);
    if (status != NW_CONTROL_OK) {
        IOFreeData(client, sizeof(ControlClient));
        return controlErrorFrom(status);
    }
    IOLockLock(gControlLock);
    ControlClient *previous = gControlClient;
    gControlClient = client;
    IOLockUnlock(gControlLock);
    if (previous != nullptr) {
        // One supplicant at a time: a second connection replaces the first rather than sharing it,
        // because both would receive every event and both would answer every scan.
        nw_wifi_control_detach(previous->session);
        IOFreeData(previous, sizeof(ControlClient));
    }
    __atomic_fetch_add(&gStack.rec.ctlConnects, 1u, __ATOMIC_RELAXED);
    *info = client;
    return 0;
}

errno_t controlDisconnect(kern_ctl_ref, UINT32, void *info)
{
    if (info == nullptr) {
        return 0;
    }
    ControlClient *client = (ControlClient *)info;
    nw_wifi_control_detach(client->session);
    IOLockLock(gControlLock);
    if (gControlClient == client) {
        gControlClient = nullptr;
    }
    IOLockUnlock(gControlLock);
    IOFreeData(client, sizeof(ControlClient));
    return 0;
}

int controlReadMbuf(VOID *source, VOID *destination, size_t length)
{
    return mbuf_copydata((mbuf_t)source, 0u, length, destination);
}

errno_t controlReceive(kern_ctl_ref, UINT32, void *info, mbuf_t packet, int)
{
    if ((info == nullptr) || (packet == nullptr)) {
        return EINVAL;
    }
    ControlClient *client = (ControlClient *)info;
    const size_t length = mbuf_pkthdr_len(packet);
    const int status = nw_wifi_control_receive(client->session, length, controlReadMbuf, packet);
    mbuf_freem(packet);
    if (status == NW_CONTROL_OK) {
        stackWake();
    }
    return controlErrorFrom(status);
}

void controlRcvd(kern_ctl_ref, UINT32, void *info, int)
{
    if (info != nullptr) {
        nw_wifi_control_writable(((ControlClient *)info)->session);
    }
}

errno_t controlGetOption(kern_ctl_ref, UINT32, void *info, int option, void *data, size_t *length)
{
    if (option != NW_CONTROL_GET_SESSION) {
        return ENOPROTOOPT;
    }
    if ((length == nullptr) || (info == nullptr)) {
        return EINVAL;
    }
    if ((data == nullptr) || (*length < sizeof(UINT64))) {
        *length = sizeof(UINT64);
        return EMSGSIZE;
    }
    const UINT64 session = ((ControlClient *)info)->session;
    memcpy(data, &session, sizeof(session));
    *length = sizeof(session);
    return 0;
}

// The transport the library writes replies and events through.
int controlTransportSend(VOID *, UINT64 session, const VOID *bytes, size_t length)
{
    if ((gControlRef == nullptr) || (bytes == nullptr) || (length == 0u)) {
        return NW_CONTROL_SEND_CLOSED;
    }
    IOLockLock(gControlLock);
    const BOOL active = (gControlClient != nullptr) && (gControlClient->session == session);
    const UINT32 unit = active ? gControlClient->unit : 0u;
    IOLockUnlock(gControlLock);
    if (!active) {
        return NW_CONTROL_SEND_CLOSED;
    }
    const errno_t rc = ctl_enqueuedata(gControlRef, unit, (void *)bytes, length, CTL_DATA_EOR);
    if (rc == 0) {
        return NW_CONTROL_SEND_OK;
    }
    if ((rc == ENOBUFS) || (rc == EWOULDBLOCK)) {
        return NW_CONTROL_SEND_AGAIN;
    }
    return NW_CONTROL_SEND_CLOSED;
}

VOID controlTransportWake(VOID *)
{
    stackWake();
}

BOOL controlStart(VOID)
{
    if (gControlRef != nullptr) {
        return true;
    }
    if (gControlLock == nullptr) {
        gControlLock = IOLockAlloc();
    }
    if (gControlLock == nullptr) {
        return false;
    }
    kern_ctl_reg reg;
    memset(&reg, 0, sizeof(reg));
    for (UINT32 i = 0u; (i + 1u < sizeof(reg.ctl_name)) && (NW_CONTROL_NAME[i] != '\0'); i++) {
        reg.ctl_name[i] = NW_CONTROL_NAME[i];
    }
    reg.ctl_flags = CTL_FLAG_PRIVILEGED | CTL_FLAG_REG_EXTENDED;
    reg.ctl_sendsize = 256u * 1024u;
    reg.ctl_recvsize = 512u * 1024u;
    reg.ctl_connect = controlConnect;
    reg.ctl_disconnect = controlDisconnect;
    reg.ctl_send = controlReceive;
    reg.ctl_getopt = controlGetOption;
    reg.ctl_rcvd = controlRcvd;
    if (ctl_register(&reg, &gControlRef) != 0) {
        gControlRef = nullptr;
        return false;
    }
    nw_control_transport transport;
    memset(&transport, 0, sizeof(transport));
    transport.context = nullptr;
    transport.send = controlTransportSend;
    transport.wake = controlTransportWake;
    if (nw_wifi_control_transport_set(&transport) != NW_CONTROL_OK) {
        (void)ctl_deregister(gControlRef);
        gControlRef = nullptr;
        return false;
    }
    gStack.rec.ctlRegistered = 1u;
    return true;
}

VOID controlStop(VOID)
{
    if (gControlRef != nullptr) {
        (void)ctl_deregister(gControlRef);
        gControlRef = nullptr;
    }
    gStack.rec.ctlRegistered = 0u;
}

// ---------------------------------------------------------------------------------------------
// MAC. One locally administered address derived from the board's own identity, published to
// /chosen (MobileGestalt's Wi-Fi capability) and /arm-io/wlan (the interface's own node). The same
// derivation the Bluetooth half uses, with its own domain tag so the two radios cannot collide.
VOID deriveMac(UINT8 mac[6])
{
    UINT64 h = 0xcbf29ce484222325ULL;
    static const CHAR8 kDomain[] = "unixnu-dagu-wifi0";
    for (UINT32 i = 0u; i < (UINT32)(sizeof(kDomain) - 1u); i++) {
        h = (h ^ (UINT8)kDomain[i]) * 0x100000001b3ULL;
    }
    IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
    if (chosen != nullptr) {
        OSData *id = OSDynamicCast(OSData, chosen->getProperty("unique-chip-id"));
        if (id != nullptr) {
            const UINT8 *seed = (const UINT8 *)id->getBytesNoCopy();
            for (UINT32 i = 0u; i < id->getLength(); i++) {
                h = (h ^ seed[i]) * 0x100000001b3ULL;
            }
        }
        chosen->release();
    }
    for (UINT32 i = 0u; i < 6u; i++) {
        mac[i] = (UINT8)(h >> (8u * i));
    }
    mac[0] = (UINT8)((mac[0] & 0xFEu) | 0x02u);   // unicast, locally administered
}

// ---------------------------------------------------------------------------------------------
// The library, as this file uses it. Everything is behind one presence test.

BOOL abiLinked(VOID)
{
    return daguWifiAbiLinked();
}

UINT32 libraryStage(VOID)
{
    return (&nw_wifi_stats != 0) ? nw_wifi_stats.stage : 0u;
}

INT32 libraryLastError(VOID)
{
    return (&nw_wifi_stats != 0) ? nw_wifi_stats.last_err : 0;
}

// The platform and board tables are file-scope statics: the library keeps the pointers, so they must
// outlive the call that hands them over.
const lx_platform gPlatform = {
    nowMs,               // now_ms
    stackSleepMs,        // sleep_ms
    stackPoll,           // poll
    stackLog,            // log
    stackHalt,           // halt
    platformAlloc,       // alloc
    platformFree,        // free
    platformDmaAlloc,    // dma_alloc
    platformDmaFree,     // dma_free
    platformDmaMap,      // dma_map
    platformDmaSync,     // dma_sync
    platformFwGet,       // fw_get
    nowNs,               // now_ns
    bootNs,              // boottime_ns
    stackBusyDelayUs,    // busy_delay_us
    stackPreemptDisable, // preempt_disable
    stackPreemptEnable,  // preempt_enable
};

nw_board gBoard;

VOID netStartOnce(VOID)
{
    if (gStack.rec.netRegistered != 0u) {
        return;
    }
    if (!&dagu_wifi_net_start) {
        return;
    }
    dagu_wifi_net_start(gStack.rec.mac);
    gStack.rec.netRegistered = 1u;
    if (gStack.rec.stage < DAGU_WIFI_STACK_STAGE_NET) {
        gStack.rec.stage = DAGU_WIFI_STACK_STAGE_NET;
    }
}

VOID workerLoop(VOID *param, wait_result_t waitResult)
{
    (VOID)param;
    (VOID)waitResult;
    thread_set_thread_name(current_thread(), "dagu-wifi-ath11k");

    // The gate already passed; this is the handover. Everything the library does from here (MHI,
    // BHI, AMSS, QMI WLFW, WMI) happens inside nw_wifi_start() on *this* thread -- never on the boot
    // thread, which is why `dagu-wifi-auto=1` cannot stall the machine.
    gStack.rec.stage = DAGU_WIFI_STACK_STAGE_CHIP;
    const int rc = nw_wifi_start(&gPlatform, &gBoard);
    if (rc != 0) {
        gStack.rec.error = DAGU_WIFI_STACK_ERR_START;
        gStack.rec.nwLastError = rc;
        gStack.rec.started = 0u;
        gStack.rec.stage = DAGU_WIFI_STACK_STAGE_GATE;
        LOG_ERROR(TAG_WIFI, WIFI_CORE, "wifi: nw_wifi_start failed %d\n", rc);
        return;
    }
    (void)msiAttach();
    nw_wifi_irq_mode((gStack.rec.msiAttached != 0u) ? 1 : 0);
    gStack.rec.startupMs = (UINT32)(nowMs() - gStack.startMs);
    LOG_INFO(TAG_WIFI, WIFI_CORE, "wifi: library running stage=%u msi=%u/%u in %u ms\n",
             libraryStage(), gStack.rec.msiAttached, gStack.rec.msiMode, gStack.rec.startupMs);

    UINT64 slice = nowMs();
    for (;;) {
        if (__atomic_load_n(&gStack.rec.stopping, __ATOMIC_ACQUIRE) != 0u) {
            break;
        }
        const int busy = nw_wifi_step();
        const UINT32 stage = libraryStage();
        gStack.rec.nwStage = stage;
        gStack.rec.nwLastError = libraryLastError();
        if ((stage >= 2u) && (gStack.rec.stage < DAGU_WIFI_STACK_STAGE_RADIO)) {
            gStack.rec.stage = DAGU_WIFI_STACK_STAGE_RADIO;
        }
        if (stage >= 4u) {
            netStartOnce();
        }
        {
            nw_wifi_status status;
            memset(&status, 0, sizeof(status));
            nw_wifi_status_get(&status);
            if ((status.mac[0] | status.mac[1] | status.mac[2] | status.mac[3] | status.mac[4] |
                 status.mac[5]) != 0u) {
                memcpy(gStack.rec.mac, status.mac, 6);
            }
            gStack.rec.staState = status.state;
        }
        if (busy == 0) {
            const unsigned wait = nw_wifi_wait_ms(1000u);
            if (gStack.rec.msiAttached != 0u) {
                stackWait((wait != 0u) ? wait : 1u);
            } else {
                IOSleep((wait != 0u) ? ((wait < 10u) ? wait : 10u) : 1u);
            }
            slice = nowMs();
        } else if ((nowMs() - slice) >= 2u) {
            thread_yield_to_preemption();
            slice = nowMs();
        }
    }

    gStack.rec.nwScans = (&nw_wifi_stats != 0) ? nw_wifi_stats.scans : 0u;
    nw_wifi_stop();
    gStack.rec.ctlRegistered = 0u;
    gStack.rec.started = 0u;
    gStack.rec.stage = DAGU_WIFI_STACK_STAGE_OFF;
    LOG_INFO(TAG_WIFI, WIFI_CORE, "wifi: library stopped\n");
}

}  // namespace

// ---------------------------------------------------------------------------------------------
// Exports. Declared before use because the console handler calls two of them.

extern "C" INT32 dagu_wifi_stack_start(VOID);
extern "C" VOID dagu_wifi_stack_stop(VOID);
extern "C" INT32 dagu_wifi_stack_scan_now(CHAR8 *out, UINTN cap);

extern "C" VOID dagu_wifi_stack_publish_identity(VOID)
{
    UINT8 mac[6];
    deriveMac(mac);
    memcpy(gStack.rec.mac, mac, 6);
    IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
    if (chosen != nullptr) {
        if (chosen->getProperty("mac-address-wifi0") != nullptr) {
            gStack.rec.dtChosenMac = 1u;
        } else if (chosen->setProperty("mac-address-wifi0", mac, 6u)) {
            gStack.rec.dtChosenMac = 1u;
        }
        chosen->release();
    }
    IORegistryEntry *wlan = IORegistryEntry::fromPath("/arm-io/wlan", gIODTPlane);
    if (wlan != nullptr) {
        if (wlan->getProperty("local-mac-address") != nullptr) {
            gStack.rec.dtWlanMac = 1u;
        } else if (wlan->setProperty("local-mac-address", mac, 6u)) {
            gStack.rec.dtWlanMac = 1u;
        }
        wlan->release();
    }
    // The net half publishes the same two properties on its own path, so a boot that never starts
    // the stack still shows a MAC to MobileGestalt (Settings' Wi-Fi row depends on it).
    if (&dagu_wifi_net_publish_identity) {
        dagu_wifi_net_publish_identity();
    }
}

extern "C" INT32 dagu_wifi_stack_status_lines(CHAR8 *out, UINTN cap)
{
    if ((out == nullptr) || (cap == 0u)) {
        return 0;
    }
    DaguWifiStackRecord snapshot;
    memcpy(&snapshot, &gStack.rec, sizeof(snapshot));
    // Live counters, copied so the formatter needs no lock and no allocation.
    snapshot.dmaUsed = gStack.heap.used;
    snapshot.dmaPeak = gStack.heap.peak;
    snapshot.dmaBlocks = gStack.heap.allocations;
    snapshot.dmaFailures = gStack.heap.failures;
    snapshot.arenaBytes = gStack.heap.arenaBytes;
    daguWifiFormatStack(&snapshot, out, cap);
    return 1;
}

extern "C" BOOL dagu_wifi_stack_handle_command(const CHAR8 *cmd, VOID (*emit)(VOID *, const CHAR8 *),
                                               VOID *ctx)
{
    if ((cmd == nullptr) || (emit == nullptr)) {
        return false;
    }
    const CHAR8 *p = daguWifiStackSkipSpaces(cmd);
    if (p == nullptr) {
        return false;
    }
    const CHAR8 *end = p;
    while ((*end != '\0') && (*end != ' ') && (*end != '\t') && (*end != '\r') && (*end != '\n')) {
        end++;
    }
    const UINTN tokenLen = (UINTN)(end - p);

    if (daguWifiStackTokenIs(p, tokenLen, "wifi.stack")) {
        const INT32 arg = daguWifiStackCommandArg(cmd);
        if (arg == DAGU_WIFI_STACK_CMD_ARG_BAD) {
            emit(ctx, "[wifi] usage: wifi.stack [start|stop]\r\n");
            return true;
        }
        if (arg == DAGU_WIFI_STACK_CMD_ARG_START) {
            const INT32 rc = dagu_wifi_stack_start();
            CHAR8 line[96];
            daguWifiFormatStartFailure(rc, line, sizeof(line));
            emit(ctx, line);
            emit(ctx, "\r\n");
        } else if (arg == DAGU_WIFI_STACK_CMD_ARG_STOP) {
            dagu_wifi_stack_stop();
            emit(ctx, "[wifi] stack stop requested\r\n");
        }
        CHAR8 line[DAGU_WIFI_STACK_LINE_MAX];
        if (dagu_wifi_stack_status_lines(line, sizeof(line)) != 0) {
            emit(ctx, line);
            emit(ctx, "\r\n");
        }
        return true;
    }

    if (daguWifiStackTokenIs(p, tokenLen, "wifi.scan")) {
        if (daguWifiStackScanHasArgument(cmd)) {
            emit(ctx, "[wifi] usage: wifi.scan   (every network; named scans are the supplicant's)\r\n");
            return true;
        }
        CHAR8 text[512];
        const INT32 count = dagu_wifi_stack_scan_now(text, sizeof(text));
        emit(ctx, text);
        emit(ctx, "\r\n");
        return (count >= 0) ? true : true;
    }

    return false;
}

extern "C" INT32 dagu_wifi_stack_start(VOID)
{
    if (gStack.rec.started != 0u) {
        return DAGU_WIFI_STACK_ERR_BUSY;
    }
    openStackLogBits();
    const UINT8 mac[6] = {gStack.rec.mac[0], gStack.rec.mac[1], gStack.rec.mac[2],
                          gStack.rec.mac[3], gStack.rec.mac[4], gStack.rec.mac[5]};
    const UINT8 dtChosen = gStack.rec.dtChosenMac;
    const UINT8 dtWlan = gStack.rec.dtWlanMac;
    daguWifiStackRecordReset(&gStack.rec);
    memcpy(gStack.rec.mac, mac, 6);
    gStack.rec.dtChosenMac = dtChosen;
    gStack.rec.dtWlanMac = dtWlan;
    gStack.rec.abiLinked = abiLinked() ? 1u : 0u;
    gStack.startMs = (UINT32)nowMs();

    UINT32 autoWord = 0u;
    UINT32 pollWord = 0u;
    UINT32 logWord = 0u;
    (void)PE_parse_boot_argn(DAGU_WIFI_STACK_BOOTARG_AUTO, &autoWord, sizeof(autoWord));
    (void)PE_parse_boot_argn(DAGU_WIFI_STACK_BOOTARG_POLL, &pollWord, sizeof(pollWord));
    (void)PE_parse_boot_argn(DAGU_WIFI_STACK_BOOTARG_LOG, &logWord, sizeof(logWord));
    const DaguWifiStackBootArgs args = daguWifiStackBootArgsFrom(autoWord, pollWord, logWord);
    gStack.rec.autoStart = args.autoStart ? 1u : 0u;
    gStack.rec.pollOnly = args.pollOnly ? 1u : 0u;
    gStack.rec.verbose = args.verbose ? 1u : 0u;

    // A MAC is needed by every path (en0's lladdr, the firmware's own mac file, the device tree), so
    // it is derived even when the stack is about to refuse: a boot whose chip never comes up still
    // shows Settings a MAC, which is what makes the interface row appear at all.
    if ((gStack.rec.mac[0] | gStack.rec.mac[1] | gStack.rec.mac[2] | gStack.rec.mac[3] |
         gStack.rec.mac[4] | gStack.rec.mac[5]) == 0u) {
        dagu_wifi_stack_publish_identity();
    }

    if (!daguWifiAbiLinked()) {
        gStack.rec.error = DAGU_WIFI_STACK_ERR_ABI;
        LOG_ERROR(TAG_WIFI, WIFI_CORE, "wifi: libDaguAth11kWifi.a is not in this kernel\n");
        return DAGU_WIFI_STACK_ERR_ABI;
    }
    if (dagu_wifi_fw_present == 0u) {
        gStack.rec.error = DAGU_WIFI_STACK_ERR_NO_FW;
        LOG_ERROR(TAG_WIFI, WIFI_CORE, "wifi: no firmware image is compiled in\n");
        return DAGU_WIFI_STACK_ERR_NO_FW;
    }

    // ---- 1. the handover-phase conflict -----------------------------------------------------
    const DaguWifiPhaseCResult *phaseC = dagu_wifi_phase_c_status();
    const DaguWifiC2Result *phaseC2 = dagu_wifi_phase_c2_status();
    const BOOL c1 = (phaseC != nullptr) && phaseC->attempted &&
                    (phaseC->error == DAGU_WIFI_C_ERR_NONE) &&
                    (phaseC->stage == DAGU_WIFI_C_STAGE_DONE);
    const BOOL c2 = (phaseC2 != nullptr) && phaseC2->attempted &&
                    (phaseC2->error == DAGU_WIFI_C2_ERR_NONE) && (phaseC2->fwInitDone != 0u);
    if (daguWifiStackC1Conflict(c1, c2)) {
        gStack.rec.error = DAGU_WIFI_STACK_ERR_C1_DONE;
        LOG_ERROR(TAG_WIFI, WIFI_CORE,
                  "wifi: Phase C-1/C-2 already ran on this boot (AMSS/QMI is live); ath11k cannot "
                  "load its own firmware over it -- reboot and use one path only\n");
        return DAGU_WIFI_STACK_ERR_C1_DONE;
    }

    // ---- 2. the gate ------------------------------------------------------------------------
    gStack.rec.stage = DAGU_WIFI_STACK_STAGE_GATE;
    const DaguWifiPhaseAResult *phaseA = dagu_wifi_phase_a_status();
    if ((phaseA == nullptr) || (phaseA->stage != DAGU_WIFI_STAGE_DONE)) {
        // `wifi.stack start` is also the first command a debugging operator types on a boot whose
        // `dagu-wifi` word was 0; running Phase A here keeps that "one command" property, and the
        // gate below refuses nothing that `wifi.probe` would accept.
        dagu_wifi_phase_a_run_once();
        phaseA = dagu_wifi_phase_a_status();
    }
    const DaguWifiPhaseBResult *phaseB = dagu_wifi_phase_b_status();
    if ((phaseB == nullptr) || (phaseB->stage != DAGU_WIFI_B_STAGE_DONE) ||
        (phaseB->arenaBytes < DAGU_WIFI_STACK_DMA_MIN_BYTES)) {
        dagu_wifi_phase_b_execute(phaseA, DAGU_WIFI_PHASEB_MODE_IDENTITY, DAGU_WIFI_PHASEB_ARENA_V2,
                                  nullptr, nullptr);
        phaseB = dagu_wifi_phase_b_status();
    }
    const INT32 gate = daguWifiStackGateError(phaseA, phaseB);
    if (gate != DAGU_WIFI_STACK_ERR_NONE) {
        gStack.rec.error = gate;
        LOG_ERROR(TAG_WIFI, WIFI_CORE, "wifi: stack gate refused (%s) stg=%u berr=%d\n",
                  daguWifiStackErrorName(gate), (phaseA != nullptr) ? phaseA->stage : 0u,
                  (phaseB != nullptr) ? (INT32)phaseB->error : 0);
        return gate;
    }

    // ---- 3. maps ----------------------------------------------------------------------------
    gStack.rec.stage = DAGU_WIFI_STACK_STAGE_INIT;
    gStack.cfgLen = DAGU_WIFI_CFG_SIZE;
    gStack.barLen = DAGU_WIFI_STACK_BAR_BYTES;
    const UINT64 barPa = (UINT64)daguWifiBarBase(phaseB->bar0Assigned);
    if (!mapWindow(&gStack.dbiMap, &gStack.dbi, DAGU_WIFI_DBI_BASE, DAGU_WIFI_DBI_SIZE) ||
        !mapWindow(&gStack.cfgMap, &gStack.cfg, DAGU_WIFI_CFG_BASE, DAGU_WIFI_CFG_SIZE) ||
        !mapWindow(&gStack.barMap, &gStack.bar, barPa,
                   DAGU_WIFI_STACK_BAR_BYTES)) {
        gStack.rec.error = DAGU_WIFI_STACK_ERR_MAP;
        LOG_ERROR(TAG_WIFI, WIFI_CORE, "wifi: DBI/config/BAR0 map failed\n");
        return DAGU_WIFI_STACK_ERR_MAP;
    }
    gStack.rec.barBase = barPa;
    gStack.rec.barBytes = gStack.barLen;
    if (!findCaps()) {
        gStack.rec.error = DAGU_WIFI_STACK_ERR_MAP;
        LOG_ERROR(TAG_WIFI, WIFI_CORE, "wifi: endpoint MSI capability missing\n");
        return DAGU_WIFI_STACK_ERR_MAP;
    }

    // ---- 3b. open the DMA gate (BUS_MASTER) ------------------------------------------------
    // Phase B proved the path and left the gate shut; Phase C-1 used to be the one that opened it.
    // This runtime replaces that phase, so it has to do the same thing -- and keep doing it, because
    // the library resets the chip during its own probe and its `pci_set_master()` is a no-op.
    {
        UINT32 command = 0u;
        if (cfgRead((int)DAGU_WIFI_STACK_CFG_COMMAND, 4, &command) != 0) {
            gStack.rec.error = DAGU_WIFI_STACK_ERR_MAP;
            return DAGU_WIFI_STACK_ERR_MAP;
        }
        if (cfgWrite((int)DAGU_WIFI_STACK_CFG_COMMAND, 4,
                     command | DAGU_WIFI_STACK_CMD_REQUIRED) != 0) {
            gStack.rec.error = DAGU_WIFI_STACK_ERR_MAP;
            return DAGU_WIFI_STACK_ERR_MAP;
        }
        UINT32 readback = 0u;
        if ((cfgRead((int)DAGU_WIFI_STACK_CFG_COMMAND, 4, &readback) != 0) ||
            ((readback & DAGU_WIFI_STACK_CMD_REQUIRED) != DAGU_WIFI_STACK_CMD_REQUIRED)) {
            gStack.rec.error = DAGU_WIFI_STACK_ERR_MAP;
            LOG_ERROR(TAG_WIFI, WIFI_CORE,
                      "wifi: command register did not keep MEM_SPACE|BUS_MASTER (0x%x)\n", readback);
            return DAGU_WIFI_STACK_ERR_MAP;
        }
        gStack.rec.epCommand = readback & 0xFFFFu;
        LOG_INFO(TAG_WIFI, WIFI_CORE, "wifi: endpoint command=0x%04x (MEM_SPACE|BUS_MASTER)\n",
                 gStack.rec.epCommand);
    }

    // ---- 4. the DMA heap --------------------------------------------------------------------
    const UINT32 usable = (phaseB->arenaBytes > DAGU_WIFI_MSI_SINK_BYTES)
                              ? (phaseB->arenaBytes - DAGU_WIFI_MSI_SINK_BYTES)
                              : 0u;
    if (!daguWifiDmaInit(&gStack.heap, phaseB->dmaBase, usable, phaseB->arenaPageBytes,
                         phaseB->arenaSegs)) {
        gStack.rec.error = DAGU_WIFI_STACK_ERR_ARENA;
        LOG_ERROR(TAG_WIFI, WIFI_CORE, "wifi: arena %u segs x %u bytes cannot host the heap\n",
                  phaseB->arenaSegs, phaseB->arenaPageBytes);
        return DAGU_WIFI_STACK_ERR_ARENA;
    }
    for (UINT32 i = 0u; i < phaseB->arenaSegs; i++) {
        volatile UINT32 *wcVa = nullptr;
        if (gStack.arenaWcMap[i] != nullptr) {
            wcVa = (volatile UINT32 *)gStack.arenaWcMap[i]->getVirtualAddress();
        } else {
            // ath11k / MHI treat dma_alloc_coherent() as non-cacheable and never call dma_sync()
            // after writing BHI/BHIe images, contexts, or rings. Clean any stale Phase-B lines
            // from the cacheable alias first, then map each segment Write-Combine (matches j716f).
            flushRange(phaseB->arenaPa[i], phaseB->arenaPageBytes);
            IOMemoryDescriptor *desc = IOMemoryDescriptor::withPhysicalAddress(
                (IOPhysicalAddress)phaseB->arenaPa[i], (IOByteCount)phaseB->arenaPageBytes,
                kIODirectionInOut);
            IOMemoryMap *wcMap = (desc != nullptr)
                                     ? desc->map(kIOMapAnywhere | kIOMapWriteCombineCache)
                                     : nullptr;
            if (desc != nullptr) {
                desc->release();
            }
            if (wcMap == nullptr) {
                gStack.rec.error = DAGU_WIFI_STACK_ERR_MAP;
                LOG_ERROR(TAG_WIFI, WIFI_CORE,
                          "wifi: WC map failed for arena seg %u (pa=0x%llx)\n", i,
                          (unsigned long long)phaseB->arenaPa[i]);
                return DAGU_WIFI_STACK_ERR_MAP;
            }
            gStack.arenaWcMap[i] = wcMap;
            wcVa = (volatile UINT32 *)wcMap->getVirtualAddress();
        }
        daguWifiDmaSetSegments(&gStack.heap, i, phaseB->arenaPa[i], wcVa);
    }
    gStack.rec.dmaBase = phaseB->dmaBase;
    gStack.rec.arenaBytes = usable;
    gStack.msiSinkDma = (UINT32)phaseB->msiSinkDma;
    gStack.rec.msiMode = phaseB->msiMode;
    gStack.rec.msiVectors = DAGU_WIFI_STACK_MSI_VECTORS;

    // ---- 5. the platform and board tables ----------------------------------------------------
    nw_wifi_set_platform(&gPlatform);
    memset(&gBoard, 0, sizeof(gBoard));
    gBoard.bar = (void *)gStack.bar;
    gBoard.bar_len = gStack.barLen;
    gBoard.device_id = (uint16_t)((phaseA->epId >> 16) & 0xFFFFu);
    gBoard.msi_cap = (uint16_t)gStack.msiCap;
    gBoard.irq_base = (int)DAGU_WIFI_STACK_IRQ_BASE;
    gBoard.cfg_read = cfgRead;
    gBoard.cfg_write = cfgWrite;
    gBoard.msi_target = msiTarget;
    gBoard.map_phys = platformMapPhys;
    gBoard.diagnostics = (gStack.rec.verbose != 0u) ? 1u : 0u;

    // ---- 6. the control channel -------------------------------------------------------------
    if (!controlStart()) {
        gStack.rec.error = DAGU_WIFI_STACK_ERR_CTL;
        LOG_ERROR(TAG_WIFI, WIFI_CORE, "wifi: org.unixnu.wifi.control registration failed\n");
        return DAGU_WIFI_STACK_ERR_CTL;
    }

    // ---- 7/8. the worker --------------------------------------------------------------------
    thread_t thread = nullptr;
    gStack.rec.started = 1u;
    gStack.rec.stopping = 0u;
    if (kernel_thread_start(workerLoop, nullptr, &thread) != KERN_SUCCESS) {
        gStack.rec.started = 0u;
        gStack.rec.error = DAGU_WIFI_STACK_ERR_THREAD;
        controlStop();
        LOG_ERROR(TAG_WIFI, WIFI_CORE, "wifi: kernel_thread_start failed\n");
        return DAGU_WIFI_STACK_ERR_THREAD;
    }
    thread_deallocate(thread);
    gStack.worker = thread;
    LOG_INFO(TAG_WIFI, WIFI_CORE,
             "wifi: stack started (arena %uK iova=0x%08x bar=0x%08x barK=%u msi=%u poll=%u)\n",
             usable / 1024u, (UINT32)phaseB->dmaBase, (UINT32)barPa,
             gStack.barLen / 1024u, gStack.rec.msiMode, gStack.rec.pollOnly);
    return DAGU_WIFI_STACK_ERR_NONE;
}

extern "C" VOID dagu_wifi_stack_start_async(VOID)
{
    if (gStack.rec.started != 0u) {
        return;
    }
    // Nothing here waits on the chip: the worker does, which is the whole reason the boot call site
    // can spawn this from the display probe's init without holding the machine.
    (void)dagu_wifi_stack_start();
}

extern "C" VOID dagu_wifi_stack_stop(VOID)
{
    if (gStack.rec.started == 0u) {
        return;
    }
    __atomic_store_n(&gStack.rec.stopping, 1u, __ATOMIC_RELEASE);
    stackWake();
    // The worker owns the library's teardown; give it a bounded window and report if it missed it
    // rather than blocking a console thread forever.
    for (UINT32 waited = 0u; (waited < 3000u) && (gStack.rec.started != 0u); waited += 10u) {
        IOSleep(10u);
    }
    if (gStack.rec.started != 0u) {
        LOG_ERROR(TAG_WIFI, WIFI_CORE, "wifi: worker did not stop within 3 s\n");
        return;
    }
    controlStop();
}

extern "C" INT32 dagu_wifi_stack_scan_now(CHAR8 *out, UINTN cap)
{
    if ((out != nullptr) && (cap != 0u)) {
        out[0] = '\0';
    }
    if (gStack.rec.started == 0u) {
        copyText(out, cap, "[wifi.scan] stack=off");
        return DAGU_WIFI_STACK_ERR_GATE;
    }
    if (libraryStage() < 4u) {
        copyText(out, cap, "[wifi.scan] radio not ready (nw<4)");
        return DAGU_WIFI_STACK_ERR_GATE;
    }
    const UINT32 before = (&nw_wifi_stats != 0) ? nw_wifi_stats.scans : 0u;
    const int rc = nw_wifi_scan(nullptr, 0u);
    if (rc != 0) {
        copyText(out, cap, "[wifi.scan] refused by the library");
        return rc;
    }
    stackWake();
    for (UINT32 waited = 0u; (waited < 12000u) && (libraryStage() < 3u); waited += 10u) {
        IOSleep(10u);
    }
    for (UINT32 waited = 0u;
         (waited < 12000u) && ((&nw_wifi_stats != 0) && (nw_wifi_stats.scans == before));
         waited += 10u) {
        IOSleep(10u);
    }
    const int count = nw_wifi_bss_count();
    if ((out != nullptr) && (cap != 0u)) {
        // `[wifi.scan] bss=N`: the SSIDs themselves are the net half's business -- its Apple80211
        // scan-result iteration is what Settings reads, so this line stays a number.
        DaguWifiText t;
        daguWifiTextReset(&t, out, cap);
        daguWifiTextAppend(&t, "[wifi.scan] bss=");
        daguWifiTextAppendInt(&t, count);
    }
    return count;
}

extern "C" const DaguWifiStackRecord *dagu_wifi_stack_status(VOID)
{
    return &gStack.rec;
}

extern "C" UINT32 dagu_wifi_stack_abi_linked(VOID)
{
    return daguWifiAbiLinked() ? 1u : 0u;
}

extern "C" VOID dagu_wifi_stack_wake(VOID)
{
    stackWake();
}

#endif /* !DAGU_WIFI_HOSTED */

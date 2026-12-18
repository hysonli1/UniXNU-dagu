// SPDX-License-Identifier: BSD-2-Clause-Patent
// SM8250-AC EPSS CPU-frequency driver for dagu (Xiaomi Pad 5 Pro 12.4).
//
// The hardware interface is three 4 KiB windows, one per CPU cluster, at 0x18591000/2000/3000
// (kona.dtsi:322-325). Each window holds an enable bit, the index of the LUT row the hardware is
// currently running, the frequency and voltage LUTs in SRAM, and the register that moves the
// cluster (qcom-cpufreq-hw.c:110-115, the kona row of the data block):
//
//   REG_ENABLE         0x000   bit 0: this domain is live
//   REG_DOMAIN_STATE   0x020   bits[7:0]: the LVAL the DVFS controller locked (x 19.2 MHz)
//   REG_FREQ_LUT_TABLE 0x100   row i at 0x100 + 4*i
//   REG_VOLT_LUT_TABLE 0x200   row i at 0x200 + 4*i
//   REG_PERF_STATE     0x320   the LUT index to run; the only register this driver ever writes
//
// Everything that decides *which* row is safe lives in DaguEpssCore.h: it is pure, has no IOKit in
// it and is covered by package/Performance/epss/tests (LUT decode, cap selection, the core_count
// reconcile, vote/restore). This file is the other half -- the mapping, the barrier, the writel,
// the log lines and the `cpu.*` console family -- which is what lets a host test prove that a boost
// row or a park-a-core row can never be selected.
//
// Telemetry: this file owns the only mapping of these three windows, so it is also the one owner of
// the per-core monitor nodes. DaguEpss.h registers `cpu.<0..7>.freq_mhz` (BASIC) and
// `cpu.<0..7>.domain` (DETAIL) as HWMonitor value slots and publishes the boot state once the probe
// has decoded the LUTs, then again right after every `cpu.freq`/mode/reset write completes. No
// reader takes its own MMIO sample, and no provider carries a second copy of the mapping.
//
// Boot mode: `dagu-epss=1` on this board (board.toml), the conservative ceiling. The first boot ran
// in probe mode (0) and settled the one thing that could not be assumed: the SM8250-AC LUT
// core_count is a logical flag of 4 on all three clusters (little 17/17 rows 300-1805 MHz, big
// 18/18 rows 710-2419 MHz, prime cc=0x18), not the physical 4/3/1 -- which is why DaguEpssCore.h
// filters on 4 everywhere and keeps a cc=3 row out, exactly like qcom-cpufreq-hw.c:484. With that
// known, mode 1 fixes the boot lock (big came up on 710 MHz, prime on 845 MHz) through a verified
// write, modes 0/2/3/dynamic-4 plus the console's `cpu.freq` / `cpu.lut` / `cpu.thermal` remain
// available: a frequency experiment is a serial command, not a reflash. Mode 4 writes the
// conservative rows first and then starts DaguThermal.cpp (2 s) + DaguCpuDvfs.cpp (50 ms).

#include "DaguEpss.h"

#include "DaguEpssCore.h"
#include "DaguCpuDvfs.h"
#include "DaguThermal.h"
#include "debug/DebugUtil.h"

#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <mach/mach_types.h>     /* processor_t, PROCESSOR_NULL */
#include <mach/processor_info.h> /* natural_t, CPU_STATE_* */
#include <pexpert/pexpert.h>

extern "C" {
INT32 snprintf(CHAR8 *, UINTN, const CHAR8 *, ...) __printflike(3, 4);
VOID IODelay(UINT32 microseconds);
VOID IOSleep(UINT32 milliseconds);

// XNU exports these two symbols from kern/processor.c, but kern/processor.h declares them inside
// `#ifdef MACH_KERNEL_PRIVATE` and the IOKit C++ compile record does not define that macro. They
// are external, non-static symbols in kernel.macho (`nm -m`: _processor_array in
// (__DATA,__common) external, _processor_cpu_load_info in (__TEXT_EXEC,__text) external), so the
// archive links directly against them. The array is `processor_t[MAX_SCHED_CPUS]` with
// MAX_SCHED_CPUS == 64; CPU_STATE_MAX == 4 (mach/machine.h).
extern processor_t processor_array[64];
VOID processor_cpu_load_info(processor_t processor, natural_t ticks[CPU_STATE_MAX]);
}

namespace {

constexpr UINT32 kDomainCount = DAGU_EPSS_DOMAIN_COUNT;
constexpr UINT32 kSettleUs = 500u;  // fixed settle wait used by the restore path
constexpr UINT32 kSettlePollUs = 50u;    // writeIndex(): read REG_DOMAIN_STATE every 50 us
constexpr UINT32 kSettleMaxUs = 1000u;   // writeIndex(): give a high-load row switch up to 1 ms
constexpr UINT32 kLutRows = DAGU_EPSS_LUT_MAX_ROWS;
constexpr UINT32 kLoadWindowMs = 100u;  // first `cpu.load` baseline window

// Short and long names for the three domains, in the order DaguEpssCore.h's accessors use.
constexpr const CHAR8 *kDomainShort[kDomainCount] = {"L", "G", "P"};
constexpr const CHAR8 *kDomainLong[kDomainCount] = {"little", "big", "prime"};

// One domain: its window, what the SRAM said, and what has been done to it.
struct EpssDomain {
    volatile UINT32 *base;      // mapped REG_ENABLE window, null when unmapped
    DaguEpssDomainTable table;  // decode of the two LUTs (cleared when lutOk is false)
    DaguEpssRawSummary raw;     // the words themselves, for the refused-decode diagnostic
    DaguEpssDomainState vote;   // the core's write/restore record for the last write
    UINT32 bootIndex;           // REG_PERF_STATE as the bootloader left it
    UINT32 bootMv;              // voltage of the boot row, when the table has it
    UINT32 writes;              // REG_PERF_STATE writes that passed their readback
    UINT32 errs;                // refused or unverified writes
    BOOL enabled;               // REG_ENABLE bit 0
    BOOL lutOk;                 // a usable table was decoded (strict or reconciled)
};

struct EpssBoard {
    UINT32 mode;                // DAGU_EPSS_MODE_*, from `dagu-epss`
    BOOL mapped;                // the three windows are mapped
    BOOL ready;                 // at least one cluster has a usable, enabled table
    IOLock *lock;               // guards REG_PERF_STATE writes only
    EpssDomain domain[kDomainCount];
};

EpssBoard gBoard;
UINT32 gInitClaim;  // 0 = not attempted, 1 = claimed (idempotence, set before anything else)

// The sixteen HWMonitor handles. All HW_MON_INVALID_HANDLE until dagu_epss_init() registers them;
// .bss, POD, no constructor -- part of the force-loaded archive's zero-constructor promise.
DaguEpssMonHandles gMon;

// Per-CPU utilization sampler. `gCpuLoadState` is the shared differential baseline (kept here,
// not in HWMonitor, so `cpu.load` and a later 50 ms governor see one chain); `gCpuLoadLast` is the
// most recent valid sample `cpu.freq` prints. All PODs in .bss: no constructor.
DaguCpuLoadState gCpuLoadState;
DaguCpuLoadSample gCpuLoadLast;
BOOL gCpuLoadHaveLast;
UINT32 gCpuLoadSampling;  // 0/1 atomic claim: one sampler at a time, never blocks a caller

// ---------------------------------------------------------------------------------------------
// MMIO and small helpers.

static inline UINT32 mmioRead(const volatile UINT32 *base, UINT32 offset)
{
    return base[offset / DAGU_EPSS_REG_BYTES];
}

static inline VOID mmioWrite(volatile UINT32 *base, UINT32 offset, UINT32 value)
{
    base[offset / DAGU_EPSS_REG_BYTES] = value;
}

// The write must have reached the DVFS controller before the readback, hence the full barrier
// rather than a compiler barrier: the LUT sits behind the same interconnect.
static inline VOID mmioBarrier(VOID)
{
    __asm__ volatile("dsb sy" ::: "memory");
}

static const CHAR8 *modeName(UINT32 mode)
{
    switch (mode) {
    case DAGU_EPSS_MODE_READONLY: return "read-only";
    case DAGU_EPSS_MODE_CONSERVATIVE: return "conservative";
    case DAGU_EPSS_MODE_BALANCED: return "balanced";
    case DAGU_EPSS_MODE_FULL: return "full-table";
    case DAGU_EPSS_MODE_DYNAMIC: return "dynamic";
    default: return "unknown";
    }
}

static const CHAR8 *skipSpaces(const CHAR8 *p)
{
    while (*p == ' ' || *p == '\t') {
        p++;
    }
    return p;
}

// True when the next token is exactly `word`, and consumes it.
static BOOL takeKeyword(const CHAR8 **cursor, const CHAR8 *word)
{
    const CHAR8 *p = skipSpaces(*cursor);
    UINTN i = 0u;
    while (word[i] != '\0') {
        if (p[i] != word[i]) {
            return false;
        }
        i++;
    }
    const CHAR8 after = p[i];
    if (after != '\0' && after != ' ' && after != '\t' && after != '\r' && after != '\n') {
        return false;
    }
    *cursor = p + i;
    return true;
}

// Decimal only: every argument this family takes is a small decimal number (mode, domain, index,
// MHz), so accepting hex anywhere would only make a typo harder to see.
static BOOL parseDecimal(const CHAR8 **cursor, UINT32 *out)
{
    if (out == nullptr) {
        return false;
    }
    const CHAR8 *p = skipSpaces(*cursor);
    if (*p < '0' || *p > '9') {
        return false;
    }
    UINT32 value = 0u;
    while (*p >= '0' && *p <= '9') {
        if (value > 100000000u) {
            return false;  // keeps the multiply below in range
        }
        value = value * 10u + (UINT32)(*p - '0');
        p++;
    }
    *out = value;
    *cursor = p;
    return true;
}

// The console's reply sink, in the same shape the sensors and audio families use.
struct EpssOut {
    VOID (*emit)(VOID *, const CHAR8 *);
    VOID *ctx;

    VOID line(const CHAR8 *text) const
    {
        if (emit != nullptr && text != nullptr) {
            emit(ctx, text);
        }
    }
};

// ---------------------------------------------------------------------------------------------
// Reading one cluster.

static UINT32 perfIndex(const EpssDomain &dom)
{
    if (dom.base == nullptr) {
        return DAGU_EPSS_NO_INDEX;
    }
    return mmioRead(dom.base, DAGU_EPSS_REG_PERF_STATE) & DAGU_EPSS_PERF_INDEX_MASK;
}

static UINT32 lockedMhz(const EpssDomain &dom)
{
    if (dom.base == nullptr) {
        return 0u;
    }
    return daguEpssDomainStateMhz(mmioRead(dom.base, DAGU_EPSS_REG_DOMAIN_STATE));
}

// The MHz this cluster's cores publish. REG_DOMAIN_STATE is the hardware's own report of the LVAL
// it locked (what DCVSH actually settled on). When that field still reads 0 -- before the DVFS
// controller reports, or on a domain whose controller has not been enabled -- fall back to the row
// REG_PERF_STATE points at, decoded from the table we already have, rather than a second MMIO scan.
static UINT32 publishedMhz(const EpssDomain &dom)
{
    const UINT32 mhz = lockedMhz(dom);
    if (mhz != 0u) {
        return mhz;
    }
    const UINT32 index = perfIndex(dom);
    if (dom.lutOk && index < dom.table.entryCount) {
        return daguEpssKhzToMhz(dom.table.rows[index].freqKhz);
    }
    return 0u;
}

// The MHz of the row REG_PERF_STATE currently points at: what we asked the hardware to run.
// Paired with lockedMhz() (REG_DOMAIN_STATE, what it actually locked) this is the "req vs hw"
// comparison `cpu.freq` prints, which is how a silent hardware downclock shows up on the device.
static UINT32 requestedRowMhz(const EpssDomain &dom)
{
    const UINT32 index = perfIndex(dom);
    if (dom.lutOk && index < dom.table.entryCount) {
        return daguEpssKhzToMhz(dom.table.rows[index].freqKhz);
    }
    return 0u;
}

// Push one cluster's state into the monitor. Called after the readback and *after* gBoard.lock is
// dropped, so a reader is never serialised behind a REG_PERF_STATE write; a slot whose group mask
// is closed makes the publish a documented no-op rather than an error.
static VOID publishCluster(UINT32 domain)
{
    if (domain >= kDomainCount) {
        return;
    }
    const UINT32 first = daguEpssDomainFirstCpu(domain);
    const UINT32 count = daguEpssDomainCpuCount(domain);
    (VOID)daguEpssMonPublishRate(&gMon, first, count, (UINT64)publishedMhz(gBoard.domain[domain]));
    // The cluster index is a boot constant; republishing it on every event is what lets a DETAIL
    // mask raised after boot pick the value up (a masked publish stores nothing).
    (VOID)daguEpssMonPublishDomain(&gMon, first, count, (UINT64)domain);
}

// Register the slots and publish the boot state. Registration is a one-time structural change, so
// it happens after the probe (the values are known) and before the summary: a reader that arrives
// between here and applyMode() sees the rows the bootloader left, not an invalid slot.
static BOOL registerMonitor(VOID)
{
    if (!daguEpssMonRegister(&gMon)) {
        LOG_WARN(TAG_CPU, CPU_FREQ,
                 "EPSS: hwmonitor slots unavailable (table full); cpu.* values unpublished\n");
        return false;
    }
    for (UINT32 d = 0u; d < kDomainCount; d++) {
        publishCluster(d);
    }
    return true;
}

// The millivolts of the row the hardware reports, falling back to the boot row when the index is
// outside the decoded table (a bootloader choice we do not own).
static UINT32 currentMv(const EpssDomain &dom)
{
    const UINT32 index = perfIndex(dom);
    if (dom.lutOk && index < dom.table.entryCount) {
        return dom.table.rows[index].voltMv;
    }
    return dom.bootMv;
}

// The MHz window a caller can ask for, over the rows a selection may land on.
static VOID usableRange(const DaguEpssDomainTable &table, UINT32 *minMhz, UINT32 *maxMhz)
{
    UINT32 low = 0u;
    UINT32 high = 0u;
    BOOL any = false;
    for (UINT32 i = 0u; i < table.entryCount; i++) {
        if (!table.rows[i].usable) {
            continue;
        }
        const UINT32 mhz = daguEpssKhzToMhz(table.rows[i].freqKhz);
        if (!any) {
            low = mhz;
            high = mhz;
            any = true;
            continue;
        }
        if (mhz < low) {
            low = mhz;
        }
        if (mhz > high) {
            high = mhz;
        }
    }
    *minMhz = low;
    *maxMhz = high;
}

// One cluster on one line, used by the boot summary and by `cpu.freq`.
static VOID formatDomain(CHAR8 *buf, UINTN cap, UINT32 domain)
{
    const EpssDomain &dom = gBoard.domain[domain];
    if (dom.base == nullptr) {
        snprintf(buf, cap, "%s=none", kDomainShort[domain]);
        return;
    }

    UINT32 minMhz = 0u;
    UINT32 maxMhz = 0u;
    usableRange(dom.table, &minMhz, &maxMhz);

    CHAR8 fallback[20];
    fallback[0] = '\0';
    if (dom.table.coreCountFallback) {
        snprintf(fallback, sizeof(fallback), " ccF=%u", (unsigned)dom.table.fallbackCoreCount);
    }

    snprintf(buf, cap, "%s: idx=%u %uMHz %umV rows=%u/%u %u-%uMHz w=%u e=%u%s%s",
             kDomainShort[domain], (unsigned)perfIndex(dom), (unsigned)lockedMhz(dom),
             (unsigned)currentMv(dom), (unsigned)dom.table.entryCount,
             (unsigned)dom.table.usableCount, (unsigned)minMhz, (unsigned)maxMhz,
             (unsigned)dom.writes, (unsigned)dom.errs, fallback, dom.enabled ? "" : " off");
}

// ---------------------------------------------------------------------------------------------
// Mapping and probing.

// No part of the board can unmap these safely later (the same reason the HWMonitor drivers keep
// their windows for the lifetime of the kernel), so the teardown is only "stop using them".
static VOID dropWindows(VOID)
{
    for (UINT32 d = 0u; d < kDomainCount; d++) {
        gBoard.domain[d].base = nullptr;
    }
    gBoard.mapped = false;
}

static BOOL mapWindows(VOID)
{
    for (UINT32 d = 0u; d < kDomainCount; d++) {
        // The same mapping call the sensors/backlight/touch drivers make from this exact boot stage
        // (DaguHall.cpp:65-72): a plain physical descriptor, uncached, kept alive by the map.
        IOMemoryDescriptor *memory = IOMemoryDescriptor::withPhysicalAddress(
            (IOPhysicalAddress)daguEpssDomainBasePhys(d), (IOByteCount)DAGU_EPSS_WINDOW_BYTES,
            kIODirectionNone);
        if (memory == nullptr) {
            LOG_ERROR(TAG_CPU, CPU_FREQ, "EPSS domain %u: no memory descriptor\n", (unsigned)d);
            dropWindows();
            return false;
        }
        IOMemoryMap *mapping = memory->map(kIOMapAnywhere | kIOMapInhibitCache);
        memory->release();
        if (mapping == nullptr) {
            LOG_ERROR(TAG_CPU, CPU_FREQ, "EPSS domain %u: map failed\n", (unsigned)d);
            dropWindows();
            return false;
        }
        // The map object stays alive with the driver; its virtual address is the register window.
        gBoard.domain[d].base = reinterpret_cast<volatile UINT32 *>(mapping->getVirtualAddress());
        if (gBoard.domain[d].base == nullptr) {
            LOG_ERROR(TAG_CPU, CPU_FREQ, "EPSS domain %u: null virtual address\n", (unsigned)d);
            dropWindows();
            return false;
        }
    }
    gBoard.mapped = true;
    return true;
}

// Read the two LUTs, decode them, and record what the bootloader left running.
static VOID probeDomain(UINT32 domain)
{
    EpssDomain &dom = gBoard.domain[domain];
    if (dom.base == nullptr) {
        return;
    }

    UINT32 freqRows[kLutRows];
    UINT32 voltRows[kLutRows];
    for (UINT32 i = 0u; i < kLutRows; i++) {
        freqRows[i] =
            mmioRead(dom.base, DAGU_EPSS_REG_FREQ_LUT_TABLE + i * DAGU_EPSS_LUT_ROW_BYTES);
        voltRows[i] =
            mmioRead(dom.base, DAGU_EPSS_REG_VOLT_LUT_TABLE + i * DAGU_EPSS_LUT_ROW_BYTES);
    }

    // The observation is unconditional: it is what `cpu.lut` prints when the decode below refuses.
    daguEpssRawSummaryFill(freqRows, voltRows, kLutRows, &dom.raw);

    dom.enabled = daguEpssDomainEnabled(mmioRead(dom.base, DAGU_EPSS_REG_ENABLE));
    dom.bootIndex = perfIndex(dom);

    const UINT32 maxCores = daguEpssDomainMaxCores(domain);
    dom.lutOk = daguEpssParseLut(freqRows, voltRows, kLutRows, maxCores, &dom.table);
    if (!dom.lutOk &&
        daguEpssParseLutWithCoreCountFallback(freqRows, voltRows, kLutRows, maxCores, &dom.table)) {
        // Explicit, never silent. On SM8250-AC every normal row carries the logical LUT flag
        // (cc=4) on all three domains, so this path should never fire on this board; it stays as the
        // escape hatch for a table whose largest core_count is above that flag. Rows carrying fewer
        // cores stay excluded, so this cannot park a core.
        dom.lutOk = true;
        LOG_WARN(TAG_CPU, CPU_FREQ,
                 "EPSS %s: core_count reconcile cc=%u (lut flag %u), rows=%u\n",
                 kDomainLong[domain], (unsigned)dom.table.fallbackCoreCount, (unsigned)maxCores,
                 (unsigned)dom.table.entryCount);
    }

    // The boot row's rail, so `cpu.freq` can report a voltage even when the index is off-table.
    dom.bootMv = 0u;
    if (dom.lutOk && dom.bootIndex < dom.table.entryCount) {
        dom.bootMv = dom.table.rows[dom.bootIndex].voltMv;
    }
}

// ---------------------------------------------------------------------------------------------
// Writing one cluster.

// Move one cluster to one LUT row. DaguEpssCore.h answers whether the write is allowed at all
// (enabled domain, usable row, saved value expressible); this function owns the register write, the
// barrier, the settle poll and the readback. `quiet` turns the per-tick DVFS success path into
// LOG_DEBUG so the 50 ms governor does not flood the kernel serial log.
static BOOL writeIndex(UINT32 domain, UINT32 index, const CHAR8 *why, EpssOut *out, BOOL quiet)
{
    EpssDomain &dom = gBoard.domain[domain];
    CHAR8 line[224];

    if (dom.base == nullptr || !dom.lutOk) {
        dom.errs++;
        snprintf(line, sizeof(line), "[cpu] %s: no usable LUT, nothing written\r\n",
                 kDomainLong[domain]);
        if (out != nullptr) {
            out->line(line);
        }
        LOG_WARN(TAG_CPU, CPU_FREQ, "EPSS %s: write refused, no usable LUT\n", kDomainLong[domain]);
        return false;
    }

    if (gBoard.lock != nullptr) {
        IOLockLock(gBoard.lock);
    }

    const UINT32 before = perfIndex(dom);
    const UINT32 enable = mmioRead(dom.base, DAGU_EPSS_REG_ENABLE);
    daguEpssDomainStateReset(&dom.vote);
    // Every write votes with the *boot* index as its saved original, so a restore always goes back
    // to what the bootloader left rather than to the previous experiment.
    BOOL ok = daguEpssBeginVote(&dom.vote, dom.table, index, dom.bootIndex, enable);
    if (!ok) {
        dom.errs++;
        if (gBoard.lock != nullptr) {
            IOLockUnlock(gBoard.lock);
        }
        snprintf(line, sizeof(line), "[cpu] %s %s: refused (idx=%u rows=%u enabled=%u boot=%u)\r\n",
                 kDomainLong[domain], why, (unsigned)index, (unsigned)dom.table.entryCount,
                 (unsigned)(enable & 1u), (unsigned)dom.bootIndex);
        if (out != nullptr) {
            out->line(line);
        }
        LOG_WARN(TAG_CPU, CPU_FREQ, "EPSS %s %s: write refused idx=%u rows=%u enabled=%u\n",
                 kDomainLong[domain], why, (unsigned)index, (unsigned)dom.table.entryCount,
                 (unsigned)(enable & 1u));
        return false;
    }

    mmioWrite(dom.base, DAGU_EPSS_REG_PERF_STATE, index & DAGU_EPSS_PERF_INDEX_MASK);
    mmioBarrier();

    // Poll REG_DOMAIN_STATE in 50 us steps instead of a fixed 500 us wait: an ordinary row switch
    // settles in 100-200 us (so this returns sooner), while a big-cluster high-load switch that
    // takes 550-800 us still verifies inside the 1 ms budget instead of being counted as an error.
    ok = false;
    UINT32 waitedUs = 0u;
    for (;;) {
        const UINT32 domainState = mmioRead(dom.base, DAGU_EPSS_REG_DOMAIN_STATE);
        ok = daguEpssVerifyReadback(&dom.vote, dom.table, domainState,
                                    DAGU_EPSS_VERIFY_TOLERANCE_KHZ);
        if (ok || waitedUs >= kSettleMaxUs) {
            break;
        }
        IODelay(kSettlePollUs);
        waitedUs += kSettlePollUs;
    }

    const UINT32 after = perfIndex(dom);
    const UINT32 afterMhz = lockedMhz(dom);
    if (ok) {
        dom.writes++;
    } else {
        dom.errs++;
    }

    if (gBoard.lock != nullptr) {
        IOLockUnlock(gBoard.lock);
    }

    // The write and its readback are done: the cluster's new frequency is visible to every monitor
    // reader now, whether the readback verified or not (the register is the truth either way).
    publishCluster(domain);

    const UINT32 beforeMhz =
        daguEpssKhzToMhz(dom.table.rows[before < dom.table.entryCount ? before : index].freqKhz);
    snprintf(line, sizeof(line),
             "[cpu] %s %s: %u (%uMHz) -> req idx=%u %uMHz -> after idx=%u %uMHz (%s)\r\n",
             kDomainLong[domain], why, (unsigned)before, (unsigned)beforeMhz, (unsigned)index,
             (unsigned)daguEpssKhzToMhz(dom.table.rows[index].freqKhz), (unsigned)after,
             (unsigned)afterMhz, ok ? "verified" : "mismatch");
    if (out != nullptr) {
        out->line(line);
    }
    if (ok) {
        if (quiet) {
            LOG_DEBUG(TAG_CPU, CPU_FREQ, "EPSS %s %s: idx %u -> %u, %u -> %u MHz\n",
                      kDomainLong[domain], why, (unsigned)before, (unsigned)after,
                      (unsigned)beforeMhz, (unsigned)afterMhz);
        } else {
            LOG_INFO(TAG_CPU, CPU_FREQ, "EPSS %s %s: idx %u -> %u, %u -> %u MHz\n",
                     kDomainLong[domain], why, (unsigned)before, (unsigned)after,
                     (unsigned)beforeMhz, (unsigned)afterMhz);
        }
    } else {
        LOG_WARN(TAG_CPU, CPU_FREQ, "EPSS %s %s: readback idx=%u %uMHz != req idx=%u %uMHz\n",
                 kDomainLong[domain], why, (unsigned)after, (unsigned)afterMhz, (unsigned)index,
                 (unsigned)daguEpssKhzToMhz(dom.table.rows[index].freqKhz));
    }
    return ok;
}

// Put one cluster back on the index the bootloader left, and say whether a write was needed.
static BOOL restoreDomain(UINT32 domain, EpssOut *out)
{
    EpssDomain &dom = gBoard.domain[domain];
    CHAR8 line[200];
    if (dom.base == nullptr || !dom.enabled) {
        return false;
    }

    // The core's restore record is authoritative when a vote happened; otherwise the boot index is
    // still the value to be at, and if the register already holds it nothing is written at all.
    UINT32 target = dom.bootIndex;
    (void)daguEpssRestorePlan(&dom.vote, &target);
    const UINT32 before = perfIndex(dom);
    if (before == target) {
        snprintf(line, sizeof(line), "[cpu] %s reset: already on boot idx=%u (%uMHz)\r\n",
                 kDomainLong[domain], (unsigned)target, (unsigned)lockedMhz(dom));
        if (out != nullptr) {
            out->line(line);
        }
        publishCluster(domain);
        return true;
    }

    if (gBoard.lock != nullptr) {
        IOLockLock(gBoard.lock);
    }
    mmioWrite(dom.base, DAGU_EPSS_REG_PERF_STATE, target & DAGU_EPSS_PERF_INDEX_MASK);
    mmioBarrier();
    IODelay(kSettleUs);
    const UINT32 after = perfIndex(dom);
    const UINT32 afterMhz = lockedMhz(dom);
    if (gBoard.lock != nullptr) {
        IOLockUnlock(gBoard.lock);
    }

    publishCluster(domain);

    const BOOL ok = (after == target);
    if (!ok) {
        dom.errs++;
    }
    snprintf(line, sizeof(line), "[cpu] %s reset: boot idx=%u, %u -> %u (%uMHz, %s)\r\n",
             kDomainLong[domain], (unsigned)target, (unsigned)before, (unsigned)after,
             (unsigned)afterMhz, ok ? "back on boot row" : "readback mismatch");
    if (out != nullptr) {
        out->line(line);
    }
    LOG_INFO(TAG_CPU, CPU_FREQ, "EPSS %s reset: boot idx=%u -> %u %uMHz %s\n", kDomainLong[domain],
             (unsigned)target, (unsigned)after, (unsigned)afterMhz, ok ? "ok" : "mismatch");
    return ok;
}

// ---------------------------------------------------------------------------------------------
// Mode application.

// mode 0 changes nothing on the hardware; 1/2/3 select per cluster through DaguEpssCore.h and write.
static BOOL applyMode(UINT32 mode, EpssOut *out, const CHAR8 *why)
{
    gBoard.mode = mode;
    CHAR8 line[192];

    if (!daguEpssModeWrites(mode)) {
        snprintf(line, sizeof(line), "[cpu] mode %u (%s): frequencies left untouched\r\n",
                 (unsigned)mode, modeName(mode));
        if (out != nullptr) {
            out->line(line);
        }
        LOG_INFO(TAG_CPU, CPU_FREQ, "EPSS mode %u (%s): nothing written\n", (unsigned)mode,
                 modeName(mode));
        return true;
    }

    BOOL allOk = true;
    for (UINT32 d = 0u; d < kDomainCount; d++) {
        const EpssDomain &dom = gBoard.domain[d];
        if (dom.base == nullptr || !dom.lutOk || !dom.enabled) {
            allOk = false;
            snprintf(line, sizeof(line), "[cpu] %s: no usable table, mode %u skipped\r\n",
                     kDomainLong[d], (unsigned)mode);
            if (out != nullptr) {
                out->line(line);
            }
            LOG_WARN(TAG_CPU, CPU_FREQ, "EPSS %s: mode %u skipped (mapped=%u lut=%u en=%u)\n",
                     kDomainLong[d], (unsigned)mode, dom.base != nullptr ? 1u : 0u,
                     dom.lutOk ? 1u : 0u, dom.enabled ? 1u : 0u);
            continue;
        }
        UINT32 index = DAGU_EPSS_NO_INDEX;
        if (!daguEpssSelectForMode(dom.table, mode, d, &index)) {
            allOk = false;
            LOG_WARN(TAG_CPU, CPU_FREQ, "EPSS %s: mode %u selected nothing\n", kDomainLong[d],
                     (unsigned)mode);
            continue;
        }
        if (!writeIndex(d, index, why, out, false)) {
            allOk = false;
        }
    }
    return allOk;
}

// ---------------------------------------------------------------------------------------------
// Console output.

// The three clusters' max/avg busy% from one sample.
static VOID formatBusyClusters(const DaguCpuLoadSample &sample, CHAR8 *buf, UINTN cap)
{
    snprintf(buf, cap, "L max=%u avg=%u | G max=%u avg=%u | P max=%u avg=%u",
             (unsigned)sample.max_busy_pct[0], (unsigned)sample.avg_busy_pct[0],
             (unsigned)sample.max_busy_pct[1], (unsigned)sample.avg_busy_pct[1],
             (unsigned)sample.max_busy_pct[2], (unsigned)sample.avg_busy_pct[2]);
}

static VOID printLoadSample(const EpssOut &out, const DaguCpuLoadSample &sample,
                            const CHAR8 *window)
{
    CHAR8 line[224];
    snprintf(line, sizeof(line),
             "[cpu] load busy%% c0..c3=%u %u %u %u | c4..c6=%u %u %u | c7=%u (window=%s)\r\n",
             (unsigned)sample.busy_pct[0], (unsigned)sample.busy_pct[1],
             (unsigned)sample.busy_pct[2], (unsigned)sample.busy_pct[3],
             (unsigned)sample.busy_pct[4], (unsigned)sample.busy_pct[5],
             (unsigned)sample.busy_pct[6], (unsigned)sample.busy_pct[7], window);
    out.line(line);

    CHAR8 clusters[160];
    formatBusyClusters(sample, clusters, sizeof(clusters));
    snprintf(line, sizeof(line), "[cpu] load cluster %s\r\n", clusters);
    out.line(line);
}

static VOID printStatus(const EpssOut &out)
{
    CHAR8 line[200];
    snprintf(line, sizeof(line), "[cpu] EPSS mode=%u (%s) windows=%u ready=%u lock=%u\r\n",
             (unsigned)gBoard.mode, modeName(gBoard.mode), gBoard.mapped ? 1u : 0u,
             gBoard.ready ? 1u : 0u, gBoard.lock != nullptr ? 1u : 0u);
    out.line(line);

    for (UINT32 d = 0u; d < kDomainCount; d++) {
        CHAR8 body[160];
        formatDomain(body, sizeof(body), d);
        snprintf(line, sizeof(line), "[cpu] %s %s (CPU%u..CPU%u)\r\n", kDomainLong[d], body,
                 (unsigned)daguEpssDomainFirstCpu(d),
                 (unsigned)(daguEpssDomainFirstCpu(d) + daguEpssDomainCpuCount(d) - 1u));
        out.line(line);
    }

    // Every cluster's real readback next to the row we asked for: REG_DOMAIN_STATE is the
    // hardware's own LVAL report, so a request that silently settled lower is visible here.
    for (UINT32 d = 0u; d < kDomainCount; d++) {
        snprintf(line, sizeof(line), "[cpu] %s hw=%uMHz req=%uMHz\r\n", kDomainLong[d],
                 (unsigned)dagu_epss_read_actual_mhz(d),
                 (unsigned)requestedRowMhz(gBoard.domain[d]));
        out.line(line);
    }

    // Tail: the last sampled busy% for the three clusters. If no valid sample exists yet, take a
    // single baseline (no sleep -- cpu.freq must stay a fast status command) so the next command
    // already has a reference point.
    if (gCpuLoadHaveLast) {
        CHAR8 clusters[160];
        formatBusyClusters(gCpuLoadLast, clusters, sizeof(clusters));
        snprintf(line, sizeof(line), "[cpu] busy(last sample) %s\r\n", clusters);
        out.line(line);
    } else {
        DaguCpuLoadSample sample{};
        if (dagu_epss_sample_cpu_load(&sample) && sample.valid) {
            CHAR8 clusters[160];
            formatBusyClusters(sample, clusters, sizeof(clusters));
            snprintf(line, sizeof(line), "[cpu] busy(last sample) %s\r\n", clusters);
            out.line(line);
        } else {
            out.line("[cpu] busy(last sample) none yet (run cpu.load)\r\n");
        }
    }

    // The governor's own view last: enabled state, counters, effective caps and per-cluster
    // request vs readback. Kept as one buffer (it already contains its own CRLF lines).
    CHAR8 dvfs[DAGU_CPU_DVFS_STATUS_CAP];
    dagu_cpu_dvfs_format_status(dvfs, sizeof(dvfs));
    out.line(dvfs);
}

// The rows of one cluster, compact enough for a serial console. A cluster whose decode was refused
// prints the first raw (frequency, voltage) words instead: that is the only honest answer to "why".
static VOID dumpDomain(const EpssOut &out, UINT32 domain)
{
    const EpssDomain &dom = gBoard.domain[domain];
    CHAR8 line[224];

    if (dom.base == nullptr) {
        snprintf(line, sizeof(line), "[cpu] LUT%u %s: window not mapped\r\n", (unsigned)domain,
                 kDomainLong[domain]);
        out.line(line);
        return;
    }

    UINT32 minMhz = 0u;
    UINT32 maxMhz = 0u;
    usableRange(dom.table, &minMhz, &maxMhz);
    snprintf(line, sizeof(line),
             "[cpu] LUT%u %s CPUs%u..%u (%u phys core%s, lut cc=%u) idx=%u %uMHz %umV rows=%u "
             "usable=%u %u-%uMHz cc=0x%x%s\r\n",
             (unsigned)domain, kDomainLong[domain], (unsigned)daguEpssDomainFirstCpu(domain),
             (unsigned)(daguEpssDomainFirstCpu(domain) + daguEpssDomainCpuCount(domain) - 1u),
             (unsigned)daguEpssDomainPhysicalCores(domain),
             daguEpssDomainPhysicalCores(domain) == 1u ? "" : "s",
             (unsigned)daguEpssDomainMaxCores(domain), (unsigned)perfIndex(dom),
             (unsigned)lockedMhz(dom), (unsigned)currentMv(dom), (unsigned)dom.table.entryCount,
             (unsigned)dom.table.usableCount, (unsigned)minMhz, (unsigned)maxMhz,
             (unsigned)dom.table.observedCoreMask,
             dom.table.coreCountFallback ? " (core_count reconciled)" : "");
    out.line(line);

    if (!dom.lutOk) {
        snprintf(line, sizeof(line),
                 "[cpu] LUT%u: decode refused; raw scan=%u rows cc=0x%x uniform=%u/%u volt=%u\r\n",
                 (unsigned)domain, (unsigned)dom.raw.rawRows,
                 (unsigned)dom.raw.observedCoreMask, dom.raw.uniformCoreCount ? 1u : 0u,
                 (unsigned)dom.raw.uniformCoreValue, dom.raw.allVoltNonZero ? 1u : 0u);
        out.line(line);

        // The first eight words verbatim: frequency word then voltage word, in hex.
        CHAR8 raw[192];
        raw[0] = '\0';
        UINTN used = 0u;
        for (UINT32 i = 0u; i < DAGU_EPSS_RAW_DIAG_ROWS && i < dom.raw.rawRows; i++) {
            const INT32 wrote =
                snprintf(raw + used, sizeof(raw) - used, "%s(0x%08x,0x%08x)", i == 0u ? "" : " ",
                         (unsigned)dom.raw.firstFreqWord[i], (unsigned)dom.raw.firstVoltWord[i]);
            if (wrote <= 0 || (UINTN)wrote >= sizeof(raw) - used) {
                break;
            }
            used += (UINTN)wrote;
        }
        snprintf(line, sizeof(line), "[cpu] LUT%u raw:%s\r\n", (unsigned)domain, raw);
        out.line(line);
        return;
    }

    for (UINT32 i = 0u; i < dom.table.entryCount; i++) {
        const DaguEpssLutRow &row = dom.table.rows[i];
        const CHAR8 *why = row.usable ? "" : (row.highTemp ? " [thermal]" : " [boost]");
        snprintf(line, sizeof(line), "[cpu]   [%2u] %5u MHz %4u mV (cc=%u)%s\r\n", (unsigned)i,
                 (unsigned)daguEpssKhzToMhz(row.freqKhz), (unsigned)row.voltMv,
                 (unsigned)row.coreCount, why);
        out.line(line);
    }
}

static VOID printHelp(const EpssOut &out)
{
    out.line("[cpu] commands: cpu.freq | cpu.load | cpu.lut [0|1|2] | cpu.thermal | cpu.help\r\n");
    out.line("[cpu] cpu.freq                   current mode and each cluster's idx/MHz/mV, LUT row "
             "count, MHz window, write counters, hw/req readback, last busy sample and DVFS status\r\n");
    out.line("[cpu] cpu.freq <0|1|2> <mhz>      highest usable row at or below <mhz>; a target below "
             "the slowest row lands on the slowest row\r\n");
    out.line("[cpu] cpu.freq <0|1|2> idx <N>    that cluster's usable LUT index N directly\r\n");
    out.line("[cpu] cpu.freq mode <0|1|2|3|4>   0 = report only; 1 = conservative ceiling; "
             "2 = balanced; 3 = top of the table; 4 = dynamic 50 ms governor (conservative "
             "initial rows, then thermal caps)\r\n");
    out.line("[cpu] cpu.freq reset              all three clusters back to the index the bootloader "
             "left\r\n");
    out.line("[cpu] cpu.load                   sample 8-core busy% (c0..3 / c4..6 / c7) and the three "
             "clusters' max/avg; first call takes a 100 ms baseline window, later calls show the "
             "window since the last sample\r\n");
    out.line("[cpu] cpu.lut [0|1|2]             every decoded row of one cluster (0 = little, "
             "1 = big, 2 = prime) or of all three\r\n");
    out.line("[cpu] cpu.thermal                current vskin (mC), gold/prime/gpu cap MHz, each "
             "level and the fallback/clamped flags\r\n");
    out.line("[cpu] clusters: 0 = little CPU0..3, 1 = big CPU4..6, 2 = prime CPU7. An explicit "
             "cpu.freq write happens even when dagu-epss=0 at boot: that is the operator asking.\r\n");
}

// `cpu.thermal`: the caps the thermal shell last decided (seqlock snapshot). If no poll has run
// yet (modes 0..3 do not start the governor's 2 s refresh), take one sample now via the null-out
// entry point, which lazily initialises the thermal shell as well.
static VOID handleThermal(EpssOut &out, const CHAR8 *cursor)
{
    const CHAR8 *p = skipSpaces(cursor);
    if (*p != '\0' && *p != '\r' && *p != '\n') {
        out.line("[cpu] usage: cpu.thermal\r\n");
        return;
    }

    DaguThermalCaps caps;
    if (!dagu_thermal_get_caps(&caps)) {
        (VOID)dagu_thermal_poll_once(nullptr);
        if (!dagu_thermal_get_caps(&caps)) {
            out.line("[cpu] thermal: no valid caps yet\r\n");
            return;
        }
    }

    CHAR8 line[224];
    snprintf(line, sizeof(line),
             "[cpu] thermal vskin=%dmC gold=%uMHz L%u prime=%uMHz L%u gpu=%uMHz L%u "
             "fallback=%u clamped=%u\r\n",
             (int)caps.vskinMc, (unsigned)caps.goldCapMhz, (unsigned)caps.goldLevel,
             (unsigned)caps.primeCapMhz, (unsigned)caps.primeLevel, (unsigned)caps.gpuCapMhz,
             (unsigned)caps.gpuLevel, (unsigned)(caps.tsensFallback ? 1u : 0u),
             (unsigned)(caps.tsensClamped ? 1u : 0u));
    out.line(line);
}

// ---------------------------------------------------------------------------------------------
// `cpu.*` parsing.

static VOID handleFreq(EpssOut &out, const CHAR8 *cursor)
{
    const CHAR8 *p = skipSpaces(cursor);
    if (*p == '\0' || *p == '\r' || *p == '\n') {
        printStatus(out);
        return;
    }

    if (takeKeyword(&p, "help")) {
        printHelp(out);
        return;
    }

    if (takeKeyword(&p, "mode")) {
        UINT32 mode = 0u;
        if (!parseDecimal(&p, &mode) || mode > DAGU_EPSS_MODE_MAX) {
            out.line("[cpu] usage: cpu.freq mode <0|1|2|3|4>\r\n");
            return;
        }
        // Static modes must stop the 50 ms governor first, or its next tick would overwrite the
        // row we are about to write. Dynamic mode also programs the conservative rows before the
        // governor is enabled, so mode 4 has the same safe starting point as a mode-4 boot.
        dagu_cpu_dvfs_set_enabled(false);
        (void)applyMode(mode, &out, "mode");
        if (mode == DAGU_EPSS_MODE_DYNAMIC) {
            dagu_cpu_dvfs_set_enabled(true);
        }
        return;
    }

    if (takeKeyword(&p, "reset")) {
        dagu_cpu_dvfs_set_enabled(false);
        for (UINT32 d = 0u; d < kDomainCount; d++) {
            if (!restoreDomain(d, &out)) {
                CHAR8 line[128];
                snprintf(line, sizeof(line), "[cpu] %s reset: nothing to restore\r\n",
                         kDomainLong[d]);
                out.line(line);
            }
        }
        return;
    }

    UINT32 domain = 0u;
    if (!parseDecimal(&p, &domain) || domain >= kDomainCount) {
        out.line("[cpu] usage: cpu.freq | cpu.freq <0|1|2> <mhz> | cpu.freq <0|1|2> idx <N> | "
                 "cpu.freq mode <0|1|2|3|4> | cpu.freq reset\r\n");
        return;
    }

    if (takeKeyword(&p, "idx")) {
        UINT32 index = 0u;
        if (!parseDecimal(&p, &index)) {
            out.line("[cpu] usage: cpu.freq <0|1|2> idx <N>\r\n");
            return;
        }
        dagu_cpu_dvfs_set_enabled(false);
        (void)writeIndex(domain, index, "idx", &out, false);
        return;
    }

    UINT32 mhz = 0u;
    if (!parseDecimal(&p, &mhz)) {
        out.line("[cpu] usage: cpu.freq <0|1|2> <mhz> or cpu.freq <0|1|2> idx <N>\r\n");
        return;
    }

    const EpssDomain &dom = gBoard.domain[domain];
    if (dom.base == nullptr || !dom.lutOk) {
        CHAR8 line[128];
        snprintf(line, sizeof(line), "[cpu] %s: no usable LUT, target %u MHz not applied\r\n",
                 kDomainLong[domain], (unsigned)mhz);
        out.line(line);
        return;
    }
    UINT32 index = DAGU_EPSS_NO_INDEX;
    if (!daguEpssSelectIndex(dom.table, mhz, &index)) {
        out.line("[cpu] no usable row for that target\r\n");
        return;
    }
    dagu_cpu_dvfs_set_enabled(false);
    (void)writeIndex(domain, index, "mhz", &out, false);
}

static VOID handleLut(EpssOut &out, const CHAR8 *cursor)
{
    const CHAR8 *p = skipSpaces(cursor);
    if (*p == '\0' || *p == '\r' || *p == '\n') {
        for (UINT32 d = 0u; d < kDomainCount; d++) {
            dumpDomain(out, d);
        }
        return;
    }

    UINT32 domain = 0u;
    if (!parseDecimal(&p, &domain) || domain >= kDomainCount) {
        out.line("[cpu] usage: cpu.lut [0|1|2]\r\n");
        return;
    }
    dumpDomain(out, domain);
}

static VOID handleLoad(EpssOut &out, const CHAR8 *cursor)
{
    const CHAR8 *p = skipSpaces(cursor);
    if (*p != '\0' && *p != '\r' && *p != '\n') {
        out.line("[cpu] usage: cpu.load\r\n");
        return;
    }

    DaguCpuLoadSample sample{};
    if (!dagu_epss_sample_cpu_load(&sample)) {
        out.line("[cpu] load: sample unavailable (another sample in flight?)\r\n");
        return;
    }

    BOOL freshWindow = false;
    if (!sample.valid) {
        // First sample ever: it only recorded the baseline. Wait a short interval and take the
        // second sample, so the command always answers with real percentages.
        IOSleep(kLoadWindowMs);
        freshWindow = true;
        if (!dagu_epss_sample_cpu_load(&sample) || !sample.valid) {
            out.line("[cpu] load: baseline recorded, no delta yet; run cpu.load again\r\n");
            return;
        }
    }
    printLoadSample(out, sample, freshWindow ? "100ms" : "since-last-sample");
}

}  // namespace

// ---------------------------------------------------------------------------------------------
// Exports.

extern "C" BOOL dagu_epss_sample_cpu_load(DaguCpuLoadSample *out)
{
    if (out == nullptr) {
        return false;
    }
    dagu_cpu_load_sample_clear(out);

    // One sampler at a time: a concurrent caller gets false rather than a torn baseline, and no
    // caller ever blocks another (the console and a future governor stay independent).
    if (__atomic_exchange_n(&gCpuLoadSampling, 1u, __ATOMIC_ACQUIRE) != 0u) {
        return false;
    }

    DaguCpuTicks ticks[DAGU_CPU_LOAD_CORE_COUNT] = {};
    for (UINT32 cpu = 0u; cpu < DAGU_CPU_LOAD_CORE_COUNT; cpu++) {
        // XNU's scheduler table is the external global `processor_array[]` and the counters are
        // filled by `processor_cpu_load_info()`; both were verified as non-static, external
        // symbols in kernel.macho (`nm -m`: (__DATA,__common) external _processor_array,
        // (__TEXT_EXEC,__text) external _processor_cpu_load_info). Read-only: no register writes.
        processor_t processor = processor_array[cpu];
        if (processor == PROCESSOR_NULL) {
            continue;  // a missing CPU contributes a zero delta, never a made-up percentage
        }
        // `natural_t` is the XNU prototype's own element type for processor_cpu_load_info();
        // it is the same 32-bit unsigned type as UINT32 on arm64.
        natural_t raw[CPU_STATE_MAX] = {0u, 0u, 0u, 0u};
        processor_cpu_load_info(processor, raw);
        ticks[cpu].user = (UINT32)raw[CPU_STATE_USER];
        ticks[cpu].system = (UINT32)raw[CPU_STATE_SYSTEM];
        ticks[cpu].idle = (UINT32)raw[CPU_STATE_IDLE];
        ticks[cpu].nice = (UINT32)raw[CPU_STATE_NICE];
    }

    const BOOL ok = dagu_cpu_load_step(&gCpuLoadState, ticks, DAGU_CPU_LOAD_CORE_COUNT, out);
    if (ok && out->valid) {
        gCpuLoadLast = *out;
        gCpuLoadHaveLast = true;
        // Optional: if the monitor table was full at boot every handle is invalid and the publish
        // is a no-op; the sampler itself is unaffected.
        (VOID)daguEpssMonPublishBusy(&gMon, out);
    }
    __atomic_store_n(&gCpuLoadSampling, 0u, __ATOMIC_RELEASE);
    return ok;
}

extern "C" VOID dagu_epss_init(VOID)
{
    if (__atomic_exchange_n(&gInitClaim, 1u, __ATOMIC_ACQ_REL) != 0u) {
        return;  // already claimed: the probe runs exactly once
    }

    // Open this module's own I/W/E bits for TAG_CPU::CPU_FREQ without disturbing a sibling TAG_CPU
    // sub-module, then let dagu-log-cpu-{v,d,i,w,e} override per level.
    {
        constexpr UINT64 kOwn = DEBUGUTIL_SUB_BIT(CPU_FREQ);
        constexpr UINT32 kLevels = MASK_I | MASK_W | MASK_E;
        for (UINT32 lvl = LVL_V; lvl < LVL_COUNT; lvl++) {
            if ((kLevels & (1u << lvl)) == 0u) {
                continue;
            }
            const LevelIdx level = static_cast<LevelIdx>(lvl);
            DebugUtil::SetMask(TAG_CPU, level, DebugUtil::GetMask(TAG_CPU, level) | kOwn);
        }
        DebugUtil::ApplyBootArgs(TAG_CPU, MASK_ALL);
    }

    // `dagu-epss=<mode>`; absent, unparsed or out of range means mode 0, which is the board default
    // and the reason this driver can be linked into every build without changing a frequency.
    UINT32 mode = DAGU_EPSS_MODE_READONLY;
    if (!PE_parse_boot_argn(DAGU_EPSS_BOOTARG, &mode, sizeof(mode)) ||
        mode > DAGU_EPSS_MODE_MAX) {
        mode = DAGU_EPSS_MODE_READONLY;
    }
    gBoard.mode = mode;

    gBoard.lock = IOLockAlloc();
    if (gBoard.lock == nullptr) {
        // Not fatal: the writes stay correct, they are only not serialised between two console
        // connections. Said once at the probe instead of on every command.
        LOG_WARN(TAG_CPU, CPU_FREQ, "EPSS: IOLockAlloc failed; REG_PERF_STATE writes unlocked\n");
    }

    if (!mapWindows()) {
        LOG_ERROR(TAG_CPU, CPU_FREQ, "EPSS: windows unavailable; cpu.* will report nothing\n");
        return;
    }

    for (UINT32 d = 0u; d < kDomainCount; d++) {
        probeDomain(d);
        if (gBoard.domain[d].base != nullptr && gBoard.domain[d].lutOk &&
            gBoard.domain[d].enabled) {
            gBoard.ready = true;
        }
    }

    // Register the monitor slots with the decoded boot rows in hand. Mode 0 publishes and returns,
    // modes 1..3 republish each cluster from writeIndex() right after its readback.
    (VOID)registerMonitor();

    // One line, every boot: exactly what the three clusters hold and where they are running. This is
    // the whole point of mode 0 -- it is the measurement that says whether the DT's four-core claim
    // is what the SRAM actually holds.
    {
        CHAR8 body[kDomainCount][160];
        CHAR8 line[560];
        for (UINT32 d = 0u; d < kDomainCount; d++) {
            formatDomain(body[d], sizeof(body[d]), d);
        }
        snprintf(line, sizeof(line), "EPSS mode=%u (%s) %s %s %s\r\n", (unsigned)mode, modeName(mode),
                 body[0], body[1], body[2]);
        LOG_INFO(TAG_CPU, CPU_FREQ, "%s", line);
    }

    if (daguEpssModeWrites(mode)) {
        // Modes 1..3 write their fixed caps; mode 4 first writes the conservative mode-1 rows so
        // the domains are safe before the governor thread exists.
        (void)applyMode(mode, nullptr, "boot");
    }

    if (mode == DAGU_EPSS_MODE_DYNAMIC) {
        // Mode 4: start the 2 s thermal refresh first, then the 50 ms governor whose tick reads
        // its caps. Both are idempotent and keep their own .bss state.
        dagu_thermal_init();
        dagu_cpu_dvfs_init();
    }
}

// ---------------------------------------------------------------------------------------------
// Execution-layer thin interfaces driven by DaguCpuDvfs.cpp.

extern "C" BOOL dagu_epss_is_ready(VOID)
{
    return gBoard.ready;
}

extern "C" UINT32 dagu_epss_get_boot_mode(VOID)
{
    return gBoard.mode;
}

extern "C" UINT32 dagu_epss_get_current_mhz(UINT32 domain)
{
    if (domain >= kDomainCount) {
        return 0u;
    }
    return publishedMhz(gBoard.domain[domain]);
}

// Live REG_DOMAIN_STATE read. The SM8250-AC (kona) data block puts DOMAIN_STATE at 0x020
// (qcom-cpufreq-hw.c:110-115); the driver maps the full 0x1000 window, so the offset is inside
// it. bits[7:0] are the LVAL the controller locked, one LVAL = 19.2 MHz
// (qcom-cpufreq-hw.c:142). Returns 0 when the domain is invalid or the window is unmapped.
extern "C" UINT32 dagu_epss_read_actual_mhz(UINT32 domain)
{
    if (domain >= kDomainCount) {
        return 0u;
    }
    return lockedMhz(gBoard.domain[domain]);
}

// Program one cluster for the governor. Only a usable row (core_count == maxCores, i.e. never
// the cc=3 park-a-core/boost rows) is ever selected. When the selected index is already the one
// REG_PERF_STATE holds, no MMIO write happens at all and the row's MHz is returned; otherwise
// writeIndex() performs the write, the barrier/settle/readback verification against
// REG_DOMAIN_STATE, and republishes cpu.<0..7>.freq_mhz.
extern "C" BOOL dagu_epss_set_domain_mhz(UINT32 domain, UINT32 targetMhz, UINT32 *outAppliedMhz)
{
    if (outAppliedMhz != nullptr) {
        *outAppliedMhz = 0u;
    }
    if (domain >= kDomainCount) {
        return false;
    }
    EpssDomain &dom = gBoard.domain[domain];
    if (dom.base == nullptr || !dom.lutOk || !dom.enabled) {
        return false;
    }
    UINT32 index = DAGU_EPSS_NO_INDEX;
    if (!daguEpssSelectIndex(dom.table, targetMhz, &index)) {
        return false;
    }
    // The governor only ever runs a row carrying the domain's logical core flag: a reconciled
    // over-declared table (usable via the fallback parser) is not a row this path may write.
    const DaguEpssLutRow &row = dom.table.rows[index];
    if (!row.usable || row.coreCount != dom.table.maxCores) {
        return false;
    }
    const UINT32 appliedMhz = daguEpssKhzToMhz(row.freqKhz);
    if (perfIndex(dom) == index) {
        // Already on this row: skip the register write, but tell the caller what is running.
        if (outAppliedMhz != nullptr) {
            *outAppliedMhz = appliedMhz;
        }
        return true;
    }
    if (!writeIndex(domain, index, "dvfs", nullptr, true)) {
        return false;
    }
    if (outAppliedMhz != nullptr) {
        *outAppliedMhz = appliedMhz;
    }
    return true;
}

extern "C" BOOL dagu_epss_handle_command(const CHAR8 *cmd, VOID (*emit)(VOID *, const CHAR8 *),
                                         VOID *ctx)
{
    if (cmd == nullptr || emit == nullptr) {
        return false;
    }

    const CHAR8 *p = skipSpaces(cmd);
    // Only the cpu.* family is ours; every other command falls through to the console.
    if (!(p[0] == 'c' && p[1] == 'p' && p[2] == 'u' && p[3] == '.')) {
        return false;
    }

    // The archive can be reachable through the console before the board glue reached its init call
    // (a boot argument that turns the display path off, for instance). Initialising lazily keeps
    // `cpu.*` answerable either way; the init itself is idempotent.
    if (__atomic_load_n(&gInitClaim, __ATOMIC_ACQUIRE) == 0u) {
        dagu_epss_init();
    }

    EpssOut out = {emit, ctx};
    const CHAR8 *tokenEnd = p;
    while (*tokenEnd != '\0' && *tokenEnd != ' ' && *tokenEnd != '\t' && *tokenEnd != '\r' &&
           *tokenEnd != '\n') {
        tokenEnd++;
    }
    const UINTN tokenLen = (UINTN)(tokenEnd - p);
    const CHAR8 *rest = tokenEnd;

    if (tokenLen == 8u && p[4] == 'h' && p[5] == 'e' && p[6] == 'l' && p[7] == 'p') {
        printHelp(out);
        return true;
    }
    if (tokenLen == 7u && p[4] == 'l' && p[5] == 'u' && p[6] == 't') {
        handleLut(out, rest);
        return true;
    }
    if (tokenLen == 8u && p[4] == 'l' && p[5] == 'o' && p[6] == 'a' && p[7] == 'd') {
        handleLoad(out, rest);
        return true;
    }
    if (tokenLen == 8u && p[4] == 'f' && p[5] == 'r' && p[6] == 'e' && p[7] == 'q') {
        handleFreq(out, rest);
        return true;
    }
    if (tokenLen == 11u && p[4] == 't' && p[5] == 'h' && p[6] == 'e' && p[7] == 'r' &&
        p[8] == 'm' && p[9] == 'a' && p[10] == 'l') {
        handleThermal(out, rest);
        return true;
    }

    out.line("[cpu] unknown cpu command; try cpu.help\r\n");
    return true;
}

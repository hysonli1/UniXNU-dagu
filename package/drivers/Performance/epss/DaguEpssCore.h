// SPDX-License-Identifier: BSD-2-Clause-Patent
// SM8250-AC EPSS frequency-planning core for the dagu board (Xiaomi Pad 5 Pro 12.4).
//
// The EPSS (Embedded Power and Performance Service) block on this SoC exposes one register
// window per CPU cluster: a frequency LUT and a voltage LUT in SRAM, an enable bit, the index
// of the row the hardware is currently running, and the hardware's own report of the LVAL it
// locked (representing the real post-DCVSH clock). qcom-cpufreq-hw.c reads the two LUTs to
// build a policy table and writes REG_PERF_STATE to move. That is the whole interface, and it
// lives in three windows:
//
//   domain 0  0x18591000  CPU0..CPU3  (4x Silver, "little")
//   domain 1  0x18592000  CPU4..CPU6  (3x Gold,   "big")
//   domain 2  0x18593000  CPU7       (1x Prime,  "prime")
//
// (refs/dagu/kernel_devicetree/qcom/kona.dtsi:322-325 for the base addresses; the register
// offsets are the kona/qcom_cpufreq_hw_data row of qcom-cpufreq-hw.c:110-115: ENABLE 0x000,
// DOMAIN_STATE 0x020, FREQ_LUT_TABLE 0x100, VOLT_LUT_TABLE 0x200, PERF_STATE 0x320.)
//
// This header is the half of the M4-B work that has no hardware in it: given the raw LUT rows
// and the raw enable/perf-state registers, decide which row (if any) is safe to select, remember
// what was there before, verify the hardware really moved, and put it back. PlatformPower.cpp
// (and whatever owns the MMIO mapping in a later revision) owns the other half -- the mapping,
// the barrier and the writel -- and calls into here. Keeping the decision here means a host
// test can check every refusal, including the ones that only happen when a cluster is running
// hot, without a kernel, an IOKit header or a device.
//
// The safety red lines, in the order they matter:
//
//   1. Never write a row the hardware would run with fewer cores than the cluster has. The LUT
//      is shared by every core in the cluster; a row whose core_count field is maxCores-1 is the
//      "one core parked because the cluster is at its thermal ceiling" alternative the DCVSH
//      interrupt path swaps in (qcom-cpufreq-hw.c:489-517), and a row with fewer cores still is
//      the single-core turbo/boost entry (CPUFREQ_BOOST_FREQ). Both are excluded here: only
//      core_count == maxCores is usable. A wrong index there is a hang or a thermal trip, not a
//      slower machine.
//   2. Never select above the requested cap. The caller's cap is a ceiling in MHz; the selected
//      frequency is always <= it. When the cap is below the lowest usable row the lowest usable
//      row is selected instead (a CPU cannot run at 0 MHz), which is the documented, deliberate
//      exception.
//   3. Never write when we do not understand the table. A non-monotonic or empty LUT, a LUT
//      whose rows are all high-temperature/boost entries, or a zero-length table makes the whole
//      parse fail, and the caller is expected to abandon that domain entirely rather than guess.
//   4. Never write without a saved original. REG_PERF_STATE is the only state we change, so the
//      value read before the first write is what restore puts back; an unvoted domain restores
//      to a no-op instead of writing a value nobody asked for.
//   5. Never reinterpret a core_count silently. Red line 1 makes core_count == maxCores the only
//      usable shape, and that stays true with `maxCores` = the SM8250-AC logical LUT flag (4 on all
//      three domains -- see the domain-geometry note; the physical clusters are 4/3/1 and irrelevant
//      to the field). If firmware ever writes a table whose largest core_count is instead ABOVE that
//      flag, daguEpssParseLut() refuses it.
//      The *explicit* alternative, daguEpssParseLutWithCoreCountFallback(), reconciles it only when
//      the table's LARGEST core_count is GREATER than the flag -- an over-declaration does not park
//      a core, an under-declaration does, which is why `coreCount < maxCores` is still refused --
//      and only when every row carrying that largest value has a non-zero voltage. Rows with fewer
//      cores stay excluded exactly as before (on this board those are the cc=3 skip rows). It then
//      answers with coreCountFallback=true and records the value it accepted, so a caller can never
//      mistake a reconciled table for a measured one.
//
// Zero IOKit, zero XNU, zero libc, zero allocation, zero global state: every function here is a
// pure transformation of its arguments, which is also what makes the host test meaningful and
// what keeps this header compilable in the kernel TU that owns the MMIO window.
//
// Language: C++11 and later (references, nullptr), no exceptions, no RTTI, no floating point, so
// it builds under the kernel TU's -fno-exceptions -fno-rtti -mgeneral-regs-only flags.
#ifndef DAGU_EPSS_CORE_H
#define DAGU_EPSS_CORE_H

#include "types.h"

// ---------------------------------------------------------------------------------------------
// Domains and windows.
#define DAGU_EPSS_DOMAIN_COUNT       3u

// LUT_MAX_ENTRIES in qcom-cpufreq-hw.c:22, and qcom,lut-row-size = <4> in kona.dtsi:332: each
// LUT row is one 32-bit word in both tables.
#define DAGU_EPSS_LUT_MAX_ROWS       40u
#define DAGU_EPSS_REG_BYTES          4u
#define DAGU_EPSS_LUT_ROW_BYTES      DAGU_EPSS_REG_BYTES

// How many raw LUT words a refused decode keeps for `cpu.lut` to print: eight is enough for an
// operator to recognise the ladder's shape and the core_count field in the first two words.
#define DAGU_EPSS_RAW_DIAG_ROWS      8u
// Domain 0's window; the other two are 0x1000 apart (kona.dtsi:322-325).
#define DAGU_EPSS_BASE_PHYS_0        0x18591000ULL
#define DAGU_EPSS_DOMAIN_STRIDE      0x1000ULL
#define DAGU_EPSS_WINDOW_BYTES       0x1000u

// Register offsets, qcom-cpufreq-hw.c:110-115 (the kona variant of the data block).
#define DAGU_EPSS_REG_ENABLE         0x000u
#define DAGU_EPSS_REG_DOMAIN_STATE   0x020u
#define DAGU_EPSS_REG_FREQ_LUT_TABLE 0x100u
#define DAGU_EPSS_REG_VOLT_LUT_TABLE 0x200u
#define DAGU_EPSS_REG_PERF_STATE     0x320u

// Clocks. XO is 19.2 MHz and each frequency-LUT LVAL counts those cycles; the "alternate" clock
// scales GPLL0/2 and is what a src=0 row means (qcom-cpufreq-hw.c:477-480, kona.dtsi "alternate").
#define DAGU_EPSS_XO_KHZ             19200u
#define DAGU_EPSS_ALT_CLK_KHZ        300000u

// Field layout, qcom-cpufreq-hw.c:23 and 467-473.
#define DAGU_EPSS_LUT_SRC_SHIFT       30u
#define DAGU_EPSS_LUT_SRC_MASK        0x3u
#define DAGU_EPSS_LUT_CORE_COUNT_SHIFT 16u
#define DAGU_EPSS_LUT_CORE_COUNT_MASK 0x7u
#define DAGU_EPSS_LUT_LVAL_MASK       0xFFu
#define DAGU_EPSS_VOLT_MV_MASK        0xFFFu
#define DAGU_EPSS_VOLT_VC_SHIFT       16u
#define DAGU_EPSS_VOLT_VC_MASK        0x3Fu

// Register masks.
#define DAGU_EPSS_DOMAIN_STATE_LVAL_MASK 0xFFu
#define DAGU_EPSS_PERF_INDEX_MASK     0x3Fu
#define DAGU_EPSS_ENABLE_BIT          0x1u

// "No index" is a value that cannot be a LUT row: the LUT is capped at 40 rows.
#define DAGU_EPSS_NO_INDEX            0xFFFFFFFFu

// The readback tolerance used when checking REG_DOMAIN_STATE against the row we selected. The
// domain-state register reports the LVAL the DVFS controller actually locked, which for a src=1
// row is an exact multiple of 19.2 MHz, so zero would normally do; the window exists because a
// row that selects the alternate clock cannot be expressed as a whole LVAL and because a
// one-step rounding difference must be reported as "moved, but not exactly as asked" rather
// than crashed on. 20 MHz is one LVAL.
#define DAGU_EPSS_VERIFY_TOLERANCE_KHZ 20000u

// ---------------------------------------------------------------------------------------------
// One row of the frequency LUT decoded together with the matching voltage row.
//
// `usable` is the only flag a selection is allowed to look at; `highTemp` and `boost` exist so
// that a log line (and this test) can say *why* a row was refused instead of "not usable".
typedef struct {
    UINT32 freqKhz;
    UINT16 voltMv;
    UINT8  vc;
    UINT8  src;
    UINT8  lval;
    UINT8  coreCount;
    BOOL   usable;
    BOOL   highTemp;
    BOOL   boost;
} DaguEpssLutRow;

// One decoded domain. `entryCount` is the number of rows before the end-of-table marker; rows at
// or past it are zero and must never be indexed. `usableCount` counts the rows a selection may
// land on, which by default means core_count == maxCores only.
//
// `coreCountFallback`/`fallbackCoreCount` are the audit trail of
// daguEpssParseLutWithCoreCountFallback(): true means the table's largest core_count was *above*
// the logical LUT flag and the rows carrying that value were reconciled into the ladder instead of
// the table being refused, and fallbackCoreCount is the value the firmware used. Rows with fewer
// cores stay excluded even then. A table parsed strictly always has the flag false, so a log line
// can tell the two apart.
typedef struct {
    UINT32 maxCores;
    UINT32 entryCount;
    UINT32 usableCount;
    UINT16 observedCoreMask;  // bit c set when some decoded row carries core_count == c
    BOOL   coreCountFallback;
    UINT8  fallbackCoreCount;
    DaguEpssLutRow rows[DAGU_EPSS_LUT_MAX_ROWS];
} DaguEpssDomainTable;

// Raw observation of the two LUT tables, filled without deciding anything. The point is the case
// where the decode refuses: an operator still has to see what the SRAM actually holds, and the
// only honest answer then is the words themselves. `rawRows` counts the leading non-zero
// frequency words (the erased tail ends the count), `observedCoreMask` is the set of core_count
// values those words carry, and the first rows are kept verbatim for `cpu.lut` to print as hex.
typedef struct {
    UINT32 rawRows;
    UINT16 observedCoreMask;
    BOOL   uniformCoreCount;   // every counted row carries the same core_count
    UINT8  uniformCoreValue;   // that value (meaningful only when uniformCoreCount)
    BOOL   allVoltNonZero;     // every counted row has a non-zero millivolt field
    UINT32 firstFreqWord[DAGU_EPSS_RAW_DIAG_ROWS];
    UINT32 firstVoltWord[DAGU_EPSS_RAW_DIAG_ROWS];
} DaguEpssRawSummary;

// Static description of a domain: where its window is and which CPUs it scales.
//
// `maxCores` is the domain's *logical* LUT flag -- the `max_cores` argument the reference driver
// reads from the `qcom,freq-domain` cell (kona.dtsi:72-254 writes 4 for all three domains) and the
// value every normal LUT row carries in its core_count field. `physicalCores` is the real topology
// (4/3/1) and is for printing and CPU-range arithmetic only: it must never be compared against a
// row's core_count, because the LUT does not encode the physical cluster size.
typedef struct {
    UINT32 domain;
    UINT64 basePhys;
    UINT32 maxCores;       // logical LUT flag used to filter core_count (4 on all three domains)
    UINT32 physicalCores;  // real cluster size (4/3/1), printing/topology only
    UINT32 firstCpu;
    UINT32 cpuCount;
} DaguEpssDomainConfig;

// What a successful selection produced. `index` is a LUT row index; `freqKhz` is that row's
// frequency, repeated here so a caller does not have to keep the table alive to log it.
typedef struct {
    UINT32 index;
    UINT32 freqKhz;
} DaguEpssSelection;

// Per-domain restore record.
//
// `voted` means "we wrote REG_PERF_STATE at least once and have not put it back". `savedPerfIndex`
// is the register value read before that first write, not a LUT index of our choosing -- if the
// bootloader left the domain on row 3, restore must write 3 back even if 3 is not a row this
// header would ever select. `verified`/`verifiedKhz` keep the last readback so a log after the
// fact can show what the hardware really locked.
typedef struct {
    BOOL   voted;
    BOOL   verified;
    UINT32 savedPerfIndex;
    UINT32 writtenIndex;
    UINT32 verifiedKhz;
} DaguEpssDomainState;

typedef struct {
    DaguEpssDomainState domain[DAGU_EPSS_DOMAIN_COUNT];
} DaguEpssState;

// ---------------------------------------------------------------------------------------------
// Small arithmetic helpers.

// kHz -> MHz, rounded to nearest (DIV_ROUND_CLOSEST_ULL(.., 1000) in the reference driver).
static inline UINT32 daguEpssKhzToMhz(UINT32 khz)
{
    return (khz + 500u) / 1000u;
}

// REG_DOMAIN_STATE bits[7:0] are the LVAL the controller locked; one LVAL is 19.2 MHz.
// (qcom-cpufreq-hw.c:142-144; the retired v2 monitor used the same decode.)
static inline UINT32 daguEpssDomainStateKhz(UINT32 domainState)
{
    return (domainState & DAGU_EPSS_DOMAIN_STATE_LVAL_MASK) * DAGU_EPSS_XO_KHZ;
}

static inline UINT32 daguEpssDomainStateMhz(UINT32 domainState)
{
    return daguEpssKhzToMhz(daguEpssDomainStateKhz(domainState));
}

// REG_ENABLE bit 0 is the domain's own enable (qcom-cpufreq-hw.c:607). A disabled domain has no
// valid PERF_STATE to save and its write would not take effect, so every write path checks it.
static inline BOOL daguEpssDomainEnabled(UINT32 enableReg)
{
    return (enableReg & DAGU_EPSS_ENABLE_BIT) != 0u;
}

// Byte offset -> 32-bit word index, refusing an offset the register file cannot address.
static inline BOOL daguEpssRegisterWord(UINT32 byteOffset, UINT32 *outWord)
{
    if (outWord == nullptr) {
        return false;
    }
    if ((byteOffset % DAGU_EPSS_REG_BYTES) != 0u) {
        return false;
    }
    *outWord = byteOffset / DAGU_EPSS_REG_BYTES;
    return true;
}

// ---------------------------------------------------------------------------------------------
// Domain geometry.
//
// The SM8250-AC LUT core_count field is a *logical flag*, not the physical cluster size. Evidence:
//   1. kona.dtsi:72-254 gives every domain `qcom,freq-domain = <&cpufreq_hw N 4>`, i.e. max_cores 4
//      for the Silver (4 cores), Gold (3 cores) and Prime (1 core) clusters alike;
//   2. qcom-cpufreq-hw.c:483-495 reads that max_cores and skips a row whose `core_count` equals
//      `max_cores - 1` (the DCVSH high-temperature/boost alternative) -- it never compares the
//      field against the physical core count;
//   3. the board's own dump (v53, mode 0) shows little 17/17 and big 18/18 rows all `cc=4`, and
//      prime's table carries exactly `cc=4` normal rows plus `cc=3` (= 4-1) skippable rows, i.e.
//      observedCoreMask 0x18.
// So the filter value is 4 on every domain, a normal row is `core_count == 4`, and a `cc == 3` row
// is the official driver's "skip" row. Treating the physical size (4/3/1) as the filter instead
// would empty the big and prime tables completely -- which is exactly what mode 0 measured.
//
// The old worry ("what if firmware declares more cores than the cluster has") is therefore not a
// per-cluster question at all, and daguEpssParseLutWithCoreCountFallback() (red line 5) stays as
// the escape hatch for the only remaining shape: a table whose largest core_count is above the
// logical flag. Rows carrying fewer cores than the flag are the park-a-core/thermal shape and are
// never reconciled.

static inline UINT32 daguEpssDomainMaxCores(UINT32 domain)
{
    switch (domain) {
    case 0u:  // CPU0..CPU3, the Silver cluster
    case 1u:  // CPU4..CPU6, the Gold cluster
    case 2u:  // CPU7, the Prime core
        return 4u;  // the logical LUT flag, identical for all three (kona.dtsi / cpufreq-hw.c:483)
    default:
        return 0u;
    }
}

static inline UINT32 daguEpssDomainPhysicalCores(UINT32 domain)
{
    switch (domain) {
    case 0u: return 4u;  // CPU0..CPU3, the Silver cluster
    case 1u: return 3u;  // CPU4..CPU6, the Gold cluster
    case 2u: return 1u;  // CPU7, the Prime core
    default: return 0u;
    }
}

static inline UINT32 daguEpssDomainFirstCpu(UINT32 domain)
{
    switch (domain) {
    case 0u: return 0u;
    case 1u: return 4u;
    case 2u: return 7u;
    default: return DAGU_EPSS_NO_INDEX;
    }
}

static inline UINT32 daguEpssDomainCpuCount(UINT32 domain)
{
    // Topology, i.e. the physical cluster size; see the note above about why the LUT flag is not it.
    return daguEpssDomainPhysicalCores(domain);
}

static inline UINT64 daguEpssDomainBasePhys(UINT32 domain)
{
    if (domain >= DAGU_EPSS_DOMAIN_COUNT) {
        return 0ULL;
    }
    return DAGU_EPSS_BASE_PHYS_0 + (UINT64)domain * DAGU_EPSS_DOMAIN_STRIDE;
}

static inline BOOL daguEpssDomainConfigFill(UINT32 domain, DaguEpssDomainConfig *out)
{
    if (out == nullptr || domain >= DAGU_EPSS_DOMAIN_COUNT) {
        return false;
    }
    out->domain = domain;
    out->basePhys = daguEpssDomainBasePhys(domain);
    out->maxCores = daguEpssDomainMaxCores(domain);
    out->physicalCores = daguEpssDomainPhysicalCores(domain);
    out->firstCpu = daguEpssDomainFirstCpu(domain);
    out->cpuCount = daguEpssDomainCpuCount(domain);
    return true;
}

// ---------------------------------------------------------------------------------------------
// LUT decode.
//
// The row-by-row rules come from qcom-cpufreq-hw.c:467-517:
//
//   src        = (row >> 30) & 3      source of the clock: 0 = alternate (GPLL0/2), else XO
//   lval       =  row       & 0xFF    clock cycles in the source, one per 19.2 MHz
//   core_count = (row >> 16) & 7      how many cores this row is defined for
//   frequency  =  src ? lval * 19.2 MHz : 300 MHz
//   volt(mV)   =  voltRow & 0xFFF     the voltage LUT stores millivolts
//   vc         = (voltRow >> 16) & 0x3F
//
// and the table ends at the first repeat of the previous frequency, which is why the driver
// breaks on `table[i-1].frequency == table[i].frequency`. A whole zero word is the erased tail
// of the SRAM and is treated as the end too: an all-zero row would decode as a 0-core alternate
// clock row, which no cluster on this SoC has, so it cannot be data.
//
// Every failure returns false and leaves `out` cleared, so a caller that ignores the return
// value still cannot index a stale row. The caller is then expected to leave that domain alone.
static inline VOID daguEpssDomainTableClear(DaguEpssDomainTable *out)
{
    if (out == nullptr) {
        return;
    }
    UINT8 *bytes = (UINT8 *)out;
    for (UINTN i = 0u; i < sizeof(*out); i++) {
        bytes[i] = 0u;
    }
}

// Raw observation of the two tables: no decode rules and no decisions. It never refuses a table it
// was handed -- an operator reading `cpu.lut` needs the words even when the decode below gives up
// on them -- and answers false only for a null argument.
static inline VOID daguEpssRawSummaryClear(DaguEpssRawSummary *out)
{
    if (out == nullptr) {
        return;
    }
    UINT8 *bytes = (UINT8 *)out;
    for (UINTN i = 0u; i < sizeof(*out); i++) {
        bytes[i] = 0u;
    }
}

static inline BOOL daguEpssRawSummaryFill(const UINT32 *freqRows, const UINT32 *voltRows,
                                          UINT32 rowCount, DaguEpssRawSummary *out)
{
    if (freqRows == nullptr || voltRows == nullptr || out == nullptr) {
        return false;
    }
    daguEpssRawSummaryClear(out);
    out->allVoltNonZero = true;

    const UINT32 limit = (rowCount > DAGU_EPSS_LUT_MAX_ROWS) ? DAGU_EPSS_LUT_MAX_ROWS : rowCount;
    for (UINT32 i = 0u; i < limit; i++) {
        const UINT32 freqRow = freqRows[i];
        if (freqRow == 0u) {
            break;
        }
        const UINT32 coreCount = (freqRow >> DAGU_EPSS_LUT_CORE_COUNT_SHIFT) &
                                 DAGU_EPSS_LUT_CORE_COUNT_MASK;
        if (out->rawRows == 0u) {
            out->uniformCoreValue = (UINT8)coreCount;
            out->uniformCoreCount = true;
        } else if ((UINT8)coreCount != out->uniformCoreValue) {
            out->uniformCoreCount = false;
        }
        out->observedCoreMask = (UINT16)(out->observedCoreMask | (UINT16)(1u << coreCount));
        if ((voltRows[i] & DAGU_EPSS_VOLT_MV_MASK) == 0u) {
            out->allVoltNonZero = false;
        }
        if (out->rawRows < DAGU_EPSS_RAW_DIAG_ROWS) {
            out->firstFreqWord[out->rawRows] = freqRow;
            out->firstVoltWord[out->rawRows] = voltRows[i];
        }
        out->rawRows++;
    }
    return true;
}

// The decode itself. False only means "this SRAM cannot be the table these rules describe"
// (empty, non-monotonic, or a domain size the core-count field cannot express); whether any row is
// selectable is the wrappers' business, because that is where the two policies differ.
static inline BOOL daguEpssDecodeLut(const UINT32 *freqRows, const UINT32 *voltRows,
                                     UINT32 rowCount, UINT32 maxCores,
                                     DaguEpssDomainTable *out)
{
    if (freqRows == nullptr || voltRows == nullptr || out == nullptr) {
        return false;
    }
    // The core-count field is three bits wide, so 1..7 is the whole representable range; zero
    // cores is not a cluster.
    if (maxCores == 0u || maxCores > DAGU_EPSS_LUT_CORE_COUNT_MASK) {
        daguEpssDomainTableClear(out);
        return false;
    }

    daguEpssDomainTableClear(out);
    out->maxCores = maxCores;

    const UINT32 limit = (rowCount > DAGU_EPSS_LUT_MAX_ROWS) ? DAGU_EPSS_LUT_MAX_ROWS : rowCount;
    UINT32 count = 0u;
    UINT32 prevKhz = 0u;

    for (UINT32 i = 0u; i < limit; i++) {
        const UINT32 freqRow = freqRows[i];
        const UINT32 voltRow = voltRows[i];

        // Erased SRAM tail: an all-zero frequency word cannot be a real row (see above).
        if (freqRow == 0u) {
            break;
        }

        const UINT32 src = (freqRow >> DAGU_EPSS_LUT_SRC_SHIFT) & DAGU_EPSS_LUT_SRC_MASK;
        const UINT32 lval = freqRow & DAGU_EPSS_LUT_LVAL_MASK;
        const UINT32 coreCount = (freqRow >> DAGU_EPSS_LUT_CORE_COUNT_SHIFT) &
                                 DAGU_EPSS_LUT_CORE_COUNT_MASK;

        const UINT32 freqKhz = (src != 0u) ? (lval * DAGU_EPSS_XO_KHZ) : DAGU_EPSS_ALT_CLK_KHZ;
        if (freqKhz == 0u) {
            // src != 0 with lval == 0: not a frequency, so this is not a row either.
            break;
        }

        // Two rows with the same frequency mean end of table (qcom-cpufreq-hw.c:505-517). The
        // duplicate row itself is not an entry; the marker is one past the last real row.
        if (i > 0u && freqKhz == prevKhz) {
            break;
        }

        // The hardware indexes rows in ascending frequency. A decrease means the SRAM does not
        // contain the table these rules describe, so the whole domain is abandoned.
        if (i > 0u && freqKhz < prevKhz) {
            daguEpssDomainTableClear(out);
            return false;
        }

        DaguEpssLutRow *row = &out->rows[count];
        row->freqKhz = freqKhz;
        row->voltMv = (UINT16)(voltRow & DAGU_EPSS_VOLT_MV_MASK);
        row->vc = (UINT8)((voltRow >> DAGU_EPSS_VOLT_VC_SHIFT) & DAGU_EPSS_VOLT_VC_MASK);
        row->src = (UINT8)src;
        row->lval = (UINT8)lval;
        row->coreCount = (UINT8)coreCount;

        // Which core counts this table actually holds, one bit per value: the fact a refusal has
        // to be explainable with, and what the fallback below reconciles.
        out->observedCoreMask = (UINT16)(out->observedCoreMask | (UINT16)(1u << coreCount));

        // The three-way classification. Only the first case may ever be a target.
        if (coreCount == maxCores) {
            row->usable = true;
            out->usableCount++;
        } else if (coreCount < maxCores && (coreCount + 1u) == maxCores) {
            row->highTemp = true;  // the DCVSH "park one core" alternative
        } else {
            row->boost = true;     // fewer-core turbo entry, or a core count above the flag
        }

        count++;
        prevKhz = freqKhz;
    }

    out->entryCount = count;

    if (count == 0u) {
        // Empty LUT: nothing to select, no evidence the hardware is set up the way we think.
        daguEpssDomainTableClear(out);
        return false;
    }
    return true;
}

// Strict: a selectable row must carry the domain's logical LUT flag, i.e. core_count == maxCores
// (red line 1). Every other shape -- including a table whose largest core_count is above the flag --
// is refused.
static inline BOOL daguEpssParseLut(const UINT32 *freqRows, const UINT32 *voltRows,
                                    UINT32 rowCount, UINT32 maxCores,
                                    DaguEpssDomainTable *out)
{
    if (!daguEpssDecodeLut(freqRows, voltRows, rowCount, maxCores, out)) {
        return false;
    }
    if (out->usableCount == 0u) {
        // Every row reduces the core count. Selecting any of them would run the cluster short.
        daguEpssDomainTableClear(out);
        return false;
    }
    return true;
}

// The explicit, auditable alternative for a table whose core_count does not match the domain's
// logical LUT flag (red line 5). On SM8250-AC this should never fire -- the device's three tables
// all carry cc=4 -- but a variant or a future board may write something else, and refusing silently
// would leave the cluster dark with no explanation. It is a separate entry point on purpose: a
// caller that wants only measured rows keeps calling daguEpssParseLut() and gets the refusal, and a
// caller that uses this one gets coreCountFallback set, so the difference shows up in every log line
// and every `cpu.*` reply.
//
// It reconciles only when ALL of these hold, and refuses exactly like the strict parse otherwise:
//   * the decode already passed (monotonic, non-empty, expressible domain size);
//   * no row is usable, i.e. the strict parse would have refused;
//   * the table's LARGEST core_count is GREATER than the flag; an over-declaration cannot park a
//     core, while an under-declaration (nothing but cc == flag-1 skip rows, for instance) is exactly
//     the park-a-core shape red line 1 exists for and stays refused;
//   * no row makes an in-between claim (a core_count above the flag but below that largest value):
//     that is two different firmware assertions in one table and it has to be re-read, not
//     reinterpreted;
//   * every row carrying the largest core_count has a non-zero millivolt field, because those are
//     the only rows this reconciles and they are still going to be written.
//
// Rows that carry fewer cores than the flag stay excluded exactly as they were, which is what keeps
// the cc == flag-1 skip row (qcom-cpufreq-hw.c:484) and the boost row out of every selection.
static inline BOOL daguEpssParseLutWithCoreCountFallback(const UINT32 *freqRows,
                                                         const UINT32 *voltRows,
                                                         UINT32 rowCount, UINT32 maxCores,
                                                         DaguEpssDomainTable *out)
{
    if (!daguEpssDecodeLut(freqRows, voltRows, rowCount, maxCores, out)) {
        return false;
    }
    if (out->usableCount != 0u) {
        return true;  // measured rows exist; there is nothing to reconcile
    }

    UINT32 declared = 0u;
    for (UINT32 i = 0u; i < out->entryCount; i++) {
        if (out->rows[i].coreCount > declared) {
            declared = out->rows[i].coreCount;
        }
    }
    if (declared <= maxCores) {
        daguEpssDomainTableClear(out);  // under-declaration: the park-a-core shape, never reconciled
        return false;
    }

    for (UINT32 i = 0u; i < out->entryCount; i++) {
        const UINT32 claimed = out->rows[i].coreCount;
        if (claimed != declared && claimed >= maxCores) {
            daguEpssDomainTableClear(out);  // two firmware claims in one table: not reconcilable
            return false;
        }
    }

    UINT32 usable = 0u;
    for (UINT32 i = 0u; i < out->entryCount; i++) {
        if (out->rows[i].coreCount != declared) {
            continue;  // fewer cores than the cluster: stays excluded, exactly as before
        }
        if (out->rows[i].voltMv == 0u) {
            daguEpssDomainTableClear(out);  // a frequency at no rail is not a row to write
            return false;
        }
        out->rows[i].usable = true;
        out->rows[i].highTemp = false;
        out->rows[i].boost = false;
        usable++;
    }
    if (usable == 0u) {
        daguEpssDomainTableClear(out);  // cannot happen after the declared > maxCores check
        return false;
    }

    out->usableCount = usable;
    out->coreCountFallback = true;
    out->fallbackCoreCount = (UINT8)declared;
    return true;
}

// ---------------------------------------------------------------------------------------------
// Selection.
//
// The cap is a ceiling in MHz, compared at the SAME rounding the console displays a row with
// (daguEpssKhzToMhz, i.e. DIV_ROUND_CLOSEST). That matters on the real ladder: 1478.4 MHz rounds to
// 1478, so `cpu.freq 1 1478` has to select that row -- a raw kHz comparison would reject it
// (1478400 > 1478000) and silently answer 1382 MHz, which is exactly the off-by-one the device
// showed. Among the usable rows the highest one at or below the cap wins; when the cap is under
// the slowest usable row the slowest usable row is chosen, because "run slower than the ceiling" is
// not available and stopping is not a frequency. The chosen row is always `usable`, i.e.
// core_count == maxCores, so a cap can never pull in a boost or the thermal-skip alternative.
static inline BOOL daguEpssSelectIndex(const DaguEpssDomainTable &tbl, UINT32 capMhz,
                                       UINT32 *outIndex)
{
    if (outIndex == nullptr) {
        return false;
    }
    if (tbl.entryCount == 0u || tbl.entryCount > DAGU_EPSS_LUT_MAX_ROWS) {
        return false;
    }
    if (tbl.usableCount == 0u) {
        return false;
    }

    UINT32 best = DAGU_EPSS_NO_INDEX;
    UINT32 lowest = DAGU_EPSS_NO_INDEX;

    for (UINT32 i = 0u; i < tbl.entryCount; i++) {
        const DaguEpssLutRow &row = tbl.rows[i];
        if (!row.usable) {
            continue;
        }
        if (lowest == DAGU_EPSS_NO_INDEX) {
            lowest = i;
        }
        // Rounded MHz, the number the console printed for this row: 1478.4 -> 1478 answers a 1478
        // request, and 1804.8 -> 1805 still refuses a 1804 one.
        if (daguEpssKhzToMhz(row.freqKhz) <= capMhz) {
            best = i;
        }
    }

    if (best == DAGU_EPSS_NO_INDEX) {
        best = lowest;
    }
    if (best == DAGU_EPSS_NO_INDEX) {
        return false;
    }

    *outIndex = best;
    return true;
}

static inline BOOL daguEpssSelect(const DaguEpssDomainTable &tbl, UINT32 capMhz,
                                  DaguEpssSelection *out)
{
    if (out == nullptr) {
        return false;
    }
    UINT32 index = DAGU_EPSS_NO_INDEX;
    if (!daguEpssSelectIndex(tbl, capMhz, &index)) {
        return false;
    }
    out->index = index;
    out->freqKhz = tbl.rows[index].freqKhz;
    return true;
}

// ---------------------------------------------------------------------------------------------
// Preset caps.
//
// mode 0 is the read-only mode: nothing is written, no cap exists, and every select-for-mode
// call refuses -- that is the board's boot default. Modes 1 and 2 are deliberately inside the top
// of the usable range rather than at it: mode 1 keeps the big cluster at its 1.805 GHz step and
// the prime core off its hottest rows, mode 2 is the "balanced" step below the top. Mode 3 is the
// whole table: no ceiling, i.e. the highest usable row, and it is the only mode with no cap to
// report (daguEpssSelectForMode answers it directly instead of going through a MHz ceiling). Mode 4
// is the external 50 ms governor: the boot path first programs the conservative mode-1 rows as a
// safe initial value, then hands the domains to DaguCpuDvfs.cpp, which owns them until the console
// stops it. The numbers are MHz ceilings and the selection below them is done by the table, so a
// domain whose LUT differs from the one this header was written against simply lands lower.
#define DAGU_EPSS_MODE_READONLY      0u
#define DAGU_EPSS_MODE_CONSERVATIVE  1u
#define DAGU_EPSS_MODE_BALANCED      2u
#define DAGU_EPSS_MODE_FULL          3u
#define DAGU_EPSS_MODE_DYNAMIC       4u
#define DAGU_EPSS_MODE_MAX           DAGU_EPSS_MODE_DYNAMIC

static inline BOOL daguEpssModeWrites(UINT32 mode)
{
    return mode == DAGU_EPSS_MODE_CONSERVATIVE || mode == DAGU_EPSS_MODE_BALANCED ||
           mode == DAGU_EPSS_MODE_FULL || mode == DAGU_EPSS_MODE_DYNAMIC;
}

static inline BOOL daguEpssModeCapMhz(UINT32 mode, UINT32 domain, UINT32 *outCapMhz)
{
    if (outCapMhz == nullptr || domain >= DAGU_EPSS_DOMAIN_COUNT) {
        return false;
    }

    UINT32 cap;
    switch (mode) {
    case DAGU_EPSS_MODE_CONSERVATIVE:
    case DAGU_EPSS_MODE_DYNAMIC:
        switch (domain) {
        case 0u: cap = 1517u; break;  // Silver: the 1.4784 GHz row or below
        case 1u: cap = 1805u; break;  // Gold:   the 1.8048 GHz row or below
        default: cap = 2016u; break;  // Prime:  the 1.9968 GHz row or below
        }
        break;
    case DAGU_EPSS_MODE_BALANCED:
        switch (domain) {
        case 0u: cap = 1709u; break;
        case 1u: cap = 2112u; break;
        default: cap = 2419u; break;
        }
        break;
    default:
        return false;  // read-only, full-table and unknown modes have no MHz cap
    }

    *outCapMhz = cap;
    return true;
}

// The highest usable row, no ceiling. This is mode 3 and the honest answer to "give me the whole
// table": it is still a usable row, so it can never be the thermal or boost entry.
static inline BOOL daguEpssSelectTopIndex(const DaguEpssDomainTable &tbl, UINT32 *outIndex)
{
    if (outIndex == nullptr || tbl.entryCount == 0u ||
        tbl.entryCount > DAGU_EPSS_LUT_MAX_ROWS || tbl.usableCount == 0u) {
        return false;
    }
    UINT32 top = DAGU_EPSS_NO_INDEX;
    for (UINT32 i = 0u; i < tbl.entryCount; i++) {
        if (tbl.rows[i].usable) {
            top = i;
        }
    }
    if (top == DAGU_EPSS_NO_INDEX) {
        return false;
    }
    *outIndex = top;
    return true;
}

static inline BOOL daguEpssSelectForMode(const DaguEpssDomainTable &tbl, UINT32 mode,
                                         UINT32 domain, UINT32 *outIndex)
{
    // Mode 3 has no ceiling: the top of the usable ladder is the target. Everything else maps
    // through its per-domain MHz cap.
    if (mode == DAGU_EPSS_MODE_FULL) {
        return daguEpssSelectTopIndex(tbl, outIndex);
    }
    UINT32 capMhz = 0u;
    if (!daguEpssModeCapMhz(mode, domain, &capMhz)) {
        return false;
    }
    return daguEpssSelectIndex(tbl, capMhz, outIndex);
}

// ---------------------------------------------------------------------------------------------
// Write/restore state machine.
//
// The kernel half performs, per domain:
//
//   1. read REG_ENABLE and REG_PERF_STATE;
//   2. daguEpssBeginVote(state, table, index, savedPerfIndex, enableReg)  -> refuse or record;
//   3. writel(index, REG_PERF_STATE);
//   4. read REG_DOMAIN_STATE and daguEpssVerifyReadback(...)             -> is it what we asked?;
//   5. later, daguEpssRestorePlan(...) -> writel(savedPerfIndex, REG_PERF_STATE) once.
//
// Step 2 is where every refusal lives, and it refuses before any write: a disabled domain has no
// valid PERF_STATE and no effect, an index past entryCount would index the erased rows, a
// non-usable row would park cores, and a saved value wider than the 6-bit register could not be
// written back verbatim, which would make restore a guess. Step 5 is one-shot: it answers with
// the saved value and clears `voted`, so a caller that loops cannot write it twice by accident,
// and a domain that was never voted answers false without an output value at all.

static inline VOID daguEpssDomainStateReset(DaguEpssDomainState *st)
{
    if (st == nullptr) {
        return;
    }
    st->voted = false;
    st->verified = false;
    st->savedPerfIndex = DAGU_EPSS_NO_INDEX;
    st->writtenIndex = DAGU_EPSS_NO_INDEX;
    st->verifiedKhz = 0u;
}

static inline VOID daguEpssStateReset(DaguEpssState *st)
{
    if (st == nullptr) {
        return;
    }
    for (UINT32 i = 0u; i < DAGU_EPSS_DOMAIN_COUNT; i++) {
        daguEpssDomainStateReset(&st->domain[i]);
    }
}

static inline BOOL daguEpssBeginVote(DaguEpssDomainState *st, const DaguEpssDomainTable &tbl,
                                     UINT32 index, UINT32 savedPerfIndex, UINT32 enableReg)
{
    if (st == nullptr) {
        return false;
    }
    // One vote at a time: overwriting savedPerfIndex would lose the real original.
    if (st->voted) {
        return false;
    }
    if (!daguEpssDomainEnabled(enableReg)) {
        return false;
    }
    if (index >= tbl.entryCount) {
        return false;
    }
    if (!tbl.rows[index].usable) {
        return false;
    }
    // The register is six bits wide; wider saved values cannot be restored verbatim.
    if (savedPerfIndex > DAGU_EPSS_PERF_INDEX_MASK) {
        return false;
    }

    st->voted = true;
    st->verified = false;
    st->savedPerfIndex = savedPerfIndex;
    st->writtenIndex = index;
    st->verifiedKhz = 0u;
    return true;
}

// Reads back REG_DOMAIN_STATE and answers whether the hardware locked a clock within
// `toleranceKhz` of the row we asked for. `verifiedKhz` records what it actually reported, so a
// mismatch is evidence rather than a silent "not equal". A zero LVAL means the controller is not
// reporting a locked clock at all, which is never a match.
static inline BOOL daguEpssVerifyReadback(DaguEpssDomainState *st, const DaguEpssDomainTable &tbl,
                                          UINT32 domainStateReg, UINT32 toleranceKhz)
{
    if (st == nullptr || !st->voted) {
        return false;
    }
    if (st->writtenIndex >= tbl.entryCount) {
        return false;
    }

    const UINT32 actualKhz = daguEpssDomainStateKhz(domainStateReg);
    st->verifiedKhz = actualKhz;
    st->verified = false;

    if (actualKhz == 0u) {
        return false;
    }

    const UINT32 expectedKhz = tbl.rows[st->writtenIndex].freqKhz;
    const UINT32 deltaKhz = (actualKhz > expectedKhz) ? (actualKhz - expectedKhz)
                                                     : (expectedKhz - actualKhz);
    if (deltaKhz > toleranceKhz) {
        return false;
    }

    st->verified = true;
    return true;
}

// The restore half: TRUE plus *outPerfIndex means "write exactly this value to REG_PERF_STATE",
// FALSE means "this domain never voted, do not touch it". Clears `voted` so the write happens at
// most once; `writtenIndex`/`verifiedKhz` are kept for the log.
static inline BOOL daguEpssRestorePlan(DaguEpssDomainState *st, UINT32 *outPerfIndex)
{
    if (st == nullptr || outPerfIndex == nullptr) {
        return false;
    }
    if (!st->voted) {
        return false;  // nothing was written, so nothing may be restored
    }
    if (st->savedPerfIndex > DAGU_EPSS_PERF_INDEX_MASK) {
        // Cannot happen if BeginVote validated it, but a corrupted record must not be written.
        return false;
    }

    *outPerfIndex = st->savedPerfIndex;
    st->voted = false;
    st->verified = false;
    return true;
}

// ---------------------------------------------------------------------------------------------
// Per-CPU utilization sampling (Wave 1: observation for `armcpu-edge`; Wave 2: the 50 ms DVFS
// governor's input).
//
// The kernel exposes each CPU's cumulative time in four scheduler states as 32-bit tick counters
// (processor_cpu_load_info(): CPU_STATE_USER / SYSTEM / IDLE / NICE, the last one is always 0 on
// XNU). This block is the pure half: it turns two snapshots of those counters into a per-core
// busy percentage and folds the eight logical CPUs into the three EPSS domains (Silver CPU0..3,
// Gold CPU4..6, Prime CPU7). No XNU, no IOKit, no allocation -- the kernel TU supplies the tick
// values and this file only does the arithmetic, so the host test can replay a device's numbers.
//
// Rules that matter for a 50 ms sampler:
//   - The first call has no previous snapshot. It records the baseline and answers valid=false
//     with every percentage zero: a fresh sampler must never report a made-up 100% busy core just
//     because the counter started at zero.
//   - Deltas are computed with UINT32 wrap-around subtraction. The XNU tick counters are 32-bit
//     and do wrap (roughly every 49 days at 1 kHz), and the subtraction modulo 2^32 gives the
//     elapsed ticks across the wrap as long as the window is shorter than 2^31 ticks -- the 50 ms
//     (or 100 ms console) window is many orders of magnitude below that.
//   - A core whose total delta is zero (counter did not move, or the core is missing) reports 0%,
//     not 0/0. Sums use UINT64 so four wrapped-looking deltas cannot overflow the denominator.
//   - busy% is rounded to the nearest integer and clamped to 0..100. Domain max is the largest
//     per-core busy%, domain avg is the rounded mean over the physical cores in that domain.
//
// State is a plain POD: zero-initialise it once (`DaguCpuLoadState state{};`), then call
// dagu_cpu_load_step() with the current snapshot on every sample. `coreCount` is the number of
// leading CPUs valid in `ticks` (normally DAGU_CPU_LOAD_CORE_COUNT); entries outside a domain are
// ignored by that domain's aggregate, so a partially populated snapshot cannot skew Silver.
#define DAGU_CPU_LOAD_CORE_COUNT 8u

typedef struct DaguCpuTicks {
    UINT32 user;
    UINT32 system;
    UINT32 idle;
    UINT32 nice;
} DaguCpuTicks;

typedef struct DaguCpuLoadSample {
    UINT32 busy_pct[DAGU_CPU_LOAD_CORE_COUNT];
    UINT32 max_busy_pct[DAGU_EPSS_DOMAIN_COUNT];
    UINT32 avg_busy_pct[DAGU_EPSS_DOMAIN_COUNT];
    BOOL   valid;  // false for the first (baseline) sample only
} DaguCpuLoadSample;

typedef struct DaguCpuLoadState {
    DaguCpuTicks prev[DAGU_CPU_LOAD_CORE_COUNT];
    BOOL         havePrev;
} DaguCpuLoadState;

static inline VOID dagu_cpu_load_sample_clear(DaguCpuLoadSample *out)
{
    if (out == nullptr) {
        return;
    }
    UINT8 *bytes = (UINT8 *)out;
    for (UINTN i = 0u; i < sizeof(*out); i++) {
        bytes[i] = 0u;
    }
}

static inline VOID dagu_cpu_ticks_clear(DaguCpuTicks *ticks)
{
    if (ticks == nullptr) {
        return;
    }
    ticks->user = 0u;
    ticks->system = 0u;
    ticks->idle = 0u;
    ticks->nice = 0u;
}

// One sample.
//
// Returns true when the snapshot was accepted (including the first baseline call, whose result
// has valid=false), and false for a null argument or a coreCount outside 1..DAGU_CPU_LOAD_CORE_COUNT.
// On any failure `out` is cleared, so a caller that ignores the return value still cannot read a
// stale percentage. On success `state` holds the snapshot just consumed.
static inline BOOL dagu_cpu_load_step(DaguCpuLoadState *state, const DaguCpuTicks *ticks,
                                      UINT32 coreCount, DaguCpuLoadSample *out)
{
    dagu_cpu_load_sample_clear(out);
    if (state == nullptr || ticks == nullptr || out == nullptr || coreCount == 0u ||
        coreCount > DAGU_CPU_LOAD_CORE_COUNT) {
        return false;
    }

    // First call: record the baseline, publish no percentage at all.
    if (!state->havePrev) {
        for (UINT32 cpu = 0u; cpu < DAGU_CPU_LOAD_CORE_COUNT; cpu++) {
            if (cpu < coreCount) {
                state->prev[cpu] = ticks[cpu];
            } else {
                dagu_cpu_ticks_clear(&state->prev[cpu]);
            }
        }
        state->havePrev = true;
        out->valid = false;
        return true;
    }

    // Per-core busy% over the interval since the previous snapshot.
    for (UINT32 cpu = 0u; cpu < DAGU_CPU_LOAD_CORE_COUNT; cpu++) {
        if (cpu >= coreCount) {
            out->busy_pct[cpu] = 0u;
            continue;
        }
        const DaguCpuTicks *prev = &state->prev[cpu];
        const DaguCpuTicks *cur = &ticks[cpu];
        // Unsigned subtraction wraps modulo 2^32: that is the wrap-safe delta.
        const UINT32 dUser = (UINT32)(cur->user - prev->user);
        const UINT32 dSystem = (UINT32)(cur->system - prev->system);
        const UINT32 dIdle = (UINT32)(cur->idle - prev->idle);
        const UINT32 dNice = (UINT32)(cur->nice - prev->nice);
        const UINT64 busy = (UINT64)dUser + (UINT64)dSystem + (UINT64)dNice;
        const UINT64 total = busy + (UINT64)dIdle;
        UINT32 pct = 0u;
        if (total != 0u) {
            const UINT64 rounded = (busy * 100u + (total / 2u)) / total;
            pct = (rounded > 100u) ? 100u : (UINT32)rounded;
        }
        out->busy_pct[cpu] = pct;
    }

    // Fold into the three EPSS domains using the same geometry the frequency planner uses.
    for (UINT32 d = 0u; d < DAGU_EPSS_DOMAIN_COUNT; d++) {
        const UINT32 first = daguEpssDomainFirstCpu(d);
        const UINT32 domainCores = daguEpssDomainCpuCount(d);
        UINT32 maxPct = 0u;
        UINT32 sum = 0u;
        UINT32 used = 0u;
        for (UINT32 i = 0u; i < domainCores; i++) {
            const UINT32 cpu = first + i;
            if (cpu >= coreCount || cpu >= DAGU_CPU_LOAD_CORE_COUNT) {
                continue;
            }
            const UINT32 pct = out->busy_pct[cpu];
            if (used == 0u || pct > maxPct) {
                maxPct = pct;
            }
            sum += pct;
            used++;
        }
        out->max_busy_pct[d] = (used == 0u) ? 0u : maxPct;
        out->avg_busy_pct[d] = (used == 0u) ? 0u : (sum + used / 2u) / used;
    }

    for (UINT32 cpu = 0u; cpu < DAGU_CPU_LOAD_CORE_COUNT; cpu++) {
        if (cpu < coreCount) {
            state->prev[cpu] = ticks[cpu];
        } else {
            dagu_cpu_ticks_clear(&state->prev[cpu]);
        }
    }
    out->valid = true;
    return true;
}

#endif /* DAGU_EPSS_CORE_H */

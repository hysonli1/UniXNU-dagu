/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host test for the dagu EPSS frequency-planning core (package/Performance/epss/DaguEpssCore.h).
 *
 * The core is the part of M4-B that must not need a device, a kernel or an IOKit header to be
 * checked: it turns two LUT register images into a table of rows, decides which row is safe to
 * select under a cap, and remembers what to put back. Every case below is a shape the real
 * SM8250-AC SRAM (or a plausible corruption of it) produces, so the interesting failures are
 * (a) a row that would run the cluster with fewer cores than it has, (b) a selection above the
 * requested ceiling, and (c) a restore that writes something other than the saved original.
 *
 * The three domain fixtures mirror the shipping frequency ladders: Silver (300 MHz alternate-clock
 * row then 403.2..1804.8 MHz), Gold (710.4..2419.2 MHz) and Prime (844.8..2841.6 MHz). Every normal
 * row carries the logical LUT core_count flag 4 on all three domains -- that is what the device
 * shows (v53 probe: little 17/17 and big 18/18 rows cc=4, prime cc=0x18) and what
 * qcom-cpufreq-hw.c:483-495 filters on; a row whose core count is flag-1 is the official driver's
 * skip row. Each ladder ends the way the hardware ends it: such a skip row, a lower-core-count
 * boost row, and then a repeated frequency that marks the end of the table. A row placed after
 * that marker proves the parser stops where the hardware says it stops.
 *
 * The last two suites cover the half the driver hands to the rest of the system: the pure per-CPU
 * busy% differential (DaguEpssCore.h) and the twenty-four HWMonitor slots declared in DaguEpss.h.
 * The monitor suite links the real HwMonRegistry, so the paths, units, levels, the core->cluster
 * fan-out, the refresh-after-switch and the DETAIL gating are checked against the same registry
 * the kernel runs, not against a stub.
 *
 * Build/run: package/Performance/epss/tests/run-host-tests.sh.
 */
#include "DaguEpssCore.h"
#include "DaguEpss.h"

#include <cstdio>
#include <cstring>

static UINT32 gChecks;
static UINT32 gFailures;

static VOID Check(BOOL ok, const CHAR8 *what)
{
    gChecks++;
    if (!ok) {
        std::printf("FAIL %s\n", what);
        gFailures++;
    }
}

/* Equality with a name, so a failing index/frequency prints which assertion it was. */
static VOID CheckEq(UINT32 actual, UINT32 expected, const CHAR8 *what)
{
    gChecks++;
    if (actual != expected) {
        std::printf("FAIL %s (got %u, want %u)\n", what, (unsigned)actual, (unsigned)expected);
        gFailures++;
    }
}

/* ---------------------------------------------------------------------------------------------
 * Row builders. These are the encodings qcom-cpufreq-hw.c:467-473 reads back out of SRAM, written
 * the long way so a test that regresses the field layout fails here as well as in the parser. */

static UINT32 FreqRow(UINT32 src, UINT32 lval, UINT32 cores)
{
    return ((src & DAGU_EPSS_LUT_SRC_MASK) << DAGU_EPSS_LUT_SRC_SHIFT) |
           ((cores & DAGU_EPSS_LUT_CORE_COUNT_MASK) << DAGU_EPSS_LUT_CORE_COUNT_SHIFT) |
           (lval & DAGU_EPSS_LUT_LVAL_MASK);
}

/* An src=1 (XO-sourced) row at a frequency that is a whole number of 19.2 MHz steps. */
static UINT32 KhzRow(UINT32 khz, UINT32 cores)
{
    return FreqRow(1u, khz / DAGU_EPSS_XO_KHZ, cores);
}

/* The src=0 row: the alternate clock (GPLL0/2, 300 MHz) with no LVAL. */
static UINT32 AltRow(UINT32 cores)
{
    return FreqRow(0u, 0u, cores);
}

static UINT32 VoltRow(UINT32 mv, UINT32 vc)
{
    return ((vc & DAGU_EPSS_VOLT_VC_MASK) << DAGU_EPSS_VOLT_VC_SHIFT) |
           (mv & DAGU_EPSS_VOLT_MV_MASK);
}

/* A LUT image under construction. The voltage footgun is not the subject of most of these tests,
 * so Add() synthesises a monotonic voltage ramp; AddRaw() exists for the rows whose voltage is
 * itself being checked. */
struct Fixture {
    UINT32 freq[DAGU_EPSS_LUT_MAX_ROWS];
    UINT32 volt[DAGU_EPSS_LUT_MAX_ROWS];
    UINT32 count;

    Fixture() : freq(), volt(), count(0) {}

    VOID AddRaw(UINT32 freqRow, UINT32 voltRow)
    {
        if (count >= DAGU_EPSS_LUT_MAX_ROWS) {
            return;
        }
        freq[count] = freqRow;
        volt[count] = voltRow;
        count++;
    }

    VOID Add(UINT32 freqRow)
    {
        AddRaw(freqRow, VoltRow(600u + 8u * count, 0x20u + count));
    }
};

/* The shipping Silver ladder (domain 0, 4 cores) with its thermal and boost tail. */
static VOID BuildSilver(Fixture *fx)
{
    static const UINT32 kKhz[] = {
        403200u, 499200u, 595200u, 691200u, 787200u, 883200u, 979200u, 1075200u, 1171200u,
        1267200u, 1363200u, 1478400u, 1555200u, 1632000u, 1708800u, 1785600u, 1804800u,
    };
    fx->Add(AltRow(4u));
    for (UINT32 i = 0u; i < ARRAY_SIZE(kKhz); i++) {
        fx->Add(KhzRow(kKhz[i], 4u));
    }
    /* Thermal ceiling: the same window with one core parked. Never a target. */
    fx->Add(KhzRow(1920000u, 3u));
    /* Single/few-core turbo entry. Never a target. */
    fx->Add(KhzRow(1996800u, 2u));
    /* Repeated frequency = end of table. */
    fx->Add(KhzRow(1996800u, 2u));
    /* Past the marker: parsed only if the end-of-table rule is broken. */
    fx->Add(KhzRow(2112000u, 4u));
}

/* The shipping Gold ladder (domain 1). Every normal row carries the logical LUT flag 4, which is
 * what the device actually has (v53: big 18/18 rows cc=4); the physical cluster has three cores and
 * that number is only used for the CPU range. */
static VOID BuildGold(Fixture *fx)
{
    static const UINT32 kKhz[] = {
        710400u, 825600u, 940800u, 1056000u, 1171200u, 1286400u, 1401600u, 1516800u,
        1632000u, 1747200u, 1862400u, 1977600u, 2092800u, 2208000u, 2323200u, 2419200u,
    };
    fx->Add(AltRow(4u));
    for (UINT32 i = 0u; i < ARRAY_SIZE(kKhz); i++) {
        fx->Add(KhzRow(kKhz[i], 4u));
    }
    fx->Add(KhzRow(2534400u, 3u));  /* maxCores-1 = the driver's skip row (thermal/DCVSH) */
    fx->Add(KhzRow(2649600u, 2u));  /* boost */
    fx->Add(KhzRow(2649600u, 2u));  /* end of table */
}

/* The shipping Prime ladder (domain 2). The device dump shows cc=0x18 here: the normal rows carry
 * the same logical flag 4 as the other two clusters, and the cc=3 (= 4-1) rows are the ones
 * qcom-cpufreq-hw.c:484 skips. The cluster itself has one core. */
static VOID BuildPrime(Fixture *fx)
{
    static const UINT32 kKhz[] = {
        844800u, 960000u, 1075200u, 1190400u, 1305600u, 1420800u, 1536000u, 1651200u,
        1766400u, 1881600u, 1996800u, 2112000u, 2227200u, 2342400u, 2457600u, 2572800u,
        2688000u, 2803200u, 2841600u,
    };
    fx->Add(AltRow(4u));
    for (UINT32 i = 0u; i < ARRAY_SIZE(kKhz); i++) {
        fx->Add(KhzRow(kKhz[i], 4u));
    }
    fx->Add(KhzRow(2956800u, 3u));  /* maxCores-1: the official driver's skip row */
    fx->Add(KhzRow(2956800u, 3u));  /* end of table */
}

/* ---------------------------------------------------------------------------------------------
 * 1. The hardware facts.
 *
 * A wrong base address or register offset here is an MMIO write into somebody else's device, so
 * the numbers are pinned against kona.dtsi:322-325 and qcom-cpufreq-hw.c:110-115 by value. */

static VOID HardwareFacts()
{
    CheckEq(DAGU_EPSS_DOMAIN_COUNT, 3u, "three EPSS domains");
    CheckEq((UINT32)DAGU_EPSS_BASE_PHYS_0, 0x18591000u, "domain 0 base");
    CheckEq(DAGU_EPSS_REG_ENABLE, 0x000u, "REG_ENABLE offset");
    CheckEq(DAGU_EPSS_REG_DOMAIN_STATE, 0x020u, "REG_DOMAIN_STATE offset");
    CheckEq(DAGU_EPSS_REG_FREQ_LUT_TABLE, 0x100u, "REG_FREQ_LUT_TABLE offset");
    CheckEq(DAGU_EPSS_REG_VOLT_LUT_TABLE, 0x200u, "REG_VOLT_LUT_TABLE offset");
    CheckEq(DAGU_EPSS_REG_PERF_STATE, 0x320u, "REG_PERF_STATE offset");
    CheckEq(DAGU_EPSS_XO_KHZ, 19200u, "XO is 19.2 MHz");
    CheckEq(DAGU_EPSS_ALT_CLK_KHZ, 300000u, "alternate clock is 300 MHz");
    CheckEq(DAGU_EPSS_LUT_MAX_ROWS, 40u, "LUT_MAX_ENTRIES is 40");
    CheckEq(DAGU_EPSS_WINDOW_BYTES, 0x1000u, "one 4 KiB window per domain");

    DaguEpssDomainConfig cfg1;
    DaguEpssDomainConfig cfg2;
    Check(daguEpssDomainConfigFill(1u, &cfg1), "gold config fills");
    Check(daguEpssDomainConfigFill(2u, &cfg2), "prime config fills");
    for (UINT32 domain = 0u; domain < DAGU_EPSS_DOMAIN_COUNT; domain++) {
        DaguEpssDomainConfig cfg;
        Check(daguEpssDomainConfigFill(domain, &cfg), "domain config fills");
        CheckEq(cfg.domain, domain, "config carries its domain");
        CheckEq((UINT32)cfg.basePhys, 0x18591000u + domain * 0x1000u, "domain base stride");
        CheckEq(cfg.maxCores, daguEpssDomainMaxCores(domain), "maxCores matches the accessor");
        CheckEq(cfg.physicalCores, daguEpssDomainPhysicalCores(domain), "physicalCores matches");
        CheckEq(cfg.cpuCount, daguEpssDomainPhysicalCores(domain), "cpuCount is the topology");
    }

    /* The filter is the logical LUT flag (kona.dtsi's `qcom,freq-domain ... 4`, cpufreq-hw.c:483),
     * identical on all three domains; the physical size is a separate accessor. */
    CheckEq(daguEpssDomainMaxCores(0u), 4u, "Silver LUT flag is 4");
    CheckEq(daguEpssDomainMaxCores(1u), 4u, "Gold LUT flag is 4 too, not the 3 physical cores");
    CheckEq(daguEpssDomainMaxCores(2u), 4u, "Prime LUT flag is 4 too, not the single core");
    CheckEq(daguEpssDomainMaxCores(3u), 0u, "no fourth domain");
    CheckEq(daguEpssDomainPhysicalCores(0u), 4u, "Silver has 4 physical cores");
    CheckEq(daguEpssDomainPhysicalCores(1u), 3u, "Gold has 3 physical cores");
    CheckEq(daguEpssDomainPhysicalCores(2u), 1u, "Prime has 1 physical core");
    CheckEq(daguEpssDomainPhysicalCores(3u), 0u, "no fourth physical size");
    CheckEq(cfg1.maxCores, 4u, "Gold's config carries the LUT flag");
    CheckEq(cfg1.physicalCores, 3u, "Gold's config carries the physical size");
    CheckEq(cfg2.maxCores, 4u, "Prime's config LUT flag is 4");
    CheckEq(cfg2.physicalCores, 1u, "Prime's config physical size is 1");
    CheckEq(daguEpssDomainFirstCpu(0u), 0u, "Silver starts at CPU0");
    CheckEq(daguEpssDomainFirstCpu(1u), 4u, "Gold starts at CPU4");
    CheckEq(daguEpssDomainFirstCpu(2u), 7u, "Prime is CPU7");
    CheckEq(daguEpssDomainFirstCpu(3u), DAGU_EPSS_NO_INDEX, "no fourth first-CPU");
    CheckEq(daguEpssDomainCpuCount(0u), 4u, "Silver cpu count");
    CheckEq(daguEpssDomainCpuCount(1u), 3u, "Gold cpu count");
    CheckEq(daguEpssDomainCpuCount(2u), 1u, "Prime cpu count");
    CheckEq((UINT32)daguEpssDomainBasePhys(3u), 0u, "no base for a fourth domain");

    UINT32 word = 0u;
    Check(daguEpssRegisterWord(DAGU_EPSS_REG_PERF_STATE, &word), "perf-state offset is word aligned");
    CheckEq(word, 0x320u / 4u, "perf-state word index");
    Check(daguEpssRegisterWord(DAGU_EPSS_REG_DOMAIN_STATE, &word), "domain-state offset is word aligned");
    CheckEq(word, 8u, "domain-state word index");
    Check(!daguEpssRegisterWord(0x321u, &word), "misaligned offset is refused");
    Check(!daguEpssRegisterWord(0u, nullptr), "null word pointer is refused");

    Check(daguEpssDomainEnabled(0x1u), "enable bit 0 enables the domain");
    Check(!daguEpssDomainEnabled(0x2u), "bit 1 is not the enable");
    Check(!daguEpssDomainEnabled(0u), "zero is disabled");
}

/* ---------------------------------------------------------------------------------------------
 * 2. Decode: the alternate clock, the LVAL window, and the voltage word.
 *
 * This is where a field-layout mistake is caught: the same 403.2 MHz row must come out as
 * src=1, lval=21, 403200 kHz and a voltage of exactly the millivolts the row carries. */

static VOID DecodeFields()
{
    Fixture fx;
    fx.AddRaw(AltRow(4u), VoltRow(600u, 0x20u));
    fx.AddRaw(KhzRow(403200u, 4u), VoltRow(768u, 0x35u));
    fx.AddRaw(KhzRow(1804800u, 4u), VoltRow(1023u, 0x3Fu));

    DaguEpssDomainTable tbl;
    Check(daguEpssParseLut(fx.freq, fx.volt, fx.count, 4u, &tbl), "three-row table parses");
    CheckEq(tbl.entryCount, 3u, "three rows decoded");
    CheckEq(tbl.usableCount, 3u, "all three rows are full-core rows");
    CheckEq(tbl.maxCores, 4u, "table remembers maxCores");

    CheckEq(tbl.rows[0].freqKhz, 300000u, "src=0 row is the 300 MHz alternate clock");
    CheckEq(tbl.rows[0].src, 0u, "src bit is 0");
    CheckEq(tbl.rows[0].lval, 0u, "alternate row has no LVAL");
    CheckEq(tbl.rows[0].voltMv, 600u, "alternate row voltage");
    Check(tbl.rows[0].usable, "alternate row is a full-core row");

    CheckEq(tbl.rows[1].freqKhz, 403200u, "403200 kHz row");
    CheckEq(tbl.rows[1].src, 1u, "src bit is 1");
    CheckEq(tbl.rows[1].lval, 21u, "403.2 MHz is LVAL 21");
    CheckEq(tbl.rows[1].voltMv, 768u, "voltage millivolts survive decode");
    CheckEq(tbl.rows[1].vc, 0x35u, "voltage corner bits survive decode");
    CheckEq(tbl.rows[1].coreCount, 4u, "core count field");

    CheckEq(tbl.rows[2].freqKhz, 1804800u, "1804.8 MHz row");
    CheckEq(tbl.rows[2].voltMv, 1023u, "12-bit voltage masks at 0xFFF");
    CheckEq(tbl.rows[2].vc, 0x3Fu, "6-bit corner masks at 0x3F");

    /* The voltage word's upper halves must not leak into the millivolts or the corner count. */
    Fixture wide;
    wide.AddRaw(KhzRow(403200u, 4u), 0xFFFFFFFFu);
    DaguEpssDomainTable wideTbl;
    Check(daguEpssParseLut(wide.freq, wide.volt, wide.count, 4u, &wideTbl), "all-ones volt row parses");
    CheckEq(wideTbl.rows[0].voltMv, DAGU_EPSS_VOLT_MV_MASK, "millivolts are 12 bits");
    CheckEq(wideTbl.rows[0].vc, DAGU_EPSS_VOLT_VC_MASK, "corner is 6 bits");

    CheckEq(daguEpssKhzToMhz(1804800u), 1805u, "1804.8 MHz rounds to 1805");
    CheckEq(daguEpssKhzToMhz(300000u), 300u, "300 MHz stays 300");
    CheckEq(daguEpssKhzToMhz(403200u), 403u, "403.2 MHz rounds to 403");
}

/* ---------------------------------------------------------------------------------------------
 * 3. The real ladders: what parses, what is usable, and where the table ends.
 *
 * These three fixtures are also the fixtures every later test selects from, so a mistake in one
 * of them shows up as a cascade instead of a single quiet pass. */

static VOID RealSilverLut()
{
    Fixture fx;
    BuildSilver(&fx);
    CheckEq(fx.count, 22u, "silver fixture has 22 rows including the tail");

    DaguEpssDomainTable tbl;
    Check(daguEpssParseLut(fx.freq, fx.volt, fx.count, 4u, &tbl), "silver LUT parses");
    CheckEq(tbl.entryCount, 20u, "silver table ends at the repeated frequency");
    CheckEq(tbl.usableCount, 18u, "silver has 18 full-core rows");
    CheckEq(tbl.rows[0].freqKhz, 300000u, "silver starts on the alternate clock");
    CheckEq(tbl.rows[17].freqKhz, 1804800u, "silver top full-core row");

    /* The last two decoded rows are the ones the safety rules exist for. */
    CheckEq(tbl.rows[18].freqKhz, 1920000u, "silver thermal row frequency");
    Check(tbl.rows[18].highTemp, "maxCores-1 row is marked high-temperature");
    Check(!tbl.rows[18].usable, "maxCores-1 row is not usable");
    CheckEq(tbl.rows[18].coreCount, 3u, "thermal row parks one core");

    CheckEq(tbl.rows[19].freqKhz, 1996800u, "silver boost row frequency");
    Check(tbl.rows[19].boost, "fewer-than-maxCores-1 row is marked boost");
    Check(!tbl.rows[19].usable, "boost row is not usable");
    CheckEq(tbl.rows[19].coreCount, 2u, "boost row runs two cores");

    /* Nothing past the marker may appear, including the 2112 MHz full-core row that was placed
     * there on purpose. */
    for (UINT32 i = 0u; i < tbl.entryCount; i++) {
        Check(tbl.rows[i].freqKhz != 2112000u, "row past the end-of-table marker is ignored");
    }
    CheckEq(tbl.rows[20].freqKhz, 0u, "rows past entryCount are cleared");
}

static VOID RealGoldLut()
{
    Fixture fx;
    BuildGold(&fx);
    DaguEpssDomainTable tbl;
    Check(daguEpssParseLut(fx.freq, fx.volt, fx.count, 4u, &tbl), "gold LUT parses");
    CheckEq(tbl.entryCount, 19u, "gold table ends at the repeated frequency");
    CheckEq(tbl.usableCount, 17u, "gold has 17 rows carrying the LUT flag");
    CheckEq(tbl.rows[16].freqKhz, 2419200u, "gold top usable row");
    Check(tbl.rows[17].highTemp, "gold cc=3 row is the driver's skip row");
    CheckEq(tbl.rows[17].coreCount, 3u, "the skip row is max_cores - 1");
    Check(tbl.rows[18].boost, "gold boost row");
    CheckEq(tbl.rows[18].coreCount, 2u, "gold boost row carries fewer cores");
    Check(!tbl.rows[18].usable, "gold boost row is not usable");
}

static VOID RealPrimeLut()
{
    Fixture fx;
    BuildPrime(&fx);
    DaguEpssDomainTable tbl;
    Check(daguEpssParseLut(fx.freq, fx.volt, fx.count, 4u, &tbl), "prime LUT parses");
    CheckEq(tbl.entryCount, 21u, "prime table ends at the repeated frequency");
    CheckEq(tbl.usableCount, 20u, "prime has 20 rows carrying the LUT flag");
    CheckEq(tbl.rows[19].freqKhz, 2841600u, "prime top usable row");
    Check(tbl.rows[20].highTemp, "prime cc=3 row is the driver's skip row");
    CheckEq(tbl.rows[20].coreCount, 3u, "prime skip row core count is max_cores - 1");
    Check(!tbl.rows[20].usable, "prime skip row is not usable");
}

/* ---------------------------------------------------------------------------------------------
 * 4. Cap boundaries.
 *
 * The one rule that must hold for every cap: the selected row is usable and at or below the cap,
 * unless the cap is under the slowest usable row, in which case the slowest usable row is the
 * answer. The 1804.8-vs-1804 pair is the interesting one: kHz comparison, not rounded MHz. */

static VOID BoundaryCaps()
{
    Fixture fx;
    BuildSilver(&fx);
    DaguEpssDomainTable tbl;
    Check(daguEpssParseLut(fx.freq, fx.volt, fx.count, 4u, &tbl), "silver LUT parses for caps");

    struct Case {
        UINT32 capMhz;
        UINT32 wantIndex;
    };
    /* The cap is compared at the rounded MHz the console prints for the row, so 403.2 answers a
     * 403 request and 1478.4 answers a 1478 one (the device's own off-by-one). */
    static const Case kCases[] = {
        { 0u,      0u },   /* floor: the slowest usable row */
        { 1u,      0u },
        { 200u,    0u },   /* still under 300 MHz */
        { 300u,    0u },
        { 301u,    0u },
        { 402u,    0u },   /* 403.2 MHz shows as 403 and is above 402 */
        { 403u,    1u },   /* exactly the row the console calls 403 MHz */
        { 404u,    1u },
        { 1477u,   11u },  /* 1478.4 shows as 1478 */
        { 1478u,   12u },  /* the device case: 1478 must hit 1478.4, not 1363.2 */
        { 1479u,   12u },
        { 1517u,   12u },
        { 1631u,   13u },  /* 1632.0 shows as 1632 and is above 1631 */
        { 1632u,   14u },  /* exactly on the 1632.0 MHz row */
        { 1708u,   14u },  /* 1708.8 shows as 1709 */
        { 1709u,   15u },
        { 1804u,   16u },  /* 1804.8 shows as 1805, so 1804 stops one row lower */
        { 1805u,   17u },
        { 1920u,   17u },  /* the skip row is above 1804.8 and is not usable */
        { 5000u,   17u },
        { 4000u,   17u },
    };

    for (UINT32 i = 0u; i < ARRAY_SIZE(kCases); i++) {
        UINT32 index = DAGU_EPSS_NO_INDEX;
        Check(daguEpssSelectIndex(tbl, kCases[i].capMhz, &index),
              "every cap over a usable table selects a row");
        CheckEq(index, kCases[i].wantIndex, "cap selects the expected row");
        Check(tbl.rows[index].usable, "selected row is always usable");
        CheckEq(tbl.rows[index].coreCount, 4u, "selected row always carries the LUT flag");
        Check(daguEpssKhzToMhz(tbl.rows[index].freqKhz) <= kCases[i].capMhz || index == 0u,
              "selected row's rounded MHz never exceeds the cap (row 0 is the floor)");
    }

    /* The documented exception: a cap under the slowest row still answers the slowest row. */
    UINT32 floor = DAGU_EPSS_NO_INDEX;
    Check(daguEpssSelectIndex(tbl, 0u, &floor), "zero cap still selects something");
    CheckEq(tbl.rows[floor].freqKhz, 300000u, "zero cap lands on the slowest usable row");

    /* daguEpssSelect carries the frequency along with the index. */
    DaguEpssSelection sel;
    Check(daguEpssSelect(tbl, 1805u, &sel), "selection helper succeeds");
    CheckEq(sel.index, 17u, "selection helper index");
    CheckEq(sel.freqKhz, 1804800u, "selection helper frequency");
    Check(!daguEpssSelect(tbl, 1805u, nullptr), "null selection is refused");
    Check(!daguEpssSelectIndex(tbl, 1805u, nullptr), "null index is refused");

    /* A table that was never parsed cannot be selected from. */
    DaguEpssDomainTable empty;
    daguEpssDomainTableClear(&empty);
    Check(!daguEpssSelectIndex(empty, 1805u, &floor), "unparsed table refuses selection");

    /* The entryCount guard: a caller-supplied table cannot point past the rows. */
    DaguEpssDomainTable forged = tbl;
    forged.entryCount = DAGU_EPSS_LUT_MAX_ROWS + 1u;
    Check(!daguEpssSelectIndex(forged, 1805u, &floor), "entryCount past the array is refused");

    DaguEpssDomainTable noUsable = tbl;
    noUsable.usableCount = 0u;
    Check(!daguEpssSelectIndex(noUsable, 1805u, &floor), "table with no usable row is refused");
}

/* ---------------------------------------------------------------------------------------------
 * 5. Mode presets.
 *
 * mode 0 must not write anything and must not select anything; the two writing modes map to a
 * ceiling per domain and then to whatever row the table has under it. Prime's mode-2 answer is
 * deliberately below 2419.2 MHz: the ladder has no 2419.2 MHz row, which is exactly the case a
 * hard-coded index would get wrong. */

static VOID ModePresets()
{
    UINT32 cap = 0u;
    Check(daguEpssModeCapMhz(DAGU_EPSS_MODE_CONSERVATIVE, 0u, &cap), "mode 1 silver has a cap");
    CheckEq(cap, 1517u, "mode 1 silver cap");
    Check(daguEpssModeCapMhz(DAGU_EPSS_MODE_CONSERVATIVE, 1u, &cap), "mode 1 gold has a cap");
    CheckEq(cap, 1805u, "mode 1 gold cap");
    Check(daguEpssModeCapMhz(DAGU_EPSS_MODE_CONSERVATIVE, 2u, &cap), "mode 1 prime has a cap");
    CheckEq(cap, 2016u, "mode 1 prime cap");

    Check(daguEpssModeCapMhz(DAGU_EPSS_MODE_BALANCED, 0u, &cap), "mode 2 silver has a cap");
    CheckEq(cap, 1709u, "mode 2 silver cap");
    Check(daguEpssModeCapMhz(DAGU_EPSS_MODE_BALANCED, 1u, &cap), "mode 2 gold has a cap");
    CheckEq(cap, 2112u, "mode 2 gold cap");
    Check(daguEpssModeCapMhz(DAGU_EPSS_MODE_BALANCED, 2u, &cap), "mode 2 prime has a cap");
    CheckEq(cap, 2419u, "mode 2 prime cap");

    Check(!daguEpssModeCapMhz(DAGU_EPSS_MODE_READONLY, 0u, &cap), "read-only mode has no cap");
    Check(!daguEpssModeCapMhz(DAGU_EPSS_MODE_FULL, 0u, &cap),
          "the full-table mode has no MHz cap either");
    Check(daguEpssModeCapMhz(DAGU_EPSS_MODE_DYNAMIC, 0u, &cap),
          "dynamic mode has a conservative initial cap");
    CheckEq(cap, 1517u, "dynamic silver cap is the conservative one");
    Check(daguEpssModeCapMhz(DAGU_EPSS_MODE_DYNAMIC, 1u, &cap), "dynamic gold cap");
    CheckEq(cap, 1805u, "dynamic gold cap is the conservative one");
    Check(daguEpssModeCapMhz(DAGU_EPSS_MODE_DYNAMIC, 2u, &cap), "dynamic prime cap");
    CheckEq(cap, 2016u, "dynamic prime cap is the conservative one");
    Check(!daguEpssModeCapMhz(5u, 0u, &cap), "unknown mode has no cap");
    Check(!daguEpssModeCapMhz(DAGU_EPSS_MODE_CONSERVATIVE, 3u, &cap), "no fourth domain cap");
    Check(!daguEpssModeCapMhz(DAGU_EPSS_MODE_CONSERVATIVE, 0u, nullptr), "null cap pointer refused");

    Check(!daguEpssModeWrites(DAGU_EPSS_MODE_READONLY), "read-only mode never writes");
    Check(daguEpssModeWrites(DAGU_EPSS_MODE_CONSERVATIVE), "mode 1 writes");
    Check(daguEpssModeWrites(DAGU_EPSS_MODE_BALANCED), "mode 2 writes");
    Check(daguEpssModeWrites(DAGU_EPSS_MODE_FULL), "mode 3 writes");
    Check(daguEpssModeWrites(DAGU_EPSS_MODE_DYNAMIC), "mode 4 writes the conservative initial rows");
    CheckEq(DAGU_EPSS_MODE_MAX, DAGU_EPSS_MODE_DYNAMIC, "the highest known mode is 4");
    CheckEq(DAGU_EPSS_MODE_DYNAMIC, 4u, "dynamic mode is 4");
    Check(!daguEpssModeWrites(5u), "unknown mode never writes");

    Fixture silver;
    Fixture gold;
    Fixture prime;
    BuildSilver(&silver);
    BuildGold(&gold);
    BuildPrime(&prime);

    DaguEpssDomainTable s;
    DaguEpssDomainTable g;
    DaguEpssDomainTable p;
    Check(daguEpssParseLut(silver.freq, silver.volt, silver.count, 4u, &s), "silver parses");
    Check(daguEpssParseLut(gold.freq, gold.volt, gold.count, 4u, &g), "gold parses");
    Check(daguEpssParseLut(prime.freq, prime.volt, prime.count, 4u, &p), "prime parses");

    struct Expected {
        const DaguEpssDomainTable *tbl;
        UINT32 domain;
        UINT32 wantMode1Index;
        UINT32 wantMode1Khz;
        UINT32 wantMode2Index;
        UINT32 wantMode2Khz;
        UINT32 wantMode3Index;
        UINT32 wantMode3Khz;
    };
    const Expected kExpected[] = {
        { &s, 0u, 12u, 1478400u, 15u, 1708800u, 17u, 1804800u },
        { &g, 1u, 10u, 1747200u, 13u, 2092800u, 16u, 2419200u },
        { &p, 2u, 11u, 1996800u, 14u, 2342400u, 19u, 2841600u },
    };

    for (UINT32 i = 0u; i < ARRAY_SIZE(kExpected); i++) {
        const Expected &e = kExpected[i];
        UINT32 index = DAGU_EPSS_NO_INDEX;

        Check(daguEpssSelectForMode(*e.tbl, DAGU_EPSS_MODE_CONSERVATIVE, e.domain, &index),
              "mode 1 selects for every domain");
        CheckEq(index, e.wantMode1Index, "mode 1 row");
        CheckEq(e.tbl->rows[index].freqKhz, e.wantMode1Khz, "mode 1 frequency");
        Check(e.tbl->rows[index].usable, "mode 1 row is usable");
        CheckEq(e.tbl->rows[index].coreCount, e.tbl->maxCores, "mode 1 row runs the whole cluster");

        Check(daguEpssSelectForMode(*e.tbl, DAGU_EPSS_MODE_DYNAMIC, e.domain, &index),
              "mode 4 selects for every domain");
        CheckEq(index, e.wantMode1Index, "mode 4 initial row is the conservative row");
        CheckEq(e.tbl->rows[index].freqKhz, e.wantMode1Khz, "mode 4 initial frequency");
        Check(e.tbl->rows[index].usable, "mode 4 row is usable");
        CheckEq(e.tbl->rows[index].coreCount, e.tbl->maxCores, "mode 4 row runs the whole cluster");

        Check(daguEpssSelectForMode(*e.tbl, DAGU_EPSS_MODE_BALANCED, e.domain, &index),
              "mode 2 selects for every domain");
        CheckEq(index, e.wantMode2Index, "mode 2 row");
        CheckEq(e.tbl->rows[index].freqKhz, e.wantMode2Khz, "mode 2 frequency");
        Check(e.tbl->rows[index].usable, "mode 2 row is usable");
        CheckEq(e.tbl->rows[index].coreCount, e.tbl->maxCores, "mode 2 row runs the whole cluster");

        /* Neither writing mode may land above its own ceiling. */
        UINT32 cap1 = 0u;
        UINT32 cap2 = 0u;
        Check(daguEpssModeCapMhz(DAGU_EPSS_MODE_CONSERVATIVE, e.domain, &cap1), "mode 1 cap");
        Check(daguEpssModeCapMhz(DAGU_EPSS_MODE_BALANCED, e.domain, &cap2), "mode 2 cap");
        Check(e.wantMode1Khz <= cap1 * 1000u, "mode 1 selection under its cap");
        Check(e.wantMode2Khz <= cap2 * 1000u, "mode 2 selection under its cap");

        index = DAGU_EPSS_NO_INDEX;
        Check(!daguEpssSelectForMode(*e.tbl, DAGU_EPSS_MODE_READONLY, e.domain, &index),
              "read-only mode selects nothing");
        CheckEq(index, DAGU_EPSS_NO_INDEX, "read-only mode leaves the index untouched");

        /* Mode 3 is the whole table: the highest usable row, and never the thermal/boost tail
         * that sits after it. */
        index = DAGU_EPSS_NO_INDEX;
        Check(daguEpssSelectForMode(*e.tbl, DAGU_EPSS_MODE_FULL, e.domain, &index),
              "mode 3 selects for every domain");
        CheckEq(index, e.wantMode3Index, "mode 3 row is the top usable row");
        CheckEq(e.tbl->rows[index].freqKhz, e.wantMode3Khz, "mode 3 frequency");
        Check(e.tbl->rows[index].usable, "mode 3 row is usable");
        CheckEq(e.tbl->rows[index].coreCount, e.tbl->maxCores, "mode 3 row runs the whole cluster");
        for (UINT32 row = index + 1u; row < e.tbl->entryCount; row++) {
            Check(!e.tbl->rows[row].usable, "mode 3 stops before the excluded tail");
        }

        /* The top-index helper is what mode 3 uses; it must refuse the same tables a selection
         * does, so a caller can never index a cleared or unparsed table. */
        UINT32 top = DAGU_EPSS_NO_INDEX;
        Check(daguEpssSelectTopIndex(*e.tbl, &top), "top-index helper selects");
        CheckEq(top, e.wantMode3Index, "top-index helper agrees with mode 3");
        Check(!daguEpssSelectTopIndex(*e.tbl, nullptr), "top-index helper refuses a null output");
    }
}

/* ---------------------------------------------------------------------------------------------
 * 6. Tables that must be refused.
 *
 * Refusing here is what keeps a wrong index off the hardware: the caller's contract is "parse
 * returned false, leave the domain alone". An `out` that still held rows after a failure would
 * make that contract easy to break, so every failure is also checked for a cleared table. */

static VOID RejectsInvalidTables()
{
    Fixture silver;
    BuildSilver(&silver);
    DaguEpssDomainTable tbl;
    UINT32 index = DAGU_EPSS_NO_INDEX;

    Check(!daguEpssParseLut(nullptr, silver.volt, silver.count, 4u, &tbl), "null frequency rows");
    Check(!daguEpssParseLut(silver.freq, nullptr, silver.count, 4u, &tbl), "null voltage rows");
    Check(!daguEpssParseLut(silver.freq, silver.volt, silver.count, 4u, nullptr), "null table");
    Check(!daguEpssParseLut(silver.freq, silver.volt, 0u, 4u, &tbl), "zero rows");
    Check(!daguEpssParseLut(silver.freq, silver.volt, silver.count, 0u, &tbl), "zero maxCores");
    Check(!daguEpssParseLut(silver.freq, silver.volt, silver.count, 8u, &tbl), "maxCores past 3 bits");

    /* Non-monotonic: 403.2 MHz followed by 300 MHz cannot be the table the rules describe. */
    Fixture down;
    down.AddRaw(KhzRow(403200u, 4u), VoltRow(600u, 0x20u));
    down.AddRaw(KhzRow(300000u, 4u), VoltRow(600u, 0x20u));
    down.AddRaw(KhzRow(499200u, 4u), VoltRow(650u, 0x21u));
    Check(!daguEpssParseLut(down.freq, down.volt, down.count, 4u, &tbl), "non-monotonic table is refused");
    CheckEq(tbl.entryCount, 0u, "refused table is cleared");

    /* Once refused, it must not be selectable either. */
    Check(!daguEpssSelectIndex(tbl, 1805u, &index), "refused table cannot be selected from");

    /* All-zero LUT: erased SRAM, no evidence of anything. */
    Fixture zeros;
    for (UINT32 i = 0u; i < 8u; i++) {
        zeros.AddRaw(0u, 0u);
    }
    Check(!daguEpssParseLut(zeros.freq, zeros.volt, zeros.count, 4u, &tbl), "all-zero table is refused");
    CheckEq(tbl.entryCount, 0u, "all-zero table is cleared");

    /* Every row parks a core: no full-core row exists, so there is nothing safe to write. */
    Fixture hot;
    hot.AddRaw(AltRow(3u), VoltRow(600u, 0x20u));
    hot.AddRaw(KhzRow(403200u, 3u), VoltRow(620u, 0x22u));
    hot.AddRaw(KhzRow(499200u, 3u), VoltRow(640u, 0x24u));
    hot.AddRaw(KhzRow(595200u, 2u), VoltRow(660u, 0x26u));
    Check(!daguEpssParseLut(hot.freq, hot.volt, hot.count, 4u, &tbl),
          "table with only thermal/boost rows is refused");
    CheckEq(tbl.usableCount, 0u, "refused thermal table is cleared");

    /* Boost only. */
    Fixture boost;
    boost.AddRaw(AltRow(1u), VoltRow(600u, 0x20u));
    boost.AddRaw(KhzRow(403200u, 2u), VoltRow(620u, 0x22u));
    boost.AddRaw(KhzRow(499200u, 1u), VoltRow(640u, 0x24u));
    Check(!daguEpssParseLut(boost.freq, boost.volt, boost.count, 4u, &tbl), "boost-only table is refused");

    /* A table whose rows all claim MORE than the logical flag (cc=5 for a 4 flag) must be refused
     * by the strict parse: no row carries the flag, so there is nothing to select and reinterpreting
     * it silently is exactly what red line 5 forbids. The explicit reconcile owns that shape. */
    Fixture higher;
    higher.AddRaw(AltRow(5u), VoltRow(600u, 0x20u));
    higher.AddRaw(KhzRow(710400u, 5u), VoltRow(620u, 0x22u));
    higher.AddRaw(KhzRow(825600u, 5u), VoltRow(640u, 0x24u));
    Check(!daguEpssParseLut(higher.freq, higher.volt, higher.count, 4u, &tbl),
          "rows carrying more than the LUT flag are refused by the strict parse");
    CheckEq(tbl.usableCount, 0u, "no row claims the LUT flag");

    /* The minimal legal table: one full-core row is enough to select from. */
    Fixture one;
    one.AddRaw(KhzRow(52u * DAGU_EPSS_XO_KHZ, 4u), VoltRow(700u, 0x28u));
    Check(daguEpssParseLut(one.freq, one.volt, one.count, 4u, &tbl), "single-row table parses");
    CheckEq(tbl.entryCount, 1u, "single-row entry count");
    Check(daguEpssSelectIndex(tbl, 5000u, &index), "single-row table selects");
    CheckEq(index, 0u, "single-row table lands on row 0");
}

/* ---------------------------------------------------------------------------------------------
 * 7. Where the table ends.
 *
 * The repeat rule and the erased tail both end the table; neither marker becomes a row. The
 * point of the check is that a row after either marker is never a candidate, because that is
 * where the hardware keeps nothing and a bogus index would be ignored-or-worse depending on the
 * controller's mood. */

static VOID TableEndMarkers()
{
    DaguEpssDomainTable tbl;

    /* Repeat of the previous frequency, immediately. */
    Fixture repeat;
    repeat.AddRaw(KhzRow(403200u, 4u), VoltRow(600u, 0x20u));
    repeat.AddRaw(KhzRow(403200u, 4u), VoltRow(620u, 0x22u));
    repeat.AddRaw(KhzRow(499200u, 4u), VoltRow(640u, 0x24u));
    Check(daguEpssParseLut(repeat.freq, repeat.volt, repeat.count, 4u, &tbl), "repeat-tail table parses");
    CheckEq(tbl.entryCount, 1u, "the repeated row is the end marker, not an entry");
    CheckEq(tbl.usableCount, 1u, "only the row before the marker is usable");

    /* Erased tail: zeros instead of a repeat. */
    Fixture tail;
    tail.AddRaw(AltRow(4u), VoltRow(600u, 0x20u));
    tail.AddRaw(KhzRow(403200u, 4u), VoltRow(620u, 0x22u));
    tail.AddRaw(0u, 0u);
    tail.AddRaw(0u, 0u);
    tail.AddRaw(KhzRow(499200u, 4u), VoltRow(660u, 0x26u));
    Check(daguEpssParseLut(tail.freq, tail.volt, tail.count, 4u, &tbl), "zero-tail table parses");
    CheckEq(tbl.entryCount, 2u, "the zero row ends the table");
    CheckEq(tbl.rows[1].freqKhz, 403200u, "last real row before the erased tail");

    /* An src=1 row with no LVAL is 0 kHz: not a frequency, so the table stops there. */
    Fixture zeroLval;
    zeroLval.AddRaw(AltRow(4u), VoltRow(600u, 0x20u));
    zeroLval.AddRaw(FreqRow(1u, 0u, 4u), VoltRow(620u, 0x22u));
    zeroLval.AddRaw(KhzRow(403200u, 4u), VoltRow(640u, 0x24u));
    Check(daguEpssParseLut(zeroLval.freq, zeroLval.volt, zeroLval.count, 4u, &tbl),
          "zero-LVAL table parses");
    CheckEq(tbl.entryCount, 1u, "a zero-kHz row ends the table");

    /* rowCount beyond the SRAM's 40 rows is clamped, not read past: the caller may hand in a
     * longer scan buffer, but the LUT cannot be longer than LUT_MAX_ENTRIES. */
    UINT32 bigFreq[45];
    UINT32 bigVolt[45];
    for (UINT32 i = 0u; i < 45u; i++) {
        bigFreq[i] = KhzRow((16u + i) * DAGU_EPSS_XO_KHZ, 4u);
        bigVolt[i] = VoltRow(600u + i, 0x20u);
    }
    Check(daguEpssParseLut(bigFreq, bigVolt, 45u, 4u, &tbl), "over-long table parses");
    CheckEq(tbl.entryCount, DAGU_EPSS_LUT_MAX_ROWS, "rowCount is clamped to the LUT size");
    CheckEq(tbl.usableCount, DAGU_EPSS_LUT_MAX_ROWS, "every clamped row is usable");
    CheckEq(tbl.rows[39].freqKhz, (16u + 39u) * DAGU_EPSS_XO_KHZ, "the 40th row is the last one read");
}

/* ---------------------------------------------------------------------------------------------
 * 8. The vote/restore state machine.
 *
 * Two invariants, both about writing REG_PERF_STATE: nothing is written before BeginVote agrees,
 * and restore answers with the exact value that was read, not with a row index chosen later. */

static VOID VoteAndRestore()
{
    Fixture gold;
    BuildGold(&gold);
    DaguEpssDomainTable tbl;
    Check(daguEpssParseLut(gold.freq, gold.volt, gold.count, 4u, &tbl), "gold parses for voting");
    CheckEq(tbl.entryCount, 19u, "gold entry count for voting");
    CheckEq(tbl.usableCount, 17u, "gold usable count for voting");

    DaguEpssDomainState st;
    daguEpssDomainStateReset(&st);
    Check(!st.voted, "a reset state has not voted");
    CheckEq(st.savedPerfIndex, DAGU_EPSS_NO_INDEX, "a reset state has no saved index");
    CheckEq(st.writtenIndex, DAGU_EPSS_NO_INDEX, "a reset state has no written index");

    /* Untouched domain: restore must be a no-op that does not even answer with a value. */
    UINT32 restore = 0xDEADBEEFu;
    Check(!daguEpssRestorePlan(&st, &restore), "restore before any vote is a no-op");
    CheckEq(restore, 0xDEADBEEFu, "a no-op restore writes nothing into the output");
    Check(!daguEpssRestorePlan(&st, nullptr), "a null restore output is refused");
    Check(!daguEpssRestorePlan(nullptr, &restore), "a null state is refused");

    /* Refusals before any write. */
    Check(!daguEpssBeginVote(nullptr, tbl, 16u, 7u, 0x1u), "null state is refused");
    Check(!daguEpssBeginVote(&st, tbl, 16u, 7u, 0x0u), "a disabled domain is refused");
    Check(!daguEpssBeginVote(&st, tbl, 16u, 7u, 0x2u), "bit 1 set is not an enabled domain");
    Check(!st.voted, "a refused vote leaves the state untouched");
    Check(!daguEpssBeginVote(&st, tbl, 19u, 7u, 0x1u), "an index past entryCount is refused");
    Check(!daguEpssBeginVote(&st, tbl, 17u, 7u, 0x1u), "a thermal row is refused");
    Check(!daguEpssBeginVote(&st, tbl, 18u, 7u, 0x1u), "a boost row is refused");
    Check(!daguEpssBeginVote(&st, tbl, 16u, 0x40u, 0x1u), "a saved index past 6 bits is refused");
    Check(!st.voted, "no refusal recorded a vote");

    /* The real vote: the bootloader had left the domain on row 7 ("2.16 GHz" in its own table),
     * we move it to the 2419.2 MHz row. */
    Check(daguEpssBeginVote(&st, tbl, 16u, 7u, 0x1u), "a full-core row votes");
    Check(st.voted, "the vote is recorded");
    CheckEq(st.savedPerfIndex, 7u, "the save is the value we read, not our row");
    CheckEq(st.writtenIndex, 16u, "the write is our row");
    CheckEq(st.verifiedKhz, 0u, "nothing has been verified yet");
    Check(!daguEpssVerifyReadback(&st, tbl, 0u, 0u), "a zero domain state is not a verified write");

    /* A second vote must not overwrite the original save. */
    Check(!daguEpssBeginVote(&st, tbl, 10u, 3u, 0x1u), "a second vote is refused");
    CheckEq(st.savedPerfIndex, 7u, "the original save survives a refused second vote");
    CheckEq(st.writtenIndex, 16u, "the written row survives a refused second vote");

    /* Readback of the row we asked for: LVAL 126 is 2419.2 MHz. */
    Check(daguEpssVerifyReadback(&st, tbl, 126u, 0u), "the readback matches the row");
    Check(st.verified, "a matching readback is recorded");
    CheckEq(st.verifiedKhz, 2419200u, "the readback frequency is kept");
    CheckEq(daguEpssDomainStateKhz(126u), 2419200u, "domain state LVAL 126 is 2419.2 MHz");
    CheckEq(daguEpssDomainStateMhz(126u), 2419u, "domain state 126 is 2419 MHz");

    /* Readback of a different row: the write took, but not where we aimed. The delta is real
     * evidence, so it has to be reported rather than turned into a pass. */
    Check(!daguEpssVerifyReadback(&st, tbl, 121u, 0u), "a different row does not verify");
    Check(!st.verified, "a mismatched readback is not recorded as verified");
    CheckEq(st.verifiedKhz, 2323200u, "the mismatched frequency is still recorded");

    /* One LVAL off (125 = 2400.0 MHz against the 2419.2 MHz row): 19200 kHz of delta. Zero
     * tolerance must call that a failure, and the default 20 MHz window must accept it. */
    Check(!daguEpssVerifyReadback(&st, tbl, 125u, 0u), "a one-LVAL delta fails at zero tolerance");
    CheckEq(st.verifiedKhz, 2400000u, "the one-LVAL readback is recorded");
    Check(daguEpssVerifyReadback(&st, tbl, 125u, 19200u), "a one-LVAL delta passes at exactly 19200");
    Check(daguEpssVerifyReadback(&st, tbl, 125u, DAGU_EPSS_VERIFY_TOLERANCE_KHZ),
          "a one-LVAL delta passes the default tolerance");

    /* Restore answers the saved value exactly, once. */
    restore = 0u;
    Check(daguEpssRestorePlan(&st, &restore), "restore after a vote plans a write");
    CheckEq(restore, 7u, "restore writes the saved index");
    Check(!st.voted, "restore clears the vote");
    Check(!daguEpssVerifyReadback(&st, tbl, 126u, 0u), "no readback after restore");

    restore = 0xDEADBEEFu;
    Check(!daguEpssRestorePlan(&st, &restore), "restore is one-shot");
    CheckEq(restore, 0xDEADBEEFu, "the second restore writes nothing");

    /* The 6-bit boundary is legal. */
    Check(daguEpssBeginVote(&st, tbl, 0u, DAGU_EPSS_PERF_INDEX_MASK, 0x1u),
          "a saved index of exactly 0x3F is accepted");
    CheckEq(st.savedPerfIndex, DAGU_EPSS_PERF_INDEX_MASK, "0x3F is saved verbatim");

    /* A table that was never parsed cannot be voted into. */
    daguEpssDomainStateReset(&st);
    DaguEpssDomainTable empty;
    daguEpssDomainTableClear(&empty);
    Check(!daguEpssBeginVote(&st, empty, 0u, 0u, 0x1u), "an unparsed table cannot be voted into");
    Check(!st.voted, "the failed vote left no record");

    /* A null table cannot be handed to the device either. */
    Check(!daguEpssVerifyReadback(nullptr, tbl, 126u, 0u), "null state readback is refused");
}

/* The whole-board state: three domains, only two of them voted, and the one that was not must
 * still restore to a no-op. This is the shape the kernel half will loop over. */
static VOID FullState()
{
    Fixture silver;
    Fixture gold;
    Fixture prime;
    BuildSilver(&silver);
    BuildGold(&gold);
    BuildPrime(&prime);

    DaguEpssDomainTable tables[DAGU_EPSS_DOMAIN_COUNT];
    Check(daguEpssParseLut(silver.freq, silver.volt, silver.count, 4u, &tables[0]), "silver parses");
    Check(daguEpssParseLut(gold.freq, gold.volt, gold.count, 4u, &tables[1]), "gold parses");
    Check(daguEpssParseLut(prime.freq, prime.volt, prime.count, 4u, &tables[2]), "prime parses");

    DaguEpssState state;
    daguEpssStateReset(&state);
    for (UINT32 d = 0u; d < DAGU_EPSS_DOMAIN_COUNT; d++) {
        Check(!state.domain[d].voted, "a reset board has not voted");
        CheckEq(state.domain[d].savedPerfIndex, DAGU_EPSS_NO_INDEX, "a reset board has no save");
    }

    /* Vote Silver at its 1478.4 MHz row (saved 2) and Prime at its 1996.8 MHz row (saved 0);
     * leave Gold alone, as a domain whose LUT failed to parse would be. */
    Check(daguEpssBeginVote(&state.domain[0], tables[0], 12u, 2u, 0x1u), "silver votes");
    Check(daguEpssBeginVote(&state.domain[2], tables[2], 11u, 0u, 0x1u), "prime votes");
    Check(!state.domain[1].voted, "gold was not voted");

    UINT32 index = 0u;
    Check(daguEpssRestorePlan(&state.domain[0], &index), "silver restores");
    CheckEq(index, 2u, "silver restores its own saved index");
    Check(!daguEpssRestorePlan(&state.domain[1], &index), "gold restores as a no-op");
    CheckEq(index, 2u, "the gold no-op changed nothing");
    Check(daguEpssRestorePlan(&state.domain[2], &index), "prime restores");
    CheckEq(index, 0u, "prime restores its own saved index");

    for (UINT32 d = 0u; d < DAGU_EPSS_DOMAIN_COUNT; d++) {
        Check(!state.domain[d].voted, "nothing is left voted after restore");
    }

    /* The state objects are independently resettable and sized for three domains. */
    CheckEq((UINT32)sizeof(state.domain), (UINT32)(DAGU_EPSS_DOMAIN_COUNT * sizeof(DaguEpssDomainState)),
            "the board state holds one record per domain");
    daguEpssStateReset(&state);
    daguEpssStateReset(nullptr);
    daguEpssDomainStateReset(nullptr);
    CheckEq(state.domain[0].savedPerfIndex, DAGU_EPSS_NO_INDEX, "a reset board has no save");
}

/* ---------------------------------------------------------------------------------------------
 * 9. Raw observation.
 *
 * The driver prints this whether or not the decode succeeds, so the numbers must be the words in
 * the SRAM and nothing else: a count that stops at the erased tail, the set of core_count values
 * that are really there, and the first rows verbatim so `cpu.lut` can show (freq, volt) in hex.
 * None of it may decide anything, which is why it has its own struct and its own entry point. */

static VOID RawObservation()
{
    DaguEpssRawSummary raw;
    Check(!daguEpssRawSummaryFill(nullptr, nullptr, 0u, &raw), "null frequency rows are refused");

    Fixture silver;
    BuildSilver(&silver);
    Check(daguEpssRawSummaryFill(silver.freq, silver.volt, silver.count, &raw), "silver summary fills");
    CheckEq(raw.rawRows, 22u, "every silver word is non-zero, tail row included");
    CheckEq(raw.observedCoreMask, 0x1Cu, "silver words carry core counts 2, 3 and 4");
    Check(!raw.uniformCoreCount, "a real ladder is not uniform");
    Check(raw.allVoltNonZero, "the fixture's voltages are all non-zero");
    CheckEq(raw.firstFreqWord[0], AltRow(4u), "word 0 is the alternate-clock row verbatim");
    CheckEq(raw.firstVoltWord[0], VoltRow(600u, 0x20u), "volt word 0 is verbatim");
    CheckEq(raw.firstFreqWord[DAGU_EPSS_RAW_DIAG_ROWS - 1u], silver.freq[DAGU_EPSS_RAW_DIAG_ROWS - 1u],
            "the last kept word is the eighth raw word");

    Fixture gold;
    BuildGold(&gold);
    Check(daguEpssRawSummaryFill(gold.freq, gold.volt, gold.count, &raw), "gold summary fills");
    CheckEq(raw.observedCoreMask, 0x1Cu, "gold words carry the LUT flag 4, the skip row 3 and 2");

    Fixture prime;
    BuildPrime(&prime);
    Check(daguEpssRawSummaryFill(prime.freq, prime.volt, prime.count, &raw), "prime summary fills");
    CheckEq(raw.observedCoreMask, 0x18u, "prime words carry 4 and 3, the device's cc=0x18");

    /* The erased tail ends the count even when a later word is data again: the SRAM says the table
     * stops there, and a diagnostic that walked on would report a row the decoder never sees. */
    Fixture tail;
    tail.AddRaw(KhzRow(403200u, 4u), VoltRow(700u, 0x28u));
    tail.AddRaw(KhzRow(499200u, 4u), VoltRow(700u, 0x28u));
    tail.AddRaw(0u, 0u);
    tail.AddRaw(KhzRow(595200u, 4u), VoltRow(700u, 0x28u));
    Check(daguEpssRawSummaryFill(tail.freq, tail.volt, tail.count, &raw), "zero-tail summary fills");
    CheckEq(raw.rawRows, 2u, "the erased word ends the raw count");
    CheckEq(raw.observedCoreMask, 0x10u, "only the words before the tail are counted");

    /* Uniformity is what the reconcile keys on, so it has to be reported exactly. */
    Fixture uniform;
    uniform.AddRaw(AltRow(4u), VoltRow(600u, 0x20u));
    uniform.AddRaw(KhzRow(710400u, 4u), VoltRow(620u, 0x22u));
    Check(daguEpssRawSummaryFill(uniform.freq, uniform.volt, uniform.count, &raw), "uniform summary fills");
    Check(raw.uniformCoreCount, "four-core rows are uniform");
    CheckEq(raw.uniformCoreValue, 4u, "the uniform value is the one the words carry");

    /* A zero voltage is the one hardware fact that makes a row unusable regardless of core_count. */
    Fixture noRail;
    noRail.AddRaw(KhzRow(403200u, 4u), VoltRow(0u, 0x20u));
    noRail.AddRaw(KhzRow(499200u, 4u), VoltRow(700u, 0x20u));
    Check(daguEpssRawSummaryFill(noRail.freq, noRail.volt, noRail.count, &raw), "no-rail summary fills");
    Check(!raw.allVoltNonZero, "a zero millivolt word is reported");

    Check(daguEpssRawSummaryFill(silver.freq, silver.volt, 0u, &raw), "a zero row count still fills");
    CheckEq(raw.rawRows, 0u, "a zero row count reads nothing");

    /* The scan is capped at the SRAM's 40 rows, not at whatever the caller passes. */
    UINT32 bigFreq[45];
    UINT32 bigVolt[45];
    for (UINT32 i = 0u; i < 45u; i++) {
        bigFreq[i] = KhzRow((16u + i) * DAGU_EPSS_XO_KHZ, 4u);
        bigVolt[i] = VoltRow(600u + i, 0x20u);
    }
    Check(daguEpssRawSummaryFill(bigFreq, bigVolt, 45u, &raw), "an over-long scan fills");
    CheckEq(raw.rawRows, DAGU_EPSS_LUT_MAX_ROWS, "the raw scan stops at 40 words");
}

/* ---------------------------------------------------------------------------------------------
 * 10. The core_count reconcile.
 *
 * With the SM8250-AC model settled -- the LUT core_count is a logical flag (4) on all three
 * domains, and a cc == flag-1 row is the official driver's skip row -- the reconcile is no longer
 * what makes this board work. It stays as the last-resort escape hatch for a table whose largest
 * core_count is ABOVE the flag, and it must still refuse everything that could park a core, so
 * "the table parsed" can never mean "some row is not the cluster's". */

static VOID CoreCountFallback()
{
    /* A ladder whose rows all claim five cores while the device's logical flag is four. The strict
     * parse refuses it (no row carries the flag); the explicit reconcile may adopt the five-core
     * rows, because claiming MORE cores than the flag cannot park one. */
    Fixture wide;
    wide.AddRaw(AltRow(5u), VoltRow(600u, 0x20u));
    wide.AddRaw(KhzRow(710400u, 5u), VoltRow(620u, 0x22u));
    wide.AddRaw(KhzRow(1804800u, 5u), VoltRow(900u, 0x30u));
    wide.AddRaw(KhzRow(2419200u, 5u), VoltRow(1023u, 0x3Fu));

    DaguEpssDomainTable tbl;
    UINT32 index = DAGU_EPSS_NO_INDEX;
    Check(!daguEpssParseLut(wide.freq, wide.volt, wide.count, 4u, &tbl),
          "the strict parse refuses a cc=5 table for a 4 flag");
    CheckEq(tbl.entryCount, 0u, "the refused table is cleared even with the reconcile available");

    Check(daguEpssParseLutWithCoreCountFallback(wide.freq, wide.volt, wide.count, 4u, &tbl),
          "the reconcile accepts the over-declaration");
    CheckEq(tbl.entryCount, 4u, "the reconciled table keeps every row");
    CheckEq(tbl.usableCount, 4u, "every reconciled row is selectable");
    Check(tbl.coreCountFallback, "the reconcile marks itself");
    CheckEq(tbl.fallbackCoreCount, 5u, "the reconcile records the value it accepted");
    CheckEq(tbl.maxCores, 4u, "the table still remembers the logical flag");
    CheckEq(tbl.observedCoreMask, 0x20u, "the observed core count is the firmware's, not ours");
    for (UINT32 i = 0u; i < tbl.entryCount; i++) {
        Check(tbl.rows[i].usable, "every reconciled row is usable");
        Check(!tbl.rows[i].highTemp, "no reconciled row is left as a skip row");
        Check(!tbl.rows[i].boost, "no reconciled row is left as a boost row");
        CheckEq(tbl.rows[i].coreCount, 5u, "the raw core_count is preserved for the log");
    }

    /* Selection and the cap still work on a reconciled table, and never exceed the ceiling. */
    Check(daguEpssSelectIndex(tbl, 1805u, &index), "a reconciled table selects");
    CheckEq(index, 2u, "the 1804.8 MHz row is the answer under 1805 MHz");
    CheckEq(tbl.rows[index].freqKhz, 1804800u, "the selected frequency is the row's");
    Check(daguEpssSelectIndex(tbl, 5000u, &index), "a high cap selects the top row");
    CheckEq(index, 3u, "a high cap lands on 2419.2 MHz");

    /* A reconciled table is still a vetted table: the vote/restore machine accepts it. */
    DaguEpssDomainState st;
    daguEpssDomainStateReset(&st);
    Check(daguEpssBeginVote(&st, tbl, 3u, 1u, 0x1u), "a reconciled row can be voted");
    Check(daguEpssVerifyReadback(&st, tbl, 126u, 0u), "a reconciled row verifies on readback");

    /* The strict parse over a real (flag-carrying) table must leave the fallback flags alone. */
    Fixture gold;
    BuildGold(&gold);
    Check(daguEpssParseLut(gold.freq, gold.volt, gold.count, 4u, &tbl), "gold parses strictly");
    Check(!tbl.coreCountFallback, "a measured table is not marked as reconciled");
    CheckEq(tbl.fallbackCoreCount, 0u, "a measured table records no fallback value");
    CheckEq(tbl.observedCoreMask, 0x1Cu, "a measured table still reports its core counts");
    Check(daguEpssParseLutWithCoreCountFallback(gold.freq, gold.volt, gold.count, 4u, &tbl),
          "the reconcile accepts a table the strict parse already accepted");
    Check(!tbl.coreCountFallback, "a strict success is not relabelled");
    CheckEq(tbl.usableCount, 17u, "the strict success keeps its usable count");

    /* Under-declaration: a table whose rows all carry cc=3 (= flag-1), i.e. nothing but the
     * official driver's skip rows. That is the park-a-core shape, so the reconcile must refuse it
     * even though it is uniform. */
    Fixture parked;
    parked.AddRaw(AltRow(3u), VoltRow(600u, 0x20u));
    parked.AddRaw(KhzRow(403200u, 3u), VoltRow(620u, 0x22u));
    parked.AddRaw(KhzRow(499200u, 3u), VoltRow(640u, 0x24u));
    Check(!daguEpssParseLutWithCoreCountFallback(parked.freq, parked.volt, parked.count, 4u, &tbl),
          "a uniform under-declaration is never reconciled");
    CheckEq(tbl.usableCount, 0u, "the refused under-declaration is cleared");

    /* An over-declared ladder plus a reduced-core tail: only the over-declared rows become the
     * ladder, the tail keeps its refusal reason. */
    Fixture mainPlusHot;
    mainPlusHot.AddRaw(AltRow(5u), VoltRow(600u, 0x20u));
    mainPlusHot.AddRaw(KhzRow(710400u, 5u), VoltRow(620u, 0x22u));
    mainPlusHot.AddRaw(KhzRow(1804800u, 5u), VoltRow(900u, 0x30u));
    mainPlusHot.AddRaw(KhzRow(1920000u, 2u), VoltRow(940u, 0x32u));
    Check(daguEpssParseLutWithCoreCountFallback(mainPlusHot.freq, mainPlusHot.volt,
                                                mainPlusHot.count, 4u, &tbl),
          "an over-declared ladder with a reduced-core tail reconciles");
    CheckEq(tbl.usableCount, 3u, "only the over-declared ladder rows become selectable");
    Check(!tbl.rows[3].usable, "the reduced-core tail stays excluded");
    Check(tbl.rows[3].boost || tbl.rows[3].highTemp, "the reduced-core tail keeps its refusal reason");
    Check(daguEpssSelectIndex(tbl, 5000u, &index), "the reconciled ladder selects");
    CheckEq(index, 2u, "the top reconciled row is the 1804.8 MHz one");
    CheckEq(tbl.rows[index].coreCount, 5u, "the selected row is an over-declared row");

    /* Two different over-declarations in one table is not one firmware claim: refuse it, because
     * picking either value is a guess. */
    Fixture twoClaims;
    twoClaims.AddRaw(AltRow(6u), VoltRow(600u, 0x20u));
    twoClaims.AddRaw(KhzRow(710400u, 5u), VoltRow(620u, 0x22u));
    Check(!daguEpssParseLutWithCoreCountFallback(twoClaims.freq, twoClaims.volt, twoClaims.count, 4u,
                                                 &tbl),
          "two different over-declarations are refused");
    CheckEq(tbl.usableCount, 0u, "the refused two-claim table is cleared");

    /* A row at no rail: even an over-declaration is refused, because that row would still be
     * written. */
    Fixture noRail;
    noRail.AddRaw(AltRow(5u), VoltRow(600u, 0x20u));
    noRail.AddRaw(KhzRow(710400u, 5u), VoltRow(0u, 0x22u));
    Check(!daguEpssParseLutWithCoreCountFallback(noRail.freq, noRail.volt, noRail.count, 4u, &tbl),
          "a zero-voltage row blocks the reconcile");

    /* Structural failures are not reconciled either: the same decode gate runs first. */
    Fixture down;
    down.AddRaw(KhzRow(1804800u, 5u), VoltRow(900u, 0x30u));
    down.AddRaw(KhzRow(710400u, 5u), VoltRow(620u, 0x22u));
    Check(!daguEpssParseLutWithCoreCountFallback(down.freq, down.volt, down.count, 4u, &tbl),
          "a non-monotonic table is not reconciled");

    Fixture empty;
    Check(!daguEpssParseLutWithCoreCountFallback(empty.freq, empty.volt, 0u, 4u, &tbl),
          "an empty table is not reconciled");
    Check(!daguEpssParseLutWithCoreCountFallback(wide.freq, wide.volt, wide.count, 0u, &tbl),
          "a zero LUT flag is not reconciled");
    Check(!daguEpssParseLutWithCoreCountFallback(nullptr, wide.volt, wide.count, 4u, &tbl),
          "null rows are not reconciled");
}

/* ---------------------------------------------------------------------------------------------
 * 11. The SM8250-AC tables the v53 probe actually read.
 *
 * This is the shape the device proves, and it is the reason the old "physical cores per cluster"
 * filter was wrong:
 *   little  17/17 rows usable, 300..1805 MHz, every row cc=4, boot idx 13 (1517 MHz);
 *   big     18/18 rows usable, 710..2419 MHz, every row cc=4, boot idx 0  (710 MHz);
 *   prime   normal rows cc=4 plus cc=3 rows, i.e. observedCoreMask 0x18, boot idx 0 (845 MHz).
 * Strict parsing with the logical flag 4 must accept all of it and exclude exactly prime's cc=3
 * rows -- which is qcom-cpufreq-hw.c:484 refusing core_count == max_cores - 1. */

static VOID Sm8250DeviceShape()
{
    /* Little: the device read 17 rows from 300 to 1805 MHz, all cc=4. The exact ladder is the
     * board's own (16 XO rows plus the alternate-clock row at 300 MHz). */
    static const UINT32 kLittleKhz[] = {
        403200u, 499200u, 595200u, 691200u, 787200u, 883200u, 979200u, 1075200u,
        1171200u, 1267200u, 1363200u, 1478400u, 1555200u, 1632000u, 1708800u, 1804800u,
    };
    Fixture little;
    little.AddRaw(AltRow(4u), VoltRow(576u, 0x18u));
    for (UINT32 i = 0u; i < ARRAY_SIZE(kLittleKhz); i++) {
        little.AddRaw(KhzRow(kLittleKhz[i], 4u), VoltRow(584u + i * 12u, 0x20u));
    }

    /* Big: the device read 18 rows from 710 to 2419 MHz, every one cc=4 (no thermal tail at all,
     * which is why the old physical-core filter left it completely empty). */
    static const UINT32 kBigKhz[] = {
        710400u, 825600u, 940800u, 1056000u, 1171200u, 1286400u, 1401600u, 1516800u,
        1632000u, 1747200u, 1862400u, 1977600u, 2092800u, 2208000u, 2275200u, 2323200u,
        2361600u, 2419200u,
    };
    Fixture big;
    for (UINT32 i = 0u; i < ARRAY_SIZE(kBigKhz); i++) {
        big.AddRaw(KhzRow(kBigKhz[i], 4u), VoltRow(592u + i * 20u, 0x22u));
    }

    /* Prime: flag rows plus two cc=3 (= max_cores-1) rows at the top, the ones the official
     * driver skips. This is the device's cc=0x18. */
    Fixture prime;
    prime.AddRaw(AltRow(4u), VoltRow(600u, 0x20u));
    prime.AddRaw(KhzRow(844800u, 4u), VoltRow(608u, 0x21u));
    prime.AddRaw(KhzRow(1996800u, 4u), VoltRow(760u, 0x2Cu));
    prime.AddRaw(KhzRow(2841600u, 4u), VoltRow(944u, 0x3Fu));
    prime.AddRaw(KhzRow(2956800u, 3u), VoltRow(960u, 0x3Fu));
    prime.AddRaw(KhzRow(3072000u, 3u), VoltRow(976u, 0x3Fu));

    struct Case {
        const Fixture *fx;
        const CHAR8 *name;
        UINT32 wantRows;
        UINT32 wantUsable;
        UINT16 wantMask;
        UINT32 wantTopMhz;
    };
    const Case kCases[] = {
        { &little, "little", 17u, 17u, 0x10u, 1805u },
        { &big, "big", 18u, 18u, 0x10u, 2419u },
        { &prime, "prime", 6u, 4u, 0x18u, 2842u },  /* 2841.6 MHz prints as 2842 */
    };

    for (UINT32 c = 0u; c < ARRAY_SIZE(kCases); c++) {
        DaguEpssDomainTable tbl;
        const Case &e = kCases[c];
        Check(daguEpssParseLut(e.fx->freq, e.fx->volt, e.fx->count, 4u, &tbl),
              "the device's table parses strictly with the logical LUT flag");
        CheckEq(tbl.entryCount, e.wantRows, "the device's row count is preserved");
        CheckEq(tbl.usableCount, e.wantUsable, "exactly the flag-carrying rows are usable");
        CheckEq((UINT32)tbl.observedCoreMask, (UINT32)e.wantMask,
                "the observed core_count mask matches the device");
        Check(!tbl.coreCountFallback, "the device's tables need no reconcile");
        CheckEq(tbl.fallbackCoreCount, 0u, "and record no fallback value");
        CheckEq(tbl.maxCores, 4u, "the filter was the logical flag");

        for (UINT32 i = 0u; i < tbl.entryCount; i++) {
            const BOOL isFlagRow = tbl.rows[i].coreCount == 4u;
            CheckEq(tbl.rows[i].usable ? 1u : 0u, isFlagRow ? 1u : 0u,
                    "usable exactly when the row carries the flag");
            if (!isFlagRow) {
                Check(tbl.rows[i].highTemp, "a cc=3 row is the driver's skip row");
            }
        }

        UINT32 index = DAGU_EPSS_NO_INDEX;
        Check(daguEpssSelectTopIndex(tbl, &index), "the device's top usable row selects");
        CheckEq(index, e.wantUsable - 1u, "the top row is the last flag-carrying one");
        CheckEq(daguEpssKhzToMhz(tbl.rows[index].freqKhz), e.wantTopMhz,
                "the top usable MHz is the device's");
        Check(daguEpssSelectIndex(tbl, e.wantTopMhz, &index), "a cap at the top MHz selects it");
        CheckEq(daguEpssKhzToMhz(tbl.rows[index].freqKhz), e.wantTopMhz,
                "and lands on the row printed with that MHz");
    }

    /* Prime's excluded tail: the user must see them, and no cap may reach them. */
    DaguEpssDomainTable primeTbl;
    Check(daguEpssParseLut(prime.freq, prime.volt, prime.count, 4u, &primeTbl), "prime parses");
    Check(!primeTbl.rows[4].usable, "prime's first cc=3 row is excluded");
    Check(!primeTbl.rows[5].usable, "prime's second cc=3 row is excluded");
    UINT32 index = DAGU_EPSS_NO_INDEX;
    Check(daguEpssSelectIndex(primeTbl, 5000u, &index), "prime's highest cap selects");
    CheckEq(index, 3u, "prime's highest cap stops at the last flag row, not the cc=3 tail");
}

/* ---------------------------------------------------------------------------------------------
 * Per-CPU utilization differential (DaguEpssCore.h).
 *
 * The sampler is the observation half of the `armcpu-edge` experiment and the input to a 50 ms
 * governor: two cumulative tick snapshots in, per-core busy% and per-domain max/avg out. The
 * cases below are the ones that could silently produce a wrong governor input: a fresh baseline
 * that claims 100%, a window with no ticks (0/0), a 32-bit tick wrap, a total delta above 2^32
 * (summed in 32 bits it would wrap to zero), and the three-cluster fold with rounding. */
static DaguCpuTicks MakeTicks(UINT32 user, UINT32 system, UINT32 idle, UINT32 nice)
{
    DaguCpuTicks t;
    t.user = user;
    t.system = system;
    t.idle = idle;
    t.nice = nice;
    return t;
}

/* One core's delta with exactly `busy` busy ticks out of 100 total -> `busy` percent. */
static DaguCpuTicks BusyDelta(UINT32 busy)
{
    return MakeTicks(busy, 0u, 100u - busy, 0u);
}

static VOID CpuLoadDifferential()
{
    DaguCpuTicks ticks[DAGU_CPU_LOAD_CORE_COUNT] = {};
    DaguCpuLoadState state{};
    DaguCpuLoadSample sample{};

    /* Argument validation: false and a cleared output (never stale percentages). */
    sample.busy_pct[0] = 99u;
    sample.valid = true;
    Check(!dagu_cpu_load_step(nullptr, ticks, DAGU_CPU_LOAD_CORE_COUNT, &sample),
          "a null state is refused");
    Check(!sample.valid && sample.busy_pct[0] == 0u,
          "a refused step clears the sample instead of leaving stale values");
    Check(!dagu_cpu_load_step(&state, nullptr, DAGU_CPU_LOAD_CORE_COUNT, &sample),
          "a null tick snapshot is refused");
    Check(!dagu_cpu_load_step(&state, ticks, 0u, &sample),
          "a zero core count is refused");
    Check(!dagu_cpu_load_step(&state, ticks, DAGU_CPU_LOAD_CORE_COUNT + 1u, &sample),
          "a core count past the SM8250 count is refused");
    Check(!dagu_cpu_load_step(&state, ticks, DAGU_CPU_LOAD_CORE_COUNT, nullptr),
          "a null sample output is refused");

    /* First call: baseline only. Not 100%, not a stale value: valid=false and all zeros. */
    for (UINT32 cpu = 0u; cpu < DAGU_CPU_LOAD_CORE_COUNT; cpu++) {
        ticks[cpu] = MakeTicks(1000u + cpu, 200u, 5000u, 10u);
    }
    Check(dagu_cpu_load_step(&state, ticks, DAGU_CPU_LOAD_CORE_COUNT, &sample),
          "the first sample is accepted as the baseline");
    Check(!sample.valid, "the baseline sample is marked invalid, never a fake 100%");
    Check(state.havePrev, "the baseline is remembered in the state");
    for (UINT32 cpu = 0u; cpu < DAGU_CPU_LOAD_CORE_COUNT; cpu++) {
        CheckEq(sample.busy_pct[cpu], 0u, "baseline per-core busy% is zero");
    }
    for (UINT32 d = 0u; d < DAGU_EPSS_DOMAIN_COUNT; d++) {
        CheckEq(sample.max_busy_pct[d], 0u, "baseline domain max is zero");
        CheckEq(sample.avg_busy_pct[d], 0u, "baseline domain avg is zero");
    }

    /* Same snapshot again: total delta 0 must be 0%, not 0/0 or 100%. */
    Check(dagu_cpu_load_step(&state, ticks, DAGU_CPU_LOAD_CORE_COUNT, &sample),
          "the second sample with identical ticks is accepted");
    Check(sample.valid, "the second sample is valid");
    for (UINT32 cpu = 0u; cpu < DAGU_CPU_LOAD_CORE_COUNT; cpu++) {
        CheckEq(sample.busy_pct[cpu], 0u, "zero total delta reports 0% for the core");
    }
    for (UINT32 d = 0u; d < DAGU_EPSS_DOMAIN_COUNT; d++) {
        CheckEq(sample.max_busy_pct[d], 0u, "zero total delta gives domain max 0");
        CheckEq(sample.avg_busy_pct[d], 0u, "zero total delta gives domain avg 0");
    }

    /* All busy: user+system+nice advance, idle does not -> 100% on every core. */
    for (UINT32 cpu = 0u; cpu < DAGU_CPU_LOAD_CORE_COUNT; cpu++) {
        ticks[cpu].user += 30u;
        ticks[cpu].system += 10u;
        ticks[cpu].nice += 5u;
    }
    Check(dagu_cpu_load_step(&state, ticks, DAGU_CPU_LOAD_CORE_COUNT, &sample),
          "the all-busy sample is accepted");
    for (UINT32 cpu = 0u; cpu < DAGU_CPU_LOAD_CORE_COUNT; cpu++) {
        CheckEq(sample.busy_pct[cpu], 100u, "busy with no idle delta is 100%");
    }
    for (UINT32 d = 0u; d < DAGU_EPSS_DOMAIN_COUNT; d++) {
        CheckEq(sample.max_busy_pct[d], 100u, "all-busy domain max is 100%");
        CheckEq(sample.avg_busy_pct[d], 100u, "all-busy domain avg is 100%");
    }

    /* All idle: only idle ticks advance -> 0%, no divide-by-zero. */
    for (UINT32 cpu = 0u; cpu < DAGU_CPU_LOAD_CORE_COUNT; cpu++) {
        ticks[cpu].idle += 45u;
    }
    Check(dagu_cpu_load_step(&state, ticks, DAGU_CPU_LOAD_CORE_COUNT, &sample),
          "the all-idle sample is accepted");
    for (UINT32 cpu = 0u; cpu < DAGU_CPU_LOAD_CORE_COUNT; cpu++) {
        CheckEq(sample.busy_pct[cpu], 0u, "idle-only ticks report 0%");
    }
    for (UINT32 d = 0u; d < DAGU_EPSS_DOMAIN_COUNT; d++) {
        CheckEq(sample.max_busy_pct[d], 0u, "all-idle domain max is 0");
        CheckEq(sample.avg_busy_pct[d], 0u, "all-idle domain avg is 0");
    }

    /* Mixed: Silver {0,50,100,25} -> max 100 avg 44; Gold {10,20,30} -> max 30 avg 20;
     * Prime {7} -> max 7 avg 7. The Silver mean is 43.75 and checks the rounding rule. */
    static const UINT32 kMixed[DAGU_CPU_LOAD_CORE_COUNT] = {0u, 50u, 100u, 25u,
                                                             10u, 20u, 30u, 7u};
    for (UINT32 cpu = 0u; cpu < DAGU_CPU_LOAD_CORE_COUNT; cpu++) {
        const DaguCpuTicks d = BusyDelta(kMixed[cpu]);
        ticks[cpu].user += d.user;
        ticks[cpu].idle += d.idle;
    }
    Check(dagu_cpu_load_step(&state, ticks, DAGU_CPU_LOAD_CORE_COUNT, &sample),
          "the mixed sample is accepted");
    for (UINT32 cpu = 0u; cpu < DAGU_CPU_LOAD_CORE_COUNT; cpu++) {
        CheckEq(sample.busy_pct[cpu], kMixed[cpu], "each core reports its own busy%");
    }
    CheckEq(sample.max_busy_pct[0], 100u, "Silver max is the busiest core");
    CheckEq(sample.avg_busy_pct[0], 44u, "Silver avg rounds 43.75 to 44");
    CheckEq(sample.max_busy_pct[1], 30u, "Gold max is the busiest core");
    CheckEq(sample.avg_busy_pct[1], 20u, "Gold avg is the mean of its three cores");
    CheckEq(sample.max_busy_pct[2], 7u, "Prime max is its only core");
    CheckEq(sample.avg_busy_pct[2], 7u, "Prime avg is its only core");

    /* A core whose counters do not move contributes 0% (not 0/0), the others still measure. */
    for (UINT32 cpu = 1u; cpu < DAGU_CPU_LOAD_CORE_COUNT; cpu++) {
        ticks[cpu].user += 50u;
        ticks[cpu].idle += 50u;
    }
    Check(dagu_cpu_load_step(&state, ticks, DAGU_CPU_LOAD_CORE_COUNT, &sample),
          "the sample with one unchanged core is accepted");
    CheckEq(sample.busy_pct[0], 0u, "an unchanged core reports 0%");
    for (UINT32 cpu = 1u; cpu < DAGU_CPU_LOAD_CORE_COUNT; cpu++) {
        CheckEq(sample.busy_pct[cpu], 50u, "the other cores report 50%");
    }
    CheckEq(sample.max_busy_pct[0], 50u, "Silver max ignores the unchanged core's zero");
    CheckEq(sample.avg_busy_pct[0], 38u, "Silver avg rounds 37.5 to 38");
    CheckEq(sample.avg_busy_pct[1], 50u, "Gold avg is 50");
    CheckEq(sample.avg_busy_pct[2], 50u, "Prime avg is 50");

    /* 32-bit counter wrap: every field crosses 0xFFFFFFFF and the delta is still right.
     * Deltas: user 32, system 2, idle 6, nice 5 -> busy 39/45 -> 86.67% -> 87%. */
    DaguCpuLoadState wrapState{};
    DaguCpuTicks wrap[DAGU_CPU_LOAD_CORE_COUNT] = {};
    for (UINT32 cpu = 0u; cpu < DAGU_CPU_LOAD_CORE_COUNT; cpu++) {
        wrap[cpu] = MakeTicks(0xFFFFFFF0u, 0xFFFFFFFEu, 0xFFFFFFFFu, 0xFFFFFFFCu);
    }
    Check(dagu_cpu_load_step(&wrapState, wrap, DAGU_CPU_LOAD_CORE_COUNT, &sample),
          "a baseline near the 32-bit limit is accepted");
    Check(!sample.valid, "that first wrapped snapshot is still only a baseline");
    for (UINT32 cpu = 0u; cpu < DAGU_CPU_LOAD_CORE_COUNT; cpu++) {
        wrap[cpu] = MakeTicks(0x00000010u, 0x00000000u, 0x00000005u, 0x00000001u);
    }
    Check(dagu_cpu_load_step(&wrapState, wrap, DAGU_CPU_LOAD_CORE_COUNT, &sample),
          "the wrapped sample is accepted");
    for (UINT32 cpu = 0u; cpu < DAGU_CPU_LOAD_CORE_COUNT; cpu++) {
        CheckEq(sample.busy_pct[cpu], 87u, "a 32-bit tick wrap still yields 87% busy");
    }
    CheckEq(sample.max_busy_pct[0], 87u, "wrapped Silver max is 87");
    CheckEq(sample.avg_busy_pct[1], 87u, "wrapped Gold avg is 87");

    /* Four wrapped-looking deltas: total is 2^32. A 32-bit sum would overflow to 0 and report 0%;
     * the 64-bit denominator must yield 50%. */
    DaguCpuLoadState bigState{};
    DaguCpuTicks big[DAGU_CPU_LOAD_CORE_COUNT] = {};
    for (UINT32 cpu = 0u; cpu < DAGU_CPU_LOAD_CORE_COUNT; cpu++) {
        big[cpu] = MakeTicks(0u, 0u, 0u, 0u);
    }
    Check(dagu_cpu_load_step(&bigState, big, DAGU_CPU_LOAD_CORE_COUNT, &sample),
          "the zero baseline for the large-window case is accepted");
    for (UINT32 cpu = 0u; cpu < DAGU_CPU_LOAD_CORE_COUNT; cpu++) {
        big[cpu] = MakeTicks(0x80000000u, 0u, 0x80000000u, 0u);
    }
    Check(dagu_cpu_load_step(&bigState, big, DAGU_CPU_LOAD_CORE_COUNT, &sample),
          "a window totalling 2^32 ticks is accepted");
    for (UINT32 cpu = 0u; cpu < DAGU_CPU_LOAD_CORE_COUNT; cpu++) {
        CheckEq(sample.busy_pct[cpu], 50u, "a 2^32-tick window is 50% busy, not a 32-bit overflow");
    }

    /* Partial snapshot: only the four Silver cores are valid; the other domains stay zero. */
    DaguCpuLoadState partState{};
    DaguCpuTicks part[DAGU_CPU_LOAD_CORE_COUNT] = {};
    for (UINT32 cpu = 0u; cpu < DAGU_CPU_LOAD_CORE_COUNT; cpu++) {
        part[cpu] = MakeTicks(10u, 0u, 10u, 0u);
    }
    Check(dagu_cpu_load_step(&partState, part, 4u, &sample),
          "a four-core baseline is accepted");
    Check(!sample.valid, "the four-core baseline is still invalid");
    for (UINT32 cpu = 0u; cpu < 4u; cpu++) {
        part[cpu].user += 50u;
        part[cpu].idle += 50u;
    }
    Check(dagu_cpu_load_step(&partState, part, 4u, &sample),
          "a four-core sample is accepted");
    Check(sample.valid, "the four-core sample is valid");
    CheckEq(sample.busy_pct[0], 50u, "Silver core 0 is 50%");
    CheckEq(sample.busy_pct[4], 0u, "a core outside coreCount reports 0%");
    CheckEq(sample.max_busy_pct[0], 50u, "Silver aggregate covers the supplied cores");
    CheckEq(sample.max_busy_pct[1], 0u, "Gold aggregate is empty and reports 0");
    CheckEq(sample.avg_busy_pct[2], 0u, "Prime aggregate is empty and reports 0");
}


/* ---------------------------------------------------------------------------------------------
 * HWMonitor publication (package/Performance/epss/DaguEpss.h).
 *
 * The driver exposes no getter: consumers read `cpu.<N>.freq_mhz` (BASIC), `cpu.<N>.domain`
 * (DETAIL) and `cpu.<N>.busy_pct` (DETAIL) from HWMonitor, so what has to hold is (a) the
 * twenty-four paths/units/levels those consumers were promised, (b) one publish reaching exactly
 * the cores of one cluster, (c) a switched frequency replacing the old value in the same slot,
 * (d) the DETAIL mask behaving the way the registry documents, and (e) a baseline load sample
 * publishing no busy_pct. This suite links the real HwMonRegistry and drives the exact header the
 * kernel compiles; what it cannot prove from here is only that DaguEpss.cpp's MMIO half calls
 * publishCluster() -- that call site has no IOKit-free form and stays a device-time check. */
static VOID MonitorSlots()
{
    DaguEpssMonHandles handles{};
    Check(daguEpssMonRegister(&handles), "the driver registers all twenty-four monitor slots");
    CheckEq((UINT32)hw_mon_node_count(), 24u,
            "the registry holds exactly 8 freq + 8 domain + 8 busy_pct nodes");

    CHAR8 dir[2048];
    const UINTN dirLen = hw_mon_list("cpu.", dir, sizeof(dir));
    Check(dirLen != 0u, "the monitor lists the cpu slots");
    Check(std::strstr(dir, "cpu.0.freq_mhz\tcpu\tMHz\tu64\tr\t1\t1\n") != nullptr,
          "cpu.0.freq_mhz is group cpu, unit MHz, u64, read-only, BASIC and enabled");
    Check(std::strstr(dir, "cpu.7.freq_mhz\tcpu\tMHz\tu64\tr\t1\t1\n") != nullptr,
          "cpu.7.freq_mhz carries the same contract as cpu.0");
    Check(std::strstr(dir, "cpu.0.domain\tcpu\t\tu64\tr\t2\t0\n") != nullptr,
          "cpu.0.domain is group cpu, empty unit, u64, DETAIL and masked off by default");
    Check(std::strstr(dir, "cpu.7.domain\tcpu\t\tu64\tr\t2\t0\n") != nullptr,
          "cpu.7.domain carries the same contract as cpu.0");
    Check(std::strstr(dir, "cpu.0.busy_pct\tcpu\t%\tu64\tr\t2\t0\n") != nullptr,
          "cpu.0.busy_pct is group cpu, unit %, u64, DETAIL and masked off by default");
    Check(std::strstr(dir, "cpu.7.busy_pct\tcpu\t%\tu64\tr\t2\t0\n") != nullptr,
          "cpu.7.busy_pct carries the same contract as cpu.0");

    /* Nothing has been published yet: the slot has never held a value and a reader must be told so,
     * rather than being handed a zero that looks like an idle cluster. */
    UINT64 value = 0xFFFFFFFFu;
    CheckEq((UINT32)hw_mon_read_u64_fresh("cpu.0.freq_mhz", 0u, &value, nullptr),
            (UINT32)HW_MON_ESTALE, "an unpublished frequency reads ESTALE, not a made-up zero");
    Check(!hw_mon_read_u64_force("cpu.0.freq_mhz", &value),
          "the force read agrees there is no valid value yet");

    /* One cluster's publish must fan out to that cluster and to no other core. */
    CheckEq(daguEpssMonPublishRate(&handles, 0u, 4u, 1805u), 4u,
            "one publish reaches exactly the four Silver cores");
    for (UINT32 core = 0u; core < 4u; core++) {
        CHAR8 path[24];
        Check(daguEpssMonPath(path, sizeof(path), core, "freq_mhz"), "the path builder fits cpu.0..3");
        value = 0u;
        Check(hw_mon_read_u64_force(path, &value), "a published core reads back");
        CheckEq((UINT32)value, 1805u, "and carries the cluster's MHz");
    }
    value = 0u;
    CheckEq((UINT32)hw_mon_read_u64_fresh("cpu.4.freq_mhz", 0u, &value, nullptr),
            (UINT32)HW_MON_ESTALE, "a core in another cluster is untouched");

    /* DETAIL nodes are gated by the group mask: publishing while it is closed stores nothing. */
    Check(!hw_mon_enabled("cpu", HW_MON_LVL_DETAIL), "cpu DETAIL is off by default");
    CheckEq(daguEpssMonPublishDomain(&handles, 0u, 4u, 0u), 0u,
            "a masked DETAIL publish is refused, not silently stored");
    DaguCpuLoadSample load{};
    DaguCpuLoadSample baseline{};
    load.valid = true;
    for (UINT32 core = 0u; core < DAGU_EPSS_CPU_COUNT; core++) {
        load.busy_pct[core] = core * 10u;
    }
    CheckEq(daguEpssMonPublishBusy(&handles, &load), 0u,
            "a masked DETAIL busy_pct publish is refused, not silently stored");
    Check(hw_mon_set_mask("cpu", HW_MON_LVL_ALL), "the cpu group mask can be raised to all levels");
    Check(hw_mon_enabled("cpu", HW_MON_LVL_DETAIL), "DETAIL is enabled for cpu afterwards");
    CheckEq(daguEpssMonPublishDomain(&handles, 0u, 4u, 0u), 4u,
            "the Silver domain publishes once DETAIL is on");
    CheckEq(daguEpssMonPublishDomain(&handles, 4u, 3u, 1u), 3u,
            "one domain publish reaches the three Gold cores");
    value = 0u;
    Check(hw_mon_read_u64_force("cpu.5.domain", &value), "a published domain reads back");
    CheckEq((UINT32)value, 1u, "cpu.5.domain is cluster 1");
    value = 0u;
    CheckEq((UINT32)hw_mon_read_u64_fresh("cpu.7.domain", 0u, &value, nullptr),
            (UINT32)HW_MON_ESTALE, "a core whose domain was never published is still ESTALE");

    /* busy_pct publishes all eight cores and a baseline sample publishes none. */
    CheckEq(daguEpssMonPublishBusy(&handles, &load), 8u,
            "all eight busy_pct slots publish once DETAIL is on");
    value = 0u;
    Check(hw_mon_read_u64_force("cpu.3.busy_pct", &value), "a published busy_pct reads back");
    CheckEq((UINT32)value, 30u, "cpu.3.busy_pct carries core 3's percentage");
    CheckEq(daguEpssMonPublishBusy(&handles, &baseline), 0u,
            "a baseline sample (valid=false) publishes no busy_pct at all");

    /* Switching a cluster overwrites the same slots: this is what "visible immediately" means. */
    CheckEq(daguEpssMonPublishRate(&handles, 0u, 4u, 710u), 4u,
            "a frequency switch republishes the cluster");
    value = 0u;
    Check(hw_mon_read_u64_force("cpu.0.freq_mhz", &value), "the switched slot reads");
    CheckEq((UINT32)value, 710u, "and carries the row just written, not the boot row");

    /* The value snapshot has to keep the units: HUD/console print them verbatim. */
    CHAR8 snapshot[2048];
    (VOID)hw_mon_read("cpu.0.", snapshot, sizeof(snapshot));
    Check(std::strstr(snapshot, "cpu.0.freq_mhz\tcpu\tMHz\t710\n") != nullptr,
          "the value snapshot prints cpu.0.freq_mhz in MHz");
    Check(std::strstr(snapshot, "cpu.0.domain\tcpu\t\t0\n") != nullptr,
          "and cpu.0.domain with an empty unit as cluster 0");

    /* The boot path may reach publication before registration: an all-invalid handle set has to be
     * a no-op rather than a publish to slot 0. */
    DaguEpssMonHandles none{};
    CheckEq(daguEpssMonPublishRate(&none, 0u, DAGU_EPSS_CPU_COUNT, 1500u), 0u,
            "an unregistered handle set publishes nothing");
    CheckEq(daguEpssMonPublishDomain(&none, 0u, DAGU_EPSS_CPU_COUNT, 2u), 0u,
            "and neither does its domain half");
    CheckEq(daguEpssMonPublishBusy(&none, &load), 0u,
            "and neither does its busy_pct half");
    CheckEq(daguEpssMonPublishRate(&handles, 6u, 99u, 900u), 2u,
            "a range past cpu.7 clamps to the two remaining cores");

    /* Registration is keyed on path: re-registering must not grow the table, and it invalidates the
     * previous generation's handles exactly like the registry promises. */
    DaguEpssMonHandles again{};
    Check(daguEpssMonRegister(&again), "re-registering the same twenty-four paths succeeds");
    CheckEq((UINT32)hw_mon_node_count(), 24u, "and adds no node");
    Check(!hw_mon_publish_u64(handles.freq[0], 123u),
          "the pre-re-registration handle no longer publishes");
    CheckEq(daguEpssMonPublishRate(&again, 0u, 4u, 1517u), 4u,
            "the new generation's handles publish the same slot");
    value = 0u;
    Check(hw_mon_read_u64_force("cpu.0.freq_mhz", &value), "the republished node reads");
    CheckEq((UINT32)value, 1517u, "with the value the new handle published");
    CheckEq(daguEpssMonPublishBusy(&again, &load), 8u,
            "the new generation's busy_pct handles publish too");
}

int main()
{
    HardwareFacts();
    DecodeFields();
    RealSilverLut();
    RealGoldLut();
    RealPrimeLut();
    RawObservation();
    CoreCountFallback();
    Sm8250DeviceShape();
    BoundaryCaps();
    ModePresets();
    RejectsInvalidTables();
    TableEndMarkers();
    VoteAndRestore();
    FullState();
    CpuLoadDifferential();
    MonitorSlots();

    if (gFailures != 0u) {
        std::printf("epss core host tests: %u checks, %u failure(s)\n", (unsigned)gChecks,
                    (unsigned)gFailures);
        return 1;
    }
    std::printf("epss core host tests: %u checks, ok\n", (unsigned)gChecks);
    return 0;
}

// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host tests for the two new decision halves: DaguWifiStack.h (the ath11k runtime's contract),
// DaguWifiDma.h (the heap ath11k allocates from) and DaguWifiNet.h (en0's Apple80211 surface).
//
// These are pure headers: no IOKit, no allocation, no registers. What they decide is exactly what a
// mistake would be expensive on the device:
//
//   * the gate -- which Phase A/Phase B records may be handed to ath11k, and which must be refused
//     before a single register is touched (a pass-through bank would give the library a device
//     address equal to the physical one, which is the `v72` failure);
//   * the C-1/C-2 conflict -- the one sequence rule that is silent when broken;
//   * the DMA heap -- two different contiguities (the device's linear window and the CPU's per-segment
//     pointers), alignment, coalescing, and the IOVA -> physical translation `dc civac` needs;
//   * the Apple80211 byte layout -- the 40-byte request, the 12-byte capability bitmap with bits 22
//     and 46, the named-scan body, the channel table, the 0x8e8-byte scan record, the association
//     body sizes and the property table Settings matches on.
//
// Everything here is byte-exact on purpose: these are the numbers a framework on the other side of the
// boundary believes, and none of them can be caught by reading the kernel half.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "DaguWifiDma.h"
#include "DaguWifiNet.h"
#include "DaguWifiStack.h"

static unsigned gChecks;
static unsigned gFailures;
static const char *gSection = "?";

static void Section(const char *name)
{
    gSection = name;
}

static void Check(bool ok, const char *what)
{
    gChecks++;
    if (!ok) {
        std::printf("FAIL [%s] %s\n", gSection, what);
        gFailures++;
    }
}

static void CheckU32(UINT32 got, UINT32 want, const char *what)
{
    gChecks++;
    if (got != want) {
        std::printf("FAIL [%s] %s: got %u, want %u\n", gSection, what, got, want);
        gFailures++;
    }
}

static void CheckI32(INT32 got, INT32 want, const char *what)
{
    gChecks++;
    if (got != want) {
        std::printf("FAIL [%s] %s: got %d, want %d\n", gSection, what, got, want);
        gFailures++;
    }
}

static void CheckU64(UINT64 got, UINT64 want, const char *what)
{
    gChecks++;
    if (got != want) {
        std::printf("FAIL [%s] %s: got 0x%llx, want 0x%llx\n", gSection, what,
                    (unsigned long long)got, (unsigned long long)want);
        gFailures++;
    }
}

static void CheckStr(const char *got, const char *want, const char *what)
{
    gChecks++;
    if (std::strcmp(got, want) != 0) {
        std::printf("FAIL [%s] %s: got \"%s\", want \"%s\"\n", gSection, what, got, want);
        gFailures++;
    }
}

static void CheckHas(const char *haystack, const char *needle, const char *what)
{
    gChecks++;
    if (std::strstr(haystack, needle) == nullptr) {
        std::printf("FAIL [%s] %s: \"%s\" does not contain \"%s\"\n", gSection, what, haystack, needle);
        gFailures++;
    }
}

// ---------------------------------------------------------------------------------------------
// Fixtures: a Phase A record and a Phase B record that are exactly what a successful bring-up
// leaves, so a test can break one field at a time.

static DaguWifiPhaseAResult GoodPhaseA()
{
    DaguWifiPhaseAResult a;
    daguWifiPhaseAResultReset(&a);
    a.stage = DAGU_WIFI_STAGE_DONE;
    a.error = DAGU_WIFI_ERR_NONE;
    a.enabled = true;
    a.attempted = true;
    a.phyReady = true;
    a.linkUp = true;
    a.epFound = true;
    a.epId = 0x110117CBu;
    return a;
}

static DaguWifiPhaseBResult GoodPhaseB(UINT32 segs, UINT32 segBytes)
{
    DaguWifiPhaseBResult b;
    daguWifiPhaseBResultReset(&b);
    b.stage = DAGU_WIFI_B_STAGE_DONE;
    b.error = DAGU_WIFI_B_ERR_NONE;
    b.attempted = true;
    b.gateOk = true;
    b.mode = DAGU_WIFI_PHASEB_MODE_IDENTITY;
    b.dmaBase = DAGU_WIFI_IOVA_BASE;
    b.arenaSegs = segs;
    b.arenaPageBytes = segBytes;
    b.arenaBytes = segs * segBytes;
    for (UINT32 i = 0u; i < segs; i++) {
        b.arenaPa[i] = 0x156B00000ULL + (UINT64)i * segBytes;
    }
    b.msiMode = DAGU_WIFI_MSI_MODE_ARMED;
    b.msiSinkDma = DAGU_WIFI_IOVA_BASE + b.arenaBytes - DAGU_WIFI_MSI_SINK_BYTES;
    b.msiSinkPa = b.arenaPa[segs - 1u] + segBytes - DAGU_WIFI_MSI_SINK_BYTES;
    return b;
}

// ---------------------------------------------------------------------------------------------
// 1. The stack's gate and its sequence rule.

static void TestStackGate()
{
    Section("stack gate");
    const DaguWifiPhaseAResult a = GoodPhaseA();
    // The v2 arena Phase B actually produces on this board: 128 x 512 KiB.
    const DaguWifiPhaseBResult b = GoodPhaseB(128u, DAGU_WIFI_ARENA_SEG_BYTES);

    CheckI32(daguWifiStackGateError(&a, &b), DAGU_WIFI_STACK_ERR_NONE, "A+B v2 pass");
    CheckI32(daguWifiStackGateError(nullptr, &b), DAGU_WIFI_STACK_ERR_ARG, "null Phase A");
    CheckI32(daguWifiStackGateError(&a, nullptr), DAGU_WIFI_STACK_ERR_ARG, "null Phase B");

    DaguWifiPhaseAResult bad = a;
    bad.stage = DAGU_WIFI_STAGE_LINK;
    CheckI32(daguWifiStackGateError(&bad, &b), DAGU_WIFI_STACK_ERR_GATE, "A not at DONE");
    bad = a;
    bad.linkUp = false;
    CheckI32(daguWifiStackGateError(&bad, &b), DAGU_WIFI_STACK_ERR_GATE, "link down");
    bad = a;
    bad.epFound = false;
    CheckI32(daguWifiStackGateError(&bad, &b), DAGU_WIFI_STACK_ERR_GATE, "endpoint missing");
    bad = a;
    bad.error = DAGU_WIFI_ERR_LINK;
    CheckI32(daguWifiStackGateError(&bad, &b), DAGU_WIFI_STACK_ERR_GATE, "A reported an error");

    DaguWifiPhaseBResult bb = b;
    bb.mode = DAGU_WIFI_PHASEB_MODE_PASSTHROUGH;
    CheckI32(daguWifiStackGateError(&a, &bb), DAGU_WIFI_STACK_ERR_GATE,
             "a pass-through bank is refused (no IOVA translation)");
    bb = b;
    bb.dmaBase = 0u;
    CheckI32(daguWifiStackGateError(&a, &bb), DAGU_WIFI_STACK_ERR_GATE, "no device window");
    bb = b;
    bb.stage = DAGU_WIFI_B_STAGE_MHI;
    CheckI32(daguWifiStackGateError(&a, &bb), DAGU_WIFI_STACK_ERR_GATE, "B not at DONE");
    bb = b;
    bb.error = DAGU_WIFI_B_ERR_MSI;
    CheckI32(daguWifiStackGateError(&a, &bb), DAGU_WIFI_STACK_ERR_GATE, "B reported an error");

    // The arena rule is separate from the gate rule: an 8 MiB (v1) arena is a *successful* Phase B and
    // still cannot host ath11k, so it has its own error code.
    const DaguWifiPhaseBResult small = GoodPhaseB(1u, DAGU_WIFI_ARENA_V1_BYTES);
    CheckI32(daguWifiStackGateError(&a, &small), DAGU_WIFI_STACK_ERR_ARENA, "8 MiB arena refused");
    Check(!daguWifiStackDmaFits(DAGU_WIFI_ARENA_V1_BYTES), "8 MiB does not fit the budget");
    Check(daguWifiStackDmaFits(DAGU_WIFI_ARENA_V2_MIN_BYTES), "32 MiB (the v2 floor) fits");
    Check(daguWifiStackDmaFits(DAGU_WIFI_ARENA_V2_BYTES), "64 MiB fits");
    const DaguWifiPhaseBResult floor32 = GoodPhaseB(64u, DAGU_WIFI_ARENA_SEG_BYTES);
    CheckI32(daguWifiStackGateError(&a, &floor32), DAGU_WIFI_STACK_ERR_NONE, "32 MiB arena passes");
}

static void TestStackSequence()
{
    Section("stack sequence");
    Check(!daguWifiStackC1Conflict(false, false), "a clean boot has no conflict");
    Check(daguWifiStackC1Conflict(true, false), "C-1 done is a conflict");
    Check(daguWifiStackC1Conflict(false, true), "C-2 done is a conflict");
    Check(daguWifiStackC1Conflict(true, true), "both done is a conflict");
}

static void TestStackCommands()
{
    Section("stack commands");
    CheckI32(daguWifiStackCommandArg("wifi.stack"), DAGU_WIFI_STACK_CMD_ARG_REPORT, "bare reports");
    CheckI32(daguWifiStackCommandArg("wifi.stack   "), DAGU_WIFI_STACK_CMD_ARG_REPORT, "trailing blanks");
    CheckI32(daguWifiStackCommandArg("wifi.stack start"), DAGU_WIFI_STACK_CMD_ARG_START, "start");
    CheckI32(daguWifiStackCommandArg("  wifi.stack\tstart\r\n"), DAGU_WIFI_STACK_CMD_ARG_START,
            "start with a console's CRLF");
    CheckI32(daguWifiStackCommandArg("wifi.stack stop"), DAGU_WIFI_STACK_CMD_ARG_STOP, "stop");
    CheckI32(daguWifiStackCommandArg("wifi.stack startx"), DAGU_WIFI_STACK_CMD_ARG_BAD,
            "startx is not start");
    CheckI32(daguWifiStackCommandArg("wifi.stack STOP"), DAGU_WIFI_STACK_CMD_ARG_BAD, "verbs are lower case");
    CheckI32(daguWifiStackCommandArg("wifi.stack now"), DAGU_WIFI_STACK_CMD_ARG_BAD, "unknown verb");

    Check(!daguWifiStackScanHasArgument("wifi.scan"), "bare wifi.scan");
    Check(!daguWifiStackScanHasArgument("wifi.scan\r\n"), "wifi.scan with CRLF");
    Check(daguWifiStackScanHasArgument("wifi.scan ssid"), "an argument is refused by the caller");
    {
        // A short line: SkipSpaces must stop at the NUL, not run off the end of the buffer.
        char shortLine[6] = {' ', ' ', 'w', 'i', 'f', 'i'};
        Check(daguWifiStackSkipSpaces(shortLine)[0] == 'w', "SkipSpaces stops at the first non-blank");
        char onlySpaces[3] = {' ', ' ', '\0'};
        Check(daguWifiStackSkipSpaces(onlySpaces)[0] == '\0', "SkipSpaces of a blank line is the NUL");
    }

    Section("stack boot args");
    DaguWifiStackBootArgs args = daguWifiStackBootArgsFrom(1u, 0u, 0u);
    Check(args.autoStart && !args.pollOnly && !args.verbose, "auto=1 only");
    args = daguWifiStackBootArgsFrom(0u, 1u, 1u);
    Check(!args.autoStart && args.pollOnly && args.verbose, "poll+log");
    args = daguWifiStackBootArgsFrom(2u, 5u, 0xFFFFFFFFu);
    Check(!args.autoStart && !args.pollOnly && !args.verbose, "only exactly 1 is on");
}

static void TestStackNames()
{
    Section("stack names");
    CheckStr(daguWifiStackStageName(DAGU_WIFI_STACK_STAGE_OFF), "off", "stage off");
    CheckStr(daguWifiStackStageName(DAGU_WIFI_STACK_STAGE_CHIP), "chip", "stage chip");
    CheckStr(daguWifiStackStageName(DAGU_WIFI_STACK_STAGE_NET), "net", "stage net");
    CheckStr(daguWifiStackStageName(99u), "?", "unknown stage");
    CheckStr(daguWifiStackErrorName(DAGU_WIFI_STACK_ERR_NONE), "none", "err none");
    CheckStr(daguWifiStackErrorName(DAGU_WIFI_STACK_ERR_C1_DONE), "c1-done", "err c1-done");
    CheckStr(daguWifiStackErrorName(DAGU_WIFI_STACK_ERR_ABI), "no-abi", "err no-abi");
    CheckStr(daguWifiStackErrorName(DAGU_WIFI_STACK_ERR_ARENA), "arena", "err arena");
    CheckStr(daguWifiStackErrorName(-999), "?", "unknown error");

    DaguWifiStackRecord rec;
    daguWifiStackRecordReset(&rec);
    CheckU32(rec.stage, DAGU_WIFI_STACK_STAGE_OFF, "reset stage");
    CheckI32(rec.error, DAGU_WIFI_STACK_ERR_NONE, "reset error");
    rec.stage = DAGU_WIFI_STACK_STAGE_CHIP;
    rec.abiLinked = 1u;
    rec.nwStage = 3u;
    rec.arenaBytes = 64u * 1024u * 1024u;
    rec.dmaBase = DAGU_WIFI_IOVA_BASE;
    rec.barBase = 0x61000000u;
    rec.mac[0] = 0x02u;
    rec.mac[5] = 0xFFu;
    rec.dmaUsed = 2048u;
    CHAR8 line[DAGU_WIFI_STACK_LINE_MAX];
    daguWifiFormatStack(&rec, line, sizeof(line));
    CheckHas(line, "[wifi.stack] stage=chip", "stack line stage");
    CheckHas(line, "err=none", "stack line error");
    CheckHas(line, "abi=1", "stack line abi");
    CheckHas(line, "iova=0xa0000000", "stack line iova");
    CheckHas(line, "bar=0x61000000", "stack line bar");
    CheckHas(line, "mac=02:00:00:00:00:ff", "stack line mac");
    CheckHas(line, "arena=65536K", "stack line arena in KiB");
    // `cmd=` is the endpoint's command register as the runtime left it: MEM_SPACE|BUS_MASTER is the
    // gate Phase B shut and Phase C-1 used to open, so it belongs on the one line an operator reads.
    CheckHas(line, "cmd=0x00", "stack line command register");
    rec.epCommand = 0x6u;
    daguWifiFormatStack(&rec, line, sizeof(line));
    CheckHas(line, "cmd=0x06", "stack line shows the DMA gate open");

    daguWifiFormatStartFailure(DAGU_WIFI_STACK_ERR_NONE, line, sizeof(line));
    CheckHas(line, "start ok", "start-ok line");
    daguWifiFormatStartFailure(DAGU_WIFI_STACK_ERR_C1_DONE, line, sizeof(line));
    CheckHas(line, "c1-done", "start failure names the error");
    CheckHas(line, "reboot", "c1-done tells the operator what to do");
    daguWifiFormatStartFailure(DAGU_WIFI_STACK_ERR_ABI, line, sizeof(line));
    CheckHas(line, "not linked", "no-abi says the archive is missing");
}

// ---------------------------------------------------------------------------------------------
// 2. The DMA heap: two contiguities, alignment, coalescing and the IOVA -> PA translation.

static DaguWifiDmaHeap MakeHeap(UINT32 segs, UINT32 segBytes, UINT32 usable)
{
    DaguWifiDmaHeap heap;
    daguWifiDmaReset(&heap);
    (void)daguWifiDmaInit(&heap, DAGU_WIFI_IOVA_BASE, usable, segBytes, segs);
    for (UINT32 i = 0u; i < segs; i++) {
        // A distinct, page-aligned physical base per segment: nothing here may assume adjacency.
        daguWifiDmaSetSegments(&heap, i, 0x156B00000ULL + (UINT64)i * segBytes,
                               (volatile UINT32 *)(UINTN)(0xFFFF00000000ULL + (UINT64)i * segBytes));
    }
    return heap;
}

static void TestDmaInit()
{
    Section("dma init");
    DaguWifiDmaHeap heap;
    daguWifiDmaReset(&heap);
    Check(!daguWifiDmaInit(&heap, 0u, 1024u, 512u, 2u), "zero window base is refused");
    Check(!daguWifiDmaInit(&heap, DAGU_WIFI_IOVA_BASE, 1024u, 0u, 2u), "zero segment size");
    Check(!daguWifiDmaInit(&heap, DAGU_WIFI_IOVA_BASE, 1024u, 512u, 0u), "zero segments");
    Check(!daguWifiDmaInit(&heap, DAGU_WIFI_IOVA_BASE, 2048u, 512u, 2u), "more bytes than the map");
    Check(!daguWifiDmaInit(&heap, DAGU_WIFI_IOVA_BASE, 1024u, 512u, DAGU_WIFI_ARENA_SEG_COUNT + 1u),
          "more segments than the cap");
    Check(daguWifiDmaInit(&heap, DAGU_WIFI_IOVA_BASE, 1024u, 512u, 2u), "2 x 512 B accepted");
    CheckU32(heap.count, 1u, "one free block to start");
    CheckU32(heap.used, 0u, "nothing used");
    CheckU32(heap.arenaBytes, 1024u, "usable bytes recorded");
}

static void TestDmaAlloc()
{
    Section("dma alloc");
    DaguWifiDmaHeap heap = MakeHeap(4u, 0x1000u, 4u * 0x1000u);
    const UINT32 a = daguWifiDmaAlloc(&heap, 256u, 0u);
    CheckU32(a, 0u, "first allocation at offset 0");
    CheckU32(heap.used, 256u, "used tracks the request");
    CheckU32(heap.peak, 256u, "peak tracks it too");
    CheckU64(daguWifiDmaIova(&heap, a), DAGU_WIFI_IOVA_BASE, "iova of offset 0");
    Check(daguWifiDmaVa(&heap, a) != nullptr, "cpu pointer of offset 0");
    CheckU64(daguWifiDmaPa(&heap, a), 0x156B00000ULL, "physical address of offset 0");

    const UINT32 b = daguWifiDmaAlloc(&heap, 1024u, 1024u);
    CheckU32(b, 1024u, "page-aligned request lands on the next page");
    CheckU64(daguWifiDmaIova(&heap, b) % 1024u, 0u, "its iova is aligned");
    CheckU64(daguWifiDmaPa(&heap, b) % 1024u, 0u, "its physical address is aligned");
    CheckU32(heap.used, 1280u, "used after two allocations");

    const UINT32 c = daguWifiDmaAlloc(&heap, 0x2000u, 0u);
    Check(c != DAGU_WIFI_DMA_OFF_NONE, "an 8 KiB request fits the 16 KiB heap");
    CheckU32(daguWifiDmaSpanOf(&heap, c, 0x2000u), 2u, "it spans two segments");
    CheckU32(heap.spanning, 1u, "the spanning count sees it");
    // The device sees one linear window, so an 8 KiB-aligned IOVA is available even though the two
    // 4 KiB pieces are not physically adjacent.
    CheckU64(daguWifiDmaIova(&heap, c) % 0x2000u, 0u, "its iova is aligned to its own size");

    const UINT32 before = heap.failures;
    CheckU32(daguWifiDmaAlloc(&heap, 0x10000u, 0u), DAGU_WIFI_DMA_OFF_NONE, "an oversized request fails");
    CheckU32(heap.failures, before + 1u, "and is counted");

    Section("dma free");
    Check(daguWifiDmaFree(&heap, a), "free the first block");
    Check(daguWifiDmaFree(&heap, b), "free the second");
    Check(daguWifiDmaFree(&heap, c), "free the spanning one");
    CheckU32(heap.used, 0u, "used back to zero");
    CheckU32(heap.count, 1u, "blocks coalesced into one");
    CheckU32(heap.block[0].bytes, 4u * 0x1000u, "the whole heap is free again");
    Check(!daguWifiDmaFree(&heap, 0xDEADu), "freeing an unknown offset is refused");
    Check(!daguWifiDmaFree(&heap, a), "a double free is refused");

    Section("dma overflow");
    // A heap of exactly one page, then two half-page requests: the second must use the tail.
    DaguWifiDmaHeap tight = MakeHeap(1u, 0x1000u, 0x1000u);
    CheckU32(daguWifiDmaAlloc(&tight, 0x800u, 0u), 0u, "first half");
    CheckU32(daguWifiDmaAlloc(&tight, 0x800u, 0u), 0x800u, "second half");
    CheckU32(daguWifiDmaAlloc(&tight, 1u, 0u), DAGU_WIFI_DMA_OFF_NONE, "a full heap refuses");
    CheckU32(tight.peak, 0x1000u, "peak equals the heap");
}

static void TestDmaSegments()
{
    Section("dma segments");
    DaguWifiDmaHeap heap = MakeHeap(4u, 0x1000u, 4u * 0x1000u);
    CheckU32(daguWifiDmaSegOf(&heap, 0u), 0u, "offset 0 in segment 0");
    CheckU32(daguWifiDmaSegOf(&heap, 0x0FFFu), 0u, "last byte of segment 0");
    CheckU32(daguWifiDmaSegOf(&heap, 0x1000u), 1u, "offset 0x1000 in segment 1");
    CheckU32(daguWifiDmaSegOf(&heap, 0x3000u), 3u, "offset 0x3000 in segment 3");
    CheckU32(daguWifiDmaSegOf(&heap, 0x9999u), 3u, "an out-of-range offset clamps");

    // The IOVA is linear across the whole window; the physical addresses are not.
    CheckU64(daguWifiDmaIova(&heap, 0x1000u), DAGU_WIFI_IOVA_BASE + 0x1000u, "iova is linear");
    CheckU64(daguWifiDmaPa(&heap, 0x1000u), 0x156B01000ULL, "pa of segment 1");
    CheckU64(daguWifiDmaPa(&heap, 0x1FFFu), 0x156B01FFFu, "pa inside segment 1");
    CheckU32(daguWifiDmaOffsetOf(&heap, DAGU_WIFI_IOVA_BASE + 0x1234u), 0x1234u, "iova -> offset");
    CheckU32(daguWifiDmaOffsetOf(&heap, DAGU_WIFI_IOVA_BASE - 1u), DAGU_WIFI_DMA_OFF_NONE, "below base");
    CheckU32(daguWifiDmaOffsetOf(&heap, DAGU_WIFI_IOVA_BASE + 0x4000u), DAGU_WIFI_DMA_OFF_NONE,
             "past the map");

    Section("dma alignment");
    CheckU32(daguWifiDmaAlignFor(1u), 64u, "small requests are 64-byte aligned");
    CheckU32(daguWifiDmaAlignFor(4096u), 4096u, "a page request is page aligned");
    CheckU32(daguWifiDmaAlignFor(0x4000u), 0x4000u, "16 KiB is aligned to itself");
    CheckU32(daguWifiDmaAlignFor(0x1000000u), DAGU_WIFI_DMA_ALIGN_MAX, "alignment is capped at 8 MiB");
    CheckU32(daguWifiDmaRoundUp(0u, 64u), 0u, "round up 0");
    CheckU32(daguWifiDmaRoundUp(1u, 64u), 64u, "round up 1 to 64");
    CheckU32(daguWifiDmaRoundUp(64u, 64u), 64u, "an aligned value is unchanged");
    Check(!daguWifiDmaAlignOk(&heap, 1u, 16u, 3u), "a non-power-of-two alignment is refused");
    Check(!daguWifiDmaAlignOk(&heap, 1u, 16u, DAGU_WIFI_DMA_ALIGN_MAX * 2u), "an alignment past the cap");
    Check(daguWifiDmaAlignOk(&heap, 0x1000u, 16u, 4096u), "page alignment inside a segment holds");
    Check(!daguWifiDmaAlignOk(&heap, 0x800u, 16u, 4096u), "an unaligned offset is refused");
    // A large alignment is a promise about the *device-visible* address: the IOVA window is linear,
    // so an 8 KiB-aligned block is available even when its two 4 KiB pieces are not adjacent.
    Check(daguWifiDmaAlignOk(&heap, 0x2000u, 0x2000u, 0x2000u), "an 8 KiB-aligned iova across a span");
}

static void TestDmaSync()
{
    Section("dma sync");
    DaguWifiDmaHeap heap = MakeHeap(4u, 0x1000u, 4u * 0x1000u);
    DaguWifiDmaRange ranges[DAGU_WIFI_DMA_RANGES_MAX];

    // A block inside one segment is one run, and its physical address is the one `dc civac` gets --
    // never the IOVA.
    UINT32 count = daguWifiDmaSyncRanges(&heap, 0x1200u, 0x40u, ranges, DAGU_WIFI_DMA_RANGES_MAX);
    CheckU32(count, 1u, "one run inside a segment");
    CheckU64(ranges[0].pa, 0x156B01000u, "the run is the page the physical address lives in");
    CheckU64(ranges[0].pa % DAGU_WIFI_PT_PAGE_BYTES, 0u, "the run starts on a page boundary");
    // The run starts on the page boundary that contains the block and is long enough to cover it: the
    // cache maintenance sweeps whole lines anyway, and `flushRange()` cleans whole pages from there.
    CheckU32(ranges[0].bytes, 0x240u, "and covers the requested bytes from the page start");

    // A spanning block is one run per segment: the CPU can only clean what is physically contiguous.
    count = daguWifiDmaSyncRanges(&heap, 0x0F00u, 0x300u, ranges, DAGU_WIFI_DMA_RANGES_MAX);
    CheckU32(count, 2u, "two runs for a block that crosses a segment boundary");
    CheckU64(ranges[0].pa, 0x156B00000u, "first run from the segment base");
    CheckU32(ranges[0].bytes, 0x1000u, "first run is exactly the rest of segment 0");
    CheckU64(ranges[1].pa, 0x156B01000u, "second run starts at segment 1");
    CheckU32(ranges[1].bytes, 0x200u, "second run is the remainder");

    CheckU32(daguWifiDmaSyncRanges(&heap, 0x0u, 0u, ranges, DAGU_WIFI_DMA_RANGES_MAX), 0u,
             "an empty range yields nothing");
    CheckU32(daguWifiDmaSyncRanges(&heap, 0x4000u, 16u, ranges, DAGU_WIFI_DMA_RANGES_MAX), 0u,
             "an out-of-map offset yields nothing");
    // A range that runs past the map is clipped, not allowed to walk off the arena.
    count = daguWifiDmaSyncRanges(&heap, 0x3F00u, 0x400u, ranges, DAGU_WIFI_DMA_RANGES_MAX);
    CheckU32(count, 1u, "a clipped tail is one run");
    CheckU32(ranges[0].bytes, 0x1000u, "clipped to the last page");

    Section("dma view");
    DaguWifiDmaView view;
    Check(daguWifiDmaViewOf(&heap, 0x1000u, 0x100u, &view), "a valid view");
    CheckU64(view.iova, DAGU_WIFI_IOVA_BASE + 0x1000u, "view iova");
    CheckU64(view.pa, 0x156B01000ULL, "view pa");
    CheckU32(view.span, 1u, "view span");
    Check(!daguWifiDmaViewOf(&heap, 0x3F80u, 0x200u, &view), "a view past the map is refused");
}

// ---------------------------------------------------------------------------------------------
// 3. The Apple80211 surface.

static void TestAppleReq()
{
    Section("apple80211 req");
    CheckU32((UINT32)sizeof(DaguWifiAppleReq), 40u, "the request is 40 bytes");
    CheckU32((UINT32)offsetof(DaguWifiAppleReq, kernel), 28u, "req_kernel at 28");
    CheckU32((UINT32)offsetof(DaguWifiAppleReq, data), 32u, "req_data at 32");
    CheckU32(DAGU_WIFI_NET_IFNAME_MAX, 16u, "the name field is 16 bytes");

    Section("apple80211 caps");
    UINT8 caps[DAGU_WIFI_CAPS_BYTES];
    daguWifiCapsFill(caps);
    Check(daguWifiCapsHas(caps, DAGU_WIFI_CAP_NAMED_SCAN), "named-scan capability (22) is set");
    Check(daguWifiCapsHas(caps, DAGU_WIFI_CAP_SCAN_DONE_EVENT), "scan-done-event capability (46) is set");
    Check(daguWifiCapsHas(caps, 2u), "AES advertised");
    Check(daguWifiCapsHas(caps, 19u), "short guard interval advertised");
    Check(!daguWifiCapsHas(caps, 0u), "bit 0 is not advertised");
    Check(!daguWifiCapsHas(caps, 95u), "an unused bit stays clear");
    // Bit 22 lives in byte 2 bit 6 and bit 46 in byte 5 bit 6 -- two numbers Settings tests before a
    // scan and which nothing else can repair.
    CheckU32(caps[2] & 0x40u, 0x40u, "bit 22 is byte 2 bit 6");
    CheckU32(caps[5] & 0x40u, 0x40u, "bit 46 is byte 5 bit 6");
}

// Build a named-scan body the way IO80211 does: count at 0x8, 40-byte entries from 0xc, type at 0x200.
static void PutScanBody(std::vector<UINT8> &body, const std::vector<std::string> &names, UINT32 type)
{
    body.assign(DAGU_WIFI_SCAN_MULTIPLE_BYTES, 0u);
    const UINT32 count = (UINT32)names.size();
    std::memcpy(&body[DAGU_WIFI_SCAN_SSID_COUNT], &count, 4u);
    for (UINT32 i = 0u; i < count; i++) {
        UINT8 *entry = &body[DAGU_WIFI_SCAN_SSIDS + i * DAGU_WIFI_SCAN_SSID_ENTRY];
        const UINT32 length = (UINT32)names[i].size();
        std::memcpy(entry + 4u, &length, 4u);
        std::memcpy(entry + 8u, names[i].data(), length);
    }
    std::memcpy(&body[DAGU_WIFI_SCAN_TYPE], &type, 4u);
}

static void TestScanMultiple()
{
    Section("named scan parse");
    std::vector<UINT8> body;
    DaguWifiScanMultiple parsed;

    PutScanBody(body, {"home", "guest"}, DAGU_WIFI_SCAN_TYPE_CACHED);
    CheckI32(daguWifiScanMultipleParse(body.data(), body.size(), &parsed), 0, "two names parse");
    CheckU32(parsed.named, 2u, "two names counted");
    CheckU32(parsed.wildcard, 0u, "no wildcard");
    CheckU32(parsed.scanType, DAGU_WIFI_SCAN_TYPE_CACHED, "the scan type is read");
    CheckU32(parsed.length[0], 4u, "first name length");
    Check(std::memcmp(parsed.ssid[0], "home", 4u) == 0, "first name bytes");
    Check(std::memcmp(parsed.ssid[1], "guest", 5u) == 0, "second name bytes");

    const UINT8 *ssid = nullptr;
    UINT32 ssidLen = 0u;
    daguWifiScanMultipleTarget(&parsed, &ssid, &ssidLen);
    Check(ssid == nullptr && ssidLen == 0u, "two names means 'every network'");

    PutScanBody(body, {"only"}, 0u);
    CheckI32(daguWifiScanMultipleParse(body.data(), body.size(), &parsed), 0, "one name parses");
    daguWifiScanMultipleTarget(&parsed, &ssid, &ssidLen);
    Check(ssid != nullptr && ssidLen == 4u, "one name is probed by name");
    Check(std::memcmp(ssid, "only", 4u) == 0, "the name is the one asked for");

    PutScanBody(body, {"only", ""}, 0u);
    CheckI32(daguWifiScanMultipleParse(body.data(), body.size(), &parsed), 0, "a wildcard parses");
    CheckU32(parsed.wildcard, 1u, "the zero-length entry is the wildcard");
    daguWifiScanMultipleTarget(&parsed, &ssid, &ssidLen);
    Check(ssid == nullptr && ssidLen == 0u, "a wildcard overrides a single name");

    Section("named scan refusals");
    CheckI32(daguWifiScanMultipleParse(nullptr, 0u, &parsed), -1, "null body");
    CheckI32(daguWifiScanMultipleParse(body.data(), DAGU_WIFI_SCAN_TYPE, &parsed), -1, "short body");
    body[DAGU_WIFI_SCAN_SSID_COUNT] = (UINT8)(DAGU_WIFI_SCAN_SSID_MAX + 1u);
    CheckI32(daguWifiScanMultipleParse(body.data(), body.size(), &parsed), -1, "too many entries");
    PutScanBody(body, {"x"}, 0u);
    const UINT32 tooLong = 33u;
    std::memcpy(&body[DAGU_WIFI_SCAN_SSIDS + 4u], &tooLong, 4u);
    CheckI32(daguWifiScanMultipleParse(body.data(), body.size(), &parsed), -1, "a 33-byte name is refused");
}

static void PutChannel(std::vector<UINT8> &body, UINT32 listAt, UINT32 countAt,
                       const std::vector<std::pair<UINT32, UINT32>> &channels)
{
    const UINT32 count = (UINT32)channels.size();
    std::memcpy(&body[countAt], &count, 4u);
    for (UINT32 i = 0u; i < count; i++) {
        UINT8 *entry = &body[listAt + i * DAGU_WIFI_SCAN_CHANNEL_ENTRY];
        const UINT32 version = 1u;
        std::memcpy(entry, &version, 4u);
        std::memcpy(entry + 4u, &channels[i].first, 4u);
        std::memcpy(entry + 8u, &channels[i].second, 4u);
    }
}

static void TestChannels()
{
    Section("channels");
    CheckU32(daguWifiChannelMhz(1u, DAGU_WIFI_CHANNEL_2GHZ), 2412u, "channel 1 is 2412");
    CheckU32(daguWifiChannelMhz(6u, DAGU_WIFI_CHANNEL_2GHZ), 2437u, "channel 6 is 2437");
    CheckU32(daguWifiChannelMhz(13u, DAGU_WIFI_CHANNEL_2GHZ), 2472u, "channel 13 is 2472");
    CheckU32(daguWifiChannelMhz(14u, DAGU_WIFI_CHANNEL_2GHZ), 2484u, "channel 14 is 2484");
    CheckU32(daguWifiChannelMhz(36u, DAGU_WIFI_CHANNEL_5GHZ), 5180u, "channel 36 is 5180");
    CheckU32(daguWifiChannelMhz(0u, DAGU_WIFI_CHANNEL_2GHZ), 0u, "channel 0 is not a frequency");
    CheckU32(daguWifiChannelMhz(200u, DAGU_WIFI_CHANNEL_5GHZ), 0u, "channel 200 is out of range");
    CheckU32(daguWifiChannelMhz(6u, 0u), 0u, "no band flag means no frequency");

    UINT32 channel = 0u;
    UINT32 flags = 0u;
    daguWifiChannelFromMhz(2437u, &channel, &flags);
    CheckU32(channel, 6u, "2437 is channel 6");
    CheckU32(flags & DAGU_WIFI_CHANNEL_2GHZ, DAGU_WIFI_CHANNEL_2GHZ, "and 2.4 GHz");
    daguWifiChannelFromMhz(5180u, &channel, &flags);
    CheckU32(channel, 36u, "5180 is channel 36");
    daguWifiChannelFromMhz(2484u, &channel, &flags);
    CheckU32(channel, 14u, "2484 is channel 14");
    daguWifiChannelFromMhz(2412u, &channel, &flags);
    CheckU32(channel, 1u, "2412 is channel 1");

    Section("scan frequencies");
    std::vector<UINT8> body(DAGU_WIFI_SCAN_MULTIPLE_BYTES, 0u);
    PutChannel(body, DAGU_WIFI_SCAN_MULTIPLE_CHANNELS, DAGU_WIFI_SCAN_MULTIPLE_CHANNEL_COUNT,
               {{1u, DAGU_WIFI_CHANNEL_2GHZ}, {6u, DAGU_WIFI_CHANNEL_2GHZ}, {36u, DAGU_WIFI_CHANNEL_5GHZ}});
    UINT32 mhz[DAGU_WIFI_SCAN_FREQUENCIES];
    UINT32 n = daguWifiScanFrequencies(body.data(), body.size(), DAGU_WIFI_SCAN_MULTIPLE_CHANNEL_COUNT,
                                       DAGU_WIFI_SCAN_MULTIPLE_CHANNELS, mhz);
    CheckU32(n, 3u, "three channels became three frequencies");
    CheckU32(mhz[0], 2412u, "first frequency");
    CheckU32(mhz[1], 2437u, "second frequency");
    CheckU32(mhz[2], 5180u, "third frequency");

    PutChannel(body, DAGU_WIFI_SCAN_MULTIPLE_CHANNELS, DAGU_WIFI_SCAN_MULTIPLE_CHANNEL_COUNT,
               {{6u, DAGU_WIFI_CHANNEL_2GHZ}, {6u, DAGU_WIFI_CHANNEL_2GHZ}});
    n = daguWifiScanFrequencies(body.data(), body.size(), DAGU_WIFI_SCAN_MULTIPLE_CHANNEL_COUNT,
                                DAGU_WIFI_SCAN_MULTIPLE_CHANNELS, mhz);
    CheckU32(n, 1u, "a repeated channel is folded");

    PutChannel(body, DAGU_WIFI_SCAN_MULTIPLE_CHANNELS, DAGU_WIFI_SCAN_MULTIPLE_CHANNEL_COUNT, {});
    n = daguWifiScanFrequencies(body.data(), body.size(), DAGU_WIFI_SCAN_MULTIPLE_CHANNEL_COUNT,
                                DAGU_WIFI_SCAN_MULTIPLE_CHANNELS, mhz);
    CheckU32(n, 0u, "an empty list means every band");

    // More channels than this driver will accept means "every band" rather than a truncated scan:
    // a partial list would silently skip the band the user is on.
    // 33 distinct 5 GHz channels (the 2.4 GHz band only has 14, which would not exceed the cap).
    std::vector<std::pair<UINT32, UINT32>> many;
    for (UINT32 i = 0u; i < DAGU_WIFI_SCAN_FREQUENCIES + 1u; i++) {
        many.emplace_back(i + 1u, DAGU_WIFI_CHANNEL_5GHZ);
    }
    PutChannel(body, DAGU_WIFI_SCAN_MULTIPLE_CHANNELS, DAGU_WIFI_SCAN_MULTIPLE_CHANNEL_COUNT, many);
    n = daguWifiScanFrequencies(body.data(), body.size(), DAGU_WIFI_SCAN_MULTIPLE_CHANNEL_COUNT,
                                DAGU_WIFI_SCAN_MULTIPLE_CHANNELS, mhz);
    CheckU32(n, 0u, "too many distinct frequencies means every band");

    // A list that runs past the bytes copied is refused, not read.
    PutChannel(body, DAGU_WIFI_SCAN_MULTIPLE_CHANNELS, DAGU_WIFI_SCAN_MULTIPLE_CHANNEL_COUNT,
               {{6u, DAGU_WIFI_CHANNEL_2GHZ}});
    n = daguWifiScanFrequencies(body.data(), DAGU_WIFI_SCAN_MULTIPLE_CHANNELS + 4u,
                                DAGU_WIFI_SCAN_MULTIPLE_CHANNEL_COUNT, DAGU_WIFI_SCAN_MULTIPLE_CHANNELS, mhz);
    CheckU32(n, 0u, "a short body yields no list");
}

static void TestScanResult()
{
    Section("scan result record");
    CheckU32((UINT32)sizeof(DaguWifiScanResultRec), DAGU_WIFI_SCAN_RESULT_BYTES, "the record is 0x8e8");
    CheckU32((UINT32)offsetof(DaguWifiScanResultRec, ch), 4u, "the channel is at 0x4");
    CheckU32((UINT32)offsetof(DaguWifiScanResultRec, rssi), DAGU_WIFI_SCAN_RSSI_AT, "the rssi is at 0x16");
    CheckU32((UINT32)offsetof(DaguWifiScanResultRec, bssid), DAGU_WIFI_SCAN_BSSID_AT,
             "the bssid is at 0x1c");
    CheckU32((UINT32)offsetof(DaguWifiScanResultRec, ssidLength), DAGU_WIFI_SCAN_SSIDLEN_AT,
             "the ssid length is at 0x60");
    CheckU32((UINT32)offsetof(DaguWifiScanResultRec, ssid), DAGU_WIFI_SCAN_SSID_AT,
             "the ssid is at 0x61");
    CheckU32((UINT32)offsetof(DaguWifiScanResultRec, elements), 0x8Cu, "the elements are at 0x8c");
    CheckU32((UINT32)offsetof(DaguWifiScanResultRec, timestamp), 0x8D0u, "the timestamp is at 0x8d0");

    Section("scan result room");
    CheckU32((UINT32)daguWifiScanElementsRoom(0u), 0u, "a zero-length request has no room");
    CheckU32((UINT32)daguWifiScanElementsRoom(DAGU_WIFI_SCAN_ELEMENTS_AT), 0u, "the record prefix alone");
    CheckU32((UINT32)daguWifiScanElementsRoom(DAGU_WIFI_SCAN_ELEMENTS_AT + 100u), 100u, "a short request");
    CheckU32((UINT32)daguWifiScanElementsRoom(DAGU_WIFI_SCAN_RESULT_BYTES),
             DAGU_WIFI_SCAN_ELEMENTS_BYTES, "the full record gets the whole block");
    CheckU32((UINT32)daguWifiScanElementsRoom(0xFFFFFFFFu), DAGU_WIFI_SCAN_ELEMENTS_BYTES,
             "a huge request is capped");

    Section("scan result stamp");
    CheckU64(daguWifiScanStamp(5000000000ULL, 0u), 5000000000ULL, "age 0 is now");
    CheckU64(daguWifiScanStamp(5000000000ULL, 1000u), 4000000000ULL, "age 1 s is 1 s ago");
    CheckU64(daguWifiScanStamp(1000u, 5000u), 0u, "an age past the clock clamps to 0");
}

static void TestPolicy()
{
    Section("scan policy");
    Check(!daguWifiHeldStale(0u), "a fresh network is usable");
    Check(!daguWifiHeldStale(DAGU_WIFI_HELD_MS), "the boundary is still usable");
    Check(daguWifiHeldStale(DAGU_WIFI_HELD_MS + 1u), "past it the network leaves the list");

    DaguWifiAir air;
    std::memset(&air, 0, sizeof(air));
    const UINT32 mhz[2] = {2412u, 2437u};
    // No link: a scan always goes on the air.
    Check(daguWifiScanOnAir(&air, DAGU_WIFI_LINK_NONE, 0u, true, mhz, 2u, 1000000u),
          "scanning while unassociated is always allowed");
    // Nothing held: also on the air.
    Check(daguWifiScanOnAir(&air, DAGU_WIFI_LINK_UP, 60000u, false, mhz, 2u, 1000000u),
          "with nothing held a scan is needed");
    // Joining: never off-channel.
    Check(!daguWifiScanOnAir(&air, DAGU_WIFI_LINK_JOINING, 60000u, true, mhz, 2u, 1000000u),
          "a scan during a join stays off the air");
    // Just after the link came up: still settling.
    Check(!daguWifiScanOnAir(&air, DAGU_WIFI_LINK_UP, DAGU_WIFI_LINK_SETTLE_MS - 1u, true, mhz, 2u,
                             1000000u),
          "a scan inside the settle window stays off the air");
    // Settled, these channels have not been visited: on the air.
    Check(daguWifiScanOnAir(&air, DAGU_WIFI_LINK_UP, 60000u, true, mhz, 2u, 1000000u),
          "an unvisited channel goes on the air");
    // Mark them, then ask again immediately.
    daguWifiAirMark(&air, mhz, 2u, 1000000u);
    Check(!daguWifiScanOnAir(&air, DAGU_WIFI_LINK_UP, 60000u, true, mhz, 2u, 1000000u + 1000u),
          "a channel visited a second ago is answered from the list");
    Check(daguWifiScanOnAir(&air, DAGU_WIFI_LINK_UP, 60000u, true, mhz, 2u,
                            1000000u + DAGU_WIFI_RESCAN_MS),
          "after the rescan window it goes out again");
    Check(!daguWifiAirRecent(0u, 1000000u), "a never-visited channel is not recent");
    Check(daguWifiAirRecent(1000u, 1500u), "a recent visit is recent");
    Check(!daguWifiAirRecent(2000u, 1000u), "a visit in the future is not recent");

    // A full-band scan marks the band, and only that.
    DaguWifiAir other;
    std::memset(&other, 0, sizeof(other));
    daguWifiAirMark(&other, nullptr, 0u, 5000000u);
    CheckU64(other.everyMs, 5000000u, "a band scan marks the band");
    Check(!daguWifiScanOnAir(&other, DAGU_WIFI_LINK_UP, 60000u, true, nullptr, 0u, 5000000u + 1u),
          "a band scan is answered from the list inside the window");
}

static void TestAssociation()
{
    Section("association body");
    CheckU32(daguWifiAssocBodyBytes(DAGU_WIFI_ASSOC_BODY_LEGACY), DAGU_WIFI_ASSOC_BODY_LEGACY,
             "the legacy body is accepted");
    CheckU32(daguWifiAssocBodyBytes(DAGU_WIFI_ASSOC_BODY_IOS17), DAGU_WIFI_ASSOC_BODY_IOS17,
             "the iOS 17 body is accepted");
    CheckU32(daguWifiAssocBodyBytes(DAGU_WIFI_ASSOC_BODY_CURRENT), DAGU_WIFI_ASSOC_BODY_CURRENT,
             "the current body is accepted");
    CheckU32(daguWifiAssocBodyBytes(0x1234u), 0u, "any other length is refused");
    CheckU32((UINT32)sizeof(DaguWifiAssocParams), DAGU_WIFI_ASSOC_PARAMS_SIZE,
             "the parameters are 0x7c bytes");

    Section("association key");
    CheckI32(daguWifiAssocKeyCheck(0u, 0u), 0, "an open network is fine");
    CheckI32(daguWifiAssocKeyCheck(DAGU_WIFI_CIPHER_PSK, 32u), 0, "a 32-byte PSK is fine");
    CheckI32(daguWifiAssocKeyCheck(DAGU_WIFI_CIPHER_PSK, 31u), -1, "a short PSK is refused");
    CheckI32(daguWifiAssocKeyCheck(DAGU_WIFI_CIPHER_PASSPHRASE, 8u), 0, "an 8-character passphrase");
    CheckI32(daguWifiAssocKeyCheck(DAGU_WIFI_CIPHER_PASSPHRASE, 63u), 0, "a 63-character passphrase");
    CheckI32(daguWifiAssocKeyCheck(DAGU_WIFI_CIPHER_PASSPHRASE, 64u), -1, "a 64-character passphrase is not WPA2");
    CheckI32(daguWifiAssocKeyCheck(DAGU_WIFI_CIPHER_PASSPHRASE, 7u), -1, "a 7-character passphrase is refused");

    Section("association state");
    CheckU32(daguWifiStateCode(0u, 0u), 0u, "power off reports idle");
    CheckU32(daguWifiStateCode(6u, 1u), 4u, "up reports 4");
    CheckU32(daguWifiStateCode(2u, 1u), 1u, "scanning reports 1");
    CheckU32(daguWifiStateCode(3u, 1u), 2u, "auth reports 2");
    CheckU32(daguWifiStateCode(4u, 1u), 3u, "assoc reports 3");
    CheckU32(daguWifiStateCode(5u, 1u), 3u, "keys report 3");
    CheckU32(daguWifiStateCode(1u, 1u), 0u, "idle reports 0");
    CheckU32(daguWifiStateCode(99u, 1u), 0u, "an unknown state reports idle");
}

static void TestRegistryTable()
{
    Section("registry properties");
    UINT32 count = 0u;
    const DaguWifiProp *controller = daguWifiControllerProps(&count);
    CheckU32(count, DAGU_WIFI_CONTROLLER_PROPS, "the controller has its two properties");
    CheckStr(controller[0].key, "IOMACAddress", "the controller publishes its MAC");
    CheckU32(controller[0].kind, DAGU_WIFI_PROP_DATA, "as data");
    CheckStr(controller[1].key, "IOBuiltin", "and is built in");
    CheckU32(controller[1].kind, DAGU_WIFI_PROP_TRUE, "as a boolean");

    const DaguWifiProp *interface = daguWifiInterfaceProps(&count);
    CheckU32(count, DAGU_WIFI_INTERFACE_PROPS, "the interface has seven properties");
    static const char *kWant[] = {"IOInterfaceName", "BSD Name", "IOInterfaceNamePrefix",
                                  "IOInterfaceType", "IOInterfaceUnit", "IOBuiltin",
                                  "IOPrimaryInterface"};
    for (UINT32 i = 0u; i < DAGU_WIFI_INTERFACE_PROPS; i++) {
        CheckStr(interface[i].key, kWant[i], "interface property name, in order");
    }
    CheckStr(interface[0].text, "en0", "the interface is named en0");
    CheckStr(interface[1].text, "en0", "and its BSD name is en0");
    CheckStr(interface[2].text, "en", "with prefix en");
    CheckU32((UINT32)interface[3].number, DAGU_WIFI_IFT_ETHER, "type IFT_ETHER");
    CheckU32((UINT32)interface[4].number, 0u, "unit 0");
    CheckStr(DAGU_WIFI_INTERFACE_ROLE, "Infrastructure", "the role string is the framework's");
    // IFT_ETHER is 6 in <net/if_types.h>; this header is types.h-only, so the value is pinned here
    // and DaguWifiNet.cpp static_asserts it against the real header when the kernel half is built.
    CheckU32(DAGU_WIFI_IFT_ETHER, 6u, "IFT_ETHER is 6");
}

static void TestCountryAndNetLine()
{
    Section("country code");
    // IE 7 with "US", then IE 7 with "DE" from a stronger beacon: the stronger one wins.
    const UINT8 ieUS[] = {7u, 2u, 'U', 'S'};
    const UINT8 ieDE[] = {7u, 2u, 'D', 'E'};
    CHAR8 cc[3] = {'?', '?', '\0'};
    INT32 best = -200;
    daguWifiCountryFromIe(ieUS, sizeof(ieUS), -70, cc, &best);
    Check(std::memcmp(cc, "US", 2u) == 0, "the first country is taken");
    CheckI32(best, -70, "and recorded as the strongest");
    daguWifiCountryFromIe(ieDE, sizeof(ieDE), -50, cc, &best);
    Check(std::memcmp(cc, "DE", 2u) == 0, "a stronger beacon replaces it");
    daguWifiCountryFromIe(ieUS, sizeof(ieUS), -90, cc, &best);
    Check(std::memcmp(cc, "DE", 2u) == 0, "a weaker beacon does not");
    CHAR8 none[3] = {'?', '?', '\0'};
    INT32 noneBest = -200;
    daguWifiCountryFromIe(nullptr, 0u, -50, none, &noneBest);
    Check(std::memcmp(none, "XX", 2u) == 0, "with no beacon the answer is XX");
    const UINT8 ieBad[] = {7u, 2u, 'u', 's'};
    INT32 badBest = -200;
    CHAR8 bad[3] = {'?', '?', '\0'};
    daguWifiCountryFromIe(ieBad, sizeof(ieBad), -50, bad, &badBest);
    Check(std::memcmp(bad, "XX", 2u) == 0, "lower case is not a country code");

    Section("wifi.net line");
    DaguWifiNetRecord rec;
    std::memset(&rec, 0, sizeof(rec));
    rec.en0 = 1u;
    rec.up = 1u;
    rec.running = 1u;
    rec.power = 1u;
    rec.state = 4u;
    rec.ioctls = 219u;
    rec.scanRequests = 7u;
    rec.scanResults = 12u;
    rec.bssCount = 5u;
    rec.assocRequests = 1u;
    rec.rxPackets = 40u;
    rec.txPackets = 30u;
    rec.kevPosts = 9u;
    rec.mac[0] = 0x02u;
    rec.mac[5] = 0x11u;
    rec.ssidLength = 4u;
    std::memcpy(rec.ssid, "home", 4u);
    rec.freqMhz = 2437u;
    rec.rssi = -55;
    rec.rateKbps = 1440u;
    CHAR8 line[DAGU_WIFI_NET_LINE_MAX];
    daguWifiFormatNet(&rec, line, sizeof(line));
    CheckHas(line, "[wifi.net] en0=1", "net line en0");
    CheckHas(line, "up=1/1", "net line link");
    CheckHas(line, "io=219", "net line ioctls");
    CheckHas(line, "scan=7/12", "net line scans");
    CheckHas(line, "bss=5", "net line bss count");
    CheckHas(line, "rx=40/0", "net line rx");
    CheckHas(line, "freq=2437", "net line frequency");
    CheckHas(line, "rssi=-55", "net line rssi");
    CheckHas(line, "rate=1.4M", "net line rate");
    CheckHas(line, "ssid=\"home\"", "net line ssid");
    CheckHas(line, "mac=02:00:00:00:00:11", "net line mac");
    // A non-printable SSID byte is replaced, never copied raw into a console line.
    rec.ssid[1] = '\x01';
    daguWifiFormatNet(&rec, line, sizeof(line));
    CheckHas(line, "ssid=\"h?me\"", "a control byte is sanitised");

    Section("wifi.net grammar");
    Check(!daguWifiNetHasArgument("wifi.net"), "bare wifi.net");
    Check(!daguWifiNetHasArgument("wifi.net\r\n"), "wifi.net with CRLF");
    Check(daguWifiNetHasArgument("wifi.net reset"), "an argument is a usage error");
}

// ---------------------------------------------------------------------------------------------
// 4. The two headers must survive a caller that passes nothing at all.

static void TestNulls()
{
    Section("null safety");
    CHAR8 line[64];
    daguWifiFormatStack(nullptr, line, sizeof(line));
    daguWifiFormatStack(nullptr, nullptr, 0u);
    daguWifiFormatNet(nullptr, line, sizeof(line));
    daguWifiFormatStartFailure(DAGU_WIFI_STACK_ERR_NONE, nullptr, 0u);
    CheckI32(daguWifiStackGateError(nullptr, nullptr), DAGU_WIFI_STACK_ERR_ARG, "gate with nothing");
    CheckU32(daguWifiDmaSegOf(nullptr, 0u), 0u, "SegOf on a null heap");
    CheckU32(daguWifiDmaSpanOf(nullptr, 0u, 1u), 0u, "SpanOf on a null heap");
    CheckU64(daguWifiDmaIova(nullptr, 0u), 0u, "Iova on a null heap");
    CheckU32(daguWifiDmaOffsetOf(nullptr, 0u), DAGU_WIFI_DMA_OFF_NONE, "OffsetOf on a null heap");
    Check(daguWifiDmaVa(nullptr, 0u) == nullptr, "Va on a null heap");
    CheckU64(daguWifiDmaPa(nullptr, 0u), 0u, "Pa on a null heap");
    CheckU32(daguWifiDmaAlloc(nullptr, 16u, 0u), DAGU_WIFI_DMA_OFF_NONE, "Alloc on a null heap");
    Check(!daguWifiDmaFree(nullptr, 0u), "Free on a null heap");
    daguWifiDmaReset(nullptr);
    daguWifiDmaSetSegments(nullptr, 0u, 0u, nullptr);
    UINT8 caps[DAGU_WIFI_CAPS_BYTES];
    daguWifiCapsFill(caps);   // documented to tolerate nothing else
    daguWifiScanMultipleTarget(nullptr, nullptr, nullptr);
    daguWifiAirMark(nullptr, nullptr, 0u, 0u);
    INT32 best = -200;
    CHAR8 cc[3];
    daguWifiCountryFromIe(nullptr, 0u, 0, nullptr, nullptr);
    daguWifiCountryFromIe(nullptr, 0u, 0, cc, &best);
    Check(std::memcmp(cc, "XX", 2u) == 0, "country with no elements is XX");
    CheckU32((UINT32)daguWifiScanU32((const UINT8 *)"\x01\x02\x03\x04"), 0x04030201u, "little-endian read");
}

int main()
{
    TestStackGate();
    TestStackSequence();
    TestStackCommands();
    TestStackNames();
    TestDmaInit();
    TestDmaAlloc();
    TestDmaSegments();
    TestDmaSync();
    TestAppleReq();
    TestScanMultiple();
    TestChannels();
    TestScanResult();
    TestPolicy();
    TestAssociation();
    TestRegistryTable();
    TestCountryAndNetLine();
    TestNulls();

    std::printf("wifi stack/net: %u checks, %u failed\n", gChecks, gFailures);
    return (gFailures == 0u) ? 0 : 1;
}

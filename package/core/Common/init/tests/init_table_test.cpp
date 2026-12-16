/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host unit tests for package/core/Common/init/DaguInitTable.{h,cpp} (Wave 4 W4-2).
 *
 * Verifies:
 *   - Full L0..L6 boot ordering with redlines D8-3, A5, A4, A1, A3, A2 via a const DaguInitEntry[]
 *     table registered out of level order (proves no __mod_init_func needed and strict level sort).
 *   - Within-level priority ordering (lower priority runs first) and registration-order tie-break.
 *   - Idempotency: re-running a level or run_all executes 0 hooks; idempotent re-register succeeds.
 *   - Optional NULL weak-hook skipping vs non-optional NULL rejection.
 *   - Nested registration, nested queries, and re-entrant run_level from inside a running callback
 *     (proves the TAS lock is released before invoking callbacks and no entry ever runs twice).
 *   - Partial range execution: run_range(L0, L1), run_range(L4, L4), run_level(L6), inverted/invalid
 *     ranges, followed by run_all completing only pending levels.
 *   - Duplicate-name conflict rejection, invalid args, record inspection, and 64-entry full table.
 */
#include "DaguInitTable.h"

#include <cstdio>
#include <cstring>

static int g_checks;
static int g_failures;

#define CHECK(cond)                                                     \
    do {                                                                \
        ++g_checks;                                                     \
        if (!(cond)) {                                                  \
            ++g_failures;                                               \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        }                                                               \
    } while (0)

static VOID checkU32(const CHAR8 *what, UINT32 got, UINT32 want, int line)
{
    ++g_checks;
    if (got != want) {
        ++g_failures;
        std::printf("FAIL %s:%d: %s got %u want %u\n", __FILE__, line, what,
                    static_cast<unsigned>(got), static_cast<unsigned>(want));
    }
}

#define CHECK_U32(got, want) checkU32(#got, static_cast<UINT32>(got), static_cast<UINT32>(want), __LINE__)
#define SECTION(name) std::printf("== %s\n", name)

/* ========================================================================================= */
/* Execution trace recorder                                                                  */
/* ========================================================================================= */

static constexpr UINT32 kMaxTrace = 128u;
static const CHAR8 *g_trace[kMaxTrace];
static UINT32 g_traceCount;

static VOID resetTrace(VOID)
{
    g_traceCount = 0u;
    for (UINT32 i = 0u; i < kMaxTrace; ++i) {
        g_trace[i] = nullptr;
    }
}

static VOID recordCall(const CHAR8 *tag)
{
    if (g_traceCount < kMaxTrace) {
        g_trace[g_traceCount++] = tag;
    }
}

static INT32 traceIndexOf(const CHAR8 *tag)
{
    for (UINT32 i = 0u; i < g_traceCount; ++i) {
        if (g_trace[i] != nullptr && std::strcmp(g_trace[i], tag) == 0) {
            return static_cast<INT32>(i);
        }
    }
    return -1;
}

static UINT32 countInTrace(const CHAR8 *tag)
{
    UINT32 n = 0u;
    for (UINT32 i = 0u; i < g_traceCount; ++i) {
        if (g_trace[i] != nullptr && std::strcmp(g_trace[i], tag) == 0) {
            ++n;
        }
    }
    return n;
}

static BOOL findRecordByName(const CHAR8 *name, DaguInitRecord *out)
{
    const UINT32 total = dagu_init_entry_count();
    for (UINT32 i = 0u; i < total; ++i) {
        DaguInitRecord rec;
        if (dagu_init_get_record(i, &rec) != FALSE && std::strcmp(rec.name, name) == 0) {
            *out = rec;
            return TRUE;
        }
    }
    return FALSE;
}

/* ========================================================================================= */
/* Named hook stubs                                                                          */
/* ========================================================================================= */

#define DEFINE_HOOK(fn_name, label) \
    static VOID fn_name(VOID) { recordCall(label); }

DEFINE_HOOK(hookMonInit,        "mon.init")
DEFINE_HOOK(hookDebugCore,      "debug.core")
DEFINE_HOOK(hookSocRpmh,        "soc.rpmh")
DEFINE_HOOK(hookSocSmmu,        "soc.smmu")
DEFINE_HOOK(hookStorageUfs,     "storage.ufs")
DEFINE_HOOK(hookEarlyVideo,     "early.video")
DEFINE_HOOK(hookEarlyKeystore,  "early.keystore")
DEFINE_HOOK(hookPeriphBl,       "periph.backlight")
DEFINE_HOOK(hookPeriphUsb,      "periph.usb")
DEFINE_HOOK(hookPeriphSensors,  "periph.sensors")
DEFINE_HOOK(hookPeriphCharging, "periph.charging")
DEFINE_HOOK(hookPeriphReset,    "periph.reset")
DEFINE_HOOK(hookPostDisplay,    "post.display")
DEFINE_HOOK(hookLateGpu,        "late.gpu")

DEFINE_HOOK(hookPrio0,          "prio0")
DEFINE_HOOK(hookPrio10A,        "prio10_a")
DEFINE_HOOK(hookPrio10B,        "prio10_b")
DEFINE_HOOK(hookPrio10C,        "prio10_c")
DEFINE_HOOK(hookPrio20,         "prio20")
DEFINE_HOOK(hookPrio30,         "prio30")

DEFINE_HOOK(hookBulkDummy,      "bulk")

/* ========================================================================================= */
/* Test 1: Full L0..L6 boot ordering (D8-3, A5, A4, A1, A3, A2) via static table             */
/* ========================================================================================= */

static VOID testFullBootOrderingAndRedlines(VOID)
{
    SECTION("full L0..L6 boot ordering and redlines (D8-3, A5, A4, A1, A3, A2)");
    dagu_init_reset_for_test();
    resetTrace();

    /* Deliberately register out of level order and mix in an optional NULL weak hook. */
    static const DaguInitEntry kBoardTable[] = {
        { "late.gpu",        DAGU_INIT_L6_LATE_GPU,       10u, hookLateGpu,        DAGU_INIT_FLAG_OPTIONAL },
        { "periph.charging", DAGU_INIT_L4_PERIPHERALS,    60u, hookPeriphCharging, DAGU_INIT_FLAG_OPTIONAL },
        { "periph.sensors",  DAGU_INIT_L4_PERIPHERALS,    40u, hookPeriphSensors,  DAGU_INIT_FLAG_OPTIONAL },
        { "opt.absent_wifi", DAGU_INIT_L4_PERIPHERALS,    70u, nullptr,            DAGU_INIT_FLAG_OPTIONAL },
        { "storage.ufs",     DAGU_INIT_L2_STORAGE,        10u, hookStorageUfs,     DAGU_INIT_FLAG_NONE },
        { "post.display",    DAGU_INIT_L5_POST_PERIPH,    10u, hookPostDisplay,    DAGU_INIT_FLAG_NONE },
        { "soc.smmu",        DAGU_INIT_L1_SOC,            20u, hookSocSmmu,        DAGU_INIT_FLAG_NONE },
        { "soc.rpmh",        DAGU_INIT_L1_SOC,            10u, hookSocRpmh,        DAGU_INIT_FLAG_NONE },
        { "early.video",     DAGU_INIT_L3_EARLY_SERVICES, 20u, hookEarlyVideo,     DAGU_INIT_FLAG_OPTIONAL },
        { "early.keystore",  DAGU_INIT_L3_EARLY_SERVICES, 10u, hookEarlyKeystore,  DAGU_INIT_FLAG_NONE },
        { "periph.usb",      DAGU_INIT_L4_PERIPHERALS,    20u, hookPeriphUsb,      DAGU_INIT_FLAG_NONE },
        { "periph.backlight",DAGU_INIT_L4_PERIPHERALS,    10u, hookPeriphBl,       DAGU_INIT_FLAG_NONE },
        { "periph.reset",    DAGU_INIT_L4_PERIPHERALS,    90u, hookPeriphReset,    DAGU_INIT_FLAG_NONE },
        { "mon.init",        DAGU_INIT_L0_CORE,           10u, hookMonInit,        DAGU_INIT_FLAG_NONE },
        { "debug.core",      DAGU_INIT_L0_CORE,           20u, hookDebugCore,      DAGU_INIT_FLAG_NONE },
    };

    CHECK(dagu_init_register_table(kBoardTable, static_cast<UINT32>(ARRAY_SIZE(kBoardTable))) == TRUE);
    /* 15 descriptors minus 1 optional NULL hook = 14 active entries. */
    CHECK_U32(dagu_init_entry_count(), 14u);
    CHECK(dagu_init_has_run("mon.init") == FALSE);
    CHECK(dagu_init_has_run("opt.absent_wifi") == FALSE);

    const UINT32 ran = dagu_init_run_all();
    CHECK_U32(ran, 14u);
    CHECK_U32(g_traceCount, 14u);

    const INT32 idxMon     = traceIndexOf("mon.init");
    const INT32 idxDebug   = traceIndexOf("debug.core");
    const INT32 idxRpmh    = traceIndexOf("soc.rpmh");
    const INT32 idxSmmu    = traceIndexOf("soc.smmu");
    const INT32 idxStorage = traceIndexOf("storage.ufs");
    const INT32 idxKey     = traceIndexOf("early.keystore");
    const INT32 idxVideo   = traceIndexOf("early.video");
    const INT32 idxBl      = traceIndexOf("periph.backlight");
    const INT32 idxUsb     = traceIndexOf("periph.usb");
    const INT32 idxSensors = traceIndexOf("periph.sensors");
    const INT32 idxChg     = traceIndexOf("periph.charging");
    const INT32 idxReset   = traceIndexOf("periph.reset");
    const INT32 idxPost    = traceIndexOf("post.display");
    const INT32 idxGpu     = traceIndexOf("late.gpu");

    /* D8-3: L0_CORE runs first. */
    CHECK(idxMon == 0);
    CHECK(idxDebug == 1);
    /* A5: L1_SOC runs before L2..L6. */
    CHECK(idxDebug < idxRpmh && idxRpmh < idxSmmu);
    CHECK(idxSmmu < idxStorage);
    CHECK(idxSmmu < idxKey && idxSmmu < idxVideo);
    CHECK(idxSmmu < idxBl && idxSmmu < idxPost && idxSmmu < idxGpu);
    /* A4: L2_STORAGE runs strictly before GPU and disk-dependent early services. */
    CHECK(idxStorage < idxKey && idxStorage < idxVideo);
    CHECK(idxStorage < idxGpu);
    /* A1: L3_EARLY_SERVICES runs strictly before L4..L6. */
    CHECK(idxKey < idxVideo);
    CHECK(idxVideo < idxBl && idxVideo < idxUsb && idxVideo < idxSensors);
    CHECK(idxVideo < idxPost && idxVideo < idxGpu);
    /* A3 + charging dependency within L4_PERIPHERALS. */
    CHECK(idxBl < idxUsb && idxUsb < idxSensors && idxSensors < idxChg && idxChg < idxReset);
    /* A2: L6_LATE_GPU runs strictly last, after L5_POST_PERIPH. */
    CHECK(idxReset < idxPost);
    CHECK(idxPost < idxGpu);
    CHECK(idxGpu == 13);

    /* Verify diagnostic records & monotonic run_seq matching trace indices. */
    DaguInitRecord recMon, recSmmu, recStorage, recVideo, recGpu;
    CHECK(findRecordByName("mon.init", &recMon) == TRUE);
    CHECK(findRecordByName("soc.smmu", &recSmmu) == TRUE);
    CHECK(findRecordByName("storage.ufs", &recStorage) == TRUE);
    CHECK(findRecordByName("early.video", &recVideo) == TRUE);
    CHECK(findRecordByName("late.gpu", &recGpu) == TRUE);
    CHECK(recMon.ran == TRUE && recMon.run_seq == 1u);
    CHECK(recSmmu.ran == TRUE && recSmmu.run_seq < recStorage.run_seq);
    CHECK(recStorage.ran == TRUE && recStorage.run_seq < recVideo.run_seq);
    CHECK(recVideo.ran == TRUE && recVideo.run_seq < recGpu.run_seq);
    CHECK(recGpu.ran == TRUE && recGpu.run_seq == 14u);
    CHECK(dagu_init_has_run("late.gpu") == TRUE);
    CHECK(dagu_init_has_run("opt.absent_wifi") == FALSE);

    /* Idempotency: second run_all and run_level execute 0 hooks. */
    CHECK_U32(dagu_init_run_all(), 0u);
    CHECK_U32(dagu_init_run_level(DAGU_INIT_L0_CORE), 0u);
    CHECK_U32(dagu_init_run_level(DAGU_INIT_L6_LATE_GPU), 0u);
    CHECK_U32(g_traceCount, 14u);
}

/* ========================================================================================= */
/* Test 2: Priority sorting & registration-order tie-breaking                                */
/* ========================================================================================= */

static VOID testPriorityAndTieBreak(VOID)
{
    SECTION("priority sorting and registration-order tie-breaking");
    dagu_init_reset_for_test();
    resetTrace();

    CHECK(dagu_init_register("p30",  DAGU_INIT_L4_PERIPHERALS, 30u, hookPrio30,  0u) == TRUE);
    CHECK(dagu_init_register("p10a", DAGU_INIT_L4_PERIPHERALS, 10u, hookPrio10A, 0u) == TRUE);
    CHECK(dagu_init_register("p10b", DAGU_INIT_L4_PERIPHERALS, 10u, hookPrio10B, 0u) == TRUE);
    CHECK(dagu_init_register("p20",  DAGU_INIT_L4_PERIPHERALS, 20u, hookPrio20,  0u) == TRUE);
    CHECK(dagu_init_register("p10c", DAGU_INIT_L4_PERIPHERALS, 10u, hookPrio10C, 0u) == TRUE);
    CHECK(dagu_init_register("p0",   DAGU_INIT_L4_PERIPHERALS,  0u, hookPrio0,   0u) == TRUE);

    CHECK_U32(dagu_init_run_level(DAGU_INIT_L4_PERIPHERALS), 6u);
    CHECK_U32(g_traceCount, 6u);
    CHECK(std::strcmp(g_trace[0], "prio0") == 0);
    CHECK(std::strcmp(g_trace[1], "prio10_a") == 0);
    CHECK(std::strcmp(g_trace[2], "prio10_b") == 0);
    CHECK(std::strcmp(g_trace[3], "prio10_c") == 0);
    CHECK(std::strcmp(g_trace[4], "prio20") == 0);
    CHECK(std::strcmp(g_trace[5], "prio30") == 0);

    /* Re-run level: idempotent -> 0. */
    CHECK_U32(dagu_init_run_level(DAGU_INIT_L4_PERIPHERALS), 0u);
    CHECK_U32(g_traceCount, 6u);
}

/* ========================================================================================= */
/* Test 3: Nested registration & re-entrant calls inside a callback (no deadlock!)           */
/* ========================================================================================= */

static BOOL g_nestedRegSameOk;
static BOOL g_nestedRegLaterOk;
static UINT32 g_nestedCountObserved;
static UINT32 g_nestedReentrantRan;

static VOID hookNestedSameLevel(VOID)
{
    recordCall("nested.same_level");
}

static VOID hookNestedLaterLevel(VOID)
{
    recordCall("nested.later_level");
}

static VOID hookNestedParent(VOID)
{
    recordCall("nested.parent");
    /* Calls back into the table while running: lock MUST be released during callback! */
    g_nestedRegSameOk  = dagu_init_register("nested.same",  DAGU_INIT_L1_SOC,         50u, hookNestedSameLevel,  0u);
    g_nestedRegLaterOk = dagu_init_register("nested.later", DAGU_INIT_L5_POST_PERIPH, 10u, hookNestedLaterLevel, 0u);
    g_nestedCountObserved = dagu_init_entry_count();
    /* Re-entering run_level(L1) MUST NOT re-execute nested.parent (already kStateRunning). */
    g_nestedReentrantRan = dagu_init_run_level(DAGU_INIT_L1_SOC);
}

static VOID testNestedRegistrationAndReentrancy(VOID)
{
    SECTION("nested registration and re-entrant run_level during callback");
    dagu_init_reset_for_test();
    resetTrace();
    g_nestedRegSameOk     = FALSE;
    g_nestedRegLaterOk    = FALSE;
    g_nestedCountObserved = 0u;
    g_nestedReentrantRan  = 99u;

    CHECK(dagu_init_register("nested.parent", DAGU_INIT_L1_SOC, 10u, hookNestedParent, 0u) == TRUE);

    /* Run L1..L5: parent registers nested.same (L1) and nested.later (L5), then re-enters L1. */
    const UINT32 outerRan = dagu_init_run_range(DAGU_INIT_L1_SOC, DAGU_INIT_L5_POST_PERIPH);
    CHECK(g_nestedRegSameOk == TRUE);
    CHECK(g_nestedRegLaterOk == TRUE);
    CHECK_U32(g_nestedCountObserved, 3u);
    /* Inner re-entrant run_level(L1) executed nested.same (1 hook), NOT nested.parent. */
    CHECK_U32(g_nestedReentrantRan, 1u);
    /* Outer run_range executed nested.parent (L1) + nested.later (L5) = 2 hooks. */
    CHECK_U32(outerRan, 2u);
    /* Total calls across inner + outer: each of the 3 hooks ran EXACTLY once. */
    CHECK_U32(g_traceCount, 3u);
    CHECK_U32(countInTrace("nested.parent"), 1u);
    CHECK_U32(countInTrace("nested.same_level"), 1u);
    CHECK_U32(countInTrace("nested.later_level"), 1u);
    CHECK(traceIndexOf("nested.parent") < traceIndexOf("nested.same_level"));
    CHECK(traceIndexOf("nested.same_level") < traceIndexOf("nested.later_level"));
    CHECK(dagu_init_has_run("nested.parent") == TRUE);
    CHECK(dagu_init_has_run("nested.same") == TRUE);
    CHECK(dagu_init_has_run("nested.later") == TRUE);
}

/* ========================================================================================= */
/* Test 4: Partial range execution (L0..L1, L4..L4, L6, invalid ranges, then run_all)        */
/* ========================================================================================= */

static VOID testRangeExecution(VOID)
{
    SECTION("partial run_range(L0,L1) vs run_range(L4,L4) vs run_level(L6)");
    dagu_init_reset_for_test();
    resetTrace();

    CHECK(dagu_init_register("l0", DAGU_INIT_L0_CORE,           10u, hookMonInit,    0u) == TRUE);
    CHECK(dagu_init_register("l1", DAGU_INIT_L1_SOC,            10u, hookSocRpmh,    0u) == TRUE);
    CHECK(dagu_init_register("l2", DAGU_INIT_L2_STORAGE,        10u, hookStorageUfs, 0u) == TRUE);
    CHECK(dagu_init_register("l3", DAGU_INIT_L3_EARLY_SERVICES, 10u, hookEarlyVideo, 0u) == TRUE);
    CHECK(dagu_init_register("l4", DAGU_INIT_L4_PERIPHERALS,    10u, hookPeriphUsb,  0u) == TRUE);
    CHECK(dagu_init_register("l5", DAGU_INIT_L5_POST_PERIPH,    10u, hookPostDisplay,0u) == TRUE);
    CHECK(dagu_init_register("l6", DAGU_INIT_L6_LATE_GPU,       10u, hookLateGpu,    0u) == TRUE);

    /* Inverted & out-of-range calls return 0 and run nothing. */
    CHECK_U32(dagu_init_run_range(DAGU_INIT_L5_POST_PERIPH, DAGU_INIT_L2_STORAGE), 0u);
    CHECK_U32(dagu_init_run_range(DAGU_INIT_L0_CORE, DAGU_INIT_LEVEL_COUNT), 0u);
    CHECK_U32(dagu_init_run_level(DAGU_INIT_LEVEL_COUNT), 0u);
    CHECK_U32(g_traceCount, 0u);

    /* Phase 1: run_range(L0, L1). */
    CHECK_U32(dagu_init_run_range(DAGU_INIT_L0_CORE, DAGU_INIT_L1_SOC), 2u);
    CHECK(dagu_init_has_run("l0") == TRUE);
    CHECK(dagu_init_has_run("l1") == TRUE);
    CHECK(dagu_init_has_run("l2") == FALSE);
    CHECK(dagu_init_has_run("l4") == FALSE);
    CHECK(dagu_init_has_run("l6") == FALSE);

    /* Phase 2: run_range(L4, L4). */
    CHECK_U32(dagu_init_run_range(DAGU_INIT_L4_PERIPHERALS, DAGU_INIT_L4_PERIPHERALS), 1u);
    CHECK(dagu_init_has_run("l4") == TRUE);
    CHECK(dagu_init_has_run("l3") == FALSE);
    CHECK(dagu_init_has_run("l5") == FALSE);

    /* Phase 3: run_level(L6). */
    CHECK_U32(dagu_init_run_level(DAGU_INIT_L6_LATE_GPU), 1u);
    CHECK(dagu_init_has_run("l6") == TRUE);

    /* Phase 4: run_all runs only remaining pending levels (L2, L3, L5). */
    CHECK_U32(dagu_init_run_all(), 3u);
    CHECK_U32(g_traceCount, 7u);
    CHECK(std::strcmp(g_trace[0], "mon.init") == 0);
    CHECK(std::strcmp(g_trace[1], "soc.rpmh") == 0);
    CHECK(std::strcmp(g_trace[2], "periph.usb") == 0);
    CHECK(std::strcmp(g_trace[3], "late.gpu") == 0);
    CHECK(std::strcmp(g_trace[4], "storage.ufs") == 0);
    CHECK(std::strcmp(g_trace[5], "early.video") == 0);
    CHECK(std::strcmp(g_trace[6], "post.display") == 0);
}

/* ========================================================================================= */
/* Test 5: Optional hooks, duplicates, validation, and 64-entry full table                   */
/* ========================================================================================= */

static VOID testValidationDuplicatesAndFullTable(VOID)
{
    SECTION("optional skipping, duplicate rejection, validation, and 64-entry full table");
    dagu_init_reset_for_test();
    resetTrace();

    /* Invalid arguments. */
    CHECK(dagu_init_register(nullptr, DAGU_INIT_L0_CORE, 0u, hookMonInit, 0u) == FALSE);
    CHECK(dagu_init_register("",      DAGU_INIT_L0_CORE, 0u, hookMonInit, 0u) == FALSE);
    CHECK(dagu_init_register("bad.lvl", DAGU_INIT_LEVEL_COUNT, 0u, hookMonInit, 0u) == FALSE);
    CHECK(dagu_init_register("bad.neg", static_cast<DaguInitLevel>(-1), 0u, hookMonInit, 0u) == FALSE);
    CHECK(dagu_init_register("null.req", DAGU_INIT_L0_CORE, 0u, nullptr, DAGU_INIT_FLAG_NONE) == FALSE);

    /* Overlong name (>= DAGU_INIT_NAME_MAX). */
    CHAR8 longName[DAGU_INIT_NAME_MAX + 4u];
    std::memset(longName, 'a', DAGU_INIT_NAME_MAX);
    longName[DAGU_INIT_NAME_MAX] = '\0';
    CHECK(dagu_init_register(longName, DAGU_INIT_L0_CORE, 0u, hookMonInit, 0u) == FALSE);

    /* Optional NULL hook skips cleanly without occupying a slot. */
    CHECK(dagu_init_register("opt.null", DAGU_INIT_L4_PERIPHERALS, 10u, nullptr,
                             DAGU_INIT_FLAG_OPTIONAL) == TRUE);
    CHECK_U32(dagu_init_entry_count(), 0u);
    /* Invalid level still fails even with OPTIONAL + NULL. */
    CHECK(dagu_init_register("opt.badlvl", DAGU_INIT_LEVEL_COUNT, 10u, nullptr,
                             DAGU_INIT_FLAG_OPTIONAL) == FALSE);

    /* Table helper null checks. */
    CHECK(dagu_init_register_table(nullptr, 0u) == TRUE);
    CHECK(dagu_init_register_table(nullptr, 1u) == FALSE);

    /* Idempotency and duplicate-name conflict detection. */
    CHECK(dagu_init_register("svc.a", DAGU_INIT_L1_SOC, 10u, hookSocRpmh, 0u) == TRUE);
    CHECK(dagu_init_register("svc.a", DAGU_INIT_L1_SOC, 10u, hookSocRpmh, 0u) == TRUE);
    CHECK_U32(dagu_init_entry_count(), 1u);
    /* Different level / priority / fn / flags all refused. */
    CHECK(dagu_init_register("svc.a", DAGU_INIT_L2_STORAGE, 10u, hookSocRpmh, 0u) == FALSE);
    CHECK(dagu_init_register("svc.a", DAGU_INIT_L1_SOC,     20u, hookSocRpmh, 0u) == FALSE);
    CHECK(dagu_init_register("svc.a", DAGU_INIT_L1_SOC,     10u, hookSocSmmu, 0u) == FALSE);
    CHECK(dagu_init_register("svc.a", DAGU_INIT_L1_SOC,     10u, hookSocRpmh, DAGU_INIT_FLAG_OPTIONAL) == FALSE);
    CHECK(dagu_init_register("svc.a", DAGU_INIT_L1_SOC,     10u, nullptr,     DAGU_INIT_FLAG_OPTIONAL) == FALSE);

    /* Record bounds & level names. */
    DaguInitRecord rec;
    CHECK(dagu_init_get_record(0u, nullptr) == FALSE);
    CHECK(dagu_init_get_record(1u, &rec) == FALSE);
    CHECK(dagu_init_get_record(0u, &rec) == TRUE);
    CHECK(std::strcmp(rec.name, "svc.a") == 0);
    CHECK(rec.level == DAGU_INIT_L1_SOC);
    CHECK_U32(rec.priority, 10u);
    CHECK(rec.ran == FALSE);
    CHECK_U32(rec.run_seq, 0u);
    CHECK(std::strcmp(dagu_init_level_name(DAGU_INIT_L0_CORE), "L0_CORE") == 0);
    CHECK(std::strcmp(dagu_init_level_name(DAGU_INIT_L6_LATE_GPU), "L6_LATE_GPU") == 0);
    CHECK(std::strcmp(dagu_init_level_name(DAGU_INIT_LEVEL_COUNT), "UNKNOWN") == 0);

    /* Full table capacity (64 entries, stack-formatted names prove internal string copy). */
    dagu_init_reset_for_test();
    for (UINT32 i = 0u; i < DAGU_INIT_MAX_ENTRIES; ++i) {
        CHAR8 nameBuf[32];
        std::snprintf(nameBuf, sizeof(nameBuf), "hook_%02u", static_cast<unsigned>(i));
        const DaguInitLevel lvl = static_cast<DaguInitLevel>(i % DAGU_INIT_LEVEL_COUNT);
        CHECK(dagu_init_register(nameBuf, lvl, static_cast<UINT16>(i), hookBulkDummy, 0u) == TRUE);
    }
    CHECK_U32(dagu_init_entry_count(), DAGU_INIT_MAX_ENTRIES);

    /* 65th distinct entry rejected, while idempotent re-register on full table still succeeds. */
    CHECK(dagu_init_register("hook_overflow", DAGU_INIT_L0_CORE, 0u, hookBulkDummy, 0u) == FALSE);
    CHECK(dagu_init_register("hook_00", DAGU_INIT_L0_CORE, 0u, hookBulkDummy, 0u) == TRUE);
    CHECK_U32(dagu_init_entry_count(), DAGU_INIT_MAX_ENTRIES);

    /* Every single one of the 64 entries executes once in run_all. */
    CHECK_U32(dagu_init_run_all(), DAGU_INIT_MAX_ENTRIES);
    CHECK_U32(g_traceCount, DAGU_INIT_MAX_ENTRIES);
    CHECK(dagu_init_has_run("hook_00") == TRUE);
    CHECK(dagu_init_has_run("hook_63") == TRUE);
}

int main(void)
{
    testFullBootOrderingAndRedlines();
    testPriorityAndTieBreak();
    testNestedRegistrationAndReentrancy();
    testRangeExecution();
    testValidationDuplicatesAndFullTable();

    std::printf("init_table_test: %d checks, %d failed\n", g_checks, g_failures);
    return (g_failures == 0) ? 0 : 1;
}

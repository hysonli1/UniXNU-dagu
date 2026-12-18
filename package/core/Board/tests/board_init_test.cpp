/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host verification suite for package/core/Board/DaguBoardInit.{h,cpp} (Wave 4 W4-2 Part B).
 *
 * Links the real Layer-2 board manifest (DaguBoardInit.cpp, compiled with DAGU_BOARD_INIT_HOST_TEST)
 * against Layer-0's DaguInitTable.cpp, injects recording stubs for all 19 board hooks, and proves:
 *   1. Exact manifest metadata (names, levels L0/L1/L2/L3/L4/L6, priorities, mandatory vs optional flags).
 *   2. Exact staged cold-boot order across run_bsd() -> run_peripherals() -> display preModLoad ->
 *      run_late_gpu(), including strict idempotency and single-execution guarantees.
 *      run_bsd() is the unified XNU bsd_init.c entry point (dagu-board-bsd-init.patch) that replaced
 *      the three former per-driver calls: L0 hwmon -> L0 dagutc -> L1 apps_smmu_adopt -> L2
 *      ufs_storage -> L3 gpu_bringup -> L3 video.
 *   3. Architecture redlines:
 *        - D8-3: hwmon (hw_mon_init) executes first in L0_CORE.
 *        - A5 & R2: apps_smmu_adopt (QcomAppsSmmu::Adopt) executes in L1_SOC before any DMA/SMMU
 *          peripheral (usb_debug, audio, wifi, display, gpu_late_start) and is non-optional.
 *        - A1: run_early()/run_bsd() complete L0..L3 cleanly before launchd / peripherals.
 *        - A3: sensors runs serially in L4 before battery, battery before charging (temp ready), and before GPU.
 *        - A2: gpu_late_start runs in L6 strictly after sensors and display preModLoad/postModLoad.
 *   4. Standalone run_peripherals() fallback (runs L0..L4 automatically if run_bsd()/run_early() was skipped).
 *   5. Optional weak-import omission (dropped archives skip cleanly without crashing).
 *   6. Re-entrant calls from inside a running hook (R4 TAS lock released before callback).
 *
 * Compiled with -std=c++20 -Wall -Wextra -Werror -fno-exceptions -fno-rtti -fsanitize=address,undefined.
 */
#include <stdio.h>
#include <string.h>

#include "core/Board/DaguBoardInit.h"

namespace {

UINT32 gChecks = 0u;
UINT32 gFailures = 0u;

VOID Check(BOOL cond, const CHAR8 *msg)
{
    ++gChecks;
    if (cond == FALSE) {
        ++gFailures;
        printf("  FAIL: %s\n", msg);
    }
}

VOID CheckU32(UINT32 got, UINT32 want, const CHAR8 *msg)
{
    ++gChecks;
    if (got != want) {
        ++gFailures;
        printf("  FAIL: %s (got=%u want=%u)\n", msg, (unsigned)got, (unsigned)want);
    }
}

VOID CheckStr(const CHAR8 *got, const CHAR8 *want, const CHAR8 *msg)
{
    ++gChecks;
    if (got == nullptr || want == nullptr || strcmp(got, want) != 0) {
        ++gFailures;
        printf("  FAIL: %s (got=%s want=%s)\n", msg, got ? got : "<null>", want ? want : "<null>");
    }
}

/* ============================================================================================
 * Execution Trace Recorder
 * ============================================================================================ */

constexpr UINT32 kMaxTrace = 64u;
const CHAR8 *gTrace[kMaxTrace];
UINT32 gTraceCount = 0u;

VOID ResetTrace(VOID)
{
    gTraceCount = 0u;
    for (UINT32 i = 0u; i < kMaxTrace; ++i) {
        gTrace[i] = nullptr;
    }
}

VOID Record(const CHAR8 *tag)
{
    if (gTraceCount < kMaxTrace) {
        gTrace[gTraceCount++] = tag;
    }
}

INT32 TraceIndexOf(const CHAR8 *tag)
{
    for (UINT32 i = 0u; i < gTraceCount; ++i) {
        if (gTrace[i] != nullptr && strcmp(gTrace[i], tag) == 0) {
            return (INT32)i;
        }
    }
    return -1;
}

UINT32 TraceCountOf(const CHAR8 *tag)
{
    UINT32 count = 0u;
    for (UINT32 i = 0u; i < gTraceCount; ++i) {
        if (gTrace[i] != nullptr && strcmp(gTrace[i], tag) == 0) {
            ++count;
        }
    }
    return count;
}

/* Recording stubs for all 19 board hooks. */
VOID StubHwmon(VOID)        { Record("hwmon"); }
VOID StubTrustCache(VOID)    { Record("dagutc"); }
VOID StubAppsSmmuAdopt(VOID) { Record("apps_smmu_adopt"); }
VOID StubUfsStorage(VOID)    { Record("ufs_storage"); }
VOID StubGpuBringup(VOID)    { Record("gpu_bringup"); }
VOID StubVideo(VOID)         { Record("video"); }
VOID StubKeystore(VOID)      { Record("keystore"); }
VOID StubBacklight(VOID)     { Record("backlight"); }
VOID StubUsbDebug(VOID)      { Record("usb_debug"); }
VOID StubTouch(VOID)         { Record("touch"); }
VOID StubButtons(VOID)       { Record("buttons"); }
VOID StubSensors(VOID)       { Record("sensors"); }
VOID StubBattery(VOID)       { Record("battery"); }
VOID StubAudio(VOID)         { Record("audio"); }
VOID StubCharging(VOID)      { Record("charging"); }
VOID StubBluetooth(VOID)     { Record("bluetooth"); }
VOID StubWifi(VOID)          { Record("wifi"); }
VOID StubPowerReset(VOID)    { Record("power_reset"); }
VOID StubGpuLateStart(VOID)  { Record("gpu_late_start"); }

BOOL gReentrantOk = FALSE;
VOID StubSensorsReentrant(VOID)
{
    Record("sensors");
    /* Re-entering registration & early run while L4 is active must not deadlock (R4) or re-run. */
    const BOOL smmuDone = dagu_init_has_run("apps_smmu_adopt");
    dagu_board_init_register_all();
    dagu_board_init_run_early();
    gReentrantOk = smmuDone;
}

DaguBoardInitHooks MakeAllStubHooks(VOID)
{
    DaguBoardInitHooks h;
    h.monitor         = StubHwmon;
    h.trust_cache     = StubTrustCache;
    h.apps_smmu_adopt = StubAppsSmmuAdopt;
    h.ufs_storage     = StubUfsStorage;
    h.gpu_bringup     = StubGpuBringup;
    h.video           = StubVideo;
    h.keystore        = StubKeystore;
    h.backlight       = StubBacklight;
    h.usb_debug       = StubUsbDebug;
    h.touch           = StubTouch;
    h.buttons         = StubButtons;
    h.sensors         = StubSensors;
    h.battery         = StubBattery;
    h.audio           = StubAudio;
    h.charging        = StubCharging;
    h.bluetooth       = StubBluetooth;
    h.wifi            = StubWifi;
    h.power_reset     = StubPowerReset;
    h.gpu_late_start  = StubGpuLateStart;
    return h;
}

struct ExpectedSpec {
    const CHAR8   *name;
    DaguInitLevel  level;
    UINT16         priority;
    UINT32         flags;
};

constexpr ExpectedSpec kExpectedManifest[DAGU_BOARD_INIT_HOOK_COUNT] = {
    { "hwmon",           DAGU_INIT_L0_CORE,        10u,  DAGU_INIT_FLAG_OPTIONAL },
    { "dagutc",          DAGU_INIT_L0_CORE,        20u,  DAGU_INIT_FLAG_OPTIONAL },
    { "apps_smmu_adopt", DAGU_INIT_L1_SOC,         10u,  DAGU_INIT_FLAG_NONE     },
    { "ufs_storage",     DAGU_INIT_L2_STORAGE,     10u,  DAGU_INIT_FLAG_OPTIONAL },
    { "gpu_bringup",     DAGU_INIT_L3_EARLY_SERVICES, 10u, DAGU_INIT_FLAG_OPTIONAL },
    { "video",           DAGU_INIT_L3_EARLY_SERVICES, 20u, DAGU_INIT_FLAG_OPTIONAL },
    { "keystore",        DAGU_INIT_L4_PERIPHERALS, 10u,  DAGU_INIT_FLAG_OPTIONAL },
    { "backlight",       DAGU_INIT_L4_PERIPHERALS, 20u,  DAGU_INIT_FLAG_OPTIONAL },
    { "usb_debug",       DAGU_INIT_L4_PERIPHERALS, 30u,  DAGU_INIT_FLAG_OPTIONAL },
    { "touch",           DAGU_INIT_L4_PERIPHERALS, 40u,  DAGU_INIT_FLAG_OPTIONAL },
    { "buttons",         DAGU_INIT_L4_PERIPHERALS, 50u,  DAGU_INIT_FLAG_OPTIONAL },
    { "sensors",         DAGU_INIT_L4_PERIPHERALS, 60u,  DAGU_INIT_FLAG_OPTIONAL },
    { "battery",         DAGU_INIT_L4_PERIPHERALS, 65u,  DAGU_INIT_FLAG_OPTIONAL },
    { "audio",           DAGU_INIT_L4_PERIPHERALS, 70u,  DAGU_INIT_FLAG_OPTIONAL },
    { "charging",        DAGU_INIT_L4_PERIPHERALS, 80u,  DAGU_INIT_FLAG_OPTIONAL },
    { "bluetooth",       DAGU_INIT_L4_PERIPHERALS, 90u,  DAGU_INIT_FLAG_OPTIONAL },
    { "wifi",            DAGU_INIT_L4_PERIPHERALS, 100u, DAGU_INIT_FLAG_OPTIONAL },
    { "power_reset",     DAGU_INIT_L4_PERIPHERALS, 110u, DAGU_INIT_FLAG_OPTIONAL },
    { "gpu_late_start",  DAGU_INIT_L6_LATE_GPU,    10u,  DAGU_INIT_FLAG_OPTIONAL },
};

/* ============================================================================================
 * Test 1: Manifest Registration & Exact Metadata Audit
 * ============================================================================================ */

VOID TestManifestMetadata(VOID)
{
    dagu_init_reset_for_test();
    ResetTrace();

    const DaguBoardInitHooks hooks = MakeAllStubHooks();
    dagu_board_init_set_hooks_for_test(&hooks);

    dagu_board_init_register_all();
    CheckU32(dagu_init_entry_count(), DAGU_BOARD_INIT_HOOK_COUNT,
             "register_all populates exact 19 board hooks");

    /* Idempotent repeated registration keeps exact count and leaves nothing executed. */
    dagu_board_init_register_all();
    dagu_board_init_register_all();
    CheckU32(dagu_init_entry_count(), DAGU_BOARD_INIT_HOOK_COUNT,
             "repeated register_all is strictly idempotent");
    CheckU32(gTraceCount, 0u, "register_all executes zero hooks");

    for (UINT32 i = 0u; i < DAGU_BOARD_INIT_HOOK_COUNT; ++i) {
        DaguInitRecord rec;
        memset(&rec, 0, sizeof(rec));
        Check(dagu_init_get_record(i, &rec), "get_record succeeds for registered slot");
        CheckStr(rec.name, kExpectedManifest[i].name, "manifest entry name matches");
        CheckU32((UINT32)rec.level, (UINT32)kExpectedManifest[i].level, "manifest entry level matches");
        CheckU32((UINT32)rec.priority, (UINT32)kExpectedManifest[i].priority,
                 "manifest entry priority matches");
        CheckU32(rec.flags, kExpectedManifest[i].flags, "manifest entry flags match");
        Check(rec.ran == FALSE ? TRUE : FALSE, "manifest entry starts pending");
        CheckU32(rec.run_seq, 0u, "manifest entry run_seq starts at 0");
    }
}

/* ============================================================================================
 * Test 2: Full Staged Cold-Boot Order (run_bsd -> run_peripherals -> display -> run_late_gpu)
 *         + Idempotency + Redlines A1, A2, A3, A5, R2, D8-3, D8-4
 * ============================================================================================ */

VOID TestStagedColdBootAndRedlines(VOID)
{
    dagu_init_reset_for_test();
    ResetTrace();

    const DaguBoardInitHooks hooks = MakeAllStubHooks();
    dagu_board_init_set_hooks_for_test(&hooks);

    /* Stage 1: bsd_init.c after vfsinit() (dagu-board-bsd-init.patch) calls run_bsd(). */
    dagu_board_init_run_bsd();
    CheckU32(gTraceCount, 6u, "run_bsd executes exactly L0..L3 (6 hooks)");
    CheckStr(gTrace[0], "hwmon", "D8-3: hwmon runs first in L0_CORE");
    CheckStr(gTrace[1], "dagutc", "L0 prio 20: dagutc registers dynamic trust cache sysctls");
    CheckStr(gTrace[2], "apps_smmu_adopt", "A5/R2: apps_smmu_adopt runs third in L1_SOC");
    CheckStr(gTrace[3], "ufs_storage", "L2_STORAGE: ufs_storage runs fourth");
    CheckStr(gTrace[4], "gpu_bringup", "L3_EARLY_SERVICES: gpu_bringup runs fifth (prio 10)");
    CheckStr(gTrace[5], "video", "L3_EARLY_SERVICES: video runs sixth (prio 20)");
    Check(dagu_init_has_run("ufs_storage"), "ufs_storage marked ran after run_bsd");
    Check(dagu_init_has_run("gpu_bringup"), "gpu_bringup marked ran after run_bsd");
    Check(dagu_init_has_run("video"), "video marked ran after run_bsd");
    for (UINT32 i = 6u; i < DAGU_BOARD_INIT_HOOK_COUNT; ++i) {
        Check(dagu_init_has_run(kExpectedManifest[i].name) == FALSE ? TRUE : FALSE,
              "L4/L6 hooks remain pending after run_bsd");
    }

    /* Idempotency of run_bsd() and compatibility of the older run_early() entry point. */
    dagu_board_init_run_bsd();
    CheckU32(gTraceCount, 6u, "second run_bsd() is a strict no-op");
    dagu_board_init_run_early();
    CheckU32(gTraceCount, 6u, "run_early() after run_bsd() is a strict no-op");

    /* Stage 2: DaguDisplayGlue daguDisplayLateProbeBody() calls dagu_board_init_run_peripherals().
     * L0..L3 are already ran, so this executes exactly the 12 L4 peripherals. */
    dagu_board_init_run_peripherals();
    CheckU32(gTraceCount, 18u, "run_peripherals after run_bsd skips L0..L3 and executes 12 L4 hooks");
    CheckStr(gTrace[6], "keystore", "run_peripherals starts L4 at keystore (L3 already done)");
    Check(dagu_init_has_run("gpu_late_start") == FALSE ? TRUE : FALSE,
          "A2: gpu_late_start stays pending during L4 peripherals");

    /* Idempotency of run_peripherals(). */
    dagu_board_init_run_peripherals();
    CheckU32(gTraceCount, 18u, "second run_peripherals() is a strict no-op");

    /* Display's own preModLoad/postModLoad staging occurs between L4 and L6. */
    Record("display_premodload");

    /* Stage 3: native_legacy_display_late_probe() epilogue calls dagu_board_init_run_late_gpu(). */
    dagu_board_init_run_late_gpu();
    CheckU32(gTraceCount, 20u, "run_late_gpu executes gpu_late_start after display preModLoad");
    Check(dagu_init_has_run("gpu_late_start"), "gpu_late_start marked ran after run_late_gpu");

    /* Idempotency across every entry point and dagu_init_run_all() after full boot. */
    dagu_board_init_run_bsd();
    dagu_board_init_run_early();
    dagu_board_init_run_peripherals();
    dagu_board_init_run_late_gpu();
    CheckU32(dagu_init_run_all(), 0u, "dagu_init_run_all() executes 0 hooks after staged boot");
    CheckU32(gTraceCount, 20u, "no hook ever executes twice across repeated calls");

    /* Exact sequence verification across all 20 trace positions. */
    static const CHAR8 *const kExpectedTrace[20] = {
        "hwmon",
        "dagutc",
        "apps_smmu_adopt",
        "ufs_storage",
        "gpu_bringup",
        "video",
        "keystore",
        "backlight",
        "usb_debug",
        "touch",
        "buttons",
        "sensors",
        "battery",
        "audio",
        "charging",
        "bluetooth",
        "wifi",
        "power_reset",
        "display_premodload",
        "gpu_late_start",
    };
    for (UINT32 i = 0u; i < 20u; ++i) {
        CheckStr(gTrace[i], kExpectedTrace[i], "exact cold-boot execution position matches");
    }

    /* Every one of the 19 board hooks ran exactly once and has monotonic run_seq 1..19. */
    for (UINT32 i = 0u; i < DAGU_BOARD_INIT_HOOK_COUNT; ++i) {
        CheckU32(TraceCountOf(kExpectedManifest[i].name), 1u, "hook ran exactly once");
        DaguInitRecord rec;
        memset(&rec, 0, sizeof(rec));
        Check(dagu_init_get_record(i, &rec), "get_record post-boot succeeds");
        Check(rec.ran, "record marked ran post-boot");
        CheckU32(rec.run_seq, i + 1u, "record run_seq is strictly monotonic 1..19");
    }

    /* Explicit Redline Assertions: D8-3, A5/R2, A3, A2, unified L0..L3 ordering. */
    const INT32 idxMon   = TraceIndexOf("hwmon");
    const INT32 idxDagutc = TraceIndexOf("dagutc");
    const INT32 idxSmmu  = TraceIndexOf("apps_smmu_adopt");
    const INT32 idxUfs   = TraceIndexOf("ufs_storage");
    const INT32 idxGpuB  = TraceIndexOf("gpu_bringup");
    const INT32 idxVid   = TraceIndexOf("video");
    const INT32 idxKey   = TraceIndexOf("keystore");
    const INT32 idxUsb   = TraceIndexOf("usb_debug");
    const INT32 idxSens  = TraceIndexOf("sensors");
    const INT32 idxBatt  = TraceIndexOf("battery");
    const INT32 idxAud   = TraceIndexOf("audio");
    const INT32 idxChg   = TraceIndexOf("charging");
    const INT32 idxWifi  = TraceIndexOf("wifi");
    const INT32 idxPwr   = TraceIndexOf("power_reset");
    const INT32 idxDisp  = TraceIndexOf("display_premodload");
    const INT32 idxGpu   = TraceIndexOf("gpu_late_start");

    Check((idxMon == 0 && idxMon < idxDagutc && idxDagutc < idxSmmu) ? TRUE : FALSE,
          "D8-3: hwmon (L0_CORE prio 10) then dagutc (prio 20) before apps_smmu_adopt and all services");
    Check((idxSmmu == 2 && idxSmmu < idxUfs && idxSmmu < idxUsb && idxSmmu < idxAud &&
           idxSmmu < idxWifi && idxSmmu < idxDisp && idxSmmu < idxGpu) ? TRUE : FALSE,
          "A5/R2: apps_smmu_adopt (L1_SOC) precedes every SMMU/DMA peripheral and display/GPU");
    Check((idxUfs == 3 && idxUfs < idxGpuB && idxGpuB < idxVid && idxVid < idxKey) ? TRUE : FALSE,
          "L2/L3: ufs_storage -> gpu_bringup -> video strictly precede every L4 peripheral");
    Check((idxSens > 0 && idxSens < idxBatt && idxBatt < idxChg) ? TRUE : FALSE,
          "A3/charging: sensors before battery, battery before charging (battery temp ready)");
    Check((idxSens < idxDisp && idxSens < idxGpu) ? TRUE : FALSE,
          "A3/A2: sensors executes serially before display staging and GPU late start");
    Check((idxGpu > idxDisp && idxGpu > idxPwr && idxGpu == 19) ? TRUE : FALSE,
          "A2: gpu_late_start executes strictly last after all display/sensor preModLoad");
}

/* ============================================================================================
 * Test 3: Standalone run_peripherals() Fallback (without prior run_bsd()/run_early())
 * ============================================================================================ */

VOID TestStandalonePeripheralsFallback(VOID)
{
    dagu_init_reset_for_test();
    ResetTrace();

    const DaguBoardInitHooks hooks = MakeAllStubHooks();
    dagu_board_init_set_hooks_for_test(&hooks);

    /* Even if run_bsd()/run_early() did not run, run_peripherals() still executes L0 -> L4. */
    dagu_board_init_run_peripherals();
    CheckU32(gTraceCount, 18u, "standalone run_peripherals runs L0..L3 + 12 L4 hooks");
    CheckStr(gTrace[0], "hwmon", "standalone run_peripherals still runs hwmon first");
    CheckStr(gTrace[1], "dagutc", "standalone run_peripherals runs dagutc second");
    CheckStr(gTrace[2], "apps_smmu_adopt", "standalone run_peripherals still runs apps_smmu_adopt third");
    CheckStr(gTrace[3], "ufs_storage", "standalone run_peripherals still runs L2 ufs_storage fourth");
    CheckStr(gTrace[4], "gpu_bringup", "standalone run_peripherals still runs L3 gpu_bringup fifth");
    CheckStr(gTrace[5], "video", "standalone run_peripherals still runs L3 video sixth");
    CheckStr(gTrace[6], "keystore", "standalone run_peripherals starts L4 at keystore");
    CheckStr(gTrace[17], "power_reset", "standalone run_peripherals ends L4 at power_reset");

    /* Late run_early() / run_bsd() are clean no-ops. */
    dagu_board_init_run_early();
    dagu_board_init_run_bsd();
    CheckU32(gTraceCount, 18u, "run_early()/run_bsd() after run_peripherals() are no-ops");

    /* Completing with run_late_gpu() runs gpu_late_start as #19. */
    dagu_board_init_run_late_gpu();
    CheckU32(gTraceCount, 19u, "run_late_gpu() appends gpu_late_start as final hook");
    CheckStr(gTrace[18], "gpu_late_start", "gpu_late_start runs at index 18");
}

/* ============================================================================================
 * Test 4: Optional Weak-Import Omission (Subset Archive Builds)
 * ============================================================================================ */

VOID TestOptionalWeakImportOmission(VOID)
{
    dagu_init_reset_for_test();
    ResetTrace();

    DaguBoardInitHooks hooks = MakeAllStubHooks();
    /* Drop optional archives: hwmon, dagutc, ufs_storage, gpu_bringup, video, sensors, battery,
     * audio, charging, bluetooth, wifi, gpu_late_start. */
    hooks.monitor        = nullptr;
    hooks.trust_cache    = nullptr;
    hooks.ufs_storage    = nullptr;
    hooks.gpu_bringup    = nullptr;
    hooks.video          = nullptr;
    hooks.sensors        = nullptr;
    hooks.battery        = nullptr;
    hooks.audio          = nullptr;
    hooks.charging       = nullptr;
    hooks.bluetooth      = nullptr;
    hooks.wifi           = nullptr;
    hooks.gpu_late_start = nullptr;
    dagu_board_init_set_hooks_for_test(&hooks);

    dagu_board_init_register_all();
    CheckU32(dagu_init_entry_count(), 7u,
             "dropped optional weak hooks are skipped cleanly without consuming table slots");

    dagu_board_init_run_bsd();
    CheckU32(gTraceCount, 1u,
             "run_bsd runs only present apps_smmu_adopt when L0/L2/L3 archives are absent");
    CheckStr(gTrace[0], "apps_smmu_adopt", "apps_smmu_adopt ran in subset build");

    dagu_board_init_run_peripherals();
    CheckU32(gTraceCount, 7u, "run_peripherals executes the 6 present L4 hooks in relative order");
    static const CHAR8 *const kSubsetExpected[7] = {
        "apps_smmu_adopt",
        "keystore",
        "backlight",
        "usb_debug",
        "touch",
        "buttons",
        "power_reset",
    };
    for (UINT32 i = 0u; i < 7u; ++i) {
        CheckStr(gTrace[i], kSubsetExpected[i], "subset relative order preserved");
    }

    dagu_board_init_run_late_gpu();
    CheckU32(gTraceCount, 7u, "run_late_gpu is a clean no-op when gpu_late_start archive is absent");
}

/* ============================================================================================
 * Test 5: Mandatory A5 Guard (apps_smmu_adopt is NOT optional) + Null Reset
 * ============================================================================================ */

VOID TestMandatoryAppsSmmuGuard(VOID)
{
    dagu_init_reset_for_test();
    ResetTrace();

    DaguBoardInitHooks hooks = MakeAllStubHooks();
    hooks.apps_smmu_adopt = nullptr;
    dagu_board_init_set_hooks_for_test(&hooks);

    dagu_board_init_register_all();
    /* hwmon (index 0) and dagutc (index 1, both optional) register, then apps_smmu_adopt
     * (index 2, DAGU_INIT_FLAG_NONE) rejects NULL. */
    CheckU32(dagu_init_entry_count(), 2u,
             "A5: NULL apps_smmu_adopt is rejected (mandatory, not DAGU_INIT_FLAG_OPTIONAL)");
    Check(dagu_init_has_run("apps_smmu_adopt") == FALSE ? TRUE : FALSE,
          "NULL apps_smmu_adopt is never marked ran");

    /* Passing NULL to dagu_board_init_set_hooks_for_test clears hooks safely. */
    dagu_init_reset_for_test();
    dagu_board_init_set_hooks_for_test(nullptr);
    dagu_board_init_register_all();
    CheckU32(dagu_init_entry_count(), 0u, "clearing hooks leaves zero registered entries");
}

/* ============================================================================================
 * Test 6: Re-entrant Call From Inside Running Hook (R4 TAS Lock Release)
 * ============================================================================================ */

VOID TestReentrantCallbackSafety(VOID)
{
    dagu_init_reset_for_test();
    ResetTrace();
    gReentrantOk = FALSE;

    DaguBoardInitHooks hooks = MakeAllStubHooks();
    hooks.sensors = StubSensorsReentrant;
    dagu_board_init_set_hooks_for_test(&hooks);

    dagu_board_init_run_bsd();
    dagu_board_init_run_peripherals();
    dagu_board_init_run_late_gpu();

    Check(gReentrantOk, "R4: re-entrant register_all/run_early/has_run inside L4 hook succeeds");
    CheckU32(gTraceCount, 19u, "re-entrant hook still executes every hook exactly once");
    for (UINT32 i = 0u; i < DAGU_BOARD_INIT_HOOK_COUNT; ++i) {
        CheckU32(TraceCountOf(kExpectedManifest[i].name), 1u,
                 "every hook ran exactly once under re-entrancy");
    }
}

} /* namespace */

int main(void)
{
    TestManifestMetadata();
    TestStagedColdBootAndRedlines();
    TestStandalonePeripheralsFallback();
    TestOptionalWeakImportOmission();
    TestMandatoryAppsSmmuGuard();
    TestReentrantCallbackSafety();

    if (gFailures != 0u) {
        printf("board_init_test: FAILED (%u failure(s) in %u checks)\n",
               (unsigned)gFailures, (unsigned)gChecks);
        return 1;
    }
    printf("board_init_test: PASS (%u checks)\n", (unsigned)gChecks);
    return 0;
}

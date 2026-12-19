// SPDX-License-Identifier: BSD-2-Clause-Patent
// Panel brightness service for Xiaomi Pad 5 Pro 12.4 (dagu, SM8250-AC).
// Started by DaguBacklightProbe.cpp when boot-arg `backlight=1` is present.
// Hardware I2C transfers (dual KTZ8866 on QUP wrap1 SE3/SE1) live in DualKtz8866.cpp.
//
// The class cannot be named AppleARMBacklight because AppleARMPlatform already
// defines that class; instead DaguBacklight answers AppleARMBacklight from
// getMetaClass() once published so CoreBrightness binds it as the built-in
// display backlight and backboardd's sandbox profile applies.
/* A kernel TU: IOKit/XNU headers first (they define BOOL/boolean_t and their own
 * width types), then the project headers, which reuse those names -- types.h's
 * BOOL is the C++ builtin and its UINT8..UINT64 / INT8..INT64 are the same
 * fixed-width types. */
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOPlatformExpert.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSSymbol.h>
#include <pexpert/pexpert.h>
#include "DualKtz8866.h"
#include "debug/DebugUtil.h"
#include "hwmonitor/HWMonitor.h"
/* OS-coupled sandbox policy (package/_SysHook): which processes may open this service is a
 * property of the OS profile, not of the panel. force-loaded into the kernel, so a strong
 * reference is always resolved. */
#include "core/SysHook/SysHook.h"

extern "C" volatile INT32 dagu_backlight_stats[8];

/* ---------------------------------------------------------------------------------------------
 * HWMonitor v3：`bl.*` 只读节点。
 *
 * 数据源是 `dagu_backlight_stats[8]`（本文件与 DaguBacklightProbe.cpp 共同写入的记账数组）：
 *   [0] 驱动阶段（4 = impersonated 跑通、2 = 服务已发布、负数 = 失败步骤）
 *   [2] 当前亮度等级
 * max 是面板驱动的固定上限（kMaxLevel）。注册之后 HUD / `hwmon.read` / `kern.hw_mon_read`
 * 都读同一批值，不需要新的 sysctl OID。
 * ------------------------------------------------------------------------------------------- */
namespace {

BOOL BlNodeLevel(VOID *, UINT64 *out)
{
    const INT32 level = __atomic_load_n(&dagu_backlight_stats[2], __ATOMIC_RELAXED);
    *out = (level > 0) ? static_cast<UINT64>(level) : 0u;
    return true;
}

BOOL BlNodeMax(VOID *, UINT64 *out)
{
    *out = 2047u; /* 面板固定的最大等级（kMaxLevel，见本文件下方 constexpr） */
    return true;
}

BOOL BlNodeStage(VOID *, UINT64 *out)
{
    const INT32 stage = __atomic_load_n(&dagu_backlight_stats[0], __ATOMIC_RELAXED);
    *out = static_cast<UINT64>(stage);
    return true;
}

}  // namespace

BOOL gBlMonNodesRegistered;

/* `disp.bl.level` 的写路径（v2.1 的第二个 RW 样板）：
 *   十进制 0..2047 -> dagu_bl_set_brightness()；超范围 -ERANGE，非法串 -EINVAL。
 * 锁外被调用（注册中心的纪律），所以这里可以直接走 I2C 写面板。 */
INT32 BlWriteLevel(VOID *, const CHAR8 *val, UINTN len)
{
    if (val == nullptr || len == 0u || len > 4u) return HW_MON_EINVAL;
    UINT32 level = 0u;
    for (UINTN i = 0; i < len; ++i) {
        if (val[i] < '0' || val[i] > '9') return HW_MON_EINVAL;
        level = level * 10u + static_cast<UINT32>(val[i] - '0');
    }
    if (level > 2047u) return HW_MON_ERANGE;
    if (!dagu_bl_set_brightness(level)) return HW_MON_EIO;
    __atomic_store_n(&dagu_backlight_stats[2], static_cast<INT32>(level), __ATOMIC_RELAXED);
    return HW_MON_OK;
}

static VOID RegisterBacklightMonitorNodes()
{
    if (gBlMonNodesRegistered) return;
    gBlMonNodesRegistered = true;

    struct Entry {
        const CHAR8 *path;
        const CHAR8 *unit;
        UINT32 level;
        HwMonReadU64Fn fn;
        HwMonWriteFn write;
        UINT8 perms;
    };
    /* 背光正式并入 disp 组：level 是唯一可写节点（RW/BASIC），max 也是 BASIC（静态常量 2047，
     * 零运行时开销，消费者要用它算亮度百分比），stage 是 DEBUG。 */
    const Entry nodes[] = {
        {"disp.bl.level", "", HW_MON_LVL_BASIC, &BlNodeLevel, &BlWriteLevel, HW_MON_PERM_RW},
        {"disp.bl.max", "", HW_MON_LVL_BASIC, &BlNodeMax, nullptr, HW_MON_PERM_R},
        {"disp.bl.stage", "", HW_MON_LVL_DEBUG, &BlNodeStage, nullptr, HW_MON_PERM_R},
    };
    for (UINTN i = 0; i < sizeof(nodes) / sizeof(nodes[0]); ++i) {
        HwMonNodeDesc desc{};
        desc.path = nodes[i].path;
        desc.group = "disp";
        desc.unit = nodes[i].unit;
        desc.kind = HW_MON_PULL;
        desc.level = nodes[i].level;
        desc.perms = nodes[i].perms;
        desc.read_u64_fn = nodes[i].fn;
        desc.write_fn = nodes[i].write;
        desc.read_fn = nullptr;
        desc.ctx = nullptr;
        (void)hw_mon_register(&desc);
    }
}

namespace {
constexpr UINT32 kMaxLevel = 2047;
constexpr UINT32 kFadeStepMs = 16;

/* pendingRequest / pendingLid words: bit 63 marks a live request, the rest is the
 * payload. A brightness request carries {level:16, fade_ms:16} as before; a lid
 * request carries only the closed flag. */
constexpr UINT64 kRequestValid = (UINT64)1u << 63;
constexpr UINT64 kRequestLidClosed = (UINT64)1u << 61;

/* Set from the sensors' lid poller thread, read and cleared on this service's
 * workLoop, next to every KTZ8866 transfer. */
volatile UINT32 gLidClosed = 0;
} // namespace

class DaguBacklight;

/* The one service instance, so dagu_backlight_lid() (called from the sensors'
 * lid poller thread) can reach its workLoop. Set once at start; drivers are
 * never torn down on this platform, so it is never cleared. Declared before the
 * class because startBacklight() installs it. */
static DaguBacklight *volatile gService = nullptr;
class DaguBacklight : public IOService {
    OSDeclareDefaultStructors(DaguBacklight)
private:
    IOWorkLoop *loop = nullptr;
    IOTimerEventSource *requestTimer = nullptr;
    IOTimerEventSource *fadeTimer = nullptr;

    UINT32 currentLevel = kMaxLevel / 2;
    /* Last level that was actually written to the panel (or remembered while the
     * lid was shut), used to bring the panel back after a level-0 screen-off. */
    UINT32 lastNonZeroLevel = kMaxLevel / 2;
    UINT32 fadeFrom = kMaxLevel / 2;
    UINT32 fadeTo = kMaxLevel / 2;
    UINT32 fadeElapsedMs = 0;
    UINT32 fadeDurationMs = 0;

    volatile UINT64 pendingRequest = 0;
    /* Lid changes get their own word: a brightness write must not swallow a lid
     * close, and a lid close must not swallow a brightness write. */
    volatile UINT64 pendingLid = 0;

    static inline const OSMetaClass *gAppleClass = nullptr;
    static inline bool gImpersonating = false;

    static const OSMetaClass *appleMetaClass(const OSMetaClassBase *) {
        return gAppleClass;
    }

    bool impersonate() {
        /* arm64 iPadOS 17.7.11 IOService has 168 vtable slots; 176 covers it safely. */
        enum { kSlots = 176, kGetMetaClass = 7 };
        const OSSymbol *name = OSSymbol::withCString("AppleARMBacklight");
        gAppleClass = name ? OSMetaClass::getMetaClassWithName(name) : nullptr;
        OSSafeReleaseNULL(name);
        if (!gAppleClass) return false;
#if __has_feature(ptrauth_calls)
        __atomic_store_n(&gImpersonating, true, __ATOMIC_RELEASE);
        return true;
#else
        UINTPTR *copy = static_cast<UINTPTR *>(IOMalloc(kSlots * sizeof(UINTPTR)));
        if (!copy) return false;
        memcpy(copy, *reinterpret_cast<UINTPTR **>(this), kSlots * sizeof(UINTPTR));
        copy[kGetMetaClass] = reinterpret_cast<UINTPTR>(&appleMetaClass);
        __asm__ volatile("dmb ish" ::: "memory");
        *reinterpret_cast<UINTPTR **>(this) = copy;
        return true;
#endif
    }

    /* iPadOS 17.7.11 CoreBrightness reads IODisplayParameters.brightness {min, max, value}
     * and drives level-mode brightness via {brightness, FadePeriod}. Do NOT publish
     * iPadOS 27 nits/calibration tables (BrightnessMilliNits / backlight-marketing-table),
     * which push CoreBrightness into an EDR path incompatible with legacy GOP scanout. */
    void publish(UINT32 lvl) {
        OSDictionary *parameters = OSDictionary::withCapacity(1);
        OSDictionary *brightness = OSDictionary::withCapacity(3);
        OSNumber *min = OSNumber::withNumber(0ull, 32);
        OSNumber *max = OSNumber::withNumber((UINT64)kMaxLevel, 32);
        OSNumber *cur = OSNumber::withNumber((UINT64)lvl, 32);
        if (parameters && brightness && min && max && cur) {
            brightness->setObject("min", min);
            brightness->setObject("max", max);
            brightness->setObject("value", cur);
            parameters->setObject("brightness", brightness);
            setProperty("IODisplayParameters", parameters);
        }
        OSSafeReleaseNULL(min);
        OSSafeReleaseNULL(max);
        OSSafeReleaseNULL(cur);
        OSSafeReleaseNULL(brightness);
        OSSafeReleaseNULL(parameters);
    }

    /* One KTZ8866 write, on this service's workLoop only. */
    bool program(UINT32 lvl) {
        if (lvl > kMaxLevel) lvl = kMaxLevel;
        if (dagu_bl_set_brightness(lvl)) {
            dagu_backlight_stats[2] = (INT32)lvl;
            __atomic_fetch_add(&dagu_backlight_stats[4], 1, __ATOMIC_RELAXED);
            return true;
        }
        __atomic_fetch_add(&dagu_backlight_stats[5], 1, __ATOMIC_RELAXED);
        return false;
    }

    /* A system level change. While the lid is shut the panel stays dark; the
     * request is still remembered so opening the lid restores the newest level. */
    void applyLevel(UINT32 lvl) {
        if (lvl > kMaxLevel) lvl = kMaxLevel;
        if (__atomic_load_n(&gLidClosed, __ATOMIC_ACQUIRE)) {
            currentLevel = lvl;
            if (lvl > 0) __atomic_store_n(&lastNonZeroLevel, lvl, __ATOMIC_RELEASE);
            return;
        }
        if (program(lvl)) {
            currentLevel = lvl;
            if (lvl > 0) __atomic_store_n(&lastNonZeroLevel, lvl, __ATOMIC_RELEASE);
        }
    }

    static void requestFired(OSObject *owner, IOTimerEventSource *) {
        static_cast<DaguBacklight *>(owner)->handleRequest();
    }

    static void fadeFired(OSObject *owner, IOTimerEventSource *) {
        static_cast<DaguBacklight *>(owner)->handleFadeStep();
    }

    void handleRequest() {
        /* Lid state first: it decides whether the brightness request below may
         * reach the panel. Both words are drained in one workLoop turn. */
        const UINT64 lid = __atomic_exchange_n(&pendingLid, 0ull, __ATOMIC_ACQ_REL);
        if (lid & kRequestValid) applyLid((lid & kRequestLidClosed) != 0ull);

        const UINT64 req = __atomic_exchange_n(&pendingRequest, 0ull, __ATOMIC_ACQ_REL);
        if (!(req & kRequestValid)) return;
        const UINT32 goal = (UINT32)((req >> 16) & 0xffffu);
        const UINT32 ms = (UINT32)(req & 0xffffu);
        fadeTimer->cancelTimeout();
        if (__atomic_load_n(&gLidClosed, __ATOMIC_ACQUIRE)) {
            /* The panel is dark behind a shut lid: remember the newest system
             * level, touch no hardware, and let the open transition restore it. */
            currentLevel = goal;
            if (goal > 0) __atomic_store_n(&lastNonZeroLevel, goal, __ATOMIC_RELEASE);
            return;
        }
        if (ms < kFadeStepMs || goal == currentLevel) {
            applyLevel(goal);
            return;
        }
        fadeFrom = currentLevel;
        fadeTo = goal;
        fadeElapsedMs = 0;
        fadeDurationMs = ms;
        fadeTimer->setTimeoutMS(kFadeStepMs);
    }

    void handleFadeStep() {
        if (__atomic_load_n(&gLidClosed, __ATOMIC_ACQUIRE)) {
            /* The lid shut mid-fade: the fade target is the level to restore. */
            currentLevel = fadeTo;
            if (fadeTo > 0) __atomic_store_n(&lastNonZeroLevel, fadeTo, __ATOMIC_RELEASE);
            return;
        }
        fadeElapsedMs += kFadeStepMs;
        if (fadeElapsedMs >= fadeDurationMs) {
            applyLevel(fadeTo);
            return;
        }
        const INT32 delta = (INT32)fadeTo - (INT32)fadeFrom;
        const UINT32 step = (UINT32)((INT32)fadeFrom + (delta * (INT32)fadeElapsedMs) / (INT32)fadeDurationMs);
        applyLevel(step);
        fadeTimer->setTimeoutMS(kFadeStepMs);
    }

public:
    /* Called from the display driver (slot 344 / slot 306 / setPowerState, any
     * thread): if the panel is blanked (level 0) and the lid is open, queue the
     * last non-zero level on this service's workLoop. No I2C here; the KTZ8866
     * write still happens in handleRequest() on the workLoop. Idempotent: a
     * currentLevel above 0, or a shut lid, makes it a no-op. */
    void postDisplayRestore() {
        if (requestTimer == nullptr) return;
        if (__atomic_load_n(&gLidClosed, __ATOMIC_ACQUIRE)) return;
        if (__atomic_load_n(&currentLevel, __ATOMIC_ACQUIRE) != 0u) return;
        const UINT32 restore = __atomic_load_n(&lastNonZeroLevel, __ATOMIC_ACQUIRE);
        if (restore == 0u || restore > kMaxLevel) return;
        __atomic_store_n(&pendingRequest,
                         kRequestValid | ((UINT64)restore << 16),
                         __ATOMIC_RELEASE);
        requestTimer->setTimeoutUS(1);
    }

    /* Posts a lid change to the workLoop. Called from the hall poller's thread;
     * the KTZ8866 transfer itself only ever happens on the workLoop. */
    void postLid(bool closed) {
        if (requestTimer == nullptr) return;
        __atomic_store_n(&pendingLid, kRequestValid | (closed ? kRequestLidClosed : (UINT64)0u),
                         __ATOMIC_RELEASE);
        requestTimer->setTimeoutUS(1);
    }

    /* Runs on the workLoop only, so SE1/SE3 never race between the lid and the
     * CoreBrightness writes. */
    void applyLid(bool closed) {
        __atomic_store_n(&gLidClosed, closed ? 1u : 0u, __ATOMIC_RELEASE);
        fadeTimer->cancelTimeout();
        if (closed) {
            /* Panel dark now; currentLevel keeps the user's level untouched. */
            program(0u);
            LOG_DEBUG(TAG_DISPLAY, DISP_BL, "lid closed: panel off, level kept %u\n", currentLevel);
        } else {
            program(currentLevel);
            if (currentLevel > 0) __atomic_store_n(&lastNonZeroLevel, currentLevel, __ATOMIC_RELEASE);
            LOG_DEBUG(TAG_DISPLAY, DISP_BL, "lid open: level restored %u\n", currentLevel);
        }
    }

    bool startBacklight() {
        loop = IOWorkLoop::workLoop();
        requestTimer = IOTimerEventSource::timerEventSource(this, &DaguBacklight::requestFired);
        fadeTimer = IOTimerEventSource::timerEventSource(this, &DaguBacklight::fadeFired);
        if (!loop || !requestTimer || !fadeTimer) return false;
        if (loop->addEventSource(requestTimer) || loop->addEventSource(fadeTimer)) return false;

        UINT32 initLevel = dagu_bl_get_brightness();
        if (initLevel == 0 || initLevel > kMaxLevel) initLevel = kMaxLevel / 2;
        currentLevel = fadeFrom = fadeTo = initLevel;
        lastNonZeroLevel = initLevel;

        UINT32 control = 1;
        PE_parse_boot_argn("backlight-control", &control, sizeof control);
        bool impersonated = false;
        if (control == 1 && impersonate()) {
            impersonated = true;
            const CHAR8 *sandboxClients = dagu_syshook_sandbox_clients(SYSHOOK_ROLE_BACKLIGHT);
            if (sandboxClients != nullptr) {
                setProperty("NativeSandboxGrantProcess", sandboxClients);
            }
            setProperty("backlight-control", true);
        }
        publish(currentLevel);
        registerService();
        dagu_backlight_stats[0] = impersonated ? 4 : 3;
        dagu_backlight_stats[2] = (INT32)currentLevel;
        LOG_INFO(TAG_DISPLAY, DISP_BL, "service published (stage=%d level=%u)\n",
                 (INT32)dagu_backlight_stats[0], currentLevel);
        gService = this;
        /* A lid that shut while the service was starting must not light up. */
        if (__atomic_load_n(&gLidClosed, __ATOMIC_ACQUIRE)) program(0u);
        return true;
    }

    IOReturn setProperties(OSObject *properties) override {
        OSDictionary *dictionary = OSDynamicCast(OSDictionary, properties);
        if (!dictionary) return kIOReturnBadArgument;

        UINT32 goal = currentLevel;
        UINT64 milliseconds = 0;
        /* iPadOS 17.7.11 drives level-mode brightness via {brightness, FadePeriod} and also
         * emits a dummy uncalibrated brightness-nits=0 at boot; ignore brightness-nits. */
        if (OSNumber *brightness = OSDynamicCast(OSNumber, dictionary->getObject("brightness"))) {
            OSNumber *fadePeriod = OSDynamicCast(OSNumber, dictionary->getObject("FadePeriod"));
            const INT32 requested = (INT32)brightness->unsigned32BitValue();
            goal = requested < 0 ? 0 : ((UINT32)requested > kMaxLevel ? kMaxLevel : (UINT32)requested);
            milliseconds = fadePeriod ? ((UINT64)fadePeriod->unsigned32BitValue() * 1000u) >> 16 : 0;
            if (milliseconds > 5000) milliseconds = 5000;
        } else {
            return kIOReturnSuccess;
        }

        const INT32 reqCount = __atomic_add_fetch(&dagu_backlight_stats[1], 1, __ATOMIC_RELAXED);
        if (reqCount <= 8 || (reqCount % 64) == 0) {
            LOG_DEBUG(TAG_DISPLAY, DISP_BL, "setProperties #%d goal=%u fade_ms=%llu\n",
                      (INT32)reqCount, goal, (unsigned long long)milliseconds);
        }
        __atomic_store_n(&pendingRequest,
                         (1ull << 63) | ((UINT64)goal << 16) | (milliseconds & 0xffffu),
                         __ATOMIC_RELEASE);
        requestTimer->setTimeoutUS(1);
        publish(goal);
        return kIOReturnSuccess;
    }
};

#if __has_feature(ptrauth_calls)
DaguBacklight::MetaClass DaguBacklight::gMetaClass;
const OSMetaClass * const DaguBacklight::metaClass = &DaguBacklight::gMetaClass;
const OSMetaClass * const DaguBacklight::superClass = &IOService::gMetaClass;
DaguBacklight::DaguBacklight(const OSMetaClass *meta) : IOService(meta) {}
DaguBacklight::~DaguBacklight() {}
const OSMetaClass *DaguBacklight::getMetaClass() const {
    return __atomic_load_n(&gImpersonating, __ATOMIC_ACQUIRE) && gAppleClass ? gAppleClass : &gMetaClass;
}
OSMetaClassConstructorInit(DaguBacklight, IOService, )
OSDefineDefaultStructors(DaguBacklight, IOService)
#else
OSDefineMetaClassAndStructors(DaguBacklight, IOService)
#endif

/* Display power/enable hook for NativeLegacyDisplay (slot 344, slot 306 enable,
 * and setPowerState power-up): bring the panel back after a level-0 screen-off
 * by queueing the last non-zero level on DaguBacklight's workLoop. Safe to call
 * from any thread and before the backlight service exists (no-op). */
extern "C" void dagu_backlight_display_restore(void)
{
    DaguBacklight *service = __atomic_load_n(&gService, __ATOMIC_ACQUIRE);
    if (service != nullptr) service->postDisplayRestore();
}

/* Lid hook for the sensors hub (package/Sensors/hub/DaguLidClamshell.cpp).
 * Called from the hall poller's thread: only a flag and a one-shot workLoop wake
 * happen here, the KTZ8866 writes stay on this service's workLoop, so the lid and
 * CoreBrightness can never race on SE1/SE3. Closing is effective immediately (a
 * 1 us timer), the panel must go dark before the lid finishes travelling. */
extern "C" VOID dagu_backlight_lid(BOOL closed)
{
    const UINT32 want = closed ? 1u : 0u;
    DaguBacklight *service = __atomic_load_n(&gService, __ATOMIC_ACQUIRE);
    if (service != nullptr) {
        service->postLid(want != 0u);
        return;
    }
    /* No service yet (backlight=0, or its init failed): still remember the state,
     * so a later start cannot light the panel behind a shut lid. */
    __atomic_store_n(&gLidClosed, want, __ATOMIC_RELEASE);
    LOG_DEBUG(TAG_DISPLAY, DISP_BL, "lid %s before the service started\n", closed ? "closed" : "opened");
}

extern "C" void dagu_backlight_start(void) {
    /* Backlight is TAG_DISPLAY::DISP_BL. Only this module's sub-bit is turned on for I/W/E, by
     * reading GetMask back first: DaguDisplayGlue sets the DISP_GOP/SWAP/VSYNC/SURF/PAINT bits
     * and whichever runs first must not clobber the other's mask. */
    {
        constexpr UINT64 kOwn = DEBUGUTIL_SUB_BIT(DISP_BL);
        constexpr UINT32 kLevels = MASK_I | MASK_W | MASK_E;
        for (UINT32 lvl = LVL_V; lvl < LVL_COUNT; lvl++) {
            if ((kLevels & (1u << lvl)) == 0u) continue;
            const LevelIdx level = static_cast<LevelIdx>(lvl);
            DebugUtil::SetMask(TAG_DISPLAY, level, DebugUtil::GetMask(TAG_DISPLAY, level) | kOwn);
        }
        DebugUtil::ApplyBootArgs(TAG_DISPLAY, MASK_ALL);
    }
    if (!dagu_bl_init()) {
        dagu_backlight_stats[0] = -2;
        LOG_ERROR(TAG_DISPLAY, DISP_BL, "dagu_bl_init failed; service not published\n");
        return;
    }
    dagu_backlight_stats[0] = 2;
    RegisterBacklightMonitorNodes();
    DaguBacklight *backlight = OSTypeAlloc(DaguBacklight);
    if (!backlight || !backlight->init() || !backlight->attach(IOService::getPlatform()) || !backlight->startBacklight()) {
        if (backlight) backlight->release();
        dagu_backlight_stats[0] = -3;
        LOG_ERROR(TAG_DISPLAY, DISP_BL, "service start failed (init=%u attach=1 start=0)\n",
                  (UINT32)(backlight != nullptr));
        return;
    }
    backlight->release();
}

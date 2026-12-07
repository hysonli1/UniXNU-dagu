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
#include "DebugUtil/DebugUtil.h"

extern "C" volatile INT32 dagu_backlight_stats[8];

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
            return;
        }
        if (program(lvl)) currentLevel = lvl;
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

        UINT32 control = 1;
        PE_parse_boot_argn("backlight-control", &control, sizeof control);
        bool impersonated = false;
        if (control == 1 && impersonate()) {
            impersonated = true;
            setProperty("NativeSandboxGrantProcess", "backboardd");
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

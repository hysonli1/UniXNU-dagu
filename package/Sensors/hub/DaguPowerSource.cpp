// SPDX-License-Identifier: BSD-2-Clause-Patent
// The battery the UI sees: dagu's fuel gauge + qpnp-smb5 charger as one IOPMPowerSource.
//
// This is the only place in the sensor hub that touches pwr_mgt. Everything below follows the 21H461
// contract proven on the J716F (same XNU, same IOPMPowerSource ABI):
// refs/other/SM8150_UniXNU-j716f-Denis0x00/package/power/J716fBattery.cpp.
//
// The one rule that matters: publish late, once, with real data.
//   - start() attaches to the PM root domain but does NOT registerService(). An IOPMPowerSource that is
//     registered before it has a capacity makes springboard draw 0% and keep it until the next update;
//     there is no "unknown" state to draw instead.
//   - the probe calls dagu_power_source_publish() once per poll cycle, after its own fuel and PMIC
//     polls. The hub never calls it (the hub only prints ps= from match_status): one caller, one
//     publish path. The first call that carries a valid fuel sample fills the typed setters and
//     the AppleRaw*/Temperature/FullyCharged keys, registers the service synchronously, checks
//     serviceMatching("IOPMPowerSource") and logs one line.
//   - after that, a temporarily invalid fuel sample keeps the last real capacity instead of falling back
//     to 0%: the charger (which usually answers before the gauge) still updates adapter and charging
//     state, and the pack's last measured percentage remains truthful for a few seconds.
//
// Registration: this object keeps its own __DATA,__mod_init_func entry. IOPMPowerSource is built into
// __kernel__ and this class is registered during XNU's single-threaded early boot, right after it (the
// DaguGpuBringUpService path); scripts/dagu/dagu-sensors.py only asserts that the slot is there. There is
// no preModLoad/postModLoad window and no runtime metaclass staging: doing that from a kernel thread is an
// AB-BA deadlock against OSKext::load() (sStalledClassesLock vs sKextLock). The state is POD; the only
// non-trivial initializer in this object is the metaclass registration XNU runs from that slot.
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/IOPMPowerSource.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <libkern/OSReturn.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSymbol.h>

#include "types.h"
#include "DebugUtil/DebugUtil.h"
#include "DaguSensorTypes.h"
#include "DaguPowerSource.h"

namespace {

/* IOPMPrivate.h carries these two; the board repeats them so the archive does not depend on a private
 * header. The values are what 21H461's IOPMrootDomain::receivePowerNotification() decodes. */
constexpr UINT32 kDaguIOPMSetACAdaptorConnected = (1u << 18);
constexpr UINT32 kDaguIOPMSetValue = (1u << 16);
/* IOPM.h's "no estimate": 0xFFFF minutes (kIOPMUnknown), which is what an unsupported gauge reports. */
constexpr INT32 kUnknownMinutes = 0xFFFF;

/* The instance, retained for the boot, and the published state. gStartState keeps start() idempotent:
 * 0 = not tried, 1 = in flight, 2 = started, 3 = failed (final: a missing metaclass is not retried, the
 * hub would otherwise re-check it on every cycle). */
DaguPowerSource *gSource = nullptr;
volatile INT32 gMatchStatus = 0;
volatile UINT32 gStartState = 0;

/* Keys for the two properties IOPMPowerSource has no typed setter for. The *values* live in the instance
 * (fTransport = "Internal", fType = "InternalBattery"); the keys have no member slot of their own, so they
 * sit here in BSS: zero-initialised, no static constructor. Created in start(), released in stop(). */
const OSSymbol *gTransportKey = nullptr;
const OSSymbol *gTypeKey = nullptr;

/* The class must already be registered: XNU ran this object's __mod_init_func slot at early boot. This is a
 * read-only probe of the metaclass table -- it never loads, stages or registers anything at runtime. */
BOOL ensureMetaclass(VOID)
{
    const OSSymbol *name = OSSymbol::withCString("DaguPowerSource");
    if (name == nullptr) {
        LOG_ERROR(TAG_SENSOR, SENSOR_HUB, "metaclass name allocation failed\n");
        return FALSE;
    }
    const BOOL present = OSMetaClass::getMetaClassWithName(name) != nullptr;
    name->release();
    if (!present) {
        LOG_ERROR(TAG_SENSOR, SENSOR_HUB,
                  "DaguPowerSource metaclass missing; its __mod_init_func registration did not run\n");
        return FALSE;
    }
    return TRUE;
}

/* Is our instance the one the registry hands out for class IOPMPowerSource? 1 = yes, 2 = a different
 * instance answered first, 0 = nothing matched. The same check J716fBattery used to prove the 21H461
 * contract; the hub prints it as ps_match. */
INT32 verifyMatch(IOService *source)
{
    OSDictionary *matching = IOService::serviceMatching("IOPMPowerSource");
    IOService *found = matching != nullptr ? IOService::copyMatchingService(matching) : nullptr;
    const INT32 result = (found == source) ? 1 : ((found != nullptr) ? 2 : 0);
    if (found != nullptr) {
        found->release();
    }
    if (matching != nullptr) {
        matching->release();
    }
    return result;
}

/* Only this sub-module's bits, read back first: the hub's probe and the other collectors own the rest of
 * TAG_SENSOR and must keep whatever mask they set. */
VOID openLogMasks(VOID)
{
    constexpr UINT64 kOwn = DEBUGUTIL_SUB_BIT(SENSOR_HUB);
    constexpr UINT32 kLevels = MASK_I | MASK_W | MASK_E;
    for (UINT32 lvl = LVL_V; lvl < LVL_COUNT; lvl++) {
        if ((kLevels & (1u << lvl)) == 0u) {
            continue;
        }
        const LevelIdx level = static_cast<LevelIdx>(lvl);
        DebugUtil::SetMask(TAG_SENSOR, level, DebugUtil::GetMask(TAG_SENSOR, level) | kOwn);
    }
    DebugUtil::ApplyBootArgs(TAG_SENSOR, MASK_ALL);
}

} // namespace

OSDefineMetaClassAndStructors(DaguPowerSource, IOPMPowerSource)

bool DaguPowerSource::start(IOService *provider)
{
    if (!IOPMPowerSource::start(provider)) {
        return false;
    }

    /* The keys that IOPMPowerSource has no typed setter for. All of them are created here so update()
     * never has to allocate on the poll path, and a failure is a start failure: a half-populated source
     * would look like a battery without a design capacity. */
    fFullyCharged = OSSymbol::withCString("FullyCharged");
    fTemperature = OSSymbol::withCString("Temperature");
    fInstantAmperage = OSSymbol::withCString("InstantAmperage");
    fRawCurrentCapacity = OSSymbol::withCString("AppleRawCurrentCapacity");
    fRawMaxCapacity = OSSymbol::withCString("AppleRawMaxCapacity");
    fNominalChargeCapacity = OSSymbol::withCString("NominalChargeCapacity");
    fDesignCapacity = OSSymbol::withCString("DesignCapacity");
    fRawExternalConnected = OSSymbol::withCString("AppleRawExternalConnected");
    /* Values, not keys: "Transport" -> "Internal" and "Type" -> "InternalBattery" is what powerd reads. */
    fTransport = OSSymbol::withCString("Internal");
    fType = OSSymbol::withCString("InternalBattery");
    gTransportKey = OSSymbol::withCString("Transport");
    gTypeKey = OSSymbol::withCString("Type");

    if (fFullyCharged == nullptr || fTemperature == nullptr || fInstantAmperage == nullptr ||
        fRawCurrentCapacity == nullptr || fRawMaxCapacity == nullptr ||
        fNominalChargeCapacity == nullptr || fDesignCapacity == nullptr ||
        fRawExternalConnected == nullptr || fTransport == nullptr || fType == nullptr ||
        gTransportKey == nullptr || gTypeKey == nullptr) {
        LOG_ERROR(TAG_SENSOR, SENSOR_HUB, "power source property symbols unavailable\n");
        return false;
    }

    LOG_DEBUG(TAG_SENSOR, SENSOR_HUB, "DaguPowerSource::start(provider=%s)\n",
              provider != nullptr && provider->getName() != nullptr ? provider->getName() : "-");
    return true;
}

void DaguPowerSource::stop(IOService *provider)
{
    OSSafeReleaseNULL(fFullyCharged);
    OSSafeReleaseNULL(fTemperature);
    OSSafeReleaseNULL(fInstantAmperage);
    OSSafeReleaseNULL(fRawCurrentCapacity);
    OSSafeReleaseNULL(fRawMaxCapacity);
    OSSafeReleaseNULL(fNominalChargeCapacity);
    OSSafeReleaseNULL(fDesignCapacity);
    OSSafeReleaseNULL(fRawExternalConnected);
    OSSafeReleaseNULL(fTransport);
    OSSafeReleaseNULL(fType);
    OSSafeReleaseNULL(gTransportKey);
    OSSafeReleaseNULL(gTypeKey);
    IOPMPowerSource::stop(provider);
}

void DaguPowerSource::setNumber(const OSSymbol *key, INT64 value)
{
    if (key == nullptr) {
        return;
    }
    OSNumber *number = OSNumber::withNumber((UINT64)value, 32);
    if (number == nullptr) {
        return;
    }
    setPSProperty(key, number);
    number->release();
}

void DaguPowerSource::update(const DaguFuelSample *fuel, const DaguPmicSample *pmic)
{
    const BOOL fuelValid = (fuel != nullptr) && fuel->valid;
    const BOOL pmicValid = (pmic != nullptr) && pmic->valid;

    /* Publish gate: no capacity, no battery. Registering earlier would make the menu bar draw 0% and
     * keep it, so the source stays invisible until the gauge has answered once. */
    if (!fuelValid && !fPublished) {
        LOG_VERBOSE(TAG_SENSOR, SENSOR_HUB, "no fuel sample yet; power source stays unpublished\n");
        return;
    }

    /* Adapter presence is the charger's answer when it has one; without a charger sample keep the last
     * known state rather than claiming the cable was pulled out on every bus glitch. */
    const BOOL external = pmicValid ? pmic->usbinPresent : fExternal;
    const BOOL charging = pmicValid && pmic->isCharging;
    const BOOL full = pmicValid && pmic->isFull;

    if (fuelValid) {
        fCapacity = fuel->rsocPct > 100u ? 100u : fuel->rsocPct;
    }

    setBatteryInstalled(true);
    setExternalConnected(external);
    setExternalChargeCapable(external);
    setIsCharging(charging);
    setCurrentCapacity(fCapacity);
    setMaxCapacity(100u);
    setAtWarnLevel(fCapacity <= 20u);
    setAtCriticalLevel(fCapacity <= 5u);

    if (fuelValid) {
        setVoltage(fuel->voltageMv);
        setAmperage(fuel->currentMa);
        setCycleCount(fuel->cycleCount);
        /* Temperature is centi-degC in the PM dictionary; the gauge reports 0.1 degC. Signed, so a sub-zero
         * pack keeps its sign instead of wrapping to a huge positive. */
        setNumber(fTemperature, (INT64)fuel->tempDeciC * 10);
        setNumber(fInstantAmperage, fuel->currentMa);
        setNumber(fRawCurrentCapacity, fuel->remMah);
        setNumber(fRawMaxCapacity, fuel->fccMah);
        setNumber(fNominalChargeCapacity, fuel->fccMah);
        setNumber(fDesignCapacity, fuel->designMah);
    }

    /* The gauge's own estimate when it has one (0xFFFF means "not estimated"); otherwise report unknown
     * rather than inventing a number from a current reading that moves every second. */
    INT32 minutes = kUnknownMinutes;
    if (fuelValid) {
        const UINT16 estimate = charging ? fuel->ttfMin : fuel->tteMin;
        if (estimate != 0u && estimate != 0xFFFFu) {
            minutes = (INT32)estimate;
        }
    }
    setTimeRemaining(minutes);

    setNumber(fFullyCharged, (full || (external && fCapacity >= 100u)) ? 1 : 0);
    setNumber(fRawExternalConnected, external ? 1 : 0);

    /* Transport/Type identify the pack to powerd: "Transport" -> "Internal" and
     * "Type" -> "InternalBattery". The keys are their own symbols (published under the value was the D5 bug);
     * OSSymbol is the only string-like object this path may hand to setPSProperty (21H461 reads them as
     * symbols), and both key and value are cached so update() never allocates them. */
    if (gTransportKey != nullptr && fTransport != nullptr) {
        setPSProperty(gTransportKey, const_cast<OSSymbol *>(fTransport));
    }
    if (gTypeKey != nullptr && fType != nullptr) {
        setPSProperty(gTypeKey, const_cast<OSSymbol *>(fType));
    }

    if (!fPublished) {
        fPublished = true;
        /* Synchronous: this thread has to observe the match result (and the hub's one INFO line) before the
         * next publish cycle, and there is nothing else to do while the match runs. Returns void in this
         * XNU; the match check below is what proves the publication actually happened. */
        registerService(kIOServiceSynchronous);
        const INT32 match = verifyMatch(this);
        __atomic_store_n(&gMatchStatus, match, __ATOMIC_RELEASE);
        LOG_INFO(TAG_SENSOR, SENSOR_HUB,
                 "IOPMPowerSource published: %u%% %umV %dmA%s%s match=%d\n", fCapacity,
                 (UINT32)(fuelValid ? fuel->voltageMv : 0u), fuelValid ? fuel->currentMa : 0,
                 charging ? " chg" : "", external ? " ext" : "", match);
    }

    updateStatus();

    /* Only a real change: IOPMrootDomain reacts to the AC-adaptor *transition*, and telling it "connected"
     * for the state the machine booted in looks like a cable that was just plugged in. */
    if (!fHasExternal || fExternal != external) {
        IOPMrootDomain *domain = IOService::getPMRootDomain();
        if (domain != nullptr) {
            domain->receivePowerNotification(kDaguIOPMSetACAdaptorConnected |
                                             (external ? kDaguIOPMSetValue : 0u));
        }
        fHasExternal = true;
        fExternal = external;
    }
}

extern "C" BOOL dagu_power_source_start(VOID)
{
    const UINT32 state = __atomic_load_n(&gStartState, __ATOMIC_ACQUIRE);
    if (state == 2u) {
        return TRUE;
    }
    if (__atomic_exchange_n(&gStartState, 1u, __ATOMIC_ACQ_REL) != 0u) {
        /* Either another thread is already staging (report the eventual result) or staging failed. */
        return __atomic_load_n(&gStartState, __ATOMIC_ACQUIRE) == 2u;
    }

    openLogMasks();

    if (!ensureMetaclass()) {
        __atomic_store_n(&gMatchStatus, -1, __ATOMIC_RELEASE);
        __atomic_store_n(&gStartState, 3u, __ATOMIC_RELEASE);
        return FALSE;
    }

    DaguPowerSource *source = new DaguPowerSource;
    if (source == nullptr) {
        LOG_ERROR(TAG_SENSOR, SENSOR_HUB, "instance allocation failed\n");
        __atomic_store_n(&gMatchStatus, -2, __ATOMIC_RELEASE);
        __atomic_store_n(&gStartState, 3u, __ATOMIC_RELEASE);
        return FALSE;
    }
    if (!source->init()) {
        source->release();
        __atomic_store_n(&gMatchStatus, -2, __ATOMIC_RELEASE);
        __atomic_store_n(&gStartState, 3u, __ATOMIC_RELEASE);
        return FALSE;
    }
    source->setName("DaguBattery");

    IOService *domain = IOService::getPMRootDomain();
    if (domain == nullptr) {
        LOG_ERROR(TAG_SENSOR, SENSOR_HUB, "PM root domain missing\n");
        source->release();
        __atomic_store_n(&gMatchStatus, -3, __ATOMIC_RELEASE);
        __atomic_store_n(&gStartState, 3u, __ATOMIC_RELEASE);
        return FALSE;
    }
    const BOOL attached = source->attach(domain);
    if (!attached || !source->start(domain)) {
        LOG_ERROR(TAG_SENSOR, SENSOR_HUB, "attach/start failed (attach=%u)\n", attached ? 1u : 0u);
        if (attached) {
            source->detach(domain);
        }
        source->release();
        __atomic_store_n(&gMatchStatus, -4, __ATOMIC_RELEASE);
        __atomic_store_n(&gStartState, 3u, __ATOMIC_RELEASE);
        return FALSE;
    }

    /* Held for the boot, not registered: update() publishes when it has a real capacity. */
    source->retain();
    __atomic_store_n(&gSource, source, __ATOMIC_RELEASE);
    __atomic_store_n(&gStartState, 2u, __ATOMIC_RELEASE);
    LOG_DEBUG(TAG_SENSOR, SENSOR_HUB,
              "DaguPowerSource attached to the PM root domain, publication deferred to first fuel sample\n");
    return TRUE;
}

extern "C" VOID dagu_power_source_publish(const DaguFuelSample *fuel, const DaguPmicSample *pmic)
{
    DaguPowerSource *source = __atomic_load_n(&gSource, __ATOMIC_ACQUIRE);
    if (source == nullptr) {
        /* The hub may call publish before any probe called start(): create on demand, once. */
        if (!dagu_power_source_start()) {
            return;
        }
        source = __atomic_load_n(&gSource, __ATOMIC_ACQUIRE);
        if (source == nullptr) {
            return;
        }
    }
    source->update(fuel, pmic);
}

extern "C" INT32 dagu_power_source_match_status(VOID)
{
    return __atomic_load_n(&gMatchStatus, __ATOMIC_ACQUIRE);
}

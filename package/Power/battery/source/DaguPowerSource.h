/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* The battery the UI sees: dagu's fuel gauge (package/Power/battery/fuel, BQ27Z561 pair) and the qpnp-smb5
 * charger (package/Power/battery/pmic/DaguPmicPower.cpp) merged into one IOPMPowerSource subclass.
 *
 * IOPMPowerSource is the object the power manager (IOPMrootDomain / powerd / the menu bar) reads
 * capacity, charging state and adapter presence from, so this is the only place in package/Power that
 * talks to pwr_mgt. The shape below is the 21H461 contract proven by
 * refs/other/SM8150_UniXNU-j716f-Denis0x00/package/power/J716fBattery.cpp: the instance is attached to
 * IOPMrootDomain but deliberately NOT registered until the first real fuel sample arrives. Registering
 * early would let the power manager read an empty/default properties dictionary and publish 0% to the
 * status bar; there is no way to take that back once springboard has drawn it.
 *
 * Publication order per cycle:
 *   setters -> typed setPSProperty values -> registerService (first publish only) -> updateStatus ->
 *   adapter notification on a change.
 *
 * DaguPowerSource.cpp is linked as a normal kernel object with its __DATA,__mod_init_func
 * intact so its OSMetaClass registers during early single-threaded boot (IOPMPowerSource lives
 * in __kernel__, so late preModLoad registration must NOT be used). */
#ifndef DAGU_POWER_SOURCE_H
#define DAGU_POWER_SOURCE_H

#include "types.h"
#include "DaguBatteryTypes.h"

#if defined(__cplusplus)

#include <IOKit/IOService.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/IOPMPowerSource.h>
#include <IOKit/pwr_mgt/RootDomain.h>

/* One IOPMPowerSource for the tablet's single battery (the 1S2P pack reads as one cell).
 *
 * `update()` is called on DaguBatteryHub's collection thread with the latest samples; it is the only entry
 * point that touches the properties dictionary. A missing or invalid fuel sample never produces fake
 * capacity: before the first good one nothing is published at all, and after it the last real capacity
 * is kept while the charger (which usually answers first) still drives the adapter/charging state. */
class DaguPowerSource : public IOPMPowerSource
{
    OSDeclareDefaultStructors(DaguPowerSource)

public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;

    /* Merge one fuel-gauge sample and one charger sample into the published power source. Either may be
     * null/invalid; see the class comment for what that means. Never called before start(). */
    void update(const DaguFuelSample *fuel, const DaguPmicSample *pmic);

private:
    void setNumber(const OSSymbol *key, INT64 value);

    /* The extra keys IOPMPowerSource does not have typed setters for. Created in start(), released in
     * stop(); null on a partially failed start, which bails out instead of publishing. */
    const OSSymbol *fFullyCharged = nullptr;
    const OSSymbol *fTemperature = nullptr;
    const OSSymbol *fInstantAmperage = nullptr;
    const OSSymbol *fRawCurrentCapacity = nullptr;
    const OSSymbol *fRawMaxCapacity = nullptr;
    const OSSymbol *fNominalChargeCapacity = nullptr;
    const OSSymbol *fDesignCapacity = nullptr;
    const OSSymbol *fRawExternalConnected = nullptr;
    const OSSymbol *fTransport = nullptr;
    const OSSymbol *fType = nullptr;

    bool fPublished = false;    /* registerService(kIOServiceSynchronous) has run */
    bool fHasExternal = false;  /* fExternal has been told to the root domain at least once */
    bool fExternal = false;     /* last known adapter presence */
    UINT32 fCapacity = 0u;      /* last real state-of-charge, 0..100 */
};

extern "C" {
#endif /* __cplusplus */

/* Creates and starts the power source (attach to the PM root domain + start), but does not publish it:
 * the first publish happens from dagu_power_source_publish() once a real fuel sample exists. Idempotent
 * and safe to call from the hub thread. It does NOT touch the metaclass at runtime: the class is
 * registered by its own __DATA,__mod_init_func slot during single-threaded early boot, so this function
 * only reads that table back (ensureMetaclass()). FALSE only when the class or the root domain is
 * missing. */
BOOL dagu_power_source_start(VOID);

/* Publish one cycle. Requires a valid fuel sample for the first publish (no fake capacity); after that a
 * temporarily invalid sample keeps the last capacity while the charger still updates adapter/charging
 * state. Starts the service on demand if start() was not called first. */
VOID dagu_power_source_publish(const DaguFuelSample *fuel, const DaguPmicSample *pmic);

/* Result of the boot-time `serviceMatching("IOPMPowerSource")` check: 1 = our instance is the one the
 * registry matches, 2 = a different instance was found, 0 = nothing matched, <0 = never published or the
 * metaclass was missing. Read by the hub's status line; monotonic once published. */
INT32 dagu_power_source_match_status(VOID);

#if defined(__cplusplus)
}
#endif

#endif /* DAGU_POWER_SOURCE_H */

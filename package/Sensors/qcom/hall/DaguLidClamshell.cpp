// SPDX-License-Identifier: BSD-2-Clause-Patent
// Lid/clamshell policy for dagu (Xiaomi Pad 6, SM8250-AC).
//
// The hall switch itself (TLMM 110 = lid, TLMM 121 = tablet, both active low,
// both read and debounced by package/Sensors/qcom/hall/DaguHall.cpp) produces
// DaguHallSample; this file owns what the rest of the system sees:
//
//   1. dagu_sensors_lid_closed, one published cell that Touch/Display will read
//      later instead of re-reading the pins or calling in here;
//   2. IOPMrootDomain's clamshell notification, sent only on a real change of
//      state -- the power manager reacts to the closed/opened *transition*, and
//      an "opened" notification for the state the machine booted in would look
//      like a lid that just opened;
//   3. the backlight hook. This module must not touch SE1/SE3: the KTZ8866 pair
//      belongs to DaguBacklight, which serializes its transfers on its own
//      workLoop. dagu_backlight_lid() only parks a request there, which is why
//      calling it from the hall poller's thread is safe. The symbol is weak so
//      a build without the backlight service still links.
//
// Register/constant facts live in the XNU headers (IOPM.h) and in the QUPv3
// board facts; nothing here hardcodes a pin number.
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include "types.h"
#include "DebugUtil/DebugUtil.h"
#include "../../hub/DaguSensorTypes.h"
#include "DaguLidClamshell.h"
/* The pure state machine (debounce rule + "suppress the initial open") lives next door in
 * qcom/hall with the collector it belongs to; no IOKit, no MMIO. */
#include "DaguHallCore.h"

/* Provided by package/Backlight/DaguBacklight.cpp. Weak: the sensors hub must
 * build (and link) even when the backlight service is not part of the payload. */
extern "C" VOID dagu_backlight_lid(BOOL closed) __attribute__((weak));

/* [0] samples accepted, [1] clamshell notifications sent, [2] backlight hooks
 * called, [3] last published lid (0 open / 1 closed), [4] IOPM root available. */
extern "C" volatile INT32 dagu_sensors_lid_stats[8] = {0};

namespace {

/* IOPMrootDomain command bits. The first two are the PM contract (IOPM.h owns
 * their values); the third is this board's "the argument is a new state, not a
 * toggle" marker, which is how AppleSMU/IOGraphics deliver clamshell changes. */
constexpr UINT32 kClamshellClosed = (UINT32)kIOPMClamshellClosed;
constexpr UINT32 kClamshellOpened = (UINT32)kIOPMClamshellOpened;
constexpr UINT32 kDaguIOPMSetValue = (UINT32)(1u << 16);

/* What the power-management side was last told: -1 never, 0 open, 1 closed. The
 * rule (and the boot suppression) is DaguHallCore.h's dagu_lid_clamshell_step().
 * The explicit initialiser keeps the -1 before dagu_lid_clamshell_init() runs. */
DaguLidClamshellState gLidState = {-1};
/* Last tablet-mode bit handed to the log, so the flip is printed once, not per poll. */
volatile UINT32 gTabletLogged = 0xffffffffu;

/* Publishes one settled transition: IOPMrootDomain first (the power manager wakes
 * or idles the panel), then the backlight hook. None is the common case. */
VOID tell(BOOL closed)
{
    const BOOL first = gLidState.told < 0;
    const DaguLidMessage msg = dagu_lid_clamshell_step(&gLidState, closed);
    if (msg == kDaguLidMsgNone) {
        if (first) {
            LOG_DEBUG(TAG_SENSOR, SENSOR_HALL, "initial lid state open\n");
        }
        return;
    }

    const BOOL isClosed = (msg == kDaguLidMsgClosed);
    IOPMrootDomain *root = IOService::getPMRootDomain();
    if (root != nullptr) {
        dagu_sensors_lid_stats[4] = 1;
        if (isClosed) {
            root->receivePowerNotification(kClamshellClosed);
        } else {
            root->receivePowerNotification(kClamshellOpened | kDaguIOPMSetValue);
        }
        __atomic_fetch_add(&dagu_sensors_lid_stats[1], 1, __ATOMIC_RELAXED);
    } else {
        /* PM has not published its root domain yet; keep the state so the next
         * transition (or a later retry) does not replay a stale one. */
        LOG_DEBUG(TAG_SENSOR, SENSOR_HALL, "no IOPMrootDomain yet; lid state kept locally\n");
    }

    if (dagu_backlight_lid != nullptr) {
        dagu_backlight_lid(isClosed);
        __atomic_fetch_add(&dagu_sensors_lid_stats[2], 1, __ATOMIC_RELAXED);
    }

    if (isClosed) {
        LOG_INFO(TAG_SENSOR, SENSOR_HALL, "lid closed\n");
    } else {
        LOG_INFO(TAG_SENSOR, SENSOR_HALL, "lid opened\n");
    }
}

} // namespace

extern "C" volatile UINT32 dagu_sensors_lid_closed = 0;

VOID dagu_lid_clamshell_init(VOID)
{
    dagu_lid_clamshell_reset(&gLidState);
    __atomic_store_n(&gTabletLogged, 0xffffffffu, __ATOMIC_RELEASE);
    __atomic_store_n(&dagu_sensors_lid_closed, 0u, __ATOMIC_RELEASE);
    LOG_DEBUG(TAG_SENSOR, SENSOR_HALL, "clamshell publisher reset\n");
}

VOID dagu_lid_clamshell_update(const DaguHallSample *sample)
{
    if (sample == nullptr || !sample->valid) return;

    const BOOL closed = sample->lidClosed;
    /* Published before anything can block: consumers must never see a stale lid
     * while the backlight is still thinking about it. */
    __atomic_store_n(&dagu_sensors_lid_closed, closed ? 1u : 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&dagu_sensors_lid_stats[3], closed ? 1 : 0, __ATOMIC_RELAXED);
    __atomic_fetch_add(&dagu_sensors_lid_stats[0], 1, __ATOMIC_RELAXED);

    const UINT32 tablet = sample->tabletMode ? 1u : 0u;
    if (__atomic_exchange_n(&gTabletLogged, tablet, __ATOMIC_ACQ_REL) != tablet) {
        LOG_DEBUG(TAG_SENSOR, SENSOR_HALL, "tablet mode %u\n", tablet);
    }

    /* One message per settled transition; the initial open is absorbed here. */
    tell(closed);
}

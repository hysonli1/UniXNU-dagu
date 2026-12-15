// SPDX-License-Identifier: BSD-2-Clause-Patent
// Hall switches of dagu (Xiaomi Pad 6, SM8250-AC): one TLMM pad for the lid
// magnet (110) and one for the tablet/folio magnet (121), both ACTIVE_LOW and
// both read-only.
//
// Why a pad read instead of an SLPI sensor: the lid has to be known before the
// display stack is up and it must survive suspend, so the magnet stays a plain
// GPIO. Sequencing, once, on the first init/poll:
//   config bare GPIO input with a pull-up: func 0 (gpio), pull 3 (up), drive 0
//          (2 mA), OE 0. GPIO 110 is shared with the NFC reader, so the output
//          driver must stay off -- the pad is never driven, and no other pad's
//          pinctrl state is replayed from here;
//   read   the pad's level (TLMM IO bit 0), ACTIVE_LOW: low = magnet in place;
//   debounce 3 identical samples before a change is believed. The magnet is
//          mechanical and the line rings while the folio moves.
//
// Who owns the register accesses: package/_Qcom/pinctrl (QcomTlmm). This file used to open its own
// IOMemoryMap per pad and write a whole ctl word; both are gone. QcomTlmm maps the 4 KiB page per
// pad, and its read-modify-write preserves every ctl bit above bit 9 -- which on a kona pad with
// egpio is the egpio present/enable pair, and on the rest is state that reads back non-zero. That
// is not a refactor detail: a whole-word write of `pull | func | drive` silently clears those
// bits, and the symptom is a pin that reads as never asserted.
//
// The pin facts (DAGU_HALL_LID_GPIO / DAGU_HALL_TABLET_GPIO) stay in DaguHallCore.h; the tile is
// the one board fact this file still names, because that header is deliberately hardware-free.
#include <IOKit/IOLib.h>
#include "types.h"
#include "DebugUtil/DebugUtil.h"
#include "_Qcom/pinctrl/QcomTlmm.h"
#include "../../hub/DaguSensorTypes.h"
#include "DaguHallCore.h"
#include "DaguHall.h"

/* Both pads sit in the TLMM north bank on this board. */
#define DAGU_HALL_LID_TILE QCOM_TLMM_NORTH
#define DAGU_HALL_TABLET_TILE QCOM_TLMM_NORTH

/* Bare GPIO, pulled up, 2 mA, input. The three values that matter:
 *   - function slot 0 (gpio), because neither pad has an alternate mux on this board;
 *   - pull 3 = PULL_UP. 2 is KEEPER on this controller, which holds the last driven level and
 *     leaves an unconnected pad floating -- a missing magnet would then read as "magnet present"
 *     and switch the backlight off;
 *   - OE 0, because GPIO 110 is shared with the NFC reader: enabling the output driver from here
 *     would fight whatever the NFC stack left on the pad. */
#define DAGU_HALL_PAD_FUNC 0u
#define DAGU_HALL_PAD_PULL QCOM_TLMM_PULL_UP
#define DAGU_HALL_PAD_DRIVE QCOM_TLMM_DRV_2MA
#define DAGU_HALL_PAD_OE FALSE

namespace {

/* Set once the lid pad is configured. The tablet pad may be missing without blocking the lid (D4). */
BOOL gPadsReady = false;
BOOL gTabletReady = false;

/* Test/bench override: 0 auto, 1 force open, 2 force closed. */
volatile UINT8 gOverrideMode = 0u;

/* Debounce state. DaguHallCore.h owns the rule (three identical samples, the first sample seeds the
 * baseline instead of counting as a change); this is the POD that carries it, so no static
 * constructor runs at boot. */
DaguHallDebouncer gDebounce;

/* ACTIVE_LOW on both pads: a low line means the magnet is in place. */
BOOL asserted(BOOL high)
{
    return (high != FALSE) ? FALSE : TRUE;
}

/* One pad configuration, failing loudly and touch-nothing. Shared by the two pads so the red lines
 * above cannot be applied to only one of them. */
BOOL configurePad(UINT32 gpio, const char *name)
{
    if (qcomTlmmConfig(DAGU_HALL_LID_TILE, gpio, DAGU_HALL_PAD_FUNC, DAGU_HALL_PAD_PULL,
                       DAGU_HALL_PAD_DRIVE, DAGU_HALL_PAD_OE) == FALSE) {
        LOG_ERROR(TAG_SENSOR, SENSOR_HALL, "%s pad %u@0x%llx could not be configured\n", name,
                  (UINT32)gpio, (unsigned long long)qcomTlmmPinBase(DAGU_HALL_LID_TILE, gpio));
        return false;
    }
    return true;
}

} // namespace

BOOL dagu_hall_init(VOID)
{
    if (gPadsReady) return true;

    /* The lid pad is the one the display stack cannot work without; the tablet/folio pad only adds
     * context. A failed tablet configure is therefore logged once and skipped instead of taking the
     * lid down with it -- the poll then reports tablet mode as off (D4). */
    if (!configurePad(DAGU_HALL_LID_GPIO, "lid")) {
        return false;
    }

    gTabletReady = configurePad(DAGU_HALL_TABLET_GPIO, "tablet");
    if (!gTabletReady) {
        LOG_ERROR(TAG_SENSOR, SENSOR_HALL, "tablet pad kept out of the poll; lid kept alone\n");
    }

    /* The boot state, once: the ctl word the RMW left behind and the level each pad reads. The
     * level is the only thing the policy uses; ctl is here because a pull that did not take is the
     * difference between a working lid and a lid that reports "closed" forever. */
    UINT32 lidCtl = 0u;
    UINT32 tabletCtl = 0u;
    BOOL lidHigh = FALSE;
    BOOL tabletHigh = FALSE;

    if (qcomTlmmReadCtl(DAGU_HALL_LID_TILE, DAGU_HALL_LID_GPIO, &lidCtl) == FALSE) {
        LOG_ERROR(TAG_SENSOR, SENSOR_HALL, "lid pad ctl not readable\n");
        return false;
    }
    (VOID)qcomTlmmReadIn(DAGU_HALL_LID_TILE, DAGU_HALL_LID_GPIO, &lidHigh);
    if (gTabletReady) {
        (VOID)qcomTlmmReadCtl(DAGU_HALL_TABLET_TILE, DAGU_HALL_TABLET_GPIO, &tabletCtl);
        (VOID)qcomTlmmReadIn(DAGU_HALL_TABLET_TILE, DAGU_HALL_TABLET_GPIO, &tabletHigh);
    }

    LOG_DEBUG(TAG_SENSOR, SENSOR_HALL,
              "lid %u@0x%llx ctl=0x%08x level=%u | tablet %u@0x%llx ctl=0x%08x level=%s\n",
              (UINT32)DAGU_HALL_LID_GPIO,
              (unsigned long long)qcomTlmmPinBase(DAGU_HALL_LID_TILE, DAGU_HALL_LID_GPIO), lidCtl,
              (UINT32)(lidHigh ? 1u : 0u), (UINT32)DAGU_HALL_TABLET_GPIO,
              (unsigned long long)qcomTlmmPinBase(DAGU_HALL_TABLET_TILE, DAGU_HALL_TABLET_GPIO),
              tabletCtl,
              !gTabletReady ? "unmapped" : ((tabletHigh != FALSE) ? "high" : "low"));

    /* One concise line: the bench needs the boot state, not the register dump. */
    LOG_INFO(TAG_SENSOR, SENSOR_HALL, "pads ready, lid %s tablet %s\n",
             asserted(lidHigh) ? "closed" : "open",
             !gTabletReady ? "unmapped" : (asserted(tabletHigh) ? "on" : "off"));

    gPadsReady = true;
    /* The core seeds its baseline from the first sample, so a board that boots with
     * the lid shut reports "closed" without inventing a transition. */
    dagu_hall_debouncer_reset(&gDebounce);
    return true;
}

BOOL dagu_hall_poll(DaguHallSample *out)
{
    if (out == nullptr) return false;

    out->valid = false;
    out->lidClosed = false;
    out->tabletMode = false;
    out->overrideMode = 0u;
    out->rawLid = 0u;
    out->rawTablet = 0u;

    if (!dagu_hall_init()) return false;

    BOOL lidHigh = FALSE;
    BOOL tabletHigh = FALSE;

    if (qcomTlmmReadIn(DAGU_HALL_LID_TILE, DAGU_HALL_LID_GPIO, &lidHigh) == FALSE) return false;
    /* A pad that never came up reads as open (high), never as asserted: a failed read must not look
     * like a magnet. */
    if (!gTabletReady || (qcomTlmmReadIn(DAGU_HALL_TABLET_TILE, DAGU_HALL_TABLET_GPIO, &tabletHigh) ==
                          FALSE)) {
        tabletHigh = TRUE;
    }

    const BOOL settled = dagu_hall_debounce_step(&gDebounce, asserted(lidHigh),
                                                 (gTabletReady != FALSE) && asserted(tabletHigh));
    if (settled) {
        LOG_DEBUG(TAG_SENSOR, SENSOR_HALL, "settled lid=%u tablet=%u\n",
                  (UINT32)dagu_hall_mask_lid_closed(gDebounce.stableMask),
                  (UINT32)dagu_hall_mask_tablet_mode(gDebounce.stableMask));
    }

    /* The lid override wins over the debounced hardware bit; the tablet bit has
     * no override -- nothing asks for a folded-back folio. */
    const UINT8 mode = dagu_hall_get_override();
    BOOL lidClosed = dagu_hall_mask_lid_closed(gDebounce.stableMask);
    if (mode == 1u) {
        lidClosed = false;
    } else if (mode == 2u) {
        lidClosed = true;
    }

    out->valid = true;
    out->lidClosed = lidClosed;
    out->tabletMode = dagu_hall_mask_tablet_mode(gDebounce.stableMask);
    out->overrideMode = mode;
    out->rawLid = (UINT32)(lidHigh ? 1u : 0u);
    out->rawTablet = (UINT32)(tabletHigh ? 1u : 0u);
    return true;
}

extern "C" VOID dagu_hall_set_override(UINT8 mode)
{
    if (mode > 2u) mode = 0u;
    const UINT8 previous = __atomic_exchange_n(&gOverrideMode, mode, __ATOMIC_ACQ_REL);
    if (previous != mode) {
        LOG_DEBUG(TAG_SENSOR, SENSOR_HALL, "lid override %u -> %u\n", (UINT32)previous, (UINT32)mode);
    }
}

extern "C" UINT8 dagu_hall_get_override(VOID)
{
    return __atomic_load_n(&gOverrideMode, __ATOMIC_ACQUIRE);
}

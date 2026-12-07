/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* M1 Sensors Hub P0-2: the pure part of the dagu hall / clamshell path.
 *
 * Two hall switches (lid, tablet/stand) sit on plain TLMM GPIOs and each poll is only the
 * raw pin level; everything that has to be *right* -- the 3-sample debounce that rides out
 * the 15 ms DT debounce-interval, and the "suppress the initial open at boot" rule that stops
 * the board from telling itself the lid just opened on a cold boot -- is decided here. No
 * IOKit, no MMIO, no hardware address: DaguHall.cpp maps TLMM and calls in, and the host
 * test drives the same two functions with synthetic pin levels.
 *
 * The switches are ACTIVE_LOW with a bias-pull-up: a closed lid / engaged stand pulls its pin
 * to 0. Both live in the TLMM north bank (pinctrl@f000000 + 0x900000, see
 * package/common/qcom/Sm8250Qcom.h): GPIO 110 = lid, GPIO 121 = tablet mode.
 *
 * Like package/Power/DaguPowerDispatch.h this is a C++ header (the inline helpers use
 * nullptr/true/false); every consumer is a .cpp collector or a host test, never a .c file.
 */
#ifndef DAGU_HALL_CORE_H
#define DAGU_HALL_CORE_H

#include "types.h"

/* ---- hardware facts (board device tree, qcom,dagu / pinctrl-kona.c) ---- */
#define DAGU_HALL_LID_GPIO ((UINT32)110u)
#define DAGU_HALL_TABLET_GPIO ((UINT32)121u)

/* 3 consecutive samples. The collector polls every 10 ms, so a transition has to hold for
 * ~20 ms of sampling -- just past the 15 ms `debounce-interval` the stock DT gives these
 * keys, without adding a visible delay to a deliberate lid close. */
#define DAGU_HALL_DEBOUNCE_SAMPLES ((UINT32)3u)
#define DAGU_HALL_POLL_US ((UINT32)10000u)

/* Values stored in DaguHallSample.overrideMode and applied by the collector: the bench can
 * force the lid decision without moving a magnet. */
#define DAGU_HALL_OVR_AUTO 0u
#define DAGU_HALL_OVR_OPEN 1u
#define DAGU_HALL_OVR_CLOSED 2u

/* ---- debounce ---------------------------------------------------------- */

/* `stableMask` is the settled 2-bit state: bit0 = lid closed, bit1 = tablet mode. The
 * candidate/streak pair tracks a value that is trying to replace it; any sample that falls
 * back to the stable value cancels the pending transition, so a single glitch cannot move
 * the state even if two glitches are adjacent. */
struct DaguHallDebouncer {
    UINT8 stableMask;    /* settled state, valid once inited != 0 */
    UINT8 candidateMask; /* value currently being counted */
    UINT8 streak;        /* consecutive samples equal to candidateMask */
    UINT8 inited;        /* first sample seeded stableMask instead of being a transition */
};

/* Pack the two logical states into the debouncer's 2-bit mask. */
static inline UINT8 dagu_hall_raw_mask(BOOL lidClosed, BOOL tabletMode)
{
    return (UINT8)((lidClosed ? 1u : 0u) | (tabletMode ? 2u : 0u));
}

static inline BOOL dagu_hall_mask_lid_closed(UINT8 mask)
{
    return (mask & 1u) != 0u;
}

static inline BOOL dagu_hall_mask_tablet_mode(UINT8 mask)
{
    return (mask & 2u) != 0u;
}

/* Forget the settled state: the next sample re-seeds it and is never reported as a change. */
static inline VOID dagu_hall_debouncer_reset(DaguHallDebouncer *d)
{
    if (d == nullptr) {
        return;
    }
    d->stableMask = 0u;
    d->candidateMask = 0u;
    d->streak = 0u;
    d->inited = 0u;
}

/* Feed one raw sample; returns true only when the settled 2-bit mask changed.
 *
 * The first sample after reset/initt seeds the baseline and returns false even if the lid is
 * closed: the caller's own boot-time state (and the clamshell step below) decides what that
 * initial state means. */
static inline BOOL dagu_hall_debounce_step(DaguHallDebouncer *d, BOOL lidClosed,
                                           BOOL tabletMode)
{
    if (d == nullptr) {
        return false;
    }

    const UINT8 raw = dagu_hall_raw_mask(lidClosed, tabletMode);

    if (d->inited == 0u) {
        d->inited = 1u;
        d->stableMask = raw;
        d->candidateMask = raw;
        d->streak = 1u;
        return false;
    }

    if (raw == d->stableMask) {
        /* Back on the settled value: any pending transition is abandoned. */
        d->candidateMask = raw;
        d->streak = 1u;
        return false;
    }

    if (raw == d->candidateMask) {
        if (d->streak < 0xffu) {
            d->streak++;
        }
    } else {
        d->candidateMask = raw;
        d->streak = 1u;
    }

    if ((UINT32)d->streak < DAGU_HALL_DEBOUNCE_SAMPLES) {
        return false;
    }

    d->stableMask = raw;
    d->candidateMask = raw;
    d->streak = 1u;
    return true;
}

/* ---- bit-level entry points (raw TLMM `io` bits, ACTIVE_LOW) ------------- */
/* The same rule, fed and reported in the units the collector actually reads: a raw `io` bit
 * of 0 means the switch is asserted (magnet in place). Thin wrappers so a host test can drive
 * the debounce without reproducing the ACTIVE_LOW inversion or the mask packing. */
static inline VOID dagu_hall_debouncer_init(DaguHallDebouncer *d)
{
    dagu_hall_debouncer_reset(d);
}

static inline BOOL dagu_hall_debouncer_step(DaguHallDebouncer *d, UINT32 rawLidBit,
                                            UINT32 rawTabletBit, BOOL *lidClosed,
                                            BOOL *tabletMode)
{
    if (d == nullptr) {
        return false;
    }

    const BOOL changed = dagu_hall_debounce_step(d, rawLidBit == 0u, rawTabletBit == 0u);

    if (lidClosed != nullptr) {
        *lidClosed = dagu_hall_mask_lid_closed(d->stableMask);
    }
    if (tabletMode != nullptr) {
        *tabletMode = dagu_hall_mask_tablet_mode(d->stableMask);
    }
    return changed;
}

/* ---- clamshell (lid -> power management) -------------------------------- */

/* One message per settled transition. None is the overwhelmingly common case: a 10 ms poll
 * produces one message per lid event, not one per poll. */
enum DaguLidMessage {
    kDaguLidMsgNone = 0,
    kDaguLidMsgClosed = 1,
    kDaguLidMsgOpened = 2
};

/* `told` is what the power-management side was last told: -1 = never, 0 = open, 1 = closed.
 * Starting at -1 (POD zero-init would say "open") is what makes the boot suppression work. */
struct DaguLidClamshellState {
    INT8 told; /* -1 = uninitialised, 0 = told open, 1 = told closed */
};

static inline VOID dagu_lid_clamshell_reset(DaguLidClamshellState *s)
{
    if (s != nullptr) {
        s->told = -1;
    }
}

/* Fold one debounced lid state into a message for IOPMrootDomain.
 *
 * A board that boots with the lid open must NOT emit "opened": the power-management side is
 * already awake and an unsolicited open is a spurious wake / a display flash. So the first
 * observation of "open" is absorbed as the baseline. A board that boots with the lid closed
 * does emit "closed", because that one is real and idles the panel immediately. */
static inline DaguLidMessage dagu_lid_clamshell_step(DaguLidClamshellState *s, BOOL closed)
{
    if (s == nullptr) {
        return kDaguLidMsgNone;
    }

    const INT8 now = (closed ? 1 : 0);

    if (s->told < 0) {
        s->told = now;
        /* Suppress the initial "open"; report the initial "closed". */
        return closed ? kDaguLidMsgClosed : kDaguLidMsgNone;
    }

    if (now == s->told) {
        return kDaguLidMsgNone;
    }

    s->told = now;
    return closed ? kDaguLidMsgClosed : kDaguLidMsgOpened;
}

#endif /* DAGU_HALL_CORE_H */

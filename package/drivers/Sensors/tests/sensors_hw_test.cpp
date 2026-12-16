/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host test for the pure Sensors core headers (no IOKit/MMIO): the hall debounce rule and the
 * clamshell/PM message machine. Both live in qcom/hall/DaguHallCore.h; the battery decoders
 * (BQ27Z561 1S2P combine, qpnp-smb5 decode) moved to package/Power/battery/tests with the
 * collectors they belong to.
 *
 * -I package/Common -I package/Sensors/qcom/hall */
#include <cstdio>

#include "DaguHallCore.h"

static int gFail, gPass;

#define CHECK(x)                                                    \
    do {                                                            \
        if (x) {                                                    \
            ++gPass;                                                \
        } else {                                                    \
            ++gFail;                                                \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); \
        }                                                           \
    } while (0)

/* 1. hall: ACTIVE_LOW bits, seed on first sample, 3-sample debounce, glitch reject. */
static void test_hall(VOID)
{
    CHECK(dagu_hall_raw_mask((BOOL)1, (BOOL)0) == 1u); /* bit0 lid, bit1 tablet */
    CHECK(dagu_hall_mask_lid_closed(3u) && dagu_hall_mask_tablet_mode(3u));

    /* rawLid, rawTablet (0 = asserted by the magnet), expected change, expected settled lid */
    const struct {
        UINT32 lid, tab;
        BOOL changed, closed;
    } steps[] = {
        {0u, 1u, false, true},  /* first sample seeds, never reports */
        {1u, 1u, false, true},  /* 1 of 3 */
        {1u, 1u, false, true},  /* 2 of 3 */
        {1u, 1u, true, false},  /* 3 of 3: transition */
        {0u, 1u, false, false}, /* glitch 1 */
        {0u, 1u, false, false}, /* glitch 2 (< 3, rejected) */
        {1u, 1u, false, false}, /* back to stable cancels the pending move */
        {0u, 1u, false, false}, /* streak restarts, still < 3 */
        {0u, 1u, false, false},
    };
    DaguHallDebouncer d;
    BOOL lid = false, tablet = false;
    CHECK(!dagu_hall_debouncer_step(nullptr, 0u, 0u, &lid, &tablet));
    dagu_hall_debouncer_init(&d);
    for (UINTN i = 0; i < sizeof steps / sizeof steps[0]; ++i) {
        CHECK(dagu_hall_debouncer_step(&d, steps[i].lid, steps[i].tab, &lid, &tablet) ==
              steps[i].changed);
        CHECK(lid == steps[i].closed);
    }
    dagu_hall_debouncer_reset(&d); /* reset re-seeds: the next sample is the baseline */
    CHECK(!dagu_hall_debouncer_step(&d, 0u, 0u, &lid, &tablet));
    CHECK(lid && tablet);

    /* Tablet bit is independent of the lid bit, and both survive a mid-streak tablet move. */
    dagu_hall_debouncer_reset(&d);
    CHECK(!dagu_hall_debouncer_step(&d, 1u, 1u, &lid, &tablet)); /* seed: open, no tablet */
    CHECK(!lid && !tablet);
    for (UINT32 i = 0u; i < DAGU_HALL_DEBOUNCE_SAMPLES - 1u; ++i) {
        CHECK(!dagu_hall_debouncer_step(&d, 1u, 0u, &lid, &tablet));
    }
    CHECK(dagu_hall_debouncer_step(&d, 1u, 0u, &lid, &tablet)); /* tablet engages */
    CHECK(!lid && tablet);
}

/* clamshell: boot-open suppressed, boot-closed reported, one message per settled transition. */
static void test_clamshell(VOID)
{
    static const struct {
        BOOL closed;
        DaguLidMessage expected;
    } bootOpen[] = {
        {false, kDaguLidMsgNone},   /* absorbed as baseline, no spurious wake */
        {false, kDaguLidMsgNone},
        {true, kDaguLidMsgClosed},
        {true, kDaguLidMsgNone},
        {false, kDaguLidMsgOpened}, /* open/close cycles */
        {true, kDaguLidMsgClosed},
        {false, kDaguLidMsgOpened},
    };
    DaguLidClamshellState s;
    dagu_lid_clamshell_reset(&s);
    CHECK(s.told == -1);
    for (UINTN i = 0; i < sizeof bootOpen / sizeof bootOpen[0]; ++i) {
        CHECK(dagu_lid_clamshell_step(&s, bootOpen[i].closed) == bootOpen[i].expected);
    }
    dagu_lid_clamshell_reset(&s); /* boot closed: the first "closed" is real */
    CHECK(dagu_lid_clamshell_step(&s, (BOOL)1) == kDaguLidMsgClosed);
    CHECK(dagu_lid_clamshell_step(&s, (BOOL)0) == kDaguLidMsgOpened);
    CHECK(dagu_lid_clamshell_step(nullptr, (BOOL)1) == kDaguLidMsgNone);
}

int main(VOID)
{
    test_hall();
    test_clamshell();
    std::printf("sensors_hw_test: %d passed, %d failed\n", gPass, gFail);
    return gFail == 0 ? 0 : 1;
}

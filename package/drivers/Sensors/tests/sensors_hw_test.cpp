/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host test for the pure Sensors core headers (no IOKit/MMIO): the hall debounce rule and the
 * clamshell/PM message machine. Both live in qcom/hall/DaguHallCore.h; the battery decoders
 * (BQ27Z561 1S2P combine, qpnp-smb5 decode) moved to package/Power/battery/tests with the
 * collectors they belong to.
 *
 * The wireless charging cover pair (GPIO 136/138) is covered here too: same debounce rule, its own
 * instance, and -- the point of the test -- no inversion and no shared state with the lid pair.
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

/* 1b. wireless charging cover (GPIO 136/138, TLMM WEST): raw levels only, own debouncer, so a
 *     transition here can never move the lid decision and a lid transition can never move this. */
static void test_hall_wcover(VOID)
{
    /* Packing is the raw level: high is 1, nothing is inverted the way the ACTIVE_LOW lid pair is. */
    CHECK(dagu_hall_wcover_mask((BOOL)1, (BOOL)0) == 1u);
    CHECK(dagu_hall_wcover_mask((BOOL)0, (BOOL)1) == 2u);
    CHECK(dagu_hall_wcover_mask((BOOL)1, (BOOL)1) == 3u);
    CHECK(dagu_hall_wcover_level3(3u) == 1u && dagu_hall_wcover_level4(3u) == 1u);
    CHECK(dagu_hall_wcover_level3(2u) == 0u && dagu_hall_wcover_level4(2u) == 1u);

    /* A null debouncer is a no-op that still reports "no settled pair" instead of inventing levels. */
    DaguHallWirelessCoverSample s{};
    CHECK(!dagu_hall_wcover_step(nullptr, 1u, 1u, &s));
    CHECK(!s.valid && s.raw3 == 1u && s.raw4 == 1u && s.level3 == 0u && s.level4 == 0u);
    CHECK(!dagu_hall_wcover_step(nullptr, 1u, 1u, nullptr));

    DaguHallDebouncer wcover;
    dagu_hall_debouncer_init(&wcover);

    /* The first sample seeds the baseline: a high pad is level 1 at once, and no edge is reported. */
    CHECK(!dagu_hall_wcover_step(&wcover, 1u, 0u, &s));
    CHECK(s.valid && s.raw3 == 1u && s.raw4 == 0u && s.level3 == 1u && s.level4 == 0u);

    /* rawL3, rawL4, expected change, expected settled level3, expected settled level4. Step 4 is the
     * split that matters: raw3 has already fallen to 0 while level3 is still 1 until the third
     * identical sample, so "what the pad reads" and "what is believed" stay separately visible. */
    const struct {
        UINT32 raw3, raw4;
        BOOL changed, level3, level4;
    } steps[] = {
        {1u, 1u, false, true, false},  /* 1 of 3 for GPIO 138 */
        {1u, 1u, false, true, false},  /* 2 of 3 */
        {1u, 1u, true, true, true},    /* 3 of 3: settled */
        {0u, 0u, false, true, true},   /* raw drops at once, the settled pair does not */
        {0u, 0u, false, true, true},   /* 2 of 3 */
        {1u, 1u, false, true, true},   /* back to stable: the pending move is abandoned */
        {0u, 0u, false, true, true},   /* streak restarts */
        {0u, 0u, false, true, true},   /* 2 of 3 */
        {0u, 0u, true, false, false},  /* 3 of 3: settled low */
    };
    for (UINTN i = 0; i < sizeof steps / sizeof steps[0]; ++i) {
        const BOOL changed = dagu_hall_wcover_step(&wcover, steps[i].raw3, steps[i].raw4, &s);
        CHECK(changed == steps[i].changed);
        CHECK(s.valid);
        CHECK(s.level3 == (steps[i].level3 ? 1u : 0u));
        CHECK(s.level4 == (steps[i].level4 ? 1u : 0u));
        CHECK(s.raw3 == steps[i].raw3); /* the raw bits always track the latest sample */
        CHECK(s.raw4 == steps[i].raw4);
    }

    /* Isolation, the red line: driving the cover debouncer must not move a lid/tablet debouncer, and
     * the lid's own steps must not move the cover. Two instances, zero shared bits. */
    DaguHallDebouncer lid;
    BOOL lidClosed = false;
    BOOL tabletMode = false;
    dagu_hall_debouncer_init(&lid);
    CHECK(!dagu_hall_debouncer_step(&lid, 1u, 1u, &lidClosed, &tabletMode)); /* seed: open, no stand */
    CHECK(!lidClosed && !tabletMode && lid.stableMask == 0u);
    for (UINT32 i = 0u; i < DAGU_HALL_DEBOUNCE_SAMPLES; ++i) {
        (VOID)dagu_hall_wcover_step(&wcover, 0u, 0u, &s); /* cover stays settled low */
    }
    CHECK(!lidClosed && !tabletMode && lid.stableMask == 0u);
    for (UINT32 i = 0u; i < DAGU_HALL_DEBOUNCE_SAMPLES; ++i) {
        (VOID)dagu_hall_debouncer_step(&lid, 1u, 1u, &lidClosed, &tabletMode);
    }
    CHECK(wcover.stableMask == 0u); /* the cover is still settled low from the table above */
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
    test_hall_wcover();
    test_clamshell();
    std::printf("sensors_hw_test: %d passed, %d failed\n", gPass, gFail);
    return gFail == 0 ? 0 : 1;
}

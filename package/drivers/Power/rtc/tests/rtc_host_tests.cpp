/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host test for the dagu PM8150 RTC core (package/Power/rtc/DaguRtcCore.h).
 *
 * The core is the part of package/Power/rtc that must not need a device, a kernel or an IOKit header
 * to be checked: the register offsets, the torn-read rule, the [2020, 2100) clamp, and the decision
 * between the hardware counter, a learned offset and the build-epoch floor. Every case below is a
 * shape the real PM8150 (or a plausible corruption of it) produces, so the interesting failures are
 *
 *   (a) a counter read that straddles a carry and is accepted as a stable value -- that is a wall
 *       time up to 2^24 seconds wrong, and it is why the counter is read twice;
 *   (b) a counter that answers 0 (VCOIN lost) and is believed -- that is the 1969-12-31 boot this
 *       whole module removes;
 *   (c) an offset whose sum leaves the window but still gets displayed;
 *   (d) a settime from the system that is stored as an offset even though the wall time it names is
 *       outside the window, or an offset truncated to 32 bits by a cell-shaped helper;
 *   (e) the "which source" order changing silently: offset must beat counter, counter must beat the
 *       build epoch, and the build epoch must beat "nothing".
 *
 * The fake register file at the bottom of this file is a real register file for one PM8150 RTC
 * block: the same daguRtcReadCounterStable() the kernel half calls is run against it, so RTC_CTRL
 * ordering, the read-retry budget and the two-read consistency rule are exercised end to end.
 *
 * Build/run: package/Power/rtc/tests/run-host-tests.sh (which also type-checks DaguRtc.cpp against
 * the compile-only IOKit/pexpert/kern stubs and proves the object carries no static constructor).
 */
#include "DaguRtcCore.h"

#include <cstdio>

static UINT32 gChecks;
static UINT32 gFailures;

static VOID Check(BOOL ok, const CHAR8 *what)
{
    gChecks++;
    if (!ok) {
        std::printf("FAIL %s\n", what);
        gFailures++;
    }
}

static VOID CheckEqU64(UINT64 actual, UINT64 expected, const CHAR8 *what)
{
    gChecks++;
    if (actual != expected) {
        std::printf("FAIL %s (got %llu, want %llu)\n", what, (unsigned long long)actual,
                    (unsigned long long)expected);
        gFailures++;
    }
}

static VOID CheckEqI32(INT32 actual, INT32 expected, const CHAR8 *what)
{
    gChecks++;
    if (actual != expected) {
        std::printf("FAIL %s (got %d, want %d)\n", what, (int)actual, (int)expected);
        gFailures++;
    }
}

/* ---------------------------------------------------------------------------------------------
 * The fake PM8150 RTC: RTC_CTRL at 0x46 (bit 7 = running) and one 32-bit counter at 0x48 that
 * advances by `advance[i]` on the i-th read, which is how the tests speak about a carry.
 */
enum { kMaxAdvance = 8 };

struct FakeRtc {
    UINT8 ctrl;
    UINT32 counter;
    UINT32 advance[kMaxAdvance];
    UINT32 advanceCount;
    UINT32 advanceIndex;
    UINT32 readCount;
    BOOL failCtrl;
    BOOL failCounter;
};

static VOID fakeInit(FakeRtc *fake, UINT32 start)
{
    *fake = FakeRtc();
    fake->ctrl = (UINT8)DAGU_RTC_CTRL_RUNNING;
    fake->counter = start;
    fake->advance[0] = 1U;
    fake->advanceCount = 1U;
}

static VOID fakeAdvance(FakeRtc *fake, UINT32 first, UINT32 second)
{
    fake->advance[0] = first;
    fake->advance[1] = second;
    fake->advanceCount = 2U;
}

static BOOL fakeRead(VOID *context, UINT32 reg, UINT32 bytes, UINT32 *value)
{
    FakeRtc *fake = (FakeRtc *)context;
    if ((fake == NULL) || (value == NULL)) {
        return FALSE;
    }
    if ((reg == DAGU_RTC_REG_CTRL) && (bytes == 1U)) {
        if (fake->failCtrl) {
            return FALSE;
        }
        *value = (UINT32)fake->ctrl;
        return TRUE;
    }
    if ((reg == DAGU_RTC_REG_READ0) && (bytes == DAGU_RTC_READ_BYTES)) {
        if (fake->failCounter) {
            return FALSE;
        }
        const UINT32 index = (fake->advanceIndex < fake->advanceCount) ? fake->advanceIndex
                                                                      : (fake->advanceCount - 1U);
        /* Serve the counter, then let time pass: that is the shape a torn-read test needs -- the
         * value handed back is the one the test reasons about, and the next read sees the step. */
        *value = fake->counter;
        fake->counter += fake->advance[index];
        fake->advanceIndex++;
        fake->readCount++;
        return TRUE;
    }
    return FALSE;
}

/* The observed value of a real Android-era PM8150: 2026-12-12T00:00:00Z. */
static const UINT32 kNow = 1796947200U;
static const UINT32 kNow2020 = 1577836800U; /* exactly DAGU_RTC_EARLIEST */
static const UINT32 kNowNever = 4102444800U; /* exactly DAGU_RTC_LATEST, one past the window */

static VOID testRange(VOID)
{
    Check(!daguRtcRangeOk(0ULL), "epoch 0 (the 1970 boot) is refused");
    Check(!daguRtcRangeOk(1ULL), "one second after 1970 is refused");
    Check(!daguRtcRangeOk(1000000000ULL), "2001-09-09 is refused: too early for this board");
    Check(!daguRtcRangeOk(DAGU_RTC_EARLIEST - 1ULL), "one second before 2020 is refused");
    Check(daguRtcRangeOk((UINT64)kNow2020), "2020-01-01 is the first accepted instant");
    Check(daguRtcRangeOk((UINT64)kNow), "a 2026 wall time is accepted");
    Check(daguRtcRangeOk(DAGU_RTC_LATEST - 1ULL), "the last second of 2099 is accepted");
    Check(!daguRtcRangeOk((UINT64)kNowNever), "2100-01-01 is refused (the 2106 wrap lives here)");
    Check(!daguRtcRangeOk(~0ULL), "a saturated 64-bit value is refused");
}

static VOID testDecode(VOID)
{
    const UINT8 raw[4] = {0x00, 0x00, 0xf2, 0x6b};
    /* 0x6bf20000 = 1811419136 = 2027-05-25, little-endian as RDATA0 delivers it */
    CheckEqU64(daguRtcGet32Le(raw), 0x6bf20000ULL, "RDATA0 decodes little-endian");
    CheckEqU64(daguRtcGet32Le(NULL), 0ULL, "a null RDATA pointer decodes to zero, not a fault");

    Check(daguRtcCounterStepOk(100U, 100U), "an unchanged counter is consistent");
    Check(daguRtcCounterStepOk(100U, 101U), "one second of progress is consistent");
    Check(!daguRtcCounterStepOk(100U, 102U), "two seconds is not a consistent pair");
    /* The load-bearing one: a read that straddles a carry can hand back a value one whole carry
     * ahead (the low bytes from before, the high bytes from after), so the pair around the carry
     * differs by 0x01000000 -- far more than a second, and therefore rejected. */
    Check(!daguRtcCounterStepOk(0x00FFFFFFU, 0x01FFFFFFU), "a carry-straddling pair is rejected");
    /* The honest carry itself is a normal one-second step and must NOT be mistaken for a tear. */
    Check(daguRtcCounterStepOk(0x00FFFFFFU, 0x01000000U), "the carry itself is a one-second step");
    Check(daguRtcCounterStepOk(0xFFFFFFFFU, 0x00000000U),
          "a wrap to zero is a one-second step, not a huge one");
}

static VOID testStableRead(VOID)
{
    FakeRtc fake;
    UINT8 ctrl = 0U;
    UINT32 counter = 0U;

    /* The normal case: the counter runs, both reads are one second apart, the second is returned. */
    fakeInit(&fake, kNow);
    CheckEqI32(daguRtcReadCounterStable(fakeRead, &fake, &ctrl, &counter), DAGU_RTC_OK,
               "a running counter with a one-second pair is accepted");
    CheckEqU64(counter, (UINT64)kNow + 1ULL, "the second (last) read is the answer");
    CheckEqI32((INT32)ctrl, (INT32)DAGU_RTC_CTRL_RUNNING, "RTC_CTRL is reported");
    CheckEqI32((INT32)fake.readCount, 2, "a consistent pair costs exactly two reads");

    /* RTC_ENABLE clear: a stopped counter answers a perfectly stable stale value, and "stable" must
     * not be read as "current". */
    fakeInit(&fake, kNow);
    fake.ctrl = 0U;
    CheckEqI32(daguRtcReadCounterStable(fakeRead, &fake, &ctrl, &counter), DAGU_RTC_ERR_STOPPED,
               "a counter with RTC_ENABLE clear is refused");
    CheckEqI32((INT32)fake.readCount, 0, "a stopped counter costs no counter read at all");

    /* A bus that refuses the control register. */
    fakeInit(&fake, kNow);
    fake.failCtrl = TRUE;
    CheckEqI32(daguRtcReadCounterStable(fakeRead, &fake, &ctrl, &counter), DAGU_RTC_ERR_BUS,
               "a refused RTC_CTRL read is a bus error");

    /* A bus that refuses the counter. */
    fakeInit(&fake, kNow);
    fake.failCounter = TRUE;
    CheckEqI32(daguRtcReadCounterStable(fakeRead, &fake, &ctrl, &counter), DAGU_RTC_ERR_BUS,
               "a refused counter read is a bus error");

    /* The carry case: every pair straddles a carry, so the value is refused instead of displayed. */
    fakeInit(&fake, 0x00FFFFF0U);
    fakeAdvance(&fake, 0x01000000U, 0x01000000U);
    CheckEqI32(daguRtcReadCounterStable(fakeRead, &fake, NULL, &counter), DAGU_RTC_ERR_UNSTABLE,
               "a counter that keeps jumping is never accepted");
    CheckEqI32((INT32)fake.readCount, (INT32)DAGU_RTC_READ_TRIES,
               "an unstable counter stops at the retry budget");
    CheckEqU64(counter, 0ULL, "an unstable read leaves the output zeroed");

    /* The retry that saves the boot: the first pair is torn, the second is not. */
    fakeInit(&fake, kNow);
    fakeAdvance(&fake, 0x01000000U, 1U);
    CheckEqI32(daguRtcReadCounterStable(fakeRead, &fake, NULL, &counter), DAGU_RTC_OK,
               "a torn first pair is recovered by re-reading");
    CheckEqI32((INT32)fake.readCount, 3, "the recovery takes three reads, not the whole budget");
    CheckEqU64(counter, (UINT64)kNow + 0x01000000ULL + 1ULL, "the recovered value is the last read");

    /* Argument handling. */
    fakeInit(&fake, kNow);
    CheckEqI32(daguRtcReadCounterStable(NULL, &fake, NULL, &counter), DAGU_RTC_ERR_ARGUMENT,
               "a null read callback is refused");
    CheckEqI32(daguRtcReadCounterStable(fakeRead, &fake, NULL, NULL), DAGU_RTC_ERR_ARGUMENT,
               "a null counter pointer is refused");
}

static VOID testResolve(VOID)
{
    UINT64 wall = 0ULL;
    DaguRtcSource source = DAGU_RTC_SOURCE_NONE;
    const UINT64 buildEpoch = 1796947000ULL;

    /* 1. Nothing learned yet, the counter is already a Unix time: the normal dagu boot. */
    CheckEqI32(daguRtcResolveWall(kNow, TRUE, FALSE, 0, buildEpoch, &wall, &source), DAGU_RTC_OK,
               "counter alone resolves");
    CheckEqU64(wall, (UINT64)kNow, "counter alone is the wall time");
    CheckEqI32((INT32)source, (INT32)DAGU_RTC_SOURCE_COUNTER, "source says counter");

    /* 2. A settime taught us the difference: the offset wins over the raw counter. */
    CheckEqI32(daguRtcResolveWall(kNow, TRUE, TRUE, -3600, buildEpoch, &wall, &source),
               DAGU_RTC_OK, "counter + offset resolves");
    CheckEqU64(wall, (UINT64)kNow - 3600ULL, "counter + offset is the wall time");
    CheckEqI32((INT32)source, (INT32)DAGU_RTC_SOURCE_OFFSET, "source says offset");

    /* 3. An offset that pushes the sum out of the window must not be displayed: fall back to the
     *    counter, which is still in range. */
    CheckEqI32(daguRtcResolveWall(kNow, TRUE, TRUE, 4000000000LL, buildEpoch, &wall, &source),
               DAGU_RTC_OK, "an out-of-range sum still resolves");
    CheckEqU64(wall, (UINT64)kNow, "an out-of-range sum falls back to the counter");
    CheckEqI32((INT32)source, (INT32)DAGU_RTC_SOURCE_COUNTER, "and reports counter");

    /* 3b. An out-of-range sum over an equally unusable counter lands on the build epoch. */
    CheckEqI32(daguRtcResolveWall(100U, TRUE, TRUE, -1000000000000LL, buildEpoch, &wall, &source),
               DAGU_RTC_OK, "an unusable counter plus a bad offset still resolves");
    CheckEqU64(wall, buildEpoch, "an unusable counter plus a bad offset lands on the build epoch");

    /* 4. VCOIN lost: the counter answers something absurd, the build epoch is the anchor. This is
     *    the case that turns a 1969 boot into "the day this kernel was built". */
    CheckEqI32(daguRtcResolveWall(0U, TRUE, FALSE, 0, buildEpoch, &wall, &source), DAGU_RTC_OK,
               "a zero counter falls back");
    CheckEqU64(wall, buildEpoch, "a zero counter lands on the build epoch");
    CheckEqI32((INT32)source, (INT32)DAGU_RTC_SOURCE_BUILD_EPOCH, "and reports build-epoch");

    /* 5. Same with a stale-but-plausible-looking counter from 2019 and no build epoch: refuse
     *    rather than show a time this board cannot have. */
    CheckEqI32(daguRtcResolveWall(1500000000U, TRUE, FALSE, 0, 0ULL, &wall, &source),
               DAGU_RTC_ERR_RANGE, "no candidate in range is a refusal");
    CheckEqU64(wall, 0ULL, "a refusal zeroes the wall output");
    CheckEqI32((INT32)source, (INT32)DAGU_RTC_SOURCE_NONE, "a refusal reports source none");

    /* 6. No counter at all (the arbiter never came up) but a build epoch: still not 1969. */
    CheckEqI32(daguRtcResolveWall(0U, FALSE, FALSE, 0, buildEpoch, &wall, &source), DAGU_RTC_OK,
               "build epoch resolves without any counter");
    CheckEqU64(wall, buildEpoch, "build epoch is the wall time");

    CheckEqI32(daguRtcResolveWall(kNow, TRUE, FALSE, 0, buildEpoch, NULL, NULL),
               DAGU_RTC_ERR_ARGUMENT, "a null wall pointer is refused");
}

static VOID testOffsetForWall(VOID)
{
    INT64 offset = 0;

    CheckEqI32(daguRtcOffsetForWall((UINT64)kNow, kNow, &offset), DAGU_RTC_OK,
               "wall == counter stores a zero offset");
    CheckEqU64((UINT64)offset, 0ULL, "the zero offset is exact");

    CheckEqI32(daguRtcOffsetForWall((UINT64)kNow + 3600ULL, kNow, &offset), DAGU_RTC_OK,
               "a wall time ahead of the counter stores a positive offset");
    CheckEqU64((UINT64)offset, 3600ULL, "the positive offset is exact");

    CheckEqI32(daguRtcOffsetForWall((UINT64)kNow, kNow + 100U, &offset), DAGU_RTC_OK,
               "a wall time behind the counter stores a negative offset");
    CheckEqI32((INT32)offset, -100, "the negative offset is exact and keeps its sign");

    CheckEqI32(daguRtcOffsetForWall(0ULL, kNow, &offset), DAGU_RTC_ERR_RANGE,
               "the 1970 epoch is refused as a settime");
    CheckEqI32(daguRtcOffsetForWall((UINT64)kNowNever, kNow, &offset), DAGU_RTC_ERR_RANGE,
               "2100-01-01 is refused as a settime");
    CheckEqI32(daguRtcOffsetForWall((UINT64)kNow, kNow, NULL), DAGU_RTC_ERR_ARGUMENT,
               "a null offset pointer is refused");
}

static VOID testOffsetWord(VOID)
{
    UINT32 word = 0U;
    UINT64 wall = 0ULL;

    CheckEqI32(daguRtcOffsetWordForWall(kNow, (UINT64)kNow + 3600ULL, &word), DAGU_RTC_OK,
               "a 3600 s offset fits the word");
    CheckEqU64(word, 3600ULL, "the word carries the delta");
    CheckEqI32(daguRtcCheckOffsetWord(kNow, word, &wall), DAGU_RTC_OK, "the word decodes back");
    CheckEqU64(wall, (UINT64)kNow + 3600ULL, "the decoded wall time is the original one");

    CheckEqI32(daguRtcCheckOffsetWord(kNow, 0U, &wall), DAGU_RTC_ERR_EMPTY,
               "a zero word means nothing was recorded, not 1970");
    /* 0xFFFFFFFF added to a 2026 counter is 2162: outside the window, so a corrupted or foreign
     * cell is refused instead of displayed. */
    CheckEqI32(daguRtcCheckOffsetWord(kNow, 0xFFFFFFFFU, &wall), DAGU_RTC_ERR_RANGE,
               "a word whose sum leaves the window is refused");
    CheckEqI32(daguRtcOffsetWordForWall(kNow, (UINT64)kNow, &word), DAGU_RTC_ERR_RANGE,
               "a zero delta is not encodable (zero is the EMPTY sentinel)");
    CheckEqI32(daguRtcOffsetWordForWall(kNow, (UINT64)kNow - 1ULL, &word), DAGU_RTC_ERR_RANGE,
               "a negative delta does not fit the word");
    CheckEqI32(daguRtcOffsetWordForWall(kNow, (UINT64)kNow + 0x100000000ULL, &word),
               DAGU_RTC_ERR_RANGE, "a delta past 32 bits is refused, not truncated");
    CheckEqI32(daguRtcCheckOffsetWord(kNow, word, NULL), DAGU_RTC_ERR_ARGUMENT,
               "a null wall pointer is refused");
}

/* The end-to-end shape of a boot followed by one settime: the counter advances on its own, the
 * system corrects the clock once, and every later read follows the corrected offset. */
static VOID testSettimeMonotonic(VOID)
{
    UINT64 wall = 0ULL;
    DaguRtcSource source = DAGU_RTC_SOURCE_NONE;
    INT64 offset = 0;
    UINT32 counter = kNow;

    CheckEqI32(daguRtcResolveWall(counter, TRUE, FALSE, 0, 0ULL, &wall, &source), DAGU_RTC_OK,
               "boot: the counter is the wall time");
    CheckEqU64(wall, (UINT64)kNow, "boot: wall == counter");

    /* timed corrects 30 s forward while the counter has advanced 30 s, so the offset is not zero:
     * this is the interesting case, an offset that differs from what a naive wall-counter would be. */
    counter += 30U;
    const UINT64 corrected = (UINT64)kNow + 90ULL;
    CheckEqI32(daguRtcOffsetForWall(corrected, counter, &offset), DAGU_RTC_OK,
               "settime: the offset is learnable");
    CheckEqI32(daguRtcResolveWall(counter, TRUE, TRUE, offset, 0ULL, &wall, &source), DAGU_RTC_OK,
               "after settime the offset resolves");
    CheckEqU64(wall, corrected, "after settime the wall time is the corrected one");
    CheckEqI32((INT32)source, (INT32)DAGU_RTC_SOURCE_OFFSET, "after settime the source is offset");

    /* The counter keeps running on its own: no further settime is needed for it to track. */
    for (UINT32 step = 1U; step <= 3U; step++) {
        counter += 60U;
        CheckEqI32(daguRtcResolveWall(counter, TRUE, TRUE, offset, 0ULL, &wall, &source),
                   DAGU_RTC_OK, "a later read still resolves");
        CheckEqU64(wall, corrected + (UINT64)step * 60ULL, "a later read tracks the counter");
    }
}

static VOID testSourceNames(VOID)
{
    Check(daguRtcSourceName(DAGU_RTC_SOURCE_COUNTER) != NULL, "counter has a name");
    Check(daguRtcSourceName(DAGU_RTC_SOURCE_OFFSET) != NULL, "offset has a name");
    Check(daguRtcSourceName(DAGU_RTC_SOURCE_BUILD_EPOCH) != NULL, "build-epoch has a name");
    Check(daguRtcSourceName(DAGU_RTC_SOURCE_NONE) != NULL, "none has a name");
    Check(daguRtcSourceName(DAGU_RTC_SOURCE_COUNTER)[0] == 'c', "counter's name starts with c");
    Check(daguRtcSourceName(DAGU_RTC_SOURCE_BUILD_EPOCH)[0] == 'b',
          "build-epoch's name starts with b");
}

int main(void)
{
    testRange();
    testDecode();
    testStableRead();
    testResolve();
    testOffsetForWall();
    testOffsetWord();
    testSettimeMonotonic();
    testSourceNames();

    if (gFailures != 0U) {
        std::printf("rtc core host tests: %u failures of %u checks\n", (unsigned)gFailures,
                    (unsigned)gChecks);
        return 1;
    }
    std::printf("rtc core host tests: %u checks, ok\n", (unsigned)gChecks);
    return 0;
}

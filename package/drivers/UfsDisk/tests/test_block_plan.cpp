/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* package/UfsDisk/tests/test_block_plan.cpp
 *
 * Exhaustive host coverage of the pure 512 B -> 4 KiB decomposition (include/UfsBlockPlan.h):
 * a sweep of boundary start sectors x boundary lengths, plus the named edge cases the device hits
 * (single sector, 2 sectors crossing a 4 KiB boundary, LBA 40 4 KiB/128 KiB/1 MiB aligned runs, the
 * 63 -> 64 block full-bitmap wrap, and out-of-range tails).
 *
 * For every accepted plan the test re-derives the decomposition independently and asserts:
 *   - byte-exact conservation (head + middle + tail == count * 512, contiguous buffer offsets),
 *   - head/tail placement (in-block offset, 512 B multiples, distinct physical blocks),
 *   - totalTouchedBlocks4k and firstRelLba4k,
 *   - stripeMask == exactly the set of (lba4k & 63) bits of every touched physical block, so the
 *     engine's ascending lock order covers the whole request.
 */
#include "UfsBlockPlan.h"

#include <stdio.h>
#include <string.h>

using namespace dagu_ufsdisk;

static UINT32 gChecks = 0;
static UINT32 gFailures = 0;

#define CHECK(cond)                                                \
    do {                                                           \
        gChecks += 1U;                                             \
        if (!(cond)) {                                             \
            gFailures += 1U;                                       \
            printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); \
        }                                                          \
    } while (0)

static constexpr UINT64 kCapacityBlocks4k = 1024ULL;
static constexpr UINT64 kCapacitySectors = kCapacityBlocks4k * UFSDISK_SECTORS_PER_PHYS_BLOCK;

/* Independent re-derivation of the mask contract: bit b set iff some touched LBA maps to b. */
static UINT64 expectedMask(UINT64 firstRelLba4k, UINT64 touchedBlocks4k)
{
    UINT64 mask = 0ULL;
    for (UINT64 i = 0ULL; i < touchedBlocks4k; ++i) {
        mask |= (1ULL << static_cast<unsigned>((firstRelLba4k + i) & (UFSDISK_STRIPE_COUNT - 1U)));
    }
    return mask;
}

/* Full invariant set for one accepted plan. Returns the number of checks it made. */
static void verifyPlan(UINT64 sector512, UINT64 count512, const BlockIoPlan &p)
{
    const UINT64 totalBytes = count512 * UFSDISK_LOGICAL_SECTOR_BYTES;
    const UINT64 firstLba = sector512 / UFSDISK_SECTORS_PER_PHYS_BLOCK;
    const UINT64 endSector = sector512 + count512;
    const UINT64 lastLba = (endSector - 1ULL) / UFSDISK_SECTORS_PER_PHYS_BLOCK;

    CHECK(p.valid);
    CHECK(p.totalBytes == totalBytes);
    CHECK(p.firstRelLba4k == firstLba);
    CHECK(p.totalTouchedBlocks4k == (lastLba - firstLba + 1ULL));

    UINT64 rel = firstLba;
    UINT64 bufOff = 0ULL;

    const BOOL expectHead = ((sector512 % UFSDISK_SECTORS_PER_PHYS_BLOCK) != 0ULL) ||
                            (count512 < UFSDISK_SECTORS_PER_PHYS_BLOCK);
    CHECK(p.head.present == expectHead);

    if (p.head.present) {
        CHECK(p.head.relLba4k == rel);
        CHECK(p.head.bufByteOffset == 0ULL);
        CHECK(p.head.inBlockOffset ==
              static_cast<UINT32>((sector512 % UFSDISK_SECTORS_PER_PHYS_BLOCK) * 512ULL));
        CHECK(p.head.byteLength % 512U == 0U);
        CHECK(p.head.byteLength >= 512U && p.head.byteLength <= 3584U);
        CHECK(static_cast<UINT64>(p.head.inBlockOffset) + p.head.byteLength <= 4096ULL);
        bufOff += p.head.byteLength;
        rel += 1ULL;
    } else {
        CHECK(p.head.byteLength == 0U);
    }

    const UINT64 sectorsAfterHead = count512 - (p.head.present ? p.head.byteLength / 512ULL : 0ULL);
    const UINT64 expectFullBlocks = sectorsAfterHead / UFSDISK_SECTORS_PER_PHYS_BLOCK;
    CHECK(p.middle.blocks4k == expectFullBlocks);

    if (p.middle.blocks4k > 0ULL) {
        CHECK(p.middle.relLba4k == rel);
        CHECK(p.middle.bufByteOffset == bufOff);
        CHECK((p.middle.relLba4k % 1ULL) == 0ULL);
        bufOff += p.middle.blocks4k * UFSDISK_PHYS_BLOCK_BYTES;
        rel += p.middle.blocks4k;
    } else {
        CHECK(p.middle.bufByteOffset == 0ULL);
    }

    const UINT64 sectorsAfterMiddle =
        sectorsAfterHead - p.middle.blocks4k * UFSDISK_SECTORS_PER_PHYS_BLOCK;
    CHECK(p.tail.present == (sectorsAfterMiddle != 0ULL));

    if (p.tail.present) {
        CHECK(p.tail.relLba4k == rel);
        CHECK(p.tail.bufByteOffset == bufOff);
        CHECK(p.tail.inBlockOffset == 0U);
        CHECK(p.tail.byteLength == static_cast<UINT32>(sectorsAfterMiddle * 512ULL));
        CHECK(p.tail.byteLength >= 512U && p.tail.byteLength <= 3584U);
        bufOff += p.tail.byteLength;
        rel += 1ULL;
    } else {
        CHECK(p.tail.byteLength == 0U);
    }

    /* Byte-exact conservation: nothing lost, nothing invented, nothing overlapping. */
    CHECK(bufOff == totalBytes);
    CHECK(rel == lastLba + 1ULL);
    CHECK(rel - firstLba == p.totalTouchedBlocks4k);
    if (p.head.present && p.tail.present) {
        CHECK(p.head.relLba4k != p.tail.relLba4k);
    }
    if (p.head.present) {
        CHECK(p.head.relLba4k < kCapacityBlocks4k);
    }
    if (p.middle.blocks4k > 0ULL) {
        CHECK(p.middle.relLba4k + p.middle.blocks4k <= kCapacityBlocks4k);
    }
    if (p.tail.present) {
        CHECK(p.tail.relLba4k < kCapacityBlocks4k);
    }

    /* Stripe mask: engine locking must cover exactly the touched physical blocks. */
    const UINT64 wantMask = expectedMask(firstLba, p.totalTouchedBlocks4k);
    CHECK(p.stripeMask == wantMask);
    CHECK(p.stripeMask == computeStripeMask(firstLba, p.totalTouchedBlocks4k));
    CHECK(p.stripeMask != 0ULL);
    for (unsigned bit = 0U; bit < UFSDISK_STRIPE_COUNT; ++bit) {
        const BOOL wantBit = (wantMask & (1ULL << bit)) != 0ULL;
        const BOOL gotBit = (p.stripeMask & (1ULL << bit)) != 0ULL;
        if (wantBit != gotBit) {
            gFailures += 1U;
            printf("FAIL mask bit %u (sector=%llu count=%llu)\n", bit,
                   static_cast<unsigned long long>(sector512),
                   static_cast<unsigned long long>(count512));
        }
        gChecks += 1U;
    }
}

static void expectRejected(UINT64 sector512, UINT64 count512)
{
    BlockIoPlan plan{};
    CHECK(!planBlockIo(sector512, count512, kCapacitySectors, &plan));
}

static void testSweep(void)
{
    static const UINT64 starts[] = {
        0ULL, 1ULL, 2ULL, 3ULL, 6ULL, 7ULL, 8ULL, 9ULL, 15ULL, 16ULL, 23ULL, 24ULL,
        63ULL * 8ULL + 5ULL, 64ULL * 8ULL, 320ULL, 321ULL, 1023ULL * 8ULL, kCapacitySectors - 1ULL,
    };
    static const UINT64 counts[] = {
        1ULL, 2ULL, 3ULL, 4ULL, 6ULL, 7ULL, 8ULL, 9ULL, 10ULL, 15ULL, 16ULL, 17ULL,
        63ULL, 64ULL, 65ULL, 255ULL, 256ULL, 257ULL,
    };

    BlockIoPlan plan{};
    for (UINTN s = 0U; s < sizeof(starts) / sizeof(starts[0]); ++s) {
        for (UINTN c = 0U; c < sizeof(counts) / sizeof(counts[0]); ++c) {
            const UINT64 sector = starts[s];
            const UINT64 count = counts[c];
            if (count > (kCapacitySectors - sector)) {
                expectRejected(sector, count);
                continue;
            }
            memset(&plan, 0, sizeof(plan));
            CHECK(planBlockIo(sector, count, kCapacitySectors, &plan));
            verifyPlan(sector, count, plan);

            /* The same request at the very end of the capacity must stay exact. */
            const UINT64 tailSector = kCapacitySectors - count;
            memset(&plan, 0, sizeof(plan));
            CHECK(planBlockIo(tailSector, count, kCapacitySectors, &plan));
            verifyPlan(tailSector, count, plan);
        }
    }
}

static void testNamedCases(void)
{
    BlockIoPlan plan{};

    /* Single sector in the middle of a 4 KiB block: pure head RMW, no middle, no tail. */
    memset(&plan, 0, sizeof(plan));
    CHECK(planBlockIo(3ULL, 1ULL, kCapacitySectors, &plan));
    verifyPlan(3ULL, 1ULL, plan);
    CHECK(plan.head.present && !plan.tail.present && plan.middle.blocks4k == 0ULL);
    CHECK(plan.head.inBlockOffset == 3U * 512U);
    CHECK(plan.head.byteLength == 512U);
    CHECK(plan.stripeMask == (1ULL << (0ULL & 63ULL)));

    /* Two sectors straddling a 4 KiB boundary: head (1 sector @3584) + tail (1 sector @0). */
    memset(&plan, 0, sizeof(plan));
    CHECK(planBlockIo(7ULL, 2ULL, kCapacitySectors, &plan));
    verifyPlan(7ULL, 2ULL, plan);
    CHECK(plan.head.present && plan.tail.present && plan.middle.blocks4k == 0ULL);
    CHECK(plan.head.inBlockOffset == 3584U);
    CHECK(plan.head.byteLength == 512U);
    CHECK(plan.tail.inBlockOffset == 0U);
    CHECK(plan.tail.byteLength == 512U);
    CHECK(plan.tail.relLba4k == plan.head.relLba4k + 1ULL);
    CHECK(plan.stripeMask == 0x3ULL);

    /* LBA 40, 4 KiB aligned (APFS): middle only, zero RMW phases, one stripe bit. */
    memset(&plan, 0, sizeof(plan));
    CHECK(planBlockIo(320ULL, 8ULL, kCapacitySectors, &plan));
    verifyPlan(320ULL, 8ULL, plan);
    CHECK(!plan.head.present && !plan.tail.present);
    CHECK(plan.middle.blocks4k == 1ULL);
    CHECK(plan.middle.relLba4k == 40ULL);
    CHECK(plan.stripeMask == (1ULL << 40U));

    /* LBA 40, 128 KiB aligned: 32 middle blocks spanning stripes 40..71 (mod 64). */
    memset(&plan, 0, sizeof(plan));
    CHECK(planBlockIo(320ULL, 256ULL, kCapacitySectors, &plan));
    verifyPlan(320ULL, 256ULL, plan);
    CHECK(plan.middle.blocks4k == 32ULL);
    CHECK(!plan.head.present && !plan.tail.present);
    CHECK(plan.stripeMask == expectedMask(40ULL, 32ULL));
    CHECK((plan.stripeMask & (1ULL << 40U)) != 0ULL);
    CHECK((plan.stripeMask & (1ULL << 7U)) != 0ULL); /* 71 & 63 == 7, the wrap */

    /* LBA 40, 1 MiB aligned: 256 middle blocks => every stripe covered. */
    memset(&plan, 0, sizeof(plan));
    CHECK(planBlockIo(320ULL, 2048ULL, kCapacitySectors, &plan));
    verifyPlan(320ULL, 2048ULL, plan);
    CHECK(plan.middle.blocks4k == 256ULL);
    CHECK(plan.stripeMask == ~0ULL);

    /* 63 -> 64 block wrap: starting on the last stripe with a full stripe count wraps to all bits. */
    memset(&plan, 0, sizeof(plan));
    CHECK(planBlockIo(63ULL * 8ULL, 64ULL * 8ULL, kCapacitySectors, &plan));
    verifyPlan(63ULL * 8ULL, 64ULL * 8ULL, plan);
    CHECK(plan.middle.blocks4k == 64ULL);
    CHECK(plan.stripeMask == ~0ULL);

    /* 63 blocks from stripe 63: bits 63 and 0..61 set, bit 62 clear. */
    memset(&plan, 0, sizeof(plan));
    CHECK(planBlockIo(63ULL * 8ULL, 63ULL * 8ULL, kCapacitySectors, &plan));
    verifyPlan(63ULL * 8ULL, 63ULL * 8ULL, plan);
    CHECK((plan.stripeMask & (1ULL << 63U)) != 0ULL);
    CHECK((plan.stripeMask & (1ULL << 62U)) == 0ULL);
    CHECK(plan.stripeMask == (expectedMask(63ULL, 63ULL)));

    /* Zero length is a valid no-op plan with an empty mask. */
    memset(&plan, 0, sizeof(plan));
    CHECK(planBlockIo(320ULL, 0ULL, kCapacitySectors, &plan));
    CHECK(plan.valid);
    CHECK(plan.totalBytes == 0ULL);
    CHECK(plan.stripeMask == 0ULL);
    CHECK(!plan.head.present && !plan.tail.present && plan.middle.blocks4k == 0ULL);

    /* Tail sector exactly at capacity - 1 with count 1. */
    memset(&plan, 0, sizeof(plan));
    CHECK(planBlockIo(kCapacitySectors - 1ULL, 1ULL, kCapacitySectors, &plan));
    verifyPlan(kCapacitySectors - 1ULL, 1ULL, plan);
    CHECK(plan.head.present && !plan.middle.blocks4k);

    /* Out-of-range and overflow rejection. */
    expectRejected(kCapacitySectors, 1ULL);
    expectRejected(kCapacitySectors - 4ULL, 8ULL);
    expectRejected(kCapacitySectors - 1ULL, 2ULL);
    expectRejected(0ULL, kCapacitySectors + 1ULL);
    expectRejected(~0ULL, 1ULL);
    expectRejected(0ULL, ~0ULL);
    expectRejected(0ULL, (~0ULL / UFSDISK_LOGICAL_SECTOR_BYTES) + 2ULL);

    /* Null output pointer. */
    CHECK(!planBlockIo(0ULL, 1ULL, kCapacitySectors, nullptr));

    /* computeStripeMask corner cases. */
    CHECK(computeStripeMask(0ULL, 0ULL) == 0ULL);
    CHECK(computeStripeMask(0ULL, UFSDISK_STRIPE_COUNT) == ~0ULL);
    CHECK(computeStripeMask(0ULL, UFSDISK_STRIPE_COUNT + 100ULL) == ~0ULL);
    CHECK(computeStripeMask(63ULL, 2ULL) == ((1ULL << 63U) | 1ULL));
    CHECK(computeStripeMask(5ULL, 1ULL) == (1ULL << 5U));
}

int main(void)
{
    printf("== UfsDisk host tests: 512 B -> 4 KiB plan conservation + stripe mask coverage\n");
    testSweep();
    testNamedCases();

    if (gFailures != 0U) {
        printf("FAIL: %u of %u checks failed\n", gFailures, gChecks);
        return 1;
    }
    printf("PASS: %u checks\n", gChecks);
    return 0;
}

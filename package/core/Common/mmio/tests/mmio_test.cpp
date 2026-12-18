/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host unit tests for package/core/Common/mmio -- the shared MMIO base every dagu driver's register
 * access is supposed to go through.
 *
 * No IOKit, no device. The kernel half (IOMemoryDescriptor + createMappingInTask) is compiled
 * out, so the suite drives the real DaguMmio.cpp and exercises:
 *
 *   - the one-byte TAS lock (plain, try, and the "already held" observation);
 *   - the register accessors over a fixed fake register file: 32- and 64-bit round trips, the
 *     raw variants, and the unaligned/out-of-window guards -- including the wrapping-offset case
 *     that a naive `offset + width <= bytes` check would wave through;
 *   - the read-modify-write trio, with the property that matters: bits outside the mask are
 *     preserved byte for byte (a TLMM `ctl` write must not disturb the neighbouring fields);
 *   - bounded polling: immediate hit, hit on the Nth try (the delay counter proves N-1 waits),
 *     timeout with outLast, tries == 0, and the "expected outside mask" caller bug;
 *   - daguMmioMapOnce(): the three-state machine, idempotency (one map for N callers -- the
 *     mapper call counter is the assertion), refusal to remap a different range, failure
 *     recovery back to UNMAPPED, and the "mapper returns TRUE but sets no VA" broken-mapper
 *     case that would otherwise produce a READY window whose every access is dropped.
 *
 * The mapper is injected through daguMmioSetMapper(), which is the same hook a non-XNU platform
 * port would use; daguMmioBindHostWindow() is what actually points a window at the fake file.
 *
 * Build (macOS -- the ad-hoc signature flag is required, an unsigned arm64 binary is killed):
 *   clang++ -std=c++20 -fno-exceptions -fno-rtti -Wall -Wextra -Werror -Wl,-adhoc_codesign \
 *       -I package/core/Common -I package/core/Common/mmio \
 *       package/core/Common/mmio/tests/mmio_test.cpp package/core/Common/mmio/DaguMmio.cpp \
 *       -o /tmp/test_mmio
 */
#define DAGU_MMIO_HOST_TEST 1 /* a host TU must never be able to pull in IOKit */
#include "DaguMmio.h"

#include <cstdio>
#include <cstring>

static int g_checks;
static int g_failures;

#define CHECK(cond)                                                     \
    do {                                                                \
        ++g_checks;                                                     \
        if (!(cond)) {                                                  \
            ++g_failures;                                               \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        }                                                               \
    } while (0)

static void checkU32(const char* what, UINT32 got, UINT32 want, int line)
{
    ++g_checks;
    if (got != want) {
        ++g_failures;
        std::printf("FAIL %s:%d: %s got 0x%08x (%u) want 0x%08x (%u)\n", __FILE__, line, what,
                    (unsigned)got, (unsigned)got, (unsigned)want, (unsigned)want);
    }
}

static void checkU64(const char* what, UINT64 got, UINT64 want, int line)
{
    ++g_checks;
    if (got != want) {
        ++g_failures;
        std::printf("FAIL %s:%d: %s got 0x%016llx want 0x%016llx\n", __FILE__, line, what,
                    (unsigned long long)got, (unsigned long long)want);
    }
}

#define CHECK_U32(got, want) checkU32(#got, (UINT32)(got), (UINT32)(want), __LINE__)
#define CHECK_U64(got, want) checkU64(#got, (UINT64)(got), (UINT64)(want), __LINE__)
#define SECTION(name) std::printf("== %s\n", name)

/* ========================================================================================= */
/* fake register file                                                                         */
/* ========================================================================================= */

/* 4 KiB of "device" registers. alignas(8) so the 64-bit accessors get a genuinely 8-byte
 * aligned base: an unaligned fake would make the alignment guard unreachable-by-construction
 * and the test would be asserting something the buffer, not the code, decided. */
constexpr UINT32 kWindowBytes = 0x1000u;
constexpr UINT32 kWords = kWindowBytes / 4u;

struct FakeRegs {
    alignas(8) UINT32 words[kWords];
    UINT32 poke(UINT32 index, UINT32 value);
};

UINT32 FakeRegs::poke(UINT32 index, UINT32 value)
{
    UINT32 old = words[index];

    words[index] = value;
    return old;
}

static FakeRegs g_regs;
static FakeRegs g_small;

/* Everything the mapper hook needs to say about a call. */
struct MapProbe {
    int calls;
    int failuresLeft;
    BOOL trueWithoutVa;
    UINT64 lastPhys;
    UINT32 lastBytes;
    UINT32 lastCache;
    volatile UINT8* va;
};

static MapProbe g_probe;

static void probeReset(VOID* va)
{
    g_probe.calls = 0;
    g_probe.failuresLeft = 0;
    g_probe.trueWithoutVa = FALSE;
    g_probe.lastPhys = 0u;
    g_probe.lastBytes = 0u;
    g_probe.lastCache = 0u;
    g_probe.va = (volatile UINT8*)va;
}

static BOOL probeMapper(DaguMmioWindow* win, UINT64 phys, UINT32 bytes, UINT32 cacheMode)
{
    ++g_probe.calls;
    g_probe.lastPhys = phys;
    g_probe.lastBytes = bytes;
    g_probe.lastCache = cacheMode;
    if (g_probe.failuresLeft > 0) {
        --g_probe.failuresLeft;
        return FALSE;
    }
    if (g_probe.trueWithoutVa == TRUE) return TRUE; /* broken mapper: claims success, no VA */
    win->desc = nullptr;
    win->map = nullptr;
    win->va = g_probe.va;
    return TRUE;
}

/* ========================================================================================= */
/* 1. the one-byte lock                                                                       */
/* ========================================================================================= */

static DaguMmioLock g_staticLock; /* .bss: no initialiser, no constructor */

static void testLock()
{
    SECTION("lock: acquire / release / try / held");

    /* A .bss lock is born unlocked because the byte is zero. This is the property that lets a
     * driver use one before any IOKit object exists. */
    CHECK(daguMmioLockHeld(&g_staticLock) == FALSE);
    CHECK(g_staticLock.locked == 0u);

    daguMmioLockAcquire(&g_staticLock);
    CHECK(daguMmioLockHeld(&g_staticLock) == TRUE);
    CHECK(g_staticLock.locked != 0u);
    /* The lock is exclusive: a second taker must fail while the first holds it. */
    CHECK(daguMmioLockTryAcquire(&g_staticLock) == FALSE);
    daguMmioLockRelease(&g_staticLock);
    CHECK(daguMmioLockHeld(&g_staticLock) == FALSE);
    CHECK(g_staticLock.locked == 0u);

    CHECK(daguMmioLockTryAcquire(&g_staticLock) == TRUE);
    CHECK(daguMmioLockHeld(&g_staticLock) == TRUE);
    daguMmioLockRelease(&g_staticLock);
    CHECK(daguMmioLockHeld(&g_staticLock) == FALSE);

    /* Re-acquire after release: the store in __atomic_clear must be what a later
     * test_and_set sees (the classic "cleared the wrong byte width" bug). */
    daguMmioLockAcquire(&g_staticLock);
    CHECK(daguMmioLockHeld(&g_staticLock) == TRUE);
    daguMmioLockRelease(&g_staticLock);
    CHECK(daguMmioLockHeld(&g_staticLock) == FALSE);

    /* DAGU_MMIO_LOCK_INIT for an automatic or struct-member instance. */
    DaguMmioLock local = DAGU_MMIO_LOCK_INIT;

    CHECK(daguMmioLockHeld(&local) == FALSE);
    daguMmioLockAcquire(&local);
    CHECK(daguMmioLockHeld(&local) == TRUE);
    daguMmioLockRelease(&local);
    CHECK(daguMmioLockHeld(&local) == FALSE);
}

/* ========================================================================================= */
/* 2. host binding and the state field                                                        */
/* ========================================================================================= */

static void testBind()
{
    SECTION("window: bind / rebind / unmap");

    DaguMmioWindow win = DAGU_MMIO_WINDOW_INIT;

    CHECK(win.state == DAGU_MMIO_STATE_UNMAPPED);
    CHECK(win.va == nullptr);
    CHECK(win.bytes == 0u);
    CHECK(daguMmioIsReady(&win) == FALSE);

    CHECK(daguMmioBindHostWindow(nullptr, 0x1000u, g_regs.words, kWindowBytes) == FALSE);
    CHECK(daguMmioBindHostWindow(&win, 0x1000u, nullptr, kWindowBytes) == FALSE);
    CHECK(daguMmioBindHostWindow(&win, 0x1000u, g_regs.words, 0u) == FALSE);
    CHECK(win.state == DAGU_MMIO_STATE_UNMAPPED);

    CHECK(daguMmioBindHostWindow(&win, 0x1000u, g_regs.words, kWindowBytes) == TRUE);
    CHECK(win.state == DAGU_MMIO_STATE_READY);
    CHECK(daguMmioIsReady(&win) == TRUE);
    CHECK_U64(win.phys, 0x1000u);
    CHECK_U32(win.bytes, kWindowBytes);
    /* The default an unset window already had: device registers are cache-inhibit. */
    CHECK_U32(win.flags, DAGU_MMIO_CACHE_INHIBIT);
    CHECK(win.va != nullptr);

    /* Binding an already-READY window is refused: silently re-pointing the VA would change the
     * registers under every live user of the window. */
    CHECK(daguMmioBindHostWindow(&win, 0x2000u, g_small.words, 16u) == FALSE);
    CHECK_U64(win.phys, 0x1000u);
    CHECK_U32(win.bytes, kWindowBytes);

    daguMmioUnmap(&win);
    CHECK(win.state == DAGU_MMIO_STATE_UNMAPPED);
    CHECK(win.va == nullptr);
    CHECK(win.bytes == 0u);
    CHECK(win.flags == DAGU_MMIO_CACHE_INHIBIT);
    CHECK(daguMmioIsReady(&win) == FALSE);

    /* Unmapping twice is a no-op, not a crash. */
    daguMmioUnmap(&win);
    CHECK(win.state == DAGU_MMIO_STATE_UNMAPPED);
    daguMmioUnmap(nullptr);
    CHECK(TRUE);

    /* Unmap really returns the window to use: it can be bound again to another range. */
    CHECK(daguMmioBindHostWindow(&win, 0x9000u, g_small.words, 16u) == TRUE);
    CHECK_U64(win.phys, 0x9000u);
    CHECK_U32(win.bytes, 16u);
    daguMmioUnmap(&win);
}

/* ========================================================================================= */
/* 3. register accessors                                                                      */
/* ========================================================================================= */

static void testAccessors()
{
    SECTION("access: rd32 / wr32 / rd64 / wr64 (+ raw, + barriers)");

    DaguMmioWindow win = DAGU_MMIO_WINDOW_INIT;

    for (UINT32 i = 0u; i < kWords; ++i) g_regs.poke(i, 0u);
    CHECK(daguMmioBindHostWindow(&win, 0x40000000u, g_regs.words, kWindowBytes) == TRUE);

    /* 32-bit round trip through the accessor, and confirmation that it landed in the memory the
     * window claims to describe (a mapping to the wrong base is the bug this catches). */
    daguMmioWr32(&win, 0x00u, 0xDEADBEEFu);
    CHECK_U32(daguMmioRd32(&win, 0x00u), 0xDEADBEEFu);
    CHECK_U32(g_regs.words[0], 0xDEADBEEFu);

    daguMmioWr32(&win, 0x04u, 0x01234567u);
    CHECK_U32(daguMmioRd32(&win, 0x04u), 0x01234567u);
    CHECK_U32(g_regs.words[1], 0x01234567u);

    /* A register written by someone else (the fake hardware) is visible through the window. */
    g_regs.poke(2u, 0xA5A5A5A5u);
    CHECK_U32(daguMmioRd32(&win, 0x08u), 0xA5A5A5A5u);

    /* Raw variants do exactly the same access, just without the trailing fence. */
    daguMmioWr32Raw(&win, 0x0Cu, 0xCAFEF00Du);
    CHECK_U32(daguMmioRd32Raw(&win, 0x0Cu), 0xCAFEF00Du);
    CHECK_U32(g_regs.words[3], 0xCAFEF00Du);

    /* Both barriers must be callable on their own (a batch caller issues writes, then one). */
    daguMmioWr32Raw(&win, 0x10u, 0x11111111u);
    daguMmioWr32Raw(&win, 0x14u, 0x22222222u);
    daguMmioBarrierWrite();
    daguMmioBarrierFull();
    CHECK_U32(daguMmioRd32(&win, 0x10u), 0x11111111u);
    CHECK_U32(daguMmioRd32(&win, 0x14u), 0x22222222u);

    /* 64-bit access: one 8-byte store, little-endian on both arm64 and the host. */
    daguMmioWr64(&win, 0x20u, 0x1122334455667788ull);
    CHECK_U64(daguMmioRd64(&win, 0x20u), 0x1122334455667788ull);
    CHECK_U32(g_regs.words[8], 0x55667788u);
    CHECK_U32(g_regs.words[9], 0x11223344u);

    daguMmioWr64Raw(&win, 0x28u, 0x99AABBCCDDEEFF00ull);
    CHECK_U64(daguMmioRd64Raw(&win, 0x28u), 0x99AABBCCDDEEFF00ull);

    /* The last word of the window is a legal 4-byte access; the last 8 bytes are a legal
     * 8-byte access. An off-by-one in the bounds check shows up right here. */
    daguMmioWr32(&win, kWindowBytes - 4u, 0xFEEDFACEu);
    CHECK_U32(daguMmioRd32(&win, kWindowBytes - 4u), 0xFEEDFACEu);
    daguMmioWr64(&win, kWindowBytes - 8u, 0x0011223344556677ull);
    CHECK_U64(daguMmioRd64(&win, kWindowBytes - 8u), 0x0011223344556677ull);

    daguMmioUnmap(&win);

    /* A minimum-size window: 8 bytes holds exactly one 64-bit register. */
    DaguMmioWindow small = DAGU_MMIO_WINDOW_INIT;

    CHECK(daguMmioBindHostWindow(&small, 0x1000u, g_small.words, 8u) == TRUE);
    daguMmioWr64(&small, 0u, 0xFFFFFFFFFFFFFFFFull);
    CHECK_U64(daguMmioRd64(&small, 0u), 0xFFFFFFFFFFFFFFFFull);
    CHECK_U32(daguMmioRd32(&small, 4u), 0xFFFFFFFFu);
    /* No 8-byte access fits at offset 4 of an 8-byte window. */
    CHECK(daguMmioAccessOk(&small, 4u, 8u) == FALSE);
    CHECK_U64(daguMmioRd64(&small, 4u), 0u);
    daguMmioUnmap(&small);
}

/* ========================================================================================= */
/* 4. bounds and alignment guards                                                             */
/* ========================================================================================= */

static void testGuards()
{
    SECTION("guards: out of window, unaligned, wrapping offsets");

    DaguMmioWindow win = DAGU_MMIO_WINDOW_INIT;

    for (UINT32 i = 0u; i < 8u; ++i) g_regs.poke(i, 0x100u + i);
    CHECK(daguMmioBindHostWindow(&win, 0u, g_regs.words, 16u) == TRUE);

    /* Alignment: 4-byte needs 4, 8-byte needs 8. */
    CHECK(daguMmioAligned(0u, 4u) == TRUE);
    CHECK(daguMmioAligned(4u, 4u) == TRUE);
    CHECK(daguMmioAligned(2u, 4u) == FALSE);
    CHECK(daguMmioAligned(8u, 8u) == TRUE);
    CHECK(daguMmioAligned(4u, 8u) == FALSE);
    CHECK(daguMmioAligned(0u, 3u) == FALSE); /* not a power of two */
    CHECK(daguMmioAligned(0u, 0u) == FALSE);

    /* Bounds: [0,16) accepts 12+4 and 8+8, rejects 16+4, 12+8 and 14+4. */
    CHECK(daguMmioAccessOk(&win, 12u, 4u) == TRUE);
    CHECK(daguMmioAccessOk(&win, 8u, 8u) == TRUE);
    CHECK(daguMmioAccessOk(&win, 16u, 4u) == FALSE);
    CHECK(daguMmioAccessOk(&win, 12u, 8u) == FALSE);
    CHECK(daguMmioAccessOk(&win, 14u, 4u) == FALSE);
    CHECK(daguMmioBoundsOk(&win, 0u, 0u) == FALSE);

    /* The wrapping case: 0xFFFFFFF8 + 4 overflows UINT32. A check written as
     * `offset + width <= bytes` passes it; the subtraction form must not. */
    CHECK(daguMmioAccessOk(&win, 0xFFFFFFF8u, 4u) == FALSE);
    CHECK(daguMmioAccessOk(&win, 0xFFFFFFFCu, 4u) == FALSE);
    CHECK(daguMmioAccessOk(&win, 0xFFFFFFFCu, 8u) == FALSE);
    CHECK(daguMmioAccessOk(&win, 0xFFFFFFFFu, 1u) == FALSE);

    /* A rejected read returns 0 and does not touch anything. */
    CHECK_U32(daguMmioRd32(&win, 16u), 0u);
    CHECK_U32(daguMmioRd32(&win, 0xFFFFFFF8u), 0u);
    CHECK_U32(daguMmioRd32(&win, 2u), 0u); /* unaligned */
    CHECK_U64(daguMmioRd64(&win, 4u), 0u);

    /* A rejected write is dropped: neither the register it named nor its neighbour moves. */
    daguMmioWr32(&win, 16u, 0xFFFFFFFFu);
    CHECK_U32(g_regs.words[4], 0x104u); /* the word just past the window is untouched */
    daguMmioWr32(&win, 2u, 0xFFFFFFFFu);
    CHECK_U32(g_regs.words[0], 0x100u); /* the unaligned target is untouched */
    daguMmioWr64(&win, 12u, 0xFFFFFFFFFFFFFFFFull);
    CHECK_U32(g_regs.words[3], 0x103u);
    daguMmioWr64(&win, 4u, 0xFFFFFFFFFFFFFFFFull);
    CHECK_U32(g_regs.words[1], 0x101u);

    /* NULL window: every predicate says no, every accessor is inert. */
    CHECK(daguMmioIsReady(nullptr) == FALSE);
    CHECK(daguMmioBoundsOk(nullptr, 0u, 4u) == FALSE);
    CHECK(daguMmioAccessOk(nullptr, 0u, 4u) == FALSE);
    CHECK_U32(daguMmioRd32(nullptr, 0u), 0u);
    daguMmioWr32(nullptr, 0u, 0xFFFFFFFFu);
    CHECK_U32(daguMmioPoll32(nullptr, 0u, 1u, 1u, 4u, 0u, nullptr, nullptr), FALSE);

    daguMmioUnmap(&win);

    /* An UNMAPPED window has no VA, so it is rejected for the same reason an out-of-window
     * offset is: there is nothing to access. */
    for (UINT32 i = 0u; i < 8u; ++i) g_regs.poke(i, 0x200u + i);
    CHECK(daguMmioAccessOk(&win, 0u, 4u) == FALSE);
    CHECK_U32(daguMmioRd32(&win, 0u), 0u);
    daguMmioWr32(&win, 0u, 0xFFFFFFFFu);
    CHECK_U32(g_regs.words[0], 0x200u); /* still untouched after the unmap */

    CHECK(daguMmioAccessOk(&win, 0u, 4u) == FALSE);
    CHECK(daguMmioBindHostWindow(&win, 0u, g_regs.words, 16u) == TRUE);
    CHECK(daguMmioAccessOk(&win, 0u, 4u) == TRUE);
    daguMmioUnmap(&win);
}

/* ========================================================================================= */
/* 5. read-modify-write                                                                       */
/* ========================================================================================= */

static void testReadModifyWrite()
{
    SECTION("rmw: set / clear / update-field, unmasked bits preserved");

    DaguMmioWindow win = DAGU_MMIO_WINDOW_INIT;
    DaguMmioLock lock = DAGU_MMIO_LOCK_INIT;

    for (UINT32 i = 0u; i < 8u; ++i) g_regs.poke(i, 0u);
    CHECK(daguMmioBindHostWindow(&win, 0u, g_regs.words, 32u) == TRUE);

    /* The register starts with fields the RMW must not disturb. */
    g_regs.poke(0u, 0xA5A5FFF0u);

    CHECK_U32(daguMmioSetBits32(&win, 0u, 0x0000000Fu, &lock), 0xA5A5FFFFu);
    CHECK_U32(g_regs.words[0], 0xA5A5FFFFu); /* every bit above the mask survived */

    /* Idempotent: setting bits already set changes nothing. */
    CHECK_U32(daguMmioSetBits32(&win, 0u, 0x0000000Fu, &lock), 0xA5A5FFFFu);

    CHECK_U32(daguMmioClearBits32(&win, 0u, 0x0000FF00u, &lock), 0xA5A500FFu);
    CHECK_U32(g_regs.words[0], 0xA5A500FFu);
    CHECK_U32(daguMmioClearBits32(&win, 0u, 0x0000FF00u, &lock), 0xA5A500FFu);

    /* The TLMM `ctl` shape: a 2-bit field at 9:8 inside a register of unrelated fields. */
    CHECK_U32(daguMmioUpdateField32(&win, 0u, 0x00000300u, 0x00000200u, &lock), 0xA5A502FFu);
    CHECK_U32(g_regs.words[0], 0xA5A502FFu);

    /* Value bits outside the mask are ignored, not OR-ed in: the field write must be exactly
     * `value & mask`, which is what stops a caller passing 0xFFFFFFFF from flattening the rest
     * of the register. */
    CHECK_U32(daguMmioUpdateField32(&win, 0u, 0x00000300u, 0xFFFFFFFFu, &lock), 0xA5A503FFu);
    CHECK_U32(g_regs.words[0], 0xA5A503FFu);

    /* Clearing a field: mask 0x300, value 0. */
    CHECK_U32(daguMmioUpdateField32(&win, 0u, 0x00000300u, 0x00000000u, &lock), 0xA5A500FFu);
    CHECK_U32(g_regs.words[0], 0xA5A500FFu);

    /* The lock is not held after any of the helpers returns, including on the "value already
     * correct" paths. A leaked lock here deadlocks the next caller silently. */
    CHECK(daguMmioLockHeld(&lock) == FALSE);

    /* Without a lock the same operations must still work (single-owner registers). */
    g_regs.poke(1u, 0x00000000u);
    CHECK_U32(daguMmioSetBits32(&win, 4u, 0x80000000u, nullptr), 0x80000000u);
    CHECK_U32(daguMmioClearBits32(&win, 4u, 0x80000000u, nullptr), 0x00000000u);
    CHECK_U32(daguMmioUpdateField32(&win, 4u, 0x000000FFu, 0x00000042u, nullptr), 0x00000042u);
    CHECK_U32(g_regs.words[1], 0x00000042u);

    /* A rejected access returns 0 and does not take (or leave held) the lock: the guard runs
     * before the acquire on purpose. */
    CHECK_U32(daguMmioSetBits32(&win, 32u, 0xFFFFFFFFu, &lock), 0u);
    CHECK(daguMmioLockHeld(&lock) == FALSE);
    CHECK_U32(daguMmioClearBits32(&win, 2u, 0xFFFFFFFFu, &lock), 0u);
    CHECK(daguMmioLockHeld(&lock) == FALSE);
    CHECK_U32(daguMmioUpdateField32(&win, 33u, 0xFFu, 0xFFu, &lock), 0u);
    CHECK(daguMmioLockHeld(&lock) == FALSE);

    daguMmioUnmap(&win);

    /* An UNMAPPED window is rejected the same way. */
    CHECK_U32(daguMmioSetBits32(&win, 0u, 0xFFFFFFFFu, &lock), 0u);
    CHECK(daguMmioLockHeld(&lock) == FALSE);
    CHECK_U32(g_regs.words[0], 0xA5A500FFu);
}

/* ========================================================================================= */
/* 6. bounded polling                                                                         */
/* ========================================================================================= */

struct PollProbe {
    int delays;
    UINT32 lastDelayUs;
    /* When non-zero, the register is set to this value on that delay call, simulating hardware
     * that completes after N polls. */
    int hitOnDelay;
    UINT32 hitValue;
    UINT32 hitOffset;
    DaguMmioWindow* win;
};

static PollProbe g_poll;

static void pollDelay(UINT32 microseconds)
{
    ++g_poll.delays;
    g_poll.lastDelayUs = microseconds;
    if (g_poll.hitOnDelay > 0 && g_poll.delays >= g_poll.hitOnDelay) {
        g_regs.poke(g_poll.hitOffset / 4u, g_poll.hitValue);
    }
}

static void pollReset()
{
    g_poll.delays = 0;
    g_poll.lastDelayUs = 0u;
    g_poll.hitOnDelay = 0;
    g_poll.hitValue = 0u;
    g_poll.hitOffset = 0u;
    g_poll.win = nullptr;
}

static void testPoll()
{
    SECTION("poll: immediate hit, delayed hit, timeout, outLast");

    DaguMmioWindow win = DAGU_MMIO_WINDOW_INIT;

    for (UINT32 i = 0u; i < 8u; ++i) g_regs.poke(i, 0u);
    CHECK(daguMmioBindHostWindow(&win, 0u, g_regs.words, 32u) == TRUE);

    /* Immediate hit: one read, no delay. */
    pollReset();
    g_regs.poke(0u, 0x00000001u);
    UINT32 last = 0xFFFFFFFFu;

    CHECK(daguMmioPoll32(&win, 0u, 0x1u, 0x1u, 100u, 5u, &pollDelay, &last) == TRUE);
    CHECK_U32(last, 0x1u);
    CHECK_U32((UINT32)g_poll.delays, 0u);

    /* Hit on the 4th read -> exactly 3 delays, each of the requested length (including the
     * one that makes the fake hardware complete). */
    pollReset();
    g_regs.poke(1u, 0x00000000u);
    g_poll.hitOnDelay = 3;
    g_poll.hitValue = 0x0000F000u;
    g_poll.hitOffset = 4u;
    last = 0u;
    CHECK(daguMmioPoll32(&win, 4u, 0x0000F000u, 0x0000F000u, 100u, 7u, &pollDelay, &last) == TRUE);
    CHECK_U32(last, 0x0000F000u);
    CHECK_U32((UINT32)g_poll.delays, 3u);
    CHECK_U32(g_poll.lastDelayUs, 7u);

    /* Partial mask: only the masked bits are compared, so the "busy" bits above them do not
     * keep the poll spinning. */
    pollReset();
    g_regs.poke(2u, 0x5A5A0030u);
    last = 0u;
    CHECK(daguMmioPoll32(&win, 8u, 0x000000F0u, 0x00000030u, 5u, 1u, &pollDelay, &last) == TRUE);
    CHECK_U32(last, 0x5A5A0030u);

    /* Timeout: tries reads, tries-1 waits, outLast holds the final value for the log line. */
    pollReset();
    g_regs.poke(3u, 0x0000BEEEu); /* bit 0 clear: the not-ready register */
    last = 0xFFFFFFFFu;
    CHECK(daguMmioPoll32(&win, 12u, 0x00000001u, 0x00000001u, 4u, 1u, &pollDelay, &last) == FALSE);
    CHECK_U32(last, 0x0000BEEEu);
    CHECK_U32((UINT32)g_poll.delays, 3u);

    /* One try is one read and no delay at all. */
    pollReset();
    CHECK(daguMmioPoll32(&win, 12u, 0x1u, 0x1u, 1u, 1u, &pollDelay, &last) == FALSE);
    CHECK_U32((UINT32)g_poll.delays, 0u);
    CHECK_U32(last, 0x0000BEEEu);

    /* Zero tries reads nothing. */
    pollReset();
    last = 0xFFFFFFFFu;
    CHECK(daguMmioPoll32(&win, 12u, 0x1u, 0x1u, 0u, 1u, &pollDelay, &last) == FALSE);
    CHECK_U32(last, 0u);
    CHECK_U32((UINT32)g_poll.delays, 0u);

    /* No delay function: the same poll still reads the register the requested number of times
     * and still returns FALSE (delayUs is simply unusable without a function). */
    pollReset();
    CHECK(daguMmioPoll32(&win, 12u, 0x1u, 0x1u, 3u, 10u, nullptr, nullptr) == FALSE);
    CHECK_U32((UINT32)g_poll.delays, 0u);

    /* outLast is optional. */
    CHECK(daguMmioPoll32(&win, 12u, 0x1u, 0x1u, 3u, 0u, nullptr, nullptr) == FALSE);

    /* A caller bug the poll must NOT paper over: an expected value outside the mask can never
     * be produced by the comparison, so it times out instead of succeeding by accident. */
    pollReset();
    g_regs.poke(4u, 0x00000001u);
    CHECK(daguMmioPoll32(&win, 16u, 0x00000001u, 0x00000002u, 3u, 1u, &pollDelay, &last) == FALSE);

    daguMmioUnmap(&win);

    /* An invalid window polls zero times and reports FALSE with outLast cleared. */
    pollReset();
    last = 0xFFFFFFFFu;
    CHECK(daguMmioPoll32(&win, 0u, 0x1u, 0x1u, 8u, 1u, &pollDelay, &last) == FALSE);
    CHECK_U32(last, 0u);
    CHECK_U32((UINT32)g_poll.delays, 0u);
}

/* ========================================================================================= */
/* 7. daguMmioMapOnce                                                                         */
/* ========================================================================================= */

static void testMapOnce()
{
    SECTION("mapOnce: idempotent, failure recovery, broken mapper");

    /* --- no mapper installed at all: a host build has no platform mapper --- */
    DaguMmioWindow win = DAGU_MMIO_WINDOW_INIT;

    probeReset(g_regs.words);
    daguMmioSetMapper(nullptr);
    CHECK(daguMmioMapOnce(&win, 0x1000u, kWindowBytes, DAGU_MMIO_CACHE_INHIBIT) == FALSE);
    CHECK(win.state == DAGU_MMIO_STATE_UNMAPPED);
    CHECK(win.va == nullptr);

    /* --- argument validation happens before any state change --- */
    daguMmioSetMapper(&probeMapper);
    probeReset(g_regs.words);
    CHECK(daguMmioMapOnce(nullptr, 0x1000u, kWindowBytes, DAGU_MMIO_CACHE_INHIBIT) == FALSE);
    CHECK(daguMmioMapOnce(&win, 0x1000u, 0u, DAGU_MMIO_CACHE_INHIBIT) == FALSE);
    CHECK_U32((UINT32)g_probe.calls, 0u);
    CHECK(win.state == DAGU_MMIO_STATE_UNMAPPED);

    /* --- one map for N callers: the mapper call counter is the assertion --- */
    probeReset(g_regs.words);
    CHECK(daguMmioMapOnce(&win, 0x1000u, kWindowBytes, DAGU_MMIO_CACHE_INHIBIT) == TRUE);
    CHECK_U32((UINT32)g_probe.calls, 1u);
    CHECK(win.state == DAGU_MMIO_STATE_READY);
    CHECK(daguMmioIsReady(&win) == TRUE);
    CHECK_U64(g_probe.lastPhys, 0x1000u);
    CHECK_U32(g_probe.lastBytes, kWindowBytes);
    CHECK_U32(g_probe.lastCache, DAGU_MMIO_CACHE_INHIBIT);

    /* The second and third callers observe READY and do NOT map again. This is the leak the
     * three-state design exists to prevent: a per-caller map is a leaked VA per race. */
    CHECK(daguMmioMapOnce(&win, 0x1000u, kWindowBytes, DAGU_MMIO_CACHE_INHIBIT) == TRUE);
    CHECK(daguMmioMapOnce(&win, 0x1000u, kWindowBytes, DAGU_MMIO_CACHE_INHIBIT) == TRUE);
    CHECK_U32((UINT32)g_probe.calls, 1u);

    /* A different range on a READY window is refused, not remapped. */
    CHECK(daguMmioMapOnce(&win, 0x2000u, kWindowBytes, DAGU_MMIO_CACHE_INHIBIT) == FALSE);
    CHECK(daguMmioMapOnce(&win, 0x1000u, 0x800u, DAGU_MMIO_CACHE_INHIBIT) == FALSE);
    CHECK_U32((UINT32)g_probe.calls, 1u);
    CHECK_U64(win.phys, 0x1000u);
    CHECK(daguMmioIsReady(&win) == TRUE);

    /* The mapped window is usable through the same accessors as a bound one. */
    daguMmioWr32(&win, 0x00u, 0x5A5A5A5Au);
    CHECK_U32(daguMmioRd32(&win, 0x00u), 0x5A5A5A5Au);
    CHECK_U32(g_regs.words[0], 0x5A5A5A5Au);

    daguMmioUnmap(&win);
    CHECK(win.state == DAGU_MMIO_STATE_UNMAPPED);
    CHECK(daguMmioIsReady(&win) == FALSE);
    CHECK_U32(daguMmioRd32(&win, 0x00u), 0u);

    /* Unmap returned the geometry too, so the same window can be mapped to a new range. */
    probeReset(g_small.words);
    CHECK(daguMmioMapOnce(&win, 0x3000u, 16u, DAGU_MMIO_CACHE_WC) == TRUE);
    CHECK_U32((UINT32)g_probe.calls, 1u);
    CHECK_U64(g_probe.lastPhys, 0x3000u);
    CHECK_U32(g_probe.lastBytes, 16u);
    CHECK_U32(g_probe.lastCache, DAGU_MMIO_CACHE_WC);
    CHECK_U32(win.flags, DAGU_MMIO_CACHE_WC);
    daguMmioUnmap(&win);

    /* --- a failing mapper leaves the window UNMAPPED, and a retry succeeds --- */
    probeReset(g_regs.words);
    g_probe.failuresLeft = 2;
    CHECK(daguMmioMapOnce(&win, 0x1000u, kWindowBytes, DAGU_MMIO_CACHE_INHIBIT) == FALSE);
    CHECK(win.state == DAGU_MMIO_STATE_UNMAPPED);
    CHECK(win.va == nullptr);
    CHECK_U32((UINT32)g_probe.calls, 1u);

    CHECK(daguMmioMapOnce(&win, 0x1000u, kWindowBytes, DAGU_MMIO_CACHE_INHIBIT) == FALSE);
    CHECK(win.state == DAGU_MMIO_STATE_UNMAPPED);
    CHECK_U32((UINT32)g_probe.calls, 2u);

    CHECK(daguMmioMapOnce(&win, 0x1000u, kWindowBytes, DAGU_MMIO_CACHE_INHIBIT) == TRUE);
    CHECK_U32((UINT32)g_probe.calls, 3u);
    CHECK(win.state == DAGU_MMIO_STATE_READY);
    CHECK(win.va != nullptr);
    daguMmioUnmap(&win);

    /* --- broken mapper: TRUE but no VA. Must be treated as a failure, not as a READY window
     *     whose every access is silently dropped. --- */
    probeReset(g_regs.words);
    g_probe.trueWithoutVa = TRUE;
    CHECK(daguMmioMapOnce(&win, 0x1000u, kWindowBytes, DAGU_MMIO_CACHE_INHIBIT) == FALSE);
    CHECK(win.state == DAGU_MMIO_STATE_UNMAPPED);
    CHECK(win.va == nullptr);
    /* ... and the window can still be recovered once the mapper behaves. */
    g_probe.trueWithoutVa = FALSE;
    CHECK(daguMmioMapOnce(&win, 0x1000u, kWindowBytes, DAGU_MMIO_CACHE_INHIBIT) == TRUE);
    daguMmioUnmap(&win);

    /* --- a window stuck in MAPPING (a wedged winner) makes the waiter give up, not hang --- */
    probeReset(g_regs.words);
    win.state = DAGU_MMIO_STATE_MAPPING;
    CHECK(daguMmioMapOnce(&win, 0x1000u, kWindowBytes, DAGU_MMIO_CACHE_INHIBIT) == FALSE);
    CHECK_U32((UINT32)g_probe.calls, 0u);
    win.state = DAGU_MMIO_STATE_UNMAPPED;

    /* --- unmap on a never-mapped window is inert --- */
    daguMmioUnmap(&win);
    CHECK(win.state == DAGU_MMIO_STATE_UNMAPPED);

    /* --- restoring the default mapper is possible; in a host build that is "none" --- */
    daguMmioSetMapper(nullptr);
    CHECK(daguMmioMapOnce(&win, 0x1000u, 16u, DAGU_MMIO_CACHE_INHIBIT) == FALSE);

    /* --- a bound (not mapped) window is idempotent through mapOnce as well --- */
    CHECK(daguMmioBindHostWindow(&win, 0x7000u, g_small.words, 16u) == TRUE);
    CHECK(daguMmioMapOnce(&win, 0x7000u, 16u, DAGU_MMIO_CACHE_INHIBIT) == TRUE);
    CHECK(daguMmioMapOnce(&win, 0x7000u, 32u, DAGU_MMIO_CACHE_INHIBIT) == FALSE);
    daguMmioUnmap(&win);
}

/* ========================================================================================= */
/* 9. cache clean to the point of coherency                                                   */
/* ========================================================================================= */

/* In a host build DaguMmio.h deliberately compiles the cache loop away (there is no CTR_EL0 and
 * no ASID to clean for), leaving only the ordering fence. What a host suite can and must pin is
 * the contract the kernel build shares with it:
 *
 *   - NULL / zero length are no-ops (a caller must not have to guard);
 *   - the contents are never modified -- a clean is not a copy and not a fill;
 *   - a misaligned start and a length that is not a whole number of cache lines are accepted
 *     (the kernel arm snaps the start down and walks whole lines, so the guard must not reject
 *     an unaligned range that a DMA buffer legitimately has), and the bytes outside the range
 *     are left alone.
 */
static void testCleanToPoc()
{
    SECTION("cleanToPoc: no-op arguments, data preserved, unaligned range accepted");

    /* Seed the fake register file with a pattern and remember it. */
    for (UINT32 i = 0u; i < kWords; ++i) {
        g_regs.words[i] = 0xA5A50000u | i;
    }
    UINT32 before[kWords];
    for (UINT32 i = 0u; i < kWords; ++i) {
        before[i] = g_regs.words[i];
    }

    daguMmioCleanToPoc(nullptr, 128u); /* must not fault */
    daguMmioCleanToPoc(g_regs.words, 0u); /* zero bytes is not an access */
    daguMmioCleanToPoc(nullptr, 0u);

    /* A whole window, then an unaligned subrange (start and length). Neither may change a byte:
     * clean-and-invalidate writes dirty lines back, it does not touch data. */
    daguMmioCleanToPoc(g_regs.words, sizeof(g_regs.words));
    daguMmioCleanToPoc(reinterpret_cast<const UINT8 *>(g_regs.words) + 2u, 61u);
    daguMmioCleanToPoc(reinterpret_cast<const UINT8 *>(g_regs.words) + 3u, 1u);

    for (UINT32 i = 0u; i < kWords; ++i) {
        CHECK_U32(g_regs.words[i], before[i]);
    }

    /* A const-qualified pointer is what every PAS/FastRPC caller has; the parameter type must
     * keep accepting it without a cast. */
    const VOID *const const_va = g_regs.words;
    daguMmioCleanToPoc(const_va, sizeof(g_regs.words));
    CHECK_U32(g_regs.words[0], before[0]);
}

/* ========================================================================================= */
/* 10. raw-VA 32-bit accessors                                                               */
/* ========================================================================================= */

/* daguMmioVaRd32/VaWr32 are the "already bounds-checked base pointer" pair: no window, no
 * guard, exactly one 32-bit load or store. They are what a driver with a sub-block mapped by a
 * parent controller uses, so the property to pin is that they address the SAME bytes a window
 * accessor would -- same offset, same width, no adjacent-byte disturbance -- and that a read of
 * a word that was never written is 0 rather than something from the neighbouring word.
 */
static void testVaAccessors()
{
    SECTION("VaRd32/VaWr32: 32-bit round trips, independent words, no window needed");

    alignas(8) UINT8 regs[64];
    for (UINT32 i = 0u; i < sizeof(regs); ++i) {
        regs[i] = 0xEEu;
    }

    /* Every word can be written and read back independently. */
    for (UINT32 word = 0u; word < sizeof(regs) / 4u; ++word) {
        daguMmioVaWr32(regs, word * 4u, 0x10000000u + word);
    }
    for (UINT32 word = 0u; word < sizeof(regs) / 4u; ++word) {
        CHECK_U32(daguMmioVaRd32(regs, word * 4u), 0x10000000u + word);
    }

    /* A store is exactly four bytes wide: nothing around it is disturbed. */
    UINT8 around[64];
    std::memcpy(around, regs, sizeof(around));
    daguMmioVaWr32(regs, 8u, 0xCAFEBABEu);
    CHECK(std::memcmp(around, regs, 8u) == 0);
    CHECK(std::memcmp(around + 12u, regs + 12u, sizeof(regs) - 12u) == 0);
    CHECK_U32(daguMmioVaRd32(regs, 8u), 0xCAFEBABEu);
    CHECK_U32(daguMmioVaRd32(regs, 4u), 0x10000001u);
    CHECK_U32(daguMmioVaRd32(regs, 12u), 0x10000003u);

    /* The byte-level view of the value is the host's normal UINT32 store (little-endian on
     * every target this tree builds); comparing against a UINT32 is what keeps the assertion
     * independent of the byte order instead of hard-coding 0xBE 0xBA 0xFE 0xCA. */
    UINT32 expected = 0xCAFEBABEu;
    CHECK(std::memcmp(regs + 8u, &expected, sizeof(expected)) == 0);

    /* Cross-check against the window accessor over the same bytes: the VA pair is not a second
     * implementation with its own idea of the address. */
    DaguMmioWindow win = DAGU_MMIO_WINDOW_INIT;
    CHECK(daguMmioBindHostWindow(&win, 0x9000u, regs, (UINT32)sizeof(regs)) == TRUE);
    CHECK_U32(daguMmioRd32(&win, 16u), daguMmioVaRd32(regs, 16u));
    daguMmioVaWr32(regs, 20u, 0x01234567u);
    CHECK_U32(daguMmioRd32(&win, 20u), 0x01234567u);
    daguMmioWr32(&win, 24u, 0x89ABCDEFu);
    CHECK_U32(daguMmioVaRd32(regs, 24u), 0x89ABCDEFu);
    daguMmioUnmap(&win);

    /* There is no bounds guard on this pair (that is the contract), so the suite exercises it
     * only at offsets a caller has already validated -- 0 and the last word. */
    daguMmioVaWr32(regs, 60u, 0x5555AAAAu);
    CHECK_U32(daguMmioVaRd32(regs, 60u), 0x5555AAAAu);
}

/* ========================================================================================= */
/* 11. cache-mode constants                                                                   */
/* ========================================================================================= */

static void testConstants()
{
    SECTION("constants: the cache enum's zero value is the safe one");

    /* The whole "a forgot-the-flags window maps device memory correctly" argument rests on
     * these two numbers. Pin them so a renumbering cannot quietly invert the default. */
    CHECK_U32(DAGU_MMIO_CACHE_INHIBIT, 0u);
    CHECK_U32(DAGU_MMIO_CACHE_WC, 1u);
    CHECK_U32(DAGU_MMIO_CACHE_DEFAULT, 2u);

    CHECK_U32(DAGU_MMIO_STATE_UNMAPPED, 0u);
    CHECK_U32(DAGU_MMIO_STATE_MAPPING, 1u);
    CHECK_U32(DAGU_MMIO_STATE_READY, 2u);

    /* An all-zero window is UNMAPPED, cache-inhibit, and access-free. */
    DaguMmioWindow zero = DAGU_MMIO_WINDOW_INIT;

    CHECK_U32(zero.state, DAGU_MMIO_STATE_UNMAPPED);
    CHECK_U32(zero.flags, DAGU_MMIO_CACHE_INHIBIT);
    CHECK(zero.bytes == 0u);
    CHECK(daguMmioAccessOk(&zero, 0u, 4u) == FALSE);

    /* The struct layout the .cpp and every caller agree on. */
    CHECK(sizeof(DaguMmioWindow) == 48u);
    CHECK(sizeof(DaguMmioLock) == 1u);
}

int main()
{
    testConstants();
    testLock();
    testBind();
    testAccessors();
    testGuards();
    testReadModifyWrite();
    testPoll();
    testMapOnce();
    testCleanToPoc();
    testVaAccessors();

    if (g_failures != 0) {
        std::printf("mmio: %d of %d checks FAILED\n", g_failures, g_checks);
        return 1;
    }
    std::printf("mmio: all %d checks passed\n", g_checks);
    return 0;
}

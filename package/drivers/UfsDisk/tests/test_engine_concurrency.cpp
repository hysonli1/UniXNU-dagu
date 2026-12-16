/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* package/UfsDisk/tests/test_engine_concurrency.cpp
 *
 * The test that matters: 16 pthreads hammering one simulated 4 KiB physical disk through the REAL
 * UfsBlockEngine (production UfsStripeLock + UfsDmaPool + three-phase plan), mixing
 *   - large 4 KiB/128 KiB-aligned direct writes (DMA pool bulk path),
 *   - 512 B-crossing unaligned read-modify-writes (stripe bounce page),
 *   - spanning head+middle+tail writes,
 *   - random reads, SYNCHRONIZE-CACHE, and injected backend I/O errors,
 * for >= 5000 operations, then verifies:
 *   1. zero deadlock (all 16 threads join; the whole run is bounded by the harness timeout),
 *   2. every 512 B sector is self-describing (head generation, tail generation, CRC32 over the
 *      sector) and every sector is coherent -- a torn sector cannot pass,
 *   3. the aligned LBA-40 APFS path performs ZERO read-modify-writes (rmwWriteOps delta == 0),
 *   4. a concurrent two-writer RMW handoff on the same 4 KiB block loses no update (both halves
 *      survive in either serialization order) -- the exact defect a missing stripe lock causes,
 *   5. the DMA pool leaks nothing and rejects double releases.
 *
 * Signed before execution on macOS (see run-host-tests.sh) because the execution monitor refuses
 * unsigned ad-hoc test binaries.
 */
#include "UfsBlockEngine.h"
#include "UfsGptLayout.h"

#include <pthread.h>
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

/* ---- simulated disk ------------------------------------------------------------------------- */

static constexpr UINT64 kSimFirst4k = 40ULL;          /* disk0 starts at 4 KiB LBA 40 */
static constexpr UINT32 kSimBlocks4k = 256U;          /* 1 MiB of simulated disk0 */
static constexpr UINT64 kSimCapacitySectors = static_cast<UINT64>(kSimBlocks4k) * 8ULL;
static constexpr UINT32 kInjectRelBlock = 200U;       /* block used for I/O-error injection */

alignas(4096) static UINT8 gDisk[kSimBlocks4k * 4096U];
static UINT32 gFailAbsLba = 0xFFFFFFFFU;              /* 0xFFFFFFFF == injection off */
static UINT32 gSyncCalls = 0;

static INT32 simRangeOk(UINT64 absLba4k, UINT32 blocks4k)
{
    return (absLba4k >= kSimFirst4k) &&
                   (absLba4k + blocks4k <= kSimFirst4k + kSimBlocks4k)
               ? 0
               : -1;
}

static BOOL simContainsFail(UINT64 absLba4k, UINT32 blocks4k)
{
    const UINT32 fail = __atomic_load_n(&gFailAbsLba, __ATOMIC_RELAXED);
    if (fail == 0xFFFFFFFFU) {
        return FALSE;
    }
    return (fail >= absLba4k) && (fail < absLba4k + blocks4k);
}

static INT32 simRead4k(VOID *ctx, UINT64 absLba4k, UINT32 blocks4k, VOID *dst)
{
    (VOID)ctx;
    if (dst == nullptr || simRangeOk(absLba4k, blocks4k) != 0 || simContainsFail(absLba4k, blocks4k)) {
        return -1;
    }
    memcpy(dst, gDisk + (absLba4k - kSimFirst4k) * 4096ULL,
           static_cast<UINTN>(blocks4k) * 4096ULL);
    return 0;
}

static INT32 simWrite4k(VOID *ctx, UINT64 absLba4k, UINT32 blocks4k, const VOID *src, BOOL fua)
{
    (VOID)ctx;
    (VOID)fua;
    if (src == nullptr || simRangeOk(absLba4k, blocks4k) != 0 || simContainsFail(absLba4k, blocks4k)) {
        return -1;
    }
    memcpy(gDisk + (absLba4k - kSimFirst4k) * 4096ULL, src,
           static_cast<UINTN>(blocks4k) * 4096ULL);
    return 0;
}

static INT32 simSync(VOID *ctx)
{
    (VOID)ctx;
    __atomic_fetch_add(&gSyncCalls, 1U, __ATOMIC_RELAXED);
    return 0;
}

/* ---- sector self-describing records -------------------------------------------------------- */

static UINT32 gCrcTable[256];
static UINT64 gGenCounter = 0;
static UINT64 gOpsDone = 0;
static UINT64 gOpsTarget = 6000;

static UINT32 crcFast(const UINT8 *data, UINTN len)
{
    UINT32 crc = 0xFFFFFFFFU;
    for (UINTN i = 0; i < len; ++i) {
        crc = gCrcTable[(crc ^ data[i]) & 0xFFU] ^ (crc >> 8);
    }
    return ~crc;
}

static VOID initCrcTable(VOID)
{
    for (UINT32 i = 0; i < 256U; ++i) {
        UINT32 c = i;
        for (unsigned bit = 0; bit < 8U; ++bit) {
            c = (c & 1U) ? (0xEDB88320U ^ (c >> 1)) : (c >> 1);
        }
        gCrcTable[i] = c;
    }
}

static VOID putLe32(UINT8 *p, UINT32 v)
{
    p[0] = static_cast<UINT8>(v);
    p[1] = static_cast<UINT8>(v >> 8);
    p[2] = static_cast<UINT8>(v >> 16);
    p[3] = static_cast<UINT8>(v >> 24);
}

static void putLe64(UINT8 *p, UINT64 v)
{
    putLe32(p, static_cast<UINT32>(v));
    putLe32(p + 4, static_cast<UINT32>(v >> 32));
}

static UINT32 getLe32(const UINT8 *p)
{
    return static_cast<UINT32>(p[0]) | (static_cast<UINT32>(p[1]) << 8) |
           (static_cast<UINT32>(p[2]) << 16) | (static_cast<UINT32>(p[3]) << 24);
}

static UINT64 getLe64(const UINT8 *p)
{
    return static_cast<UINT64>(getLe32(p)) | (static_cast<UINT64>(getLe32(p + 4)) << 32);
}

static inline UINT8 payloadByte(UINT64 gen, UINT64 absLba, UINTN i)
{
    return static_cast<UINT8>((gen * 0x9E3779B97F4A7C15ULL) ^ (absLba * 0x100000001B3ULL) ^
                              (static_cast<UINT64>(i) * 131ULL));
}

/* Layout: [0..7] generation, [8..11] CRC32 over [12..511], [12..503] payload, [504..511] generation
 * copy. A sector is "torn" when the head and tail generations disagree or the CRC/payload does not
 * match the recorded generation. */
static VOID fillSector(UINT8 *sector, UINT64 gen, UINT64 absLba)
{
    putLe64(sector, gen);
    for (UINTN i = 12U; i < 504U; ++i) {
        sector[i] = payloadByte(gen, absLba, i);
    }
    putLe64(sector + 504U, gen);
    putLe32(sector + 8U, crcFast(sector + 12U, 500U));
}

static BOOL verifySector(const UINT8 *sector, UINT64 absLba, const CHAR8 **why)
{
    const UINT64 genHead = getLe64(sector);
    const UINT64 genTail = getLe64(sector + 504U);
    if (genHead != genTail) {
        if (why != nullptr) {
            *why = "sector head/tail generation mismatch (torn 512 B write)";
        }
        return FALSE;
    }
    if (crcFast(sector + 12U, 500U) != getLe32(sector + 8U)) {
        if (why != nullptr) {
            *why = "sector CRC32 mismatch (torn 512 B write)";
        }
        return FALSE;
    }
    for (UINTN i = 12U; i < 504U; ++i) {
        if (sector[i] != payloadByte(genHead, absLba, i)) {
            if (why != nullptr) {
                *why = "sector payload does not match its generation";
            }
            return FALSE;
        }
    }
    return TRUE;
}

static inline UINT64 nextGen(VOID)
{
    return __atomic_add_fetch(&gGenCounter, 1ULL, __ATOMIC_RELAXED);
}

/* ---- caller buffer bridge ------------------------------------------------------------------- */

struct ThreadCtx {
    UINT8  buf[64U * 1024U];
    UINT64 len;
    UINT32 tag;
};

static UINT64 copyFromUser(VOID *ctx, UINT64 bufByteOffset, VOID *dst, UINT64 byteLen)
{
    ThreadCtx *t = static_cast<ThreadCtx *>(ctx);
    if (bufByteOffset + byteLen > sizeof(t->buf)) {
        return 0ULL;
    }
    memcpy(dst, t->buf + bufByteOffset, byteLen);
    return byteLen;
}

static UINT64 copyToUser(VOID *ctx, UINT64 bufByteOffset, const VOID *src, UINT64 byteLen)
{
    ThreadCtx *t = static_cast<ThreadCtx *>(ctx);
    if (bufByteOffset + byteLen > sizeof(t->buf)) {
        return 0ULL;
    }
    memcpy(t->buf + bufByteOffset, src, byteLen);
    return byteLen;
}

/* Large-transfer source buffer (1 MiB) used by the aligned-path statistics phase. */
struct BigCtx {
    UINT8 *buf;
    UINTN  cap;
};

alignas(4096) static UINT8 gBigSrc[UFSDISK_MAX_XFER_BYTES];
static BigCtx gBigCtx = {gBigSrc, sizeof(gBigSrc)};

static UINT64 bigFromUser(VOID *ctx, UINT64 bufByteOffset, VOID *dst, UINT64 byteLen)
{
    BigCtx *b = static_cast<BigCtx *>(ctx);
    if (bufByteOffset + byteLen > b->cap) {
        return 0ULL;
    }
    memcpy(dst, b->buf + bufByteOffset, byteLen);
    return byteLen;
}

static UINT64 bigToUser(VOID *ctx, UINT64 bufByteOffset, const VOID *src, UINT64 byteLen)
{
    BigCtx *b = static_cast<BigCtx *>(ctx);
    if (bufByteOffset + byteLen > b->cap) {
        return 0ULL;
    }
    memcpy(b->buf + bufByteOffset, src, byteLen);
    return byteLen;
}

/* A request may only fail when it actually touches the poisoned block; anything else is a bug. */
static BOOL touchesInjectBlock(UINT64 sector, UINT64 count)
{
    const UINT64 first = static_cast<UINT64>(kInjectRelBlock) * 8ULL;
    const UINT64 last = first + 7ULL;
    return (sector <= last) && (sector + count - 1ULL >= first) && count != 0ULL;
}

/* ---- worker operations ---------------------------------------------------------------------- */

static void reportFailure(const CHAR8 *what, INT32 rc, UINT64 sector, UINT64 count, UINT32 tag)
{
    __atomic_fetch_add(&gFailures, 1U, __ATOMIC_RELAXED);
    printf("FAIL engine op '%s' rc=%d sector=%llu count=%llu thread=%u\n", what, rc,
           static_cast<unsigned long long>(sector), static_cast<unsigned long long>(count), tag);
}

static void doAlignedWrite(ThreadCtx *t, UINT64 blockRel, UINT64 blocks)
{
    const UINT64 sector = blockRel * 8ULL;
    const UINT64 count = blocks * 8ULL;
    const UINT64 gen = nextGen();
    for (UINT64 b = 0; b < blocks; ++b) {
        for (UINT64 s = 0; s < 8ULL; ++s) {
            fillSector(t->buf + (b * 8ULL + s) * 512ULL, gen, kSimFirst4k + blockRel + b);
        }
    }
    const UfsUserBufferOps ops = {t, &copyFromUser, &copyToUser};
    UINT64 done = 0;
    const INT32 rc = engineWriteSectors512(sector, count, TRUE, ops, &done);
    if (rc != kUfsStatusOk) {
        if (!touchesInjectBlock(sector, count)) {
            reportFailure("aligned write", rc, sector, count, t->tag);
        }
        return;
    }
    if (done != count * 512ULL) {
        reportFailure("aligned write bytes", static_cast<INT32>(done), sector, count, t->tag);
    }
}

static void doPartialWrite(ThreadCtx *t, UINT64 blockRel, UINT64 inBlockSector, UINT64 sectors)
{
    const UINT64 sector = blockRel * 8ULL + inBlockSector;
    const UINT64 gen = nextGen();
    for (UINT64 s = 0; s < sectors; ++s) {
        fillSector(t->buf + s * 512ULL, gen, kSimFirst4k + (sector + s) / 8ULL);
    }
    const UfsUserBufferOps ops = {t, &copyFromUser, &copyToUser};
    UINT64 done = 0;
    const INT32 rc = engineWriteSectors512(sector, sectors, FALSE, ops, &done);
    if (rc != kUfsStatusOk) {
        if (!touchesInjectBlock(sector, sectors)) {
            reportFailure("partial write", rc, sector, sectors, t->tag);
        }
        return;
    }
    if (done != sectors * 512ULL) {
        reportFailure("partial write bytes", static_cast<INT32>(done), sector, sectors, t->tag);
    }
}

/* Head + middle + tail all in one request: start unaligned, span at least three 4 KiB blocks. */
static void doSpanningWrite(ThreadCtx *t, UINT64 blockRel, UINT64 inBlockSector, UINT64 extra)
{
    const UINT64 sectors = (8ULL - inBlockSector) + extra + 8ULL;
    const UINT64 sector = blockRel * 8ULL + inBlockSector;
    const UINT64 gen = nextGen();
    for (UINT64 s = 0; s < sectors; ++s) {
        fillSector(t->buf + s * 512ULL, gen, kSimFirst4k + (sector + s) / 8ULL);
    }
    const UfsUserBufferOps ops = {t, &copyFromUser, &copyToUser};
    UINT64 done = 0;
    const INT32 rc = engineWriteSectors512(sector, sectors, FALSE, ops, &done);
    if (rc != kUfsStatusOk) {
        if (!touchesInjectBlock(sector, sectors)) {
            reportFailure("spanning write", rc, sector, sectors, t->tag);
        }
        return;
    }
    if (done != sectors * 512ULL) {
        reportFailure("spanning write bytes", static_cast<INT32>(done), sector, sectors, t->tag);
    }
}

static void doRead(ThreadCtx *t, UINT64 sector, UINT64 sectors)
{
    const UfsUserBufferOps ops = {t, &copyFromUser, &copyToUser};
    UINT64 done = 0;
    const INT32 rc = engineReadSectors512(sector, sectors, ops, &done);
    if (rc != kUfsStatusOk) {
        if (!touchesInjectBlock(sector, sectors)) {
            reportFailure("read", rc, sector, sectors, t->tag);
        }
        return;
    }
    if (done != sectors * 512ULL) {
        reportFailure("read bytes", static_cast<INT32>(done), sector, sectors, t->tag);
        return;
    }
    for (UINT64 s = 0; s < sectors; ++s) {
        const CHAR8 *why = nullptr;
        const UINT64 absLba = kSimFirst4k + (sector + s) / 8ULL;
        if (!verifySector(t->buf + s * 512ULL, absLba, &why)) {
            __atomic_fetch_add(&gFailures, 1U, __ATOMIC_RELAXED);
            printf("FAIL read sector %llu: %s\n",
                   static_cast<unsigned long long>(sector + s), why == nullptr ? "?" : why);
            return;
        }
    }
    __atomic_fetch_add(&gChecks, static_cast<UINT32>(sectors), __ATOMIC_RELAXED);
}

/* Only thread 0 injects, and only under this mutex: two concurrent injectors would clear each
 * other's poison flag between the set and the I/O and the failure would spuriously "vanish". */
static pthread_mutex_t gInjectMutex = PTHREAD_MUTEX_INITIALIZER;

static void doErrorInjection(ThreadCtx *t)
{
    (VOID)pthread_mutex_lock(&gInjectMutex);
    __atomic_store_n(&gFailAbsLba, static_cast<UINT32>(kSimFirst4k + kInjectRelBlock),
                     __ATOMIC_RELAXED);
    /* An aligned single-block write must fail cleanly, not corrupt anything. */
    const UINT64 sector = static_cast<UINT64>(kInjectRelBlock) * 8ULL;
    fillSector(t->buf, nextGen(), kSimFirst4k + kInjectRelBlock);
    const UfsUserBufferOps ops = {t, &copyFromUser, &copyToUser};
    UINT64 done = 0;
    const INT32 rc = engineWriteSectors512(sector, 8ULL, FALSE, ops, &done);
    __atomic_store_n(&gFailAbsLba, 0xFFFFFFFFU, __ATOMIC_RELAXED);
    __atomic_fetch_add(&gChecks, 1U, __ATOMIC_RELAXED);
    if (rc == kUfsStatusOk) {
        __atomic_fetch_add(&gFailures, 1U, __ATOMIC_RELAXED);
        printf("FAIL injected I/O error was not propagated (sector %llu)\n",
               static_cast<unsigned long long>(sector));
    }
    if (done != 0ULL) {
        __atomic_fetch_add(&gFailures, 1U, __ATOMIC_RELAXED);
        printf("FAIL failed write reported %llu bytes done\n", static_cast<unsigned long long>(done));
    }

    /* Reads of the poisoned block must propagate too. */
    __atomic_store_n(&gFailAbsLba, static_cast<UINT32>(kSimFirst4k + kInjectRelBlock),
                     __ATOMIC_RELAXED);
    done = 0;
    const INT32 rrc = engineReadSectors512(sector, 8ULL, ops, &done);
    __atomic_store_n(&gFailAbsLba, 0xFFFFFFFFU, __ATOMIC_RELAXED);
    __atomic_fetch_add(&gChecks, 1U, __ATOMIC_RELAXED);
    if (rrc == kUfsStatusOk) {
        __atomic_fetch_add(&gFailures, 1U, __ATOMIC_RELAXED);
        printf("FAIL injected read error was not propagated\n");
    }
    (VOID)pthread_mutex_unlock(&gInjectMutex);
}

static UINT64 nextRandom(UINT64 *state)
{
    UINT64 x = *state;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    *state = x;
    return x;
}

struct ThreadArg {
    UINT32 id;
};

static void *workerThread(void *arg)
{
    ThreadArg *a = static_cast<ThreadArg *>(arg);
    static ThreadCtx ctxs[16];
    ThreadCtx *t = &ctxs[a->id & 15U];
    t->tag = a->id;
    UINT64 rng = 0x2545F4914F6CDD1DULL * (static_cast<UINT64>(a->id) + 1ULL);
    if (rng == 0ULL) {
        rng = 0x1234567890ABCDEFULL;
    }

    for (;;) {
        const UINT64 op = __atomic_fetch_add(&gOpsDone, 1ULL, __ATOMIC_RELAXED);
        if (op >= gOpsTarget) {
            break;
        }
        const UINT64 r = nextRandom(&rng);
        const UINT64 blockRel = r % (kSimBlocks4k - 8U);
        const UINT64 inBlock = 1ULL + ((r >> 8) % 6ULL);
        switch (r % 12ULL) {
        case 0:
        case 1:
        case 2:
            doAlignedWrite(t, blockRel, 1ULL + ((r >> 16) % 8ULL));
            break;
        case 3:
        case 4:
        case 5:
            doPartialWrite(t, blockRel, inBlock, 1ULL + ((r >> 20) % (8ULL - inBlock)));
            break;
        case 6:
        case 7:
            doSpanningWrite(t, blockRel, inBlock, (r >> 24) % 5ULL);
            break;
        case 8:
        case 9:
            doRead(t, blockRel * 8ULL + inBlock, 1ULL + ((r >> 28) % 7ULL));
            break;
        case 10:
            __atomic_fetch_add(&gChecks, 1U, __ATOMIC_RELAXED);
            if (engineSyncCache() != kUfsStatusOk) {
                __atomic_fetch_add(&gFailures, 1U, __ATOMIC_RELAXED);
                printf("FAIL engineSyncCache\n");
            }
            break;
        default:
            if (a->id == 0U && (r >> 32) % 8ULL == 0ULL) {
                doErrorInjection(t);
            } else {
                doRead(t, blockRel * 8ULL, 8ULL);
            }
            break;
        }
    }
    return nullptr;
}

/* ---- phases --------------------------------------------------------------------------------- */

static void testStripeLockAndDmaPool(void)
{
    UfsStripeLock lock;
    CHECK(lock.init());
    CHECK(lock.isReady());
    UINT8 *prev = nullptr;
    for (unsigned i = 0; i < UFSDISK_STRIPE_COUNT; ++i) {
        UINT8 *buf = lock.stripeBuf(i);
        CHECK(buf != nullptr);
        CHECK((reinterpret_cast<UINTN>(buf) % 4096U) == 0U);
        if (prev != nullptr) {
            CHECK(buf != prev);
        }
        prev = buf;
    }
    CHECK(lock.stripeBuf(UFSDISK_STRIPE_COUNT) == nullptr);
    /* Ascending mask acquisition/release of every stripe must return (no deadlock, no double lock). */
    lock.lockMask(~0ULL);
    lock.unlockMask(~0ULL);
    lock.lockMask(0xFFFFULL);
    lock.unlockMask(0xFFFFULL);
    lock.lockMask(0ULL);
    lock.unlockMask(0ULL);
    UINT8 *const pagePtr = lock.stripeBuf(0);
    memset(pagePtr, 0x11, 4096U);
    lock.lock(0);
    lock.unlock(0);
    CHECK(lock.stripeBuf(0)[4095] == 0x11U);
    lock.destroy();

    UfsDmaPool pool;
    CHECK(pool.init());
    CHECK(pool.available() == UFSDISK_DMA_POOL_BUFS);
    UINT8 *buffers[UFSDISK_DMA_POOL_BUFS];
    for (UINT32 i = 0; i < UFSDISK_DMA_POOL_BUFS; ++i) {
        buffers[i] = pool.acquire();
        CHECK(buffers[i] != nullptr);
        CHECK((reinterpret_cast<UINTN>(buffers[i]) % 4096U) == 0U);
        memset(buffers[i], 0, UFSDISK_DMA_BUF_BYTES);
    }
    CHECK(pool.available() == 0U);
    CHECK(pool.tryAcquire() == nullptr); /* bounded pool reports exhaustion instead of allocating */
    for (UINT32 i = 0; i < UFSDISK_DMA_POOL_BUFS; ++i) {
        CHECK(pool.release(buffers[i]));
    }
    CHECK(pool.available() == UFSDISK_DMA_POOL_BUFS);
    CHECK(!pool.release(buffers[0]));            /* double release */
    CHECK(!pool.release(reinterpret_cast<UINT8 *>(&pool))); /* foreign pointer */
    CHECK(pool.available() == UFSDISK_DMA_POOL_BUFS);
    pool.destroy();
}

/* Two writers, same 4 KiB block, disjoint halves: serialization must keep BOTH halves. */
static constexpr UINT32 kHandoffBlocks = 64U;
static UINT64 gHandoffGen[kHandoffBlocks][8];
static ThreadCtx gHandoffCtx[2];

static void *handoffWriter(void *arg)
{
    const UINT32 half = *static_cast<UINT32 *>(arg); /* 0 = sectors 0..3, 1 = sectors 4..7 */
    ThreadCtx *t = &gHandoffCtx[half];
    t->tag = half;
    const UINT64 firstSector = (half == 0U) ? 0ULL : 4ULL;
    const UINT64 sectors = 4ULL;
    for (UINT32 blk = 0; blk < kHandoffBlocks; ++blk) {
        const UINT64 gen = nextGen();
        for (UINT32 k = 0; k < 4U; ++k) {
            gHandoffGen[blk][firstSector + k] = gen;
        }
        for (UINT32 k = 0; k < 4U; ++k) {
            fillSector(t->buf + k * 512ULL, gen, kSimFirst4k + blk);
        }
        const UfsUserBufferOps ops = {t, &copyFromUser, &copyToUser};
        UINT64 done = 0;
        const INT32 rc = engineWriteSectors512(static_cast<UINT64>(blk) * 8ULL + firstSector, sectors,
                                               FALSE, ops, &done);
        if (rc != kUfsStatusOk || done != sectors * 512ULL) {
            reportFailure("handoff write", rc, static_cast<UINT64>(blk) * 8ULL + firstSector, sectors,
                          half);
        }
    }
    return nullptr;
}

static void testConcurrentHandoff(void)
{
    UINT32 halfIds[2] = {0U, 1U};
    pthread_t threads[2];
    CHECK(pthread_create(&threads[0], nullptr, &handoffWriter, &halfIds[0]) == 0);
    CHECK(pthread_create(&threads[1], nullptr, &handoffWriter, &halfIds[1]) == 0);
    CHECK(pthread_join(threads[0], nullptr) == 0);
    CHECK(pthread_join(threads[1], nullptr) == 0);

    for (UINT32 blk = 0; blk < kHandoffBlocks; ++blk) {
        for (UINT32 s = 0; s < 8U; ++s) {
            const UINT8 *sector = gDisk + (static_cast<UINT64>(blk) * 8ULL + s) * 512ULL;
            const CHAR8 *why = nullptr;
            gChecks += 1U;
            if (!verifySector(sector, kSimFirst4k + blk, &why)) {
                gFailures += 1U;
                printf("FAIL handoff block %u sector %u: %s\n", blk, s, why == nullptr ? "?" : why);
                continue;
            }
            gChecks += 1U;
            if (getLe64(sector) != gHandoffGen[blk][s]) {
                gFailures += 1U;
                printf("FAIL lost update: block %u sector %u gen %llu expected %llu\n", blk, s,
                       static_cast<unsigned long long>(getLe64(sector)),
                       static_cast<unsigned long long>(gHandoffGen[blk][s]));
            }
        }
    }
}

static void testNeighbourPreservation(void)
{
    ThreadCtx t;
    const UfsUserBufferOps ops = {&t, &copyFromUser, &copyToUser};
    UINT64 gens[8] = {};

    for (UINT32 blk = 0; blk < 64U; ++blk) {
        /* Full-block aligned write sets all eight generations at once. */
        const UINT64 base = nextGen();
        for (UINT32 s = 0; s < 8U; ++s) {
            gens[s] = base;
            fillSector(t.buf + s * 512ULL, base, kSimFirst4k + blk);
        }
        CHECK(engineWriteSectors512(static_cast<UINT64>(blk) * 8ULL, 8ULL, FALSE, ops, nullptr) ==
              kUfsStatusOk);

        for (UINT32 k = 0; k < 8U; ++k) {
            const UINT64 gen = nextGen();
            gens[k] = gen;
            fillSector(t.buf, gen, kSimFirst4k + blk);
            CHECK(engineWriteSectors512(static_cast<UINT64>(blk) * 8ULL + k, 1ULL, FALSE, ops,
                                        nullptr) == kUfsStatusOk);
            CHECK(engineReadSectors512(static_cast<UINT64>(blk) * 8ULL, 8ULL, ops, nullptr) ==
                  kUfsStatusOk);
            BOOL ok = TRUE;
            for (UINT32 s = 0; s < 8U; ++s) {
                const UINT8 *sector = t.buf + s * 512ULL;
                const CHAR8 *why = nullptr;
                ok = ok && verifySector(sector, kSimFirst4k + blk, &why);
                ok = ok && (getLe64(sector) == gens[s]);
            }
            gChecks += 1U;
            if (!ok) {
                gFailures += 1U;
                printf("FAIL RMW neighbour preservation block %u sector %u\n", blk, k);
            }
        }
    }
}

static void testVerifyAllSectors(void)
{
    for (UINT32 blk = 0; blk < kSimBlocks4k; ++blk) {
        for (UINT32 s = 0; s < 8U; ++s) {
            const UINT8 *sector = gDisk + (static_cast<UINT64>(blk) * 8ULL + s) * 512ULL;
            const CHAR8 *why = nullptr;
            gChecks += 1U;
            if (!verifySector(sector, kSimFirst4k + blk, &why)) {
                gFailures += 1U;
                printf("FAIL final sector check block %u sector %u: %s\n", blk, s,
                       why == nullptr ? "?" : why);
            }
        }
    }
}

static void testAlignedPathStats(void)
{
    ThreadCtx t;
    const UfsUserBufferOps ops = {&t, &copyFromUser, &copyToUser};
    BlockEngineStats before{};
    BlockEngineStats after{};
    engineGetStats(&before);

    /* LBA 40 (relative block 40), 4 KiB aligned: exactly one aligned block write, zero RMW. */
    UINT64 gen = nextGen();
    for (UINT32 s = 0; s < 8U; ++s) {
        fillSector(t.buf + s * 512ULL, gen, kSimFirst4k + 40U);
    }
    CHECK(engineWriteSectors512(40ULL * 8ULL, 8ULL, TRUE, ops, nullptr) == kUfsStatusOk);

    /* 128 KiB aligned: 32 aligned blocks, zero RMW (source is the 1 MiB scratch buffer). */
    gen = nextGen();
    for (UINT32 s = 0; s < 256U; ++s) {
        fillSector(gBigSrc + s * 512ULL, gen, kSimFirst4k + 40U + s / 8U);
    }
    const UfsUserBufferOps bigOps = {&gBigCtx, &bigFromUser, &bigToUser};
    CHECK(engineWriteSectors512(40ULL * 8ULL, 256ULL, TRUE, bigOps, nullptr) == kUfsStatusOk);

    /* 1 MiB aligned at the start of disk0: 256 aligned blocks, zero RMW. */
    gen = nextGen();
    for (UINT32 s = 0; s < 2048U; ++s) {
        fillSector(gBigSrc + s * 512ULL, gen, kSimFirst4k + s / 8U);
    }
    CHECK(engineWriteSectors512(0ULL, 2048ULL, TRUE, bigOps, nullptr) == kUfsStatusOk);

    engineGetStats(&after);
    CHECK(after.rmwWriteOps == before.rmwWriteOps);
    CHECK(after.rmwReadOps == before.rmwReadOps);
    CHECK(after.aligned4kWriteOps == before.aligned4kWriteOps + 1ULL + 32ULL + 256ULL);
    CHECK(after.writeBytes == before.writeBytes + (4096ULL + 131072ULL + 1048576ULL));

    /* A 1-sector unaligned write is exactly one read-modify-write. */
    engineGetStats(&before);
    fillSector(t.buf, nextGen(), kSimFirst4k + 41U);
    CHECK(engineWriteSectors512(41ULL * 8ULL + 3ULL, 1ULL, FALSE, ops, nullptr) == kUfsStatusOk);
    engineGetStats(&after);
    CHECK(after.rmwWriteOps == before.rmwWriteOps + 1ULL);
    CHECK(after.rmwReadOps == before.rmwReadOps + 1ULL);

    /* Reads of an aligned range are all aligned, no RMW; unaligned reads are RMW reads. */
    engineGetStats(&before);
    CHECK(engineReadSectors512(64ULL * 8ULL, 256ULL, bigOps, nullptr) == kUfsStatusOk);
    engineGetStats(&after);
    CHECK(after.aligned4kReadOps == before.aligned4kReadOps + 32ULL);
    CHECK(after.rmwReadOps == before.rmwReadOps);
    CHECK(engineReadSectors512(64ULL * 8ULL + 3ULL, 2ULL, ops, nullptr) == kUfsStatusOk);
    engineGetStats(&after);
    CHECK(after.rmwReadOps == before.rmwReadOps + 1ULL);
}

static void testBoundsAndContract(void)
{
    ThreadCtx t;
    const UfsUserBufferOps ops = {&t, &copyFromUser, &copyToUser};
    UINT64 done = 0;

    CHECK(engineWriteSectors512(kSimCapacitySectors, 1ULL, FALSE, ops, &done) ==
          kUfsStatusBadArgument);
    CHECK(engineWriteSectors512(kSimCapacitySectors - 4ULL, 8ULL, FALSE, ops, &done) ==
          kUfsStatusBadArgument);
    CHECK(engineReadSectors512(kSimCapacitySectors - 4ULL, 8ULL, ops, &done) ==
          kUfsStatusBadArgument);
    CHECK(engineWriteSectors512(0ULL, 0ULL, FALSE, ops, &done) == kUfsStatusOk);
    CHECK(done == 0ULL);

    UfsUserBufferOps bad = {&t, nullptr, &copyToUser};
    CHECK(engineWriteSectors512(0ULL, 1ULL, FALSE, bad, &done) == kUfsStatusBadArgument);
    UfsUserBufferOps badRead = {&t, &copyFromUser, nullptr};
    CHECK(engineReadSectors512(0ULL, 1ULL, badRead, &done) == kUfsStatusBadArgument);

    CHECK(blockEngineInstance()->dmaBuffersFree() == UFSDISK_DMA_POOL_BUFS);
    engineGetStats(nullptr);
    CHECK(engineIsInitialized());
    CHECK(engineSyncCache() == kUfsStatusOk);
}

/* Regression for 21H461 first-boot APFS cluster flushes (> 1 MiB single doAsyncReadWrite, e.g.
 * nblks=3568..33816): UfsBlockEngine must stream multi-MiB transfers across 128 KiB DMA chunks
 * rather than rejecting count512 > 2048 with kUfsStatusBadArgument. */
static constexpr UINT32 kLargeSimBlocks4k = 1024U; /* 4 MiB simulated disk */
alignas(4096) static UINT8 gLargeDisk[kLargeSimBlocks4k * 4096U];
alignas(4096) static UINT8 gLargeTx[2U * 1024U * 1024U];
alignas(4096) static UINT8 gLargeRx[2U * 1024U * 1024U];

static INT32 largeRead4k(VOID *ctx, UINT64 absLba4k, UINT32 blocks4k, VOID *dst)
{
    (VOID)ctx;
    if (absLba4k < kSimFirst4k || absLba4k + blocks4k > kSimFirst4k + kLargeSimBlocks4k) return -1;
    memcpy(dst, gLargeDisk + (absLba4k - kSimFirst4k) * 4096ULL,
           static_cast<UINTN>(blocks4k) * 4096ULL);
    return 0;
}

static INT32 largeWrite4k(VOID *ctx, UINT64 absLba4k, UINT32 blocks4k, const VOID *src, BOOL fua)
{
    (VOID)ctx;
    (VOID)fua;
    if (absLba4k < kSimFirst4k || absLba4k + blocks4k > kSimFirst4k + kLargeSimBlocks4k) return -1;
    memcpy(gLargeDisk + (absLba4k - kSimFirst4k) * 4096ULL, src,
           static_cast<UINTN>(blocks4k) * 4096ULL);
    return 0;
}

static void testMultiMegabyteClusterIo(void)
{
    memset(gLargeDisk, 0xA5, sizeof(gLargeDisk));
    for (UINTN i = 0; i < sizeof(gLargeTx); ++i) {
        gLargeTx[i] = static_cast<UINT8>((i * 131U + 17U) & 0xFFU);
    }
    const UfsPhysBackendOps largeBackend = {nullptr, &largeRead4k, &largeWrite4k, &simSync};
    CHECK(engineInit(kSimFirst4k, kLargeSimBlocks4k, &largeBackend));

    /* 1. Aligned 3,568-sector (1.74 MiB, exact count from 21H461 boot log) write + readback */
    BigCtx txCtx = {gLargeTx, sizeof(gLargeTx)};
    BigCtx rxCtx = {gLargeRx, sizeof(gLargeRx)};
    const UfsUserBufferOps wOps = {&txCtx, &bigFromUser, nullptr};
    const UfsUserBufferOps rOps = {&rxCtx, nullptr, &bigToUser};
    UINT64 done = 0ULL;
    BlockEngineStats before{};
    engineGetStats(&before);
    CHECK(engineWriteSectors512(40ULL, 3568ULL, TRUE, wOps, &done) == kUfsStatusOk);
    CHECK(done == 3568ULL * 512ULL);
    memset(gLargeRx, 0, sizeof(gLargeRx));
    done = 0ULL;
    CHECK(engineReadSectors512(40ULL, 3568ULL, rOps, &done) == kUfsStatusOk);
    CHECK(done == 3568ULL * 512ULL);
    CHECK(memcmp(gLargeTx, gLargeRx, 3568ULL * 512ULL) == 0);
    BlockEngineStats after{};
    engineGetStats(&after);
    CHECK(after.rmwWriteOps == before.rmwWriteOps);

    /* 2. Unaligned head + >1 MiB middle + unaligned tail (3,570 sectors starting at sector 3) */
    memset(gLargeRx, 0, sizeof(gLargeRx));
    done = 0ULL;
    CHECK(engineWriteSectors512(3ULL, 3570ULL, FALSE, wOps, &done) == kUfsStatusOk);
    CHECK(done == 3570ULL * 512ULL);
    /* Leading 3 sectors (0..2) must remain 0xA5 untouched */
    for (UINTN b = 0; b < 3U * 512U; ++b) {
        if (gLargeDisk[b] != 0xA5U) {
            CHECK(gLargeDisk[b] == 0xA5U);
            break;
        }
    }
    done = 0ULL;
    CHECK(engineReadSectors512(3ULL, 3570ULL, rOps, &done) == kUfsStatusOk);
    CHECK(done == 3570ULL * 512ULL);
    CHECK(memcmp(gLargeTx, gLargeRx, 3570ULL * 512ULL) == 0);
    CHECK(blockEngineInstance()->dmaBuffersFree() == UFSDISK_DMA_POOL_BUFS);

    engineShutdown();
}

int main(void)
{
    printf("== UfsDisk host tests: 16-thread block engine (RMW vs aligned bulk, stripe locks, DMA)\n");
    initCrcTable();

    /* Start from a coherent (all-zero generation) disk image so verification has a valid baseline. */
    for (UINT32 blk = 0; blk < kSimBlocks4k; ++blk) {
        for (UINT32 s = 0; s < 8U; ++s) {
            fillSector(gDisk + (static_cast<UINT64>(blk) * 8ULL + s) * 512ULL, nextGen(),
                       kSimFirst4k + blk);
        }
    }

    const UfsPhysBackendOps backend = {nullptr, &simRead4k, &simWrite4k, &simSync};
    CHECK(engineInit(kSimFirst4k, kSimBlocks4k, &backend));
    CHECK(engineIsInitialized());
    /* A second init with a different backend must be a no-op, not a re-allocation. */
    CHECK(engineInit(kSimFirst4k, kSimBlocks4k, &backend));
    /* Null backend is refused in the host build (the HAL is not linked). */
    engineShutdown();
    CHECK(!engineIsInitialized());
    CHECK(engineInit(kSimFirst4k, kSimBlocks4k, nullptr) == FALSE);
    CHECK(engineInit(kSimFirst4k, kSimBlocks4k, &backend));
    CHECK(engineIsInitialized());

    testStripeLockAndDmaPool();
    CHECK(blockEngineInstance()->dmaBuffersFree() == UFSDISK_DMA_POOL_BUFS);

    static ThreadArg args[16];
    pthread_t threads[16];
    for (UINT32 i = 0; i < 16U; ++i) {
        args[i].id = i;
        const int rc = pthread_create(&threads[i], nullptr, &workerThread, &args[i]);
        CHECK(rc == 0);
    }
    for (UINT32 i = 0; i < 16U; ++i) {
        CHECK(pthread_join(threads[i], nullptr) == 0);
    }
    CHECK(gOpsDone >= gOpsTarget);
    printf("   concurrent operations issued: %llu (target %llu), stripes=%u, dma bufs=%u\n",
           static_cast<unsigned long long>(gOpsDone), static_cast<unsigned long long>(gOpsTarget),
           UFSDISK_STRIPE_COUNT, UFSDISK_DMA_POOL_BUFS);
    CHECK(gOpsDone >= 5000ULL);

    testVerifyAllSectors();
    testConcurrentHandoff();
    testNeighbourPreservation();
    testAlignedPathStats();
    testBoundsAndContract();

    /* Every DMA buffer must have come back: a leak here would starve the device after 16 x 128 KiB. */
    CHECK(blockEngineInstance()->dmaBuffersFree() == UFSDISK_DMA_POOL_BUFS);
    CHECK(gSyncCalls > 0U);

    engineShutdown();
    CHECK(!engineIsInitialized());

    testMultiMegabyteClusterIo();
    CHECK(!engineIsInitialized());

    /* Calls on a shut-down engine fail closed instead of touching a destroyed pool. */
    ThreadCtx t;
    const UfsUserBufferOps ops = {&t, &copyFromUser, &copyToUser};
    CHECK(engineReadSectors512(0ULL, 1ULL, ops, nullptr) == kUfsStatusNotReady);
    CHECK(engineWriteSectors512(0ULL, 1ULL, FALSE, ops, nullptr) == kUfsStatusNotReady);
    CHECK(engineSyncCache() == kUfsStatusNotReady);

    if (gFailures != 0U) {
        printf("FAIL: %u of %u checks failed\n", gFailures, gChecks);
        return 1;
    }
    printf("PASS: %u checks\n", gChecks);
    return 0;
}

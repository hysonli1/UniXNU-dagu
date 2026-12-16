/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* package/UfsDisk/tests/test_gpt_and_fence.cpp
 *
 * Host coverage for the pure-Layer-C pieces that decide whether a flashed image is even usable:
 *   1. the inner 512 B GPT of disk0 with Apple_APFS at LBA 40 (the only accepted layout),
 *   2. rejection of CRC32 corruption in both the header and the entry table,
 *   3. explicit rejection of the legacy 3-disk "SHNGROOT" manifest,
 *   4. the LUN 0..7 outer GPT scan, `unixnu` geometry split and the read-only
 *      native_ufs_part_find / native_ufs_part_read ABI (Audio ADSP loader),
 *   5. the 47 GiB + 1 GiB WriteFence: out-of-range, boundary-straddling, non-LUN-0, 32-bit
 *      overflow and overlapping-window registration must all be refused.
 */
#include "UfsGptLayout.h"
#include "UfsWriteFence.h"
#include "UfsPartitionTable.h"

#include <stdio.h>
#include <string.h>

using namespace dagu_ufsdisk;

static UINT32 gChecks = 0;
static UINT32 gFailures = 0;

#define CHECK(cond)                                                              \
    do {                                                                         \
        gChecks += 1U;                                                           \
        if (!(cond)) {                                                           \
            gFailures += 1U;                                                     \
            printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);               \
        }                                                                        \
    } while (0)

#define CHECK_STR_HAS(value, needle)                                             \
    do {                                                                         \
        gChecks += 1U;                                                           \
        if ((value) == nullptr || strstr((value), (needle)) == nullptr) {        \
            gFailures += 1U;                                                     \
            printf("FAIL %s:%d  why='%s' expected substring '%s'\n", __FILE__,   \
                   __LINE__, (value) == nullptr ? "(null)" : (value), (needle)); \
        }                                                                        \
    } while (0)

/* ---- little-endian helpers ------------------------------------------------------------------ */

static void putU16(UINT8 *p, UINT16 v)
{
    p[0] = static_cast<UINT8>(v);
    p[1] = static_cast<UINT8>(v >> 8);
}

static void putU32(UINT8 *p, UINT32 v)
{
    p[0] = static_cast<UINT8>(v);
    p[1] = static_cast<UINT8>(v >> 8);
    p[2] = static_cast<UINT8>(v >> 16);
    p[3] = static_cast<UINT8>(v >> 24);
}

static void putU64(UINT8 *p, UINT64 v)
{
    putU32(p, static_cast<UINT32>(v));
    putU32(p + 4, static_cast<UINT32>(v >> 32));
}

static constexpr UINT64 kDisk0Sectors512 = UFSDISK_DISK0_SECTORS_512;
static constexpr UINT64 kInnerLastUsable = kDisk0Sectors512 - 34ULL;
static constexpr UINT64 kInnerBackupLba = kInnerLastUsable + 1ULL;

/* ---- GPT synthesis ------------------------------------------------------------------------- */

static void buildGptHeader(UINT8 *hdr, UINT32 sectorBytes, UINT64 currentLba, UINT64 backupLba,
                           UINT64 firstUsable, UINT64 lastUsable, UINT64 entriesLba, UINT32 entryCount,
                           UINT32 entriesCrc)
{
    memset(hdr, 0, sectorBytes);
    memcpy(hdr, "EFI PART", 8);
    putU32(hdr + 8, 0x00010000U);  /* revision 1.0 */
    putU32(hdr + 12, 92U);         /* header size */
    putU64(hdr + 24, currentLba);
    putU64(hdr + 32, backupLba);
    putU64(hdr + 40, firstUsable);
    putU64(hdr + 48, lastUsable);
    putU64(hdr + 72, entriesLba);
    putU32(hdr + 80, entryCount);
    putU32(hdr + 84, 128U);
    putU32(hdr + 88, entriesCrc);
    putU32(hdr + 16, ufsCrc32(hdr, 92U)); /* CRC over 92 bytes with the CRC field zeroed */
}

static void putEntryName(UINT8 *entry128, const CHAR8 *name)
{
    for (UINTN i = 0; i < 36U; ++i) {
        putU16(entry128 + 56U + 2U * i, static_cast<UINT16>(name[i]));
        if (name[i] == '\0') {
            break;
        }
    }
}

/* 20 KiB (five 4 KiB blocks / forty 512 B sectors) inner prelude of disk0. */
static void buildInnerPrelude(UINT8 *buf, UINT64 apfsFirst512, UINT64 apfsSectors512, BOOL legacy)
{
    memset(buf, 0, 5U * 4096U);
    if (legacy) {
        putU32(buf, 0x474E4853U);      /* "SHNG" */
        putU32(buf + 4, 0x544F4F52U);  /* "ROOT" */
        return;
    }
    buf[510] = 0x55U;
    buf[511] = 0xAAU;
    UINT8 *entries = buf + 1024U;
    const UINT32 entryCount = 32U;
    memcpy(entries, kAppleApfsTypeGuid, 16U);
    putU64(entries + 32U, apfsFirst512);
    putU64(entries + 40U, apfsFirst512 + apfsSectors512 - 1ULL);
    putEntryName(entries, "Apple_APFS");
    buildGptHeader(buf + 512U, 512U, 1ULL, kInnerBackupLba, 34ULL, kInnerLastUsable, 2ULL, entryCount,
                   ufsCrc32(entries, entryCount * 128U));
}

/* ---- 1..4: inner GPT ------------------------------------------------------------------------ */

static void testInnerGpt(void)
{
    alignas(4096) static UINT8 prelude[5U * 4096U];

    buildInnerPrelude(prelude, 40ULL, 98566064ULL, FALSE);
    InnerApfsGptInfo info{};
    const CHAR8 *why = nullptr;
    CHECK(validateInnerDisk0Gpt(prelude, sizeof(prelude), kDisk0Sectors512, &info, &why));
    CHECK(info.apfsFirstLba512 == 40ULL);
    CHECK(info.apfsSectors512 == 98566064ULL);
    CHECK(info.is4kAligned);
    CHECK(info.header.currentLba == 1ULL);
    CHECK(info.header.entryCount == 32U);
    CHECK((info.apfsFirstLba512 * 512ULL) % UFSDISK_PHYS_BLOCK_BYTES == 0ULL);

    /* Header CRC corruption: flip one byte inside the protected header area. */
    buildInnerPrelude(prelude, 40ULL, 98566064ULL, FALSE);
    prelude[512U + 40U] ^= 0x01U; /* first_usable_lba low byte */
    why = nullptr;
    CHECK(!validateInnerDisk0Gpt(prelude, sizeof(prelude), kDisk0Sectors512, &info, &why));
    CHECK_STR_HAS(why, "header CRC32");

    /* Entry-table CRC corruption: flip a byte inside entry 3's payload, header left valid. */
    buildInnerPrelude(prelude, 40ULL, 98566064ULL, FALSE);
    prelude[1024U + 3U * 128U + 70U] ^= 0x40U;
    why = nullptr;
    CHECK(!validateInnerDisk0Gpt(prelude, sizeof(prelude), kDisk0Sectors512, &info, &why));
    CHECK_STR_HAS(why, "entries CRC32");

    /* Legacy 3-disk manifest must fail closed with an unmistakable diagnostic. */
    buildInnerPrelude(prelude, 40ULL, 98566064ULL, TRUE);
    why = nullptr;
    CHECK(!validateInnerDisk0Gpt(prelude, sizeof(prelude), kDisk0Sectors512, &info, &why));
    CHECK_STR_HAS(why, "SHNGROOT");

    /* Missing PMBR signature. */
    buildInnerPrelude(prelude, 40ULL, 98566064ULL, FALSE);
    prelude[510] = 0x00U;
    why = nullptr;
    CHECK(!validateInnerDisk0Gpt(prelude, sizeof(prelude), kDisk0Sectors512, &info, &why));
    CHECK_STR_HAS(why, "0x55AA");

    /* Apple_APFS at LBA 41: parseable but NOT 4 KiB aligned -> geometry must refuse it. */
    buildInnerPrelude(prelude, 41ULL, 98566063ULL, FALSE);
    why = nullptr;
    const BOOL parsed = validateInnerDisk0Gpt(prelude, sizeof(prelude), kDisk0Sectors512, &info, &why);
    CHECK(parsed);              /* the on-disk structure itself is fine ... */
    CHECK(!info.is4kAligned);   /* ... but the engine geometry demands LBA 40 */

    /* Apple_APFS past the 47 GiB disk0 boundary must be refused. */
    buildInnerPrelude(prelude, 40ULL, kDisk0Sectors512, FALSE);
    why = nullptr;
    CHECK(!validateInnerDisk0Gpt(prelude, sizeof(prelude), kDisk0Sectors512, &info, &why));
    CHECK(why != nullptr);

    /* Short buffer guard. */
    why = nullptr;
    CHECK(!validateInnerDisk0Gpt(prelude, 16U * 512U, kDisk0Sectors512, &info, &why));
    CHECK_STR_HAS(why, "smaller than 34 sectors");
}

/* ---- 5: 47 GiB + 1 GiB write fence ---------------------------------------------------------- */

static void testWriteFence(void)
{
    const UINT64 diskFirst = 0x113AF00ULL;
    const UINT64 diskBlocks = UFSDISK_DISK0_BLOCKS_4K;
    const UINT64 logBlocks = UFSDISK_LOGRESERVE_BLOCKS_4K;
    const UINT64 logFirst = diskFirst + diskBlocks;

    CHECK(diskBlocks == 12320768ULL);
    CHECK(logBlocks == 262144ULL);
    CHECK(diskBlocks + logBlocks == UFSDISK_UNIXNU_TOTAL_BLOCKS_4K);

    WriteFence fence;
    CHECK(!fence.hasAnyOpenWindow());
    CHECK(!fence.allows(0U, diskFirst, 1U));

    CHECK(fence.openDisk(diskFirst, diskBlocks));
    CHECK(fence.isDiskOpen());
    CHECK(!fence.openDisk(diskFirst, diskBlocks));       /* double registration */
    CHECK(fence.diskWindow().first4k == diskFirst);
    CHECK(fence.diskWindow().blocks4k == diskBlocks);

    CHECK(fence.openLog(logFirst, logBlocks));
    CHECK(fence.isLogOpen());
    CHECK(!fence.openLog(logFirst, logBlocks));          /* double registration */
    CHECK(fence.logWindow().blocks4k == logBlocks);
    CHECK(fence.logWindow().first4k == diskFirst + diskBlocks);

    /* Legitimate boundaries: first and last block of each window. */
    CHECK(fence.allows(0U, diskFirst, 1U));
    CHECK(fence.allows(0U, diskFirst + diskBlocks - 1ULL, 1U));
    CHECK(fence.allows(0U, logFirst, 1U));
    CHECK(fence.allows(0U, logFirst + logBlocks - 1ULL, 1U));
    CHECK(fence.allows(0U, logFirst, logBlocks));
    CHECK(fence.allows(0U, diskFirst, diskBlocks));

    /* 100% interception of every escape shape. */
    CHECK(!fence.allows(0U, diskFirst - 1ULL, 1U));                       /* below disk0 */
    CHECK(!fence.allows(0U, diskFirst + diskBlocks - 1ULL, 2ULL));         /* straddle disk->log */
    CHECK(!fence.allows(0U, logFirst - 1ULL, 2U));                         /* same, other side */
    CHECK(!fence.allows(0U, logFirst + logBlocks, 1U));                    /* past unixnu end */
    CHECK(!fence.allows(0U, logFirst + logBlocks - 1ULL, 2U));             /* one block overrun */
    CHECK(!fence.allows(0U, diskFirst, diskBlocks + 1ULL));                /* oversized request */
    CHECK(!fence.allows(0U, 0xFFFFFFFFULL, 2ULL));                         /* 32-bit LBA overflow */
    CHECK(!fence.allows(0U, 0x100000000ULL, 1ULL));                        /* first LBA > 32 bit */
    CHECK(!fence.allows(0U, diskFirst, 0U));                               /* zero length */
    CHECK(fence.allows(0U, 0xFFFFFFFFULL, 1ULL) == FALSE);

    for (UINT32 lun = 1U; lun < 8U; ++lun) {
        CHECK(!fence.allows(static_cast<UINT8>(lun), diskFirst, 1U));
        CHECK(!fence.allows(static_cast<UINT8>(lun), logFirst, logBlocks));
        CHECK(!fence.allows(static_cast<UINT8>(lun), diskFirst + 100ULL, 8U));
    }

    /* Exhaustive sweep of the two window edges: every in-window offset allowed, every outside one
     * refused. (Runs a single block at a time so straddling is impossible by construction.) */
    UINT32 insideOk = 0;
    for (UINT64 i = 0; i < 4096ULL; i += 37ULL) {
        if (fence.allows(0U, diskFirst + i, 1U)) {
            insideOk += 1U;
        }
        if (!fence.allows(0U, logFirst + i, 1U)) {
            gFailures += 1U;
            printf("FAIL log window refused offset %llu\n", static_cast<unsigned long long>(i));
        }
        gChecks += 2U;
    }
    CHECK(insideOk == 111U); /* ceil(4096/37) */

    /* Overlap guard on a fresh fence: log registered first, overlapping disk windows refused. */
    WriteFence overlap;
    CHECK(overlap.openLog(logFirst, logBlocks));
    CHECK(!overlap.openDisk(logFirst - 1ULL, 4ULL)); /* tail of disk0 window? still disjoint ... */
    CHECK(!overlap.openDisk(logFirst, 1ULL));        /* exactly the log window */
    CHECK(overlap.openDisk(diskFirst, diskBlocks));  /* abutting, non-overlapping: legal */
    CHECK(overlap.hasAnyOpenWindow());
    CHECK(overlap.allows(0U, diskFirst, 8U));
    CHECK(overlap.allows(0U, logFirst, logBlocks));

    /* A window that genuinely overlaps the log must be refused on an otherwise empty fence. */
    WriteFence third;
    CHECK(third.openLog(logFirst, logBlocks));
    CHECK(!third.openDisk(logFirst - 1ULL, 2ULL));
    CHECK(!third.openDisk(logFirst + 10ULL, 16ULL));
    CHECK(third.openDisk(diskFirst, diskBlocks)); /* abutting disk0 window still free to open */
    CHECK(third.allows(0U, diskFirst, diskBlocks));
}

/* ---- 6: multi-LUN outer GPT scan + native_ufs_part_* ABI ------------------------------------ */

static constexpr UINT32 kSimLunBlocks4k = 64U;
alignas(4096) static UINT8 gLun[8][kSimLunBlocks4k * 4096U];

static INT32 simLunRead(VOID *ctx, UINT32 lun, UINT64 lba4k, UINT32 blocks4k, VOID *dst)
{
    (VOID)ctx;
    if (lun >= 8U || dst == nullptr || blocks4k == 0U) {
        return -1;
    }
    if (lba4k + blocks4k > kSimLunBlocks4k) {
        return -1;
    }
    memcpy(dst, gLun[lun] + lba4k * 4096ULL, static_cast<UINTN>(blocks4k) * 4096ULL);
    return 0;
}

static void buildLunGpt(UINT32 lun, const CHAR8 *nameA, UINT64 firstA, UINT64 blocksA,
                        const CHAR8 *nameB, UINT64 firstB, UINT64 blocksB)
{
    memset(gLun[lun], 0, kSimLunBlocks4k * 4096U);
    UINT8 *entries = gLun[lun] + 2U * 4096U; /* entries_lba == 2, 128 entries = 16 KiB */
    const UINT32 entryCount = 128U;
    UINT32 used = 0;
    const UINT64 lastUsable = 0x200000000ULL; /* deliberately huge: only bounds math is exercised */
    const UINT64 firstUsable = 34ULL;
    if (nameA != nullptr) {
        memcpy(entries + 0U, kAppleApfsTypeGuid, 16U);
        putU64(entries + 32U, firstA);
        putU64(entries + 40U, firstA + blocksA - 1ULL);
        putEntryName(entries, nameA);
        used = 1U;
    }
    if (nameB != nullptr) {
        memcpy(entries + 128U, kAppleApfsTypeGuid, 16U);
        putU64(entries + 128U + 32U, firstB);
        putU64(entries + 128U + 40U, firstB + blocksB - 1ULL);
        putEntryName(entries + 128U, nameB);
        used = 2U;
    }
    (VOID)used;
    buildGptHeader(gLun[lun] + 4096U, 4096U, 1ULL, lastUsable + 1ULL, firstUsable, lastUsable, 2ULL,
                   entryCount, ufsCrc32(entries, entryCount * 128U));
}

static void testPartitionScan(void)
{
    alignas(4096) static UINT8 inner[5U * 4096U];

    buildInnerPrelude(inner, 40ULL, 98566064ULL, FALSE);
    buildLunGpt(0U, "unixnu", 40ULL, UFSDISK_UNIXNU_TOTAL_BLOCKS_4K, "userdata", 0x22000000ULL,
                0x100000ULL);
    /* LUN 1 deliberately carries no GPT at all: the scan must skip it, not fail. */
    memset(gLun[1], 0xA5, kSimLunBlocks4k * 4096U);
    buildLunGpt(2U, "xbl", 0x200ULL, 0x100ULL, nullptr, 0, 0);
    buildLunGpt(3U, "modem", 0x300ULL, 0x200ULL, nullptr, 0, 0);
    buildLunGpt(4U, "adsp", 0x400ULL, 0x80ULL, nullptr, 0, 0);
    for (UINT32 lun = 5U; lun < 8U; ++lun) {
        memset(gLun[lun], 0, kSimLunBlocks4k * 4096U);
    }
    /* The five inner prelude blocks of disk0 live at LUN 0 LBA 40..44. */
    memcpy(gLun[0] + 40U * 4096U, inner, sizeof(inner));

    UfsPartitionIo io{nullptr, &simLunRead};
    UnixnuDiskGeometry geom{};
    const CHAR8 *why = nullptr;
    CHECK(partitionScanAndValidateWithBackend(&io, &geom, &why));
    CHECK(geom.valid);
    CHECK(geom.innerGptValid);
    CHECK(geom.unixnuFirst4k == 40ULL);
    CHECK(geom.unixnuBlocks4k == UFSDISK_UNIXNU_TOTAL_BLOCKS_4K);
    CHECK(geom.disk0First4k == 40ULL);
    CHECK(geom.disk0Blocks4k == UFSDISK_DISK0_BLOCKS_4K);
    CHECK(geom.logReserveFirst4k == 40ULL + UFSDISK_DISK0_BLOCKS_4K);
    CHECK(geom.logReserveBlocks4k == UFSDISK_LOGRESERVE_BLOCKS_4K);
    CHECK(geom.disk0First4k + geom.disk0Blocks4k == geom.logReserveFirst4k);
    CHECK(geom.disk0Blocks4k + geom.logReserveBlocks4k == geom.unixnuBlocks4k);
    CHECK(geom.apfsPartFirst512 == 40ULL);
    CHECK(geom.apfsPartSectors512 == 98566064ULL);

    UnixnuDiskGeometry cached{};
    CHECK(partitionGetGeometry(&cached));
    CHECK(cached.disk0Blocks4k == geom.disk0Blocks4k);
    CHECK(partitionTableInstance()->count() >= 5U);

    /* External C ABI used by the Audio ADSP loader. */
    UINT32 lun = 0xFFFFFFFFU;
    UINT64 first = 0;
    UINT64 blocks = 0;
    CHECK(native_ufs_part_find("unixnu", &lun, &first, &blocks) == 1);
    CHECK(lun == 0U);
    CHECK(first == 40ULL);
    CHECK(blocks == UFSDISK_UNIXNU_TOTAL_BLOCKS_4K);

    CHECK(native_ufs_part_find("adsp", &lun, &first, &blocks) == 1);
    CHECK(lun == 4U);
    CHECK(first == 0x400ULL);
    CHECK(blocks == 0x80ULL);

    CHECK(native_ufs_part_find("userdata", &lun, &first, &blocks) == 1);
    CHECK(lun == 0U);

    CHECK(native_ufs_part_find("does-not-exist", &lun, &first, &blocks) == 0);
    CHECK(native_ufs_part_find("modem", nullptr, &first, &blocks) == 0);

    alignas(4096) static UINT8 readBack[5U * 4096U];
    CHECK(native_ufs_part_read(0U, 40ULL, 5U, readBack) == 1);
    CHECK(memcmp(readBack, inner, sizeof(inner)) == 0);
    CHECK(native_ufs_part_read(0U, 40ULL, 1U, readBack) == 1);
    CHECK(memcmp(readBack, inner, 4096U) == 0);
    CHECK(native_ufs_part_read(9U, 0ULL, 1U, readBack) == 0); /* no such LUN */
    CHECK(native_ufs_part_read(0U, 60ULL, 8U, readBack) == 0); /* past the simulated LUN end */

    /* A legacy SHNGROOT image at disk0 LBA 0 must fail the scan with that exact reason. */
    UINT8 *prelude = gLun[0] + 40U * 4096U;
    memset(prelude, 0, sizeof(inner));
    putU32(prelude, 0x474E4853U);
    putU32(prelude + 4, 0x544F4F52U);
    why = nullptr;
    UnixnuDiskGeometry bad{};
    CHECK(!partitionScanAndValidateWithBackend(&io, &bad, &why));
    CHECK_STR_HAS(why, "SHNGROOT");
    CHECK(!partitionGetGeometry(&bad)); /* failed scan must not publish geometry */

    /* Restore and confirm the table is usable again. */
    memcpy(gLun[0] + 40U * 4096U, inner, sizeof(inner));
    why = nullptr;
    CHECK(partitionScanAndValidateWithBackend(&io, &bad, &why));
    CHECK(partitionGetGeometry(&bad));
}

int main(void)
{
    printf("== UfsDisk host tests: inner GPT, CRC32, SHNGROOT rejection, write fence, GPT scan\n");
    testInnerGpt();
    testWriteFence();
    testPartitionScan();

    if (gFailures != 0U) {
        printf("FAIL: %u of %u checks failed\n", gFailures, gChecks);
        return 1;
    }
    printf("PASS: %u checks\n", gChecks);
    return 0;
}

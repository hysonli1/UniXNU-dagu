/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host test of the portable storage layer (package/core/Common/fs): the read-only FAT16/FAT32
 * reader (DaguFatFs) and the thin firmware reader built on it (DaguFirmware).
 *
 * No IOKit, no hardware and no vendor code: two synthetic volumes are built in memory and
 * served through a 4 KiB block-read callback, which is the shape a partition reader has.
 *
 *   1. FAT32  - 4096-byte logical sectors, a cluster-chain root, a subdirectory, a long
 *               name, an 8.3 alias, and a file whose chain is fragmented (4 -> 7 -> 5) so
 *               every read crosses a cluster boundary it did not choose;
 *   2. FAT16  - 512-byte sectors, the fixed root directory, a small-cluster chain, an
 *               empty file, and the same lookups by the alias path;
 *   3. error paths - a bad boot signature, impossible geometry, a failing block device, a
 *               file whose first cluster is outside the volume, and a directory chain that
 *               points back at itself (the walk must stop with DaguFatBadFormat instead of
 *               spinning);
 *   4. DaguFirmware - the FAT adapter under a directory prefix (size, paged read at an
 *               offset, the short tail, a directory, a missing name, an over-long joined
 *               path, an absolute name) and the in-memory table adapter with the same
 *               semantics, both reached through the same dispatch.
 *
 * The units are pure C11; the C++ here only drives them. Built with -Wall -Wextra -Werror
 * and ASan/UBSan. */
#include "DaguFatFs.h"
#include "DaguFirmware.h"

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

#define SECTION(name) std::printf("== %s\n", name)

static UINT16 rd16(const UINT8 *p)
{
    return (UINT16)((UINT16)p[0] | (UINT16)((UINT16)p[1] << 8));
}

static UINT32 rd32(const UINT8 *p)
{
    return (UINT32)rd16(p) | ((UINT32)rd16(p + 2) << 16);
}

static void wr16(UINT8 *p, UINT32 v)
{
    p[0] = (UINT8)(v & 0xffu);
    p[1] = (UINT8)((v >> 8) & 0xffu);
}

static void wr32(UINT8 *p, UINT32 v)
{
    p[0] = (UINT8)(v & 0xffu);
    p[1] = (UINT8)((v >> 8) & 0xffu);
    p[2] = (UINT8)((v >> 16) & 0xffu);
    p[3] = (UINT8)(v >> 24);
}

/* Every image byte is a known function of its position, so a read that lands anywhere
 * else is visible instead of plausible. */
static UINT8 pattern(UINT64 position)
{
    return (UINT8)((position * 31u + 7u) & 0xffu);
}

/* Long-name entry chunks, decoded the way the reader does. */
static UINT32 dir_add_lfn(UINT8 *dir, UINT32 at, const CHAR8 *name)
{
    static const UINT32 offsets[13] = {1u, 3u, 5u, 7u, 9u, 14u, 16u, 18u,
                                       20u, 22u, 24u, 28u, 30u};
    UINT32 length = (UINT32)std::strlen(name);
    UINT32 chunks = (length + 12u) / 13u;
    UINT32 chunk;

    for (chunk = chunks; chunk > 0u; --chunk) {
        UINT8 *entry = dir + at;
        UINT32 i;

        std::memset(entry, 0, 32u);
        entry[0] = (UINT8)(chunk | ((chunk == chunks) ? 0x40u : 0u));
        entry[11] = 0x0fu;
        for (i = 0u; i < 13u; ++i) {
            const UINT32 position = (chunk - 1u) * 13u + i;
            UINT32 unit;

            if (position < length) {
                unit = (UINT32)(UINT8)name[position];
            } else if (position == length) {
                unit = 0u;
            } else {
                unit = 0xffffu;
            }
            wr16(entry + offsets[i], unit);
        }
        at += 32u;
    }
    return at;
}

/* One short (8.3) entry; alias is the 11-byte space-padded form. */
static UINT32 dir_add_sfn(UINT8 *dir, UINT32 at, const CHAR8 *alias, UINT8 attr,
                          UINT32 cluster, UINT32 size, BOOL fat32)
{
    UINT8 *entry = dir + at;
    UINT32 i;

    std::memset(entry, ' ', 11u);
    for (i = 0u; i < 11u && alias[i]; ++i) {
        entry[i] = (UINT8)alias[i];
    }
    entry[11] = attr;
    wr16(entry + 20u, fat32 ? (cluster >> 16) : 0u);
    wr16(entry + 26u, cluster & 0xffffu);
    wr32(entry + 28u, size);
    return at + 32u;
}

/* ------------------------------------------------------------ synthetic FAT32 */

static const UINT32 FAT32_BPS = 4096u;   /* logical sector */
static const UINT32 FAT32_RSVD = 32u;
static const UINT32 FAT32_NFATS = 2u;
static const UINT32 FAT32_FATSZ = 4u;    /* sectors per FAT */
static const UINT32 FAT32_SECTORS = 512u;
static const UINT32 FAT32_FAT_OFF = FAT32_RSVD * FAT32_BPS;
static const UINT32 FAT32_DATA_OFF = (FAT32_RSVD + FAT32_NFATS * FAT32_FATSZ) * FAT32_BPS;
static const UINT32 FAT32_CLUSTER = 4096u;

static UINT8 g_fat32[FAT32_SECTORS * FAT32_BPS];
static UINT32 g_fat32_fail;

static UINT8 *fat32_cluster(UINT32 cluster)
{
    return g_fat32 + FAT32_DATA_OFF + (UINT64)(cluster - 2u) * FAT32_CLUSTER;
}

static void fat32_set_fat(UINT32 cluster, UINT32 value)
{
    UINT32 i;

    for (i = 0u; i < FAT32_NFATS; ++i) {
        wr32(g_fat32 + FAT32_FAT_OFF + (UINT64)i * FAT32_FATSZ * FAT32_BPS + cluster * 4u,
             value);
    }
}

static void fat32_build(void)
{
    UINT8 *root;
    UINT8 *image;
    UINT8 data[9000];
    UINT32 at;
    UINT32 i;

    std::memset(g_fat32, 0, sizeof(g_fat32));
    g_fat32_fail = 0u;
    /* BPB */
    g_fat32[0] = 0xebu;
    g_fat32[1] = 0x3cu;
    g_fat32[2] = 0x90u;
    std::memcpy(g_fat32 + 3u, "MSDOS5.0", 8u);
    wr16(g_fat32 + 11u, FAT32_BPS);
    g_fat32[13] = 1u; /* one sector per cluster */
    wr16(g_fat32 + 14u, FAT32_RSVD);
    g_fat32[16] = (UINT8)FAT32_NFATS;
    wr16(g_fat32 + 17u, 0u); /* no fixed root directory on FAT32 */
    wr16(g_fat32 + 19u, 0u);
    g_fat32[21] = 0xf8u;
    wr16(g_fat32 + 22u, 0u); /* the FAT16 size field is zero */
    wr32(g_fat32 + 32u, FAT32_SECTORS);
    wr32(g_fat32 + 36u, FAT32_FATSZ);
    wr32(g_fat32 + 44u, 2u); /* root cluster */
    wr16(g_fat32 + 48u, 1u); /* FSInfo */
    g_fat32[66] = 0x29u;
    wr32(g_fat32 + 67u, 0x12345678u);
    std::memcpy(g_fat32 + 71u, "DAGU FAT32 ", 11u);
    std::memcpy(g_fat32 + 82u, "FAT32   ", 8u);
    g_fat32[510] = 0x55u;
    g_fat32[511] = 0xaau;

    fat32_set_fat(0u, 0x0ffffff8u);
    fat32_set_fat(1u, 0x0fffffffu);
    fat32_set_fat(2u, 0x0fffffffu);  /* root directory */
    fat32_set_fat(3u, 0x0fffffffu);  /* image directory */
    fat32_set_fat(4u, 7u);           /* app.mdt: 4 -> 7 -> 5, deliberately fragmented */
    fat32_set_fat(5u, 0x0fffffffu);
    fat32_set_fat(6u, 0x0fffffffu);  /* hello world sample.txt */
    fat32_set_fat(7u, 5u);
    fat32_set_fat(8u, 0x0fffffffu);  /* app.b00 */

    root = fat32_cluster(2u);
    at = 0u;
    at = dir_add_lfn(root, at, "image");
    at = dir_add_sfn(root, at, "IMAGE", 0x10u, 3u, 0u, 1);
    at = dir_add_lfn(root, at, "hello world sample.txt");
    (void)dir_add_sfn(root, at, "HELLOW~1TXT", 0x20u, 6u, 100u, 1);

    image = fat32_cluster(3u);
    at = 0u;
    at = dir_add_sfn(image, at, ".", 0x10u, 3u, 0u, 1);
    at = dir_add_sfn(image, at, "..", 0x10u, 0u, 0u, 1);
    at = dir_add_lfn(image, at, "app.mdt");
    at = dir_add_sfn(image, at, "APP     MDT", 0x20u, 4u, 9000u, 1);
    (void)dir_add_sfn(image, at, "APP     B00", 0x20u, 8u, 256u, 1);

    for (i = 0u; i < sizeof(data); ++i) {
        data[i] = pattern(i);
    }
    std::memcpy(fat32_cluster(4u), data, FAT32_CLUSTER);
    std::memcpy(fat32_cluster(7u), data + FAT32_CLUSTER, FAT32_CLUSTER);
    std::memcpy(fat32_cluster(5u), data + 2u * FAT32_CLUSTER, 9000u - 2u * FAT32_CLUSTER);
    for (i = 0u; i < 100u; ++i) {
        fat32_cluster(6u)[i] = pattern(10000u + i);
    }
    for (i = 0u; i < 256u; ++i) {
        fat32_cluster(8u)[i] = pattern(20000u + i);
    }
}

/* The 4 KiB block device the reader talks to. */
static INT32 fat32_read(void *context, UINT64 lba4k, UINT32 count4k, UINT8 *dst)
{
    (void)context;
    if (g_fat32_fail) {
        return -1;
    }
    if (lba4k + count4k > sizeof(g_fat32) / DAGU_FAT_BLOCK_BYTES) {
        return -2;
    }
    std::memcpy(dst, g_fat32 + lba4k * DAGU_FAT_BLOCK_BYTES,
                (BYTES)count4k * DAGU_FAT_BLOCK_BYTES);
    return 0;
}

static INT32 count_visit(void *context, const CHAR8 *name, const DaguFatFile *file)
{
    (void)name;
    (void)file;
    ++*(UINT32 *)context;
    return 0;
}

/* Stops after the first entry, which is how a caller asks "is anything there". */
static INT32 stop_visit(void *context, const CHAR8 *name, const DaguFatFile *file)
{
    CHAR8 *first = (CHAR8 *)context;

    (void)file;
    if (first[0] == 0) {
        std::strncpy(first, name, DAGU_FAT_MAX_NAME - 1u);
    }
    return 1;
}

static void test_fat32(void)
{
    DaguFatVolume vol;
    DaguFatFile file;
    UINT8 buffer[9000];
    UINT8 tail[128];
    UINT32 index;
    UINT32 entries = 0u;
    CHAR8 first[DAGU_FAT_MAX_NAME];

    SECTION("FAT32: mount with 4096-byte sectors and a cluster-chain root");
    fat32_build();
    CHECK(dagu_fat_mount(&vol, fat32_read, 0, 0u, sizeof(g_fat32) / DAGU_FAT_BLOCK_BYTES) ==
          DaguFatOk);
    CHECK(vol.fat_type == 32u);
    CHECK(vol.bytes_per_sector == FAT32_BPS);
    CHECK(vol.sectors_per_cluster == 1u);
    CHECK(vol.cluster_bytes == FAT32_CLUSTER);
    CHECK(vol.root_cluster == 2u);
    CHECK(vol.data_offset_bytes == FAT32_DATA_OFF);
    CHECK(vol.fat_size_bytes == FAT32_FATSZ * FAT32_BPS);
    CHECK(rd32(g_fat32 + 36u) == FAT32_FATSZ); /* the field the mount read */
    CHECK(vol.cluster_limit == 474u);
    CHECK(vol.total_clusters == 472u);
    CHECK(vol.root_size_bytes == 0u); /* FAT32 has no fixed root */

    SECTION("FAT32: path lookup, long names and 8.3 aliases");
    CHECK(dagu_fat_find_path(&vol, "image/app.mdt", &file) == DaguFatOk);
    CHECK(file.size == 9000u);
    CHECK(file.first_cluster == 4u);
    CHECK((file.attr & 0x10u) == 0u);
    CHECK(dagu_fat_find_path(&vol, "/IMAGE/APP.MDX", &file) == DaguFatNotFound);
    CHECK(dagu_fat_find_path(&vol, "/IMAGE/APP.MDT", &file) == DaguFatOk);
    CHECK(file.first_cluster == 4u);
    CHECK(dagu_fat_find_path(&vol, "image/app.mdt", &file) == DaguFatOk);
    CHECK(file.first_cluster == 4u);
    /* The alias is the formatted "APP.MDT" form, never the raw 11-byte field. */
    CHECK(dagu_fat_find_path(&vol, "image/APP.MDT", &file) == DaguFatOk);
    CHECK(file.size == 9000u);
    CHECK(dagu_fat_find_path(&vol, "image/APP     MDT", &file) == DaguFatNotFound);
    CHECK(dagu_fat_find_path(&vol, "hello world sample.txt", &file) == DaguFatOk);
    CHECK(file.size == 100u);
    CHECK(dagu_fat_find_path(&vol, "HELLOW~1.TXT", &file) == DaguFatOk);
    CHECK(file.size == 100u);
    CHECK(dagu_fat_find_path(&vol, "image", &file) == DaguFatOk);
    CHECK((file.attr & 0x10u) != 0u);
    CHECK(dagu_fat_find_path(&vol, "image/app.b00", &file) == DaguFatOk);
    CHECK(file.size == 256u && file.first_cluster == 8u);
    CHECK(dagu_fat_find_path(&vol, "image/missing.bin", &file) == DaguFatNotFound);
    CHECK(dagu_fat_find_path(&vol, "image/app.mdt/x", &file) == DaguFatNotFound);
    CHECK(dagu_fat_find_path(&vol, "missing", &file) == DaguFatNotFound);

    SECTION("FAT32: reads across a fragmented chain");
    CHECK(dagu_fat_find_path(&vol, "image/app.mdt", &file) == DaguFatOk);
    std::memset(buffer, 0, sizeof(buffer));
    CHECK(dagu_fat_read_file(&vol, &file, 0u, buffer, sizeof(buffer)) == DaguFatOk);
    for (index = 0u; index < sizeof(buffer); ++index) {
        if (buffer[index] != pattern(index)) {
            break;
        }
    }
    CHECK(index == sizeof(buffer));
    /* 4090..4109 crosses the 4 -> 7 boundary. */
    CHECK(dagu_fat_read_file(&vol, &file, 4090u, tail, 20u) == DaguFatOk);
    for (index = 0u; index < 20u; ++index) {
        if (tail[index] != pattern(4090u + index)) {
            break;
        }
    }
    CHECK(index == 20u);
    /* 8186..8999 crosses 7 -> 5 and ends exactly on the last byte. */
    CHECK(dagu_fat_read_file(&vol, &file, 8186u, buffer, 814u) == DaguFatOk);
    CHECK(buffer[0] == pattern(8186u));
    CHECK(buffer[813] == pattern(8999u));
    CHECK(dagu_fat_read_file(&vol, &file, 8999u, tail, 2u) == DaguFatRange);
    CHECK(dagu_fat_read_file(&vol, &file, 9000u, tail, 0u) == DaguFatOk);
    CHECK(dagu_fat_read_file(&vol, &file, 9001u, tail, 1u) == DaguFatRange);
    CHECK(dagu_fat_read_file(&vol, 0, 0u, tail, 1u) == DaguFatBadArg);
    CHECK(dagu_fat_read_file(&vol, &file, 0u, 0, 1u) == DaguFatBadArg);

    SECTION("FAT32: directory listing");
    CHECK(dagu_fat_list_dir(&vol, "image", count_visit, &entries) == DaguFatOk);
    CHECK(entries == 2u); /* '.' and '..' are skipped */
    entries = 0u;
    CHECK(dagu_fat_list_dir(&vol, "/", count_visit, &entries) == DaguFatOk);
    CHECK(entries == 2u);
    entries = 0u;
    CHECK(dagu_fat_list_dir(&vol, 0, count_visit, &entries) == DaguFatOk); /* null = root */
    CHECK(entries == 2u);
    first[0] = 0;
    CHECK(dagu_fat_list_dir(&vol, "image", stop_visit, first) == DaguFatOk);
    CHECK(std::strcmp(first, "app.mdt") == 0);
    CHECK(dagu_fat_list_dir(&vol, "image/app.mdt", count_visit, &entries) == DaguFatNotFound);
    CHECK(dagu_fat_list_dir(&vol, "nope", count_visit, &entries) == DaguFatNotFound);
    CHECK(dagu_fat_list_dir(&vol, "image", 0, &entries) == DaguFatBadArg);
    CHECK(dagu_fat_list_dir(0, "image", count_visit, &entries) == DaguFatBadArg);

    SECTION("FAT32: bad geometry and a failing block device");
    CHECK(dagu_fat_mount(0, fat32_read, 0, 0u, 1u) == DaguFatBadArg);
    CHECK(dagu_fat_mount(&vol, 0, 0, 0u, 1u) == DaguFatBadArg);
    CHECK(dagu_fat_mount(&vol, fat32_read, 0, 0u, 0u) == DaguFatBadArg);
    fat32_build();
    g_fat32[510] = 0u; /* boot signature */
    CHECK(dagu_fat_mount(&vol, fat32_read, 0, 0u, sizeof(g_fat32) / DAGU_FAT_BLOCK_BYTES) ==
          DaguFatBadFormat);
    fat32_build();
    wr16(g_fat32 + 11u, 256u); /* sector size not a power of two >= 512 */
    CHECK(dagu_fat_mount(&vol, fat32_read, 0, 0u, sizeof(g_fat32) / DAGU_FAT_BLOCK_BYTES) ==
          DaguFatBadFormat);
    fat32_build();
    g_fat32[13] = 0u; /* sectors per cluster */
    CHECK(dagu_fat_mount(&vol, fat32_read, 0, 0u, sizeof(g_fat32) / DAGU_FAT_BLOCK_BYTES) ==
          DaguFatBadFormat);
    fat32_build();
    wr32(g_fat32 + 32u, 0u); /* total sectors */
    CHECK(dagu_fat_mount(&vol, fat32_read, 0, 0u, sizeof(g_fat32) / DAGU_FAT_BLOCK_BYTES) ==
          DaguFatBadFormat);
    fat32_build();
    wr32(g_fat32 + 44u, 1u); /* root cluster below 2 */
    CHECK(dagu_fat_mount(&vol, fat32_read, 0, 0u, sizeof(g_fat32) / DAGU_FAT_BLOCK_BYTES) ==
          DaguFatBadFormat);

    fat32_build();
    CHECK(dagu_fat_mount(&vol, fat32_read, 0, 0u, sizeof(g_fat32) / DAGU_FAT_BLOCK_BYTES) ==
          DaguFatOk);
    g_fat32_fail = 1u;
    CHECK(dagu_fat_find_path(&vol, "image/app.mdt", &file) == DaguFatIoError);
    CHECK(dagu_fat_list_dir(&vol, "image", count_visit, &entries) == DaguFatIoError);
    g_fat32_fail = 0u;

    /* A first cluster outside the volume is a range error, not a read. */
    CHECK(dagu_fat_find_path(&vol, "image/app.b00", &file) == DaguFatOk);
    file.first_cluster = vol.cluster_limit + 8u;
    CHECK(dagu_fat_read_file(&vol, &file, 0u, tail, 16u) == DaguFatRange);

    SECTION("FAT32: a directory chain that points at itself is refused, not spun on");
    {
        /* Fill the whole image directory so the walk cannot stop at a 0x00 terminator,
         * then make its chain link back to itself. The reader must give up with
         * DaguFatBadFormat after at most total_clusters hops. */
        UINT8 *image = fat32_cluster(3u);
        UINT32 at;

        for (at = 0u; at + 32u <= FAT32_CLUSTER; at += 32u) {
            (void)dir_add_sfn(image + at, 0u, "AAAA    TXT", 0x20u, 8u, 1u, 1);
        }
        fat32_set_fat(3u, 3u);
        CHECK(dagu_fat_find_path(&vol, "image/app.mdt", &file) == DaguFatBadFormat);
        entries = 0u;
        CHECK(dagu_fat_list_dir(&vol, "image", count_visit, &entries) == DaguFatBadFormat);
        fat32_build();
        CHECK(dagu_fat_mount(&vol, fat32_read, 0, 0u, sizeof(g_fat32) / DAGU_FAT_BLOCK_BYTES) ==
              DaguFatOk);
    }

    SECTION("FAT32: path arguments");
    CHECK(dagu_fat_find_path(&vol, 0, &file) == DaguFatBadArg);
    CHECK(dagu_fat_find_path(&vol, "x", 0) == DaguFatBadArg);
    CHECK(dagu_fat_find_path(0, "x", &file) == DaguFatBadArg);
    CHECK(dagu_fat_find_path(&vol, "", &file) == DaguFatBadArg);
    CHECK(dagu_fat_find_path(&vol, "/", &file) == DaguFatBadArg);
    CHECK(dagu_fat_find_path(&vol, "////image", &file) == DaguFatOk); /* leading slashes */
    {
        /* A component that cannot fit the internal buffer is refused, not truncated. */
        CHAR8 long_path[DAGU_FAT_MAX_PATH + 8u];

        std::memset(long_path, 'a', sizeof(long_path));
        long_path[sizeof(long_path) - 1u] = 0;
        CHECK(dagu_fat_find_path(&vol, long_path, &file) == DaguFatBadArg);
    }
}

/* ------------------------------------------------------------ synthetic FAT16 */

static const UINT32 FAT16_BPS = 512u;
static const UINT32 FAT16_TOTAL = 128u;   /* logical sectors */
static const UINT32 FAT16_DATA_OFF = 2048u;

static UINT8 g_fat16[FAT16_TOTAL * FAT16_BPS];
static UINT32 g_fat16_first_lba;

static UINT8 *fat16_cluster(UINT32 cluster)
{
    return g_fat16 + FAT16_DATA_OFF + (UINT64)(cluster - 2u) * FAT16_BPS;
}

static void fat16_set_fat(UINT32 cluster, UINT32 value)
{
    UINT32 i;

    for (i = 0u; i < 2u; ++i) {
        wr16(g_fat16 + (1u + i) * FAT16_BPS + cluster * 2u, value);
    }
}

static void fat16_build(void)
{
    UINT8 *root;
    UINT8 *image;
    UINT8 data[1500];
    UINT32 at;
    UINT32 i;

    std::memset(g_fat16, 0, sizeof(g_fat16));
    g_fat16_first_lba = 0u;
    g_fat16[0] = 0xebu;
    g_fat16[1] = 0x3cu;
    g_fat16[2] = 0x90u;
    std::memcpy(g_fat16 + 3u, "MSDOS5.0", 8u);
    wr16(g_fat16 + 11u, FAT16_BPS);
    g_fat16[13] = 1u; /* one 512-byte sector per cluster */
    wr16(g_fat16 + 14u, 1u);
    g_fat16[16] = 2u;
    wr16(g_fat16 + 17u, 16u); /* fixed root: 16 entries */
    wr16(g_fat16 + 19u, FAT16_TOTAL);
    g_fat16[21] = 0xf8u;
    wr16(g_fat16 + 22u, 1u);
    g_fat16[38] = 0x29u;
    std::memcpy(g_fat16 + 54u, "FAT16   ", 8u);
    g_fat16[510] = 0x55u;
    g_fat16[511] = 0xaau;

    fat16_set_fat(0u, 0xfff8u);
    fat16_set_fat(1u, 0xffffu);
    fat16_set_fat(2u, 0xffffu); /* image directory */
    fat16_set_fat(3u, 4u);      /* app.b00: 3 -> 4 -> 5 */
    fat16_set_fat(4u, 5u);
    fat16_set_fat(5u, 0xffffu);
    fat16_set_fat(6u, 7u);      /* app.mdt: 6 -> 7 */
    fat16_set_fat(7u, 0xffffu);

    root = g_fat16 + 3u * FAT16_BPS;
    at = 0u;
    at = dir_add_lfn(root, at, "image");
    at = dir_add_sfn(root, at, "IMAGE", 0x10u, 2u, 0u, 0);
    at = dir_add_lfn(root, at, "empty.txt");
    (void)dir_add_sfn(root, at, "EMPTY   TXT", 0x20u, 0u, 0u, 0);

    image = fat16_cluster(2u);
    at = 0u;
    at = dir_add_sfn(image, at, ".", 0x10u, 2u, 0u, 0);
    at = dir_add_sfn(image, at, "..", 0x10u, 0u, 0u, 0);
    at = dir_add_lfn(image, at, "app.b00");
    at = dir_add_sfn(image, at, "APP     B00", 0x20u, 3u, 1500u, 0);
    (void)dir_add_lfn(image, at, "app.mdt");
    (void)dir_add_sfn(image, at, "APP     MDT", 0x20u, 6u, 700u, 0);

    for (i = 0u; i < sizeof(data); ++i) {
        data[i] = pattern(i);
    }
    std::memcpy(fat16_cluster(3u), data, FAT16_BPS);
    std::memcpy(fat16_cluster(4u), data + FAT16_BPS, FAT16_BPS);
    std::memcpy(fat16_cluster(5u), data + 2u * FAT16_BPS, 1500u - 2u * FAT16_BPS);
    for (i = 0u; i < 700u; ++i) {
        if (i < FAT16_BPS) {
            fat16_cluster(6u)[i] = pattern(3000u + i);
        } else {
            fat16_cluster(7u)[i - FAT16_BPS] = pattern(3000u + i);
        }
    }
}

static INT32 fat16_read(void *context, UINT64 lba4k, UINT32 count4k, UINT8 *dst)
{
    (void)context;
    if (lba4k + count4k > sizeof(g_fat16) / DAGU_FAT_BLOCK_BYTES) {
        return -1;
    }
    std::memcpy(dst, g_fat16 + lba4k * DAGU_FAT_BLOCK_BYTES,
                (BYTES)count4k * DAGU_FAT_BLOCK_BYTES);
    return 0;
}

/* The firmware adapter calls the same block callback, so a failure there must surface as a
 * firmware I/O error and not as "not found". */
static INT32 fat16_read_failing(void *context, UINT64 lba4k, UINT32 count4k, UINT8 *dst)
{
    (void)context;
    (void)lba4k;
    (void)count4k;
    (void)dst;
    return -1;
}

/* --------------------------------------------------------------- DaguFirmware */

static UINT8 g_blob_mdt[300];
static UINT8 g_blob_b00[64];

static UINT8 mem_pattern(UINT64 position)
{
    return (UINT8)(position ^ 0x5au);
}

static void test_firmware(DaguFatVolume *vol16, DaguFatVolume *vol32)
{
    DaguFirmwareReader reader;
    DaguFirmwareFatCtx fat;
    DaguFirmwareMemCtx mem;
    DaguFirmwareMemEntry table[2];
    UINT8 out[1600];
    UINT32 size = 0u;
    UINT32 got = 0u;
    UINT32 i;

    SECTION("DaguFirmware: status codes and argument checks");
    CHECK(DAGU_FW_OK == 0);
    CHECK(DAGU_FW_ERR_ARG == -1);
    CHECK(DAGU_FW_ERR_NOT_FOUND == -2);
    CHECK(DAGU_FW_ERR_IO == -3);
    CHECK(DAGU_FW_ERR_RANGE == -4);
    CHECK(DAGU_FW_MAX_PATH == DAGU_FAT_MAX_PATH);
    CHECK(daguFirmwareSize(0, "x", &size) == DAGU_FW_ERR_ARG);
    CHECK(daguFirmwareRead(0, "x", 0u, out, 1u, &got) == DAGU_FW_ERR_ARG);
    daguFirmwareFatInit(&reader, &fat, vol16, "image");
    CHECK(daguFirmwareSize(&reader, 0, &size) == DAGU_FW_ERR_ARG);
    CHECK(daguFirmwareSize(&reader, "", &size) == DAGU_FW_ERR_ARG);
    CHECK(daguFirmwareSize(&reader, "app.b00", 0) == DAGU_FW_ERR_ARG);
    CHECK(daguFirmwareRead(&reader, "app.b00", 0u, out, 1u, 0) == DAGU_FW_ERR_ARG);
    CHECK(daguFirmwareRead(&reader, "app.b00", 0u, 0, 4u, &got) == DAGU_FW_ERR_ARG);
    /* An all-zero reader (no callbacks) is refused rather than called. */
    {
        DaguFirmwareReader empty;

        empty.context = 0;
        empty.read = 0;
        empty.size = 0;
        CHECK(daguFirmwareSize(&empty, "x", &size) == DAGU_FW_ERR_ARG);
        CHECK(daguFirmwareRead(&empty, "x", 0u, out, 1u, &got) == DAGU_FW_ERR_ARG);
    }

    SECTION("DaguFirmware: the FAT adapter under a directory prefix");
    daguFirmwareFatInit(&reader, &fat, vol16, "image");
    CHECK(daguFirmwareSize(&reader, "app.b00", &size) == DAGU_FW_OK);
    CHECK(size == 1500u);
    CHECK(daguFirmwareSize(&reader, "APP.B00", &size) == DAGU_FW_OK); /* case-insensitive */
    CHECK(size == 1500u);
    CHECK(daguFirmwareSize(&reader, "missing.bin", &size) == DAGU_FW_ERR_NOT_FOUND);
    /* Dot entries are filtered out of every walk, so they are simply not files. */
    CHECK(daguFirmwareSize(&reader, "..", &size) == DAGU_FW_ERR_NOT_FOUND);
    /* The whole file in one call. */
    std::memset(out, 0, sizeof(out));
    CHECK(daguFirmwareRead(&reader, "app.b00", 0u, out, 1500u, &got) == DAGU_FW_OK);
    CHECK(got == 1500u);
    for (i = 0u; i < 1500u; ++i) {
        if (out[i] != pattern(i)) {
            break;
        }
    }
    CHECK(i == 1500u);
    /* Paged read in the middle, across the 3 -> 4 cluster boundary. */
    CHECK(daguFirmwareRead(&reader, "app.b00", 400u, out, 700u, &got) == DAGU_FW_OK);
    CHECK(got == 700u);
    for (i = 0u; i < 700u; ++i) {
        if (out[i] != pattern(400u + i)) {
            break;
        }
    }
    CHECK(i == 700u);
    /* A short tail is not an error: the caller learns how much there was. */
    CHECK(daguFirmwareRead(&reader, "app.b00", 1490u, out, 100u, &got) == DAGU_FW_OK);
    CHECK(got == 10u);
    CHECK(out[0] == pattern(1490u));
    CHECK(daguFirmwareRead(&reader, "app.b00", 1500u, out, 16u, &got) == DAGU_FW_OK);
    CHECK(got == 0u);
    CHECK(daguFirmwareRead(&reader, "app.b00", 1501u, out, 1u, &got) == DAGU_FW_ERR_RANGE);
    CHECK(got == 0u);
    CHECK(daguFirmwareRead(&reader, "missing.bin", 0u, out, 4u, &got) ==
          DAGU_FW_ERR_NOT_FOUND);
    /* An absolute name is the prefix's business, not the caller's. */
    CHECK(daguFirmwareSize(&reader, "/app.b00", &size) == DAGU_FW_ERR_ARG);
    /* Empty prefix: names are volume paths. The FAT32 volume has a two-chunk long name. */
    daguFirmwareFatInit(&reader, &fat, vol32, 0);
    CHECK(daguFirmwareSize(&reader, "hello world sample.txt", &size) == DAGU_FW_OK);
    CHECK(size == 100u);
    CHECK(daguFirmwareRead(&reader, "hello world sample.txt", 90u, out, 32u, &got) ==
          DAGU_FW_OK);
    CHECK(got == 10u);
    CHECK(out[0] == pattern(10000u + 90u));
    CHECK(daguFirmwareSize(&reader, "image", &size) == DAGU_FW_ERR_ARG); /* a directory */
    /* "app.mdt" only exists under image/, so the root lookup must not find it. */
    CHECK(daguFirmwareSize(&reader, "app.mdt", &size) == DAGU_FW_ERR_NOT_FOUND);

    /* A joined path that would not fit is refused, never truncated into a different name. */
    {
        CHAR8 long_prefix[140];
        CHAR8 long_name[40];

        std::memset(long_prefix, 'p', sizeof(long_prefix));
        long_prefix[sizeof(long_prefix) - 1u] = 0;
        std::memset(long_name, 'n', sizeof(long_name));
        long_name[sizeof(long_name) - 1u] = 0;
        daguFirmwareFatInit(&reader, &fat, vol16, long_prefix);
        CHECK(daguFirmwareSize(&reader, long_name, &size) == DAGU_FW_ERR_RANGE);
        CHECK(daguFirmwareRead(&reader, long_name, 0u, out, 1u, &got) == DAGU_FW_ERR_RANGE);
        /* A prefix that fits with its separator still works. */
        daguFirmwareFatInit(&reader, &fat, vol16, "image/");
        CHECK(daguFirmwareSize(&reader, "app.mdt", &size) == DAGU_FW_OK);
        CHECK(size == 700u);
    }

    /* A failing block device is an I/O error, not a missing file. */
    {
        DaguFatVolume broken;
        DaguFirmwareFatCtx broken_ctx;

        CHECK(dagu_fat_mount(&broken, fat16_read_failing, 0, 0u, 0u) == DaguFatBadArg);
        /* Mount over a working read callback, then swap in the failing one. */
        CHECK(dagu_fat_mount(&broken, fat16_read, 0, 0u,
                             sizeof(g_fat16) / DAGU_FAT_BLOCK_BYTES) == DaguFatOk);
        broken.read_blocks = fat16_read_failing;
        daguFirmwareFatInit(&reader, &broken_ctx, &broken, "image");
        CHECK(daguFirmwareSize(&reader, "app.mdt", &size) == DAGU_FW_ERR_IO);
        CHECK(daguFirmwareRead(&reader, "app.mdt", 0u, out, 4u, &got) == DAGU_FW_ERR_IO);
    }

    SECTION("DaguFirmware: the in-memory table adapter");
    for (i = 0u; i < sizeof(g_blob_mdt); ++i) {
        g_blob_mdt[i] = mem_pattern(i);
    }
    for (i = 0u; i < sizeof(g_blob_b00); ++i) {
        g_blob_b00[i] = mem_pattern(1000u + i);
    }
    table[0].name = "app.mdt";
    table[0].data = g_blob_mdt;
    table[0].size = (UINT32)sizeof(g_blob_mdt);
    table[1].name = "app.b00";
    table[1].data = g_blob_b00;
    table[1].size = (UINT32)sizeof(g_blob_b00);
    daguFirmwareMemInit(&reader, &mem, table, 2u);
    CHECK(mem.entries == table && mem.count == 2u);

    CHECK(daguFirmwareSize(&reader, "app.mdt", &size) == DAGU_FW_OK);
    CHECK(size == sizeof(g_blob_mdt));
    CHECK(daguFirmwareSize(&reader, "APP.MDT", &size) == DAGU_FW_OK);
    CHECK(daguFirmwareSize(&reader, "not.there", &size) == DAGU_FW_ERR_NOT_FOUND);
    CHECK(daguFirmwareRead(&reader, "app.mdt", 0u, out, sizeof(g_blob_mdt), &got) ==
          DAGU_FW_OK);
    CHECK(got == sizeof(g_blob_mdt));
    for (i = 0u; i < sizeof(g_blob_mdt); ++i) {
        if (out[i] != mem_pattern(i)) {
            break;
        }
    }
    CHECK(i == sizeof(g_blob_mdt));
    CHECK(daguFirmwareRead(&reader, "app.b00", 32u, out, 512u, &got) == DAGU_FW_OK);
    CHECK(got == 32u); /* clamped to what is left */
    CHECK(out[0] == mem_pattern(1032u));
    CHECK(daguFirmwareRead(&reader, "app.mdt", 300u, out, 8u, &got) == DAGU_FW_OK);
    CHECK(got == 0u);
    CHECK(daguFirmwareRead(&reader, "app.mdt", 301u, out, 8u, &got) == DAGU_FW_ERR_RANGE);
    CHECK(daguFirmwareRead(&reader, "not.there", 0u, out, 8u, &got) == DAGU_FW_ERR_NOT_FOUND);

    /* A table with no storage behaves like an empty one. */
    daguFirmwareMemInit(&reader, &mem, 0, 4u);
    CHECK(mem.count == 0u);
    CHECK(daguFirmwareSize(&reader, "app.mdt", &size) == DAGU_FW_ERR_NOT_FOUND);
    /* Null outputs are refused by the adapters as well as by the dispatch. */
    daguFirmwareMemInit(&reader, &mem, table, 2u);
    CHECK(daguFirmwareSize(&reader, "app.mdt", 0) == DAGU_FW_ERR_ARG);
    CHECK(reader.size(reader.context, "app.mdt", 0) == DAGU_FW_ERR_ARG);
    CHECK(reader.read(reader.context, "app.mdt", 0u, out, 4u, 0) == DAGU_FW_ERR_ARG);
    /* Init with no reader/context must not touch anything. */
    daguFirmwareMemInit(0, 0, table, 2u);
    daguFirmwareFatInit(0, 0, vol16, "image");

    SECTION("DaguFirmware: both adapters behind one dispatch");
    {
        DaguFirmwareReader fat_reader;
        DaguFirmwareReader mem_reader;
        DaguFirmwareFatCtx fat_ctx;

        daguFirmwareFatInit(&fat_reader, &fat_ctx, vol16, "image");
        daguFirmwareMemInit(&mem_reader, &mem, table, 2u);
        CHECK(daguFirmwareSize(&fat_reader, "app.mdt", &size) == DAGU_FW_OK);
        CHECK(size == 700u);
        CHECK(daguFirmwareSize(&mem_reader, "app.mdt", &size) == DAGU_FW_OK);
        CHECK(size == sizeof(g_blob_mdt));
        CHECK(daguFirmwareRead(&fat_reader, "app.mdt", 512u, out, 188u, &got) == DAGU_FW_OK);
        CHECK(got == 188u);
        CHECK(out[0] == pattern(3000u + 512u));
        CHECK(out[187] == pattern(3000u + 699u));
    }
}

/* ========================================================================================= */
/* DaguFirmware split-image helpers: "image/adsp.bNN" and the chunked FAT copy                 */
/* ========================================================================================= */

/* The formatter is the one place the split-image convention is spelled out: the two digits are
 * DECIMAL program-header indices (mdt_loader.c does sprintf(fw_name + len - 3, "b%02d", i)), so
 * index 10 must produce "b10" and never "b0a". The buffer length rule is the other half: the
 * result is strlen(stem) + 5 bytes including the NUL, and anything shorter is refused rather
 * than truncated into a name that would open the wrong file. */
static void test_segment_path(void)
{
    CHAR8 path[32];
    static const struct {
        UINT32 index;
        const CHAR8 *text;
    } cases[] = {
        {0u, "image/adsp.b00"},
        {9u, "image/adsp.b09"},
        {10u, "image/adsp.b10"},
        {99u, "image/adsp.b99"},
    };
    UINT32 i;

    SECTION("DaguFirmware: image/adsp.bNN is decimal and bounded");

    for (i = 0u; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        std::memset(path, 0x7f, sizeof(path));
        CHECK(daguFirmwareFormatSegmentPath("image/adsp", cases[i].index, path, sizeof(path)) ==
              1);
        CHECK(std::strcmp(path, cases[i].text) == 0);
    }

    /* Two digits is the ABI: 100.. would need a third and is refused, not wrapped. */
    std::memset(path, 0x5a, sizeof(path));
    CHECK(daguFirmwareFormatSegmentPath("image/adsp", 100u, path, sizeof(path)) == 0);
    CHECK(daguFirmwareFormatSegmentPath("image/adsp", 250u, path, sizeof(path)) == 0);
    CHECK(daguFirmwareFormatSegmentPath("image/adsp", 0xffffffffu, path, sizeof(path)) == 0);
    CHECK(path[0] == 0x5a); /* a refused call writes nothing */

    /* Null and empty inputs. */
    CHECK(daguFirmwareFormatSegmentPath(0, 0u, path, sizeof(path)) == 0);
    CHECK(daguFirmwareFormatSegmentPath("image/adsp", 0u, 0, sizeof(path)) == 0);
    CHECK(daguFirmwareFormatSegmentPath("", 0u, path, sizeof(path)) == 0);
    CHECK(daguFirmwareFormatSegmentPath("image/adsp", 0u, path, 0u) == 0);

    /* The cap rule, from the exact boundary: "image/adsp" is 10 bytes, so the result needs 15
     * (10 + "." + "b" + two digits + NUL). 14 must be refused, 15 must succeed. */
    std::memset(path, 0x33, sizeof(path));
    CHECK(daguFirmwareFormatSegmentPath("image/adsp", 7u, path, 14u) == 0);
    CHECK(daguFirmwareFormatSegmentPath("image/adsp", 7u, path, 15u) == 1);
    CHECK(std::strcmp(path, "image/adsp.b07") == 0);
    /* Exactly the five result bytes were written; the canary behind them is intact. */
    CHECK(path[15] == 0x33 && path[16] == 0x33);

    /* A one-character stem has the same rule on the other end of the scale: "a.b00" is 5 + NUL. */
    std::memset(path, 0, sizeof(path));
    CHECK(daguFirmwareFormatSegmentPath("a", 0u, path, 5u) == 0);
    CHECK(daguFirmwareFormatSegmentPath("a", 0u, path, 6u) == 1);
    CHECK(std::strcmp(path, "a.b00") == 0);
}

/* The chunked copy is what keeps a multi-megabyte PT_LOAD piece off the kernel stack: the caller
 * supplies the bounce buffer (and its size) and the helper turns one big read into chunkBytes
 * reads at consecutive offsets. The assertions that matter are that every byte lands where the
 * file had it (a chunk boundary is the easy place to get the offset arithmetic wrong), that the
 * tail shorter than chunkBytes is handled, and that nothing past `len` is written. */
static void test_firmware_copy(DaguFatVolume *volume)
{
    static const UINT32 kSize = 1500u; /* image/app.b00's size in the synthetic FAT16 volume */
    DaguFatFile file;
    UINT8 chunk[37]; /* deliberately coprime-ish with 512 and not a power of two */
    UINT8 big[kSize]; /* the same request through one chunk, for the chunkBytes > len case */
    UINT8 dst[kSize + 16u];
    UINT32 i;

    SECTION("DaguFirmware: chunked copy lands every byte");
    CHECK(dagu_fat_find_path(volume, "image/app.b00", &file) == DaguFatOk);
    CHECK(file.size == kSize);

    std::memset(dst, 0xee, sizeof(dst));
    CHECK(daguFirmwareCopyFileChunked(volume, &file, 0u, dst, (UINT64)kSize, chunk,
                                      (UINT32)sizeof(chunk)) == DAGU_FW_OK);
    for (i = 0u; i < kSize; ++i) {
        if (dst[i] != pattern(i)) {
            break;
        }
    }
    CHECK(i == kSize);
    CHECK(dst[kSize] == 0xee && dst[kSize + 1u] == 0xee); /* no overrun past len */

    /* Unaligned start that crosses cluster boundaries, through a chunk that does not divide it. */
    std::memset(dst, 0xcc, sizeof(dst));
    CHECK(daguFirmwareCopyFileChunked(volume, &file, 400u, dst, 700u, chunk,
                                      (UINT32)sizeof(chunk)) == DAGU_FW_OK);
    for (i = 0u; i < 700u; ++i) {
        if (dst[i] != pattern(400u + i)) {
            break;
        }
    }
    CHECK(i == 700u);
    CHECK(dst[700u] == 0xcc);

    /* The last byte, a zero-length copy, and a chunk larger than the whole request. */
    std::memset(dst, 0x00, sizeof(dst));
    CHECK(daguFirmwareCopyFileChunked(volume, &file, kSize - 1u, dst, 1u, chunk,
                                      (UINT32)sizeof(chunk)) == DAGU_FW_OK);
    CHECK(dst[0] == pattern(kSize - 1u));
    CHECK(daguFirmwareCopyFileChunked(volume, &file, 0u, dst, 0u, chunk,
                                      (UINT32)sizeof(chunk)) == DAGU_FW_OK);
    CHECK(dst[0] == pattern(kSize - 1u)); /* len == 0 wrote nothing */
    CHECK(daguFirmwareCopyFileChunked(volume, &file, 0u, dst, (UINT64)kSize, big,
                                      (UINT32)sizeof(big)) == DAGU_FW_OK);
    CHECK(dst[kSize - 1u] == pattern(kSize - 1u));

    /* One byte at a time is slow but the same result: no chunk-size special case. */
    std::memset(dst, 0x11, sizeof(dst));
    CHECK(daguFirmwareCopyFileChunked(volume, &file, 511u, dst, 40u, chunk, 1u) == DAGU_FW_OK);
    for (i = 0u; i < 40u; ++i) {
        if (dst[i] != pattern(511u + i)) {
            break;
        }
    }
    CHECK(i == 40u);

    /* A read that would run past the end of the file fails with DAGU_FW_ERR_IO, the code the
     * caller maps to "segment is shorter than its program header". */
    CHECK(daguFirmwareCopyFileChunked(volume, &file, kSize, dst, 1u, chunk,
                                      (UINT32)sizeof(chunk)) == DAGU_FW_ERR_IO);
    CHECK(daguFirmwareCopyFileChunked(volume, &file, kSize - 8u, dst, 9u, chunk,
                                      (UINT32)sizeof(chunk)) == DAGU_FW_ERR_IO);

    /* Argument checks: every pointer and the chunk size are mandatory. */
    CHECK(daguFirmwareCopyFileChunked(0, &file, 0u, dst, 8u, chunk, 8u) == DAGU_FW_ERR_ARG);
    CHECK(daguFirmwareCopyFileChunked(volume, 0, 0u, dst, 8u, chunk, 8u) == DAGU_FW_ERR_ARG);
    CHECK(daguFirmwareCopyFileChunked(volume, &file, 0u, 0, 8u, chunk, 8u) == DAGU_FW_ERR_ARG);
    CHECK(daguFirmwareCopyFileChunked(volume, &file, 0u, dst, 8u, 0, 8u) == DAGU_FW_ERR_ARG);
    CHECK(daguFirmwareCopyFileChunked(volume, &file, 0u, dst, 8u, chunk, 0u) == DAGU_FW_ERR_ARG);
    /* ... and nothing above wrote to dst on a refused call. */
    CHECK(dst[0] == pattern(511u));
}

int main(void)
{
    DaguFatVolume vol16;

    test_fat32();

    SECTION("FAT16: mount with 512-byte sectors and a fixed root");
    fat16_build();
    CHECK(dagu_fat_mount(&vol16, fat16_read, 0, 0u, 0u) == DaguFatBadArg);
    CHECK(dagu_fat_mount(&vol16, fat16_read, 0, 0u, sizeof(g_fat16) / DAGU_FAT_BLOCK_BYTES) ==
          DaguFatOk);
    CHECK(vol16.fat_type == 16u);
    CHECK(vol16.bytes_per_sector == FAT16_BPS);
    CHECK(vol16.cluster_bytes == FAT16_BPS);
    CHECK(vol16.data_offset_bytes == FAT16_DATA_OFF);
    CHECK(vol16.root_size_bytes == 512u);
    CHECK(vol16.cluster_limit == 126u);
    CHECK(vol16.total_clusters == 124u);
    CHECK(g_fat16_first_lba == 0u);

    test_segment_path();
    test_firmware_copy(&vol16);

    {
        DaguFatFile file;
        UINT8 buffer[1500];
        UINT32 index;

        SECTION("FAT16: names, chains and reads");
        CHECK(dagu_fat_find_path(&vol16, "image/app.b00", &file) == DaguFatOk);
        CHECK(file.size == 1500u);
        CHECK(file.first_cluster == 3u);
        std::memset(buffer, 0, sizeof(buffer));
        CHECK(dagu_fat_read_file(&vol16, &file, 0u, buffer, sizeof(buffer)) == DaguFatOk);
        for (index = 0u; index < sizeof(buffer); ++index) {
            if (buffer[index] != pattern(index)) {
                break;
            }
        }
        CHECK(index == sizeof(buffer));
        /* Unaligned start spanning all three clusters. */
        CHECK(dagu_fat_read_file(&vol16, &file, 400u, buffer, 700u) == DaguFatOk);
        for (index = 0u; index < 700u; ++index) {
            if (buffer[index] != pattern(400u + index)) {
                break;
            }
        }
        CHECK(index == 700u);
        CHECK(dagu_fat_find_path(&vol16, "IMAGE/APP.B00", &file) == DaguFatOk);
        CHECK(dagu_fat_find_path(&vol16, "/image/app.mdt", &file) == DaguFatOk);
        CHECK(file.size == 700u);
        CHECK(dagu_fat_read_file(&vol16, &file, 512u, buffer, 188u) == DaguFatOk);
        CHECK(buffer[0] == pattern(3000u + 512u));
        CHECK(buffer[187] == pattern(3000u + 699u));

        SECTION("FAT16: an empty file");
        CHECK(dagu_fat_find_path(&vol16, "empty.txt", &file) == DaguFatOk);
        CHECK(file.size == 0u);
        CHECK(file.first_cluster == 0u);
        CHECK(dagu_fat_read_file(&vol16, &file, 0u, buffer, 0u) == DaguFatOk);
        CHECK(dagu_fat_read_file(&vol16, &file, 1u, buffer, 1u) == DaguFatRange);

        SECTION("FAT16: root listing and a bad signature");
        {
            UINT32 entries = 0u;

            CHECK(dagu_fat_list_dir(&vol16, "/", count_visit, &entries) == DaguFatOk);
            CHECK(entries == 2u);
            entries = 0u;
            CHECK(dagu_fat_list_dir(&vol16, "image", count_visit, &entries) == DaguFatOk);
            CHECK(entries == 2u);
        }
        g_fat16[510] = 0u;
        CHECK(dagu_fat_mount(&vol16, fat16_read, 0, 0u,
                             sizeof(g_fat16) / DAGU_FAT_BLOCK_BYTES) == DaguFatBadFormat);
        fat16_build();
        CHECK(dagu_fat_mount(&vol16, fat16_read, 0, 0u,
                             sizeof(g_fat16) / DAGU_FAT_BLOCK_BYTES) == DaguFatOk);
        CHECK(dagu_fat_find_path(&vol16, "image/app.b00/x", &file) == DaguFatNotFound);
    }

    {
        DaguFatVolume vol32;

        fat32_build();
        CHECK(dagu_fat_mount(&vol32, fat32_read, 0, 0u, 0u) == DaguFatBadArg);
        CHECK(dagu_fat_mount(&vol32, fat32_read, 0, 0u,
                             sizeof(g_fat32) / DAGU_FAT_BLOCK_BYTES) == DaguFatOk);
        test_firmware(&vol16, &vol32);
    }

    std::printf("\n%d checks, %d failures\n", g_checks, g_failures);
    return (g_failures == 0) ? 0 : 1;
}

/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "DaguFatFs.h"

#include <string.h>

#define LFN_MAX_CHUNKS ((DAGU_FAT_MAX_NAME - 1u) / 13u)
#define DIR_ENTRY_BYTES 32u
#define ATTR_DIRECTORY 0x10u
#define ATTR_LFN 0x0fu
#define ATTR_VOLUME 0x08u

static UINT16 fat_le16(const UINT8 *p)
{
    return (UINT16)((UINT16)p[0] | (UINT16)p[1] << 8);
}

static UINT32 fat_le32(const UINT8 *p)
{
    return (UINT32)fat_le16(p) | (UINT32)fat_le16(p + 2) << 16;
}

static CHAR8 fat_lower(CHAR8 c)
{
    return (c >= 'A' && c <= 'Z') ? (CHAR8)(c + ('a' - 'A')) : c;
}

static BOOL fat_ieq(const CHAR8 *a, const CHAR8 *b)
{
    while (*a && *b) {
        if (fat_lower(*a) != fat_lower(*b)) {
            return 0;
        }
        ++a;
        ++b;
    }
    return *a == 0 && *b == 0;
}

static VOID fat_strcpy(CHAR8 *dst, UINT32 capacity, const CHAR8 *src)
{
    UINT32 i = 0u;

    if (!capacity) {
        return;
    }
    while (src[i] && i + 1u < capacity) {
        dst[i] = src[i];
        ++i;
    }
    dst[i] = 0;
}

/* Reads count4k 4 KiB blocks of the volume at its first LBA. */
static INT32 fat_read_bytes(const DaguFatVolume *vol, UINT64 offset, void *dst, BYTES length)
{
    UINT8 block[DAGU_FAT_BLOCK_BYTES];
    UINT8 *out = (UINT8 *)dst;
    UINT64 cur = offset;
    BYTES rem = length;
    UINT64 part_bytes;

    if (!vol || !vol->read_blocks || !dst) {
        return DaguFatBadArg;
    }
    if (!length) {
        return DaguFatOk;
    }
    part_bytes = vol->part_blocks * DAGU_FAT_BLOCK_BYTES;
    if (offset > part_bytes || length > part_bytes - offset) {
        return DaguFatRange;
    }
    while (rem) {
        const UINT32 in_block = (UINT32)(cur & (DAGU_FAT_BLOCK_BYTES - 1u));
        const UINT64 lba = cur / DAGU_FAT_BLOCK_BYTES;

        if (in_block == 0u && rem >= DAGU_FAT_BLOCK_BYTES) {
            UINT32 blocks = (UINT32)(rem / DAGU_FAT_BLOCK_BYTES);
            if (blocks > 32u) {
                blocks = 32u;
            }
            if (vol->read_blocks(vol->context, vol->part_first_lba + lba, blocks, out) != 0) {
                return DaguFatIoError;
            }
            out += (BYTES)blocks * DAGU_FAT_BLOCK_BYTES;
            cur += (UINT64)blocks * DAGU_FAT_BLOCK_BYTES;
            rem -= (BYTES)blocks * DAGU_FAT_BLOCK_BYTES;
        } else {
            UINT32 take = DAGU_FAT_BLOCK_BYTES - in_block;
            if ((BYTES)take > rem) {
                take = (UINT32)rem;
            }
            if (vol->read_blocks(vol->context, vol->part_first_lba + lba, 1u, block) != 0) {
                return DaguFatIoError;
            }
            memcpy(out, block + in_block, take);
            out += take;
            cur += take;
            rem -= take;
        }
    }
    return DaguFatOk;
}

static UINT64 fat_cluster_offset(const DaguFatVolume *vol, UINT32 cluster)
{
    return vol->data_offset_bytes + (UINT64)(cluster - 2u) * vol->cluster_bytes;
}

static INT32 fat_read_entry(const DaguFatVolume *vol, UINT32 cluster, UINT32 *value)
{
    UINT8 raw[4];
    UINT64 at;
    UINT32 bytes = (vol->fat_type == 32u) ? 4u : 2u;

    if (cluster < 2u || cluster >= vol->cluster_limit) {
        return DaguFatRange;
    }
    at = vol->fat_offset_bytes + (UINT64)cluster * bytes;
    if (fat_read_bytes(vol, at, raw, bytes) != DaguFatOk) {
        return DaguFatIoError;
    }
    *value = (bytes == 4u) ? (fat_le32(raw) & 0x0fffffffu) : (UINT32)fat_le16(raw);
    return DaguFatOk;
}

/* Next cluster of a chain; DAGU_FAT_EOC at the end, bad and out-of-range links end it. */
static INT32 fat_next_cluster(const DaguFatVolume *vol, UINT32 cluster, UINT32 *next)
{
    UINT32 value;
    INT32 rc = fat_read_entry(vol, cluster, &value);

    if (rc != DaguFatOk) {
        return rc;
    }
    if (vol->fat_type == 32u) {
        if (value >= 0x0ffffff8u || value == 0x0ffffff7u) {
            *next = DAGU_FAT_EOC;
            return DaguFatOk;
        }
    } else {
        if (value >= 0xfff8u || value == 0xfff7u) {
            *next = DAGU_FAT_EOC;
            return DaguFatOk;
        }
    }
    if (value < 2u || value >= vol->cluster_limit) {
        *next = DAGU_FAT_EOC;
        return DaguFatOk;
    }
    *next = value;
    return DaguFatOk;
}

typedef struct {
    CHAR8 name[DAGU_FAT_MAX_NAME];
    UINT32 seen;   /* one bit per received chunk */
    UINT32 chunks; /* chunks of the current name, 0 when there is none */
    UINT8 valid;
} DaguFatLfn;

typedef INT32 (*DaguFatEntryFn)(void *context, const CHAR8 *name, const CHAR8 *alias,
                                const DaguFatFile *file);

static VOID lfn_reset(DaguFatLfn *lfn)
{
    lfn->name[0] = 0;
    lfn->seen = 0u;
    lfn->chunks = 0u;
    lfn->valid = 0u;
}

static BOOL lfn_complete(const DaguFatLfn *lfn)
{
    if (!lfn->valid || !lfn->chunks) {
        return 0;
    }
    return lfn->seen == ((1u << lfn->chunks) - 1u);
}

static VOID lfn_push(DaguFatLfn *lfn, const UINT8 *entry)
{
    static const UINT8 offsets[13] = {1u, 3u, 5u, 7u, 9u, 14u, 16u, 18u,
                                      20u, 22u, 24u, 28u, 30u};
    UINT32 seq = (UINT32)(entry[0] & 0x1fu);
    UINT32 base, i;

    if (!seq) {
        lfn_reset(lfn);
        return;
    }
    if ((entry[0] & 0x40u) != 0u) {
        lfn_reset(lfn);
        if (seq > LFN_MAX_CHUNKS) {
            return;
        }
        lfn->chunks = seq;
        lfn->valid = 1u;
    }
    if (!lfn->valid) {
        return;
    }
    if (seq > lfn->chunks) {
        lfn->valid = 0u;
        return;
    }
    lfn->seen |= 1u << (seq - 1u);
    base = (seq - 1u) * 13u;
    for (i = 0u; i < 13u; ++i) {
        const UINT16 unit = fat_le16(entry + offsets[i]);
        if (unit == 0u || unit == 0xffffu) {
            lfn->name[base + i] = 0;
            return;
        }
        lfn->name[base + i] = (unit < 0x80u) ? (CHAR8)unit : '?';
    }
}

static VOID fat_sfn(const UINT8 *entry, CHAR8 *out)
{
    UINT32 i, n = 0u;
    UINT32 base_end = 8u, ext_end = 11u;

    while (base_end > 0u && entry[base_end - 1u] == ' ') {
        --base_end;
    }
    for (i = 0u; i < base_end; ++i) {
        out[n++] = (entry[i] == 0x05u) ? (CHAR8)0xe5 : (CHAR8)entry[i];
    }
    while (ext_end > 8u && entry[ext_end - 1u] == ' ') {
        --ext_end;
    }
    if (ext_end > 8u) {
        out[n++] = '.';
        for (i = 8u; i < ext_end; ++i) {
            out[n++] = (CHAR8)entry[i];
        }
    }
    out[n] = 0;
}

static VOID fat_entry_file(const DaguFatVolume *vol, const UINT8 *entry, DaguFatFile *file)
{
    file->attr = entry[11];
    file->size = fat_le32(entry + 28);
    /* FAT32 keeps the cluster high word at 0x14 and the low word at 0x1a; the bytes in
     * between are reserved, so the field is assembled from the two halves. */
    file->first_cluster = (vol->fat_type == 32u)
                              ? ((UINT32)fat_le16(entry + 20) << 16) | (UINT32)fat_le16(entry + 26)
                              : (UINT32)fat_le16(entry + 26);
}

static BOOL fat_is_dot(const CHAR8 *name)
{
    return (name[0] == '.' && name[1] == 0) ||
           (name[0] == '.' && name[1] == '.' && name[2] == 0);
}

/* Walks a chunk of a directory. Sets *end at the 0x00 terminator, *stop when the visitor
 * asked to stop. */
static INT32 fat_scan_chunk(DaguFatLfn *lfn, const UINT8 *buf, BYTES bytes,
                            const DaguFatVolume *vol, DaguFatEntryFn visit, void *context,
                            UINT8 *stop, UINT8 *end)
{
    BYTES off;

    for (off = 0u; off + DIR_ENTRY_BYTES <= bytes; off += DIR_ENTRY_BYTES) {
        const UINT8 *entry = buf + off;
        CHAR8 name[DAGU_FAT_MAX_NAME];
        CHAR8 sfn[13];
        DaguFatFile file;

        if (entry[0] == 0x00u) {
            *end = 1u;
            return DaguFatOk;
        }
        if (entry[0] == 0xe5u) {
            lfn_reset(lfn);
            continue;
        }
        if (entry[11] == ATTR_LFN) {
            lfn_push(lfn, entry);
            continue;
        }
        if ((entry[11] & ATTR_VOLUME) != 0u) {
            lfn_reset(lfn);
            continue;
        }
        fat_sfn(entry, sfn);
        if (lfn_complete(lfn)) {
            fat_strcpy(name, DAGU_FAT_MAX_NAME, lfn->name);
        } else {
            fat_strcpy(name, DAGU_FAT_MAX_NAME, sfn);
        }
        lfn_reset(lfn);
        if (fat_is_dot(name)) {
            continue;
        }
        fat_entry_file(vol, entry, &file);
        if (visit(context, name, sfn, &file)) {
            *stop = 1u;
            return DaguFatOk;
        }
    }
    return DaguFatOk;
}

/* The directory walk's read window.
 *
 * This used to be DAGU_FAT_BLOCK_BYTES (4096), which put a 4 KiB buffer on the kernel stack of
 * every firmware load: fat_scan_dir() -> fat_read_bytes() nested two of them for 8,592 B, and
 * together with the PAS/GLINK frames that is what overflowed the 16 KiB XNU thread stack during
 * `step 6: qcomPasLoad()`. 512 bytes is still 16 directory entries per read (a multiple of the
 * 32-byte entry, so no entry ever straddles a window) and it leaves the nested pair at ~4.7 KiB.
 * Nothing here is global or stateful: fat_scan_dir() stays a pure, reentrant function, which is
 * what lets ADSP, SLPI and the UFS probe all share it. */
#define DIR_SCAN_CHUNK_BYTES 512u

static INT32 fat_scan_dir(const DaguFatVolume *vol, UINT8 is_root, UINT32 dir_cluster,
                          DaguFatEntryFn visit, void *context)
{
    UINT8 page[DIR_SCAN_CHUNK_BYTES];
    DaguFatLfn lfn;
    UINT8 stop = 0u, end = 0u;

    lfn_reset(&lfn);
    if (is_root && vol->fat_type == 16u) {
        UINT64 pos = vol->root_offset_bytes;
        UINT32 rem = vol->root_size_bytes;

        while (rem && !end && !stop) {
            UINT32 take = (rem > DIR_SCAN_CHUNK_BYTES) ? DIR_SCAN_CHUNK_BYTES : rem;
            INT32 rc = fat_read_bytes(vol, pos, page, take);
            if (rc != DaguFatOk) {
                return rc;
            }
            rc = fat_scan_chunk(&lfn, page, take, vol, visit, context, &stop, &end);
            if (rc != DaguFatOk) {
                return rc;
            }
            pos += take;
            rem -= take;
        }
        return DaguFatOk;
    }
    {
        UINT32 cluster = (is_root && vol->fat_type == 32u) ? vol->root_cluster : dir_cluster;
        UINT32 guard = 0u;

        while (!end && !stop) {
            UINT64 pos;
            UINT32 rem;

            if (cluster < 2u || cluster >= vol->cluster_limit) {
                return DaguFatBadFormat;
            }
            pos = fat_cluster_offset(vol, cluster);
            rem = vol->cluster_bytes;
            while (rem && !end && !stop) {
                UINT32 take = (rem > DIR_SCAN_CHUNK_BYTES) ? DIR_SCAN_CHUNK_BYTES : rem;
                INT32 rc = fat_read_bytes(vol, pos, page, take);
                if (rc != DaguFatOk) {
                    return rc;
                }
                rc = fat_scan_chunk(&lfn, page, take, vol, visit, context, &stop, &end);
                if (rc != DaguFatOk) {
                    return rc;
                }
                pos += take;
                rem -= take;
            }
            if (end || stop) {
                break;
            }
            if (guard++ >= vol->total_clusters) {
                return DaguFatBadFormat;
            }
            {
                const INT32 rc = fat_next_cluster(vol, cluster, &cluster);
                if (rc != DaguFatOk) {
                    return rc;
                }
            }
            if (cluster == DAGU_FAT_EOC) {
                break;
            }
        }
    }
    return DaguFatOk;
}

typedef struct {
    const CHAR8 *target;
    DaguFatFile file;
    BOOL hit;
} DaguFatFind;

static INT32 fat_find_visit(void *context, const CHAR8 *name, const CHAR8 *alias,
                            const DaguFatFile *file)
{
    DaguFatFind *find = (DaguFatFind *)context;

    if (!fat_ieq(name, find->target) && !fat_ieq(alias, find->target)) {
        return 0;
    }
    find->file = *file;
    find->hit = 1;
    return 1;
}

INT32 dagu_fat_mount(DaguFatVolume *vol, DaguFatReadBlocks read_blocks, void *context,
                     UINT64 part_first_lba, UINT64 part_blocks)
{
    UINT8 boot[512];
    UINT32 bps, spc, rsvd, nfats, root_entries, spf16, fat_sectors, root_dir_sectors;
    UINT32 totals16, totals32, fat32_sectors, root_cluster;
    UINT64 declared, part_bytes, data_offset, usable, data_clusters;
    UINT64 fat_entries, limit;
    INT32 rc;

    if (!vol || !read_blocks || part_blocks == 0u) {
        return DaguFatBadArg;
    }
    memset(vol, 0, sizeof(*vol));
    vol->read_blocks = read_blocks;
    vol->context = context;
    vol->part_first_lba = part_first_lba;
    vol->part_blocks = part_blocks;
    rc = fat_read_bytes(vol, 0u, boot, sizeof(boot));
    if (rc != DaguFatOk) {
        return rc;
    }
    if (boot[510] != 0x55u || boot[511] != 0xaau) {
        return DaguFatBadFormat;
    }
    bps = fat_le16(boot + 11);
    spc = boot[13];
    rsvd = fat_le16(boot + 14);
    nfats = boot[16];
    root_entries = fat_le16(boot + 17);
    totals16 = fat_le16(boot + 19);
    spf16 = fat_le16(boot + 22);
    totals32 = fat_le32(boot + 32);
    fat32_sectors = fat_le32(boot + 36);
    root_cluster = fat_le32(boot + 44);

    if (bps < 512u || bps > DAGU_FAT_MAX_SECTOR_BYTES || (bps & (bps - 1u)) != 0u) {
        return DaguFatBadFormat;
    }
    if (spc == 0u || spc > 128u || (spc & (spc - 1u)) != 0u) {
        return DaguFatBadFormat;
    }
    if (rsvd == 0u || nfats == 0u || nfats > 4u) {
        return DaguFatBadFormat;
    }
    /* spf16 is the FAT16 size; on a FAT32 volume it is zero and the size lives at 0x24,
     * whose bytes are the FAT16 extended-boot-signature area and cannot be consulted. */
    if (spf16 != 0u) {
        vol->fat_type = 16u;
        fat_sectors = spf16;
    } else if (fat32_sectors != 0u && root_entries == 0u) {
        vol->fat_type = 32u;
        fat_sectors = fat32_sectors;
    } else {
        return DaguFatBadFormat;
    }
    if (vol->fat_type == 16u && root_entries == 0u) {
        return DaguFatBadFormat;
    }
    if (vol->fat_type == 32u && (root_entries != 0u || root_cluster < 2u)) {
        return DaguFatBadFormat;
    }
    root_dir_sectors = (root_entries * 32u + bps - 1u) / bps;
    vol->bytes_per_sector = bps;
    vol->sectors_per_cluster = spc;
    vol->cluster_bytes = bps * spc;
    if (vol->cluster_bytes == 0u || vol->cluster_bytes > 65536u) {
        return DaguFatBadFormat;
    }
    vol->fat_size_bytes = (UINT64)fat_sectors * bps;
    vol->fat_offset_bytes = (UINT64)rsvd * bps;
    vol->root_offset_bytes = (UINT64)(rsvd + nfats * fat_sectors) * bps;
    vol->root_size_bytes = root_entries * 32u;
    data_offset = ((UINT64)rsvd + (UINT64)nfats * fat_sectors + root_dir_sectors) * bps;
    vol->data_offset_bytes = data_offset;
    vol->root_cluster = root_cluster;
    declared = (UINT64)(totals16 ? totals16 : totals32) * bps;
    part_bytes = part_blocks * DAGU_FAT_BLOCK_BYTES;
    if (!declared || data_offset >= part_bytes || data_offset >= declared) {
        return DaguFatBadFormat;
    }
    if (vol->fat_type == 16u &&
        vol->root_offset_bytes + vol->root_size_bytes > part_bytes) {
        return DaguFatBadFormat;
    }
    usable = (declared < part_bytes) ? declared : part_bytes;
    data_clusters = (usable - data_offset) / vol->cluster_bytes;
    fat_entries = vol->fat_size_bytes / ((vol->fat_type == 32u) ? 4u : 2u);
    limit = 2u + data_clusters;
    if (limit > fat_entries) {
        limit = fat_entries;
    }
    if (vol->fat_type == 32u) {
        if (limit > 0x0ffffff7u) {
            limit = 0x0ffffff7u;
        }
    } else if (limit > 0xfff7u) {
        limit = 0xfff7u;
    }
    if (limit < 4u) {
        return DaguFatBadFormat;
    }
    vol->cluster_limit = (UINT32)limit;
    vol->total_clusters = (UINT32)(limit - 2u);
    if (vol->fat_type == 32u && root_cluster >= vol->cluster_limit) {
        return DaguFatBadFormat;
    }
    if (vol->fat_type == 16u && root_dir_sectors == 0u) {
        return DaguFatBadFormat;
    }
    return DaguFatOk;
}

INT32 dagu_fat_find_path(const DaguFatVolume *vol, const CHAR8 *path, DaguFatFile *out)
{
    UINT8 is_root = 1u;
    UINT32 dir_cluster = 0u;
    DaguFatFile current;

    if (!vol || !path || !out || !vol->read_blocks) {
        return DaguFatBadArg;
    }
    memset(&current, 0, sizeof(current));
    while (*path == '/') {
        ++path;
    }
    if (!*path) {
        return DaguFatBadArg;
    }
    while (*path) {
        CHAR8 component[DAGU_FAT_MAX_PATH];
        UINT32 length = 0u;
        DaguFatFind find;
        INT32 rc;

        while (*path && *path != '/') {
            if (length + 1u >= DAGU_FAT_MAX_PATH) {
                return DaguFatBadArg;
            }
            component[length++] = *path++;
        }
        component[length] = 0;
        while (*path == '/') {
            ++path;
        }
        if (!length) {
            continue;
        }
        memset(&find, 0, sizeof(find));
        find.target = component;
        rc = fat_scan_dir(vol, is_root, dir_cluster, fat_find_visit, &find);
        if (rc != DaguFatOk) {
            return rc;
        }
        if (!find.hit) {
            return DaguFatNotFound;
        }
        current = find.file;
        if (*path) {
            if ((current.attr & ATTR_DIRECTORY) == 0u) {
                return DaguFatNotFound;
            }
            is_root = 0u;
            dir_cluster = current.first_cluster;
            if (dir_cluster < 2u) {
                return DaguFatBadFormat;
            }
        }
    }
    *out = current;
    return DaguFatOk;
}

INT32 dagu_fat_read_file(const DaguFatVolume *vol, const DaguFatFile *file,
                         UINT64 offset, void *dst, BYTES length)
{
    UINT32 cluster;
    UINT32 skip, off_in, i;
    UINT8 *out = (UINT8 *)dst;
    BYTES rem = length;

    if (!vol || !file || !dst) {
        return DaguFatBadArg;
    }
    if (offset > file->size || length > (UINT64)file->size - offset) {
        return DaguFatRange;
    }
    if (!length) {
        return DaguFatOk;
    }
    if (file->first_cluster < 2u || file->first_cluster >= vol->cluster_limit) {
        return DaguFatRange;
    }
    cluster = file->first_cluster;
    skip = (UINT32)(offset / vol->cluster_bytes);
    off_in = (UINT32)(offset % vol->cluster_bytes);
    for (i = 0u; i < skip; ++i) {
        const INT32 rc = fat_next_cluster(vol, cluster, &cluster);
        if (rc != DaguFatOk) {
            return rc;
        }
        if (cluster == DAGU_FAT_EOC) {
            return DaguFatRange;
        }
    }
    while (rem) {
        const UINT32 available = vol->cluster_bytes - off_in;
        UINT32 take = ((BYTES)available > rem) ? (UINT32)rem : available;
        INT32 rc = fat_read_bytes(vol, fat_cluster_offset(vol, cluster) + off_in, out, take);

        if (rc != DaguFatOk) {
            return rc;
        }
        out += take;
        rem -= take;
        if (!rem) {
            break;
        }
        rc = fat_next_cluster(vol, cluster, &cluster);
        if (rc != DaguFatOk) {
            return rc;
        }
        if (cluster == DAGU_FAT_EOC) {
            return DaguFatRange;
        }
        off_in = 0u;
    }
    return DaguFatOk;
}

typedef struct {
    DaguFatVisitor visitor;
    void *context;
} DaguFatList;

static INT32 fat_list_trampoline(void *context, const CHAR8 *name, const CHAR8 *alias,
                                 const DaguFatFile *file)
{
    DaguFatList *list = (DaguFatList *)context;

    (void)alias;
    return list->visitor(list->context, name, file);
}

INT32 dagu_fat_list_dir(const DaguFatVolume *vol, const CHAR8 *path,
                        DaguFatVisitor visitor, void *context)
{
    UINT8 is_root = 1u;
    UINT32 dir_cluster = 0u;
    DaguFatFile directory;
    DaguFatList list;

    if (!vol || !visitor || !vol->read_blocks) {
        return DaguFatBadArg;
    }
    if (path && *path && !(path[0] == '/' && path[1] == 0)) {
        INT32 rc;

        rc = dagu_fat_find_path(vol, path, &directory);
        if (rc != DaguFatOk) {
            return rc;
        }
        if ((directory.attr & ATTR_DIRECTORY) == 0u) {
            return DaguFatNotFound;
        }
        is_root = 0u;
        dir_cluster = directory.first_cluster;
    }
    list.visitor = visitor;
    list.context = context;
    return fat_scan_dir(vol, is_root, dir_cluster, fat_list_trampoline, &list);
}

/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Zero-allocation, read-only FAT32 + FAT16 reader for the dagu firmware partition.
 *
 * The block device is addressed in 4 KiB units, the shape native_ufs_part_read() has:
 * read_blocks(context, lba4k, count4k, dst) fills count4k * 4096 bytes. Logical sectors
 * of 512, 1024, 2048 or 4096 bytes and clusters of up to 64 KiB are handled by mapping
 * every volume byte range onto those 4 KiB blocks, so the same reader serves the retail
 * NON-HLOS image (FAT16, 4096-byte sectors) and a FAT32 card image.
 *
 * Supported: 8.3 short names, long file names (ASCII subset), subdirectories such as
 * "image/adsp.mdt", FAT16 fixed root and FAT32 cluster-chain root. Not supported: FAT12,
 * writes, allocation, fragmentation repair. The reader never allocates and never logs.
 *
 * This unit is pure: no IOKit, no MMIO, no globals; the host test compiles it directly
 * and the bring-up code passes native_ufs_part_read as the block callback. */
#ifndef DAGU_FAT_FS_H
#define DAGU_FAT_FS_H

#include "types.h"

#ifdef __cplusplus
extern "C" {
#endif

#define DAGU_FAT_BLOCK_BYTES      4096u
#define DAGU_FAT_MAX_SECTOR_BYTES 4096u
#define DAGU_FAT_MAX_NAME         128u
#define DAGU_FAT_MAX_PATH         128u
#define DAGU_FAT_EOC              0xffffffffu

/* Reads count4k blocks of 4096 bytes at 4 KiB LBA lba4k into dst; 0 on success. */
typedef INT32 (*DaguFatReadBlocks)(void *context, UINT64 lba4k, UINT32 count4k, UINT8 *dst);

enum {
    DaguFatOk = 0,
    DaguFatBadArg = -1,
    DaguFatIoError = -2,
    DaguFatNotFound = -3,
    DaguFatBadFormat = -4,
    DaguFatRange = -5,
};

typedef struct {
    DaguFatReadBlocks read_blocks;
    void *context;
    UINT64 part_first_lba;   /* 4 KiB LBA of the volume start */
    UINT64 part_blocks;      /* 4 KiB blocks of the volume */
    UINT32 fat_type;         /* 16 or 32 */
    UINT32 bytes_per_sector; /* logical sector of the BPB */
    UINT32 sectors_per_cluster;
    UINT32 cluster_bytes;
    UINT64 fat_offset_bytes; /* first FAT */
    UINT64 fat_size_bytes;   /* one FAT */
    UINT64 root_offset_bytes;/* FAT16 fixed root directory */
    UINT32 root_size_bytes;
    UINT64 data_offset_bytes;
    UINT32 root_cluster;     /* FAT32 root directory cluster */
    UINT32 cluster_limit;    /* one past the last valid cluster number */
    UINT32 total_clusters;
} DaguFatVolume;

typedef struct {
    UINT32 first_cluster;
    UINT32 size;
    UINT8 attr;             /* 0x10 = directory, 0x08 = volume label */
} DaguFatFile;

/* Directory visitor: return 1 to stop the walk. The name is the long name when the
 * entry has one, else the formatted 8.3 name. */
typedef INT32 (*DaguFatVisitor)(void *context, const CHAR8 *name, const DaguFatFile *file);

/* Mounts the volume that starts at part_first_lba (4 KiB units) and is part_blocks long. */
INT32 dagu_fat_mount(DaguFatVolume *vol, DaguFatReadBlocks read_blocks, void *context,
                     UINT64 part_first_lba, UINT64 part_blocks);

/* Locates a file or directory by case-insensitive path ("image/adsp.mdt", "/image"). */
INT32 dagu_fat_find_path(const DaguFatVolume *vol, const CHAR8 *path, DaguFatFile *out);

/* Reads length bytes of an opened file at offset (the range must lie inside the file). */
INT32 dagu_fat_read_file(const DaguFatVolume *vol, const DaguFatFile *file,
                         UINT64 offset, void *dst, BYTES length);

/* Walks the entries of a directory; path may be null or "/" for the root. */
INT32 dagu_fat_list_dir(const DaguFatVolume *vol, const CHAR8 *path,
                        DaguFatVisitor visitor, void *context);

#ifdef __cplusplus
}
#endif

#endif /* DAGU_FAT_FS_H */

/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* package/UfsDisk/engine/UfsPartitionTable.h
 *
 * Layer C partition table: scans the outer 4 KiB GPT of LUN 0..7 once at bring-up, caches every
 * named partition (name / LUN / first 4 KiB block / block count) and derives the `unixnu` geometry
 *      48.00 GiB unixnu  =  47.00 GiB disk0 (0x113AF00 .. )  +  1.00 GiB log/export reserve
 * then validates the inner 512 B GPT of disk0 (Apple_APFS expected at 4 KiB-aligned LBA 40).
 *
 * The cached table backs the read-only external C ABI used by the Audio ADSP loader:
 *   native_ufs_part_find()  -- name -> (lun, first4k, blocks4k)
 *   native_ufs_part_read()  -- chunked 4 KiB reads of a previously found extent
 * Both are read-only by construction; no code path here can issue a write to LUN 1..7.
 *
 * Publication is lock-free: records are written first, then `valid` is raised with a release store,
 * and readers acquire-load it. Scanning happens once, single-threaded, during bootstrap.
 */
#ifndef DAGU_UFSDISK_PARTITION_TABLE_H
#define DAGU_UFSDISK_PARTITION_TABLE_H

#include "UfsDiskAbi.h"
#include "UfsEngineContract.h"
#include "UfsGptLayout.h"

namespace dagu_ufsdisk {

inline constexpr UINT32 kPartitionMaxLuns = 8;
inline constexpr UINT32 kPartitionMaxRecords = 128;
inline constexpr UINTN  kPartitionNameChars = 37; /* 36 UTF-16 code units + NUL */

/* LUN-aware read primitive: the outer GPT scan touches LUN 0..7, while UfsPhysBackendOps (block
 * engine contract) is LUN-0 relative. The compiled-in default wraps halRead4k(lun, ...). */
struct UfsPartitionIo {
    VOID *ctx;
    INT32 (*read4kLun)(VOID *ctx, UINT32 lun, UINT64 lba4k, UINT32 blocks4k, VOID *dst);
};

struct PartitionRecord {
    CHAR8  name[kPartitionNameChars];
    UINT32 lun;
    UINT64 first4k;
    UINT64 blocks4k;
};

class UfsPartitionTable {
public:
    constexpr UfsPartitionTable() = default;

    /* io == nullptr selects the HAL default (halRead4k on explicit LUN 0..7). */
    BOOL scan(const UfsPartitionIo *io, UnixnuDiskGeometry *outGeom, const CHAR8 **why);
    BOOL geometry(UnixnuDiskGeometry *outGeom) const;
    BOOL isReady() const { return __atomic_load_n(&valid_, __ATOMIC_ACQUIRE); }
    UINT32 count() const { return __atomic_load_n(&recordCount_, __ATOMIC_ACQUIRE); }
    const PartitionRecord *records() const { return records_; }

    BOOL find(const CHAR8 *name, UINT32 *lun, UINT64 *first4k, UINT64 *blocks4k) const;
    INT32 read(UINT32 lun, UINT64 lba4k, UINT32 blocks4k, VOID *dst,
               const UfsPartitionIo *io) const;

private:
    /* Parses one LUN's outer GPT into `outRecords`; returns the number of named entries appended. */
    static BOOL parseLunGpt(UINT32 lun, const UfsPartitionIo &io,
                            PartitionRecord *outRecords, UINT32 maxRecords, UINT32 *outCount,
                            const CHAR8 **why);

    /* Reader captured by the successful scan: native_ufs_part_read() must later use the same
     * LUN-aware primitive the table was validated with (HAL in the kernel, simulated on the host). */
    UfsPartitionIo ioCache_ = {};
    BOOL ioCached_ = FALSE;

    PartitionRecord records_[kPartitionMaxRecords] = {};
    UINT32 recordCount_ = 0;
    UnixnuDiskGeometry geom_ = {};
    BOOL valid_ = FALSE;
};

UfsPartitionTable *partitionTableInstance();

/* include/UfsDiskAbi.h Layer C contract. */
BOOL partitionScanAndValidate(UnixnuDiskGeometry *outGeom, const CHAR8 **why);
BOOL partitionGetGeometry(UnixnuDiskGeometry *outGeom);

/* Same scan with an injected reader (used by the host suite's simulated multi-LUN disk). */
BOOL partitionScanAndValidateWithBackend(const UfsPartitionIo *io, UnixnuDiskGeometry *outGeom,
                                         const CHAR8 **why);

/* Read-only lookups behind native_ufs_part_find/native_ufs_part_read. */
BOOL partitionFindNamed(const CHAR8 *name, UINT32 *lun, UINT64 *first4k, UINT64 *blocks4k);
INT32 partitionReadBlocks(UINT32 lun, UINT64 lba4k, UINT32 blocks4k, VOID *dst);

} /* namespace dagu_ufsdisk */

#endif /* DAGU_UFSDISK_PARTITION_TABLE_H */

/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* package/UfsDisk/include/UfsWriteFence.h
 *
 * Pure hardware-level physical write fence for UFS LUN 0.
 *
 * Design invariants:
 *   - Only LUN 0 is ever writable; LUN 1..N (boot, xbl, modem, fsg, etc.) are strictly read-only.
 *   - At most two immutable, non-overlapping 4 KiB LBA windows may be registered once per boot:
 *       1. Log/Export window (inside the tail 1.00 GiB reserve of `unixnu`)
 *       2. Disk0 whole-disk window (the front 47.00 GiB of `unixnu`)
 *   - Every write request MUST lie completely within one single registered window (no straddling
 *     the boundary between disk0 and log, no writing outside `unixnu`, no 32-bit SCSI(10) LBA
 *     overflow).
 *   - Header-only, zero IOKit dependencies, directly unit-tested on macOS host.
 */
#ifndef DAGU_UFSDISK_WRITE_FENCE_H
#define DAGU_UFSDISK_WRITE_FENCE_H

#include "UfsDiskAbi.h"

namespace dagu_ufsdisk {

struct WriteWindowRange {
    BOOL   open;
    UINT64 first4k;
    UINT64 blocks4k;
};

class WriteFence {
public:
    constexpr WriteFence() : log_{FALSE, 0, 0}, disk_{FALSE, 0, 0} {}

    VOID resetForTest() {
        log_  = {FALSE, 0, 0};
        disk_ = {FALSE, 0, 0};
    }

    BOOL openLog(UINT64 first4k, UINT64 blocks4k) {
        if (log_.open || !valid32BitSpan(first4k, blocks4k)) return FALSE;
        if (disk_.open && overlaps(first4k, blocks4k, disk_.first4k, disk_.blocks4k)) return FALSE;
        log_ = {TRUE, first4k, blocks4k};
        return TRUE;
    }

    BOOL openDisk(UINT64 first4k, UINT64 blocks4k) {
        if (disk_.open || !valid32BitSpan(first4k, blocks4k)) return FALSE;
        if (log_.open && overlaps(first4k, blocks4k, log_.first4k, log_.blocks4k)) return FALSE;
        disk_ = {TRUE, first4k, blocks4k};
        return TRUE;
    }

    BOOL allows(UINT8 lun, UINT64 lba4k, UINT32 blocks4k) const {
        if (lun != 0U || blocks4k == 0U) return FALSE;
        if (!valid32BitSpan(lba4k, blocks4k)) return FALSE;
        return contains(disk_, lba4k, blocks4k) || contains(log_, lba4k, blocks4k);
    }

    BOOL hasAnyOpenWindow() const { return disk_.open || log_.open; }
    BOOL isDiskOpen() const { return disk_.open; }
    BOOL isLogOpen() const { return log_.open; }
    WriteWindowRange diskWindow() const { return disk_; }
    WriteWindowRange logWindow() const { return log_; }

private:
    static constexpr BOOL valid32BitSpan(UINT64 first, UINT64 count) {
        if (count == 0ULL || first > 0xFFFFFFFFULL) return FALSE;
        /* READ(10)/WRITE(10) LBA field is 32-bit; last LBA = first + count - 1 <= 0xFFFFFFFF */
        return (count - 1ULL) <= (0xFFFFFFFFULL - first);
    }

    static constexpr BOOL overlaps(UINT64 aFirst, UINT64 aCount, UINT64 bFirst, UINT64 bCount) {
        /* Overflow-safe half-open interval overlap: aFirst < bEnd && bFirst < aEnd */
        return (aFirst - bFirst < bCount) || (bFirst - aFirst < aCount)
               ? ((aFirst <= bFirst) ? (bFirst - aFirst < aCount) : (aFirst - bFirst < bCount))
               : FALSE;
    }

    static constexpr BOOL contains(const WriteWindowRange &w, UINT64 lba, UINT64 count) {
        if (!w.open || lba < w.first4k) return FALSE;
        const UINT64 rel = lba - w.first4k;
        return rel < w.blocks4k && count <= (w.blocks4k - rel);
    }

    WriteWindowRange log_;
    WriteWindowRange disk_;
};

} /* namespace dagu_ufsdisk */

#endif /* DAGU_UFSDISK_WRITE_FENCE_H */

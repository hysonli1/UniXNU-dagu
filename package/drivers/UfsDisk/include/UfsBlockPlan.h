/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* package/UfsDisk/include/UfsBlockPlan.h
 *
 * Pure 512 B logical sector -> 4096 B physical UFS LBA decomposition & 64-slot stripe bitmask
 * calculator.
 *
 * Every 512 B logical I/O [sector512, sector512 + count512) decomposes deterministically into at
 * most three disjoint physical 4 KiB phases:
 *   1. Head partial 4K block  (when sector512 % 8 != 0, or total request < 8 sectors within 1 LBA)
 *   2. Middle aligned 4K bulk (0 or more contiguous full 4096 B blocks)
 *   3. Tail partial 4K block  (when remaining end sectors % 8 != 0 on a distinct LBA > headLba4k)
 *
 * Concurrency invariant:
 *   `stripeMask` sets bit `(lba4k & 63)` for EVERY 4 KiB physical block touched by ANY phase
 *   (Head, Middle, and Tail). Acquiring all set bits in strictly ascending order 0..63 guarantees:
 *     - Zero AB-BA lock-order deadlocks;
 *     - Mutual exclusion between 4 KiB aligned bulk writes and 512 B unaligned RMWs touching the
 *       same physical 4 KiB block.
 */
#ifndef DAGU_UFSDISK_BLOCK_PLAN_H
#define DAGU_UFSDISK_BLOCK_PLAN_H

#include "UfsDiskAbi.h"

namespace dagu_ufsdisk {

struct Partial4kPhase {
    BOOL   present;
    UINT64 relLba4k;      /* 4 KiB block index relative to disk0 start (0 .. disk0Blocks4k-1) */
    UINT64 bufByteOffset; /* Offset inside caller's I/O buffer */
    UINT32 inBlockOffset; /* Byte offset inside the 4 KiB block: 0..3584, multiple of 512 */
    UINT32 byteLength;    /* Bytes in this partial block: 512..3584, multiple of 512 */
};

struct Aligned4kPhase {
    UINT64 relLba4k;      /* Starting 4 KiB block index relative to disk0 start */
    UINT64 bufByteOffset; /* Offset inside caller's I/O buffer */
    UINT64 blocks4k;      /* Number of full 4096 B blocks (0 if none) */
};

struct BlockIoPlan {
    BOOL           valid;
    UINT64         totalBytes;
    UINT64         firstRelLba4k;
    UINT64         totalTouchedBlocks4k;
    UINT64         stripeMask; /* Bit b set <=> stripe b (0..63) must be locked for writes */
    Partial4kPhase head;
    Aligned4kPhase middle;
    Partial4kPhase tail;
};

inline UINT64 computeStripeMask(UINT64 firstRelLba4k, UINT64 blocks4k) {
    if (blocks4k == 0ULL) return 0ULL;
    if (blocks4k >= UFSDISK_STRIPE_COUNT) return ~0ULL;
    UINT64 mask = 0ULL;
    for (UINT64 i = 0ULL; i < blocks4k; ++i) {
        const unsigned bit = static_cast<unsigned>((firstRelLba4k + i) & (UFSDISK_STRIPE_COUNT - 1U));
        mask |= (1ULL << bit);
    }
    return mask;
}

inline BOOL planBlockIo(UINT64 sector512, UINT64 count512, UINT64 diskCapacitySectors512,
                        BlockIoPlan *out) {
    if (!out) return FALSE;
    *out = BlockIoPlan{};
    if (count512 == 0ULL) {
        out->valid = TRUE;
        return TRUE;
    }
    if (sector512 >= diskCapacitySectors512 || count512 > (diskCapacitySectors512 - sector512)) {
        return FALSE;
    }
    /* Guard against byte-count overflow (47 GiB << 2^64, but verify defensively) */
    if (count512 > (~0ULL / UFSDISK_LOGICAL_SECTOR_BYTES)) {
        return FALSE;
    }

    const UINT64 endSector512 = sector512 + count512; /* exclusive */
    const UINT64 firstLba4k   = sector512 / UFSDISK_SECTORS_PER_PHYS_BLOCK;
    const UINT64 lastLba4k    = (endSector512 - 1ULL) / UFSDISK_SECTORS_PER_PHYS_BLOCK;
    const UINT64 touched4k    = lastLba4k - firstLba4k + 1ULL;

    out->valid                = TRUE;
    out->totalBytes           = count512 * UFSDISK_LOGICAL_SECTOR_BYTES;
    out->firstRelLba4k        = firstLba4k;
    out->totalTouchedBlocks4k = touched4k;
    out->stripeMask           = computeStripeMask(firstLba4k, touched4k);

    UINT64 curSector = sector512;
    UINT64 remSector = count512;
    UINT64 bufOff    = 0ULL;

    /* Phase 1: Head partial 4 KiB block (if start is unaligned OR entire request < 8 sectors) */
    const UINT32 headSecOff = static_cast<UINT32>(curSector % UFSDISK_SECTORS_PER_PHYS_BLOCK);
    if (headSecOff != 0U || remSector < UFSDISK_SECTORS_PER_PHYS_BLOCK) {
        const UINT32 availInBlock = static_cast<UINT32>(UFSDISK_SECTORS_PER_PHYS_BLOCK - headSecOff);
        const UINT32 takeSectors  = remSector < availInBlock ? static_cast<UINT32>(remSector) : availInBlock;
        out->head.present         = TRUE;
        out->head.relLba4k        = curSector / UFSDISK_SECTORS_PER_PHYS_BLOCK;
        out->head.bufByteOffset   = bufOff;
        out->head.inBlockOffset   = headSecOff * 512U;
        out->head.byteLength      = takeSectors * 512U;

        curSector += takeSectors;
        remSector -= takeSectors;
        bufOff    += out->head.byteLength;
    }

    /* Phase 2: Middle aligned 4 KiB bulk (curSector is guaranteed divisible by 8 if remSector > 0) */
    const UINT64 fullBlocks4k = remSector / UFSDISK_SECTORS_PER_PHYS_BLOCK;
    if (fullBlocks4k > 0ULL) {
        out->middle.relLba4k      = curSector / UFSDISK_SECTORS_PER_PHYS_BLOCK;
        out->middle.bufByteOffset = bufOff;
        out->middle.blocks4k      = fullBlocks4k;

        const UINT64 takeSectors = fullBlocks4k * UFSDISK_SECTORS_PER_PHYS_BLOCK;
        curSector += takeSectors;
        remSector -= takeSectors;
        bufOff    += fullBlocks4k * UFSDISK_PHYS_BLOCK_BYTES;
    }

    /* Phase 3: Tail partial 4 KiB block (1..7 trailing sectors at offset 0 of a distinct LBA) */
    if (remSector > 0ULL) {
        out->tail.present       = TRUE;
        out->tail.relLba4k      = curSector / UFSDISK_SECTORS_PER_PHYS_BLOCK;
        out->tail.bufByteOffset = bufOff;
        out->tail.inBlockOffset = 0U;
        out->tail.byteLength    = static_cast<UINT32>(remSector * 512ULL);
    }

    return TRUE;
}

} /* namespace dagu_ufsdisk */

#endif /* DAGU_UFSDISK_BLOCK_PLAN_H */

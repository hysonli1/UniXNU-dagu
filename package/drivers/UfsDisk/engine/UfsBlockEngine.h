/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* package/UfsDisk/engine/UfsBlockEngine.h
 *
 * Layer C block engine: turns a 512 B logical sector request into the three-phase 4 KiB physical plan
 * produced by planBlockIo() (head partial RMW / aligned 4 KiB bulk / tail partial RMW), and executes
 * it against a UfsPhysBackendOps under a 64-slot ascending stripe lock.
 *
 * Why the stripe mask covers head + middle + tail at once:
 *   A single mutex (not "one lock per phase") is what makes an aligned 4 KiB direct write and a
 *   512 B unaligned RMW of the same physical block mutually exclusive. If the head RMW of request A
 *   and the bulk write of request B overlapped, B could land between A's read and write-back and the
 *   final block would contain a stale head -- i.e. a torn 4 KiB block invisible to any sector CRC.
 *   Computing the mask from EVERY touched 4 KiB LBA and taking the bits in ascending order removes
 *   that class of tearing entirely while keeping disjoint requests fully parallel (64 stripes).
 *
 * Statistics (BlockEngineStats) are updated with relaxed atomic adds so 16 concurrent threads never
 * race, and getStats() reports a consistent-enough snapshot for the device telemetry path:
 *   aligned4kReadOps/aligned4kWriteOps  += number of full 4096 B blocks transferred aligned;
 *   rmwReadOps/rmwWriteOps              += 1 per partial-block read / read-modify-write.
 * An APFS request that is 4 KiB aligned and 4 KiB-multiple therefore leaves rmwWriteOps untouched
 * (asserted by tests/test_engine_concurrency.cpp on the LBA-40 aligned path).
 */
#ifndef DAGU_UFSDISK_BLOCK_ENGINE_H
#define DAGU_UFSDISK_BLOCK_ENGINE_H

#include "UfsDiskAbi.h"
#include "UfsBlockPlan.h"
#include "UfsEngineContract.h"
#include "UfsStripeLock.h"
#include "UfsDmaPool.h"

namespace dagu_ufsdisk {

/* 128 KiB DMA buffer / 4 KiB block */
inline constexpr UINT32 kDmaBlocksPerChunk = UFSDISK_DMA_BUF_BYTES / UFSDISK_PHYS_BLOCK_BYTES;

class UfsBlockEngine {
public:
    constexpr UfsBlockEngine() = default;

    /* customBackend == nullptr selects the HAL default (LUN 0 halRead4k/halWrite4k/halSyncCache).
     * Preallocates the 64 stripe locks + RMW pages and the 16 DMA buffers; no allocation afterwards. */
    BOOL init(UINT64 disk0FirstLba4k, UINT64 disk0Blocks4k, const UfsPhysBackendOps *customBackend);
    VOID shutdown();
    BOOL isInitialized() const { return initialized_; }

    INT32 read(UINT64 sector512, UINT64 count512, const UfsUserBufferOps &bufOps, UINT64 *bytesDoneOut);
    INT32 write(UINT64 sector512, UINT64 count512, BOOL fua, const UfsUserBufferOps &bufOps,
                UINT64 *bytesDoneOut);
    INT32 syncCache();
    VOID  getStats(BlockEngineStats *outStats) const;

    /* Exposed for the concurrency test's "no allocation in the hot path" assertions. */
    const UfsDmaPool &dmaPool() const { return dmaPool_; }
    UINT32 dmaBuffersFree() const { return dmaPool_.available(); }

private:
    /* The *Partial* helpers assume every stripe in the plan mask is already held by the caller. */
    INT32 writePartial(const Partial4kPhase &phase, BOOL fua, const UfsUserBufferOps &bufOps,
                       UINT64 *bytesDoneOut);
    INT32 readPartial(const Partial4kPhase &phase, const UfsUserBufferOps &bufOps,
                      UINT64 *bytesDoneOut);
    INT32 writeAligned(const Aligned4kPhase &phase, BOOL fua, const UfsUserBufferOps &bufOps,
                       UINT64 *bytesDoneOut);
    INT32 readAligned(const Aligned4kPhase &phase, const UfsUserBufferOps &bufOps,
                      UINT64 *bytesDoneOut);

    static VOID statAdd(UINT64 *slot, UINT64 delta) { __atomic_fetch_add(slot, delta, __ATOMIC_RELAXED); }
    static UINT64 statGet(const UINT64 *slot) { return __atomic_load_n(slot, __ATOMIC_RELAXED); }

    UfsStripeLock   stripeLock_;
    UfsDmaPool      dmaPool_;
    UfsPhysBackendOps backend_ = {};
    UINT64          firstLba4k_ = 0;
    UINT64          blocks4k_ = 0;
    UINT64          capacitySectors512_ = 0;
    BOOL            initialized_ = FALSE;
    BlockEngineStats stats_ = {};
};

/* Kernel-wide engine singleton (trivial constexpr construction => no __mod_init_func slot). */
UfsBlockEngine *blockEngineInstance();

} /* namespace dagu_ufsdisk */

#endif /* DAGU_UFSDISK_BLOCK_ENGINE_H */

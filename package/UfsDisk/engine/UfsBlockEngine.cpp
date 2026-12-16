/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* package/UfsDisk/engine/UfsBlockEngine.cpp */
#include "UfsBlockEngine.h"

#include <string.h>

namespace dagu_ufsdisk {

namespace {

/* ---- Default backend: the LUN 0 UFS HAL (Layer B). Not linked into the host test suite, where
 * every engine instance is driven by an injected simulated-disk backend instead. ---- */
#if !defined(UFSDISK_HOST_TEST)
INT32 halDefaultRead4k(VOID *ctx, UINT64 absLba4k, UINT32 blocks4k, VOID *dst)
{
    (VOID)ctx;
    return halRead4k(0U, absLba4k, blocks4k, dst);
}

INT32 halDefaultWrite4k(VOID *ctx, UINT64 absLba4k, UINT32 blocks4k, const VOID *src, BOOL fua)
{
    (VOID)ctx;
    return halWrite4k(0U, absLba4k, blocks4k, src, fua);
}

INT32 halDefaultSync(VOID *ctx)
{
    (VOID)ctx;
    return halSyncCache();
}
#endif

} /* namespace */

/* ------------------------------------------------------------------------------------------------
 * Lifecycle
 * ---------------------------------------------------------------------------------------------- */

BOOL UfsBlockEngine::init(UINT64 disk0FirstLba4k, UINT64 disk0Blocks4k,
                          const UfsPhysBackendOps *customBackend)
{
    if (initialized_) {
        return TRUE;
    }
    if (disk0Blocks4k == 0ULL || disk0Blocks4k > (UFSDISK_UNIXNU_TOTAL_BLOCKS_4K * 8ULL)) {
        return FALSE;
    }

    if (customBackend != nullptr) {
        if (customBackend->read4k == nullptr || customBackend->write4k == nullptr ||
            customBackend->syncCache == nullptr) {
            return FALSE;
        }
        backend_ = *customBackend;
    } else {
#if defined(UFSDISK_HOST_TEST)
        /* The host suite never links the HAL; require an explicit simulated backend there. */
        return FALSE;
#else
        backend_.ctx = nullptr;
        backend_.read4k = &halDefaultRead4k;
        backend_.write4k = &halDefaultWrite4k;
        backend_.syncCache = &halDefaultSync;
#endif
    }

    if (!stripeLock_.init()) {
        return FALSE;
    }
    if (!dmaPool_.init()) {
        stripeLock_.destroy();
        return FALSE;
    }

    firstLba4k_ = disk0FirstLba4k;
    blocks4k_ = disk0Blocks4k;
    capacitySectors512_ = disk0Blocks4k * UFSDISK_SECTORS_PER_PHYS_BLOCK;
    stats_ = BlockEngineStats{};
    initialized_ = TRUE;
    return TRUE;
}

VOID UfsBlockEngine::shutdown()
{
    if (!initialized_) {
        return;
    }
    initialized_ = FALSE;
    dmaPool_.destroy();
    stripeLock_.destroy();
    backend_ = UfsPhysBackendOps{};
    firstLba4k_ = 0ULL;
    blocks4k_ = 0ULL;
    capacitySectors512_ = 0ULL;
}

/* ------------------------------------------------------------------------------------------------
 * Partial 4 KiB block phases (head / tail): read-modify-write through the stripe's own bounce page.
 * Caller already holds every stripe bit of the plan mask, so no concurrent bulk write can slip
 * between the read and the write-back of the same physical block.
 * ---------------------------------------------------------------------------------------------- */

INT32 UfsBlockEngine::writePartial(const Partial4kPhase &phase, BOOL fua,
                                   const UfsUserBufferOps &bufOps, UINT64 *bytesDoneOut)
{
    if (!phase.present || phase.byteLength == 0U) {
        return kUfsStatusOk;
    }
    if (phase.relLba4k >= blocks4k_) {
        return kUfsStatusBadArgument;
    }
    if (phase.byteLength > UFSDISK_PHYS_BLOCK_BYTES ||
        static_cast<UINT64>(phase.inBlockOffset) + phase.byteLength > UFSDISK_PHYS_BLOCK_BYTES) {
        return kUfsStatusBadArgument;
    }
    UINT8 *page = stripeLock_.stripeBuf(static_cast<unsigned>(phase.relLba4k & (UFSDISK_STRIPE_COUNT - 1U)));
    if (page == nullptr) {
        return kUfsStatusNotReady;
    }
    const UINT64 absLba4k = firstLba4k_ + phase.relLba4k;

    INT32 rc = backend_.read4k(backend_.ctx, absLba4k, 1U, page);
    if (rc != kUfsStatusOk) {
        statAdd(&stats_.ioErrors, 1ULL);
        return kUfsStatusIoError;
    }
    statAdd(&stats_.rmwReadOps, 1ULL);

    if (bufOps.copyFromUser(bufOps.ctx, phase.bufByteOffset, page + phase.inBlockOffset,
                            phase.byteLength) != phase.byteLength) {
        return kUfsStatusError;
    }

    rc = backend_.write4k(backend_.ctx, absLba4k, 1U, page, fua);
    if (rc != kUfsStatusOk) {
        statAdd(&stats_.ioErrors, 1ULL);
        return kUfsStatusIoError;
    }
    statAdd(&stats_.rmwWriteOps, 1ULL);
    statAdd(&stats_.writeBytes, phase.byteLength);
    if (bytesDoneOut != nullptr) {
        *bytesDoneOut = *bytesDoneOut + phase.byteLength;
    }
    return kUfsStatusOk;
}

INT32 UfsBlockEngine::readPartial(const Partial4kPhase &phase, const UfsUserBufferOps &bufOps,
                                  UINT64 *bytesDoneOut)
{
    if (!phase.present || phase.byteLength == 0U) {
        return kUfsStatusOk;
    }
    if (phase.relLba4k >= blocks4k_) {
        return kUfsStatusBadArgument;
    }
    if (phase.byteLength > UFSDISK_PHYS_BLOCK_BYTES ||
        static_cast<UINT64>(phase.inBlockOffset) + phase.byteLength > UFSDISK_PHYS_BLOCK_BYTES) {
        return kUfsStatusBadArgument;
    }
    UINT8 *page = stripeLock_.stripeBuf(static_cast<unsigned>(phase.relLba4k & (UFSDISK_STRIPE_COUNT - 1U)));
    if (page == nullptr) {
        return kUfsStatusNotReady;
    }

    const INT32 rc = backend_.read4k(backend_.ctx, firstLba4k_ + phase.relLba4k, 1U, page);
    if (rc != kUfsStatusOk) {
        statAdd(&stats_.ioErrors, 1ULL);
        return kUfsStatusIoError;
    }
    statAdd(&stats_.rmwReadOps, 1ULL);

    if (bufOps.copyToUser(bufOps.ctx, phase.bufByteOffset, page + phase.inBlockOffset,
                          phase.byteLength) != phase.byteLength) {
        return kUfsStatusError;
    }
    statAdd(&stats_.readBytes, phase.byteLength);
    if (bytesDoneOut != nullptr) {
        *bytesDoneOut = *bytesDoneOut + phase.byteLength;
    }
    return kUfsStatusOk;
}

/* ------------------------------------------------------------------------------------------------
 * Aligned 4 KiB bulk phases: 32 x 4 KiB (128 KiB) chunks bounced through the DMA pool.
 * ---------------------------------------------------------------------------------------------- */

INT32 UfsBlockEngine::writeAligned(const Aligned4kPhase &phase, BOOL fua,
                                   const UfsUserBufferOps &bufOps, UINT64 *bytesDoneOut)
{
    UINT64 blocksLeft = phase.blocks4k;
    if (blocksLeft == 0ULL) {
        return kUfsStatusOk;
    }
    UINT64 relLba4k = phase.relLba4k;
    UINT64 bufOff = phase.bufByteOffset;
    while (blocksLeft > 0ULL) {
        const UINT32 chunk = blocksLeft > kDmaBlocksPerChunk
                                 ? kDmaBlocksPerChunk
                                 : static_cast<UINT32>(blocksLeft);
        const UINT64 bytes = static_cast<UINT64>(chunk) * UFSDISK_PHYS_BLOCK_BYTES;
        UINT8 *dma = dmaPool_.acquire();
        if (dma == nullptr) {
            return kUfsStatusNotReady;
        }
        if (bufOps.copyFromUser(bufOps.ctx, bufOff, dma, bytes) != bytes) {
            (VOID)dmaPool_.release(dma);
            return kUfsStatusError;
        }
        const INT32 rc = backend_.write4k(backend_.ctx, firstLba4k_ + relLba4k, chunk, dma, fua);
        (VOID)dmaPool_.release(dma);
        if (rc != kUfsStatusOk) {
            statAdd(&stats_.ioErrors, 1ULL);
            return kUfsStatusIoError;
        }
        statAdd(&stats_.aligned4kWriteOps, static_cast<UINT64>(chunk));
        statAdd(&stats_.writeBytes, bytes);
        if (bytesDoneOut != nullptr) {
            *bytesDoneOut = *bytesDoneOut + bytes;
        }
        relLba4k += chunk;
        bufOff += bytes;
        blocksLeft -= chunk;
    }
    return kUfsStatusOk;
}

INT32 UfsBlockEngine::readAligned(const Aligned4kPhase &phase, const UfsUserBufferOps &bufOps,
                                  UINT64 *bytesDoneOut)
{
    UINT64 blocksLeft = phase.blocks4k;
    if (blocksLeft == 0ULL) {
        return kUfsStatusOk;
    }
    UINT64 relLba4k = phase.relLba4k;
    UINT64 bufOff = phase.bufByteOffset;
    while (blocksLeft > 0ULL) {
        const UINT32 chunk = blocksLeft > kDmaBlocksPerChunk
                                 ? kDmaBlocksPerChunk
                                 : static_cast<UINT32>(blocksLeft);
        const UINT64 bytes = static_cast<UINT64>(chunk) * UFSDISK_PHYS_BLOCK_BYTES;
        UINT8 *dma = dmaPool_.acquire();
        if (dma == nullptr) {
            return kUfsStatusNotReady;
        }
        const INT32 rc = backend_.read4k(backend_.ctx, firstLba4k_ + relLba4k, chunk, dma);
        if (rc != kUfsStatusOk) {
            (VOID)dmaPool_.release(dma);
            statAdd(&stats_.ioErrors, 1ULL);
            return kUfsStatusIoError;
        }
        if (bufOps.copyToUser(bufOps.ctx, bufOff, dma, bytes) != bytes) {
            (VOID)dmaPool_.release(dma);
            return kUfsStatusError;
        }
        (VOID)dmaPool_.release(dma);
        statAdd(&stats_.aligned4kReadOps, static_cast<UINT64>(chunk));
        statAdd(&stats_.readBytes, bytes);
        if (bytesDoneOut != nullptr) {
            *bytesDoneOut = *bytesDoneOut + bytes;
        }
        relLba4k += chunk;
        bufOff += bytes;
        blocksLeft -= chunk;
    }
    return kUfsStatusOk;
}

/* ------------------------------------------------------------------------------------------------
 * Public I/O entry points
 * ---------------------------------------------------------------------------------------------- */

INT32 UfsBlockEngine::write(UINT64 sector512, UINT64 count512, BOOL fua,
                            const UfsUserBufferOps &bufOps, UINT64 *bytesDoneOut)
{
    if (bytesDoneOut != nullptr) {
        *bytesDoneOut = 0ULL;
    }
    if (!initialized_) {
        return kUfsStatusNotReady;
    }
    if (bufOps.copyFromUser == nullptr) {
        return kUfsStatusBadArgument;
    }
    if (count512 == 0ULL) {
        return kUfsStatusOk;
    }

    /* Do NOT cap count512 at UFSDISK_MAX_XFER_BYTES (1 MiB): that constant is the single-UTRD
     * hardware PRDT ceiling, whereas APFS routinely coalesces multi-MiB cluster writes (up to
     * 33,816 sectors = 16.51 MiB observed on 21H461 first boot) and writeAligned() below streams
     * arbitrary lengths in 32 x 4 KiB (128 KiB) DMA pool chunks. planBlockIo() enforces the
     * disk0 capacity bound. */
    BlockIoPlan plan{};
    if (!planBlockIo(sector512, count512, capacitySectors512_, &plan) || !plan.valid) {
        return kUfsStatusBadArgument;
    }
    statAdd(&stats_.writeOps, 1ULL);

    /* One mask over head + middle + tail: an aligned bulk write of a block cannot interleave with a
     * 512 B RMW of the same block, on any thread, ever. */
    stripeLock_.lockMask(plan.stripeMask);

    INT32 rc = writePartial(plan.head, fua, bufOps, bytesDoneOut);
    if (rc == kUfsStatusOk) {
        rc = writeAligned(plan.middle, fua, bufOps, bytesDoneOut);
    }
    if (rc == kUfsStatusOk) {
        rc = writePartial(plan.tail, fua, bufOps, bytesDoneOut);
    }

    stripeLock_.unlockMask(plan.stripeMask);
    return rc;
}

INT32 UfsBlockEngine::read(UINT64 sector512, UINT64 count512, const UfsUserBufferOps &bufOps,
                           UINT64 *bytesDoneOut)
{
    if (bytesDoneOut != nullptr) {
        *bytesDoneOut = 0ULL;
    }
    if (!initialized_) {
        return kUfsStatusNotReady;
    }
    if (bufOps.copyToUser == nullptr) {
        return kUfsStatusBadArgument;
    }
    if (count512 == 0ULL) {
        return kUfsStatusOk;
    }

    BlockIoPlan plan{};
    if (!planBlockIo(sector512, count512, capacitySectors512_, &plan) || !plan.valid) {
        return kUfsStatusBadArgument;
    }
    statAdd(&stats_.readOps, 1ULL);

    /* Reads take the same mask: a reader of a block that another thread is half-way through an RMW
     * write-back would otherwise observe the pre-write head with the post-write tail. */
    stripeLock_.lockMask(plan.stripeMask);

    INT32 rc = readPartial(plan.head, bufOps, bytesDoneOut);
    if (rc == kUfsStatusOk) {
        rc = readAligned(plan.middle, bufOps, bytesDoneOut);
    }
    if (rc == kUfsStatusOk) {
        rc = readPartial(plan.tail, bufOps, bytesDoneOut);
    }

    stripeLock_.unlockMask(plan.stripeMask);
    return rc;
}

INT32 UfsBlockEngine::syncCache()
{
    if (!initialized_) {
        return kUfsStatusNotReady;
    }
    const INT32 rc = backend_.syncCache(backend_.ctx);
    statAdd(&stats_.syncOps, 1ULL);
    if (rc != kUfsStatusOk) {
        statAdd(&stats_.ioErrors, 1ULL);
        return kUfsStatusIoError;
    }
    return kUfsStatusOk;
}

VOID UfsBlockEngine::getStats(BlockEngineStats *outStats) const
{
    if (outStats == nullptr) {
        return;
    }
    outStats->readOps = statGet(&stats_.readOps);
    outStats->writeOps = statGet(&stats_.writeOps);
    outStats->aligned4kReadOps = statGet(&stats_.aligned4kReadOps);
    outStats->aligned4kWriteOps = statGet(&stats_.aligned4kWriteOps);
    outStats->rmwReadOps = statGet(&stats_.rmwReadOps);
    outStats->rmwWriteOps = statGet(&stats_.rmwWriteOps);
    outStats->syncOps = statGet(&stats_.syncOps);
    outStats->ioErrors = statGet(&stats_.ioErrors);
    outStats->readBytes = statGet(&stats_.readBytes);
    outStats->writeBytes = statGet(&stats_.writeBytes);
}

/* ------------------------------------------------------------------------------------------------
 * Contract entry points (include/UfsEngineContract.h)
 * ---------------------------------------------------------------------------------------------- */

UfsBlockEngine *blockEngineInstance()
{
    /* Trivial constexpr construction: this lands in __DATA/__BSS at link time, adding exactly zero
     * __mod_init_func slots to libUfsDisk.a. */
    static UfsBlockEngine gEngine;
    return &gEngine;
}

BOOL engineInit(UINT64 disk0FirstLba4k, UINT64 disk0Blocks4k, const UfsPhysBackendOps *customBackend)
{
    return blockEngineInstance()->init(disk0FirstLba4k, disk0Blocks4k, customBackend);
}

VOID engineShutdown(VOID)
{
    blockEngineInstance()->shutdown();
}

BOOL engineIsInitialized(VOID)
{
    return blockEngineInstance()->isInitialized();
}

INT32 engineReadSectors512(UINT64 sector512, UINT64 count512, const UfsUserBufferOps &bufOps,
                           UINT64 *bytesDoneOut)
{
    return blockEngineInstance()->read(sector512, count512, bufOps, bytesDoneOut);
}

INT32 engineWriteSectors512(UINT64 sector512, UINT64 count512, BOOL fua,
                            const UfsUserBufferOps &bufOps, UINT64 *bytesDoneOut)
{
    return blockEngineInstance()->write(sector512, count512, fua, bufOps, bytesDoneOut);
}

INT32 engineSyncCache(VOID)
{
    return blockEngineInstance()->syncCache();
}

VOID engineGetStats(BlockEngineStats *outStats)
{
    blockEngineInstance()->getStats(outStats);
}

} /* namespace dagu_ufsdisk */

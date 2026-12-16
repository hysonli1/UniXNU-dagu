/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* package/UfsDisk/engine/UfsStripeLock.h
 *
 * 64-slot stripe lock (bit b <-> physical 4 KiB LBA b & 63) plus 64 independent 4 KiB page-aligned
 * RMW bounce buffers, one per stripe.
 *
 * LOCK ORDER LAW (module-wide, enforced by tests/test_engine_concurrency.cpp):
 *   Level 1  UfsStripeLock::lockMask(mask)  -- always acquires bits in strictly ASCENDING order
 *                                             0 -> 63, so no A-B/B-A cycle can exist;
 *   Level 2  UfsDmaPool::acquire()          -- only while already holding Level 1;
 *   Level 3  UFS HAL command slot           -- inside halRead4k/halWrite4k, released before return.
 * Never acquire a stripe out of order, never take Level 1 while holding Level 2, and never call
 * back into a caller completion while holding any stripe.
 *
 * Zero IOKit headers under UFSDISK_HOST_TEST (pthread_mutex_t + posix_memalign), real XNU
 * primitives otherwise (IOLock + IOBufferMemoryDescriptor). The class has a trivial constexpr
 * constructor so a namespace-scope instance lands in __DATA/__BSS with no __mod_init_func slot.
 */
#ifndef DAGU_UFSDISK_STRIPE_LOCK_H
#define DAGU_UFSDISK_STRIPE_LOCK_H

#include "UfsDiskAbi.h"

#if defined(UFSDISK_HOST_TEST)
#include <pthread.h>
#else
#include <IOKit/IOLib.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#endif

namespace dagu_ufsdisk {

class UfsStripeLock {
public:
    static constexpr unsigned kStripeCount = UFSDISK_STRIPE_COUNT;
    static constexpr UINT32   kBufferBytes = UFSDISK_PHYS_BLOCK_BYTES;

    constexpr UfsStripeLock() = default;

    /* Allocates the 64 locks and the 64 page-aligned 4 KiB RMW buffers. FALSE on first failure
     * (everything already allocated is released again, so init() is idempotent-safe). */
    BOOL init();
    VOID destroy();
    BOOL isReady() const { return ready_; }

    VOID lock(unsigned bit);
    VOID unlock(unsigned bit);

    /* Acquire every set bit of `mask` in ascending bit order; release them all (reverse traversal
     * is not required for correctness, but unlockMask walks descending to mirror the nesting). */
    VOID lockMask(UINT64 mask);
    VOID unlockMask(UINT64 mask);

    /* 4096 B page-aligned scratch page owned by stripe `stripeIdx` (nullptr when not ready). */
    UINT8 *stripeBuf(unsigned stripeIdx) const;

private:
    UINT8 *bufs_[UFSDISK_STRIPE_COUNT] = {};
#if defined(UFSDISK_HOST_TEST)
    pthread_mutex_t locks_[UFSDISK_STRIPE_COUNT] = {};
    BOOL lockInited_[UFSDISK_STRIPE_COUNT] = {};
#else
    IOLock *locks_[UFSDISK_STRIPE_COUNT] = {};
    IOBufferMemoryDescriptor *bufDescs_[UFSDISK_STRIPE_COUNT] = {};
#endif
    BOOL ready_ = FALSE;
};

} /* namespace dagu_ufsdisk */

#endif /* DAGU_UFSDISK_STRIPE_LOCK_H */

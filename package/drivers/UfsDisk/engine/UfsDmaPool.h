/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* package/UfsDisk/engine/UfsDmaPool.h
 *
 * Fixed 16 x 128 KiB (32 x 4 KiB) 4 KiB-page-aligned DMA bounce buffer pool for the aligned-4k bulk
 * phase of the block engine. The pool is fully preallocated at engineInit() time, so the I/O hot
 * path performs ZERO dynamic allocation (no IOMalloc/IOFree, no malloc/free, no map/unmap).
 *
 * When all 16 buffers are in flight the calling thread blocks on the pool condition (Level 2 in the
 * module lock order, always held BELOW a stripe lock and ABOVE the HAL command slot) -- it never
 * spins and never drops the stripe locks it already owns, which is what keeps overlapping writers
 * from observing a half-applied RMW.
 *
 * Kernel: IOLock + IOLockSleep/IOLockWakeup + IOBufferMemoryDescriptor(kIOMemoryPhysicallyContiguous).
 * Host test: pthread_mutex_t + pthread_cond_t + posix_memalign(4096).
 */
#ifndef DAGU_UFSDISK_DMA_POOL_H
#define DAGU_UFSDISK_DMA_POOL_H

#include "UfsDiskAbi.h"

#if defined(UFSDISK_HOST_TEST)
#include <pthread.h>
#else
#include <IOKit/IOLib.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#endif

namespace dagu_ufsdisk {

class UfsDmaPool {
public:
    static constexpr UINT32 kBufferCount = UFSDISK_DMA_POOL_BUFS;
    static constexpr UINT32 kBufferBytes = UFSDISK_DMA_BUF_BYTES;

    constexpr UfsDmaPool() = default;

    BOOL init();
    VOID destroy();
    BOOL isReady() const { return ready_; }

    /* Returns nullptr only when the pool was never initialised (a prepare-time bug); a healthy but
     * exhausted pool blocks the caller instead. */
    UINT8 *acquire();

    /* Non-blocking variant: nullptr when every buffer is in flight. Used by the host suite (and by
     * diagnostics) to prove the pool is bounded without ever parking a thread. */
    UINT8 *tryAcquire();

    /* Returns FALSE for a pointer the pool does not own or one that is already free (double
     * release), which turns a buffer accounting bug into a visible test failure. */
    BOOL release(UINT8 *buf);

    UINT32 available() const;
    UINT64 waitCount() const;

private:
    UINT8  *bufs_[UFSDISK_DMA_POOL_BUFS] = {};
    UINT32  freeStack_[UFSDISK_DMA_POOL_BUFS] = {};
    UINT32  freeCount_ = 0;
    BOOL    ready_ = FALSE;
#if defined(UFSDISK_HOST_TEST)
    pthread_mutex_t lock_ = {};
    pthread_cond_t  cond_ = {};
    BOOL            lockInited_ = FALSE;
    BOOL            condInited_ = FALSE;
    UINT64          waits_ = 0;
#else
    IOLock *lock_ = nullptr;
    UINT32  waiters_ = 0;
    UINT64  waits_ = 0;
    IOBufferMemoryDescriptor *descs_[UFSDISK_DMA_POOL_BUFS] = {};
#endif
};

} /* namespace dagu_ufsdisk */

#endif /* DAGU_UFSDISK_DMA_POOL_H */

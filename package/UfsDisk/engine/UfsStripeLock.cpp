/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* package/UfsDisk/engine/UfsStripeLock.cpp */
#include "UfsStripeLock.h"

#include <string.h>
#if defined(UFSDISK_HOST_TEST)
#include <stdlib.h> /* posix_memalign/free: host suite only */
#endif

namespace dagu_ufsdisk {

BOOL UfsStripeLock::init()
{
    if (ready_) {
        return TRUE;
    }

    for (unsigned i = 0; i < kStripeCount; ++i) {
#if defined(UFSDISK_HOST_TEST)
        if (pthread_mutex_init(&locks_[i], nullptr) != 0) {
            destroy();
            return FALSE;
        }
        lockInited_[i] = TRUE;
        VOID *page = nullptr;
        if (posix_memalign(&page, kBufferBytes, kBufferBytes) != 0 || page == nullptr) {
            destroy();
            return FALSE;
        }
        memset(page, 0, kBufferBytes);
        bufs_[i] = static_cast<UINT8 *>(page);
#else
        locks_[i] = IOLockAlloc();
        if (locks_[i] == nullptr) {
            destroy();
            return FALSE;
        }
        /* One physically contiguous 4 KiB page per stripe, permanently mapped into the kernel VA
         * space (kIOMemoryMapperNone) so the HAL can hand the address to the SCSI scatter/gather
         * list without a per-I/O map/unmap. */
        bufDescs_[i] = IOBufferMemoryDescriptor::inTaskWithOptions(
            kernel_task,
            kIODirectionInOut | kIOMemoryPhysicallyContiguous | kIOMemoryMapperNone,
            kBufferBytes,
            kBufferBytes);
        if (bufDescs_[i] == nullptr) {
            destroy();
            return FALSE;
        }
        bufs_[i] = static_cast<UINT8 *>(bufDescs_[i]->getBytesNoCopy());
        if (bufs_[i] == nullptr) {
            destroy();
            return FALSE;
        }
        memset(bufs_[i], 0, kBufferBytes);
#endif
    }

    ready_ = TRUE;
    return TRUE;
}

VOID UfsStripeLock::destroy()
{
    for (unsigned i = 0; i < kStripeCount; ++i) {
#if defined(UFSDISK_HOST_TEST)
        if (bufs_[i] != nullptr) {
            free(bufs_[i]);
            bufs_[i] = nullptr;
        }
        if (lockInited_[i]) {
            (VOID)pthread_mutex_destroy(&locks_[i]);
            lockInited_[i] = FALSE;
        }
#else
        bufs_[i] = nullptr;
        if (bufDescs_[i] != nullptr) {
            bufDescs_[i]->release();
            bufDescs_[i] = nullptr;
        }
        if (locks_[i] != nullptr) {
            IOLockFree(locks_[i]);
            locks_[i] = nullptr;
        }
#endif
    }
    ready_ = FALSE;
}

VOID UfsStripeLock::lock(unsigned bit)
{
    if (!ready_ || bit >= kStripeCount) {
        return;
    }
#if defined(UFSDISK_HOST_TEST)
    (VOID)pthread_mutex_lock(&locks_[bit]);
#else
    IOLockLock(locks_[bit]);
#endif
}

VOID UfsStripeLock::unlock(unsigned bit)
{
    if (!ready_ || bit >= kStripeCount) {
        return;
    }
#if defined(UFSDISK_HOST_TEST)
    (VOID)pthread_mutex_unlock(&locks_[bit]);
#else
    IOLockUnlock(locks_[bit]);
#endif
}

/* Strictly ascending 0 -> 63 acquisition: the only way any stripe mask is ever taken, which makes a
 * lock-order cycle structurally impossible even when two requests share a subset of stripes. */
VOID UfsStripeLock::lockMask(UINT64 mask)
{
    UINT64 m = mask;
    while (m != 0ULL) {
        const unsigned bit = static_cast<unsigned>(__builtin_ctzll(m));
        lock(bit);
        m &= (m - 1ULL);
    }
}

VOID UfsStripeLock::unlockMask(UINT64 mask)
{
    /* Mirror the nesting: highest bit first. */
    while (mask != 0ULL) {
        const unsigned bit = 63U - static_cast<unsigned>(__builtin_clzll(mask));
        unlock(bit);
        mask &= ~(1ULL << bit);
    }
}

UINT8 *UfsStripeLock::stripeBuf(unsigned stripeIdx) const
{
    if (stripeIdx >= kStripeCount) {
        return nullptr;
    }
    return bufs_[stripeIdx];
}

} /* namespace dagu_ufsdisk */

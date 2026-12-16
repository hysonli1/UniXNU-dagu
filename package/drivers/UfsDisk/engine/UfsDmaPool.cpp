/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* package/UfsDisk/engine/UfsDmaPool.cpp */
#include "UfsDmaPool.h"

#include <string.h>
#if defined(UFSDISK_HOST_TEST)
#include <stdlib.h> /* posix_memalign/free: host suite only */
#endif

namespace dagu_ufsdisk {

BOOL UfsDmaPool::init()
{
    if (ready_) {
        return TRUE;
    }

#if defined(UFSDISK_HOST_TEST)
    if (pthread_mutex_init(&lock_, nullptr) != 0) {
        return FALSE;
    }
    lockInited_ = TRUE;
    if (pthread_cond_init(&cond_, nullptr) != 0) {
        destroy();
        return FALSE;
    }
    condInited_ = TRUE;
    for (UINT32 i = 0; i < kBufferCount; ++i) {
        VOID *page = nullptr;
        if (posix_memalign(&page, UFSDISK_PHYS_BLOCK_BYTES, kBufferBytes) != 0 || page == nullptr) {
            destroy();
            return FALSE;
        }
        memset(page, 0, kBufferBytes);
        bufs_[i] = static_cast<UINT8 *>(page);
    }
#else
    lock_ = IOLockAlloc();
    if (lock_ == nullptr) {
        return FALSE;
    }
    for (UINT32 i = 0; i < kBufferCount; ++i) {
        /* One physically contiguous 128 KiB descriptor per pool slot: 32 x 4 KiB for the SCSI
         * scatter/gather list, permanently kernel-mapped (no per-I/O prepare/map/unmap). */
        descs_[i] = IOBufferMemoryDescriptor::inTaskWithOptions(
            kernel_task,
            kIODirectionInOut | kIOMemoryPhysicallyContiguous | kIOMemoryMapperNone,
            kBufferBytes,
            UFSDISK_PHYS_BLOCK_BYTES);
        if (descs_[i] == nullptr) {
            destroy();
            return FALSE;
        }
        bufs_[i] = static_cast<UINT8 *>(descs_[i]->getBytesNoCopy());
        if (bufs_[i] == nullptr) {
            destroy();
            return FALSE;
        }
        memset(bufs_[i], 0, kBufferBytes);
    }
#endif

    freeCount_ = 0;
    for (UINT32 i = kBufferCount; i > 0; --i) {
        freeStack_[freeCount_++] = i - 1U;
    }
    ready_ = TRUE;
    return TRUE;
}

VOID UfsDmaPool::destroy()
{
    ready_ = FALSE;
    freeCount_ = 0;
#if defined(UFSDISK_HOST_TEST)
    if (condInited_) {
        (VOID)pthread_cond_destroy(&cond_);
        condInited_ = FALSE;
    }
    if (lockInited_) {
        (VOID)pthread_mutex_destroy(&lock_);
        lockInited_ = FALSE;
    }
    for (UINT32 i = 0; i < kBufferCount; ++i) {
        if (bufs_[i] != nullptr) {
            free(bufs_[i]);
            bufs_[i] = nullptr;
        }
    }
#else
    for (UINT32 i = 0; i < kBufferCount; ++i) {
        bufs_[i] = nullptr;
        if (descs_[i] != nullptr) {
            descs_[i]->release();
            descs_[i] = nullptr;
        }
    }
    if (lock_ != nullptr) {
        IOLockFree(lock_);
        lock_ = nullptr;
    }
#endif
}

UINT8 *UfsDmaPool::tryAcquire()
{
    if (!ready_) {
        return nullptr;
    }
#if defined(UFSDISK_HOST_TEST)
    (VOID)pthread_mutex_lock(&lock_);
#else
    IOLockLock(lock_);
#endif
    if (freeCount_ == 0U) {
#if defined(UFSDISK_HOST_TEST)
        (VOID)pthread_mutex_unlock(&lock_);
#else
        IOLockUnlock(lock_);
#endif
        return nullptr;
    }
    const UINT32 idx = freeStack_[--freeCount_];
#if defined(UFSDISK_HOST_TEST)
    (VOID)pthread_mutex_unlock(&lock_);
#else
    IOLockUnlock(lock_);
#endif
    UINT8 *buf = bufs_[idx];
    if (buf != nullptr) {
        memset(buf, 0, kBufferBytes);
    }
    return buf;
}

UINT8 *UfsDmaPool::acquire()
{
    if (!ready_) {
        return nullptr;
    }
#if defined(UFSDISK_HOST_TEST)
    (VOID)pthread_mutex_lock(&lock_);
    if (freeCount_ == 0U) {
        waits_ = waits_ + 1ULL;
    }
    while (freeCount_ == 0U) {
        (VOID)pthread_cond_wait(&cond_, &lock_);
    }
    const UINT32 idx = freeStack_[--freeCount_];
    (VOID)pthread_mutex_unlock(&lock_);
#else
    IOLockLock(lock_);
    if (freeCount_ == 0U) {
        waits_ = waits_ + 1ULL;
    }
    while (freeCount_ == 0U) {
        waiters_ = waiters_ + 1U;
        (VOID)IOLockSleep(lock_, &waiters_, THREAD_INTERRUPTIBLE);
        waiters_ = waiters_ - 1U;
    }
    const UINT32 idx = freeStack_[--freeCount_];
    IOLockUnlock(lock_);
#endif
    UINT8 *buf = bufs_[idx];
    if (buf != nullptr) {
        memset(buf, 0, kBufferBytes);
    }
    return buf;
}

BOOL UfsDmaPool::release(UINT8 *buf)
{
    if (!ready_ || buf == nullptr) {
        return FALSE;
    }
    UINT32 idx = kBufferCount;
    for (UINT32 i = 0; i < kBufferCount; ++i) {
        if (bufs_[i] == buf) {
            idx = i;
            break;
        }
    }
    if (idx == kBufferCount) {
        return FALSE;
    }
#if defined(UFSDISK_HOST_TEST)
    (VOID)pthread_mutex_lock(&lock_);
    if (freeCount_ >= kBufferCount) {
        (VOID)pthread_mutex_unlock(&lock_);
        return FALSE;
    }
    for (UINT32 i = 0; i < freeCount_; ++i) {
        if (freeStack_[i] == idx) { /* double release */
            (VOID)pthread_mutex_unlock(&lock_);
            return FALSE;
        }
    }
    freeStack_[freeCount_++] = idx;
    (VOID)pthread_cond_signal(&cond_);
    (VOID)pthread_mutex_unlock(&lock_);
#else
    IOLockLock(lock_);
    if (freeCount_ >= kBufferCount) {
        IOLockUnlock(lock_);
        return FALSE;
    }
    for (UINT32 i = 0; i < freeCount_; ++i) {
        if (freeStack_[i] == idx) { /* double release */
            IOLockUnlock(lock_);
            return FALSE;
        }
    }
    freeStack_[freeCount_++] = idx;
    if (waiters_ > 0U) {
        IOLockWakeup(lock_, &waiters_, false);
    }
    IOLockUnlock(lock_);
#endif
    return TRUE;
}

UINT32 UfsDmaPool::available() const
{
    if (!ready_) {
        return 0U;
    }
#if defined(UFSDISK_HOST_TEST)
    (VOID)pthread_mutex_lock(const_cast<pthread_mutex_t *>(&lock_));
    const UINT32 n = freeCount_;
    (VOID)pthread_mutex_unlock(const_cast<pthread_mutex_t *>(&lock_));
    return n;
#else
    IOLockLock(lock_);
    const UINT32 n = freeCount_;
    IOLockUnlock(lock_);
    return n;
#endif
}

UINT64 UfsDmaPool::waitCount() const
{
    return __atomic_load_n(&waits_, __ATOMIC_RELAXED);
}

} /* namespace dagu_ufsdisk */

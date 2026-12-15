/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "A650SmmuPageTable.h"
#include "DebugUtil/DebugUtil.h"

#ifdef DAGU_GPU_KERNEL
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#else
#include <cstdlib>
#endif

namespace dagu_gpu {

namespace {

#ifdef DAGU_GPU_KERNEL
/* 槽位与页表操作的并发锁（仅内核构建；host 单线程测试不链接 IOKit）。 */
IOLock *LockOnce(void **slot)
{
    if (IOLock *made = static_cast<IOLock *>(__atomic_load_n(slot, __ATOMIC_ACQUIRE))) return made;
    IOLock *fresh = IOLockAlloc();
    if (!fresh) return nullptr;
    void *expected = nullptr;
    if (__atomic_compare_exchange_n(slot, &expected, fresh, false, __ATOMIC_ACQ_REL,
                                    __ATOMIC_ACQUIRE)) {
        return fresh;
    }
    IOLockFree(fresh);
    return static_cast<IOLock *>(expected);
}

VOID *MetaAlloc(VOID *, BYTES bytes) { return IOMalloc((vm_size_t)bytes); }
VOID MetaFree(VOID *, VOID *p, BYTES bytes) { IOFree(p, (vm_size_t)bytes); }
#else
VOID *MetaAlloc(VOID *, BYTES bytes) { return std::malloc(bytes); }
VOID MetaFree(VOID *, VOID *p, BYTES bytes) { (VOID)bytes; std::free(p); }
#endif

UINT64 *PoolAllocPage(VOID *ctx, UINT64 *out_pa)
{
    A650PtPool *const pool = static_cast<A650PtPool *>(ctx);
    if (!pool || !out_pa) return nullptr;
    PtTable t{};
    if (pool->AllocTable(&t) != Result::Ok) return nullptr;
    *out_pa = t.pa;
    return t.virt;
}

VOID PoolFreePage(VOID *ctx, UINT64 *va, UINT64 pa)
{
    A650PtPool *const pool = static_cast<A650PtPool *>(ctx);
    if (!pool || !pa) return;
    PtTable t{};
    t.virt = va;
    t.pa = pa;
    (VOID)pool->FreeTable(t);
}

} // namespace

Result A650SmmuPageTable::MapStatus(dagu_qcom::IoSmmuStatus status)
{
    switch (status) {
    case dagu_qcom::IoSmmuStatus::Ok:
        return Result::Ok;
    case dagu_qcom::IoSmmuStatus::OutOfMemory:
    case dagu_qcom::IoSmmuStatus::SlotFull:
        return Result::MemoryFailed;
    case dagu_qcom::IoSmmuStatus::Poisoned:
        return Result::SmmuFailed;
    case dagu_qcom::IoSmmuStatus::Argument:
    case dagu_qcom::IoSmmuStatus::NotAllocated:
    case dagu_qcom::IoSmmuStatus::SharedProtected:
    case dagu_qcom::IoSmmuStatus::PoolOverlap:
    case dagu_qcom::IoSmmuStatus::AddressRange:
    case dagu_qcom::IoSmmuStatus::BadAlignment:
    case dagu_qcom::IoSmmuStatus::OutputRange:
    case dagu_qcom::IoSmmuStatus::CycleDetected:
    case dagu_qcom::IoSmmuStatus::TableAlias:
    case dagu_qcom::IoSmmuStatus::InvalidDesc:
    case dagu_qcom::IoSmmuStatus::BudgetExceeded:
    case dagu_qcom::IoSmmuStatus::IoError:
        return Result::Argument;
    }
    return Result::Argument;
}

VOID A650SmmuPageTable::SetPool(A650PtPool *pool)
{
    if (pt_.IsAllocated()) {
        /* 已经分配过根表：换池会让 Free() 把表还给错的池。静默忽略并留痕。 */
        LOG_ERROR(TAG_GPU, GPU_SMMU, "pt SetPool ignored: root already allocated\n");
        return;
    }
    pool_ = pool;
}

Result A650SmmuPageTable::Alloc()
{
    if (pt_.IsAllocated()) return Result::Ok;
    if (!pool_) pool_ = &owned_pool_; /* 懒建自持池：兼容单独构造页表的历史用法 */

    dagu_qcom::IoSmmuPageOps ops{};
    ops.ctx = pool_;
    ops.allocPage = &PoolAllocPage;
    ops.freePage = &PoolFreePage;
    /* A650PtPool 整块映射为非缓存视图（kIOMapInhibitCache），不需要逐页 D-cache clean。 */
    ops.cleanDcache = nullptr;
    ops.barrier = nullptr;
    ops.allocMeta = &MetaAlloc;
    ops.freeMeta = &MetaFree;

    const dagu_qcom::IoSmmuStatus cr = pt_.Configure(ops, 39u, 48u, kL2Slots, kL3Slots);
    if (cr != dagu_qcom::IoSmmuStatus::Ok) return MapStatus(cr);
    return MapStatus(pt_.Alloc());
}

Result A650SmmuPageTable::Flush()
{
    /* 页表已经是非缓存视图（A650PtPool 整块 kIOMapInhibitCache 映射），
     * 描述符写完就在内存里，不再需要任何 cache 维护。保留这个接口给调用方
     * 表达“映射已变更”。 */
    return Result::Ok;
}

#ifndef DAGU_GPU_KERNEL
UINT64 A650SmmuPageTable::L2EntryForTest(UINT64 iova) const
{
    return pt_.ReadL2Entry(iova);
}
#endif

UINT32 A650SmmuPageTable::DrainRetiredL3()
{
    if (pt_.RetiredL3Pending() == 0u) return 0u;
#ifdef DAGU_GPU_KERNEL
    IOLock *const lock = LockOnce(&lock_);
    if (lock) IOLockLock(lock);
#endif
    const UINT32 n = pt_.DrainRetiredL3();
#ifdef DAGU_GPU_KERNEL
    if (lock) IOLockUnlock(lock);
#endif
    if (n > 0u) {
        LOG_DEBUG(TAG_GPU, GPU_SMMU, "pt reclaimed %u empty L3 table(s) after TLBI\n", n);
    }
    return n;
}

Result A650SmmuPageTable::Map(UINT64 iova, UINT64 pa, BYTES bytes, UINT64 leaf_bits,
                              BOOL *overwrote_valid)
{
    if (overwrote_valid) *overwrote_valid = false;
    if (!pt_.IsAllocated() || (iova & dagu_qcom::kPageMask) || (pa & dagu_qcom::kPageMask) ||
        !bytes) {
        LOG_ERROR(TAG_GPU, GPU_BO,
                  "page table Map refused: root=%p iova=0x%llx pa=0x%llx bytes=0x%llx mask=0x%llx\n",
                  (void *)pt_.Root(), (unsigned long long)iova, (unsigned long long)pa,
                  (unsigned long long)bytes, (unsigned long long)dagu_qcom::kPageMask);
        return Result::Argument;
    }
    const UINT64 aligned_bytes = AlignUp((UINT64)bytes, dagu_qcom::kPageBytes);
    if (aligned_bytes == 0ull) return Result::Argument;

#ifdef DAGU_GPU_KERNEL
    IOLock *const lock = LockOnce(&lock_);
    if (lock) IOLockLock(lock);
#endif
    const dagu_qcom::IoSmmuStatus st =
        pt_.Map(iova, pa, (BYTES)aligned_bytes, leaf_bits, overwrote_valid);
#ifdef DAGU_GPU_KERNEL
    if (lock) IOLockUnlock(lock);
#endif
    if (st != dagu_qcom::IoSmmuStatus::Ok) {
        LOG_ERROR(TAG_GPU, GPU_BO,
                  "pt Map failed (%s): iova=0x%llx pa=0x%llx bytes=0x%llx\n",
                  dagu_qcom::IoSmmuStatusName(st), (unsigned long long)iova,
                  (unsigned long long)pa, (unsigned long long)aligned_bytes);
    }
    return MapStatus(st);
}

Result A650SmmuPageTable::Unmap(UINT64 iova, BYTES bytes)
{
    if (!pt_.IsAllocated() || (iova & dagu_qcom::kPageMask) || !bytes) return Result::Argument;
    const UINT64 aligned_bytes = AlignUp((UINT64)bytes, dagu_qcom::kPageBytes);
    if (aligned_bytes == 0ull) return Result::Argument;

#ifdef DAGU_GPU_KERNEL
    IOLock *const lock = LockOnce(&lock_);
    if (lock) IOLockLock(lock);
#endif
    const dagu_qcom::IoSmmuStatus st = pt_.Unmap(iova, (BYTES)aligned_bytes);
#ifdef DAGU_GPU_KERNEL
    if (lock) IOLockUnlock(lock);
#endif
    if (st != dagu_qcom::IoSmmuStatus::Ok &&
        st != dagu_qcom::IoSmmuStatus::SharedProtected) {
        LOG_ERROR(TAG_GPU, GPU_SMMU,
                  "pt Unmap failed (%s): iova=0x%llx bytes=0x%llx\n",
                  dagu_qcom::IoSmmuStatusName(st), (unsigned long long)iova,
                  (unsigned long long)aligned_bytes);
    }
    return MapStatus(st);
}

Result A650SmmuPageTable::Describe(UINT64 iova, UINT64 *l1, UINT64 *l2, UINT64 *l3) const
{
    return MapStatus(pt_.Describe(iova, l1, l2, l3));
}

Result A650SmmuPageTable::EnsureL2(UINT32 l1_index, UINT64 *out_l1_desc)
{
    if (!pt_.IsAllocated() || l1_index >= dagu_qcom::kEntriesPerTable || !out_l1_desc) {
        return Result::Argument;
    }
#ifdef DAGU_GPU_KERNEL
    IOLock *const lock = LockOnce(&lock_);
    if (lock) IOLockLock(lock);
#endif
    const dagu_qcom::IoSmmuStatus st = pt_.EnsureL2(l1_index, out_l1_desc);
#ifdef DAGU_GPU_KERNEL
    if (lock) IOLockUnlock(lock);
#endif
    return MapStatus(st);
}

Result A650SmmuPageTable::BindSharedL1(UINT32 l1_index, UINT64 l1_desc)
{
    if (!pt_.IsAllocated() || l1_index >= dagu_qcom::kEntriesPerTable) return Result::Argument;
#ifdef DAGU_GPU_KERNEL
    IOLock *const lock = LockOnce(&lock_);
    if (lock) IOLockLock(lock);
#endif
    const dagu_qcom::IoSmmuStatus st = pt_.BindSharedL1(l1_index, l1_desc);
#ifdef DAGU_GPU_KERNEL
    if (lock) IOLockUnlock(lock);
#endif
    if (st != dagu_qcom::IoSmmuStatus::Ok) {
        LOG_ERROR(TAG_GPU, GPU_SMMU,
                  "pt BindSharedL1 refused (%s): L1[%u] desc=0x%llx\n",
                  dagu_qcom::IoSmmuStatusName(st), l1_index, (unsigned long long)l1_desc);
    }
    return MapStatus(st);
}

Result A650SmmuPageTable::DumpL3Range(UINT64 iova, UINT32 start_index, UINT32 count,
                                      UINT64 *out) const
{
    return MapStatus(pt_.DumpL3Range(iova, start_index, count, out));
}

dagu_qcom::IoSmmuStatus A650SmmuPageTable::Audit(dagu_qcom::IoSmmuAuditReport *out_report,
                                                 UINT32 max_table_reads) const
{
#ifdef DAGU_GPU_KERNEL
    IOLock *const lock = LockOnce(&lock_);
    if (lock) IOLockLock(lock);
#endif
    const dagu_qcom::IoSmmuStatus st = pt_.Audit(out_report, max_table_reads);
#ifdef DAGU_GPU_KERNEL
    if (lock) IOLockUnlock(lock);
#endif
    return st;
}

VOID A650SmmuPageTable::Free()
{
    pt_.Free();
#ifdef DAGU_GPU_KERNEL
    if (lock_) {
        IOLockFree(static_cast<IOLock *>(lock_));
        lock_ = nullptr;
    }
#endif
    /* 自持池一律 Destroy（没用过时只释放构造期申请的锁），外部池绝不动。 */
    owned_pool_.Destroy();
    pool_ = nullptr;
}

} // namespace dagu_gpu

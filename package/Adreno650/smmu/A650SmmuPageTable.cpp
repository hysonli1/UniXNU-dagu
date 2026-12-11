/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "A650SmmuPageTable.h"
#include "DebugUtil/DebugUtil.h"

#ifdef DAGU_GPU_KERNEL
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <arm/caches_internal.h>
#else
#include <cstdlib>
#include <cstring>
#endif

namespace dagu_gpu {

namespace {
constexpr UINT64 kPageMask = 0xfffull;

/* C2/F3：页表池的锁。**只在**内核构建里存在（host 单线程测试不需要，也不能
 * 链接 IOKit）。懒分配 + 原子发布，与 drivers/Adreno740/NativeAdrenoPool.cpp
 * 的 lockOnce 同一套做法：并发首次调用最多多建一把锁，然后丢掉多余的那把。 */
#ifdef DAGU_GPU_KERNEL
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
#endif
} // namespace
Result A650SmmuPageTable::AllocTable(Table *out)
{
    if (!out) return Result::Argument;
#ifdef DAGU_GPU_KERNEL
    if (!pool_va_) {
        IOPhysicalAddress phys = 0;
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
        void *raw = IOMallocContiguous(kPoolBytes, 0x4000, &phys);
#pragma clang diagnostic pop
        if (!raw) return Result::MemoryFailed;
        /* 池只做**一次**非缓存映射：SMMU 的 walk 是 Non-Cacheable，描述符必须
         * 写完即落内存。逐张表做 4KiB 物理区间映射时，清零会打到错误的页
         * （真机表现：L2 完好、L3 整页被清成 0）。 */
        IODeviceMemory *mem = IODeviceMemory::withRange((IOPhysicalAddress)phys, (IOByteCount)kPoolBytes);
        if (!mem) { IOFreeContiguous(raw, (vm_size_t)kPoolBytes); return Result::MemoryFailed; }
        IOMemoryMap *map = mem->map(kIOMapAnywhere | kIOMapInhibitCache);
        mem->release();
        if (!map) { IOFreeContiguous(raw, (vm_size_t)kPoolBytes); return Result::MemoryFailed; }
        pool_raw_ = raw;
        pool_map_ = map;
        pool_va_ = reinterpret_cast<UINT8 *>(map->getVirtualAddress());
        pool_pa_ = (UINT64)phys;

        /* **关键**：`IOMallocContiguous` 在分配时会用可缓存 physmap 别名清零，
         * 这些"脏零行"留在 cache 里。我们随后用 kIOMapInhibitCache 别名写同一
         * 物理页，一旦那些脏行被驱逐，就会把 0 写回内存——表现为"整页变 0"、
         * "SQE 校验在某个偏移漂移失败"。所以分配后立刻按物理地址做一次
         * clean+invalidate，把脏行清干净，之后只走非缓存别名。 */
        flush_dcache64((addr64_t)phys, (unsigned)kPoolBytes, 1);
        LOG_DEBUG(TAG_GPU, GPU_SMMU, "page table pool: pa=0x%llx bytes=0x%llx tables=%u\n",
                  (unsigned long long)pool_pa_, (unsigned long long)kPoolBytes, kPoolTables);
    }
    if (pool_used_ >= kPoolTables) return Result::MemoryFailed;
    const UINT32 off = pool_used_++ * 0x1000;
    out->virt = reinterpret_cast<UINT64 *>(pool_va_ + off);
    out->pa = pool_pa_ + off;
    for (UINT32 i = 0; i < 512; i++) out->virt[i] = 0;
#else
    void *virt = nullptr;
    if (posix_memalign(&virt, 0x1000, 0x1000) != 0) return Result::MemoryFailed;
    std::memset(virt, 0, 0x1000);
    out->virt = static_cast<UINT64 *>(virt);
    out->pa = (UINT64)(uintptr_t)virt;   /* host: PA is irrelevant */
#endif
    return Result::Ok;
}

Result A650SmmuPageTable::Alloc()
{
    if (root_.virt) return Result::Ok;
    /* C2/F3 两段式纪律：AllocTable(&root_) 在首次调用时一次性分配整块连续页表池
     * （kPoolBytes = kPoolTables * 4 KiB + 非缓存映射 + flush），并切出槽 0 给 root_。
     * 后续 GetL2/GetL3 持锁调 AllocTable 时 pool_va_ 已非空，只剩纯指针算术与清零，
     * 绝不会在锁内调 IOMallocContiguous / IODeviceMemory::map。
     * （fl40 教训：此前误在 Alloc() 里手写循环自增 pool_used_ 到 kPoolTables 且未调
     * AllocTable 建 pool_va_，导致内核路径首次 Map 即返回 MemoryFailed。） */
    return AllocTable(&root_);
}
namespace {

} // namespace

Result A650SmmuPageTable::Flush()
{
    /* 页表已经是非缓存视图（AllocTable），描述符写完就在内存里，
     * 不再需要任何 cache 维护。保留这个接口给调用方表达"映射已变更"。 */
    return Result::Ok;
}

Result A650SmmuPageTable::Describe(UINT64 iova, UINT64 *l1, UINT64 *l2, UINT64 *l3) const
{
    if (!l1 || !l2 || !l3) return Result::Argument;
    *l1 = *l2 = *l3 = 0;
    if (!root_.virt) return Result::Argument;
    const UINT32 i1 = (UINT32)((iova >> 30) & 0x1ff);
    *l1 = root_.virt[i1];
    if ((*l1 & 3ull) != 3ull) return Result::Ok;          /* 不是表描述符 */
    for (UINT32 i = 0; i < l2_count_; i++) {
        if (l2_key_[i] != i1) continue;
        const UINT32 i2 = (UINT32)((iova >> 21) & 0x1ff);
        *l2 = l2_[i].virt[i2];
        if ((*l2 & 3ull) != 3ull) return Result::Ok;
        const UINT32 key = (UINT32)(iova >> 21);
        for (UINT32 k = 0; k < l3_count_; k++) {
            if (l3_key_[k] != key) continue;
            *l3 = l3_[k].virt[(UINT32)((iova >> 12) & 0x1ff)];
            return Result::Ok;
        }
        return Result::Ok;
    }
    return Result::Ok;
}

Result A650SmmuPageTable::DumpL3Range(UINT64 iova, UINT64 start_index, UINT32 count, UINT64 *out) const
{
    if (!out || !count) return Result::Argument;
    for (UINT32 i = 0; i < count; i++) out[i] = 0;
    if (!root_.virt) return Result::Argument;
    const UINT32 i1 = (UINT32)((iova >> 30) & 0x1ff);
    const UINT64 l1 = root_.virt[i1];
    if ((l1 & 3ull) != 3ull) return Result::Ok;
    for (UINT32 i = 0; i < l2_count_; i++) {
        if (l2_key_[i] != i1) continue;
        const UINT64 l2 = l2_[i].virt[(UINT32)((iova >> 21) & 0x1ff)];
        if ((l2 & 3ull) != 3ull) return Result::Ok;
        const UINT32 key = (UINT32)(iova >> 21);
        for (UINT32 k = 0; k < l3_count_; k++) {
            if (l3_key_[k] != key) continue;
            for (UINT32 j = 0; j < count && (start_index + j) < 512; j++)
                out[j] = l3_[k].virt[start_index + j];
            return Result::Ok;
        }
        return Result::Ok;
    }
    return Result::Ok;
}

A650SmmuPageTable::Table *A650SmmuPageTable::GetL2(UINT32 key)
{
    for (UINT32 i = 0; i < l2_count_; i++) if (l2_key_[i] == key) return &l2_[i];
    if (l2_count_ >= 8) return nullptr;
    if (AllocTable(&l2_[l2_count_]) != Result::Ok) return nullptr;
    l2_key_[l2_count_] = key;
    root_.virt[key] = TableDesc(l2_[l2_count_].pa);
    return &l2_[l2_count_++];
}

A650SmmuPageTable::Table *A650SmmuPageTable::GetL3(UINT32 key)
{
    for (UINT32 i = 0; i < l3_count_; i++) if (l3_key_[i] == key) return &l3_[i];
    if (l3_count_ >= kL3Slots) {
        /* 槽位耗尽是最可能的失败原因：每个 2 MiB 块占一张 L3 表，13 个插件槽的
         * 2048 MiB 插件窗（0x80000000..0x1_00000000）= 1024 张，池上限 kL3Slots=1056。
         * 这里打**实际**口径（l3_used / kL3Slots）加前 8 个样例 key，别再写死容量数字
         * （旧版注释/日志停留在 "16 槽位"，与常量脱节，真机上会误导判断）。 */
        LOG_ERROR(TAG_GPU, GPU_BO,
                  "GetL3 slots exhausted: want key=0x%x l3_used=%u/%u keys=[%x %x %x %x %x %x %x %x]\n",
                  key, l3_count_, kL3Slots,
                  l3_count_ > 0 ? l3_key_[0] : 0, l3_count_ > 1 ? l3_key_[1] : 0,
                  l3_count_ > 2 ? l3_key_[2] : 0, l3_count_ > 3 ? l3_key_[3] : 0,
                  l3_count_ > 4 ? l3_key_[4] : 0, l3_count_ > 5 ? l3_key_[5] : 0,
                  l3_count_ > 6 ? l3_key_[6] : 0, l3_count_ > 7 ? l3_key_[7] : 0);
        return nullptr;
    }
    /* Allocate/insert the parent L2 first: if that fails, nothing has been
     * allocated for this L3 yet (allocating L3 first and then bailing out on
     * the L2 failure would leak the 4 KiB table and let it be overwritten). */
    Table *l2 = GetL2((key >> 9) & 0x1ff);
    if (!l2) return nullptr;
    if (AllocTable(&l3_[l3_count_]) != Result::Ok) {
        LOG_ERROR(TAG_GPU, GPU_BO, "GetL3 alloc failed: key=0x%x l3_count=%u (table memory)\n",
                  key, l3_count_);
        return nullptr;
    }
    l3_key_[l3_count_] = key;
    l2->virt[key & 0x1ff] = TableDesc(l3_[l3_count_].pa);
    return &l3_[l3_count_++];
}

Result A650SmmuPageTable::Map(UINT64 iova, UINT64 pa, BYTES bytes, UINT64 leaf_bits)
{
    if (!root_.virt || (iova & kPageMask) || (pa & kPageMask) || !bytes) {
        LOG_ERROR(TAG_GPU, GPU_BO, "page table Map refused: root=%p iova=0x%llx pa=0x%llx bytes=0x%llx "
                  "mask=0x%llx\n", (void *)root_.virt, (unsigned long long)iova,
                  (unsigned long long)pa, (unsigned long long)bytes,
                  (unsigned long long)kPageMask);
        return Result::Argument;
    }
    /* 纯内存操作（表已在 Alloc() 里一次分配好）：持锁写即可，不需要在锁内分配。 */
#ifdef DAGU_GPU_KERNEL
    IOLock *const lock = LockOnce(&lock_);
    if (lock) IOLockLock(lock);
#endif
    const UINT64 pages = (bytes + kPageMask) >> 12;
    Result result = Result::Ok;
    for (UINT64 n = 0; n < pages; n++) {
        const UINT64 va = iova + (n << 12);
        Table *l3 = GetL3((UINT32)(va >> 21));
        if (!l3) { result = Result::MemoryFailed; break; }
        l3->virt[(va >> 12) & 0x1ff] = (pa + (n << 12)) | leaf_bits;
    }
#ifdef DAGU_GPU_KERNEL
    if (lock) IOLockUnlock(lock);
#endif
    return result;
}

Result A650SmmuPageTable::Unmap(UINT64 iova, BYTES bytes)
{
    if (!root_.virt || (iova & kPageMask) || !bytes) return Result::Argument;
    const UINT64 pages = (bytes + kPageMask) >> 12;
#ifdef DAGU_GPU_KERNEL
    IOLock *const lock = LockOnce(&lock_);
    if (lock) IOLockLock(lock);
#endif
    for (UINT64 n = 0; n < pages; n++) {
        const UINT64 va = iova + (n << 12);
        /* 只清已存在的 L3 叶子，绝不在这里分配表（Unmap 造表会把失败路径变成泄漏）。 */
        const UINT32 key = (UINT32)(va >> 21);
        for (UINT32 i = 0; i < l3_count_; i++) {
            if (l3_key_[i] == key) {
                l3_[i].virt[(va >> 12) & 0x1ff] = 0;
                break;
            }
        }
    }
#ifdef DAGU_GPU_KERNEL
    if (lock) IOLockUnlock(lock);
#endif
    return Result::Ok;
}

VOID A650SmmuPageTable::Free()
{
    /* 表都来自池，一起释放；不再逐张释放，避免"表被提前回收再被别人清零"。
     * 先释放锁：Free 之后本对象不应再有并发使用者（调用方保证与 Map 互斥），
     * 保留一把悬空的 IOLock 只会让下一次误用变 UAF。 */
#ifdef DAGU_GPU_KERNEL
    if (pool_map_) { reinterpret_cast<IOMemoryMap *>(pool_map_)->release(); pool_map_ = nullptr; }
    if (pool_raw_) { IOFreeContiguous(pool_raw_, (vm_size_t)kPoolBytes); pool_raw_ = nullptr; }
    if (lock_) { IOLockFree(static_cast<IOLock *>(lock_)); lock_ = nullptr; }
#else
    /* host：Alloc() 把整池都建好了，没用到的槽位也各自是一块独立 posix_memalign，
     * 必须全部还回来（包括没有 GetL2/GetL3 认领过的那几张），否则每次 pt.Free()
     * 都泄漏 (kPoolTables - 1 - l2_count_ - l3_count_) * 4 KiB。 */
    for (UINT32 i = 0; i < l2_count_; i++) if (l2_[i].virt) std::free(l2_[i].virt);
    for (UINT32 i = 0; i < l3_count_; i++) if (l3_[i].virt) std::free(l3_[i].virt);
    if (root_.virt) std::free(root_.virt);
#endif
    pool_va_ = nullptr;
    pool_pa_ = 0;
    pool_used_ = 0;
    root_ = Table{};
    for (UINT32 i = 0; i < kL2Slots; i++) { l2_[i] = Table{}; }
    for (UINT32 i = 0; i < kL3Slots; i++) { l3_[i] = Table{}; }
    l2_count_ = 0;
    l3_count_ = 0;
}

} // namespace dagu_gpu

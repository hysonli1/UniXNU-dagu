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
#include <string.h>

namespace dagu_gpu {

namespace {
constexpr UINT64 kPageMask = 0xfffull;

#ifdef DAGU_GPU_KERNEL
/* 槽位数组的锁。**只在**内核构建里存在（host 单线程测试不需要，也不能链接
 * IOKit）。懒分配 + 原子发布，与 drivers/Adreno740/NativeAdrenoPool.cpp 的
 * lockOnce 同一套做法：并发首次调用最多多建一把锁，然后丢掉多余的那把。 */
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

void *SlotsAlloc(BYTES bytes) { return IOMalloc((vm_size_t)bytes); }
void SlotsFree(void *p, BYTES bytes) { IOFree(p, (vm_size_t)bytes); }
#else
void *SlotsAlloc(BYTES bytes) { return std::malloc(bytes); }
void SlotsFree(void *p, BYTES bytes) { (void)bytes; std::free(p); }
#endif
} // namespace

VOID A650SmmuPageTable::SetPool(A650PtPool *pool)
{
    if (root_.virt) {
        /* 已经分配过根表：换池会让 Free() 把表还给错的池。静默忽略并留痕。 */
        LOG_ERROR(TAG_GPU, GPU_SMMU, "pt SetPool ignored: root already allocated\n");
        return;
    }
    pool_ = pool;
}

Result A650SmmuPageTable::AllocTable(PtTable *out)
{
    if (!out) return Result::Argument;
    if (!pool_) pool_ = &owned_pool_;   /* 懒建自持池：兼容单独构造页表的历史用法 */
    return pool_->AllocTable(out);
}

Result A650SmmuPageTable::GrowSlots(Slot **slots, UINT32 *cap, UINT32 used, UINT32 limit)
{
    if (!slots || !cap) return Result::Argument;
    UINT32 ncap = (*cap) ? (*cap) * 2u : kSlotStart;
    if (ncap > limit) ncap = limit;
    if (ncap <= *cap) return Result::MemoryFailed;
    Slot *grown = static_cast<Slot *>(SlotsAlloc((BYTES)(sizeof(Slot) * ncap)));
    if (!grown) {
        LOG_ERROR(TAG_GPU, GPU_SMMU, "pt slot array grow failed (%u -> %u)\n", *cap, ncap);
        return Result::MemoryFailed;
    }
    if (*slots) {
        memcpy(grown, *slots, (BYTES)(sizeof(Slot) * used));
        SlotsFree(*slots, (BYTES)(sizeof(Slot) * (*cap)));
    }
    /* 新槽位清零（PtTable 的默认值就是空表）。 */
    memset(grown + used, 0, (BYTES)(sizeof(Slot) * (ncap - used)));
    *slots = grown;
    *cap = ncap;
    return Result::Ok;
}

Result A650SmmuPageTable::Alloc()
{
    if (root_.virt) return Result::Ok;
    return AllocTable(&root_);
}

Result A650SmmuPageTable::Flush()
{
    /* 页表已经是非缓存视图（A650PtPool 整块 kIOMapInhibitCache 映射），
     * 描述符写完就在内存里，不再需要任何 cache 维护。保留这个接口给调用方
     * 表达“映射已变更”。 */
    return Result::Ok;
}

A650SmmuPageTable::Slot *A650SmmuPageTable::GetL2(UINT32 key)
{
    for (UINT32 i = 0; i < l2_count_; i++) {
        if (l2_[i].key == key) return &l2_[i];
    }
    if (l2_count_ >= kL2Slots) return nullptr;
    if (l2_count_ == l2_cap_ && GrowSlots(&l2_, &l2_cap_, l2_count_, kL2Slots) != Result::Ok) {
        return nullptr;
    }
    Slot &slot = l2_[l2_count_];
    if (AllocTable(&slot.table) != Result::Ok) return nullptr;
    slot.key = key;
    root_.virt[key] = TableDesc(slot.table.pa);
    return &l2_[l2_count_++];
}

A650SmmuPageTable::Slot *A650SmmuPageTable::FindL3(UINT32 key) const
{
    for (UINT32 i = 0; i < l3_count_; i++) {
        if (l3_[i].key == key) return &l3_[i];
    }
    return nullptr;
}

A650SmmuPageTable::Slot *A650SmmuPageTable::GetL3(UINT32 key)
{
    if (Slot *existing = FindL3(key)) return existing;
    if (l3_count_ >= kL3Slots) {
        /* 槽位耗尽是最可能的失败原因：每个 2 MiB 块占一张 L3 表，13 个插件槽的
         * 2048 MiB 插件窗（0x80000000..0x1_00000000）= 1024 张，池上限 kL3Slots=1056。
         * 这里打**实际**口径（l3_used / kL3Slots）加前 8 个样例 key。 */
        LOG_ERROR(TAG_GPU, GPU_BO,
                  "GetL3 slots exhausted: want key=0x%x l3_used=%u/%u keys=[%x %x %x %x %x %x %x %x]\n",
                  key, l3_count_, kL3Slots,
                  l3_count_ > 0 ? l3_[0].key : 0, l3_count_ > 1 ? l3_[1].key : 0,
                  l3_count_ > 2 ? l3_[2].key : 0, l3_count_ > 3 ? l3_[3].key : 0,
                  l3_count_ > 4 ? l3_[4].key : 0, l3_count_ > 5 ? l3_[5].key : 0,
                  l3_count_ > 6 ? l3_[6].key : 0, l3_count_ > 7 ? l3_[7].key : 0);
        return nullptr;
    }
    /* 先建父 L2：父表建失败时还什么都没为这张 L3 分配，不会泄漏 4 KiB 表。 */
    Slot *l2 = GetL2((key >> 9) & 0x1ff);
    if (!l2) return nullptr;
    if (l3_count_ == l3_cap_ && GrowSlots(&l3_, &l3_cap_, l3_count_, kL3Slots) != Result::Ok) {
        return nullptr;
    }
    Slot &slot = l3_[l3_count_];
    if (AllocTable(&slot.table) != Result::Ok) {
        LOG_ERROR(TAG_GPU, GPU_BO, "GetL3 alloc failed: key=0x%x l3_count=%u (table memory)\n",
                  key, l3_count_);
        return nullptr;
    }
    slot.key = key;
    l2->table.virt[key & 0x1ff] = TableDesc(slot.table.pa);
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
#ifdef DAGU_GPU_KERNEL
    IOLock *const lock = LockOnce(&lock_);
    if (lock) IOLockLock(lock);
#endif
    const auto unlock = [&]() {
#ifdef DAGU_GPU_KERNEL
        if (lock) IOLockUnlock(lock);
#endif
    };

    /* ---- Pass 1：先把这段区间要用的 L3 表全部备好（每个 2 MiB 只查一次）。 ----
     * 半途失败时**一个叶子都没写**：旧实现是“边写叶子边建表”，池耗尽会留下前半截
     * 已落盘的 PTE，而调用方拿到 MemoryFailed 后不会 Unmap（它以为整段都没生效），
     * 于是那段 iova 之后会被后继映射当成“已占用”或者继续指向旧 PA。
     * 现在失败路径只有“已分配的表还在池里”，叶子必然全 0。 */
    const UINT32 first_key = (UINT32)(iova >> 21);
    const UINT32 last_key = (UINT32)((iova + bytes - 1u) >> 21);
    for (UINT32 key = first_key; key <= last_key; key++) {
        if (!GetL3(key)) {
            unlock();
            return Result::MemoryFailed;
        }
    }

    /* ---- Pass 2：按 2 MiB 段直接写该 L3 表的叶子描述符（不会再失败）。 ---- */
    UINT64 off = 0;
    while (off < (UINT64)bytes) {
        const UINT64 va = iova + off;
        const UINT32 key = (UINT32)(va >> 21);
        Slot *l3 = FindL3(key);
        if (!l3) {   /* Pass 1 之后不可能发生；保险起见仍然不留半截叶子。 */
            unlock();
            return Result::MemoryFailed;
        }
        const UINT64 block_end = ((UINT64)key + 1ull) << 21;
        UINT64 span = block_end - va;
        if (span > (UINT64)bytes - off) span = (UINT64)bytes - off;
        const UINT32 first_index = (UINT32)((va >> 12) & 0x1ff);
        const UINT32 pages = (UINT32)((span + kPageMask) >> 12);
        for (UINT32 n = 0; n < pages; n++) {
            l3->table.virt[first_index + n] = (pa + off + ((UINT64)n << 12)) | leaf_bits;
        }
        off += span;
    }
    unlock();
    return Result::Ok;
}

Result A650SmmuPageTable::Unmap(UINT64 iova, BYTES bytes)
{
    if (!root_.virt || (iova & kPageMask) || !bytes) return Result::Argument;
#ifdef DAGU_GPU_KERNEL
    IOLock *const lock = LockOnce(&lock_);
    if (lock) IOLockLock(lock);
#endif
    const UINT64 pages = (bytes + kPageMask) >> 12;
    for (UINT64 n = 0; n < pages; n++) {
        const UINT64 va = iova + (n << 12);
        /* 只清已存在的 L3 叶子，绝不在这里分配表（Unmap 造表会把失败路径变成泄漏）。 */
        if (Slot *l3 = FindL3((UINT32)(va >> 21))) {
            l3->table.virt[(va >> 12) & 0x1ff] = 0;
        }
    }
#ifdef DAGU_GPU_KERNEL
    if (lock) IOLockUnlock(lock);
#endif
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
        if (l2_[i].key != i1) continue;
        const UINT32 i2 = (UINT32)((iova >> 21) & 0x1ff);
        *l2 = l2_[i].table.virt[i2];
        if ((*l2 & 3ull) != 3ull) return Result::Ok;
        if (const Slot *slot = FindL3((UINT32)(iova >> 21))) {
            *l3 = slot->table.virt[(UINT32)((iova >> 12) & 0x1ff)];
        }
        return Result::Ok;
    }
    return Result::Ok;
}

Result A650SmmuPageTable::DumpL3Range(UINT64 iova, UINT32 start_index, UINT32 count, UINT64 *out) const
{
    if (!out || !count) return Result::Argument;
    for (UINT32 i = 0; i < count; i++) out[i] = 0;
    if (!root_.virt) return Result::Argument;
    const UINT32 i1 = (UINT32)((iova >> 30) & 0x1ff);
    const UINT64 l1 = root_.virt[i1];
    if ((l1 & 3ull) != 3ull) return Result::Ok;
    for (UINT32 i = 0; i < l2_count_; i++) {
        if (l2_[i].key != i1) continue;
        const UINT64 l2 = l2_[i].table.virt[(UINT32)((iova >> 21) & 0x1ff)];
        if ((l2 & 3ull) != 3ull) return Result::Ok;
        if (const Slot *slot = FindL3((UINT32)(iova >> 21))) {
            for (UINT32 j = 0; j < count && (start_index + j) < 512u; j++) {
                out[j] = slot->table.virt[start_index + j];
            }
            return Result::Ok;
        }
        return Result::Ok;
    }
    return Result::Ok;
}

VOID A650SmmuPageTable::Free()
{
    A650PtPool *const pool = pool_ ? pool_ : &owned_pool_;
    /* 逐张归还：先 L3、再 L2、最后根表（池按 PA 反查，顺序不影响正确性，但这样
     * 让“热 chunk”尽量留在 L2/根表所在的那一块）。 */
    for (UINT32 i = 0; i < l3_count_; i++) {
        if (l3_[i].table.pa) pool->FreeTable(l3_[i].table);
        l3_[i] = Slot{};
    }
    for (UINT32 i = 0; i < l2_count_; i++) {
        if (l2_[i].table.pa) pool->FreeTable(l2_[i].table);
        l2_[i] = Slot{};
    }
    if (root_.pa) pool->FreeTable(root_);
    if (l3_) { SlotsFree(l3_, (BYTES)(sizeof(Slot) * l3_cap_)); l3_ = nullptr; }
    if (l2_) { SlotsFree(l2_, (BYTES)(sizeof(Slot) * l2_cap_)); l2_ = nullptr; }
    l2_cap_ = l3_cap_ = 0;
    l2_count_ = l3_count_ = 0;
    root_ = PtTable{};
#ifdef DAGU_GPU_KERNEL
    if (lock_) { IOLockFree(static_cast<IOLock *>(lock_)); lock_ = nullptr; }
#endif
    /* 自持池一律 Destroy（没用过时只释放构造期申请的锁），外部池绝不动。 */
    owned_pool_.Destroy();
    pool_ = nullptr;
}

} // namespace dagu_gpu

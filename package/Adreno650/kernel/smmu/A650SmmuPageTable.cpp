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
    /* GAP-22 Phase 2 所有权红线：该 L1 槽位指向内核 VM 的 L2 表，本表**没有**它的
     * 所有权。若在这里建一张自己的 L2 覆盖 root_[key]，进程表就与内核子树分家：
     * 内核后续的映射进程看不见（CP 取指/回写全部翻译失败），DestroyVm 之后内核表
     * 也已经被换掉。唯一正确的行为是拒绝。 */
    if (HasSharedL1(key)) {
        LOG_ERROR(TAG_GPU, GPU_SMMU,
                  "pt GetL2 refused: L1[%u] is a shared kernel subtree (mask=0x%llx)\n",
                  key, (unsigned long long)shared_l1_mask_);
        return nullptr;
    }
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

/* v116：2 MiB Block 所需的“只查不建”L2 查找。与 GetL2 的区别是绝不分配表：
 * Block 判定与“解链”都必须在**不改变树**的前提下读父项。 */
A650SmmuPageTable::Slot *A650SmmuPageTable::FindL2(UINT32 key) const
{
    for (UINT32 i = 0; i < l2_count_; i++) {
        if (l2_[i].key == key) return &l2_[i];
    }
    return nullptr;
}

#ifndef DAGU_GPU_KERNEL
UINT64 A650SmmuPageTable::L2EntryForTest(UINT64 iova) const
{
    const UINT32 l1 = (UINT32)((iova >> 30) & 0x1ffull);
    const UINT32 l2 = (UINT32)((iova >> 21) & 0x1ffull);
    if (HasSharedL1(l1)) return 0ull;   /* 共享内核子树：本表没有它的所有权 */
    /* 槽位的 key 是**L1 索引**（见 GetL2/FindL2 的调用点），L2 项再按 iova 的 L2 索引取。 */
    const Slot *const s = FindL2(l1);
    if (!s || !s->table.virt) return 0ull;
    return s->table.virt[l2];
}
#endif

/* v116：页表写入对走表器的可见性栅栏。
 * 页表本身是非缓存视图（A650PtPool 整块 kIOMapInhibitCache），所以“写进去就在内存里”；
 * 但“父项清零/拆链”与随后调用方的 TLBI 之间仍然需要一个顺序点：DSB ISHST 保证之前的
 * 表写已经对系统的取指/走表路径可见，然后才让 TLBI 生效。host 构建没有走表器，用编译器
 * 屏障即可（也避免在 x86 上生成 dsb 指令）。 */
VOID A650SmmuPageTable::TableWriteBarrier()
{
#if defined(DAGU_GPU_KERNEL) && (defined(__aarch64__) || defined(__arm64__))
    __asm__ __volatile__("dsb ishst" ::: "memory");
#else
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
}

/* v116：把一条 2 MiB Block 描述符（L2 项 0b01）拆成一张 L3 表。
 *
 * 为什么必须“铺满 512 项”而不是只清目标项：Block 描述符本身不指向任何 L3，块内
 * 512 页的翻译信息全在 [47:21] + 属性位里。直接写 TableDesc 等于**丢掉**另外 511 页
 * 的映射（症状：CP 访问块内其它页立刻 translation fault），所以拆分要把块解码成
 * 512 条等价的 4 KiB 叶子，再替换父项。
 *
 * 失败（L3 槽位/表预算耗尽）时**父项保持原样**：宁可这次操作无效，也绝不把一张
 * 半拆的块留在树上。 */
A650SmmuPageTable::Slot *A650SmmuPageTable::SplitBlockLocked(UINT32 key)
{
    Slot *const l2 = GetL2((key >> 9) & 0x1ffu);
    if (!l2) return nullptr;
    const UINT64 l2e = l2->table.virt[key & 0x1ffu];
    if ((l2e & 3ull) != 1ull) return nullptr;    /* 不是 Block：调用方判断错了 */
    if (l3_count_ >= kL3Slots) {
        LOG_ERROR(TAG_GPU, GPU_BO,
                  "pt split refused: L3 slots exhausted (%u/%u) for key=0x%x\n",
                  l3_count_, kL3Slots, key);
        return nullptr;
    }
    if (l3_count_ == l3_cap_ &&
        GrowSlots(&l3_, &l3_cap_, l3_count_, kL3Slots) != Result::Ok) {
        return nullptr;
    }
    Slot &slot = l3_[l3_count_];
    if (AllocTable(&slot.table) != Result::Ok) {
        LOG_ERROR(TAG_GPU, GPU_BO, "pt split failed: no table for key=0x%x\n", key);
        return nullptr;
    }
    slot.key = key;
    slot.valid_count = 512u;                     /* 块内 512 页全部有效 */
    /* Block 与 4 KiB 叶子的属性位同构：[11:2] = nG/AF/SH/AP/AttrIndx 原样搬过来，
     * 只把类型位 [1:0] 从 0b01 换成 0b11。地址 [47:21] 来自块的输出地址。 */
    const UINT64 base = l2e & ~(kBlockBytes - 1ull);
    const UINT64 attrs = l2e & 0xffcull;
    for (UINT32 i = 0; i < 512u; i++) {
        slot.table.virt[i] = (base + ((UINT64)i << 12)) | attrs | 3ull;
    }
    const UINT32 slot_index = l3_count_++;
    RegisterL3(key, slot_index);
    /* 栅栏在前、换父项在后：硬件要么看到 Block（旧树），要么看到“叶子已铺好的 L3
     * 表描述符”（新树），不会看到一张还空着的 L3。 */
    TableWriteBarrier();
    l2->table.virt[key & 0x1ffu] = TableDesc(slot.table.pa);
    LOG_DEBUG(TAG_GPU, GPU_SMMU,
              "pt split 2MiB block key=0x%x -> L3 pa=0x%llx (attrs=0x%llx)\n",
              key, (unsigned long long)slot.table.pa, (unsigned long long)attrs);
    return &l3_[slot_index];
}

/* v116：空 L3 解链（**不还池**）。调用方必须在随后的 TLBI + TLBSYNC 之后才能调
 * DrainRetiredL3() —— 详见头文件里的三步纪律。 */
BOOL A650SmmuPageTable::ReclaimL3Locked(UINT32 key, Slot *slot)
{
    if (!slot || !reclaim_l3_) return false;
    /* 队列满：这一轮不回收。把 0 有效的空表留在树上完全安全（它只是占着一张表），
     * 下次 Unmap 再试。 */
    if (retired_count_ >= kRetiredMax) return false;
    const UINT32 l1 = (key >> 9) & 0x1ffu;
    /* 所有权红线：共享的 L1 槽位（进程表里的内核子树 L1[1]）的叶子归 kernel_vm_，
     * 这里既不能清它、更不能回收它的 L3。 */
    if (HasSharedL1(l1)) return false;
    Slot *const l2 = FindL2(l1);
    if (!l2) return false;
    if ((l2->table.virt[key & 0x1ffu] & 3ull) != 3ull) return false;
    if (slot < l3_ || slot >= l3_ + l3_count_) return false;
    /* ① 父 L2 项清零 + 栅栏：硬件从此走不到这张 L3，且在后续 TLBI 之前就可见。 */
    l2->table.virt[key & 0x1ffu] = 0ull;
    TableWriteBarrier();
    /* ② 从 O(1) 索引里摘掉：否则 FindL3 还会命中已经解链的表（会在别人的
     *    2 MiB 上写叶子）。 */
    if (l1 < kFastL1 && l3_lut_[l1]) l3_lut_[l1][key & 0x1ffu] = kLutEmpty;
    /* ③ 从 l3_[] 里摘掉：与末项交换（O(1)），并把被搬动的那一项重新登记进 LUT。 */
    const UINT32 index = (UINT32)(slot - l3_);
    PtTable retired = slot->table;
    slot->table = PtTable{};
    slot->valid_count = 0;
    const UINT32 last = l3_count_ - 1u;
    if (index != last) {
        l3_[index] = l3_[last];
        const UINT32 moved_l1 = (l3_[index].key >> 9) & 0x1ffu;
        if (moved_l1 < kFastL1 && l3_lut_[moved_l1]) {
            l3_lut_[moved_l1][l3_[index].key & 0x1ffu] = (UINT16)index;
        }
    }
    l3_[last] = Slot{};
    l3_count_ = last;
    /* ④ 压进待回收队列。**这里绝不 FreeTable**：硬件可能还缓存着这张表的走表结果。 */
    retired_l3_[retired_count_++] = retired;
    return true;
}

UINT32 A650SmmuPageTable::DrainRetiredLocked()
{
    if (!retired_count_) return 0u;
    A650PtPool *const pool = pool_ ? pool_ : &owned_pool_;
    UINT32 n = 0;
    for (UINT32 i = 0; i < retired_count_; i++) {
        if (retired_l3_[i].pa) {
            pool->FreeTable(retired_l3_[i]);
            ++n;
        }
        retired_l3_[i] = PtTable{};
    }
    retired_count_ = 0;
    return n;
}

UINT32 A650SmmuPageTable::DrainRetiredL3()
{
    if (!retired_count_) return 0u;
#ifdef DAGU_GPU_KERNEL
    IOLock *const lock = LockOnce(&lock_);
    if (lock) IOLockLock(lock);
#endif
    const UINT32 n = DrainRetiredLocked();
#ifdef DAGU_GPU_KERNEL
    if (lock) IOLockUnlock(lock);
#endif
    if (n) {
        __atomic_fetch_add(&l3_reclaimed_, (UINT64)n, __ATOMIC_RELAXED);
        LOG_DEBUG(TAG_GPU, GPU_SMMU,
                  "pt reclaimed %u empty L3 table(s) after TLBI\n", n);
    }
    return n;
}

A650SmmuPageTable::Slot *A650SmmuPageTable::FindL3(UINT32 key) const
{
    /* P0：L1 落在快速窗口（0..3 = 0..4 GiB，覆盖内核 L1[1] 与全部用户窗 L1[2..3]）
     * 时走 O(1) 直查：l3_lut_[l1][l2_index] 就是 l3_[] 的下标。
     * LUT 存在 ⟺ 该 L1 下所有 L3 槽位都已登记（RegisterL3 在首次建表时分配），
     * 所以命中即为最终答案；没建 LUT（分配失败）或超窗口则回退线性扫描。 */
    const UINT32 l1 = (key >> 9) & 0x1ffu;
    if (l1 < kFastL1) {
        const UINT16 *const lut = l3_lut_[l1];
        if (lut) {
            const UINT16 index = lut[key & 0x1ffu];
            if (index == kLutEmpty || (UINT32)index >= l3_count_) return nullptr;
            Slot *const slot = &l3_[index];
            /* 防御性复核：下标来自本表登记，理论上必然匹配；不匹配就当未找到，
             * 绝不把错误的那张 L3 表交给调用方（会写坏别人的 2 MiB）。 */
            return (slot->key == key) ? slot : nullptr;
        }
    }
    for (UINT32 i = 0; i < l3_count_; i++) {
        if (l3_[i].key == key) return &l3_[i];
    }
    return nullptr;
}

/* P0：把新建的 L3 槽位登记进 O(1) 表。1 KiB/张（512 × UINT16），按需分配。
 * 只对 l1 < kFastL1 建表：4 GiB 以上的地址（内核高窗/自检）继续走线性扫描，
 * 不值得为它们再花表预算。分配失败时**保持 lut == nullptr**，FindL3 于是永久回退
 * 线性扫描 —— 功能不受影响，只是那 4 GiB 内的映射慢一点。 */
VOID A650SmmuPageTable::RegisterL3(UINT32 key, UINT32 index)
{
    const UINT32 l1 = (key >> 9) & 0x1ffu;
    if (l1 >= kFastL1) return;
    if (index >= (UINT32)kLutEmpty) {
        /* 下标必须能存进 UINT16：kL3Slots = 1056 << 0xFFFF，不可达；万一改了常量
         * 也不静默截断（截断会让 FindL3 指到别的 L3 表上）。 */
        LOG_ERROR(TAG_GPU, GPU_SMMU,
                  "pt LUT registration skipped: l3 index %u does not fit UINT16 (kL3Slots too big)\n",
                  index);
        return;
    }
    UINT16 *lut = l3_lut_[l1];
    if (!lut) {
        lut = static_cast<UINT16 *>(SlotsAlloc((BYTES)(sizeof(UINT16) * 512u)));
        if (!lut) {
            LOG_ERROR(TAG_GPU, GPU_SMMU,
                      "pt LUT alloc failed: L1[%u] falls back to linear L3 scan\n", l1);
            return;
        }
        for (UINT32 i = 0; i < 512u; i++) lut[i] = kLutEmpty;
        l3_lut_[l1] = lut;
    }
    lut[key & 0x1ffu] = (UINT16)index;
}

A650SmmuPageTable::Slot *A650SmmuPageTable::GetL3(UINT32 key)
{
    if (Slot *existing = FindL3(key)) return existing;
    if (l3_count_ >= kL3Slots) {
        /* 槽位耗尽是最可能的失败原因：每个 2 MiB 块占一张 L3 表，单个进程 VM 的
         * 2048 MiB 用户窗（0x80000000..0x1_0000_0000）= 1024 张，上限 kL3Slots=1056。
         * （GAP-22 Phase 2 起每个进程 VM 有自己的 l3_[]，64 个连接不再挤同一份预算。）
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
    /* v116：父 L2 项已经是 2 MiB Block(0b01) 时**必须先拆**成 L3 再往下走 ——
     * 直接写 TableDesc 会把块内另外 511 页的映射整体抹掉（不是覆盖一页，而是丢
     * 2 MiB），而调用方以为自己只改了一个 4 KiB。拆分失败就整段失败（不留半拆）。 */
    if ((l2->table.virt[key & 0x1ff] & 3ull) == 1ull) {
        return SplitBlockLocked(key);
    }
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
    const UINT32 slot_index = l3_count_++;
    RegisterL3(key, slot_index);
    return &l3_[slot_index];
}

Result A650SmmuPageTable::Map(UINT64 iova, UINT64 pa, BYTES bytes, UINT64 leaf_bits,
                              BOOL *overwrote_valid)
{
    if (overwrote_valid) *overwrote_valid = false;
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
    /* 共享内核子树的区间是**只读**的：真机语义上那段的 PTE 归 kernel_vm_ 所有，
     * 进程表只共享它的 L2。Map 到这里必须在写任何叶子之前拒绝（否则会写坏内核
     * 页表 —— 多进程同时翻译错误的物理页）。 */
    {
        const UINT32 first_l1 = (UINT32)((iova >> 30) & 0x1ff);
        const UINT32 last_l1 = (UINT32)(((iova + bytes - 1u) >> 30) & 0x1ff);
        for (UINT32 k = first_l1; k <= last_l1; k++) {
            if (!HasSharedL1(k)) continue;
            unlock();
            LOG_ERROR(TAG_GPU, GPU_BO,
                      "pt Map refused: iova=0x%llx..0x%llx hits shared kernel L1[%u]\n",
                      (unsigned long long)iova,
                      (unsigned long long)(iova + bytes),
                      k);
            return Result::Argument;
        }
    }

    /* v116：2 MiB Block 的资格判据。**必须在 Pass 1/Pass 2 算出完全相同的结果**：
     *   ① large_pages_ 打开；② 这一段正好覆盖完整的 2 MiB 且 iova 2 MiB 对齐；
     *   ③ 输出 PA 也 2 MiB 对齐。④（在 Pass 1 里单独判）该 L2 项当前为空或已是 Block。
     * ④ 是硬条件：L2 项已经是 L2 Table(0b11) 时改走 L3（不破坏混合映射）。 */
    const auto blockEligible = [this](UINT64 va, UINT64 paddr, UINT64 span) {
        return large_pages_ && span == kBlockBytes && (va & kBlockMask) == 0ull &&
               (paddr & kBlockMask) == 0ull;
    };

    /* ---- Pass 1：先把这段区间要用的表全部备好（每个 2 MiB 只处理一次）。 ----
     * 半途失败时**一个叶子都没写**：旧实现是“边写叶子边建表”，池耗尽会留下前半截
     * 已落盘的 PTE，而调用方拿到 MemoryFailed 后不会 Unmap（它以为整段都没生效），
     * 于是那段 iova 之后会被后继映射当成“已占用”或者继续指向旧 PA。
     * 现在失败路径只有“已分配的表还在池里”，叶子必然全 0。
     *
     * Block 快路径也在这里**决策**：命中就不建 L3（省掉一张 4 KiB 表 + 512 次叶子写），
     * 真正的描述符写在 Pass 2。空白 L2 项 → 直接上 Block；已是 Block → 2 MiB 原地
     * 覆写并上报 overwrote_valid（调用方据此发 TLBI）；已是 L2 Table → 保底走 L3。 */
    {
        UINT64 off = 0;
        while (off < (UINT64)bytes) {
            const UINT64 va = iova + off;
            const UINT32 key = (UINT32)(va >> 21);
            const UINT64 block_end = ((UINT64)key + 1ull) << 21;
            UINT64 span = block_end - va;
            if (span > (UINT64)bytes - off) span = (UINT64)bytes - off;
            BOOL block = false;
            if (blockEligible(va, pa + off, span)) {
                Slot *const l2 = GetL2((key >> 9) & 0x1ffu);
                if (!l2) {
                    unlock();
                    return Result::MemoryFailed;
                }
                const UINT64 cur = l2->table.virt[key & 0x1ffu];
                if (cur == 0ull) {
                    block = true;    /* 空白 L2 项：直接上 Block，不建 L3 */
                } else if ((cur & 3ull) == 1ull) {
                    block = true;    /* 已是 Block：2 MiB 原地覆写 */
                    if (overwrote_valid) *overwrote_valid = true;
                }
                /* cur 是 L2 Table(0b11)：block=false，下面建 L3（混合映射保底）。 */
            }
            if (!block && !GetL3(key)) {
                unlock();
                return Result::MemoryFailed;
            }
            off += span;
        }
    }

    /* ---- Pass 2：按 2 MiB 段写描述符（不会再失败：表都已在 Pass 1 备好）。 ---- */
    UINT64 off = 0;
    while (off < (UINT64)bytes) {
        const UINT64 va = iova + off;
        const UINT32 key = (UINT32)(va >> 21);
        const UINT64 block_end = ((UINT64)key + 1ull) << 21;
        UINT64 span = block_end - va;
        if (span > (UINT64)bytes - off) span = (UINT64)bytes - off;
        const UINT64 paddr = pa + off;
        /* v116：2 MiB Block 描述符 = 输出地址[47:21] | 属性位[11:2] | 0b01。
         * 与 4 KiB 叶子逐位同构，只把类型位 [1:0] 从 0b11 换成 0b01 —— 下面的
         * (leaf_bits & ~3) | 1 就是这个变换，不引入任何新属性位。 */
        if (blockEligible(va, paddr, span)) {
            Slot *const l2 = FindL2((key >> 9) & 0x1ffu);
            if (l2 && (l2->table.virt[key & 0x1ffu] & 3ull) != 3ull) {
                l2->table.virt[key & 0x1ffu] = paddr | ((leaf_bits & ~3ull) | 1ull);
                __atomic_fetch_add(&large_maps_, 1ull, __ATOMIC_RELAXED);
                off += span;
                continue;
            }
            /* FindL2 意外失败或该项已变成本轮的 L2 Table → 退化成逐页写。 */
        }
        Slot *l3 = FindL3(key);
        if (!l3) {   /* Pass 1 之后不可能发生；保险起见仍然不留半截叶子。 */
            unlock();
            return Result::MemoryFailed;
        }
        const UINT32 first_index = (UINT32)((va >> 12) & 0x1ff);
        const UINT32 pages = (UINT32)((span + kPageMask) >> 12);
        for (UINT32 n = 0; n < pages; n++) {
            UINT64 &pte = l3->table.virt[first_index + n];
            /* P0：覆盖有效性上报 —— 调用方靠它决定要不要发 TLBI（ARM SMMUv2 不缓存
             * "无效"的走表结果，全新映射免 TLBI；覆盖有效叶子才可能命中旧条目）。 */
            if (overwrote_valid && (pte & 3ull) != 0ull) *overwrote_valid = true;
            /* v116：valid_count 只在 0 → 有效 的那一次 +1（覆写不重复计数），
             * 它是 Unmap 判定“空表可回收”的 O(1) 依据。 */
            if ((pte & 3ull) == 0ull && l3->valid_count < 512u) ++l3->valid_count;
            pte = (paddr + ((UINT64)n << 12)) | leaf_bits;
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
    /* 与 Map 同一条红线：共享内核子树的叶子归 kernel_vm_ 所有，这里清掉等于把
     * 内核侧映射从"所有进程"的地址空间里抹掉（CP 立刻翻译失败）。整段拒绝。 */
    {
        const UINT32 first_l1 = (UINT32)((iova >> 30) & 0x1ff);
        const UINT32 last_l1 = (UINT32)(((iova + bytes - 1u) >> 30) & 0x1ff);
        for (UINT32 k = first_l1; k <= last_l1; k++) {
            if (!HasSharedL1(k)) continue;
#ifdef DAGU_GPU_KERNEL
            if (lock) IOLockUnlock(lock);
#endif
            return Result::Argument;
        }
    }
    /* P0：按 2 MiB 段的外层循环 —— 每段只 FindL3 一次（O(1) 直查），内层直接清掉
     * 该段的 [first_index, first_index+pages)。旧实现逐 4 KiB 调 FindL3，
     * 撤销 2 GiB 用户窗 = 52.4 万次 × 最多 1056 项线性扫描 = 数亿次比较，
     * 而且每次都在 lock_ 里（整机所有映射被拖住）。
     *
     * v116：这一层还要处理 2 MiB Block（它没有 L3，写在父 L2 项里）：
     *   - 覆盖整块 2 MiB（sub_off == 0 && span == 2 MiB）→ 一次清零父 L2 项；
     *   - 只覆盖块内一部分 → 先把 Block 拆成 L3（保留其余 511 页），再按页清。
     * 两种情形都置 block_unmapped_，调用方据此把 TLBI 升级成一次 TLBIASID。 */
    UINT64 off = 0;
    while (off < (UINT64)bytes) {
        const UINT64 va = iova + off;
        const UINT32 key = (UINT32)(va >> 21);
        const UINT64 block_end = ((UINT64)key + 1ull) << 21;
        UINT64 span = block_end - va;
        if (span > (UINT64)bytes - off) span = (UINT64)bytes - off;
        if (Slot *const l2 = FindL2((key >> 9) & 0x1ffu)) {
            const UINT64 l2e = l2->table.virt[key & 0x1ffu];
            if ((l2e & 3ull) == 1ull) {
                /* 动过 Block：无论整块撤还是部分拆，TLB 里可能缓存着 2 MiB 粒度的
                 * 翻译，调用方必须走一次 TLBIASID（逐页 TLBIVAL 不足以保证干净）。 */
                (void)__atomic_exchange_n(&block_unmapped_, true, __ATOMIC_ACQ_REL);
                if (span == kBlockBytes && (va & kBlockMask) == 0ull) {
                    l2->table.virt[key & 0x1ffu] = 0ull;   /* 整块解除：一次写清 2 MiB */
                    TableWriteBarrier();
                    off += span;
                    continue;
                }
                /* 部分解除：拆成 L3（块内其余页原样保留），再走下面的按页清除。
                 * 拆分失败（表预算耗尽）时这次 Unmap 什么都不改 —— 绝不把半拆的
                 * 块留在树上。 */
                if (!SplitBlockLocked(key)) {
                    off += span;
                    continue;
                }
            }
        }
        /* 只清已存在的 L3 叶子，绝不在这里分配表（Unmap 造表会把失败路径变成泄漏）。 */
        Slot *const l3 = FindL3(key);
        if (l3) {
            const UINT32 first_index = (UINT32)((va >> 12) & 0x1ff);
            const UINT32 pages = (UINT32)((span + kPageMask) >> 12);
            for (UINT32 n = 0; n < pages; n++) {
                UINT64 &pte = l3->table.virt[first_index + n];
                if ((pte & 3ull) == 0ull) continue;      /* 本来就没有：不动计数 */
                pte = 0ull;
                if (l3->valid_count) --l3->valid_count;
            }
            /* v116：整张 L3 变空 → 解链（**不还池**，见头文件三步纪律）。 */
            if (l3->valid_count == 0u && reclaim_l3_) (void)ReclaimL3Locked(key, l3);
        }
        off += span;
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
        /* v116：L2 项是 2 MiB Block(0b01) 时它**本身就是叶子** —— 直接把该描述符
         * 交给调用方，绝不当成 L3 表指针去解引用（那会把别人的物理页读成页表）。 */
        if ((*l2 & 3ull) == 1ull) {
            *l3 = *l2;
            return Result::Ok;
        }
        if ((*l2 & 3ull) != 3ull) return Result::Ok;
        if (const Slot *slot = FindL3((UINT32)(iova >> 21))) {
            *l3 = slot->table.virt[(UINT32)((iova >> 12) & 0x1ff)];
        }
        return Result::Ok;
    }
    return Result::Ok;
}

/* ---- GAP-22 Phase 2：共享内核子树 ---------------------------------------- */
/* 已持锁版本：Map 的临界区里只能调它（非递归 IOLock）。 */
Result A650SmmuPageTable::EnsureL2Locked(UINT32 l1_index, UINT64 *out_l1_desc)
{
    if (!root_.virt || l1_index >= 512u || !out_l1_desc) return Result::Argument;
    if (Slot *existing = GetL2(l1_index)) {
        *out_l1_desc = TableDesc(existing->table.pa);
        return Result::Ok;
    }
    return Result::MemoryFailed;
}

Result A650SmmuPageTable::EnsureL2(UINT32 l1_index, UINT64 *out_l1_desc)
{
    if (!root_.virt || l1_index >= 512u || !out_l1_desc) return Result::Argument;
#ifdef DAGU_GPU_KERNEL
    IOLock *const lock = LockOnce(&lock_);
    if (lock) IOLockLock(lock);
#endif
    const Result r = EnsureL2Locked(l1_index, out_l1_desc);
#ifdef DAGU_GPU_KERNEL
    if (lock) IOLockUnlock(lock);
#endif
    return r;
}

/* 把 kernel_vm_ 的 L2 表描述符挂到本表 root_[l1_index] 上并记进 shared_l1_mask_。
 * 语义要求：l1_desc 必须是**表描述符**（低两位 = 0b11）且 4 KiB 对齐 —— 挂一个
 * 坏描述符会让硬件 walk 到该 L1 项时直接 abort，而且只有真机才看得见。 */
Result A650SmmuPageTable::BindSharedL1(UINT32 l1_index, UINT64 l1_desc)
{
    if (!root_.virt || l1_index >= 512u) return Result::Argument;
    /* 描述符低两位是类型（0b11 = 表描述符），基址才是 [47:12]：所以对齐检查必须把
     * 低两位排除掉，否则合法的 pa|3 永远被判成"未对齐"。 */
    if ((l1_desc & 3ull) != 3ull || ((l1_desc & kPageMask) & ~3ull) != 0ull) {
        LOG_ERROR(TAG_GPU, GPU_SMMU,
                  "pt BindSharedL1 refused: L1[%u] desc=0x%llx is not a 4K table descriptor\n",
                  l1_index, (unsigned long long)l1_desc);
        return Result::Argument;
    }
#ifdef DAGU_GPU_KERNEL
    IOLock *const lock = LockOnce(&lock_);
    if (lock) IOLockLock(lock);
#endif
    /* 本表若已在该 L1 下建过自己的 L2，先拒绝：说明调用顺序错了（先映射用户区间
     * 再绑共享子树）。此时覆盖 root_[l1_index] 会让那张私有 L2 变成孤儿 —— Free
     * 仍会归还它，但它的叶子已经被硬件按新的 L2 解释，属于页面级错乱。 */
    Result r = Result::Ok;
    for (UINT32 i = 0; i < l2_count_; i++) {
        if (l2_[i].key != l1_index) continue;
        LOG_ERROR(TAG_GPU, GPU_SMMU,
                  "pt BindSharedL1 refused: L1[%u] already owns a private L2 table\n", l1_index);
        r = Result::Argument;
        break;
    }
    if (r == Result::Ok) {
        root_.virt[l1_index] = l1_desc;
        shared_l1_mask_ |= (1ull << l1_index);
    }
#ifdef DAGU_GPU_KERNEL
    if (lock) IOLockUnlock(lock);
#endif
    return r;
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
        /* v116：2 MiB Block 没有 L3 —— 按块属性**合成**对应的 4 KiB 叶子回读，
         * 这样诊断输出与逐页映射时完全同构（DescribeVm 的 l3[] 打印不会变成全 0）。 */
        if ((l2 & 3ull) == 1ull) {
            const UINT64 base = l2 & ~(kBlockBytes - 1ull);
            const UINT64 attrs = (l2 & 0xffcull) | 3ull;
            for (UINT32 j = 0; j < count && (start_index + j) < 512u; j++) {
                out[j] = (base + ((UINT64)(start_index + j) << 12)) | attrs;
            }
            return Result::Ok;
        }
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
    /* v116：先把 retired 队列还掉。它们**已经解链**（不在 l3_[] 里），所以下面的
     * 循环不会碰到它们，不存在双释放；析构路径上走表器早已停用（A650Smmu::Stop()
     * 先于 Free），可以直接还池。 */
    (void)DrainRetiredLocked();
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
    /* P0：O(1) L3 索引随表一起归还（1 KiB/张，只会为真正用过的 L1 槽位存在）。 */
    for (UINT32 i = 0; i < kFastL1; i++) {
        if (!l3_lut_[i]) continue;
        SlotsFree(l3_lut_[i], (BYTES)(sizeof(UINT16) * 512u));
        l3_lut_[i] = nullptr;
    }
    l2_cap_ = l3_cap_ = 0;
    l2_count_ = l3_count_ = 0;
    root_ = PtTable{};
    /* 共享内核子树的 L2 **不在**本表 l2_[] 里，所以上面两个循环不会碰它；
     * 这里只需把"哪些槽位是共享的"这条记账清掉（新表一张都没绑）。 */
    shared_l1_mask_ = 0;
    /* v116：策略开关（large_pages_ / reclaim_l3_）保留 —— 表对象可能被重新 Init()
     * 复用；但一次性状态必须清干净，否则下次 Unmap 会误报“动过 Block”。 */
    block_unmapped_ = false;
#ifdef DAGU_GPU_KERNEL
    if (lock_) { IOLockFree(static_cast<IOLock *>(lock_)); lock_ = nullptr; }
#endif
    /* 自持池一律 Destroy（没用过时只释放构造期申请的锁），外部池绝不动。 */
    owned_pool_.Destroy();
    pool_ = nullptr;
}

} // namespace dagu_gpu

/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* ARM LPAE stage-1 page table (4K, 3 levels)，GAP-22 Phase 1 起改为按需分配。
 *
 * 表描述符存子表的**物理**地址；每个槽位同时保留 CPU 非缓存视图，遍历时无需
 * PA→VA 映射。表来自 A650PtPool（256 KiB chunk 按需申请），不再是启动时一次性
 * 4.16 MiB 单体连续池（原因见 A650PtPool.h）。
 *
 * 槽位数组是**动态倍增**的：空表的对象体积 < 128 字节，只有真正映射到的 L2/L3
 * 才占内存；上限仍是 kL2Slots / kL3Slots。
 *
 * GAP-22 Phase 2：共享内核子树。每进程 VM 只拥有用户窗（0x80000000..0x1_0000_0000，
 * L1[2..3]）的 L2/L3；内核固定映射全部在 **L1[1]**（0x40000000..0x7FFFFFFF：SQE
 * 0x61000000 / ring 0x62000000 / memptrs 0x63000000 / scratch 0x64000000 / 内核 BO 窗
 * 0x70000000..0x78000000）。所以进程表的 root_[1] 直接指向 kernel_vm_ 的 L2 表
 * （BindSharedL1），此后内核侧任何新映射对所有进程立即可见 —— 不需要为 64 个进程
 * 各复制一份内核子树。shared_l1_mask_ 是所有权红线：置位的 L1 槽位**只读**。
 */
#ifndef DAGU_GPU_A650_SMMU_PAGE_TABLE_H
#define DAGU_GPU_A650_SMMU_PAGE_TABLE_H
#include "A650PtPool.h"
#include "GpuTypes.h"

namespace dagu_gpu {

class A650SmmuPageTable {
public:
    A650SmmuPageTable() = default;
    ~A650SmmuPageTable() { Free(); }
    A650SmmuPageTable(const A650SmmuPageTable &) = delete;
    A650SmmuPageTable &operator=(const A650SmmuPageTable &) = delete;

    /* 共享页表池：必须在 Alloc() 之前调用（多个 VM 共用一块池时由所属者持有池）。
     * 未设置时使用自持的 owned_pool_，保证单独构造页表的历史用法零改动可用。 */
    VOID SetPool(A650PtPool *pool);

    Result Alloc();
    /* 建立 iova→pa 映射（页粒度）。
     * overwrote_valid（可选输出，默认 nullptr 保持旧调用逐字兼容）：**任一**被写的
     * 叶子在写之前就已经是有效描述符（(old & 3) != 0）时置 true。调用方用它决定
     * 是否需要 TLBI —— ARM SMMUv2 不缓存"无效"的走表结果，所以全新映射不必失效
     * TLB；只有覆盖了一个**有效**叶子才可能命中旧条目（见 A650Smmu::MapWithBits）。 */
    Result Map(UINT64 iova, UINT64 pa, BYTES bytes, UINT64 leaf_bits,
               BOOL *overwrote_valid = nullptr);
    /* 取消映射：把这些 iova 的 L3 叶子清零（调用方随后必须 Flush + TLBI，
     * 否则硬件仍用缓存的旧走表结果）。只清叶子，L3 表本身保留在池里。
     * 实现按 **2 MiB 段** 外层循环：每段只做一次 FindL3（O(1) 直查），内层一次
     * 清掉该段的 [first_index, first_index+pages) —— 精确撤销 4 GiB 的用户窗从
     * "2 Mi 次 × 线性扫描" 降到 "2048 次直查"。 */
    Result Unmap(UINT64 iova, BYTES bytes);

    /* ---- GAP-22 Phase 2：共享内核子树（L1[1]）----
     * EnsureL2：确保 root_[l1_index] 已指向一张有效 L2 表，并回传该 L1 描述符。
     * 内核 VM 用它把"已建好的内核子树"交给进程 VM（加锁保护）。
     * 只允许"建" —— 该槽位一旦被 BindSharedL1 置成共享，本表的 GetL2 会拒绝。 */
    Result EnsureL2(UINT32 l1_index, UINT64 *out_l1_desc);
    /* BindSharedL1：把**另一张表**的 L2 表描述符写进本表的 root_[l1_index]，并在
     * shared_l1_mask_ 中置位。此后：
     *   - GetL2(该索引) 一律拒绝（返回 nullptr，绝不覆写共享内核 L1 槽位）；
     *   - Unmap 落在该 L1 区间返回 Result::Argument；
     *   - Free() **只**归还本表自有的 l2_[]/l3_[]/root_ ——共享的内核 L2 不在本表
     *     l2_[] 里，所以绝不会被误释放。 */
    Result BindSharedL1(UINT32 l1_index, UINT64 l1_desc);
    BOOL HasSharedL1(UINT32 l1_index) const
    {
        return l1_index < 512u && (shared_l1_mask_ & (1ull << l1_index)) != 0ull;
    }

    /* ---- v116：2 MiB Block 大页 + 空 L3 页表回收 ------------------------------
     * 两个开关**默认都关闭**（= 与 v115 逐位一致，即回归基线）。打开方式：
     *   内核：boot-arg `dagu-gpu-large-pages=1` / `dagu-gpu-l3-reclaim=1`
     *         （A650Smmu 构造时把它下发到自己的每一张表）；
     *   单测/调试：直接调下面的 setter（A650Smmu::EnableLargePages / EnableL3Reclaim）。
     * 关闭时 Block 的 **Unmap/Describe/Dump 处理仍然生效**：别的写者（CP 环内切表、
     * 预置表）留下的 Block 项必须能被正确撤销与解读，否则一次 Unmap 会把 2 MiB 的
     * 块描述符当成 L3 表指针解引用（写坏别人的物理页）。
     *
     * 2 MiB Block = ARMv8 4 KiB 颗粒 Stage-1 的 L2 Block 描述符：bits[1:0]=0b01，
     * 属性位与 L3 的 4 KiB 叶子**完全同构**（[11:2] = nG/AF/SH/AP/AttrIndx，另加
     * UXN/PXN），输出地址 [47:21] 且 2 MiB 对齐。一条 Block 顶 512 条 4 KiB 叶子：
     * 省 512 次叶子写 + 一张 4 KiB L3 表，并把该 2 MiB 的 TLB 覆盖度提高 512 倍。 */
    VOID SetLargePages(BOOL on) { large_pages_ = on; }
    BOOL LargePages() const { return large_pages_; }
    /* 空 L3 回收（**只由 A650Smmu 对进程 VM 打开**：内核固定表与共享的 L1[1] 子树
     * 永不回收）。顺序是硬纪律（UAF 红线，严禁“先放池再 TLBI”）：
     *   ① Unmap 只做“解链”：父 L2 项清零 → dsb ishst → 从 l3_lut_/l3_[] 摘掉 →
     *      表压进 retired_l3_ 队列，**绝不在这里还池**；
     *   ② 调用方（A650Smmu::UnmapVm / MapExtentsVm 回滚）做完 TLBI + TLBSYNC；
     *   ③ 之后调用方调 DrainRetiredL3() 才 A650PtPool::FreeTable()。
     * 队列满（kRetiredMax）时这一轮**不回收**，把 0 有效的表留在树上等下次机会。 */
    VOID SetReclaimEmptyL3(BOOL on) { reclaim_l3_ = on; }
    BOOL ReclaimEmptyL3() const { return reclaim_l3_; }
    /* 把 retired_l3_ 里的表真正还给池。**必须在 TLBI + TLBSYNC 之后**调用。 */
    UINT32 DrainRetiredL3();
    /* 读并清零“本次 Unmap 清掉/拆掉了 2 MiB Block”标记。调用方据此把 VA 级
     * TLBIVAL 升级成一次 TLBIASID：Block 的覆盖面是 2 MiB，逐页失效不足以保证
     * 干净（简单可靠优先）。 */
    BOOL TakeBlockUnmapFlag()
    {
        return __atomic_exchange_n(&block_unmapped_, false, __ATOMIC_ACQ_REL);
    }
#ifndef DAGU_GPU_KERNEL
    /* host 单测专用（设备构建不编译）：回读 iova 所在 L2 表项（0 = 未建/已解链）。
     * 空 L3 回收的"父 L2 项先清零、表仍在 retired 队列里"这两步只能靠它直接观测；
     * 产品代码没有任何"读自己页表"的需求。 */
    UINT64 L2EntryForTest(UINT64 iova) const;
#endif
    UINT64 LargeMapCount() const { return __atomic_load_n(&large_maps_, __ATOMIC_RELAXED); }
    UINT64 ReclaimedL3Count() const
    {
        return __atomic_load_n(&l3_reclaimed_, __ATOMIC_RELAXED);
    }
    UINT32 RetiredL3Pending() const { return retired_count_; }

    /* 叶子属性位（不含 PA）：valid|AttrIndx0|SH=outer|AF|nG。
     *   kLeafPriv   = 0xE03（AP=0b00，EL1 专属）——GMU 侧已验证可工作
     *   kLeafUnpriv = 0xE43（AP[1]=1，允许非特权）——CP 取指可能需要 */
    static constexpr UINT64 kLeafPriv   = 0xE03ull;
    static constexpr UINT64 kLeafUnpriv = 0xE43ull;

    /* GAP-10：按 BO 的 (writeback, shareability) 生成**非特权**叶子描述符位。
     *
     * 硬件口径（A650 = SMMU-500 / QSMMUv5，MAIR0 由 A650Smmu::InitContext 写 0x0000ff44）：
     *   小端字节序下 MAIR0 = 0x0000ff44 ⇒ Attr0 = 0x44、Attr1 = 0xFF
     *     Attr0 = 0x44 = Normal, Inner/Outer Non-Cacheable（设备侧“绕过 cache”）
     *     Attr1 = 0xFF = Normal, Inner/Outer Write-Back, Read/Write-Allocate
     *   **不要**把它当成 0x00ff4400 去读：字节 0 是 0x44、字节 1 是 0xFF。
     *
     *   writeback   : 0 → AttrIndx=0（NC）；1 → AttrIndx=1（WB-RWA）
     *   shareability: SH[9:8] = shareability & 3（2 = Outer-Shareable、3 = Inner-Shareable）
     *   恒置位       : valid(0x3) | AP[1](1<<6) | AF(1<<10) | nG(1<<11) = 0xC43
     *
     * 校验用例（host 单测锁住）：
     *   LeafUnprivFor(0, 2) == 0xE43  ← 与改动前的常量 kLeafUnpriv 逐位相同（回归）
     *   LeafUnprivFor(1, 3) == 0xF47  ← AttrIndx=1 + SH=Inner */
    static constexpr UINT64 LeafUnprivFor(UINT32 writeback, UINT32 shareability)
    {
        return 0xC43ull | ((writeback ? 1ull : 0ull) << 2) |
               ((UINT64)(shareability & 3u) << 8);
    }
    /* SMMU 的 walk 用 Non-Cacheable（TCR=0x80802020 / coherent_walk=0），
     * 而表是 CPU 通过可缓存 VA 写的：不清到 PoC，SMMU 走表读到的是内存里的 0，
     * 表现成 translation fault（FSR=0x2, FAR=出错地址）。启用 SCTLR 前必须调用。
     * 池视图本身就是非缓存映射，所以这里只表达“映射已变更”的语义。 */
    Result Flush();
    /* 诊断用：按 CPU 侧视图走一遍，返回 L1/L2/L3 三个描述符（未映射的填 0）。
     * 用于和 SMMU 报的 FSR/FAR 对质：如果这里 AF=1 而硬件报 AF fault，
     * 就说明硬件读到的是别处的内容（flush / 物理地址问题）。 */
    Result Describe(UINT64 iova, UINT64 *l1, UINT64 *l2, UINT64 *l3) const;
    /* 诊断：从该 va 所在 L3 表的第 index 项起回读 count 项（越界会被截断）。 */
    Result DumpL3Range(UINT64 iova, UINT32 start_index, UINT32 count, UINT64 *out) const;
    VOID Free();

    UINT64 RootPa() const { return root_.pa; }
    UINT64 *Root() const { return root_.virt; }

    /* 容量常量。GAP-22 Phase 2 起每个进程 VM 只覆盖用户窗 0x80000000..0x1_0000_0000
     * （1024 张 2 MiB L3 表），内核子树共享；所以 1024+32 的容量对**单张表**依然成立，
     * 而 64 个进程各自有自己的 l3_[] 数组（互不挤占）。 */
    static constexpr UINT32 kL2Slots = 8;
    /* 一张表最多 8 个 L2（512 个 1 GiB 槽）+ 1056 个 2 MiB L3：
     *   1024 张覆盖用户窗（0x80000000..0x1_0000_0000 = 2048 MiB）
     *   + 32 张留给内核/自检低地址区与扩容余量。 */
    static constexpr UINT32 kL3Slots = 1056;
    /* P0：O(1) L3 索引的快速窗口。前 4 个 L1 槽位（0..3 = 0..4 GiB）为每个 L2 槽位
     * 缓存一张 512 项的 UINT16 查找表（1 KiB/张，按需分配，0xFFFF = 空），
     * FindL3(key) 从"扫 1056 个槽"变成"一次数组读"。4 GiB 以上（L1 >= 4）自动回退
     * 线性扫描 —— 那部分地址只在内核高窗/自检里出现，不值得再多 4 KiB 表的预算。 */
    static constexpr UINT32 kFastL1 = 4;

private:
    struct Slot {
        PtTable table{};
        UINT32 key = 0;
        /* v116：该 L3 表里**有效**的 4 KiB 叶子数（0..512）。Map 把 old==0 写成
         * 有效叶子时 +1，Unmap 把有效叶子清成 0 时 -1。它是“空表回收”的唯一判据：
         * 逐页扫 512 项会把 Unmap 变成 O(512×x)，而计数器是 O(1)。 */
        UINT16 valid_count = 0;
    };

    Result AllocTable(PtTable *out);
    Result GrowSlots(Slot **slots, UINT32 *cap, UINT32 used, UINT32 limit);
    Slot *GetL2(UINT32 key);
    /* 只查不建（Block 判定 / 解链用）。 */
    Slot *FindL2(UINT32 key) const;
    Slot *GetL3(UINT32 key);
    /* 把一条 L2 Block(0b01) 拆成一张 L3 表：块内 512 个 4 KiB 叶子按原属性铺好，
     * 再把父 L2 项换成 L2 Table(0b11)。分配失败返回 nullptr 且父项保持原样。 */
    Slot *SplitBlockLocked(UINT32 key);
    /* valid_count 落到 0 时按“先解链”的纪律把该 L3 从树上摘掉并压进 retired 队列。
     * 返回 true = 已解链（表在队列里，**不要**在这里还池）。 */
    BOOL ReclaimL3Locked(UINT32 key, Slot *slot);
    /* 无锁版的队列排空（Free() 用：析构路径上已经没有走表器在跑）。 */
    UINT32 DrainRetiredLocked();
    /* 页表写入对走表器的可见性栅栏（内核：dsb ishst；host：编译期屏障）。 */
    static VOID TableWriteBarrier();
    /* 已持锁的 EnsureL2 实体（非递归 IOLock：Map 的临界区里只能调这个）。 */
    Result EnsureL2Locked(UINT32 l1_index, UINT64 *out_l1_desc);
    /* 只查不建：Pass 2 用。Pass 1 已经把需要的 L3 全部建好，这里不应失败。 */
    Slot *FindL3(UINT32 key) const;
    /* 把刚建好的 L3 槽位登记进 O(1) 表（l1 < kFastL1 时）。分配失败只降级成线性
     * 扫描，不影响正确性：LUT 存在 ⟺ 该 L1 下所有 L3 槽位都已登记。 */
    VOID RegisterL3(UINT32 key, UINT32 index);
    static UINT64 TableDesc(UINT64 pa) { return pa | 3ull; }
    /* stage-1 叶子描述符（这台 SMMU 没有 stage-2 bank：ID0.S2TS=0、ID1.NUMS2CB=0，
     * 所有 context bank 都是 stage-1）。0xE43 = valid | AttributeIndx=0 | AP[1:0]=0b01
     * （允许非特权）| SH=outer | AF | nG，PXN/UXN=0（可执行）。CP 取指是非特权访问，
     * 用 0xE03 会报 permission fault（CB_FSR bit3=PF）。 */
    static constexpr UINT32 kSlotStart = 8;   /* 动态数组起始容量 */
    /* v116：2 MiB Block 粒度（L2 Block 描述符的输出地址 [47:21]）。 */
    static constexpr UINT64 kBlockBytes = 0x200000ull;
    static constexpr UINT64 kBlockMask = kBlockBytes - 1ull;
    /* retired 队列长度：32 × 16 B = 512 B，对象内数组，不做堆分配。
     * 一轮 Unmap 解链超过 32 张时**剩下的不回收**（留在树上，下次 Unmap 再试）。 */
    static constexpr UINT32 kRetiredMax = 32u;

    A650PtPool *pool_ = nullptr;      /* 外部共享池或 &owned_pool_ */
    A650PtPool owned_pool_{};         /* 未设外部池时使用（chunk 按需申请，不占资源） */

    PtTable root_{};
    Slot *l2_ = nullptr;
    UINT32 l2_cap_ = 0;
    UINT32 l2_count_ = 0;
    Slot *l3_ = nullptr;
    UINT32 l3_cap_ = 0;
    UINT32 l3_count_ = 0;
    /* P0：每个 (L1 槽, L2 索引) → l3_[] 的下标；l3_ 由 GrowSlots 重分配时**下标不变**，
     * 所以这里存下标而不是指针。nullptr = 该 L1 还没建 LUT（走线性扫描回退）。 */
    static constexpr UINT16 kLutEmpty = 0xffffu;
    UINT16 *l3_lut_[kFastL1]{};
    /* GAP-22 Phase 2：哪些 L1 槽位指向**别人的**（内核 VM 的）L2 表。置位的槽位
     * 只读：GetL2 拒绝建表、Unmap 拒绝清叶子、Free 不归还（因为它不在 l2_[] 里）。 */
    UINT64 shared_l1_mask_ = 0;
    /* ---- v116 ---------------------------------------------------------- */
    bool large_pages_ = false;        /* 2 MiB Block 快路径（默认关 = 回归基线） */
    bool reclaim_l3_ = false;         /* 空 L3 回收（默认关） */
    /* 已解链、**等 TLBI 之后**才能还池的 L3 表（见 SetReclaimEmptyL3 的三步纪律）。 */
    PtTable retired_l3_[kRetiredMax]{};
    UINT32 retired_count_ = 0;
    UINT64 large_maps_ = 0;           /* 写成功的 2 MiB Block 数（遥测） */
    UINT64 l3_reclaimed_ = 0;         /* 真正还回池的空 L3 张数（遥测） */
    BOOL block_unmapped_ = false;     /* 本次 Unmap 动过 Block ⇒ 调用方发 TLBIASID */
    /* C2/F3：页表自身的并发保护（仅内核构建）。池的分配在 Map 进入临界区前完成
     * （vm.Init()），锁内只有纯内存写 + 调用方的 MMIO TLBI。 */
    [[maybe_unused]] void *lock_ = nullptr;
};

} // namespace dagu_gpu
#endif

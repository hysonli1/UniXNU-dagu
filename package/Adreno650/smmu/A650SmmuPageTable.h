/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* ARM LPAE stage-1 page table (4K, 3 levels)，GAP-22 Phase 1 起改为按需分配。
 *
 * 表描述符存子表的**物理**地址；每个槽位同时保留 CPU 非缓存视图，遍历时无需
 * PA→VA 映射。表来自 A650PtPool（256 KiB chunk 按需申请），不再是启动时一次性
 * 4.16 MiB 单体连续池（原因见 A650PtPool.h）。
 *
 * 槽位数组是**动态倍增**的：空表的对象体积 < 128 字节，只有真正映射到的 L2/L3
 * 才占内存；上限仍是 kL2Slots / kL3Slots（service/A650Publish.cpp 的编译期断言
 * 依赖它们，Phase 1 保持常量不变）。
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
    Result Map(UINT64 iova, UINT64 pa, BYTES bytes, UINT64 leaf_bits);
    /* 取消映射：把这些 iova 的 L3 叶子清零（调用方随后必须 Flush + TLBI，
     * 否则硬件仍用缓存的旧走表结果）。只清叶子，L3 表本身保留在池里。 */
    Result Unmap(UINT64 iova, BYTES bytes);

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

    /* 容量常量（对 service/A650Publish.cpp 的编译期契约：那边的 static_assert 用
     * kL3Slots 校验 13 个插件槽的 VA 总量装得进 L3 池，改这里必须同步那边的断言）。 */
    static constexpr UINT32 kL2Slots = 8;
    /* 多客户端并发（13 槽共 2048 MiB 插件窗 0x80000000..0x1_00000000 = 1024 张 2 MiB
     * L3 页表，再加内核/自检低地址区）需要 1056 个 2 MiB L3 槽位：
     *   1024 张覆盖插件窗 + 32 张留给内核/自检低地址区与扩容余量。 */
    static constexpr UINT32 kL3Slots = 1056;

private:
    struct Slot {
        PtTable table{};
        UINT32 key = 0;
    };

    Result AllocTable(PtTable *out);
    Result GrowSlots(Slot **slots, UINT32 *cap, UINT32 used, UINT32 limit);
    Slot *GetL2(UINT32 key);
    Slot *GetL3(UINT32 key);
    /* 只查不建：Pass 2 用。Pass 1 已经把需要的 L3 全部建好，这里不应失败。 */
    Slot *FindL3(UINT32 key) const;
    static UINT64 TableDesc(UINT64 pa) { return pa | 3ull; }
    /* stage-1 叶子描述符（这台 SMMU 没有 stage-2 bank：ID0.S2TS=0、ID1.NUMS2CB=0，
     * 所有 context bank 都是 stage-1）。0xE43 = valid | AttributeIndx=0 | AP[1:0]=0b01
     * （允许非特权）| SH=outer | AF | nG，PXN/UXN=0（可执行）。CP 取指是非特权访问，
     * 用 0xE03 会报 permission fault（CB_FSR bit3=PF）。 */
    static constexpr UINT32 kSlotStart = 8;   /* 动态数组起始容量 */

    A650PtPool *pool_ = nullptr;      /* 外部共享池或 &owned_pool_ */
    A650PtPool owned_pool_{};         /* 未设外部池时使用（chunk 按需申请，不占资源） */

    PtTable root_{};
    Slot *l2_ = nullptr;
    UINT32 l2_cap_ = 0;
    UINT32 l2_count_ = 0;
    Slot *l3_ = nullptr;
    UINT32 l3_cap_ = 0;
    UINT32 l3_count_ = 0;
    /* C2/F3：页表自身的并发保护（仅内核构建）。池的分配在 Map 进入临界区前完成
     * （vm.Init()），锁内只有纯内存写 + 调用方的 MMIO TLBI。 */
    [[maybe_unused]] void *lock_ = nullptr;
};

} // namespace dagu_gpu
#endif

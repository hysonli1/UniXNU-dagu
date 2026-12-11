/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* ARM LPAE stage-2 page table (4K, 3 levels). Table descriptors store the
 * *physical* address of child tables; a side array keeps their CPU mapping so
 * the builder can walk them without a PA->VA map. */
#ifndef DAGU_GPU_A650_SMMU_PAGE_TABLE_H
#define DAGU_GPU_A650_SMMU_PAGE_TABLE_H
#include "GpuTypes.h"

namespace dagu_gpu {

class A650SmmuPageTable {
public:
    A650SmmuPageTable() = default;
    ~A650SmmuPageTable() { Free(); }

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
     *   LeafUnprivFor(1, 3) == 0xF47  ← AttrIndx=1 + SH=Inner
     * 为什么要把 CPU 侧的 Copyback 视图与它对齐：Turnip 只有在我们宣告 OwnedCoherent
     * 时才用 kIOMapCopybackCache（tu_device.cc:1770 / tu_knl_darwin.cc:1319），而
     * metal2vulkan-runtime/src/floor.rs:298-302 硬要求 HOST_CACHED 类型存在。所以
     * 设备侧必须真的能被 cache 一致地看见：WB + 可共享的叶子才是兑现它，而不是
     * 删掉宣告（那样 floor.rs 直接找不到内存类型）。j716f 真机硬件实测 IO 一致性通过。 */
    static constexpr UINT64 LeafUnprivFor(UINT32 writeback, UINT32 shareability)
    {
        return 0xC43ull | ((writeback ? 1ull : 0ull) << 2) |
               ((UINT64)(shareability & 3u) << 8);
    }
    /* SMMU 的 walk 用 Non-Cacheable（TCR=0x80802020 / coherent_walk=0），
     * 而表是 CPU 通过可缓存 VA 写的：不清到 PoC，SMMU 走表读到的是内存里的 0，
     * 表现成 translation fault（FSR=0x2, FAR=出错地址）。启用 SCTLR 前必须调用。 */
    Result Flush();
    /* 诊断用：按 CPU 侧视图走一遍，返回 L1/L2/L3 三个描述符（未映射的填 0）。
     * 用于和 SMMU 报的 FSR/FAR 对质：如果这里 AF=1 而硬件报 AF fault，
     * 就说明硬件读到的是别处的内容（flush / 物理地址问题）。 */
    Result Describe(UINT64 iova, UINT64 *l1, UINT64 *l2, UINT64 *l3) const;
    /* 诊断：从该 va 所在 L3 表的第 index 项起回读 count 项（越界会被截断）。 */
    Result DumpL3Range(UINT64 iova, UINT64 start_index, UINT32 count, UINT64 *out) const;
    VOID Free();

    UINT64 RootPa() const { return root_.pa; }
    UINT64 *Root() const { return root_.virt; }

    /* 容量常量（对 service/A650Publish.cpp 的编译期契约：那边的 static_assert 用
     * kL3Slots 校验 13 个插件槽的 VA 总量装得进 L3 池，改这里必须同步那边的断言）。 */
    static constexpr UINT32 kL2Slots = 8;
    /* 多客户端并发（13 槽共 2048 MiB 插件窗 0x80000000..0x1_00000000 = 1024 张 2 MiB
     * L3 页表，再加内核/自检低地址区）需要 1056 个 2 MiB L3 槽位：
     *   1024 张覆盖插件窗 + 32 张留给内核/自检低地址区与扩容余量。
     * 总页表池 (1 + 8 + 1056) * 4 KiB ≈ 4.16 MiB（1 张根表 + 最多 kL2Slots 张 L2 + L3）。 */
    static constexpr UINT32 kL3Slots = 1056;

private:
    /* 所有页表来自**一个物理连续、非缓存映射的池**（见 AllocTable）：
     * 每张表单独做 4KiB 物理区间映射时，清零会打到错误的页（真机表现为
     * "L2 完好、L3 整页被清成 0"）。池化后只有一次映射，且表间物理连续。 */
    struct Table { UINT64 *virt; UINT64 pa; };
    Result AllocTable(Table *out);
    Table *GetL2(UINT32 key);
    Table *GetL3(UINT32 key);
    static UINT64 TableDesc(UINT64 pa) { return pa | 3ull; }
    /* stage-1 叶子描述符（这台 SMMU 没有 stage-2 bank：ID0.S2TS=0、ID1.NUMS2CB=0，
     * 所有 context bank 都是 stage-1）。位段与 ArmSmmu4K kit / 同型机参考一致：
     *   [1:0]=0b11 valid
     *   [4:2]=0      AttrIndx=0 → MAIR0[7:0]=0x44 = Normal Non-Cacheable
     *   [7:6]=0b00   AP = EL1 读写（GMU 无用户态，不给 EL0）
     *   [9:8]=0b10   SH = outer shareable
     *   [10]=1       AF
     *   [11]=1       nG
     *   [53][54]=0   可执行（icache 区要能取指，数据区也可执行，bring-up 阶段不细分）
     * 合起来 = pa | 0xE03。 */
    /* 0xE43 = valid | AttrIndx=0 | AP[1:0]=0b01（**允许非特权**）| SH=outer
     *        | AF | nG，PXN/UXN=0（可执行）。
     * 原来是 0xE03（AP=0b00，EL1 专属）。CP 取指是非特权访问，会报
     * permission fault（CB0_FSR bit3=PF）；FSYNR0 的 IND=bit6 / PNU=bit5
     * 可以确认。ArmSmmu4K kit 的默认叶子与同型机参考实现都是 0xE43。 */
    /* 池要装得下：根表 1 + 最多 kL2Slots 张 L2 + 最多 kL3Slots 张 L3。 */
    static constexpr UINT32 kPoolTables = 1 + kL2Slots + kL3Slots;
    static constexpr BYTES  kPoolBytes  = (BYTES)kPoolTables * 0x1000;
    [[maybe_unused]] void *pool_raw_ = nullptr;   /* 仅内核构建使用 */
    [[maybe_unused]] void *pool_map_ = nullptr;
    /* C2/F3：页表池的并发保护（仅内核构建）。池的**分配**在 Alloc() 里一次做完，
     * 所以 Map/Unmap 持锁期间只有纯内存写 + （调用方）MMIO TLBI，不会在锁内做
     * IOMallocContiguous / IODeviceMemory::map 这类会睡眠的阻塞分配。
     * 用不透明指针而不是 IOLock*：host 构建没有 IOKit，且这里不需要它的完整类型。 */
    [[maybe_unused]] void *lock_ = nullptr;
    UINT8 *pool_va_ = nullptr;
    UINT64 pool_pa_ = 0;
    UINT32 pool_used_ = 0;

    Table root_{};
    Table l2_[kL2Slots]{};
    UINT32 l2_key_[kL2Slots]{};
    UINT32 l2_count_ = 0;
    Table l3_[kL3Slots]{};
    UINT32 l3_key_[kL3Slots]{};
    UINT32 l3_count_ = 0;
};

} // namespace dagu_gpu
#endif

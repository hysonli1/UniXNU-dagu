/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* ARM LPAE stage-1 page table (4K, 3 levels)，GAP-22 Phase 1 起改为按需分配。
 *
 * Wave 3 W3-1：底层 4K 3-level LPAE 描述符编码/解码、索引运算、共享 L1 子树保护、
 * 2 MiB Block 拆分、空 L3 延迟回收、失败毒化（poisoned_）与带读预算的物理图审计
 * （IoSmmuAudit）统一委托给共享层 package/_Qcom/smmu/IoSmmuPgtable.{h,cpp}（libDaguQcom.a）。
 *
 * 本类保留 GPU 专属集成：
 *   - A650PtPool（256 KiB 非缓存 chunk 池）+ 自持 owned_pool_ 兼容旧构造用法；
 *   - 内核构建下的 IOLock 并发保护（锁序：A650Smmu::lock_ → 本类 lock_ → A650PtPool::lock_）；
 *   - DebugUtil 日志与 dagu_gpu::Result 错误映射；
 *   - 100% 兼容既有公开 API 与 host 测试契约。
 */
#ifndef DAGU_GPU_A650_SMMU_PAGE_TABLE_H
#define DAGU_GPU_A650_SMMU_PAGE_TABLE_H
#include "A650PtPool.h"
#include "GpuTypes.h"
#include "../../../_Qcom/smmu/IoSmmuPgtable.h"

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
     * overwrote_valid（可选输出，默认 nullptr 保持旧调用逐字兼容）：任一被写的叶子在写
     * 之前就已经是有效描述符时置 true。调用方用它决定是否需要 TLBI。 */
    Result Map(UINT64 iova, UINT64 pa, BYTES bytes, UINT64 leaf_bits,
               BOOL *overwrote_valid = nullptr);
    /* 取消映射：清零目标范围的 L3 叶子（或拆分/清除 2 MiB Block）；若打开空 L3 回收，
     * 变空的 L3 会先解链并压入 retired 队列，待调用方完成 TLBI + TLBSYNC 后再由
     * DrainRetiredL3() 归还池。 */
    Result Unmap(UINT64 iova, BYTES bytes);

    /* ---- GAP-22 Phase 2：共享内核子树（L1[1]）---- */
    Result EnsureL2(UINT32 l1_index, UINT64 *out_l1_desc);
    Result BindSharedL1(UINT32 l1_index, UINT64 l1_desc);
    BOOL HasSharedL1(UINT32 l1_index) const { return pt_.HasSharedL1(l1_index); }

    /* ---- v116：2 MiB Block 大页 + 空 L3 页表回收 ---- */
    VOID SetLargePages(BOOL on) { pt_.SetLargePages(on); }
    BOOL LargePages() const { return pt_.LargePages(); }
    VOID SetReclaimEmptyL3(BOOL on) { pt_.SetReclaimEmptyL3(on); }
    BOOL ReclaimEmptyL3() const { return pt_.ReclaimEmptyL3(); }
    /* 把 retired 队列里的空 L3 真正还给池。必须在 TLBI + TLBSYNC 之后调用。 */
    UINT32 DrainRetiredL3();
    /* 读并清零“本次 Unmap 清掉/拆掉了 2 MiB Block”标记（触发调用方升级 TLBIASID）。 */
    BOOL TakeBlockUnmapFlag() { return pt_.TakeBlockUnmapFlag(); }
#ifndef DAGU_GPU_KERNEL
    /* host 单测专用（设备构建不编译）：回读 iova 所在 L2 表项（0 = 未建/已解链）。 */
    UINT64 L2EntryForTest(UINT64 iova) const;
#endif
    UINT64 LargeMapCount() const { return pt_.LargeMapCount(); }
    UINT64 ReclaimedL3Count() const { return pt_.ReclaimedL3Count(); }
    UINT32 RetiredL3Pending() const { return pt_.RetiredL3Pending(); }

    /* ---- Wave 3 W3-1：I-1 毒化状态与物理页表图审计 ---- */
    BOOL IsPoisoned() const { return pt_.IsPoisoned(); }
    dagu_qcom::IoSmmuStatus Audit(dagu_qcom::IoSmmuAuditReport *out_report,
                                  UINT32 max_table_reads = 2048u) const;

    /* 叶子属性位（不含 PA），直接复用 dagu_qcom 规范常量：
     *   kLeafPriv   = 0xE03（AP=0b00，EL1 专属）——GMU 侧已验证可工作
     *   kLeafUnpriv = 0xE43（AP[1]=1，允许非特权）——CP 取指可能需要 */
    static constexpr UINT64 kLeafPriv   = dagu_qcom::kLeafGpuPriv;
    static constexpr UINT64 kLeafUnpriv = dagu_qcom::kLeafGpuUnpriv;

    /* GAP-10：按 BO 的 (writeback, shareability) 生成非特权叶子描述符位：
     *   LeafUnprivFor(0, 2) == 0xE43（Attr0 = 0x44 Normal NC, SH = Outer）
     *   LeafUnprivFor(1, 3) == 0xF47（Attr1 = 0xFF Normal WB-RWA, SH = Inner） */
    static constexpr UINT64 LeafUnprivFor(UINT32 writeback, UINT32 shareability)
    {
        return dagu_qcom::LeafUnprivAttrs(writeback, shareability);
    }

    /* 页表由 A650PtPool 整块映射为非缓存视图（kIOMapInhibitCache），无需 D-cache 维护；
     * 保留本接口给调用方表达“映射已变更”。 */
    Result Flush();
    /* 诊断：按 CPU 侧视图返回 iova 对应的 L1/L2/L3 描述符（未映射填 0；2 MiB Block 同时填 l2/l3）。 */
    Result Describe(UINT64 iova, UINT64 *l1, UINT64 *l2, UINT64 *l3) const;
    /* 诊断：从 va 所在 L3 表的 start_index 起回读 count 项（2 MiB Block 合成等价 4K 叶子）。 */
    Result DumpL3Range(UINT64 iova, UINT32 start_index, UINT32 count, UINT64 *out) const;
    VOID Free();

    UINT64 RootPa() const { return pt_.RootPa(); }
    UINT64 *Root() const { return pt_.Root(); }

    /* 容量常量（与既有契约与测试断言逐字保持一致）。 */
    static constexpr UINT32 kL2Slots = dagu_qcom::IoSmmuPgtable::kDefaultL2Slots;
    static constexpr UINT32 kL3Slots = dagu_qcom::IoSmmuPgtable::kDefaultL3Slots;
    static constexpr UINT32 kFastL1  = dagu_qcom::IoSmmuPgtable::kFastL1Count;

private:
    static Result MapStatus(dagu_qcom::IoSmmuStatus status);

    A650PtPool *pool_ = nullptr;      /* 外部共享池或 &owned_pool_ */
    A650PtPool owned_pool_{};         /* 未设外部池时使用（chunk 按需申请，不占资源） */
    dagu_qcom::IoSmmuPgtable pt_{};   /* 共享 4K 3-level LPAE 引擎 */
    /* C2/F3：页表自身的并发保护（仅内核构建）。 */
    [[maybe_unused]] mutable void *lock_ = nullptr;
};

} // namespace dagu_gpu
#endif

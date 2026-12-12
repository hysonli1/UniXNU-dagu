/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* A650Vm：GPU 地址空间（VM）的接缝层。
 *
 * SK-03 引入这一层时它只是 A650SmmuPageTable 的纯转发；GAP-22 Phase 1 起它带上了
 * 身份信息（id / ASID / context bank），因为同一个 SMMU 上现在有多个 VM：
 *   kernel_vm_  id=0  asid=2 bank=0   GPU/CP 侧流（0x0 0x400 0x1 0x401）
 *   gmu_vm_     id=1  asid=1 bank=1   GMU 侧流（0x5 0x405）
 *   proc_vms_[] id>=16 asid>=16 bank=0  每进程（每连接）一个，见 A650Smmu::CreateVm
 *
 * **跨 bank 全局唯一 ASID** 是 GAP-22 Phase 2 的硬纪律：Phase 1 里两个 VM 都是
 * ASID 1，一旦硬件忽略 SCTLR.ASIDPNE（SMMU-500 上实测该位读回 0），CB0 与 CB1
 * 的 TLB 条目就无法区分。现在 kernel=2 / gmu=1 / 进程>=16，三者永不重叠。
 *
 * 所有 VM 共用同一个 A650PtPool（按需 chunk），但各有独立的根表 —— 这样 GMU 的
 * 映射不会出现在 GPU 的地址空间里，反之亦然；进程 VM 则通过 BindSharedL1 只
 * **共享** 内核子树（L1[1]），用户窗（L1[2..3]）各用各的。 */
#ifndef DAGU_GPU_A650_VM_H
#define DAGU_GPU_A650_VM_H
#include "A650SmmuPageTable.h"
#include "GpuTypes.h"

namespace dagu_gpu {

class A650Vm {
public:
    A650Vm() = default;

    /* 共享页表池。必须在 Init()（= 第一次分配根表）之前设置。 */
    VOID SetPool(A650PtPool *pool) { pt_.SetPool(pool); }
    /* 身份：VM 编号、ASID、所属 context bank（0 = CB0，1 = CB1）。 */
    VOID SetIdentity(UINT32 id, UINT16 asid, UINT32 bank)
    {
        id_ = id;
        asid_ = asid;
        bank_ = bank;
    }
    UINT32 Id() const { return id_; }
    UINT16 Asid() const { return asid_; }
    UINT32 Bank() const { return bank_; }
    /* TTBR0 编码：ASID 在 [63:48]，根表 PA 在低位。 */
    UINT64 Ttbr0() const { return ((UINT64)asid_ << 48) | pt_.RootPa(); }

    /* 分配根页表（原 A650SmmuPageTable::Alloc）。 */
    Result Init() { return pt_.Alloc(); }
    /* 建立一段 iova→pa 映射（leaf_bits 见 A650SmmuPageTable 的 kLeaf*）。 */
    /* overwrote_valid（可选）：透传 A650SmmuPageTable::Map 的"是否覆盖了有效叶子"
     * 上报，A650Smmu 用它决定这批映射要不要发 TLBI（默认 nullptr = 不关心）。 */
    Result Map(UINT64 iova, UINT64 pa, BYTES bytes, UINT64 leaf_bits,
               BOOL *overwrote_valid = nullptr)
    {
        return pt_.Map(iova, pa, bytes, leaf_bits, overwrote_valid);
    }
    Result Unmap(UINT64 iova, BYTES bytes) { return pt_.Unmap(iova, bytes); }
    /* 把页表 clean 到 PoC（SMMU 走表是 Non-Cacheable，必须先刷）。 */
    Result Flush() { return pt_.Flush(); }
    /* ---- GAP-22 Phase 2：共享内核子树（L1[1]）----------------------------
     * 先把内核子树的那张 L2 建好（kernel_vm_ 调），再把它挂到进程表上
     * （进程 VM 调）。之后进程表对该 L1 区间只读：Map/Unmap 一律拒绝。 */
    Result EnsureL2(UINT32 l1_index, UINT64 *out_l1_desc)
    {
        return pt_.EnsureL2(l1_index, out_l1_desc);
    }
    Result BindSharedL1(UINT32 l1_index, UINT64 l1_desc)
    {
        return pt_.BindSharedL1(l1_index, l1_desc);
    }
    BOOL HasSharedL1(UINT32 l1_index) const { return pt_.HasSharedL1(l1_index); }
    Result Describe(UINT64 iova, UINT64 *l1, UINT64 *l2, UINT64 *l3) const
    {
        return pt_.Describe(iova, l1, l2, l3);
    }
    Result DumpL3Range(UINT64 iova, UINT32 start_index, UINT32 count, UINT64 *out) const
    {
        return pt_.DumpL3Range(iova, start_index, count, out);
    }
    VOID Free() { pt_.Free(); }

    UINT64 RootPa() const { return pt_.RootPa(); }
    UINT64 *Root() const { return pt_.Root(); }

    /* ---- v116：2 MiB Block + 空 L3 回收（全部透传到 A650SmmuPageTable）------
     * 开关默认关闭；A650Smmu 按 boot-arg 下发，且**只**对进程 VM 打开空表回收
     * （内核固定表与共享的 L1[1] 子树永不回收）。 */
    VOID SetLargePages(BOOL on) { pt_.SetLargePages(on); }
    BOOL LargePages() const { return pt_.LargePages(); }
    VOID SetReclaimEmptyL3(BOOL on) { pt_.SetReclaimEmptyL3(on); }
    /* TLBI 之后才调：把已解链的空 L3 真正还给池（见 A650SmmuPageTable 的三步纪律）。 */
    UINT32 DrainRetiredL3() { return pt_.DrainRetiredL3(); }
    /* 读并清零“本次 Unmap 动过 2 MiB Block”标记 ⇒ 调用方改用 TLBIASID。 */
    BOOL TakeBlockUnmapFlag() { return pt_.TakeBlockUnmapFlag(); }
    UINT64 LargeMapCount() const { return pt_.LargeMapCount(); }
    UINT64 ReclaimedL3Count() const { return pt_.ReclaimedL3Count(); }

private:
    A650SmmuPageTable pt_{};
    UINT32 id_ = 0;
    UINT16 asid_ = 0;
    UINT32 bank_ = 0;
};

} // namespace dagu_gpu
#endif

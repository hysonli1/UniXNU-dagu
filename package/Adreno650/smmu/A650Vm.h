/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* A650Vm：GPU 地址空间（VM）的接缝层。
 *
 * SK-03 引入这一层时它只是 A650SmmuPageTable 的纯转发；GAP-22 Phase 1 起它带上了
 * 身份信息（id / ASID / context bank），因为同一个 SMMU 上现在有**两个** VM：
 *   kernel_vm_  id=0 asid=1 bank=0   GPU/CP 侧流（0x0 0x400 0x1 0x401）
 *   gmu_vm_     id=1 asid=1 bank=1   GMU 侧流（0x5 0x405）
 * 两者共用同一个 A650PtPool（按需 chunk），但各有独立的根表 —— 这样 GMU 的
 * 映射不会出现在 GPU 的地址空间里，反之亦然。
 *
 * 后续 fill 阶段加“每客户端 VM + CB/ASID 分配器 + 槽位回收”时只动这一层。 */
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
    Result Map(UINT64 iova, UINT64 pa, BYTES bytes, UINT64 leaf_bits)
    {
        return pt_.Map(iova, pa, bytes, leaf_bits);
    }
    Result Unmap(UINT64 iova, BYTES bytes) { return pt_.Unmap(iova, bytes); }
    /* 把页表 clean 到 PoC（SMMU 走表是 Non-Cacheable，必须先刷）。 */
    Result Flush() { return pt_.Flush(); }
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

private:
    A650SmmuPageTable pt_{};
    UINT32 id_ = 0;
    UINT16 asid_ = 0;
    UINT32 bank_ = 0;
};

} // namespace dagu_gpu
#endif

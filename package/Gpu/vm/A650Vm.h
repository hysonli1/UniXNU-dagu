/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* A650Vm：GPU 地址空间（VM）的接缝层。
 *
 * 现状（SK-03，纯结构）：内部就是 A650SmmuPageTable，**行为与拆分前完全一致**——
 * 一层转发，没有任何新逻辑、没有额外映射或缓存动作。
 *
 * 为什么要有这一层：参考实现（NativeAdrenoVm.cpp）把"每客户端一个地址空间"
 * 做成独立模块；我们现在是**全局单页表**，多客户端会互相覆写 PTE（见
 * _work/reports/gpu-audit/smmu-vm.md GAP-22）。把页表藏到 VM 后面以后，
 * 后续 fill 阶段加"每客户端 VM + ASID/CB 分配器 + 槽位回收"时只动这一层，
 * 不需要再改 A650Smmu，也不需要碰页表内部实现。
 *
 * 铁律：本层**只做转发**，直到 fill 阶段真正引入多 VM 为止。 */
#ifndef DAGU_GPU_A650_VM_H
#define DAGU_GPU_A650_VM_H
#include "A650SmmuPageTable.h"
#include "GpuTypes.h"

namespace dagu_gpu {

class A650Vm {
public:
    A650Vm() = default;

    /* 分配根页表池（原 A650SmmuPageTable::Alloc）。 */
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
};

} // namespace dagu_gpu
#endif

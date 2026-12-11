/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* GPU rewrite, M0: GPU SMMU context and IOVA mappings. */
#ifndef DAGU_GPU_SMMU_H
#define DAGU_GPU_SMMU_H
#include "GpuPlatformData.h"
#include "GpuTypes.h"
#include "types.h"

namespace dagu_gpu {

/* GAP-22 Phase 1：地址空间编号。所有既有 Map/Unmap/Describe 默认操作 kKernelVm，
 * 所以没有双 CB 的后端（host mock、单 bank 回退）不需要改一行。 */
inline constexpr UINT32 kKernelVm = 0u;
inline constexpr UINT32 kGmuVm = 1u;

class GpuSmmu {
public:
    virtual ~GpuSmmu() = default;

    /* Probe 阶段：只做 attach/aperture/ID 发现，不写 SMR/S2CR。 */
    virtual Result Probe(const GpuPlatformData &data) = 0;
    /* Start 阶段：SCTLR/globals/set_pt（Linux kgsl_iommu_start）。 */
    virtual Result Start() = 0;
    virtual Result InitContext() = 0;
    virtual Result Map(UINT64 iova, UINT64 pa, BYTES bytes) = 0;
    /* 同一 PA，但叶子允许**非特权**访问（CP 取指可能需要；GMU 侧不需要）。 */
    virtual Result MapUnpriv(UINT64 iova, UINT64 pa, BYTES bytes) { return Map(iova, pa, bytes); }
    /* GAP-10：同一 PA + 非特权访问，但**显式**给出叶子访存属性。
     *   writeback   : 0 = Normal Non-Cacheable（MAIR0 attr0 = 0x44）
     *                 1 = Normal Write-Back RW-Alloc（MAIR0 attr1 = 0xFF）
     *   shareability: 2 = Outer-Shareable，3 = Inner-Shareable
     * 默认实现退化成 MapUnpriv：只实现 MapUnpriv 的后端（host mock）不必跟着改。
     * A650 的 SMMU 用它把 BO 的 kIOMapCopybackCache 视图（CPU 回写缓存）与设备侧
     * "可共享 + 可分配"的叶子属性对齐 —— 删掉 kParamsOwnedCoherent 会让 Turnip
     * 拿不到 HOST_CACHED 内存类型（metal2vulkan floor.rs:298-302），所以必须在这里兑现。 */
    virtual Result MapUnprivAttrs(UINT64 iova, UINT64 pa, BYTES bytes,
                                  UINT32 writeback, UINT32 shareability)
    {
        (void)writeback; (void)shareability;
        return MapUnpriv(iova, pa, bytes);
    }
    /* 诊断：返回 iova 在页表里的叶子描述符（0=未映射）。默认不支持。 */
    virtual Result Describe(UINT64 iova, UINT64 *leaf) { (void)iova; (void)leaf; return Result::Unsupported; }
    virtual VOID Unmap(UINT64 iova, BYTES bytes) = 0;
    virtual VOID Reset() = 0;

    /* ---- GAP-22 Phase 1：按地址空间（context bank）区分的入口 ----------
     * 默认实现全部退化成 VM 无关的老签名，所以只实现单 bank 的后端（host mock）
     * 与“单 CB0 回退”路径都不需要改。A650 的 SMMU 覆写它们做真正的双 CB 拆分。 */
    virtual Result MapVm(UINT32 vm, UINT64 iova, UINT64 pa, BYTES bytes)
    {
        (void)vm;
        return Map(iova, pa, bytes);
    }
    virtual Result MapUnprivAttrsVm(UINT32 vm, UINT64 iova, UINT64 pa, BYTES bytes,
                                    UINT32 writeback, UINT32 shareability)
    {
        (void)vm;
        return MapUnprivAttrs(iova, pa, bytes, writeback, shareability);
    }
    virtual VOID UnmapVm(UINT32 vm, UINT64 iova, BYTES bytes)
    {
        (void)vm;
        Unmap(iova, bytes);
    }
    virtual Result DescribeVm(UINT32 vm, UINT64 iova, UINT64 *leaf)
    {
        (void)vm;
        return Describe(iova, leaf);
    }
    /* 双 context bank 是否真的生效（探针通过 + 两条路由分别指向 CB0/CB1）。 */
    virtual BOOL IsSplitCb() const { return false; }
    /* 硬件实测的 ASID 位宽（0 = 未探测；8 或 16）。 */
    virtual UINT32 AsidBits() const { return 8; }
    /* 真机非破坏性验收：把 CB0.TTBR0 的 ASID 切一次再切回，证明 CB0 页表基址
     * 实时可写且 CB1 没有跟着出错。默认不支持（单 CB/无后端）。 */
    virtual Result VerifyCb0Ttbr0Switch() { return Result::Unsupported; }
};

} // namespace dagu_gpu
#endif

/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* GPU rewrite, M0: GPU SMMU context and IOVA mappings. */
#ifndef DAGU_GPU_SMMU_H
#define DAGU_GPU_SMMU_H
#include "GpuPlatformData.h"
#include "GpuTypes.h"
#include "types.h"

namespace dagu_gpu {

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
};

} // namespace dagu_gpu
#endif

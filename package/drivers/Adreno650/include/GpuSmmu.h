/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* GPU rewrite, M0: GPU SMMU context and IOVA mappings. */
#ifndef DAGU_GPU_SMMU_H
#define DAGU_GPU_SMMU_H
#include "GpuPlatformData.h"
#include "GpuTypes.h"
#include "types.h"

namespace dagu_gpu {

/* GAP-22 Phase 1：地址空间编号。所有既有 Map/Unmap/Describe 默认操作 kKernelVm，
 * 所以没有双 CB 的后端（host mock、单 bank 回退）不需要改一行。
 *
 * GAP-22 Phase 2：0/1 是固定身份，并遵守“跨 bank 全局唯一 ASID”纪律
 * （规避 SCTLR.ASIDPNE 读回 0 的 SMMU-500 硬件坑 —— 即使硬件忽略 ASIDPNE，
 * CB0 与 CB1 也永不共享 ASID）：
 *   kKernelVm = 0  → CB0，ASID 固定 **2**（Phase 1 的 1 让给 GMU）
 *   kGmuVm    = 1  → CB1，ASID 固定 **1**
 * [kFirstProcVm .. kFirstProcVm+kMaxProcVms) 是每进程（每连接）VM：CB0 上的独立
 * 页表 + 独立 ASID，由 A650Smmu::CreateVm 单调分配、DestroyVm 回收。16 以下保留，
 * 永不分配给进程，这样“低 ASID = 固定身份、高 ASID = 进程”可以一眼分辨。 */
inline constexpr UINT32 kKernelVm = 0u;
inline constexpr UINT32 kGmuVm = 1u;
inline constexpr UINT32 kFirstProcVm = 16u;
inline constexpr UINT32 kMaxProcVms = 64u;

/* P0：多段（物理不连续）映射的段描述。一个 BO 由 1..N 个"段内物理连续"的区间组成，
 * 逐个段调 MapUnprivAttrsVm 会为每段各做一次 TLBI + 一次页表锁进出；批量接口让
 * 后端把这 N 段放进**同一个**临界区、只发一次必要的 TLBI。
 *   pa    : 段的起始物理地址（4 KiB 对齐）
 *   bytes : 段长（4 KiB 对齐、非 0）
 * 段在 IOVA 上是**紧邻**的：第 i 段落在 [iova + Σ(前 i 段), +bytes)。 */
struct SmmuExtent {
    UINT64 pa;
    UINT32 bytes;
};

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
    /* P0：一次性映射 N 段物理不连续的区间（段在 IOVA 上紧邻）。
     * 默认实现逐段退化成 MapUnprivAttrsVm —— 语义正确但每段一次 TLBI，所以覆写它的
     * 后端（A650）负责"一次加锁 + 一次 TLBI + 中途失败整段回滚"。
     * 失败时**不留下任何叶子**：已经建好的 [iova, iova+off) 与失败段自身都撤销。 */
    virtual Result MapExtentsVm(UINT32 vm, UINT64 iova, const SmmuExtent *extents,
                                UINT32 count, UINT32 writeback, UINT32 shareability)
    {
        if (!extents || !count) return Result::Argument;
        UINT64 off = 0;
        for (UINT32 i = 0; i < count; i++) {
            const Result r = MapUnprivAttrsVm(vm, iova + off, extents[i].pa,
                                              extents[i].bytes, writeback, shareability);
            if (r != Result::Ok) {
                if (off + extents[i].bytes) UnmapVm(vm, iova, off + extents[i].bytes);
                return r;
            }
            off += extents[i].bytes;
        }
        return Result::Ok;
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

    /* ---- GAP-22 Phase 2：每进程（每连接）地址空间 ------------------------
     * 全部带默认实现，所以既有 mock / 单 bank 回退零改动即可编译与运行：
     * 默认 CreateVm 直接返回 Unsupported（= 没有多 VM 能力），ActiveVm 恒为
     * kKernelVm（所有提交都在内核地址空间里发），DestroyVm 无操作。 */
    virtual Result CreateVm(INT32 pid, const CHAR8 *comm, UINT32 *out_vm)
    {
        (void)pid; (void)comm;
        if (out_vm) *out_vm = kKernelVm;
        return Result::Unsupported;
    }
    virtual VOID DestroyVm(UINT32 vm) { (void)vm; }
    /* 只切 CB0.TTBR0（调用方已在 dispatch_lock 下把在途工作 drain 干净），
     * **不做 TLBIALL**：每进程独立 ASID，硬件按 ASID 隔离 TLB。 */
    virtual Result ActivateVm(UINT32 vm) { (void)vm; return Result::Ok; }
    virtual UINT32 ActiveVm() const { return kKernelVm; }
    /* 故障现场对质：打印 GFSR/CB0/CB1 的 FSR/FAR/FSYNR0、CB0.TTBR0 实时回读与
     * 当前活跃 VM 的 id/asid/pid/comm，并 dump 出故障地址的 PTE。默认无操作。 */
    virtual VOID DumpActiveFault(UINT64 fault_va) { (void)fault_va; }
    virtual UINT32 LiveProcVmCount() const { return 0; }
    virtual UINT32 PtPoolUsedTables() const { return 0; }

    /* ---- v116（Phase 2）：CP 环内切表查询与 SMMU P1 遥测 ------------------
     * 全部带默认实现，保持 host mock 与单 bank 回退零改动兼容。 */
    /* 返回 vm 对应的完整 64 位 TTBR0 值（[63:48]=ASID, [47:0]=L1 PA）；无效返回 0。 */
    virtual UINT64 VmTtbr0(UINT32 vm) const { (void)vm; return 0ULL; }
    /* 返回 vm 的 16 位 ASID；无效返回 0。 */
    virtual UINT32 VmAsid(UINT32 vm) const { (void)vm; return 0u; }
    /* 从硬件 CB0.TTBR0 寄存器实时回读当前 64 位值（用于 ProbeCpTableSwitch 实证）。 */
    virtual UINT64 ReadCbTtbr0() const { return 0ULL; }
    /* CP 经 CP_SMMU_TABLE_UPDATE(0x53) 在环内切表后，同步软件侧当前活跃 VM 记录（不写 MMIO）。 */
    virtual VOID NoteActiveVm(UINT32 vm) { (void)vm; }
    /* 遥测：2 MiB 大页映射数、空 L3 回收数、TLBIVAL/TLBIASID 发射次数。 */
    virtual VOID SmmuStats(UINT64 *large_maps, UINT64 *l3_reclaimed,
                           UINT64 *tlbi_val, UINT64 *tlbi_asid) const
    {
        if (large_maps) *large_maps = 0;
        if (l3_reclaimed) *l3_reclaimed = 0;
        if (tlbi_val) *tlbi_val = 0;
        if (tlbi_asid) *tlbi_asid = 0;
    }
};

} // namespace dagu_gpu
#endif

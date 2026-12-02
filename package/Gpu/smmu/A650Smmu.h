/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* A650 (SMMU-500 / qsmmuv500) M3 implementation.
 *
 * Static facts (see _work/modules/gpu/smmu-programming.md):
 *  - GR0 = base+0x0000, GR1 = base+0x1000, CB base = base+0x8000
 *  - sACR = GR0+0x10, CACHE_LOCK = bit26
 *  - sCR0 = GR0+0x00; CLIENTPD=bit0, GFRE=bit1, GFIE=bit2,
 *    GCFGFRE=bit4, GCFGFIE=bit5, VMIDPNE=bit11, PTM=bit12, FB=bit13,
 *    BSU=bits14:15, SHCFG=bits22:23
 *  - qcom,skip-init => Linux does not reset SMR/S2CR/CB. Start() only clears
 *    sACR.CACHE_LOCK and programs sCR0; InitContext() writes SMR/S2CR/CB0 and
 *    must run after Start() (CACHE_LOCK gates those writes). */
#ifndef DAGU_GPU_A650_SMMU_H
#define DAGU_GPU_A650_SMMU_H
#include "GpuIo.h"
#include "GpuPlatformData.h"
#include "GpuSmmu.h"
#include "A650Vm.h"

namespace dagu_gpu {

class A650Smmu final : public GpuSmmu {
public:
    A650Smmu(GpuIo &io, const GpuPlatformData &data);
    ~A650Smmu() override;
    /* ID2 -> stage-2 VTCR（4K, 3 levels）；host 可测。ID2 bits0-3=IAS, 4-7=OAS。 */
    static UINT32 VtcrFromId2(UINT32 id2);
    Result Probe(const GpuPlatformData &data) override;
    Result Start() override;
    Result InitContext() override;
    VOID SetBreakpoint(BOOL on) { breakpoint_ = on; }
    /* 关闭 CB0 翻译；必须在释放页表/内存之前调用。 */
    VOID Stop();
    /* Diagnostic: write a spare SMR and read it back; restores the old value.
     * Only call after Start() cleared sACR.CACHE_LOCK. */
    Result VerifySmrWritable(UINT32 idx);
    Result VerifyS2crWritable(UINT32 idx);
    Result VerifySmrWithTbuHalt();
    /* 按开源 arm-smmu probe/reset/attach 顺序的诊断。 */
    Result LinuxStyleProbe();
    Result Map(UINT64 iova, UINT64 pa, BYTES bytes) override;
    Result MapUnpriv(UINT64 iova, UINT64 pa, BYTES bytes) override;
    /* GAP-10：叶子显式带 (writeback, shareability)，见 A650SmmuPageTable::LeafUnprivFor。 */
    Result MapUnprivAttrs(UINT64 iova, UINT64 pa, BYTES bytes,
                          UINT32 writeback, UINT32 shareability) override;
    Result Describe(UINT64 iova, UINT64 *leaf) override;
    /* 取消一段 GPU 地址映射：清叶子 → clean 页表到 PoC → CB0 TLBIALL → TLBSYNC。
     * 之前是空实现，而 A650SmmuPageTable::Map 直接覆写 PTE，所以"重映射"能跑、
     * "取消映射"实际没发生（官方 ABI 的 BoMap/Unmap 语义需要它）。 */
    VOID Unmap(UINT64 iova, BYTES bytes) override;
    VOID Reset() override {}

private:
    GpuIo &io_;
    GpuPlatformData data_{};
    A650Vm vm_{};   /* SK-03：页表藏到 VM 接缝后面（本阶段纯转发，行为不变） */
    Result MapWithBits(UINT64 iova, UINT64 pa, BYTES bytes, UINT64 leaf_bits);
    /* CB0 TLBIALL + TLBSYNC（含 TLBSTATUS 轮询）。**无锁**：见 .cpp 里的调用约束。 */
    VOID TlbiAllCb0(UINT32 *status_out);
    /* 本对象所有“页表写 + CB TLBI”的串行区。**不得**在锁内做阻塞或外部调用：
     * Map/Unmap 进来之前所有可能睡眠的分配已完成（页表池在 InitContext 前一次性分配完，
     * BO 的内存在 Alloc 里已建好）。
     * 页表自带锁只能保证描述符写入原子，无法挡住“改叶子”与“TLBI”之间的交错，
     * 所以 TLBI 与它的页表变更必须在同一把锁里。 */
#ifdef DAGU_GPU_KERNEL
    void *lock_ = nullptr;
#endif
    VOID Mark(const CHAR8 *what);
    BOOL started_ = false;
    BOOL context_ready_ = false;   /* InitContext 已使能 SCTLR */
    BOOL breakpoint_ = false;
};

} // namespace dagu_gpu
#endif

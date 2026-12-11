/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* A650 (SMMU-500 / qsmmuv500) M3 implementation.
 *
 * Static facts (see _work/modules/gpu/smmu-programming.md):
 *  - GR0 = base+0x0000, GR1 = base+0x1000, CB base = base+0x8000（偏移定义统一在
 *    include/A650SmmuRegs.h，这里不再出现裸数字）
 *  - sACR = GR0+0x10, CACHE_LOCK = bit26
 *  - sCR0 = GR0+0x00; CLIENTPD=bit0, GFRE=bit1, GFIE=bit2,
 *    GCFGFRE=bit4, GCFGFIE=bit5, VMIDPNE=bit11, PTM=bit12, FB=bit13,
 *    BSU=bits14:15, SHCFG=bits22:23
 *  - qcom,skip-init => Linux does not reset SMR/S2CR/CB. Start() only clears
 *    sACR.CACHE_LOCK and programs sCR0; InitContext() writes SMR/S2CR/CB0 and
 *    must run after Start() (CACHE_LOCK gates those writes).
 *
 * GAP-22 Phase 1（双 context bank）：
 *  - kernel_vm_（CB0）承载 GPU/CP 侧流 0x0/0x400/0x1/0x401
 *  - gmu_vm_（CB1）承载 GMU 侧流 0x5/0x405
 *  - 两个 VM 共用同一个按需页表池 pt_pool_（A650PtPool），各有独立根表
 *  - 是否真的拆开由硬件探针 ProbeCb1AndAsid() 决定：CB1 不可写 / ASID 位宽读不出
 *    就 fail-closed 回退单 CB0（与 v111 完全等价，绝不写任何 cbndx=1 路由）
 *  - dagu-gpu-smmu-split=0 可一键强制走单 CB0（内核构建）。 */
#ifndef DAGU_GPU_A650_SMMU_H
#define DAGU_GPU_A650_SMMU_H
#include "GpuIo.h"
#include "GpuPlatformData.h"
#include "GpuSmmu.h"
#include "A650PtPool.h"
#include "A650Vm.h"

namespace dagu_gpu {

class A650Smmu final : public GpuSmmu {
public:
    A650Smmu(GpuIo &io, const GpuPlatformData &data);
    ~A650Smmu() override;
    /* ID2 -> stage-2 VTCR（4K, 3 levels）；host 可测。ID2 bits0-3=IAS, 4-7=OAS。 */
    static UINT32 VtcrFromId2(UINT32 id2);
    Result Probe(const GpuPlatformData &data) override;
    /* 幂等：已经 started_ && context_ready_ 时直接返回 Ok。GpuDevice::StartEngine()
     * 会二次调 Start()，若那时再拍一次 reset + sCR0，会直接打断已经跑着的 GMU CB1。 */
    Result Start() override;
    Result InitContext() override;
    /* 关闭 CB0（split 时同时关 CB1）翻译；必须在释放页表/内存之前调用。 */
    VOID Stop();
    Result Map(UINT64 iova, UINT64 pa, BYTES bytes) override;
    Result MapUnpriv(UINT64 iova, UINT64 pa, BYTES bytes) override;
    /* GAP-10：叶子显式带 (writeback, shareability)，见 A650SmmuPageTable::LeafUnprivFor。 */
    Result MapUnprivAttrs(UINT64 iova, UINT64 pa, BYTES bytes,
                          UINT32 writeback, UINT32 shareability) override;
    Result Describe(UINT64 iova, UINT64 *leaf) override;
    /* 取消一段 GPU 地址映射：清叶子 → clean 页表到 PoC → CB TLBIALL → TLBSYNC。
     * 之前是空实现，而 A650SmmuPageTable::Map 直接覆写 PTE，所以"重映射"能跑、
     * "取消映射"实际没发生（官方 ABI 的 BoMap/Unmap 语义需要它）。 */
    VOID Unmap(UINT64 iova, BYTES bytes) override;
    VOID Reset() override {}

    /* ---- GAP-22 Phase 1：按 VM 区分的入口 ---------------------------------- */
    Result MapVm(UINT32 vm, UINT64 iova, UINT64 pa, BYTES bytes) override;
    Result MapUnprivAttrsVm(UINT32 vm, UINT64 iova, UINT64 pa, BYTES bytes,
                            UINT32 writeback, UINT32 shareability) override;
    VOID UnmapVm(UINT32 vm, UINT64 iova, BYTES bytes) override;
    Result DescribeVm(UINT32 vm, UINT64 iova, UINT64 *leaf) override;
    BOOL IsSplitCb() const override { return split_cb_; }
    UINT32 AsidBits() const override { return asid_bits_; }
    /* 真机非破坏性验收：CB0.TTBR0 的 ASID 1→2→1 往返切换 + CB1 故障位复核。 */
    Result VerifyCb0Ttbr0Switch() override;

    /* 硬件探针：CB1 可写性 + ASID 位宽。Start() 里自动调用；host 单测可直接调。 */
    Result ProbeCb1AndAsid();
    /* 单测入口（与上面同一个实现，名字更明确）。 */
    Result ProbeCb1ForTest() { return ProbeCb1AndAsid(); }
    /* 诊断：某 VM 的 TTBR0 编码（ASID<<48 | RootPa）。host 单测用它核对 CB1 编程值。 */
    UINT64 VmTtbr0ForTest(UINT32 vm) const;

private:
    GpuIo &io_;
    GpuPlatformData data_{};
    /* 两个地址空间的页表共用一块按需池（GAP-22 Phase 1）。 */
    A650PtPool pt_pool_{};
    A650Vm kernel_vm_{};   /* id=0 asid=1 bank=0 —— GPU/CP 侧流 */
    A650Vm gmu_vm_{};      /* id=1 asid=1 bank=1 —— GMU 侧流 */

    A650Vm *ResolveVm(UINT32 vm);
    const A650Vm *ResolveVm(UINT32 vm) const;
    Result MapWithBits(UINT32 vm, UINT64 iova, UINT64 pa, BYTES bytes, UINT64 leaf_bits);
    /* CB(n) 的 TLBIALL + TLBSYNC（含 TLBSTATUS.SACTIVE 轮询）。**无锁**：调用方
     * 要么在 InitContext/ProgramBank 的独占路径里，要么已持有 Map/Unmap 的临界区。
     * 不要在这里取页表锁（非递归 IOLock 会自死锁）。 */
    VOID TlbiAllBank(UINT32 bank, UINT32 *status_out = nullptr);
    /* 编一个 context bank 的完整 stage-1 映像（TCR2/TCR/TTBR0/TTBR1/MAIR/SCTLR）。 */
    Result ProgramBank(UINT32 bank, A650Vm &vm);
    /* 探针失败/结束时的清态：CB1.TTBR0 与 CBAR/CBA2R 归零，不留脏态。 */
    VOID ClearCb1();
    VOID ParseSplitBootArg();
    /* 本对象所有“页表写 + CB TLBI”的串行区。**不得**在锁内做阻塞或外部调用：
     * Map/Unmap 进来之前所有可能睡眠的分配已完成（页表池按需 chunk 由页表锁 +
     * 池锁串行化，BO 的内存在 Alloc 里已建好）。
     * 页表自带锁只能保证描述符写入原子，无法挡住“改叶子”与“TLBI”之间的交错，
     * 所以 TLBI 与它的页表变更必须在同一把锁里。 */
#ifdef DAGU_GPU_KERNEL
    void *lock_ = nullptr;
#endif
    BOOL started_ = false;
    BOOL context_ready_ = false;   /* InitContext 已使能 SCTLR */
    BOOL split_enabled_ = true;    /* dagu-gpu-smmu-split（缺省 1） */
    BOOL split_cb_ = false;        /* 探针通过才为 true */
    UINT32 asid_bits_ = 0;         /* 探针实测的 ASID 位宽（0/8/16） */
    UINT32 num_cb_ = 0;            /* ID1.NUMCB */
};

} // namespace dagu_gpu
#endif

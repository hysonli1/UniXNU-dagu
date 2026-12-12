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
 *  - kernel_vm_（CB0）承载 GPU/CP 侧流 SMR {id=0,mask=0x401}、{id=2,mask=0x400}
 *    （即 0/1/0x400/0x401 与 2/0x402）
 *  - gmu_vm_（CB1）承载 GMU 侧流 SMR {id=4,mask=0x400}、{id=5,mask=0x400}
 *    （即 4/0x404 与 5/0x405）；未拆分时这 4 条全部落到 CB0
 *  - 两个 VM 共用同一个按需页表池 pt_pool_（A650PtPool），各有独立根表
 *  - 是否真的拆开由硬件探针 ProbeCb1AndAsid() 决定：CB1 不可写 / ASID 位宽读不出
 *    就 fail-closed 回退单 CB0（与 v111 完全等价，绝不写任何 cbndx=1 路由）
 *  - dagu-gpu-smmu-split=0 可一键强制走单 CB0（内核构建）。
 *
 * GAP-22 Phase 2（每进程地址空间）：
 *  - kKernelVm（CB0）ASID 固定 **2**、kGmuVm（CB1）ASID 固定 **1** —— 跨 bank 全局
 *    唯一，规避 SCTLR.ASIDPNE 读回 0 的硬件坑；
 *  - 每个插件连接由 CreateVm 拿到一个 proc_vms_[i]（id >= kFirstProcVm=16、ASID 从
 *    [16..max_asid] 单调游标分配），它拥有用户窗 0x80000000..0x1_0000_0000 的
 *    **完整 2 GiB** 独立页表 + 独立 ASID；内核固定映射经 BindSharedL1 共享
 *    kernel_vm_ 的 L1[1] 子树（SQE/ring/memptrs/scratch/内核 BO 窗）；
 *  - TLBI 永远是"够用就停"的三级阶梯（P0）：
 *      ① 进程 VM 的**全新**映射免 TLBI（SMMUv2 不缓存"未映射"的走表结果）；
 *      ② 进程 VM 撤销 <= 512 页用 VA 级 TLBIVAL（CB0+0x620，只丢这几页）；
 *      ③ 其余情况进程 VM 发 TLBIASID（CB0+0x610，只丢自己那个 ASID）；
 *    绝不对进程 VM 做 TLBIALL：那会把**所有** ASID 的走表结果一起作废，等于每笔
 *    BO 操作都拖死其他 63 个进程；内核子树变更才用 TLBIALL（它被所有进程共享）；
 *  - 批量多段 BO 走 GpuSmmu::MapExtentsVm（A650Smmu 覆写）：N 段一个临界区、
 *    至多一次 TLBI，中途失败整段回滚（不留指向已释放物理页的有效叶子）；
 *  - CB0.TTBR0 的实时切换由 A650Smmu::ActivateVm 完成（调用方 A650Cp 必须先在
 *    dispatch_lock 下把在途工作 drain 干净）；
 *  - 锁序铁律（永远从上往下，绝不反向）：
 *      A650Cp::dispatch_lock_ → A650Cp::ring_lock_ → A650Smmu::lock_
 *        → A650SmmuPageTable::lock_ → A650PtPool::lock_ */
#ifndef DAGU_GPU_A650_SMMU_H
#define DAGU_GPU_A650_SMMU_H
#include "GpuIo.h"
#include "GpuPlatformData.h"
#include "GpuTypes.h"
#include "GpuSmmu.h"
#include "A650PtPool.h"
#include "A650SmmuPageTable.h"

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
    /* P0：批量多段映射（段在 IOVA 紧邻）。一次加锁、一次 TLBI、失败整段回滚。
     * 与 GpuSmmu::MapExtentsVm 的默认实现语义相同，但把 N 段压进同一个临界区。 */
    Result MapExtentsVm(UINT32 vm, UINT64 iova, const SmmuExtent *extents,
                        UINT32 count, UINT32 writeback, UINT32 shareability) override;
    VOID UnmapVm(UINT32 vm, UINT64 iova, BYTES bytes) override;
    Result DescribeVm(UINT32 vm, UINT64 iova, UINT64 *leaf) override;
    BOOL IsSplitCb() const override { return split_cb_; }
    UINT32 AsidBits() const override { return asid_bits_; }
    /* 真机非破坏性验收：CB0.TTBR0 的 ASID 1→2→1 往返切换 + CB1 故障位复核。 */
    Result VerifyCb0Ttbr0Switch() override;

    /* ---- GAP-22 Phase 2：每进程 VM ---------------------------------------- */
    /* 建一个进程地址空间（CB0、独立根表、独立 ASID）。要求双 CB 已拆分且上下文
     * 已使能；失败时完整回滚（表还给 pt_pool_、槽位清空）。返回 vm_id >= 16。 */
    Result CreateVm(INT32 pid, const CHAR8 *comm, UINT32 *out_vm) override;
    /* 释放一个进程地址空间。顺序是硬约束：先 TLBIASID（此时页表页与 ASID 都还
     * 有效！），再逐张表还给池，最后清槽。 */
    VOID DestroyVm(UINT32 vm) override;
    /* 切 CB0.TTBR0 到该 VM 并回读比对（ASID[63:48] + PA[39:12]）。**不做 TLBIALL**。 */
    Result ActivateVm(UINT32 vm) override;
    UINT32 ActiveVm() const override { return active_cb0_vm_; }
    VOID DumpActiveFault(UINT64 fault_va) override;
    UINT32 LiveProcVmCount() const override { return live_proc_vms_; }
    UINT32 PtPoolUsedTables() const override { return pt_pool_.UsedTables(); }

    /* ---- v116：CP 环内切表（CP_SMMU_TABLE_UPDATE 0x53）需要的只读/回读接口 ----
     * 全部是 GpuSmmu 的虚函数兑现，语义与注释见 include/GpuSmmu.h。
     * 共同点：**只读**（不写任何 SMMU MMIO），因此可以在 CP 侧持有 dispatch_lock
     * 的路径上调用，也可以由诊断路径随时调用。 */
    /* vm 的完整 64 位 TTBR0 = ASID[63:48] | L1 PA[47:0]；无效 VM / 根表未建 = 0。 */
    UINT64 VmTtbr0(UINT32 vm) const override;
    /* vm 的 16 位 ASID；无效 VM = 0。 */
    UINT32 VmAsid(UINT32 vm) const override;
    /* 硬件 CB0.TTBR0 的实时回读（未 Start 时返回 0）。 */
    UINT64 ReadCbTtbr0() const override;
    /* CP 在环内切表后同步软件记录（**不写 SMMU MMIO**）：只更新 active_cb0_vm_，
     * 让 DumpActiveFault / ActiveVm() 的归因跟上硬件。 */
    VOID NoteActiveVm(UINT32 vm) override;
    /* 遥测：2 MiB 大页数 / 空 L3 回收数 / TLBIVAL·TLBIASID 发射次数。 */
    VOID SmmuStats(UINT64 *large_maps, UINT64 *l3_reclaimed,
                   UINT64 *tlbi_val, UINT64 *tlbi_asid) const override;

    /* v116：单变量 A/B 的编程入口（boot-arg 之外，host 单测/调试直接可用）。
     * 只影响**之后**新建的映射；已写入的描述符不迁移（2 MiB 与 4 KiB 混合映射
     * 是合法的，Unmap/Describe 两种都认）。 */
    VOID EnableLargePages(BOOL on);
    VOID EnableL3Reclaim(BOOL on);

    /* 硬件探针：CB1 可写性 + ASID 位宽。Start() 里自动调用；host 单测可直接调。 */
    Result ProbeCb1AndAsid();
    /* 单测入口（与上面同一个实现，名字更明确）。 */
    Result ProbeCb1ForTest() { return ProbeCb1AndAsid(); }
    /* 诊断：某 VM 的 TTBR0 编码（ASID<<48 | RootPa）。host 单测用它核对 CB1 编程值。 */
    UINT64 VmTtbr0ForTest(UINT32 vm) const;
#ifndef DAGU_GPU_KERNEL
    /* host 单测入口（不参与内核构建）：直接取某 VM 根表的某一项。共享内核子树的
     * 断言（进程表 root[1] == kernel root[1]、root[2] 各自不同）只能靠它观测 ——
     * 内核里没有“读别人页表”的需求。 */
    UINT64 VmRootEntryForTest(UINT32 vm, UINT32 index) const;
    /* 该 VM 的 ASID（诊断/断言用；不存在返回 0）。 */
    UINT32 VmAsidForTest(UINT32 vm) const;
#endif

private:
    /* ---- A650Vm：GPU 地址空间（VM）的接缝（原 smmu/A650Vm.h，Phase 3 合并）----
     * SK-03 引入这一层时它只是 A650SmmuPageTable 的纯转发；GAP-22 Phase 1 起它带上
     * 身份信息（id / ASID / context bank），因为同一个 SMMU 上现在有多个 VM：
     *   kernel_vm_  id=0  asid=2 bank=0   GPU/CP 侧流（0x0 0x400 0x1 0x401）
     *   gmu_vm_     id=1  asid=1 bank=1   GMU 侧流（0x5 0x405）
     *   proc_vms_[] id>=16 asid>=16 bank=0  每进程（每连接）一个，见 CreateVm
     *
     * **跨 bank 全局唯一 ASID** 是 GAP-22 Phase 2 的硬纪律：Phase 1 里两个 VM 都是
     * ASID 1，一旦硬件忽略 SCTLR.ASIDPNE（SMMU-500 上实测该位读回 0），CB0 与 CB1
     * 的 TLB 条目就无法区分。现在 kernel=2 / gmu=1 / 进程>=16，三者永不重叠。
     *
     * 所有 VM 共用同一个 A650PtPool（按需 chunk），但各有独立的根表 —— 这样 GMU 的
     * 映射不会出现在 GPU 的地址空间里，反之亦然；进程 VM 则通过 BindSharedL1 只
     * **共享** 内核子树（L1[1]），用户窗（L1[2..3]）各用各的。
     *
     * 所有方法都是对 A650SmmuPageTable 的逐字内联转发，引用方只有 A650Smmu 自己
     * （成员类型 + 私有接口），所以 Phase 3 把这个薄壳收进私有区，不再单独占个头。 */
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

    /* 一个进程地址空间的槽位。空 A650SmmuPageTable 只有 ~112 字节，64 槽约 8 KiB。 */
    struct ProcVmSlot {
        bool in_use = false;
        UINT32 vm_id = 0;
        UINT16 asid = 0;
        INT32 pid = 0;
        CHAR8 comm[20]{};
        A650Vm vm{};
    };

    GpuIo &io_;
    GpuPlatformData data_{};
    /* 两个地址空间的页表共用一块按需池（GAP-22 Phase 1）。 */
    A650PtPool pt_pool_{};
    A650Vm kernel_vm_{};   /* id=0 asid=2 bank=0 —— GPU/CP 侧流 */
    A650Vm gmu_vm_{};      /* id=1 asid=1 bank=1 —— GMU 侧流 */
    ProcVmSlot proc_vms_[kMaxProcVms]{};
    UINT32 next_asid_ = kFirstProcVm;   /* 单调游标（跳过活跃槽位已用的 ASID） */
    UINT32 live_proc_vms_ = 0;
    UINT32 active_cb0_vm_ = kKernelVm;  /* CB0.TTBR0 当前指向谁（用户空间侧） */

    A650Vm *ResolveVm(UINT32 vm);
    const A650Vm *ResolveVm(UINT32 vm) const;
    ProcVmSlot *FindProcSlot(UINT32 vm_id);
    const ProcVmSlot *FindProcSlot(UINT32 vm_id) const;
    /* 清空一个槽位。注意**不能**写 `slot = ProcVmSlot{}`：A650Vm 内含
     * A650SmmuPageTable，后者的拷贝赋值是 delete 的（页表不能浅拷贝，否则两张表会
     * 归还同一批页表页）。所以一律逐字段重置 + vm.Free()。 */
    static VOID ClearProcSlot(ProcVmSlot &slot);
    Result MapWithBits(UINT32 vm, UINT64 iova, UINT64 pa, BYTES bytes, UINT64 leaf_bits);
    /* v116：锁外预扩容。返回本次调用**最多**需要的新表数（上界，已按 2 MiB 段估算），
     * 调用方在拿 lock_ **之前**调它，锁内分配就退化成 O(1) 弹栈。
     * 预扩容失败不致命：锁内的 AllocTable 会如实报 MemoryFailed（与旧行为一致）。 */
    VOID PreGrowPtPool(BYTES bytes);
    /* CB(n) 的 TLBIALL + TLBSYNC（含 TLBSTATUS.SACTIVE 轮询）。**无锁**：调用方
     * 要么在 InitContext/ProgramBank 的独占路径里，要么已持有 Map/Unmap 的临界区。
     * 不要在这里取页表锁（非递归 IOLock 会自死锁）。 */
    VOID TlbiAllBank(UINT32 bank, UINT32 *status_out = nullptr);
    /* 单 ASID 的 TLBI（CB(n)+0x610 = TLBIASID）+ TLBSYNC + SACTIVE 轮询。**无锁**，
     * 调用约束与 TlbiAllBank 完全相同（调用方已在 A650Smmu::lock_ 的临界区里，
     * 或处在 InitContext/ProgramBank 那种独占路径上）。 */
    VOID TlbiAsidBank(UINT32 bank, UINT16 asid, UINT32 *status_out = nullptr);
    /* VA 级 TLBI（ARM_SMMU_CB_S1_TLBIVAL = CB+0x620，逐页写 (asid<<48)|VA[51:0]），
     * 最后**统一一次** TLBSYNC。只在"段内页数 <= kTlbiVaMaxPages"时使用，更长的
     * 区间仍然一次 TLBIASID（写 512 个寄存器比一次 ASID 失效更贵）。**无锁**，
     * 调用约束与 TlbiAllBank 完全相同。 */
    VOID TlbiVaRangeBank(UINT32 bank, UINT16 asid, UINT64 iova, BYTES bytes);
    /* TLBSYNC + TLBSTATUS.SACTIVE 轮询（前 kTlbiSpinTries 次紧循环直读，未落 0 才
     * DelayUs(10) 继续等）。**无锁**，三个 Tlbi* 系列共用。 */
    VOID TlbiSyncBank(UINT32 bank, UINT32 *status_out);
    /* 编一个 context bank 的完整 stage-1 映像（TCR2/TCR/TTBR0/TTBR1/MAIR/SCTLR）。 */
    Result ProgramBank(UINT32 bank, A650Vm &vm);
    /* 探针失败/结束时的清态：CB1.TTBR0 与 CBAR/CBA2R 归零，不留脏态。 */
    VOID ClearCb1();
    VOID ParseSplitBootArg();
    /* v116：dagu-gpu-large-pages / dagu-gpu-l3-reclaim / dagu-gpu-actlr（默认全 0 =
     * 与 v115 行为逐位一致）。 */
    VOID ParseV116BootArgs();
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
    /* ---- v116 ------------------------------------------------------------- */
    BOOL large_pages_ = false;     /* dagu-gpu-large-pages（缺省 0） */
    BOOL l3_reclaim_ = false;      /* dagu-gpu-l3-reclaim（缺省 0，且只对进程 VM） */
    UINT32 actlr_override_ = 0;    /* dagu-gpu-actlr（缺省 0 = 维持现状） */
    /* 遥测：TLBI 发射次数（SmmuStats 用；block/l3 计数按 VM 汇总页表侧计数器）。 */
    UINT64 tlbi_val_ = 0;
    UINT64 tlbi_asid_ = 0;
};

} // namespace dagu_gpu
#endif

/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* CP / ring front-end for A650 (Linux hw_init + a6xx_rb_start + a6xx_cp_init).
 * Every register and encoding here is taken from the open kernel (drivers/gpu/msm/
 * adreno_a6xx.c / a6xx_gpu.c) and cross-checked against the working tb371fc port
 * (drivers/Adreno650/NativeAdrenoRing.cpp, NativeAdrenoCpInit.cpp). */
#ifndef DAGU_GPU_A650_CP_H
#define DAGU_GPU_A650_CP_H
#include "GpuCp.h"
#include "GpuIo.h"
#include "GpuSmmu.h"

namespace dagu_gpu {

class A650Cp final : public GpuCp {
public:
    A650Cp(GpuIo &io, GpuSmmu &smmu, const GpuPlatformData &data);
    ~A650Cp() override;

    Result Init() override;        /* buffers + SMMU map + SQE + hw_init + ring + ME_INIT */
    Result RingStart() override;   /* kick CP_RB_WPTR and confirm the CP consumed it */

    /* True when CP_RB_RPTR reached CP_RB_WPTR: the CP really executed the ring. */
    BOOL Consumed() const { return consumed_; }
    UINT32 Wptr() const { return wptr_; }
    /* CP_RB_WPTR 的 GMU fenced-write 重试计数（单次诊断值）。
     * 读不到 GMU_AHB_FENCE_STATUS（GMU/AHB 失联）时为 -1；生命周期累计量见
     * WptrRetryStats()。 */
    INT32 WptrRetries() const { return wptr_retries_diag_; }
    UINT32 RptrReadback() const { return rptr_; }
    /* S-9：poisoned_ 是跨线程熔断位（提交者 / 销毁链 / 诊断都读），必须原子访问。 */
    bool IsPoisoned() const override
    {
        return __atomic_load_n(const_cast<bool *>(&poisoned_), __ATOMIC_ACQUIRE);
    }
    /* ---- GAP-22 Phase 2：每进程地址空间（VM）------------------------------
     * SubmitIbsVm 在 dispatch_lock 下把 CB0.TTBR0 切到目标 VM 再入环：
     *   - 同一 VM 连发：快路径，零 MMIO、零 TLBI（switch_count 不增）；
     *   - 跨 VM：先等上一笔 issued 的全部工作 retire，再写 TTBR0（不做 TLBIALL，
     *     每进程独立 ASID 由硬件隔离 TLB）；drain 超时/切表失败一律 fail-closed
     *     （poisoned_ = true，绝不把包发进错误的地址空间）。
     * 锁序铁律（永远从上往下）：dispatch_lock_ → ring_lock_ → A650Smmu::lock_
     *   → A650SmmuPageTable::lock_ → A650PtPool::lock_。 */
    Result SubmitIbsVm(UINT32 vm, const UINT64 *iovas, const UINT32 *bytes, UINT32 count,
                       UINT32 seq, UINT32 *fence_out) override;
    VOID QuiesceAndDetachVm(UINT32 vm) override;
    VOID VmSwitchStats(UINT64 *switches, UINT64 *drain_us_total,
                       UINT64 *drain_us_max) const override;
    /* P0 止血遥测：CP_RB_WPTR 写入 / fenced 重试 / 最终失败的生命周期计数。 */
    VOID WptrRetryStats(UINT64 *writes, UINT64 *retries, UINT64 *fails) const override;
    VOID DumpTimeoutDiag() override { RingTimeoutDiag(wptr_); }
    /* 当前 CB0.TTBR0 指向的 VM（kKernelVm = 没有连接在提交）。 */
    UINT32 ActiveVmForTest() const { return active_vm_; }
    /* ---- v116（Phase 2）：CP_SMMU_TABLE_UPDATE(0x53) 硬件环内切表 ------------
     * Cpu 模式（默认，v115b 语义 100% 不变）：跨 VM 提交先 drain（等 issued 全部
     * retire）再由 CPU 写 CB0.TTBR0；
     * Cp 模式（启动自检实证通过才启用）：跨 VM 提交**不 drain、不写 MMIO**，而是把
     * 9 词 CP_SMMU_TABLE_UPDATE 前导塞进本次提交的 PM4 包最前面，由 CP 在取新地址
     * 空间的 IB 之前自己切表（adreno_iommu.c:254-303 的 _adreno_iommu_set_pt_v2_a6xx）。
     * 收益：消除跨进程提交时 5–8 ms 的 VmDrain 同步排空停顿。 */
    VOID SetTtbrSwitchMode(TtbrSwitchMode mode) override;
    TtbrSwitchMode GetTtbrSwitchMode() const override;
    /* 实证探针：单次 CP_SMMU_TABLE_UPDATE(test_vm) → 回读 CB0.TTBR0 → 无论成败
     * 立刻 CPU 切回内核页表。仅当回读逐位等于目标 TTBR0 才返回 true。 */
    BOOL ProbeCpTableSwitch(UINT32 test_vm) override;
    VOID CpTableSwitchStats(UINT64 *cp_switches, UINT64 *cpu_switches) const override;
    /* 启动自检（幂等）：解析 dagu-gpu-ttbr（cpu/0 强制 CPU；cp/1/缺省启用探测）→
     * 建临时 VM → ProbeCpTableSwitch → 销毁临时 VM。成功才切 Cp 模式；任何一步失败
     * 都 fail-closed 维持 Cpu 模式。RingStart 里自动跑一次；发布路径若想在 per-proc
     * 隔离自检之后再确认一次，也可以直接调它。 */
    BOOL StartupTtbrProbe();
    /* 异步停滞判据（M5 补强）：issued 水位在前进、CP 却这么久一次 fence 都没写回，
     * 视为异步挂死。**这是熔断门限，不是等待时间**：正常帧的 fence 是毫秒级。 */
    static constexpr UINT64 kAsyncStallNs = 1000000000ull;
    /* M5：异步提交（dagu-gpu-async=1）、就绪态与 fence 进度。
     * FenceProgress 在 !ready_ / poisoned_ / memptrs 未分配时返回 false：
     * 调用方（显示端、BoFree 守卫）必须把它读成"未完成"，不能读成"已完成"。 */
    BOOL AsyncEnabled() const override { return async_; }
    BOOL Ready() const { return ready_; }
    BOOL FenceProgress(UINT32 *issued, UINT32 *retired) const override;
#ifndef DAGU_GPU_KERNEL
    /* host 单测辅助（**不参与内核构建**）：直接拨异步开关、伪造 CP 写回的 fence、
     * 假装 CP 已消费整条环（把 memptrs[0] 的 rptr shadow 推到 wptr_）。
     * 真机没有这些入口：真中断/轮询路径会把同样的状态真实写出来。 */
    VOID SetAsyncForTest(BOOL on) { async_ = on; }
    VOID HostWriteFenceForTest(UINT32 seq);
    VOID HostDrainRingForTest();
    /* 把 memptrs[0]（CP 写的 rptr shadow）设成任意值：越界用例用它造出"CP 回了不可能
     * 的 rptr"，验证 RingSpaceFor 是 fail-closed 而不是把越界当"环空"。 */
    VOID HostSetRptrForTest(UINT32 rptr);
    /* 环缓冲的 CPU 视图（验证 fail-closed 时槽内容一个字节都没被覆写）。 */
    UINT32 *HostRingForTest() const { return static_cast<UINT32 *>(ring_.cpu); }
    /* 拨表：> 0 = 用这个纳秒值当"现在"（0 = 恢复真实时钟）。停滞判据要跨过
     * kAsyncStallNs，host 上既没有 1 秒可等，也不该真等。 */
    VOID HostSetNowNsForTest(UINT64 now_ns) { host_now_ns_ = now_ns; }
    /* v116：Cp 模式的快路径判据（环里已排队的最新目标 VM）。 */
    UINT32 RingVmForTest() const { return ring_vm_; }
    /* 假 CP：让 RingKick 在写 WPTR 之后立刻把 memptrs[0]（CP 写的 rptr shadow）推到
     * want，等价于"CP 已经把这一包消费完"。host 没有 CP，而 ProbeCpTableSwitch 的
     * 入环等待走的是 RingKick（不是 SubmitMeInit 的双读判据）；不注入这一步，任何
     * "强制等 CP 消费"的路径在 host 上都只能超时。默认关闭。 */
    VOID SetHostAutoConsumeForTest(BOOL on) { host_auto_consume_ = on; }
#endif

private:
    struct Buffer {
        void *raw = nullptr;      /* IOMallocContiguous VA, only used to free */
        void *cpu = nullptr;      /* write-combine view the CPU writes through */
        void *map = nullptr;      /* IOMemoryMap behind cpu (kernel build only) */
        UINT64 pa = 0;
        UINT64 iova = 0;
        BYTES bytes = 0;
    };

    BOOL AllocBuffer(Buffer *b, BYTES bytes, UINT64 iova);
    VOID FreeBuffer(Buffer *b);
    Result LoadSqe();
    Result HwInit();
    Result RingProgram();
    Result SubmitMeInit();
    /* 把一段 PM4 追加到 ring、推进 wptr 并等 CP 消费。 */
    Result RingSubmit(const UINT32 *pkt, UINT32 dwords);
    /* 构造一笔 SubmitIbs 的完整 PM4 包（含切表栅栏）。**dispatch_lock_ 内、
     * EnsureVmLocked 之后**调用（那时 vm_just_switched_ 才是本次切表的真实结果）；
     * 返回词数，容量上限见 A650Submit.cpp 的 kPktWords。 */
    UINT32 BuildSubmitPacket(UINT32 *pkt, BOOL vm_fence, const UINT64 *iovas,
                             const UINT32 *bytes, UINT32 count, UINT32 seq,
                             UINT32 *scratch_seq_idx, UINT32 *fence_seq_idx);
    /* 自检：让 CP 真的写一块内存（CP_MEM_WRITE），CPU 读回校验。
     * 这一步证明的不只是"CP 会消费 ring"，而是"CP 能取指、解码、并访问内存"。 */
    Result SelfTest() override;
    /* 提交一个 fence：CP 把 seq 写进 memptrs.fence(+4)，CPU 等它出现。
     * 这是所有异步提交与 IOKit 完成通知的基础时序。 */
    Result SelfTestFence();
    Result SubmitFence(UINT32 seq);
    Result WaitFence(UINT32 seq) override;
    /* 提交若干 IB（每项 = GPU VA + 字节数），末尾跟一个 fence 并等它完成。
     * 这是 userland 的 kMethodSubmit 最终落到的地方。 */
    Result SubmitIbs(const UINT64 *iovas, const UINT32 *bytes, UINT32 count,
                     UINT32 seq, UINT32 *fence_out) override;
    Result WaitFenceTimeout(UINT32 seq, UINT64 timeout_ns) override;
    Result Timestamp(UINT64 *ticks) override;
    VOID Status(UINT64 *faults, UINT64 *suspends) override;
    /* 诊断/自测用：把一段 PM4 直接放进 ring 并等 CP 消费（不写 fence）。 */
    Result SubmitDirect(const UINT32 *pkt, UINT32 dwords) override;

    /* ---- ring 互斥（P1-7）：所有“写 ring + 推 wptr_ + 写 CP_RB_WPTR”都在锁内。
     * 客户端提交（SubmitIbs）与自检/诊断（SelfTest / SubmitDirect / SubmitFence）
     * 是并发进来的两个调用者；没有锁时两方能交错地把自己的词写进同一段环，
     * wptr_ 也会互相覆盖（少写 → CP 少执行一大段；多写 → CP 读到未写入的槽）。
     * 超时 MMIO 诊断一律在锁**外**做（见 SubmitGate），避免诊断卡总线时死锁。 */
    VOID RingLock();
    VOID RingUnlock();
    /* 提交侧的串行化（GAP-22 Phase 2）：保证「切 CB0.TTBR0」与「入环 + 推 WPTR」
     * 是一个原子步骤。IOLock 在 XNU 里**非递归**，所以它有一条硬纪律：只允许
     * "入口拿一次、出口放一次"，任何路径都不得在持锁期间再次调用带 DispatchLock
     * 的函数（SelfTest → RingSubmit → SubmitFence → RingSubmit 是**串行**的两次
     * 加锁，不是嵌套）。 */
    VOID DispatchLock();
    VOID DispatchUnlock();
    /* **调用方已持 dispatch_lock_、且未持 ring_lock_**：
     *   快路径：active_vm_ == vm → 立刻返回（零等待 / 零 MMIO / 零 TLBI）；
     *   慢路径：等 issued 水位上的全部工作 retire → smmu_.ActivateVm(vm)。
     * 任何一步失败都把 CP 锁存成 poisoned_ 并返回错误 —— 绝不写一半 TTBR0 就继续
     * 往环里塞包（那会让包在**别人的**地址空间里执行）。 */
    Result EnsureVmLocked(UINT32 vm);
    /* v116：把 9 词 CP_SMMU_TABLE_UPDATE 前导写进 pkt，返回词数（恒 9）。
     * 逐字对应 adreno_iommu.c:254-303 的 a6xx 序列：WAIT_FOR_IDLE / WAIT_FOR_ME /
     * (0x53, count=4)[ttbr0 lo, hi, contextidr, cb_num] / WAIT_FOR_ME / WAIT_FOR_IDLE。
     * （kgsl 在切表前还夹一条 perfctr SRAM init 的 TYPE4；那是"清性能计数器"的路由，
     * 与切表本身无关，A650 的 perfctr 由 hw_init 配。） */
    UINT32 BuildCpTableUpdate(UINT32 *pkt, UINT64 ttbr0) const;
    /* **dispatch_lock_ 内、前导已成功入环且 WPTR 已推出去之后**调用：把 ring_vm_ 记成
     * 新的目标 VM、清 pending、抬 cp 切表计数并同步 smmu 的软件活跃 VM。 */
    VOID CommitCpTableUpdateLocked();
    /* Cp 模式下把待发前导作为**独立包**先入环并等 CP 消费（RingSubmit 的"任意包"
     * 路径没有 prologue 可以插）。**dispatch_lock_ 内**调用。 */
    Result FlushPendingCpTableUpdateLocked();
    /* 锁内只做内存部分：搬词、推 wptr_。不碰寄存器、不等待。 */
    Result RingEnqueue(const UINT32 *pkt, UINT32 dwords, UINT32 *end_wptr);
    /* 切表栅栏（P0）：刚切完 CB0.TTBR0 时，把 CP_WAIT_FOR_IDLE(0x26) + CP_WAIT_FOR_ME(0x13)
     * 作为一个 2 词同步包先入环，让 PFP/ME 在取**新地址空间**的 IB 之前严格同步。
     * SubmitIbs 把它接在自己的 prologue 里；本函数是给 RingSubmit（自检/诊断“任意包”）
     * 用的独立同步包。**调用方已持 dispatch_lock_、未持 ring_lock_**；成功才清标志。 */
    Result EmitVmSwitchFence();
    /* 环空间判据（**持 RingLock 调用**）：够 dwords 返回 Ok，满返回 Busy，
     * 参数/缓冲区未就绪返回 Argument；rptr 越界返回 Fault（并锁存 poisoned_）。
     * 除了故障锁存之外不推进任何状态。
     * SubmitIbs 在签 seq 之前先问它：旧顺序是"先 ++gFenceSeq 再入环"，环满时序号
     * 已经被消耗，异步模式下调用方把 Busy 当瞬态重试 → 序号空转、fence 永不落地
     * （M5 红线 #1 空号死锁）。RingEnqueue 内部复用同一判据。
     * fail-closed（M5 补强）：rptr >= ring_dwords 是 CP 不可能回出的值。旧代码把它当
     * "环空"（in_ring = 0），等于用一个坏指针宣布环全空，接着就会把新包写进 CP 还没读
     * 的槽 —— 环内容一旦被踩坏就是不可恢复的 CP hang。这里锁存 poisoned_ 并返回 Fault，
     * 上层（SubmitIbs / SubmitGate）映射为 Fault + 一次锁外 RingTimeoutDiag。 */
    Result RingSpaceFor(UINT32 dwords);
    /* 写 CP_RB_WPTR 并等 CP 消费到 want。**必须**在 ring 锁内调用。
     * WPTR 写入走 GMU AHB fence 协议（与参考实现 writeWptr 同）。 */
    Result RingKick(UINT32 want);
    /* WPTR 写入：先等 fence 放开再写，写完最多重试 kFenceRetryLimit 次。 */
    Result WriteWptrFenced(UINT32 value);
    /* 超时诊断：读 CP_IB1/CP_PROTECT/CP_SCRATCH 等。**不得**在持锁期间调用。 */
    VOID RingTimeoutDiag(UINT32 want);
    /* 单调纳秒时钟：内核 mach_absolute_time → absolutetime_to_nanoseconds（与 fence 等待
     * 同一口径），host 是 steady_clock 纳秒（并支持 HostSetNowNsForTest 拨表）。 */
    UINT64 NowNs() const;
    /* 异步停滞检查/熔断：retired = CP 已写回的 fence。
     * 内部用 RingLock 保护记账状态；**调用方不得持 RingLock**（IOLock 非递归），
     * 且 LOG_ERROR/RingTimeoutDiag 的 MMIO 诊断在锁外执行。
     * 返回 true = 已停滞（本次已锁存 poisoned_），调用方必须立刻失败返回：
     * SubmitIbs 的 async_ 分支 → Timeout（**绝不 Busy**），WaitFenceTimeout 的
     * 0 超时轮询 → Fault。 */
    BOOL CheckAsyncStall(UINT32 retired);
    /* 持 RingLock 调用：推进 issued 水位（prev_issued → seq）。若本笔提交之前 GPU
     * 处于空闲态（retired >= prev_issued），立刻把异步停滞的计时起点钉在本次入环
     * 时刻 —— 否则两次提交之间空闲多久，新提交一入环就会用旧时间戳误判停滞。 */
    VOID NoteIssuedLocked(UINT32 seq);
    /* 带锁跑一次“入环 → kick → 等完成”，超时诊断在释放锁之后。 */
    Result SubmitGate(const UINT32 *pkt, UINT32 dwords,
                      UINT32 seq = 0, UINT32 ib_count = 0,
                      UINT64 ib0_iova = 0, UINT32 ib0_bytes = 0);

    GpuIo &io_;
    GpuSmmu &smmu_;
    const GpuPlatformData &data_;

    Buffer sqe_, ring_, memptrs_, scratch_;
    UINT32 wptr_ = 0;
    UINT32 rptr_ = 0;
    BOOL consumed_ = false;
    BOOL ready_ = false;
    bool poisoned_ = false;            /* 只经 __atomic_* 访问（S-9 数据竞争） */
    UINT32 poison_rejects_ = 0;
    UINT32 ring_full_logs_ = 0;
    UINT32 last_seq_ = 0;
    /* M5：最后成功"入环"的 seq（issued 水位）与异步开关。issued_seq_ 只在入环成功后
     * 以 release 步进；读者（FenceProgress / 显示端）用 acquire 读，所以"看到 issued"
     * 就一定能看到环里的包（不要求先看见 fence 落地）。 */
    UINT32 issued_seq_ = 0;
    BOOL async_ = false;
    /* 异步停滞诊断（M5 补强）：最后一次观测到 retired 前进的纳秒时间戳、那一次的 retired
     * 水位，以及"诊断只打一次"的闩。last_progress_ns_ == 0 = 当前没有计时起点（GPU
     * 空闲，或刚出现第一笔未退休提交）：必须先落时间戳，绝不能一上来就判超时。
     * 空闲（issued == 0 || retired >= issued）时**必须**清零 —— 空闲时间不是 GPU 卡死
     * 时间，否则空闲 1.48 s 后新提交一入环就被误判停滞（真机假熔断根因）。
     * 只经 RingLock 访问。 */
    UINT64 last_progress_ns_ = 0;
    UINT32 last_retire_seen_ = 0;
    bool stall_diag_done_ = false;
#ifndef DAGU_GPU_KERNEL
    UINT64 host_now_ns_ = 0;   /* host 单测拨表；内核没有这个成员 */
    BOOL host_auto_consume_ = false;   /* 见 SetHostAutoConsumeForTest */
#endif
    UINT32 last_ib_count_ = 0;
    UINT64 last_ib0_iova_ = 0;
    UINT32 last_ib0_bytes_ = 0;
    /* ring 互斥。kernel 下是 IOLock，host 测试下为 nullptr（单线程，不需要）。
     * 构造/析构对称分配/释放（见 A650Cp.cpp）。 */
    void *ring_lock_ = nullptr;
    /* GAP-22 Phase 2：提交侧串行化（切表 + 入环 + WPTR）。同一套构造/析构纪律。 */
    void *dispatch_lock_ = nullptr;
    /* CB0.TTBR0 当前指向的 VM（受 dispatch_lock_ 保护）与切换遥测。 */
    UINT32 active_vm_ = kKernelVm;
    UINT64 switch_count_ = 0;
    UINT64 drain_us_total_ = 0;
    UINT64 drain_us_max_ = 0;
    /* ---- v116：CP 环内切表 ------------------------------------------------
     * ttbr_mode_ 在发布边界之前由 StartupTtbrProbe 定下（此后不再改）；
     * ring_vm_/pending_* 全部受 dispatch_lock_ 保护。 */
    TtbrSwitchMode ttbr_mode_ = TtbrSwitchMode::Cpu;
    UINT32 ring_vm_ = kKernelVm;       /* 环里已排队的最新目标 VM（Cp 快路径判据） */
    UINT64 pending_ttbr0_ = 0;         /* Cp 模式：本笔提交要切的 64 位 TTBR0 */
    UINT32 pending_vm_ = kKernelVm;    /* pending_ttbr0_ 对应的 VM */
    bool cp_switch_pending_ = false;   /* Cp 模式：BuildSubmitPacket 要插 9 词前导 */
    UINT64 cp_table_switches_ = 0;     /* 只经 __atomic_* 递增/读取 */
    UINT64 cpu_table_switches_ = 0;
    /* WPTR 写重试计数（单次诊断值）；-1 = 读不到 GMU fence 状态。 */
    INT32 wptr_retries_diag_ = 0;
    /* P0 止血遥测：累计写入 / fenced 重试 / 最终失败次数（__atomic 递增，锁外可读）。 */
    UINT64 wptr_writes_ = 0;
    UINT64 wptr_retries_ = 0;
    UINT64 wptr_fails_ = 0;
    /* 切表栅栏：EnsureVmLocked / QuiesceAndDetachVm 刚改过 CB0.TTBR0 就置位，下一笔
     * 入环的首包必须带 CP_WAIT_FOR_IDLE + CP_WAIT_FOR_ME，入环完毕后清零。
     * 受 dispatch_lock_ 保护（读写都在该锁内）。 */
    bool vm_just_switched_ = false;
};

} // namespace dagu_gpu
#endif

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
    /* CP_RB_WPTR 的 GMU fenced-write 重试计数（只读诊断）。
     * 读不到 GMU_AHB_FENCE_STATUS（例如与 GMU 一起崩溃）时为 -1。 */
    INT32 WptrRetries() const { return wptr_retries_; }
    UINT32 RptrReadback() const { return rptr_; }
    bool IsPoisoned() const { return poisoned_; }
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
    /* 锁内只做内存部分：搬词、推 wptr_。不碰寄存器、不等待。 */
    Result RingEnqueue(const UINT32 *pkt, UINT32 dwords, UINT32 *end_wptr);
    /* 环空间判据（**持 RingLock 调用**）：够 dwords 返回 Ok，满返回 Busy，
     * 参数/缓冲区未就绪返回 Argument。只读、**不推进任何状态**。
     * SubmitIbs 在签 seq 之前先问它：旧顺序是"先 ++gFenceSeq 再入环"，环满时序号
     * 已经被消耗，异步模式下调用方把 Busy 当瞬态重试 → 序号空转、fence 永不落地
     * （M5 红线 #1 空号死锁）。RingEnqueue 内部复用同一判据。 */
    Result RingSpaceFor(UINT32 dwords) const;
    /* 写 CP_RB_WPTR 并等 CP 消费到 want。**必须**在 ring 锁内调用。
     * WPTR 写入走 GMU AHB fence 协议（与参考实现 writeWptr 同）。 */
    Result RingKick(UINT32 want);
    /* WPTR 写入：先等 fence 放开再写，写完最多重试 kFenceRetryLimit 次。 */
    Result WriteWptrFenced(UINT32 value);
    /* 超时诊断：读 CP_IB1/CP_PROTECT/CP_SCRATCH 等。**不得**在持锁期间调用。 */
    VOID RingTimeoutDiag(UINT32 want);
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
    bool poisoned_ = false;
    UINT32 poison_rejects_ = 0;
    UINT32 ring_full_logs_ = 0;
    UINT32 last_seq_ = 0;
    /* M5：最后成功"入环"的 seq（issued 水位）与异步开关。issued_seq_ 只在入环成功后
     * 以 release 步进；读者（FenceProgress / 显示端）用 acquire 读，所以"看到 issued"
     * 就一定能看到环里的包（不要求先看见 fence 落地）。 */
    UINT32 issued_seq_ = 0;
    BOOL async_ = false;
    UINT32 last_ib_count_ = 0;
    UINT64 last_ib0_iova_ = 0;
    UINT32 last_ib0_bytes_ = 0;
    /* ring 互斥。kernel 下是 IOLock，host 测试下为 nullptr（单线程，不需要）。
     * 构造/析构对称分配/释放（见 A650Cp.cpp）。 */
    void *ring_lock_ = nullptr;
    /* WPTR 写重试计数（诊断用）；-1 = 读不到 GMU fence 状态。 */
    INT32 wptr_retries_ = 0;
};

} // namespace dagu_gpu
#endif

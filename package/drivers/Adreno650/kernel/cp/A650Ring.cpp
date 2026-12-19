/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Ring 传输层：把 PM4 包写入 ring、推进 CP_RB_WPTR 并等 CP 消费（rptr shadow 追上）。
 *
 * SK-01 从 cp/A650Cp.cpp 原样搬移；M4 再加三件事（对应审计 P1-7 / P0-2）：
 *   1. `CP_RB_WPTR` 的 GMU fenced-write 重试。GMU 可以在任意时刻把 AHB 关掉
 *      （休眠前 / power collapse），此时写 WPTR 会被**静默丢弃**；参考实现
 *      NativeAdrenoRing::writeWptr 的做法是读 AHB_FENCE_STATUS、fenced 就清掉
 *      再重写，最多 200 次。寄存器偏移与清位口见 include/A650Regs.h 的 GMU 段。
 *   2. 互斥：入环 + 推 wptr_ + 写 WPTR 在 RingLock 内，超时 MMIO 诊断在锁外
 *      （SubmitGate），避免“诊断读总线卡死时还攥着锁”。
 *   3. 超时诊断补 CP_IB1_BASE/CP_IB1_REM/CP_PROTECT_STATUS/CP_SCRATCH。 */
#include "A650Cp.h"
#include "A650Layout.h"
#include "A650Pm4.h"
#include "A650Regs.h"
#include "A650IrqShared.h"
#include "debug/DebugUtil.h"
#include "debug/DebugTrace.h"

namespace dagu_gpu {

namespace {

using regs::kCpRbWptr;
using regs::kCpRbRptr;
using regs::kCpIntStatus;
using regs::kCpHwFault;
using regs::kCpProtectStatus;
using regs::kCpScratch2;
using regs::kCpIb1Base;
using regs::kCpIb1BaseHi;
using regs::kCpIb1Rem;
using regs::kCpIb2Base;
using regs::kCpIb2Rem;
using regs::kRbbmInt0Status;
using regs::kRbbmIntClearCmd;
using regs::kRbbmStatus;
using regs::kGmuAhbFenceStatus;
using regs::kGmuAhbFenceClear;
using layout::kRingBytes;

/* AHB_FENCE_STATUS 的 bit0 = “writedropped0”（GPU 把 AHB 关了，写被丢弃）。参考实现
 * 同样只读 bit0；kgsl 的判据就是 FENCE_STATUS_WRITEDROPPED0_MASK = 0x1
 * （kgsl_gmu_core.h:106）。bit1 是**另一个 AHB master** 的 dropped 位
 * （WRITEDROPPED1 = 0x2），混进来会把“别人被丢”误判成本次 WPTR 写失败。 */
constexpr UINT32 kAhbFenced        = 1u;
/* 重试上限：与参考实现 writeWptr 的 `tries == 200` 以及 kgsl
 * adreno_gmu_fenced_write 的 GMU_CORE_LONG_WAKEUP_RETRY_LIMIT = 200 对齐。
 * 每次重试前清一次 fence 并重写 WPTR，200 次已经覆盖正常情况下 GMU 重新放开 AHB
 * 的时延；间隔取 20 us（上游 GMU_CORE_WAKEUP_DELAY_US = 10，这里留一倍余量）。 */
constexpr UINT32 kFenceRetryLimit  = 200;
/* fenced 重写之间的间隔：给 GMU 一个时隙重新打开 AHB（旧代码是无延时盲读）。 */
constexpr UINT32 kFenceRetryDelayUs = 20;
/* 0xffffffff（GMU/AHB 总线失联）的短重试：4 次 x 25 us 之后立刻 fail-closed，
 * 不再像旧代码那样在这条已经死掉的窗口上硬顶满 200 次。 */
constexpr UINT32 kFenceBlindRetryLimit = 4;
constexpr UINT32 kFenceBlindDelayUs    = 25;
/* fenced 重写的总时间预算，与 200 次共同封顶：正常 GMU 放开 AHB 是微秒级，
 * 10 ms 还没放开说明 GMU 已经不响应了，继续重写只是把 CPU 钉死在这条路径上。 */
constexpr UINT64 kFenceBudgetNs = 10ull * 1000ull * 1000ull;

} // namespace

/* ---------------------------------------------------------------------------
 * 环空间判据：只读、**不推进任何状态**。持 RingLock 调用（与 RingEnqueue 同一锁域）。
 * Ok = 放得下 dwords 词；Busy = 放不下；Argument = 参数/缓冲区未就绪。
 * SubmitIbs 在签 seq **之前**先问它：旧顺序是“先签 seq 再入环”，环满时序号被白白
 * 消耗，异步模式下调用方把 Busy 当瞬态重试 → 序号空转、那个 fence 永远不会到来（红线 #1）。
 * ------------------------------------------------------------------------ */
Result A650Cp::RingSpaceFor(UINT32 dwords)
{
    if (!dwords || !ring_.cpu || !memptrs_.cpu) return Result::Argument;
    const UINT32 ring_dwords = kRingBytes / 4;
    /* 包比整条环还大：永远放不下（也说明调用方算错了）。 */
    if (dwords >= ring_dwords) return Result::Argument;
    /* 与参考实现一致：正在被消化的 AV 指针 = (wptr_ - rptr) mod size。 */
    auto *mp_r = static_cast<volatile UINT32 *>(memptrs_.cpu);
    const UINT32 rptr_now = mp_r[0];
    /* fail-closed（M5 补强）：rptr shadow 只可能是 [0, ring_dwords)。越界不是"环空"，
     * 而是环状态已不可信。旧代码用 `rptr_now < ring_dwords ? ... : 0` 把越界当环空，
     * 于是 (wptr_ - rptr) = wptr_ 被当成"在环量"或者反过来算出可写空间 —— 两种都会
     * 把新包写进 CP 还没读的槽（环内容被踩坏 = 不可恢复的 CP hang），或者干脉拒掉
     * 所有提交。这里锁存 poisoned_ 并返回 Fault：**绝不**在越界 rptr 上覆写环槽。 */
    if (rptr_now >= ring_dwords) {
        __atomic_store_n(&poisoned_, true, __ATOMIC_RELEASE);
        return Result::Fault;
    }
    const UINT32 in_ring = (wptr_ - rptr_now) & (ring_dwords - 1);
    /* 可写空间 = size - (在环量 + 1)。多留 1 词：ring 的“满”与“空”必须可区分。 */
    if (dwords + in_ring + 1 > ring_dwords) return Result::Busy;
    return Result::Ok;
}

/* ---------------------------------------------------------------------------
 * 入环：只做内存搬运 + 推进 wptr_。不碰寄存器、不等待（所以短小、可持锁）。
 * 形状与参考实现 submitWords 一致：不跨边界拆包（包比剩余空间大就直接拒绝），
 * 因为 CP 不支持一个 TYPE7 包被环尾裁成两半。
 * ------------------------------------------------------------------------ */
Result A650Cp::RingEnqueue(const UINT32 *pkt, UINT32 dwords, UINT32 *end_wptr)
{
    /* SubmitMeInit 在 ready_ 置位之前调用本函数，所以这里校验缓冲区已就绪，
     * 而不检查 ready_（SubmitGate 自己在入口校验 ready_）。 */
    if (!pkt || !dwords || !end_wptr) return Result::Argument;
    TRACE_MARK(TAG_GPU, GPU_CP, 0x32u, (UINT64)dwords);
    /* 空间判据与 SubmitIbs 的预检共用一份（见 RingSpaceFor）：两处各写一套的话，
     * “放得下”的定义迟早分叉（环尾被截包 / Busy 误报）。 */
    const Result space = RingSpaceFor(dwords);
    if (space != Result::Ok) {
        if (space == Result::Busy) {
            /* 包放不下：这不是我们该悄悄吞掉的情形（调用方永远会在 fence 之前等消费）。 */
            const UINT32 c = ++ring_full_logs_;
            if (c <= 3u || (c % 1024u) == 0u) {
                auto *mp_r = static_cast<volatile UINT32 *>(memptrs_.cpu);
                LOG_ERROR(TAG_GPU, GPU_CP, "ring full: wptr=%u rptr=%u need=%u (count=%u)\n",
                          wptr_, (UINT32)mp_r[0], dwords, c);
            }
        }
        return space;
    }
    auto *ring = static_cast<UINT32 *>(ring_.cpu);
    const UINT32 ring_dwords = kRingBytes / 4;
    for (UINT32 i = 0; i < dwords; i++) ring[(wptr_ + i) % ring_dwords] = pkt[i];
    wptr_ = (wptr_ + dwords) % ring_dwords;
    *end_wptr = wptr_;
    return Result::Ok;
}

/* ---------------------------------------------------------------------------
 * WPTR 写入（GMU fenced-write 协议）。返回 Ok 仅代表"最后一次写没有遇到 fenced"；
 * 重试到上限仍然 fenced 时返回 **Timeout**（M5 补强）：fenced 期间写是**静默丢弃**的，
 * 旧代码在这里返回 Ok，调用方就会把 issued_seq_ 抬高、把这一笔当成已经交给 CP 了；
 * 于是水位标记已发出而 CP 从未看到它，序号水位永久领先实际执行进度（异步模式下这条
 * 就是"号存了、fence 永远不来"）。fail-closed：宁可报 Timeout 也不报假 Ok。
 * ------------------------------------------------------------------------ */
Result A650Cp::WriteWptrFenced(UINT32 value)
{
    io_.Write(Window::Gpu, kCpRbWptr * 4, value);
    (void)__atomic_add_fetch(&wptr_writes_, 1ull, __ATOMIC_RELAXED);
    TRACE_MARK(TAG_GPU, GPU_CP, 0x33u, (UINT64)value);
    /* 总时间预算的起点。NowNs() 在两个构建里都是单调纳秒（内核 = mach 绝对时间，
     * host = steady_clock），所以这条判据两条路径用同一份口径。 */
    const UINT64 t0_ns = NowNs();
    UINT32 tries = 0;   /* 有效 fenced 重写次数 */
    UINT32 blind = 0;   /* 连续读到 0xffffffff 的次数（GMU/AHB 失联） */
    for (;;) {
        io_.Barrier();
        const UINT32 status = io_.Read(Window::Gmu, kGmuAhbFenceStatus * 4);
        if (status == 0xffffffffu) {
            /* 全 1 = GMU 窗口没映射好，或 GMU 已经死了。这不是 fence 语义，重写修不好；
             * 而且每次读都可能卡在总线上，所以只给 4 次短重试就放弃。 */
            if (blind < kFenceBlindRetryLimit) {
                ++blind;
                io_.DelayUs(kFenceBlindDelayUs);
                continue;
            }
            wptr_retries_diag_ = -1;
            const UINT64 fails = __atomic_add_fetch(&wptr_fails_, 1ull, __ATOMIC_RELAXED);
            if (fails <= 3ull || (fails % 64ull) == 0ull) {
                LOG_ERROR(TAG_GPU, GPU_CP,
                          "wptr %u: GMU AHB_FENCE_STATUS reads 0xffffffff after %u retries; "
                          "GMU/AHB link is gone, WPTR write dropped (fails=%llu)\n",
                          value, blind, (unsigned long long)fails);
            }
            io_.Barrier();
            return Result::Timeout;
        }
        blind = 0;
        if (!(status & kAhbFenced)) {
            wptr_retries_diag_ += (INT32)tries;
            if (tries) {
                LOG_DEBUG(TAG_GPU, GPU_CP, "wptr %u fenced-write took %u retries\n", value, tries);
            }
            io_.Barrier();
            return Result::Ok;
        }
        /* 仍在 fenced：先清 fence 位（STATUS+1 写 1，参考实现 GpuProbe.cpp:899-906），
         * 再原样重写；两次动作之间留 20 us 给 GMU 一个时隙。 */
        const BOOL over_limit = (tries >= kFenceRetryLimit);
        /* 双重上限：次数（200）与总时间（10 ms）任意一条到顶就 fail-closed。
         * 只靠次数的话，DelayUs 被实现成一个真的会睡、或总线每次读都很慢时，
         * 重试循环仍旧能把提交者钉住几十毫秒以上。 */
        const BOOL over_budget = ((NowNs() - t0_ns) >= kFenceBudgetNs);
        if (over_limit || over_budget) {
            wptr_retries_diag_ += (INT32)tries;
            const UINT64 fails = __atomic_add_fetch(&wptr_fails_, 1ull, __ATOMIC_RELAXED);
            if (fails <= 3ull || (fails % 64ull) == 0ull) {
                LOG_ERROR(TAG_GPU, GPU_CP,
                          "wptr %u still fenced after %u retries%s (status=0x%x, fails=%llu)\n",
                          value, tries, over_budget ? " / 10 ms budget" : "",
                          status, (unsigned long long)fails);
            }
            io_.Barrier();
            /* 写被 GMU 丢掉了：这一笔没交给 CP。回 Timeout 让调用方（RingKick /
             * SubmitIbs）不要抬高 issued、不要当成功（见函数头注释）。 */
            return Result::Timeout;
        }
        ++tries;
        (void)__atomic_add_fetch(&wptr_retries_, 1ull, __ATOMIC_RELAXED);
        io_.Write(Window::Gmu, kGmuAhbFenceClear * 4, 1u);
        io_.Write(Window::Gpu, kCpRbWptr * 4, value);
        io_.DelayUs(kFenceRetryDelayUs);
    }
}

/* ---------------------------------------------------------------------------
 * 切表栅栏（P0）：见 A650Cp.h 的声明。SubmitIbs 把同样两个包接在自己的 prologue
 * 里（零额外 round-trip）；本函数是 RingSubmit（自检/诊断的“任意包”路径）用的
 * 独立 2 词同步包。依据：refs/.../drivers/gpu/msm/adreno_iommu.c 的
 * _adreno_iommu_add_idle_cmds / adreno_iommu_set_apriv 在写 CP/SMMU 侧状态之前
 * 都是 cp_wait_for_idle + cp_wait_for_me：切完 CB0.TTBR0 必须让 PFP 的预取与 ME
 * 都停在旧上下文里，再用新表取指。
 * ------------------------------------------------------------------------ */
Result A650Cp::EmitVmSwitchFence()
{
    if (!vm_just_switched_) return Result::Ok;
    /* CP_WAIT_FOR_IDLE(0x26) 在前、CP_WAIT_FOR_ME(0x13) 在后，与 kgsl 的顺序一致。 */
    const UINT32 pkt[2] = { Pm4Type7(0x26u, 0), Pm4Type7(0x13u, 0) };
    const Result r = SubmitGate(pkt, 2);
    if (r == Result::Ok) vm_just_switched_ = false;
    return r;
}

/* ---------------------------------------------------------------------------
 * RingKick：把“写 WPTR + 等 CP 消费到 want”做完。**必须**持锁调用。
 * 只轮询 memptrs[0]（CP 写的 rptr shadow）：**不要**在循环里读 GPU 寄存器，
 * CP 一旦出错把 AHB 从设备挂住，读 GPU 窗口会让 CPU 自己卡死（真机就是
 * “日志定住、也不重启”）。寄存器等成功之后或超时、出锁之后再读。
 * ------------------------------------------------------------------------ */
Result A650Cp::RingKick(UINT32 want)
{
    io_.Barrier();
    const Result wr = WriteWptrFenced(want);
    if (wr != Result::Ok) return wr;
    auto *mp = static_cast<volatile UINT32 *>(memptrs_.cpu);
#ifndef DAGU_GPU_KERNEL
    /* host 单测假 CP（默认关闭）：见 A650Cp.h 的 SetHostAutoConsumeForTest。 */
    if (host_auto_consume_) mp[0] = want;
#endif
    for (UINT32 i = 0; i < kPollCount; i++) {
        if (mp[0] == want) {
            /* Clear sticky RBBM_INT_0_STATUS bits only when true GIC IRQ is NOT active.
             * When gIrqReady && !gIrqMasked, A650IrqIsr owns RBBM_INT_CLEAR_CMD(0x37);
             * clearing it here would race with and steal interrupts from the ISR. */
            UINT32 rbbm_st = 0;
            const BOOL irq_owned =
                (__atomic_load_n(&irq::gIrqReady, __ATOMIC_ACQUIRE) != 0u &&
                 __atomic_load_n(&irq::gIrqMasked, __ATOMIC_ACQUIRE) == 0u);
            if (!irq_owned) {
                rbbm_st = io_.Read(Window::Gpu, kRbbmInt0Status * 4);
                if (rbbm_st) {
                    constexpr UINT32 kNormalCompletionBits =
                        (1u << 20) | (1u << 15) | (1u << 14) | (1u << 13);
                    if (rbbm_st & ~kNormalCompletionBits) {
                        LOG_WARN(TAG_GPU, GPU_CP,
                                 "ring submit: rbbm_int=0x%x (non-completion bits set)\n",
                                 rbbm_st);
                    }
                    io_.Write(Window::Gpu, kRbbmIntClearCmd * 4, rbbm_st);
                    io_.Barrier();
                }
            }
            LOG_VERBOSE(TAG_GPU, GPU_CP,
                        "ring submit: consumed (rptr=%u polls=%u wptr_retries=%d rbbm_int=0x%x)\n",
                        want, i + 1, wptr_retries_diag_, rbbm_st);
            return Result::Ok;
        }
        io_.DelayUs(kPollDelayUs);
    }
    /* 超时：**不**在这里读诊断寄存器（可能挂总线）。返回 Timeout，由调用方
     * 在释放锁之后调 RingTimeoutDiag。 */
    return Result::Timeout;
}

/* ---------------------------------------------------------------------------
 * 超时诊断（锁外）。真机上“包不被处理”时机器往往仍健康，读状态寄存器安全；
 * 若读这里卡住，说明总线真的挂死了 —— 所以只读一轮，进循环就立刻返回。
 * ------------------------------------------------------------------------ */
VOID A650Cp::RingTimeoutDiag(UINT32 want)
{
    auto *mp = static_cast<volatile UINT32 *>(memptrs_.cpu);
    const UINT32 cp_int = io_.Read(Window::Gpu, kCpIntStatus * 4);
    const UINT32 cp_fault = io_.Read(Window::Gpu, kCpHwFault * 4);
    const UINT32 cp_protect = io_.Read(Window::Gpu, kCpProtectStatus * 4);
    const UINT32 cp_scratch = io_.Read(Window::Gpu, kCpScratch2 * 4);
    const UINT32 ib1_base_lo = io_.Read(Window::Gpu, kCpIb1Base * 4);
    const UINT32 ib1_base_hi = io_.Read(Window::Gpu, kCpIb1BaseHi * 4);
    const UINT32 ib1_rem = io_.Read(Window::Gpu, kCpIb1Rem * 4);
    const UINT32 ib2_base = io_.Read(Window::Gpu, kCpIb2Base * 4);
    const UINT32 ib2_rem = io_.Read(Window::Gpu, kCpIb2Rem * 4);
    const UINT32 wptr_reg = io_.Read(Window::Gpu, kCpRbWptr * 4);
    const UINT32 rptr_reg = io_.Read(Window::Gpu, kCpRbRptr * 4);
    const UINT32 rbbm_st = io_.Read(Window::Gpu, kRbbmInt0Status * 4);
    const UINT32 rbbm_status = io_.Read(Window::Gpu, kRbbmStatus * 4);
    /* ISR 在 CP_HW_ERROR 时抓的原子快照：超时后 0x823/0x821/0x824 已被 ISR 清零，
     * 瞬时读全 0，硬件错误分类只能看这份快照；计数用于对齐 ISR 是否曾进入。 */
    const UINT32 irq_seen = __atomic_load_n(&irq::gIrqSeen, __ATOMIC_RELAXED);
    const UINT32 irq_errs = __atomic_load_n(&irq::gIrqCpHwErrors, __ATOMIC_RELAXED);
    const UINT32 irq_hangs = __atomic_load_n(&irq::gIrqHangs, __ATOMIC_RELAXED);
    const UINT32 irq_cp_int = __atomic_load_n(&irq::gIrqCpInt, __ATOMIC_RELAXED);
    const UINT32 irq_cp_fault = __atomic_load_n(&irq::gIrqCpHwFault, __ATOMIC_RELAXED);
    const UINT32 irq_cp_protect = __atomic_load_n(&irq::gIrqCpProtect, __ATOMIC_RELAXED);
    LOG_ERROR(TAG_GPU, GPU_CP,
              "ring timeout: irq_snap seen=0x%x errs=%u hangs=%u "
              "cp_int=0x%x cp_fault=0x%x cp_protect=0x%x\n",
              irq_seen, irq_errs, irq_hangs, irq_cp_int, irq_cp_fault, irq_cp_protect);

    /* CP_SCRATCH(2) 是 fence 包前面那条 TYPE4 写的 seq：它等于本次 seq 说明 CP
     * 已经走过 IB 段、停在 fence 上（多半是 CACHE_FLUSH_TS 等内存写没回来）；
     * 它是上一次的 seq 说明 CP 卡在更早的地方（IB 取指/解码）。 */
    LOG_ERROR(TAG_GPU, GPU_CP,
              "ring timeout: want=%u mp0=%u wptr_reg=%u rptr_reg=%u scratch2=0x%x "
              "cp_int=0x%x cp_fault=0x%x cp_protect=0x%x\n",
              want, (UINT32)mp[0], wptr_reg, rptr_reg, cp_scratch,
              cp_int, cp_fault, cp_protect);
    LOG_ERROR(TAG_GPU, GPU_CP,
              "ring timeout: last_seq=%u ib_count=%u ib0=0x%llx bytes=%u\n",
              last_seq_, last_ib_count_, (unsigned long long)last_ib0_iova_, last_ib0_bytes_);
    LOG_ERROR(TAG_GPU, GPU_CP,
              "ring timeout: ib1=0x%llx rem=%u ib2=0x%x rem=%u rbbm_int=0x%x rbbm_status=0x%x\n",
              (unsigned long long)(((UINT64)ib1_base_hi << 32) | ib1_base_lo),
              ib1_rem, ib2_base, ib2_rem, rbbm_st, rbbm_status);

    /* SMMU CB0 的故障状态：判断 CP 取 IB 时是否发生了翻译/权限故障。
     * CBn_FSR 是 W1C 粘滞位，读完要清掉，否则下次会误以为还有故障。 */
    const UINT32 cb_fsr = io_.Read(Window::Smmu, 0x8058);
    const UINT32 cb_far_lo = io_.Read(Window::Smmu, 0x8060);
    const UINT32 cb_far_hi = io_.Read(Window::Smmu, 0x8064);
    const UINT32 cb_fsynr0 = io_.Read(Window::Smmu, 0x8068);
    LOG_ERROR(TAG_GPU, GPU_CP,
              "ring timeout: cb0_fsr=0x%x(TF=%u AFF=%u PF=%u EF=%u) cb0_far=0x%llx "
              "fsynr0=0x%x(IND=%u PNU=%u WNR=%u)\n",
              cb_fsr,
              (UINT32)((cb_fsr >> 1) & 1u), (UINT32)((cb_fsr >> 2) & 1u),
              (UINT32)((cb_fsr >> 3) & 1u), (UINT32)((cb_fsr >> 4) & 1u),
              (unsigned long long)(((UINT64)cb_far_hi << 32) | cb_far_lo), cb_fsynr0,
              (UINT32)((cb_fsynr0 >> 6) & 1u), (UINT32)((cb_fsynr0 >> 5) & 1u),
              (UINT32)((cb_fsynr0 >> 4) & 1u));
    /* GAP-22 Phase 2：第一时间把"CB0.TTBR0 现在到底指向谁"对质出来。
     * 切表错了（写不进 / 切晚了 / ASID 撞车）在真机上的症状与"IB 取指失败/环满"
     * 完全一样（CP 停在某处不动），唯一的区分证据就是这一行。 */
    smmu_.DumpActiveFault(((UINT64)cb_far_hi << 32) | cb_far_lo);
    io_.Write(Window::Smmu, 0x8058, 0xffffffffu);   /* FSR 是 W1C */
    /* RBBM_INT_0_STATUS(0x201) 不能用写清，唯一清位口是 RBBM_INT_CLEAR_CMD(0x37)。
     * 不在这里清，每个 fence 包带的 IRQ 位（kEventIrq）会永久粘在状态寄存器里，
     * 接上 GIC 后电平不掉 → 中断风暴（参考 GpuProbe.cpp:1006-1011）。
     * CP_INTERRUPT_STATUS(0x823) 只读，原先那行 0xffffffff 写没有先例，删掉。 */
    if (rbbm_st) io_.Write(Window::Gpu, kRbbmIntClearCmd * 4, rbbm_st);
    io_.Barrier();
}

/* ---------------------------------------------------------------------------
 * SubmitGate：带锁跑一次完整的“入环 → 等消费”，超时诊断在**释放锁之后**。
 * 锁序：RingLock → RingEnqueue → RingKick → RingUnlock → RingTimeoutDiag。
 * ------------------------------------------------------------------------ */
Result A650Cp::SubmitGate(const UINT32 *pkt, UINT32 dwords,
                          UINT32 seq, UINT32 ib_count,
                          UINT64 ib0_iova, UINT32 ib0_bytes)
{
    if (!ready_ || !pkt || !dwords) return Result::Argument;
    RingLock();
    if (__atomic_load_n(&poisoned_, __ATOMIC_ACQUIRE)) {
        const UINT32 rejects = ++poison_rejects_;
        RingUnlock();
        if (rejects <= 3u || (rejects % 1024u) == 0u) {
            LOG_ERROR(TAG_GPU, GPU_CP, "submit rejected: CP poisoned (rejects=%u)\n", rejects);
        }
        return Result::Fault;
    }
    if (seq || ib_count) {
        last_seq_ = seq;
        last_ib_count_ = ib_count;
        last_ib0_iova_ = ib0_iova;
        last_ib0_bytes_ = ib0_bytes;
    }
    UINT32 want = 0;
    Result r = RingEnqueue(pkt, dwords, &want);
    if (r == Result::Ok) {
        r = RingKick(want);
        if (r == Result::Timeout) __atomic_store_n(&poisoned_, true, __ATOMIC_RELEASE);
    } else {
        want = wptr_;
    }
    RingUnlock();
    if (r == Result::Timeout || r == Result::Fault) {
        /* 锁已放开：诊断再卡也不会把别的提交者拖死。
         * poisoned_ 已在锁内锁存（Timeout = CP 没消费；Fault = RingSpaceFor 发现 rptr
         * 越界、环内容已不可信），后续提交不会再触发重复诊断或写爆环形缓冲。 */
        RingTimeoutDiag(want);
    }
    return r;
}

/* RingSubmit：自检 / 诊断路径（SelfTest、SubmitDirect）用的入口，语义同 SubmitGate。 */
Result A650Cp::RingSubmit(const UINT32 *pkt, UINT32 dwords)
{
    /* GAP-22 Phase 2：所有"把包塞进环"的路径都要经过同一道 dispatch 门 ——
     * 自检 / 诊断 / fence 提交都不例外。它们的目标地址空间固定是内核（CB0 +
     * kernel_vm_），所以这里恒 EnsureVmLocked(kKernelVm)：
     *   - 如果 CB0 正被某个进程 VM 占着，这里会把它切回内核（一次 drain + 一次
     *     TTBR0 写）—— 这是**正确**行为：自检的输出区（scratch）在内核子树里，
     *     在别人的地址空间里根本不可见；
     *   - 平时（没有进程在提交）走快路径，零 MMIO。
     * 嵌套核查：SelfTest → RingSubmit（拿/放 dispatch）→ SelfTestFence →
     * SubmitFence → RingSubmit（再拿/放 dispatch）是**串行**两次加锁，不是嵌套；
     * SubmitGate 自身不再取 dispatch 锁。 */
    DispatchLock();
    const Result staged = EnsureVmLocked(kKernelVm);
    if (staged != Result::Ok) {
        DispatchUnlock();
        return staged;
    }
    /* v116 Cp 模式：这条路径的包是调用方给的任意 PM4，没有 prologue 可以插 9 词
     * 前导，所以先把待发的 CP_SMMU_TABLE_UPDATE 作为**独立包**发出去并等 CP 消费
     * （环顺序保证它先于下面的包执行）。Cpu 模式下这是 no-op。 */
    const Result table = FlushPendingCpTableUpdateLocked();
    if (table != Result::Ok) {
        DispatchUnlock();
        return table;
    }
    /* 切表栅栏（P0）：这条路径的包是调用方给的任意 PM4，没有 prologue 可以插，
     * 所以先单独发一个 2 词同步包（WAIT_FOR_IDLE + WAIT_FOR_ME）把 CP 钉在新表上。 */
    const Result fenced = EmitVmSwitchFence();
    if (fenced != Result::Ok) {
        DispatchUnlock();
        return fenced;
    }
    const Result r = SubmitGate(pkt, dwords);
    DispatchUnlock();
    return r;
}

Result A650Cp::RingStart()
{
    if (!ready_) return Result::Argument;
    /* Nothing queued yet: re-kick the write pointer so a later submit starts from
     * a known state, and report whether the CP is up to date. */
    /* GAP-22 Phase 2：初始化阶段（active_vm_ == kKernelVm）走快路径；保留这道
     * dispatch 门是为了守住不变量"写 WPTR 前 CB0 已在该包的地址空间上"。 */
    DispatchLock();
    const Result staged = EnsureVmLocked(kKernelVm);
    if (staged != Result::Ok) {
        DispatchUnlock();
        return staged;
    }
    RingLock();
    (void)WriteWptrFenced(wptr_);
    RingUnlock();
    /* 这里只重推 WPTR、不塞新包，所以即使刚切过表也不清 vm_just_switched_：
     * 栅栏必须由**下一笔真正带 IB 的包**来发。 */
    DispatchUnlock();
    io_.Barrier();
    const UINT32 rptr = io_.Read(Window::Gpu, kCpRbRptr * 4);
    LOG_DEBUG(TAG_GPU, GPU_CP, "ring start: wptr=%u rptr=%u wptr_retries=%d\n",
              wptr_, rptr, wptr_retries_diag_);
    const BOOL started = (rptr == wptr_);
    /* v116：启动自检 —— 只有 CP 真的跑起来（上面的 rptr 追平判据）之后才去实证
     * CP_SMMU_TABLE_UPDATE(0x53)。探测本身会建/销一个临时 VM，所以它不依赖任何
     * 用户连接或发布阶段的自检；失败一律 fail-closed 维持 Cpu 模式（旧路径 100% 保持）。
     * 发布路径若想在 per-proc 隔离自检之后再确认一次，可以直接调 StartupTtbrProbe()
     * （幂等：Cp 模式已生效时直接返回）。 */
    if (started) (void)StartupTtbrProbe();
    return started ? Result::Ok : Result::Timeout;
}

} // namespace dagu_gpu

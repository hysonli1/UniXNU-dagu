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
#include "DebugUtil/DebugUtil.h"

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

/* AHB_FENCE_STATUS 的 bit0 = “fenced”（GPU 把 AHB 关了）。参考实现同样只读 bit0。 */
constexpr UINT32 kAhbFenced        = 1u;
/* 重试上限：与参考实现 writeWptr 的 `tries == 200` 对齐。每次重试前清一次
 * fence 并重写 WPTR，所以 200 次已经覆盖了正常情况下 GMU 重新放开 AHB 的时延。 */
constexpr UINT32 kFenceRetryLimit  = 200;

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
        poisoned_ = true;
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
    for (UINT32 tries = 0;; tries++) {
        io_.Barrier();
        const UINT32 status = io_.Read(Window::Gmu, kGmuAhbFenceStatus * 4);
        /* 读回全 0/全 1 说明 GMU 窗口本身没映射好（或 GMU 已死）。这不是 fence
         * 语义，继续重写也修不好；退回“按参考实现的宽容路径”并记一次 -1。 */
        if (status == 0xffffffffu) {
            wptr_retries_ = -1;
            LOG_WARN(TAG_GPU, GPU_CP, "GMU AHB_FENCE_STATUS reads 0xffffffff; WPTR fenced-write unknown\n");
            io_.Barrier();
            return Result::Ok;
        }
        if (!(status & kAhbFenced)) {
            wptr_retries_ += (INT32)tries;
            if (tries) {
                LOG_DEBUG(TAG_GPU, GPU_CP, "wptr %u fenced-write took %u retries\n", value, tries);
            }
            io_.Barrier();
            return Result::Ok;
        }
        if (tries == kFenceRetryLimit) {
            wptr_retries_ += (INT32)tries;
            LOG_ERROR(TAG_GPU, GPU_CP, "wptr %u still fenced after %u retries (status=0x%x)\n",
                      value, kFenceRetryLimit, status);
            io_.Barrier();
            /* 写被 GMU 丢掉了：这一笔没交给 CP。回 Timeout 让调用方（RingKick /
             * SubmitIbs）不要抬高 issued、不要当成功（见函数头注释）。 */
            return Result::Timeout;
        }
        /* 先清 fence 位（STATUS+1 写 1，参考实现 GpuProbe.cpp:899-906），再原样重写。 */
        io_.Write(Window::Gmu, kGmuAhbFenceClear * 4, 1u);
        io_.Write(Window::Gpu, kCpRbWptr * 4, value);
    }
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
                        want, i + 1, wptr_retries_, rbbm_st);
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
    if (poisoned_) {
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
        if (r == Result::Timeout) poisoned_ = true;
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
    return SubmitGate(pkt, dwords);
}

Result A650Cp::RingStart()
{
    if (!ready_) return Result::Argument;
    /* Nothing queued yet: re-kick the write pointer so a later submit starts from
     * a known state, and report whether the CP is up to date. */
    RingLock();
    (void)WriteWptrFenced(wptr_);
    RingUnlock();
    io_.Barrier();
    const UINT32 rptr = io_.Read(Window::Gpu, kCpRbRptr * 4);
    LOG_DEBUG(TAG_GPU, GPU_CP, "ring start: wptr=%u rptr=%u wptr_retries=%d\n",
              wptr_, rptr, wptr_retries_);
    return rptr == wptr_ ? Result::Ok : Result::Timeout;
}

} // namespace dagu_gpu

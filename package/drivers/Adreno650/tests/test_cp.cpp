/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* CP / ring domain: async submit, WPTR fencing, in-ring table switch
 * (CP_SMMU_TABLE_UPDATE 0x53), probes and retire-queue dedup.
 *
 * Split out of the former tests/gpu_host_tests.cpp (Phase 3, pure structure move);
 * every case and assertion is unchanged.
 */
#include "test_common.h"

/* A650Submit.cpp 的纯逻辑出口（v118 `dagu-gpu-fence-sleep-us`）：不在任何头文件里，
 * 因为产品侧只有该 TU 自己用；host 单测用这两个符号钉住默认值与边界夹紧 —— 真机上
 * 写进 assert_wait_timeout() 的微秒数就是 FenceSleepUs() 的返回值。 */
namespace dagu_gpu {
UINT32 FenceSleepUsClamp(INT32 raw);
UINT32 FenceSleepUs();
}

/* CP poisoned_ latch: first RingKick timeout latches poisoned_ and calls
 * RingTimeoutDiag once; subsequent submits return Result::Fault immediately
 * without writing CP_RB_WPTR or wrapping the ring. */
static VOID A650CpPoisonLatch()
{
    struct FakeCpIo final : GpuIo {
        UINT32 last_wptr = 0;
        UINT32 wptr_writes = 0;
        UINT32 diag_reads = 0;
        Result Map(const GpuPlatformData &) override { return Result::Ok; }
        VOID Unmap() override {}
        UINT32 Read(Window w, UINT32 off) override
        {
            if (w == Window::Gpu && off == regs::kCpRbRptr * 4) return last_wptr;
            if (w == Window::Gpu && off == regs::kCpIntStatus * 4) ++diag_reads;
            if (w == Window::Gmu && off == regs::kGmuAhbFenceStatus * 4) return 0;
            return 0;
        }
        VOID Write(Window w, UINT32 off, UINT32 v) override
        {
            if (w == Window::Gpu && off == regs::kCpRbWptr * 4) {
                last_wptr = v;
                ++wptr_writes;
            }
        }
        VOID Barrier() override {}
        VOID DelayUs(UINT32) override {}
    };

    FakeCpIo io;
    MockSmmu smmu;
    GpuPlatformData data{};
    static const UINT8 kFakeSqe[16] = {
        0x01, 0x00, 0x00, 0x00,
        0x11, 0x22, 0x33, 0x44,
        0x55, 0x66, 0x77, 0x88,
        0x99, 0xaa, 0xbb, 0xcc,
    };
    data.sqe_firmware = kFakeSqe;
    data.sqe_firmware_bytes = sizeof(kFakeSqe);

    A650Cp cp(io, smmu, data);
    GpuCp &iface = cp;
    Check(cp.Init() == Result::Ok, "A650Cp::Init succeeds with fake IO");
    Check(!cp.IsPoisoned(), "CP starts unpoisoned");

    const UINT32 wptr_after_init = io.wptr_writes;
    const UINT32 diag_after_init = io.diag_reads;
    const UINT64 iova = 0x70001000ull;
    const UINT32 bytes = 64u;
    UINT32 fence_out = 0;

    /* First submit times out because nothing updates memptrs[0]; must latch poisoned_. */
    Check(iface.SubmitIbs(&iova, &bytes, 1, 7, &fence_out) == Result::Timeout,
          "first stalled SubmitIbs returns Timeout");
    Check(cp.IsPoisoned(), "CP is poisoned after first RingKick timeout");
    Check(io.wptr_writes == wptr_after_init + 1, "first stalled submit wrote WPTR once");
    Check(io.diag_reads == diag_after_init + 1, "RingTimeoutDiag ran once on first timeout");

    /* Subsequent submits must fail fast with Fault, without touching WPTR or diag. */
    const UINT32 wptr_after_hang = io.wptr_writes;
    const UINT32 diag_after_hang = io.diag_reads;
    for (UINT32 i = 0; i < 8; i++) {
        Check(iface.SubmitIbs(&iova, &bytes, 1, 8 + i, &fence_out) == Result::Fault,
              "subsequent SubmitIbs while poisoned returns Fault");
    }
    const UINT32 nop_pkt[1] = {0x70000000u};
    Check(iface.SubmitDirect(nop_pkt, 1) == Result::Fault,
          "SubmitDirect while poisoned returns Fault");
    Check(io.wptr_writes == wptr_after_hang, "poisoned CP does not write WPTR again");
    Check(io.diag_reads == diag_after_hang, "poisoned CP does not re-run RingTimeoutDiag");
}

/* ---- M5：异步提交（dagu-gpu-async）的 host 契约 --------------------------------------
 * 三个用例分别钉住三条红线：
 *   1. 异步提交真的立刻返（不调 WaitFence、不跑 RingTimeoutDiag），进度由 FenceProgress 给；
 *   2. 环满时 Busy **不消耗序号**（空号死锁），且不污染 poisoned_；
 *   3. 未 Init 的 CP 必须拒绝给出进度（false），而不是报“已完成”。 */

/* 假 IO：rptr 追上最后写入的 WPTR（Init 的 ME_INIT 存活判据），GMU AHB fence 永远“未 fence”，
 * 并统计 kCpIntStatus 的读数作为“RingTimeoutDiag 真的跑过”的判据。 */
struct ProgressCpIo final : GpuIo {
    UINT32 last_wptr = 0;
    UINT32 wptr_writes = 0;
    UINT32 diag_reads = 0;
    Result Map(const GpuPlatformData &) override { return Result::Ok; }
    VOID Unmap() override {}
    UINT32 Read(Window w, UINT32 off) override
    {
        if (w == Window::Gpu && off == regs::kCpRbRptr * 4) return last_wptr;
        if (w == Window::Gpu && off == regs::kCpIntStatus * 4) ++diag_reads;
        return 0;   /* GMU AHB_FENCE_STATUS = 0 → 永远未 fence，WPTR 写入一次成功 */
    }
    VOID Write(Window w, UINT32 off, UINT32 v) override
    {
        if (w == Window::Gpu && off == regs::kCpRbWptr * 4) {
            last_wptr = v;
            ++wptr_writes;
        }
    }
    VOID Barrier() override {}
    VOID DelayUs(UINT32) override {}
};

static VOID A650CpAsyncSubmitReturnsImmediately()
{
    ProgressCpIo io;
    MockSmmu smmu;
    GpuPlatformData data = CpTestData();
    A650Cp cp(io, smmu, data);
    GpuCp &iface = cp;
    Check(cp.Init() == Result::Ok, "async: A650Cp::Init succeeds with fake IO");
    Check(!cp.AsyncEnabled(), "async: submit mode is synchronous by default");

    const UINT32 diag_after_init = io.diag_reads;
    cp.SetAsyncForTest(true);
    Check(cp.AsyncEnabled(), "async: SetAsyncForTest turns async submit on");

    const UINT64 iova = 0x70001000ull;
    const UINT32 bytes = 64u;
    UINT32 fence_out = 0;
    const Result r = iface.SubmitIbs(&iova, &bytes, 1, 0u, &fence_out);
    Check(r == Result::Ok, "async: SubmitIbs returns Ok without waiting for the fence");
    Check(fence_out != 0u, "async: SubmitIbs still hands out a fence number");
    Check(io.diag_reads == diag_after_init, "async: async submit does not run RingTimeoutDiag");
    Check(io.wptr_writes > 0u, "async: async submit pushed CP_RB_WPTR");

    UINT32 issued = 0, retired = 0;
    Check(cp.FenceProgress(&issued, &retired), "async: FenceProgress available after submit");
    Check(issued == fence_out, "async: issued is the fence that was handed out");
    Check(retired == 0u, "async: nothing retired yet (CP has not written memptrs.fence)");
    Check(iface.WaitFenceTimeout(fence_out, 0ull) == Result::Timeout,
          "async: polling wait reports not retired yet");
    Check(cp.FenceProgress(&issued, &retired) && retired == 0u,
          "async: FenceProgress still reports not retired");

    cp.HostWriteFenceForTest(fence_out);
    Check(iface.WaitFence(fence_out) == Result::Ok,
          "async: WaitFence sees the fence once the CP writes it");
    Check(cp.FenceProgress(&issued, &retired), "async: FenceProgress available after retire");
    Check(issued == fence_out && retired == fence_out,
          "async: issued == retired after the CP wrote the fence");
    Check(!cp.IsPoisoned(), "async: a successful async submit does not poison the CP");
}

static VOID A650CpAsyncRingBusyDoesNotBurnSeq()
{
    ProgressCpIo io;
    MockSmmu smmu;
    GpuPlatformData data = CpTestData();
    A650Cp cp(io, smmu, data);
    GpuCp &iface = cp;
    Check(cp.Init() == Result::Ok, "ring busy: A650Cp::Init succeeds");
    cp.SetAsyncForTest(true);

    const UINT64 iova = 0x70001000ull;
    const UINT32 bytes = 64u;
    UINT32 fence_out = 0;
    UINT32 ok_submits = 0;
    Result r = Result::Ok;
    /* 32 KiB 环 = 8192 dwords，一次单 IB 提交占 18 词：一直提到环满为止。 */
    for (UINT32 i = 0; i < 1000u; i++) {
        r = iface.SubmitIbs(&iova, &bytes, 1, 0u, &fence_out);
        if (r != Result::Ok) break;
        ok_submits++;
    }
    Check(r == Result::Busy, "ring busy: a full ring makes SubmitIbs return Busy");
    Check(ok_submits > 100u, "ring busy: the ring really was filled by successful submits");

    UINT32 issued_before = 0, retired_before = 0;
    Check(cp.FenceProgress(&issued_before, &retired_before),
          "ring busy: FenceProgress still available while full");
    for (UINT32 i = 0; i < 4u; i++) {
        Check(iface.SubmitIbs(&iova, &bytes, 1, 0u, &fence_out) == Result::Busy,
              "ring busy: every retry while full is Busy");
    }
    UINT32 issued_after = 0, retired_after = 0;
    Check(cp.FenceProgress(&issued_after, &retired_after),
          "ring busy: FenceProgress available after the retries");
    Check(issued_after == issued_before, "ring busy: Busy does not advance the issued sequence");
    Check(!cp.IsPoisoned(), "ring busy: a full ring does not poison the CP");

    /* 腾空：让 CP 消费到 wptr_，下一次提交必须重新成功且 issued 前进（证明序号从未浪费）。 */
    cp.HostDrainRingForTest();
    const Result again = iface.SubmitIbs(&iova, &bytes, 1, 0u, &fence_out);
    Check(again == Result::Ok, "ring busy: after the CP drains the ring, submit succeeds again");
    Check(fence_out > issued_after, "ring busy: the next successful submit advances the sequence");
}

/* ---- 组 1/3：异步停滞诊断与熔断（dagu-gpu-async=1 的核心缺口）--------------------
 * 异步提交没人等 fence：CP 挂死后既没有 WaitFence 超时，也没有任何日志。契约：
 *   ① issued 前进、retired 在 kAsyncStallNs 内一动不动 → 锁存 poisoned_ + 诊断一次；
 *   ② 该次提交返回 **Timeout**（不是 Busy：Busy 会被当瞬态重试，把挂死藏起来）；
 *   ③ 之后所有提交立刻 Fault（不再写 WPTR、不再重复诊断）；
 *   ④ 首次有未退休提交只落时间戳，绝不第一笔就误判；
 *   ⑤ 纯轮询客户端（WaitFenceTimeout(seq, 0)）同样能触发熔断。 */
static VOID A650CpAsyncStallTripsBreaker()
{
    ProgressCpIo io;
    MockSmmu smmu;
    GpuPlatformData data = CpTestData();
    A650Cp cp(io, smmu, data);
    GpuCp &iface = cp;
    Check(cp.Init() == Result::Ok, "stall: A650Cp::Init succeeds with fake IO");
    Check(!cp.IsPoisoned(), "stall: CP starts unpoisoned");

    const UINT32 diag_after_init = io.diag_reads;
    cp.SetAsyncForTest(true);
    /* 拨表：停滞判据要跨过 kAsyncStallNs，host 单测不能（也不应该）真等 1 秒。 */
    cp.HostSetNowNsForTest(1000000000ull);

    const UINT64 iova = 0x70001000ull;
    const UINT32 bytes = 64u;
    UINT32 fence_out = 0;

    /* ④ 第一笔：issued 前进、retired 还是 0 —— 这是"起点"，绝不能被判成停滞。 */
    Check(iface.SubmitIbs(&iova, &bytes, 1, 0u, &fence_out) == Result::Ok,
          "stall: the first async submit succeeds");
    Check(!cp.IsPoisoned(), "stall: the first pending submit is not a stall");
    Check(io.diag_reads == diag_after_init, "stall: no RingTimeoutDiag on the first submit");

    /* 推进时间越过门限，仍然没有任何人写 memptrs.fence。 */
    cp.HostSetNowNsForTest(3000000000ull);
    const UINT32 wptr_before_trip = io.wptr_writes;
    Check(iface.SubmitIbs(&iova, &bytes, 1, 0u, &fence_out) == Result::Timeout,
          "stall: a stalled async submit returns Timeout (never Busy)");
    Check(cp.IsPoisoned(), "stall: the stalled CP is latched poisoned");
    Check(io.diag_reads == diag_after_init + 1u, "stall: RingTimeoutDiag ran exactly once");
    Check(io.wptr_writes == wptr_before_trip + 1u,
          "stall: the stalled submit still pushed CP_RB_WPTR once");

    /* ③ 熔断后：快速失败，不再碰 WPTR，也不再重复诊断。 */
    const UINT32 wptr_after_trip = io.wptr_writes;
    const UINT32 diag_after_trip = io.diag_reads;
    for (UINT32 i = 0; i < 4u; i++) {
        Check(iface.SubmitIbs(&iova, &bytes, 1, 0u, &fence_out) == Result::Fault,
              "stall: submits after the breaker trips return Fault");
    }
    Check(io.wptr_writes == wptr_after_trip, "stall: a poisoned CP does not write WPTR");
    Check(io.diag_reads == diag_after_trip, "stall: a poisoned CP does not re-run the diag");
    Check(iface.WaitFenceTimeout(fence_out, 0ull) == Result::Fault,
          "stall: a polling wait on a poisoned CP reports Fault");

    /* ⑤ 纯轮询客户端：只调 WaitFenceTimeout(seq, 0) 也必须把挂死报出来。 */
    ProgressCpIo io2;
    GpuPlatformData data2 = CpTestData();
    A650Cp cp2(io2, smmu, data2);
    GpuCp &iface2 = cp2;
    Check(cp2.Init() == Result::Ok, "stall: poll-only CP Init succeeds");
    cp2.SetAsyncForTest(true);
    cp2.HostSetNowNsForTest(1000000000ull);
    UINT32 poll_fence = 0;
    Check(iface2.SubmitIbs(&iova, &bytes, 1, 0u, &poll_fence) == Result::Ok,
          "stall: poll-only first submit succeeds");
    cp2.HostSetNowNsForTest(3000000000ull);
    Check(iface2.WaitFenceTimeout(poll_fence, 0ull) == Result::Fault,
          "stall: poll-only wait reports Fault instead of polling forever");
    Check(cp2.IsPoisoned(), "stall: poll-only wait trips the breaker");
}

/* ---- 回归：空闲时间绝不能被当成 GPU 卡死时间（真机 100% 实证的假熔断）----------
 * 真机现场：Submit #5 退休后 GPU 空闲 1.48 s（无提交）；随后 WidgetRenderer_D 发出
 * Submit #6（issued=6），在同一笔提交里 CheckAsyncStall(5) 拿 1.48 s 前的旧时间戳
 * 算出 gap > kAsyncStallNs，瞬间锁死 poisoned_，之后 backboardd 的所有提交全被
 * "CP poisoned" 拒绝，永远进不去桌面（cb0_fsr=0/rbbm_status 显示 Submit #6 在正常跑）。
 *
 * 契约：
 *   A) 空闲态（retired >= issued）调用 CheckAsyncStall 必须把计时起点清零；
 *      之后空闲 5 * kAsyncStallNs 再提交，新提交绝不能误判；
 *   B) 空闲期间没人调用 CheckAsyncStall，新提交入环时也要在锁内刷新起点；
 *   C) 真实挂死（新提交入环后 retired 一直不动 > kAsyncStallNs）仍必须熔断。 */
static VOID A650CpAsyncIdleGapNoFalseStall()
{
    const UINT64 stall_ns = A650Cp::kAsyncStallNs;
    const UINT64 iova = 0x70001000ull;
    const UINT32 bytes = 64u;

    /* ---- 场景 A：Submit #1 退休 → 调 CheckAsyncStall(1)（空闲分支）→ 空闲 5x 门限
     * → Submit #2 入环 → CheckAsyncStall(1) 必须返回 false；再超时才是真挂死。 ---- */
    {
        ProgressCpIo io;
        MockSmmu smmu;
        GpuPlatformData data = CpTestData();
        A650Cp cp(io, smmu, data);
        GpuCp &iface = cp;
        Check(cp.Init() == Result::Ok, "idle-gap A: A650Cp::Init succeeds");
        cp.SetAsyncForTest(true);
        const UINT32 diag_after_init = io.diag_reads;
        cp.HostSetNowNsForTest(1ull * stall_ns);

        UINT32 fence = 0;
        Check(iface.SubmitIbs(&iova, &bytes, 1, 0u, &fence) == Result::Ok,
              "idle-gap A: submit #1 succeeds");
        Check(fence != 0u, "idle-gap A: submit #1 gets a fence number");
        const UINT32 fence1 = fence;
        cp.HostWriteFenceForTest(fence1);   /* Submit #1 退休（retired=fence1） */

        /* 模拟真机上"退休后有人在纯轮询路径调过一次 CheckAsyncStall(1)"：
         * WaitFenceTimeout(fence1 + 1, 0) 看到 fence(fence1) < fence1+1 →
         * 走 CheckAsyncStall(fence1)。此刻 GPU 空闲（retired >= issued）→ 必须
         * 返回 false（Timeout、不中毒）
         * 并清零 last_progress_ns_。旧代码在这里把空闲时间写进起点，埋下假 gap。 */
        Check(iface.WaitFenceTimeout(fence1 + 1u, 0ull) == Result::Timeout,
              "idle-gap A: CheckAsyncStall(1) while idle returns false (Timeout)");
        Check(!cp.IsPoisoned(), "idle-gap A: idle CheckAsyncStall never poisons the CP");
        Check(io.diag_reads == diag_after_init, "idle-gap A: no diag while idle");

        /* 空闲 5 * kAsyncStallNs（期间无提交、也无人调用 CheckAsyncStall）。 */
        cp.HostSetNowNsForTest(1ull * stall_ns + 5ull * stall_ns);

        /* Submit #2 入环（prev_issued=1, retired=1 → 空闲→忙碌，起点刷新到本笔入环）：
         * 异步路径入环后立刻 CheckAsyncStall(1)，旧代码在此瞬间误判 Timeout+中毒。 */
        Check(iface.SubmitIbs(&iova, &bytes, 1, 0u, &fence) == Result::Ok,
              "idle-gap A: submit #2 after a 5x idle gap succeeds (no false stall)");
        Check(fence > fence1, "idle-gap A: submit #2 advances the fence number");
        const UINT32 fence2 = fence;
        Check(!cp.IsPoisoned(), "idle-gap A: a submit after idle does not poison the CP");
        Check(io.diag_reads == diag_after_init,
              "idle-gap A: the idle gap never triggers RingTimeoutDiag");
        UINT32 issued = 0, retired = 0;
        Check(cp.FenceProgress(&issued, &retired) && issued == fence2 && retired == fence1,
              "idle-gap A: FenceProgress shows issued=fence2 retired=fence1 after submit #2");
        Check(iface.WaitFenceTimeout(fence2, 0ull) == Result::Timeout,
              "idle-gap A: CheckAsyncStall(1) right after submit #2 returns false (Timeout)");
        Check(!cp.IsPoisoned(), "idle-gap A: still unpoisoned right after submit #2");

        /* 真实挂死：新提交入环后 retired 仍停在 1，再超过门限就必须熔断。 */
        cp.HostSetNowNsForTest(1ull * stall_ns + 5ull * stall_ns + 2ull * stall_ns);
        Check(iface.WaitFenceTimeout(fence2, 0ull) == Result::Fault,
              "idle-gap A: a real stall after the new submit still trips the breaker");
        Check(cp.IsPoisoned(), "idle-gap A: a real stall latches poisoned_");
        Check(io.diag_reads == diag_after_init + 1u,
              "idle-gap A: a real stall runs RingTimeoutDiag exactly once");
    }

    /* ---- 场景 B：#1 退休后**不调用** CheckAsyncStall 直接空闲 5x 门限 → Submit #2。
     * 入环时必须在锁内把起点刷新到"本笔入环时刻"（NoteIssuedLocked 空闲→忙碌分支）。 */
    {
        ProgressCpIo io;
        MockSmmu smmu;
        GpuPlatformData data = CpTestData();
        A650Cp cp(io, smmu, data);
        GpuCp &iface = cp;
        Check(cp.Init() == Result::Ok, "idle-gap B: A650Cp::Init succeeds");
        cp.SetAsyncForTest(true);
        const UINT32 diag_after_init = io.diag_reads;
        cp.HostSetNowNsForTest(1ull * stall_ns);

        UINT32 fence = 0;
        Check(iface.SubmitIbs(&iova, &bytes, 1, 0u, &fence) == Result::Ok,
              "idle-gap B: submit #1 succeeds");
        Check(fence != 0u, "idle-gap B: submit #1 gets a fence number");
        const UINT32 fence1 = fence;
        cp.HostWriteFenceForTest(fence1);   /* Submit #1 退休 */

        /* 关键：期间完全不调用 CheckAsyncStall，直接空闲 5 倍门限。 */
        cp.HostSetNowNsForTest(1ull * stall_ns + 5ull * stall_ns);
        Check(iface.SubmitIbs(&iova, &bytes, 1, 0u, &fence) == Result::Ok,
              "idle-gap B: submit #2 after an unobserved 5x idle gap succeeds");
        Check(fence > fence1, "idle-gap B: submit #2 advances the fence number");
        const UINT32 fence2 = fence;
        Check(!cp.IsPoisoned(), "idle-gap B: no false stall without a prior idle check");
        Check(io.diag_reads == diag_after_init,
              "idle-gap B: no RingTimeoutDiag on an idle gap");
        /* 显式再确认一次 CheckAsyncStall(fence1) 不会误判：fence(fence1) < fence2
         * 触发 CheckAsyncStall(fence1)，必须返回 false（Timeout）而不是 Fault。 */
        Check(iface.WaitFenceTimeout(fence2, 0ull) == Result::Timeout,
              "idle-gap B: CheckAsyncStall(1) after submit #2 returns false (Timeout)");
        Check(!cp.IsPoisoned(), "idle-gap B: still unpoisoned after the explicit check");

        /* 真实挂死仍必须熔断。 */
        cp.HostSetNowNsForTest(1ull * stall_ns + 5ull * stall_ns + 2ull * stall_ns);
        Check(iface.WaitFenceTimeout(fence2, 0ull) == Result::Fault,
              "idle-gap B: a real stall still trips the breaker");
        Check(cp.IsPoisoned(), "idle-gap B: a real stall latches poisoned_");
        Check(io.diag_reads == diag_after_init + 1u,
              "idle-gap B: a real stall runs RingTimeoutDiag exactly once");
    }
}

/* ---- 组 2a：rptr 越界 fail-closed --------------------------------------------------
 * 越界 rptr 不是"环空"。旧代码按 in_ring = 0 处理，接着就会把新包写进 CP 还没读的
 * 槽里（环内容被踩坏 = 不可恢复的 CP hang）。契约：返回 Fault、锁存 poisoned_、
 * wptr_ 与环槽一个字节都不动、WPTR 不写、序号不消耗、诊断只跑一次（锁外）。 */
static VOID A650CpRptrOutOfRangeFailsClosed()
{
    ProgressCpIo io;
    MockSmmu smmu;
    GpuPlatformData data = CpTestData();
    A650Cp cp(io, smmu, data);
    GpuCp &iface = cp;
    Check(cp.Init() == Result::Ok, "rptr: A650Cp::Init succeeds with fake IO");
    cp.SetAsyncForTest(true);

    UINT32 *ring = cp.HostRingForTest();
    Check(ring != nullptr, "rptr: the ring buffer view is available");
    /* 环内容快照：fail-closed 的一部分契约就是"一个槽都不许被覆写"。 */
    constexpr UINT32 kSnap = 64u;
    UINT32 before[kSnap];
    for (UINT32 i = 0; i < kSnap; i++) before[i] = ring[i];

    cp.HostSetRptrForTest(0xffffffffu);   /* CP 不可能回出的 rptr */
    const UINT32 wptr_before = cp.Wptr();
    const UINT32 wptr_writes_before = io.wptr_writes;
    const UINT32 diag_before = io.diag_reads;

    const UINT64 iova = 0x70001000ull;
    const UINT32 bytes = 64u;
    UINT32 fence_out = 0;
    const Result r = iface.SubmitIbs(&iova, &bytes, 1, 0u, &fence_out);
    Check(r != Result::Ok, "rptr: an out-of-range rptr never lets a submit succeed");
    Check(r == Result::Fault, "rptr: an out-of-range rptr is reported as Fault (fail-closed)");
    Check(cp.IsPoisoned(), "rptr: an out-of-range rptr latches poisoned_");
    Check(cp.Wptr() == wptr_before, "rptr: wptr did not advance (nothing was enqueued)");
    Check(io.wptr_writes == wptr_writes_before, "rptr: CP_RB_WPTR was not written");
    Check(fence_out == 0u, "rptr: no fence number was handed out");
    Check(io.diag_reads == diag_before + 1u, "rptr: RingTimeoutDiag ran once, out of lock");

    BOOL intact = true;
    for (UINT32 i = 0; i < kSnap; i++) {
        if (ring[i] != before[i]) intact = false;
    }
    Check(intact, "rptr: no ring slot was overwritten");

    /* 环状态已不可信：同一 CP 上后续提交立刻 Fault。 */
    Check(iface.SubmitIbs(&iova, &bytes, 1, 0u, &fence_out) == Result::Fault,
          "rptr: every later submit fails fast with Fault");
}

/* ---- 组 2b：WriteWptrFenced 持续 fenced 时不得报假 Ok -------------------------------
 * GMU fenced 期间写 CP_RB_WPTR 是**静默丢弃**的（参考实现 writeWptr 的 200 次重试就是
 * 为这个存在的）。旧代码重试到上限后 return Ok，调用方于是抬高 issued_seq_，
 * "号发出去、fence 永远不来"。契约：回 Timeout，且 issued 不前进。 */
struct FencedWptrCpIo final : GpuIo {
    UINT32 last_wptr = 0;
    UINT32 wptr_writes = 0;
    Result Map(const GpuPlatformData &) override { return Result::Ok; }
    VOID Unmap() override {}
    UINT32 Read(Window w, UINT32 off) override
    {
        if (w == Window::Gpu && off == regs::kCpRbRptr * 4) return last_wptr;
        /* GMU AHB_FENCE_STATUS 的 bit0 = fenced：永远置位 = WPTR 永远写不出去。 */
        if (w == Window::Gmu && off == regs::kGmuAhbFenceStatus * 4) return 1u;
        return 0;
    }
    VOID Write(Window w, UINT32 off, UINT32 v) override
    {
        if (w == Window::Gpu && off == regs::kCpRbWptr * 4) {
            last_wptr = v;
            ++wptr_writes;
        }
    }
    VOID Barrier() override {}
    VOID DelayUs(UINT32) override {}
};

static VOID A650CpWptrFencedFailsInsteadOfOk()
{
    FencedWptrCpIo io;
    MockSmmu smmu;
    GpuPlatformData data = CpTestData();
    A650Cp cp(io, smmu, data);
    GpuCp &iface = cp;
    /* ME_INIT 走的是直写 CP_RB_WPTR（不经 fenced 协议）+ 等 rptr，所以 Init 仍能成功。 */
    Check(cp.Init() == Result::Ok, "wptr: A650Cp::Init succeeds with fake IO");
    cp.SetAsyncForTest(true);

    UINT32 issued_before = 123, retired_before = 456;
    Check(cp.FenceProgress(&issued_before, &retired_before),
          "wptr: FenceProgress is available before the submit");
    Check(issued_before == 0u, "wptr: nothing issued right after Init");

    const UINT64 iova = 0x70001000ull;
    const UINT32 bytes = 64u;
    UINT32 fence_out = 0;
    const Result r = iface.SubmitIbs(&iova, &bytes, 1, 0u, &fence_out);
    Check(r == Result::Timeout,
          "wptr: a permanently fenced CP_RB_WPTR write makes SubmitIbs return Timeout");
    Check(!cp.IsPoisoned(), "wptr: a dropped WPTR write alone does not poison the CP");

    UINT32 issued_after = 123, retired_after = 456;
    Check(cp.FenceProgress(&issued_after, &retired_after),
          "wptr: FenceProgress is available after the failed submit");
    Check(issued_after == 0u, "wptr: the issued watermark did not advance on a dropped write");
    Check(cp.WptrRetries() > 0, "wptr: the fenced retry counter recorded the attempts");
}

/* ---- 组 4：未 Init 时的 WaitFenceTimeout 必须返回 Argument 而不是段错 -----------------
 * Turnip 会在 GPU 还没起来的窗口里就发 WaitFence；旧代码直接对 memptrs_.cpu（nullptr）
 * 做指针运算 + 解引用。 */
static VOID A650CpWaitFenceTimeoutUnready()
{
    ProgressCpIo io;
    MockSmmu smmu;
    GpuPlatformData data = CpTestData();
    A650Cp cp(io, smmu, data);
    GpuCp &iface = cp;

    Check(!cp.Ready(), "unready wait: CP is not ready before Init");
    Check(iface.WaitFenceTimeout(1, 0ull) == Result::Argument,
          "unready wait: polling wait returns Argument (no null dereference)");
    Check(iface.WaitFenceTimeout(1, 1000000000ull) == Result::Argument,
          "unready wait: blocking wait returns Argument too");
    Check(!cp.FenceProgress(nullptr, nullptr),
          "unready wait: an unready CP still reports no trustworthy progress");

    /* 没有 Init 就不该有任何副作用：准备就绪后同一接口正常工作。 */
    Check(cp.Init() == Result::Ok, "unready wait: Init still succeeds afterwards");
    Check(cp.Ready(), "unready wait: CP is ready after Init");
}

static VOID A650CpFenceProgressUnready()
{
    ProgressCpIo io;
    MockSmmu smmu;
    GpuPlatformData data = CpTestData();
    A650Cp cp(io, smmu, data);

    UINT32 issued = 123, retired = 456;
    Check(!cp.Ready(), "fence progress: CP is not ready before Init");
    Check(!cp.FenceProgress(&issued, &retired), "fence progress: an unready CP reports false");
    Check(issued == 123 && retired == 456,
          "fence progress: false must not fabricate progress");
    Check(!cp.FenceProgress(nullptr, nullptr), "fence progress: NULL outputs are tolerated");

    Check(cp.Init() == Result::Ok, "fence progress: Init succeeds");
    Check(cp.Ready(), "fence progress: CP is ready after Init");
    Check(cp.FenceProgress(&issued, &retired), "fence progress: a ready CP reports true");
    Check(issued == 0u && retired == 0u,
          "fence progress: no sequence issued or retired right after Init");
}

/* 3) 同 VM 零切表快路径：连续 20 次提交只写一次 CB0.TTBR0。 */
static VOID A650CpSameVmFastPath()
{
    Phase2CpRig rig;
    Check(rig.cp.Init() == Result::Ok, "fast path: CP init on a live SMMU");
    rig.cp.SetAsyncForTest(true);

    UINT32 vmA = 0;
    Check(rig.smmu.CreateVm(21, "fastpath", &vmA) == Result::Ok, "fast path: vm created");

    /* 计数基线取在"Init 已经把内核 TTBR0 写进去"之后。 */
    const UINT32 cb0_ttbr0_lo = SmmuCbOffset(kSmmuCbGpu) + kCbTtbr0Lo;
    const UINT32 ttbr0_writes_before = rig.io.CountWrites(Window::Smmu, cb0_ttbr0_lo);

    const UINT64 iova = 0x70001000ull;
    const UINT32 bytes = 64u;
    UINT32 fence = 0;
    for (UINT32 i = 0; i < 20u; i++) {
        const Result r = rig.cp.SubmitIbsVm(vmA, &iova, &bytes, 1u, 0u, &fence);
        Check(r == Result::Ok, "fast path: every submit to the same VM succeeds");
        /* 立刻让 fence 退休，避免异步停滞判据跨过 1 s 门限（host 上是真实时钟）。 */
        rig.cp.HostWriteFenceForTest(fence);
    }
    Check(rig.io.CountWrites(Window::Smmu, cb0_ttbr0_lo) == ttbr0_writes_before + 1u,
          "fast path: 20 submits to one VM write CB0.TTBR0 exactly once");

    UINT64 switches = 0, drain_total = 0, drain_max = 0;
    rig.cp.VmSwitchStats(&switches, &drain_total, &drain_max);
    Check(switches == 1ull, "fast path: VmSwitchStats reports exactly one switch");
    Check(rig.cp.ActiveVmForTest() == vmA, "fast path: the active VM stayed on A");
    Check(rig.smmu.ActiveVm() == vmA, "fast path: the SMMU agrees on the active VM");
    rig.cp.QuiesceAndDetachVm(vmA);
    rig.smmu.DestroyVm(vmA);
}

/* 4) 跨 VM 切表：kernel→A→B→A 共 3 次，且每次切表前上一笔 fence 都已退休。 */
static VOID A650CpCrossVmSwitching()
{
    Phase2CpRig rig;
    Check(rig.cp.Init() == Result::Ok, "cross vm: CP init");
    rig.cp.SetAsyncForTest(true);

    UINT32 vmA = 0, vmB = 0;
    Check(rig.smmu.CreateVm(31, "A", &vmA) == Result::Ok, "cross vm: vm A created");
    Check(rig.smmu.CreateVm(32, "B", &vmB) == Result::Ok, "cross vm: vm B created");

    const UINT64 iova = 0x70001000ull;
    const UINT32 bytes = 64u;
    const UINT32 cb0_ttbr0_lo = SmmuCbOffset(kSmmuCbGpu) + kCbTtbr0Lo;
    const UINT32 base = rig.io.CountWrites(Window::Smmu, cb0_ttbr0_lo);
    UINT32 fence = 0;

    const UINT32 order[3] = {vmA, vmB, vmA};
    for (UINT32 i = 0; i < 3u; i++) {
        const Result r = rig.cp.SubmitIbsVm(order[i], &iova, &bytes, 1u, 0u, &fence);
        Check(r == Result::Ok, "cross vm: submit succeeds after the previous work retired");
        /* 关键：把上一笔 fence 写回，保证下一次 EnsureVmLocked 的 drain 立刻满足。
         * 若实现没有等 fence 就切表，r == Ok 也不会暴露 —— 但 T5 用"不退休"的形态
         * 钉住了 fail-closed 那一侧。 */
        rig.cp.HostWriteFenceForTest(fence);
        Check(rig.cp.ActiveVmForTest() == order[i], "cross vm: the active VM follows the submit");
    }
    UINT64 switches = 0, drain_total = 0, drain_max = 0;
    rig.cp.VmSwitchStats(&switches, &drain_total, &drain_max);
    Check(switches == 3ull, "cross vm: kernel->A->B->A is exactly 3 switches");
    Check(rig.io.CountWrites(Window::Smmu, cb0_ttbr0_lo) == base + 3u,
          "cross vm: every switch really wrote CB0.TTBR0 once");
    Check(rig.smmu.ActiveVm() == vmA, "cross vm: SMMU active VM is A at the end");

    rig.cp.QuiesceAndDetachVm(vmA);
    rig.smmu.DestroyVm(vmA);
    rig.smmu.DestroyVm(vmB);
}

/* 5) Drain 超时 fail-closed：上一笔没退休就跨 VM → Timeout + poisoned，
 *    **且绝不把新 VM 的 TTBR0 写进 CB0**（否则包会在错误的地址空间里执行）。 */
static VOID A650CpDrainTimeoutFailClosed()
{
    Phase2CpRig rig;
    Check(rig.cp.Init() == Result::Ok, "drain timeout: CP init");
    rig.cp.SetAsyncForTest(true);

    UINT32 vmA = 0, vmB = 0;
    Check(rig.smmu.CreateVm(41, "A", &vmA) == Result::Ok, "drain timeout: vm A created");
    Check(rig.smmu.CreateVm(42, "B", &vmB) == Result::Ok, "drain timeout: vm B created");

    const UINT64 iova = 0x70001000ull;
    const UINT32 bytes = 64u;
    UINT32 fence = 0;
    Check(rig.cp.SubmitIbsVm(vmA, &iova, &bytes, 1u, 0u, &fence) == Result::Ok,
          "drain timeout: the first submit (to A) goes out");
    Check(!rig.cp.IsPoisoned(), "drain timeout: CP is healthy before the bad switch");

    const UINT64 ttbr0_b = rig.smmu.VmTtbr0ForTest(vmB);
    const UINT32 cb0_ttbr0_lo = SmmuCbOffset(kSmmuCbGpu) + kCbTtbr0Lo;
    const UINT32 cb0_ttbr0_hi = SmmuCbOffset(kSmmuCbGpu) + kCbTtbr0Hi;

    /* **不**退休 A 的 fence，直接跨到 B：drain 必然超时。 */
    const Result r = rig.cp.SubmitIbsVm(vmB, &iova, &bytes, 1u, 0u, &fence);
    Check(r == Result::Timeout, "drain timeout: the cross-VM submit fails with Timeout");
    Check(rig.cp.IsPoisoned(), "drain timeout: the CP is latched into poisoned state");
    Check(!rig.io.WasWritten(Window::Smmu, cb0_ttbr0_lo, (UINT32)ttbr0_b) &&
              !rig.io.WasWritten(Window::Smmu, cb0_ttbr0_hi, (UINT32)(ttbr0_b >> 32)),
          "drain timeout: CB0.TTBR0 was NEVER overwritten with the new VM's root");
    Check(rig.cp.ActiveVmForTest() == vmA,
          "drain timeout: the active VM stays on A (no half-switch)");
}

/* 8) QuiesceAndDetachVm：把 CB0 从该 VM 上安全切离，DestroyVm 之后不留悬空 TTBR0。 */
static VOID A650CpQuiesceDetach()
{
    Phase2CpRig rig;
    Check(rig.cp.Init() == Result::Ok, "detach: CP init");
    rig.cp.SetAsyncForTest(true);

    UINT32 vmA = 0;
    Check(rig.smmu.CreateVm(71, "detach", &vmA) == Result::Ok, "detach: vm created");
    const UINT64 iova = 0x70001000ull;
    const UINT32 bytes = 64u;
    UINT32 fence = 0;
    Check(rig.cp.SubmitIbsVm(vmA, &iova, &bytes, 1u, 0u, &fence) == Result::Ok,
          "detach: submit to the VM");
    rig.cp.HostWriteFenceForTest(fence);
    Check(rig.cp.ActiveVmForTest() == vmA, "detach: CB0 is on the process VM");

    rig.cp.QuiesceAndDetachVm(vmA);
    const UINT32 cb0 = SmmuCbOffset(kSmmuCbGpu);
    const UINT64 ttbr0_rb = ((UINT64)rig.io.Value(Window::Smmu, cb0 + kCbTtbr0Hi) << 32) |
                            (UINT64)rig.io.Value(Window::Smmu, cb0 + kCbTtbr0Lo);
    Check(ttbr0_rb == rig.smmu.VmTtbr0ForTest(kKernelVm),
          "detach: CB0.TTBR0 is back on kernel_vm_ (same ASID, same root)");
    Check(rig.cp.ActiveVmForTest() == kKernelVm, "detach: the CP reports the kernel VM");
    Check(rig.smmu.ActiveVm() == kKernelVm, "detach: the SMMU reports the kernel VM");

    rig.smmu.DestroyVm(vmA);
    const UINT64 ttbr0_after = ((UINT64)rig.io.Value(Window::Smmu, cb0 + kCbTtbr0Hi) << 32) |
                               (UINT64)rig.io.Value(Window::Smmu, cb0 + kCbTtbr0Lo);
    Check(ttbr0_after == rig.smmu.VmTtbr0ForTest(kKernelVm),
          "detach: destroying the VM leaves no dangling TTBR0");
    Check(rig.smmu.LiveProcVmCount() == 0u, "detach: no live VM left");
}

/* 12) WriteWptrFenced：GMU/AHB 失联（A_FENCE_STATUS 读回 0xffffffff）时只给
 *     1 次探测 + 4 次短重试就 fail-closed —— 每次读都可能卡总线，不能当 fence
 *     语义无限重写。失败要记进 WptrRetryStats().fails，且不 poison 整个 CP。 */
struct GmuLostCpIo final : GpuIo {
    UINT32 last_wptr = 0;
    UINT32 wptr_writes = 0;
    UINT32 fence_status_reads = 0;
    Result Map(const GpuPlatformData &) override { return Result::Ok; }
    VOID Unmap() override {}
    UINT32 Read(Window w, UINT32 off) override
    {
        if (w == Window::Gpu && off == regs::kCpRbRptr * 4) return last_wptr;
        /* 全 1 = GMU 窗口没映射好/已经死了。 */
        if (w == Window::Gmu && off == regs::kGmuAhbFenceStatus * 4) {
            ++fence_status_reads;
            return 0xffffffffu;
        }
        return 0;
    }
    VOID Write(Window w, UINT32 off, UINT32 v) override
    {
        if (w == Window::Gpu && off == regs::kCpRbWptr * 4) {
            last_wptr = v;
            ++wptr_writes;
        }
    }
    VOID Barrier() override {}
    VOID DelayUs(UINT32) override {}
};

static VOID A650CpWptrGmuLostFailsClosed()
{
    GmuLostCpIo io;
    MockSmmu smmu;
    GpuPlatformData data = CpTestData();
    A650Cp cp(io, smmu, data);
    GpuCp &iface = cp;
    Check(cp.Init() == Result::Ok, "gmu lost: CP init succeeds on the fake IO");
    cp.SetAsyncForTest(true);

    UINT64 writes0 = 0, retries0 = 0, fails0 = 0;
    cp.WptrRetryStats(&writes0, &retries0, &fails0);
    const UINT32 reads0 = io.fence_status_reads;
    const UINT32 wptr0 = io.wptr_writes;

    const UINT64 iova = 0x70001000ull;
    const UINT32 bytes = 64u;
    UINT32 fence = 0;
    Check(iface.SubmitIbs(&iova, &bytes, 1u, 0u, &fence) == Result::Timeout,
          "gmu lost: a dead GMU/AHB link makes the submit fail closed with Timeout");
    Check(io.fence_status_reads - reads0 == 5u,
          "gmu lost: exactly one probe plus four blind retries (1 + 4)");
    Check(io.wptr_writes == wptr0 + 1u,
          "gmu lost: the WPTR write itself is attempted once and then dropped");

    UINT64 writes1 = 0, retries1 = 0, fails1 = 0;
    cp.WptrRetryStats(&writes1, &retries1, &fails1);
    Check(fails1 == fails0 + 1ull, "gmu lost: WptrRetryStats().fails counts exactly one");
    Check(retries1 == retries0, "gmu lost: the blind path is not a fenced retry");
    Check(writes1 == writes0 + 1ull, "gmu lost: the write counter still advances");
    Check(!cp.IsPoisoned(), "gmu lost: one dropped WPTR write does not poison the CP");
    Check(cp.WptrRetries() == -1, "gmu lost: the per-call diag reads -1 (link gone)");
}

/* 13) 切表栅栏：CB0.TTBR0 刚被写过之后的首个包必须以
 *     CP_WAIT_FOR_IDLE(0x26) + CP_WAIT_FOR_ME(0x13) 开头；同 VM 的续包不得再插 0x26。 */
static VOID A650CpVmSwitchFence()
{
    Phase2CpRig rig;
    Check(rig.cp.Init() == Result::Ok, "vm fence: CP init on a live SMMU");
    rig.cp.SetAsyncForTest(true);

    UINT32 vmA = 0;
    Check(rig.smmu.CreateVm(91, "fence", &vmA) == Result::Ok, "vm fence: vm created");
    UINT32 *const ring = rig.cp.HostRingForTest();
    Check(ring != nullptr, "vm fence: the ring has a CPU view");

    const UINT64 iova = 0x70001000ull;
    const UINT32 bytes = 64u;
    UINT32 fence = 0;
    const UINT32 idle_hdr = Pm4Type7(0x26u, 0);
    const UINT32 me_hdr = Pm4Type7(0x13u, 0);

    const UINT32 start = rig.cp.Wptr();
    Check(rig.cp.SubmitIbsVm(vmA, &iova, &bytes, 1u, 0u, &fence) == Result::Ok,
          "vm fence: the first submit after the switch goes out");
    UINT32 end = rig.cp.Wptr();
    Check(end > start, "vm fence: the switched packet does not wrap the ring");
    if (end > start) {
        Check(ring[start] == idle_hdr,
              "vm fence: the first packet starts with CP_WAIT_FOR_IDLE(0x26)");
        Check(ring[start + 1u] == me_hdr,
              "vm fence: CP_WAIT_FOR_ME(0x13) follows it (kgsl order)");
        UINT32 idle_count = 0;
        for (UINT32 i = start; i < end; ++i) {
            if (ring[i] == idle_hdr) ++idle_count;
        }
        Check(idle_count == 1u, "vm fence: the switch fence appears exactly once");
    }
    rig.cp.HostWriteFenceForTest(fence);

    /* 同 VM 续包：快路径不切表 ⇒ 只保留 CP_WAIT_FOR_ME，没有多余 0x26。 */
    const UINT32 start2 = rig.cp.Wptr();
    Check(rig.cp.SubmitIbsVm(vmA, &iova, &bytes, 1u, 0u, &fence) == Result::Ok,
          "vm fence: the same-VM continuation submit goes out");
    end = rig.cp.Wptr();
    Check(end > start2, "vm fence: the continuation packet does not wrap the ring");
    if (end > start2) {
        Check(ring[start2] == me_hdr,
              "vm fence: the continuation packet starts with CP_WAIT_FOR_ME");
        UINT32 idle_count = 0;
        for (UINT32 i = start2; i < end; ++i) {
            if (ring[i] == idle_hdr) ++idle_count;
        }
        Check(idle_count == 0u,
              "vm fence: the same-VM continuation carries no extra CP_WAIT_FOR_IDLE");
    }
    rig.cp.HostWriteFenceForTest(fence);

    rig.cp.QuiesceAndDetachVm(vmA);
    rig.smmu.DestroyVm(vmA);
}

/* ======================================================================== *
 * v116（GPU Phase 2）联调契约：CP_SMMU_TABLE_UPDATE 环内切表 + SMMU 只读编码
 * ======================================================================== */

/* 统计环切片里出现了几次某个词（真机包都是数据+头混合，只有精确计数能区分
 * "前导存在"与"数据里恰好等于某个头"）。 */
static UINT32 CountRingWord(const UINT32 *ring, UINT32 begin, UINT32 end, UINT32 value)
{
    UINT32 n = 0;
    for (UINT32 i = begin; i < end; ++i) {
        if (ring[i] == value) ++n;
    }
    return n;
}

/* 2) Cp 模式联调：环内 9 词前导的形状 / 同 VM 零前导 / 切回内核表 / 强制 CPU 回切 /
 *    计数。host 没有 PE 也没有真 SMMU 切表包，所以模式在这里显式拨到 Cp
 *    （StartupTtbrProbe 在 host 恒 false，见 A650Cp.cpp:999-1002）。 */
static VOID A650CpInRingTableSwitch()
{
    Phase2CpRig rig;
    Check(rig.cp.Init() == Result::Ok, "v116 cp: CP init on a live split SMMU");
    rig.cp.SetAsyncForTest(true);

    UINT32 vmA = 0, vmB = 0;
    Check(rig.smmu.CreateVm(61, "cp-A", &vmA) == Result::Ok, "v116 cp: VM A created");
    Check(rig.smmu.CreateVm(62, "cp-B", &vmB) == Result::Ok, "v116 cp: VM B created");
    const UINT64 ttbrA = rig.smmu.VmTtbr0(vmA);
    const UINT64 ttbrB = rig.smmu.VmTtbr0(vmB);
    const UINT64 ttbrK = rig.smmu.VmTtbr0(kKernelVm);

    rig.cp.SetTtbrSwitchMode(GpuCp::TtbrSwitchMode::Cp);
    Check(rig.cp.GetTtbrSwitchMode() == GpuCp::TtbrSwitchMode::Cp,
          "v116 cp: the CP table-switch mode is armed");

    UINT32 *const ring = rig.cp.HostRingForTest();
    Check(ring != nullptr, "v116 cp: the ring has a CPU view");
    const UINT32 idle = Pm4Type7(0x26u, 0);
    const UINT32 me = Pm4Type7(0x13u, 0);
    const UINT32 update = Pm4Type7(0x53u, 4);
    const UINT32 evwrite = Pm4Type7(kCpEventWrite, 1);
    const UINT64 iova = 0x70001000ull;
    const UINT32 bytes = 64u;
    UINT32 fence = 0;

    const UINT32 cb0_lo = SmmuCbOffset(kSmmuCbGpu) + kCbTtbr0Lo;
    const UINT32 ttbr0_writes0 = rig.io.CountWrites(Window::Smmu, cb0_lo);
    UINT64 cp0 = 0, cpu0 = 0;
    rig.cp.CpTableSwitchStats(&cp0, &cpu0);

    /* ① 跨 VM（kernel -> A）：9 词前导 + IB 包自己只剩 WAIT_FOR_ME。 */
    const UINT32 s1 = rig.cp.Wptr();
    Check(rig.cp.SubmitIbsVm(vmA, &iova, &bytes, 1u, 0u, &fence) == Result::Ok,
          "v116 cp: the first cross-VM submit goes out");
    const UINT32 e1 = rig.cp.Wptr();
    Check(e1 - s1 >= 9u, "v116 cp: the packet carries the full 9-word prologue");
    if (e1 - s1 >= 9u) {
        Check(ring[s1 + 0] == idle, "v116 cp: prologue[0] is CP_WAIT_FOR_IDLE(0x26)");
        Check(ring[s1 + 1] == me, "v116 cp: prologue[1] is CP_WAIT_FOR_ME(0x13)");
        Check(ring[s1 + 2] == update, "v116 cp: prologue[2] is CP_SMMU_TABLE_UPDATE(0x53,4)");
        Check(ring[s1 + 3] == (UINT32)(ttbrA & 0xffffffffull) &&
                  ring[s1 + 4] == (UINT32)(ttbrA >> 32),
              "v116 cp: prologue[3..4] carry the target TTBR0 (lo/hi incl. ASID)");
        Check(ring[s1 + 5] == 0u && ring[s1 + 6] == 0u,
              "v116 cp: contextidr and cb_num are zero (ASID lives in TTBR0)");
        Check(ring[s1 + 7] == me && ring[s1 + 8] == idle,
              "v116 cp: the prologue is closed by WAIT_FOR_ME + WAIT_FOR_IDLE");
        Check(ring[s1 + 9] == me,
              "v116 cp: the IB packet keeps its own WAIT_FOR_ME (prologue replaced the 2-word fence)");
        Check(ring[s1 + 10] == evwrite, "v116 cp: the IB prologue's event writes follow");
        Check(CountRingWord(ring, s1, e1, update) == 1u,
              "v116 cp: exactly one CP_SMMU_TABLE_UPDATE per cross-VM packet");
        Check(CountRingWord(ring, s1 + 9u, e1, idle) == 0u,
              "v116 cp: no second WAIT_FOR_IDLE after the prologue");
    }
    Check(rig.cp.RingVmForTest() == vmA, "v116 cp: the ring records A as the queued target VM");
    Check(rig.smmu.ActiveVm() == vmA, "v116 cp: the SMMU's software active VM follows the CP");
    Check(rig.io.CountWrites(Window::Smmu, cb0_lo) == ttbr0_writes0,
          "v116 cp: a CP table switch performs zero CPU TTBR0 writes");
    rig.cp.HostWriteFenceForTest(fence);
    UINT64 cp1 = 0, cpu1 = 0;
    rig.cp.CpTableSwitchStats(&cp1, &cpu1);
    Check(cp1 == cp0 + 1ull, "v116 cp: CpTableSwitchStats counts the CP switch");
    Check(cpu1 == cpu0, "v116 cp: no CPU switch was counted");

    /* ② 同 VM 续包：零前导、零 0x53、零 0x26。 */
    const UINT32 s2 = rig.cp.Wptr();
    Check(rig.cp.SubmitIbsVm(vmA, &iova, &bytes, 1u, 0u, &fence) == Result::Ok,
          "v116 cp: the same-VM continuation goes out");
    const UINT32 e2 = rig.cp.Wptr();
    Check(rig.cp.RingVmForTest() == vmA,
          "v116 cp: a same-VM submit leaves the queued target unchanged");
    if (e2 > s2) {
        Check(ring[s2] == me, "v116 cp: the continuation starts with WAIT_FOR_ME");
        Check(CountRingWord(ring, s2, e2, update) == 0u,
              "v116 cp: the same-VM continuation carries no CP_SMMU_TABLE_UPDATE");
        Check(CountRingWord(ring, s2, e2, idle) == 0u,
              "v116 cp: the same-VM continuation carries no WAIT_FOR_IDLE");
    }
    rig.cp.HostWriteFenceForTest(fence);
    rig.cp.CpTableSwitchStats(&cp1, &cpu1);
    Check(cp1 == cp0 + 1ull, "v116 cp: the same-VM fast path does not bump the CP switch count");

    /* ③ 跨到 B：新前导 + B 的 TTBR0。 */
    const UINT32 s3 = rig.cp.Wptr();
    Check(rig.cp.SubmitIbsVm(vmB, &iova, &bytes, 1u, 0u, &fence) == Result::Ok,
          "v116 cp: the cross-VM submit to B goes out");
    const UINT32 e3 = rig.cp.Wptr();
    if (e3 - s3 >= 9u) {
        Check(ring[s3 + 2] == update && ring[s3 + 3] == (UINT32)(ttbrB & 0xffffffffull) &&
                  ring[s3 + 4] == (UINT32)(ttbrB >> 32),
              "v116 cp: the second cross-VM packet switches to B's TTBR0");
    }
    Check(rig.cp.RingVmForTest() == vmB, "v116 cp: the ring target VM is now B");
    rig.cp.HostWriteFenceForTest(fence);
    rig.cp.CpTableSwitchStats(&cp1, &cpu1);
    Check(cp1 == cp0 + 2ull, "v116 cp: A -> B is a second CP switch");

    /* ④ 切回 kernel VM 也带前导（ring_vm_ 是判据，不是 active_vm_）。 */
    const UINT32 s4 = rig.cp.Wptr();
    Check(rig.cp.SubmitIbsVm(kKernelVm, &iova, &bytes, 1u, 0u, &fence) == Result::Ok,
          "v116 cp: the submit back to the kernel VM goes out");
    const UINT32 e4 = rig.cp.Wptr();
    if (e4 - s4 >= 9u) {
        Check(ring[s4 + 2] == update && ring[s4 + 3] == (UINT32)(ttbrK & 0xffffffffull) &&
                  ring[s4 + 4] == (UINT32)(ttbrK >> 32),
              "v116 cp: switching back to the kernel VM emits the prologue with its TTBR0");
    }
    Check(rig.cp.RingVmForTest() == kKernelVm, "v116 cp: the ring target is the kernel VM again");
    rig.cp.HostWriteFenceForTest(fence);
    rig.cp.CpTableSwitchStats(&cp1, &cpu1);
    Check(cp1 == cp0 + 3ull, "v116 cp: B -> kernel is the third CP switch");

    /* ⑤ QuiesceAndDetachVm 在 Cp 模式下**必须**用 CPU MMIO 回切内核表（没有"往环里再送
     *    一个切表包"这条路：正要关这条连接，且只有 CPU 写与"硬件此刻空闲"同步）。 */
    Check(rig.cp.SubmitIbsVm(vmA, &iova, &bytes, 1u, 0u, &fence) == Result::Ok,
          "v116 cp: re-enter A before detaching it");
    rig.cp.HostWriteFenceForTest(fence);
    Check(rig.cp.RingVmForTest() == vmA, "v116 cp: A is the queued target before the detach");
    rig.cp.QuiesceAndDetachVm(vmA);
    Check(rig.smmu.ReadCbTtbr0() == ttbrK,
          "v116 cp: QuiesceAndDetachVm forces CB0.TTBR0 back to the kernel table via CPU MMIO");
    Check(rig.cp.ActiveVmForTest() == kKernelVm && rig.cp.RingVmForTest() == kKernelVm,
          "v116 cp: the detach clears both the CPU and the ring view");
    Check(rig.cp.GetTtbrSwitchMode() == GpuCp::TtbrSwitchMode::Cp,
          "v116 cp: detaching a VM does not change the switch mode");
    Check(!rig.cp.IsPoisoned(), "v116 cp: the CP stayed healthy through the whole sequence");
    rig.cp.CpTableSwitchStats(&cp1, &cpu1);
    Check(cpu1 == cpu0 + 1ull,
          "v116 cp: the detach is counted as exactly one CPU switch (5th CP switch also counted)");
    Check(cp1 == cp0 + 4ull, "v116 cp: only the in-ring switches bump the CP counter");

    rig.smmu.DestroyVm(vmA);
    rig.smmu.DestroyVm(vmB);
}

/* 3) 实证探针：正向（假硬件回写 CB0.TTBR0 -> true，且无论成败都切回内核表）与反向
 *    fail-closed（CP 静默丢弃 0x53、回读停在旧表 -> false，停在 Cpu、不污染引擎）。 */
static VOID A650CpTableSwitchProbe()
{
    const UINT32 idle = Pm4Type7(0x26u, 0);
    const UINT32 me = Pm4Type7(0x13u, 0);
    const UINT32 update = Pm4Type7(0x53u, 4);

    /* ---- 正向 ---- */
    {
        Phase2CpRig rig;
        Check(rig.cp.Init() == Result::Ok, "v116 probe: CP init");
        UINT32 vm = 0;
        Check(rig.smmu.CreateVm(0, "ttbr-probe", &vm) == Result::Ok, "v116 probe: temp VM created");
        const UINT64 target = rig.smmu.VmTtbr0(vm);
        const UINT64 kern = rig.smmu.VmTtbr0(kKernelVm);
        Check(target != 0ull && kern != 0ull && target != kern,
              "v116 probe: the temp VM has a distinct programmable TTBR0");
        UINT64 cp0 = 0, cpu0 = 0;
        rig.cp.CpTableSwitchStats(&cp0, &cpu0);
        UINT32 *const ring = rig.cp.HostRingForTest();
        /* 假 CP：写 WPTR 时执行环里的 0x53（把 CB0.TTBR0 写成 target）。 */
        rig.cp.SetHostAutoConsumeForTest(true);
        rig.io.cp_exec_update = true;
        rig.io.cp_exec_ttbr0 = target;
        const UINT32 start = rig.cp.Wptr();

        Check(rig.cp.ProbeCpTableSwitch(vm),
              "v116 probe: a matching CB0.TTBR0 readback makes the probe pass");
        const UINT32 end = rig.cp.Wptr();
        if (end - start >= 9u) {
            Check(ring[start + 0] == idle && ring[start + 1] == me && ring[start + 2] == update &&
                      ring[start + 3] == (UINT32)(target & 0xffffffffull) &&
                      ring[start + 4] == (UINT32)(target >> 32),
                  "v116 probe: the empirical packet is the exact 9-word 0x53 sequence");
        }
        Check(rig.smmu.ReadCbTtbr0() == kern,
              "v116 probe: the kernel table is restored after a passing probe");
        Check(rig.cp.ActiveVmForTest() == kKernelVm && rig.cp.RingVmForTest() == kKernelVm,
              "v116 probe: both software views point back at the kernel VM");
        Check(rig.cp.GetTtbrSwitchMode() == GpuCp::TtbrSwitchMode::Cpu,
              "v116 probe: ProbeCpTableSwitch itself does not flip the mode (only StartupTtbrProbe does)");
        Check(!rig.cp.IsPoisoned(), "v116 probe: a passing probe leaves the engine unpoisoned");
        UINT64 cp1 = 0, cpu1 = 0;
        rig.cp.CpTableSwitchStats(&cp1, &cpu1);
        Check(cp1 == cp0 + 1ull, "v116 probe: the observed 0x53 switch is counted as one CP switch");
        Check(cpu1 == cpu0 + 1ull, "v116 probe: the restore is counted as one CPU switch");

        /* 同一编码（kernel VM）与无效 VM 都必须在**入环之前**拒绝。 */
        const UINT32 w = rig.cp.Wptr();
        Check(!rig.cp.ProbeCpTableSwitch(kKernelVm),
              "v116 probe: probing the kernel VM itself is refused (identical encodings)");
        Check(!rig.cp.ProbeCpTableSwitch(40u), "v116 probe: probing an unknown VM is refused");
        Check(rig.cp.Wptr() == w, "v116 probe: a refused probe never enqueues anything");
        rig.io.cp_exec_update = false;

        /* host 构建没有 PE / 没有真硬件：StartupTtbrProbe 必须恒 false 且不改模式。 */
        Check(!rig.cp.StartupTtbrProbe(),
              "v116 probe: StartupTtbrProbe is a no-op on host (no PE, no real CB0 write path)");
        Check(rig.cp.GetTtbrSwitchMode() == GpuCp::TtbrSwitchMode::Cpu,
              "v116 probe: the host startup probe keeps CPU mode");
        Check(rig.smmu.LiveProcVmCount() == 1u,
              "v116 probe: the host startup probe creates no temporary VM");
        rig.smmu.DestroyVm(vm);
    }

    /* ---- 反向 fail-closed ---- */
    {
        Phase2CpRig rig;
        Check(rig.cp.Init() == Result::Ok, "v116 probe-: CP init");
        UINT32 vm = 0;
        Check(rig.smmu.CreateVm(0, "ttbr-probe-neg", &vm) == Result::Ok,
              "v116 probe-: temp VM created");
        const UINT64 target = rig.smmu.VmTtbr0(vm);
        const UINT64 kern = rig.smmu.VmTtbr0(kKernelVm);
        /* 假硬件：0x53 被静默丢弃 ⇒ CB0.TTBR0 停在旧的内核表（rptr 照常前进、无 fault）。 */
        rig.cp.SetHostAutoConsumeForTest(true);
        rig.io.cp_exec_update = true;
        rig.io.cp_exec_ttbr0 = kern;

        UINT64 cp0 = 0, cpu0 = 0;
        rig.cp.CpTableSwitchStats(&cp0, &cpu0);
        const UINT32 start = rig.cp.Wptr();
        Check(!rig.cp.ProbeCpTableSwitch(vm),
              "v116 probe-: a CB0.TTBR0 readback that does not match the target fails the probe");
        Check(target != 0ull && target != kern, "v116 probe-: the target really was a different table");
        Check(rig.cp.Wptr() > start,
              "v116 probe-: the probe still tried the hardware packet (failure is not assumed)");
        Check(rig.cp.RingVmForTest() == kKernelVm && rig.cp.ActiveVmForTest() == kKernelVm,
              "v116 probe-: the failed probe rolls both software views back to the kernel VM");
        Check(!rig.cp.IsPoisoned(),
              "v116 probe-: a failed probe must not poison the engine (fallback is safe)");
        Check(rig.cp.GetTtbrSwitchMode() == GpuCp::TtbrSwitchMode::Cpu,
              "v116 probe-: the mode stays CPU after a failed probe");
        Check(rig.smmu.ReadCbTtbr0() == kern,
              "v116 probe-: the kernel table is still the active one after the failure");
        UINT64 cp1 = 0, cpu1 = 0;
        rig.cp.CpTableSwitchStats(&cp1, &cpu1);
        Check(cp1 == cp0, "v116 probe-: an unobserved switch is never counted as a CP switch");
        Check(cpu1 == cpu0 + 1ull, "v116 probe-: the CPU restore is still counted");

        Check(rig.smmu.ReadCbTtbr0() == kern,
              "v116 probe-: the kernel TTBR0 write really landed (hardware readback)");
        rig.io.cp_exec_update = false;
        rig.smmu.DestroyVm(vm);
    }
}

/* 9) 退休去重 + WaitFence：同一 fence 第二次等必须 0 工作返回；水位只前进。
 *    真机上的退休环（A650Publish.cpp）只在设备构建里编译，host 用它的共用判据
 *    （A650Retire.h）+ CP 侧 WaitFence 语义把这两条契约钉死。 */
static VOID A650CpRetireDedup()
{
    /* ---- 判据本身（内核退休环用的就是这两个函数） ---- */
    Check(!RetireTargetAdvanced(5u, 5u),
          "v116 retire: the same fence means zero maintenance (0 us fast path)");
    Check(!RetireTargetAdvanced(5u, 4u), "v116 retire: an older target never re-runs");
    Check(RetireTargetAdvanced(5u, 6u), "v116 retire: a newer retired fence does work");
    Check(RetireWatermarkNext(5u, 4u) == 5u, "v116 retire: the watermark never goes backwards");
    Check(RetireWatermarkNext(5u, 6u) == 6u, "v116 retire: the watermark advances to the target");
    Check(RetireWatermarkNext(5u, 5u) == 5u, "v116 retire: an equal target is a no-op");
    /* seq 是 UINT32：回绕必须仍可比较（有符号差值）。 */
    Check(RetireTargetAdvanced(0xfffffff0u, 0x10u),
          "v116 retire: the signed compare survives a UINT32 fence wrap-around");
    Check(RetireWatermarkNext(0xfffffff0u, 0x10u) == 0x10u,
          "v116 retire: the wrapped watermark moves forward, not backward");

    /* ---- WaitFence：同一个已退休 fence 重复等待都是 Ok，且不产生新的工作 ---- */
    ProgressCpIo io;
    MockSmmu smmu;
    GpuPlatformData data = CpTestData();
    A650Cp cp(io, smmu, data);
    GpuCp &cpIf = cp;
    Check(cp.Init() == Result::Ok, "v116 retire: CP init on the fake IO");
    cp.SetAsyncForTest(true);
    cp.HostWriteFenceForTest(5u);
    Check(cpIf.WaitFence(5u) == Result::Ok, "v116 retire: waiting on a retired fence succeeds");
    Check(cpIf.WaitFence(5u) == Result::Ok,
          "v116 retire: the second wait for the same fence is also immediately Ok");
    Check(cpIf.WaitFence(3u) == Result::Ok,
          "v116 retire: an older, already retired fence is Ok (no re-wait)");
    UINT32 issued = 99, retired = 0;
    Check(cp.FenceProgress(&issued, &retired) && retired == 5u,
          "v116 retire: FenceProgress keeps reporting the same retired watermark");
    cp.HostWriteFenceForTest(6u);
    Check(cpIf.WaitFenceTimeout(6u, 0ull) == Result::Ok,
          "v116 retire: a 0-timeout poll sees the newly retired fence");
    Check(cp.FenceProgress(&issued, &retired) && retired == 6u,
          "v116 retire: the watermark advanced exactly once");
    Check(!RetireTargetAdvanced(retired, retired),
          "v116 retire: after the advance the same fence is again a no-op");

    /* v116 遥测出口在 host 上必须"存在但明确未就绪"（串口行仍可打印，不误导）。 */
    UINT64 cp_sw = 1, flushes = 1, skips = 1, jobs = 1, pubs = 1;
    UINT32 flags = 1;
    Check(!dagu_gpu_get_v116_stats(&cp_sw, &flushes, &skips, &jobs, &pubs, &flags),
          "v116 retire: the stats export reports 'no CP published' on host");
    Check(cp_sw == 0ull && flushes == 0ull && skips == 0ull && jobs == 0ull &&
              pubs == 0ull && flags == 0u,
          "v116 retire: every stats slot is zeroed before the export returns false");
}

/* v118：`dagu-gpu-fence-sleep-us` —— 兜底睡眠片的默认值与边界夹紧。
 * 设备侧只在首次调用时读一次 boot-arg（host 的 PE 桩恒答"不存在" ⇒ 取默认值），
 * 夹紧是纯逻辑、两种构建都编译，所以这里钉住的就是真机会用的那串微秒数：
 *   - 默认 250 us（v117 硬编码 1000）；
 *   - `=1000` 一键回退 v117（bit-for-bit 同一个片长）；
 *   - 夹紧到 [50, 5000]：低于 50 us 的切片开销大于收益，高于 5 ms 会拖过整个提交周期。 */
static VOID A650CpFenceSleepUsSlice()
{
    Check(FenceSleepUs() == 250u,
          "v118 fence-sleep: the default slice is 250 us (v117 hard-coded 1000)");
    Check(FenceSleepUsClamp(1000) == 1000u,
          "v118 fence-sleep: =1000 reproduces the v117 slice exactly");
    Check(FenceSleepUsClamp(250) == 250u, "v118 fence-sleep: the default passes through");
    Check(FenceSleepUsClamp(4999) == 4999u, "v118 fence-sleep: in-range values are exact");
    Check(FenceSleepUsClamp(50) == 50u && FenceSleepUsClamp(49) == 50u &&
              FenceSleepUsClamp(1) == 50u && FenceSleepUsClamp(0) == 50u &&
              FenceSleepUsClamp(-1) == 50u,
          "v118 fence-sleep: values below 50 us clamp up to the floor");
    Check(FenceSleepUsClamp(5000) == 5000u && FenceSleepUsClamp(5001) == 5000u &&
              FenceSleepUsClamp(0x7fffffff) == 5000u,
          "v118 fence-sleep: values above 5000 us clamp down to the ceiling");
}

VOID RunCpTests()
{
    A650CpPoisonLatch();
    A650CpAsyncSubmitReturnsImmediately();
    A650CpAsyncRingBusyDoesNotBurnSeq();
    A650CpAsyncStallTripsBreaker();
    A650CpAsyncIdleGapNoFalseStall();
    A650CpRptrOutOfRangeFailsClosed();
    A650CpWptrFencedFailsInsteadOfOk();
    A650CpWaitFenceTimeoutUnready();
    A650CpFenceProgressUnready();
    A650CpSameVmFastPath();
    A650CpCrossVmSwitching();
    A650CpDrainTimeoutFailClosed();
    A650CpQuiesceDetach();
    A650CpWptrGmuLostFailsClosed();
    A650CpVmSwitchFence();
    A650CpInRingTableSwitch();
    A650CpTableSwitchProbe();
    A650CpRetireDedup();
    A650CpFenceSleepUsSlice();
}

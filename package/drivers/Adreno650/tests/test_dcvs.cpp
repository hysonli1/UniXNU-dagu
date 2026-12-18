/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* GAP-15：A650DcvsCore.h 纯策略核单测（host，零 IOKit）。
 * 覆盖：7 档 OPP / 活跃与触摸瞬升 670 / 250/600 ms 两级空闲滞回（670/442/305）/
 * 触摸 1500 ms 保底 /
 * HWMonitor perf.cap.gpu_mhz 压顶 / TSENS 85/93 C 兜底与 5 C 滞回 /
 * 边界 clamp 1..7 / 连续失败熔断与恢复 670 / Submit 路径原子记账与唤醒判据 /
 * GpuDevice::SetGpuPerfIndex 向 GMU 转发。 */
#include "test_common.h"
#include "A650DcvsCore.h"

namespace dc = dagu_gpu::dcvs;

namespace {

VOID DcvsOppTableAndClamp()
{
    Check(dc::kOppCount == 7u && dc::kPerfMin == 1u && dc::kPerfMax == 7u &&
          dc::kIdlePerf == 1u && dc::kTopPerf == 7u,
          "dcvs: OPP table is 7 levels, idle=1, top=7");
    Check(dc::kOpps[0].perf_index == 1u && dc::kOpps[0].freq_mhz == 305u &&
          dc::kOpps[0].freq_khz == 305000u,
          "dcvs: perf 1 is 305 MHz");
    Check(dc::kOpps[2].perf_index == 3u && dc::kOpps[2].freq_mhz == 442u &&
          dc::kOpps[2].freq_khz == 441600u,
          "dcvs: perf 3 is 441.6 MHz (display 442)");
    Check(dc::kOpps[6].perf_index == 7u && dc::kOpps[6].freq_mhz == 670u &&
          dc::kOpps[6].freq_khz == 670000u,
          "dcvs: perf 7 is 670 MHz");
    for (UINT32 i = 1u; i < dc::kOppCount; ++i) {
        Check(dc::kOpps[i].freq_khz > dc::kOpps[i - 1u].freq_khz &&
              dc::kOpps[i].perf_index == i + 1u,
              "dcvs: OPP table is strictly increasing and indexed 1..7");
    }
    Check(dc::OppMhz(0u) == 305u && dc::OppMhz(8u) == 670u && dc::OppMhz(3u) == 442u &&
          dc::OppKhz(3u) == 441600u,
          "dcvs: OppMhz/OppKhz clamp out-of-range perf to 1..7");
    Check(dc::ClampPerf(0u) == 1u && dc::ClampPerf(1u) == 1u &&
          dc::ClampPerf(7u) == 7u && dc::ClampPerf(9u) == 7u,
          "dcvs: ClampPerf enforces 1..7 boundaries");
}

VOID DcvsCapMapping()
{
    Check(dc::PerfForCapMhz(0u) == 7u, "dcvs: cap 0 means no limit -> 670");
    Check(dc::PerfForCapMhz(200u) == 1u, "dcvs: cap below 305 clamps to perf 1");
    Check(dc::PerfForCapMhz(304u) == 1u && dc::PerfForCapMhz(305u) == 1u,
          "dcvs: cap 304/305 -> perf 1");
    Check(dc::PerfForCapMhz(399u) == 1u && dc::PerfForCapMhz(400u) == 2u,
          "dcvs: cap boundary 400 -> perf 2");
    Check(dc::PerfForCapMhz(441u) == 2u && dc::PerfForCapMhz(442u) == 3u,
          "dcvs: cap 442 maps to perf 3 (441.6 MHz)");
    Check(dc::PerfForCapMhz(490u) == 4u && dc::PerfForCapMhz(525u) == 5u,
          "dcvs: cap 490/525 -> perf 4/5");
    Check(dc::PerfForCapMhz(587u) == 6u && dc::PerfForCapMhz(670u) == 7u &&
          dc::PerfForCapMhz(5000u) == 7u,
          "dcvs: cap 587/670/5000 -> perf 6/7/7");
}

VOID DcvsActiveAndIdleBoundaries()
{
    dc::Inputs in{};
    in.now_ns = 1000000000ull;

    /* 在途任务：低档立即瞬升顶档 670。 */
    dc::State s{};
    s.perf_index = dc::kIdlePerf;
    in.work_pending = true;
    Check(dc::Step(&s, in) == dc::kTopPerf, "dcvs: in-flight work boosts idle to 670");
    in.work_pending = false;

    /* 距上次 SubmitIbs < 250 ms 保持顶档；250..<600 ms 降 442；>=600 ms 降 305。 */
    s = dc::State{};
    s.perf_index = dc::kTopPerf;
    in.last_submit_ns = in.now_ns - (dc::kActiveHoldNs - 1ull);
    Check(dc::Step(&s, in) == dc::kTopPerf, "dcvs: 249.999 ms after submit stays 670");
    in.last_submit_ns = in.now_ns - dc::kActiveHoldNs;
    Check(dc::Step(&s, in) == dc::kMidPerf, "dcvs: exactly 250 ms idle drops 670 -> 442");
    in.last_submit_ns = in.now_ns - (dc::kMidIdleNs - 1ull);
    Check(dc::Step(&s, in) == dc::kMidPerf, "dcvs: 599.999 ms idle holds 442");
    dc::OnSwitchOk(&s, dc::kMidPerf);
    Check(dc::Step(&s, in) == dc::kMidPerf, "dcvs: mid idle bucket keeps perf 3");
    in.last_submit_ns = in.now_ns - dc::kMidIdleNs;
    Check(dc::Step(&s, in) == dc::kIdlePerf, "dcvs: exactly 600 ms idle drops 442 -> 305");
    dc::OnSwitchOk(&s, dc::kIdlePerf);
    in.last_submit_ns = in.now_ns - (dc::kMidIdleNs + 1000000000ull);
    Check(dc::Step(&s, in) == dc::kIdlePerf, "dcvs: long idle holds 305 MHz");
    Check(s.perf_index == dc::kIdlePerf, "dcvs: state keeps applied perf index");
    Check(dc::kIdleTimerNs == dc::kActiveHoldNs,
          "dcvs: legacy idle timer alias tracks the 250 ms active hold");

    /* 再次提交：零延迟升频回 670（Step 返回顶档，由成功切换提交状态）。 */
    s = dc::State{};
    s.perf_index = dc::kIdlePerf;
    in.last_submit_ns = in.now_ns - 1ull;
    Check(dc::Step(&s, in) == dc::kTopPerf, "dcvs: fresh submit boosts back to 670");

    /* 在途任务在长期空闲后仍零延迟升顶档。 */
    in.last_submit_ns = in.now_ns - (dc::kMidIdleNs * 2ull);
    in.work_pending = true;
    Check(dc::Step(&s, in) == dc::kTopPerf, "dcvs: in-flight work boosts from long idle");
    in.work_pending = false;
}

VOID DcvsTouchBoost()
{
    dc::Inputs in{};
    in.now_ns = 5000000000ull;   /* 5000 ms */
    dc::State s{};
    s.perf_index = dc::kIdlePerf;

    in.last_submit_ns = in.now_ns - (dc::kMidIdleNs * 2ull);  /* 长期空闲，靠触摸保底 */
    in.touch_active = true;
    Check(dc::Step(&s, in) == dc::kTopPerf, "dcvs: active touch boosts to 670");
    dc::OnSwitchOk(&s, dc::kTopPerf);
    in.touch_active = false;

    in.touch_last_active_ms = 3500u;   /* 距现在正好 1500 ms */
    Check(dc::Step(&s, in) == dc::kTopPerf, "dcvs: touch last_active exactly 1500 ms boosts");
    in.touch_last_active_ms = 3499u;   /* 1501 ms：超出触摸窗口，且空闲 300 ms -> 442 */
    in.last_submit_ns = in.now_ns - (300ull * 1000000ull);
    Check(dc::Step(&s, in) == dc::kMidPerf, "dcvs: touch older than 1500 ms no longer boosts");
    in.last_submit_ns = in.now_ns - (dc::kMidIdleNs * 2ull);
    Check(dc::Step(&s, in) == dc::kIdlePerf,
          "dcvs: touch older than 1500 ms with long idle drops to 305");
    in.touch_last_active_ms = 0u;
    in.last_submit_ns = in.now_ns - (300ull * 1000000ull);
    Check(dc::Step(&s, in) == dc::kMidPerf, "dcvs: no touch timestamp behaves as idle");
    in.last_submit_ns = in.now_ns - (dc::kMidIdleNs * 2ull);
    Check(dc::Step(&s, in) == dc::kIdlePerf, "dcvs: no touch and long idle drops to 305");
    in.touch_last_active_ms = 6000u;   /* 未来时间戳（异常）不 boost */
    in.last_submit_ns = in.now_ns - (300ull * 1000000ull);
    Check(dc::Step(&s, in) == dc::kMidPerf, "dcvs: future touch timestamp is ignored");
    Check(dc::kTouchWindowMs == 1500ull && dc::kTouchHoldMs == dc::kTouchWindowMs,
          "dcvs: touch hold window is aligned to 1500 ms");
}

VOID DcvsPerfCap()
{
    dc::Inputs in{};
    in.now_ns = 2000000000ull;
    in.work_pending = true;
    dc::State s{};

    in.perf_cap_mhz = 500u;
    Check(dc::Step(&s, in) == 4u, "dcvs: cap 500 limits active boost to 490 (perf 4)");
    in.perf_cap_mhz = 490u;
    Check(dc::Step(&s, in) == 4u, "dcvs: cap 490 allows perf 4");
    in.perf_cap_mhz = 450u;
    Check(dc::Step(&s, in) == 3u, "dcvs: cap 450 limits to 442 (perf 3)");
    in.perf_cap_mhz = 400u;
    Check(dc::Step(&s, in) == 2u, "dcvs: cap 400 limits to perf 2");
    in.perf_cap_mhz = 305u;
    Check(dc::Step(&s, in) == 1u, "dcvs: cap 305 limits to perf 1");
    in.perf_cap_mhz = 200u;
    Check(dc::Step(&s, in) == 1u, "dcvs: cap below 305 clamps to perf 1");
    in.perf_cap_mhz = 0u;
    Check(dc::Step(&s, in) == 7u, "dcvs: cap removed restores 670");
    in.perf_cap_mhz = 525u;
    s.perf_index = dc::kIdlePerf;
    Check(dc::Step(&s, in) == 5u, "dcvs: active idle state boosts only to capped perf 5");

    /* 两级空闲目标仍受 cap 约束：中档 250..<600 ms 最多到 3，长期空闲到 1。 */
    dc::State idle{};
    dc::Inputs idle_in{};
    idle_in.now_ns = in.now_ns;
    idle_in.perf_cap_mhz = 400u;        /* cap 400 -> top 2 */
    idle_in.last_submit_ns = in.now_ns - (300ull * 1000000ull);
    Check(dc::Step(&idle, idle_in) == 2u,
          "dcvs: mid idle target is clamped by cap 400 to perf 2");
    idle_in.perf_cap_mhz = 525u;
    Check(dc::Step(&idle, idle_in) == dc::kMidPerf,
          "dcvs: 300 ms idle targets perf 3 even when cap allows perf 5");
    idle_in.last_submit_ns = in.now_ns - (dc::kMidIdleNs - 1ull);
    Check(dc::Step(&idle, idle_in) == dc::kMidPerf, "dcvs: 599.999 ms idle stays at perf 3");
    idle_in.last_submit_ns = in.now_ns - dc::kMidIdleNs;
    Check(dc::Step(&idle, idle_in) == dc::kIdlePerf,
          "dcvs: 600 ms idle targets perf 1 despite cap 525");
}

VOID DcvsTsensFallbackAndHysteresis()
{
    dc::Inputs in{};
    in.now_ns = 3000000000ull;
    in.work_pending = true;
    dc::State s{};

    in.tsens_gpu_mc = 84999u;
    Check(dc::Step(&s, in) == 7u && s.thermal_state == 0u,
          "dcvs: 84.999 C remains unrestricted");
    in.tsens_gpu_mc = 85000u;
    Check(dc::Step(&s, in) == 4u && s.thermal_state == 1u,
          "dcvs: 85 C caps at 490 MHz (perf 4)");
    in.tsens_gpu_mc = 90000u;
    Check(dc::Step(&s, in) == 4u && s.thermal_state == 1u,
          "dcvs: 90 C stays at 490 MHz");
    in.tsens_gpu_mc = 93000u;
    Check(dc::Step(&s, in) == 1u && s.thermal_state == 2u,
          "dcvs: 93 C caps at 305 MHz (perf 1)");
    in.tsens_gpu_mc = 90000u;
    Check(dc::Step(&s, in) == 1u && s.thermal_state == 2u,
          "dcvs: 90 C stays critical (5 C hysteresis)");
    in.tsens_gpu_mc = 88000u;
    Check(dc::Step(&s, in) == 1u && s.thermal_state == 2u,
          "dcvs: exactly 88 C stays critical");
    in.tsens_gpu_mc = 87999u;
    Check(dc::Step(&s, in) == 4u && s.thermal_state == 1u,
          "dcvs: 87.999 C releases critical to 490 MHz");
    in.tsens_gpu_mc = 84000u;
    Check(dc::Step(&s, in) == 4u && s.thermal_state == 1u,
          "dcvs: 84 C stays at warn level (85-5 hysteresis)");
    in.tsens_gpu_mc = 80000u;
    Check(dc::Step(&s, in) == 4u && s.thermal_state == 1u,
          "dcvs: exactly 80 C stays at warn level");
    in.tsens_gpu_mc = 79999u;
    Check(dc::Step(&s, in) == 7u && s.thermal_state == 0u,
          "dcvs: 79.999 C releases to 670 MHz");
    in.tsens_gpu_mc = 0u;
    s.thermal_state = 2u;
    Check(dc::Step(&s, in) == 1u && s.thermal_state == 2u,
          "dcvs: unknown temperature keeps the last thermal state");

    /* cap 与 TSENS 取更严者。 */
    dc::State c{};
    dc::Inputs ci{};
    ci.now_ns = in.now_ns;
    ci.work_pending = true;
    ci.perf_cap_mhz = 400u;
    ci.tsens_gpu_mc = 85000u;
    Check(dc::Step(&c, ci) == 2u, "dcvs: HWMonitor cap 400 dominates TSENS 490 cap");
    ci.perf_cap_mhz = 525u;
    ci.tsens_gpu_mc = 93000u;
    Check(dc::Step(&c, ci) == 1u, "dcvs: TSENS critical 305 dominates cap 525");
    ci.perf_cap_mhz = 305u;
    ci.tsens_gpu_mc = 85000u;
    Check(dc::Step(&c, ci) == 1u, "dcvs: HWMonitor cap 305 dominates TSENS warn 490");
}

VOID DcvsFuseAndRecovery()
{
    dc::State s{};
    s.perf_index = 3u;
    Check(!dc::OnSwitchError(&s) && !s.fused && s.err_streak == 1u,
          "dcvs: first switch error does not fuse");
    Check(!dc::OnSwitchError(&s) && !s.fused && s.err_streak == 2u,
          "dcvs: second consecutive error does not fuse");
    Check(dc::OnSwitchError(&s) && s.fused && s.perf_index == dc::kTopPerf,
          "dcvs: third consecutive error fuses and pins perf 7");
    Check(s.err_streak == 3u, "dcvs: fuse streak reaches threshold 3");

    dc::Inputs in{};
    in.now_ns = 10000000000ull;
    in.last_submit_ns = 1000ull;   /* 长期空闲 */
    in.tsens_gpu_mc = 100000u;     /* 极热 */
    in.perf_cap_mhz = 305u;
    Check(dc::Step(&s, in) == dc::kTopPerf,
          "dcvs: fused state ignores idle/thermal and stays at fixed 670");

    /* 成功一次清零连续失败计数。 */
    dc::State r{};
    r.perf_index = 5u;
    Check(!dc::OnSwitchError(&r) && !dc::OnSwitchError(&r) && r.err_streak == 2u,
          "dcvs: error streak reaches 2");
    dc::OnSwitchOk(&r, 4u);
    Check(r.err_streak == 0u && r.perf_index == 4u,
          "dcvs: successful switch resets error streak and records perf");
    Check(!dc::OnSwitchError(&r) && !dc::OnSwitchError(&r) && !r.fused,
          "dcvs: streak restarted from zero after success");
    Check(dc::OnSwitchError(&r) && r.fused, "dcvs: three fresh errors fuse again");

    /* 默认阈值与可配置阈值。 */
    dc::State d{};
    Check(d.fuse_threshold == dc::kDefaultFuseThreshold && d.fuse_threshold == 3u,
          "dcvs: default fuse threshold is 3");
    dc::State t{};
    t.fuse_threshold = 5u;
    for (UINT32 i = 1u; i <= 4u; ++i) {
        Check(!dc::OnSwitchError(&t), "dcvs: custom threshold 5 survives early errors");
    }
    Check(dc::OnSwitchError(&t) && t.fused, "dcvs: custom threshold 5 fuses on 5th error");
}

VOID DcvsSubmitWakeAndDeviceForwarding()
{
    /* Submit 路径的无锁记账与唤醒判据（host 单线程，直接验证原子状态机）。 */
    __atomic_store_n(&dc::gDcvsFused, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&dc::gCurPerfIndex, 4u, __ATOMIC_RELAXED);
    __atomic_store_n(&dc::gDcvsTopPerf, 7u, __ATOMIC_RELAXED);
    __atomic_store_n(&dc::gLastSubmitNs, 0ull, __ATOMIC_RELAXED);
    __atomic_store_n(&dc::gDcvsWake, 0u, __ATOMIC_RELAXED);

    dc::NoteSubmit(123456789ull);
    Check(__atomic_load_n(&dc::gLastSubmitNs, __ATOMIC_ACQUIRE) == 123456789ull,
          "dcvs: NoteSubmit stores the submission timestamp release/acquire");
    Check(dc::BoostNeeded(), "dcvs: perf 4 below top 7 needs a boost wake");
    dc::RequestWake();
    Check(__atomic_load_n(&dc::gDcvsWake, __ATOMIC_ACQUIRE) == 1u,
          "dcvs: RequestWake sets the lock-free wake token");

    __atomic_store_n(&dc::gCurPerfIndex, 7u, __ATOMIC_RELAXED);
    Check(!dc::BoostNeeded(), "dcvs: already at top 7 needs no boost wake");
    __atomic_store_n(&dc::gCurPerfIndex, 1u, __ATOMIC_RELAXED);
    __atomic_store_n(&dc::gDcvsTopPerf, 1u, __ATOMIC_RELAXED);
    Check(!dc::BoostNeeded(), "dcvs: thermal top 1 at perf 1 needs no boost wake");
    __atomic_store_n(&dc::gDcvsTopPerf, 7u, __ATOMIC_RELAXED);
    __atomic_store_n(&dc::gDcvsFused, 1u, __ATOMIC_RELAXED);
    Check(!dc::BoostNeeded(), "dcvs: fused state never requests DCVS wakes");

    /* 恢复全局默认，避免污染后续用例。 */
    __atomic_store_n(&dc::gDcvsFused, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&dc::gCurPerfIndex, 7u, __ATOMIC_RELAXED);
    __atomic_store_n(&dc::gCurFreqMhz, 670u, __ATOMIC_RELAXED);
    __atomic_store_n(&dc::gDcvsTopPerf, 7u, __ATOMIC_RELAXED);
    __atomic_store_n(&dc::gLastSubmitNs, 0ull, __ATOMIC_RELAXED);
    __atomic_store_n(&dc::gDcvsWake, 0u, __ATOMIC_RELAXED);

    /* GpuDevice 转发到 GMU SetGxPerfIndex（真实内核实现走 HFI msg 30）。 */
    MockBoard board;
    RecordingTrace trace;
    GpuDevice device(board, trace);
    Check(device.SetGpuPerfIndex(3u) == Result::Argument,
          "dcvs: SetGpuPerfIndex before probe is rejected");
    Check(device.ProbeDevices() == Result::Ok, "dcvs: probe for SetGpuPerfIndex test");
    board.gmu->set_perf_result = Result::Timeout;
    Check(device.SetGpuPerfIndex(3u) == Result::Timeout && board.gmu->set_perf &&
              board.gmu->last_perf == 3u,
          "dcvs: GpuDevice forwards perf index and propagates GMU failure");
    board.gmu->set_perf_result = Result::Ok;
    Check(device.SetGpuPerfIndex(4u) == Result::Ok && board.gmu->last_perf == 4u,
          "dcvs: GpuDevice forwards the runtime perf index to the GMU");
    device.Stop();
}

} // namespace

VOID RunDcvsTests()
{
    DcvsOppTableAndClamp();
    DcvsCapMapping();
    DcvsActiveAndIdleBoundaries();
    DcvsTouchBoost();
    DcvsPerfCap();
    DcvsTsensFallbackAndHysteresis();
    DcvsFuseAndRecovery();
    DcvsSubmitWakeAndDeviceForwarding();
}

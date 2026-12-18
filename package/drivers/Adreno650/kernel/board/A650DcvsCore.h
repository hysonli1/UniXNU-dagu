/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Adreno 650 运行期 DCVS 纯策略核（零 IOKit / 零内核依赖，host 100% 可单测）。
 *
 * 参考 dagu Android 原厂 KGSL 实测参数，并按真机 Wave 2-r2 抖动数据放宽滞回：
 *   - 80 ms 门限在动画间隙/间歇刷新下过激（650 s 切频 5902 次，约 9 次/秒），
 *     改为 250 ms / 600 ms 两级时间门槛
 *   - 7 档 OPP：305 / 400 / 441.6 / 490 / 525 / 587 / 670 MHz
 *     （perf_index 1..7，对齐 A650PlatformData.cpp 的 gfx 表；显示取整 442）
 *   - 连续空闲 250..<600 ms 落到 perf=3（442 MHz），>=600 ms 落到 perf=1（305 MHz）
 *
 * 策略（不伤 120 Hz 帧率的零延迟升频）：
 *   1) 有在途任务（issued != retired）、或距上次成功 SubmitIbs < 250 ms、
 *      或触摸活跃/最近一次触摸 <= 1500 ms：目标 = 当前热控允许的最高档
 *      （常态 perf=7 / 670 MHz），DCVS 线程被提交路径零阻塞唤醒，"立即"切回顶档；
 *   2) 连续空闲 250 ms .. < 600 ms 且无触摸保底：目标 perf=3（442 MHz）；
 *      连续空闲 >= 600 ms：目标 perf=1（305 MHz，最低省电档）。
 *      第一版只降 GX perf_index，DDR vote 保持原值；
 *   3) 叠加 HWMonitor `perf.cap.gpu_mhz` 上限与 `sensor.tsens.gpu` 兜底
 *      （>=85 C 限 490 MHz，>=93 C 限 305 MHz，5 C 滞回）。
 *
 * 注意：Step() 只更新热状态并返回目标等级，不改写 State::perf_index
 * （perf_index 代表"上一次真正生效的硬件档"）。调用方只有在 SetGxPerfIndex
 * 成功后才调 OnSwitchOk()；失败调 OnSwitchError()，连续失败达到阈值后
 * fused=true：DCVS 熔断停摆，固定恢复到 perf=7（670 MHz）。
 */
#ifndef DAGU_GPU_A650_DCVS_CORE_H
#define DAGU_GPU_A650_DCVS_CORE_H
#include "types.h"

namespace dagu_gpu {
namespace dcvs {

inline constexpr UINT32 kOppCount = 7u;
inline constexpr UINT32 kPerfMin  = 1u;
inline constexpr UINT32 kPerfMax  = 7u;
inline constexpr UINT32 kIdlePerf = 1u;   /* 305 MHz */
inline constexpr UINT32 kMidPerf  = 3u;   /* 442 MHz（441.6 取整） */
inline constexpr UINT32 kTopPerf  = 7u;   /* 670 MHz */
inline constexpr UINT32 kTopMhz   = 670u;

/* 两级空闲滞回：<250 ms 保持顶档，250..<600 ms 中档，>=600 ms 最低档。 */
inline constexpr UINT64 kActiveHoldNs = 250ull * 1000ull * 1000ull;  /* 250 ms */
inline constexpr UINT64 kMidIdleNs    = 600ull * 1000ull * 1000ull;  /* 600 ms */
/* 兼容旧引用（services/A650Publish.cpp 启动日志仍打印 kIdleTimerNs）。 */
inline constexpr UINT64 kIdleTimerNs = kActiveHoldNs;
/* 触摸保底与 CPU DVFS 对齐：1500 ms。 */
inline constexpr UINT64 kTouchWindowMs = 1500ull;
inline constexpr UINT64 kTouchHoldMs = kTouchWindowMs;  /* 旧名兼容 */

/* TSENS 兜底阈值（mC：DaguTsens 的 sensor.tsens.gpu 单位是毫摄氏度）。 */
inline constexpr UINT32 kThermalWarnMc       = 85000u;  /* 85 C -> 490 MHz */
inline constexpr UINT32 kThermalCriticalMc   = 93000u;  /* 93 C -> 305 MHz */
inline constexpr UINT32 kThermalWarnMhz      = 490u;
inline constexpr UINT32 kThermalCriticalMhz  = 305u;
inline constexpr UINT32 kThermalHysteresisMc = 5000u;   /* 5 C 滞回 */

inline constexpr UINT32 kDefaultFuseThreshold = 3u;

struct Opp {
    UINT32 perf_index;
    UINT32 freq_mhz;
    UINT32 freq_khz;
};

/* 7 档有效 OPP（与 A650PlatformData.cpp / kit A650GmuBuildStartup 同源）。 */
inline constexpr Opp kOpps[kOppCount] = {
    {1u, 305u, 305000u},
    {2u, 400u, 400000u},
    {3u, 442u, 441600u},
    {4u, 490u, 490000u},
    {5u, 525u, 525000u},
    {6u, 587u, 587000u},
    {7u, 670u, 670000u},
};

/* 运行期共享状态（定义在 services/A650Publish.cpp，host/kernel 两个构建都有）。
 * Submit 路径只做无锁原子写/读；所有 HFI 切频由 DCVS 后台线程串行执行。 */
extern UINT64 gLastSubmitNs;
extern UINT32 gCurPerfIndex;
extern UINT32 gCurFreqMhz;
extern UINT32 gDcvsTopPerf;
extern UINT32 gDcvsFused;
extern UINT32 gDcvsWake;
extern UINT64 gDcvsSwitches;
extern UINT64 gDcvsErrs;
extern volatile UINT32 gDcvsEvent;

struct State {
    UINT32 perf_index     = kTopPerf;  /* 上一次成功生效（或熔断后的固定）档位 */
    UINT32 thermal_state  = 0u;        /* 0 正常 / 1 85 C 限 490 / 2 93 C 限 305 */
    UINT32 err_streak     = 0u;        /* 连续切频失败计数 */
    UINT32 fuse_threshold = kDefaultFuseThreshold;
    BOOL   fused          = false;
};

struct Inputs {
    UINT64 now_ns             = 0u;
    BOOL   work_pending       = false; /* CP issued != retired */
    UINT64 last_submit_ns     = 0u;    /* 上次成功 SubmitIbs 的纳秒时间戳（0=从未） */
    BOOL   touch_active       = false; /* 当前触摸按下（可选，节点不存在时 false） */
    UINT64 touch_last_active_ms = 0u;  /* touch.last_active_ms（0=无记录） */
    UINT32 perf_cap_mhz       = 0u;    /* perf.cap.gpu_mhz（0=无上限） */
    UINT32 tsens_gpu_mc       = 0u;    /* sensor.tsens.gpu（0=未知） */
};

inline UINT32 ClampPerf(UINT32 perf)
{
    if (perf < kPerfMin) return kPerfMin;
    if (perf > kPerfMax) return kPerfMax;
    return perf;
}

inline UINT32 OppMhz(UINT32 perf)
{
    return kOpps[ClampPerf(perf) - 1u].freq_mhz;
}

inline UINT32 OppKhz(UINT32 perf)
{
    return kOpps[ClampPerf(perf) - 1u].freq_khz;
}

/* HWMonitor 热控上限（MHz）-> 不超过该频率的最高 perf_index。
 * 0 = 没有上限 -> 顶档 7；低于 305 MHz 一律夹到 1（边界 clamp 1..7）。 */
inline UINT32 PerfForCapMhz(UINT32 cap_mhz)
{
    if (cap_mhz == 0u) return kTopPerf;
    const UINT64 cap_khz = (UINT64)cap_mhz * 1000ull;
    for (INT32 i = (INT32)kOppCount; i >= 1; --i) {
        if ((UINT64)kOpps[(UINT32)i - 1u].freq_khz <= cap_khz) {
            return kOpps[(UINT32)i - 1u].perf_index;
        }
    }
    return kPerfMin;
}

inline BOOL TouchBoost(const Inputs &in)
{
    if (in.touch_active) return true;
    if (in.touch_last_active_ms == 0u) return false;
    const UINT64 now_ms = in.now_ns / 1000000ull;
    if (now_ms < in.touch_last_active_ms) return false;
    return (now_ms - in.touch_last_active_ms) <= kTouchWindowMs;
}

/* 温度状态机：85 C / 93 C 双阈值 + 5 C 滞回。temp_mc==0（未知）保持原状态。 */
inline VOID UpdateThermal(State *s, UINT32 temp_mc)
{
    if (!s || temp_mc == 0u) return;
    if (s->thermal_state == 0u) {
        if (temp_mc >= kThermalCriticalMc) s->thermal_state = 2u;
        else if (temp_mc >= kThermalWarnMc) s->thermal_state = 1u;
    } else if (s->thermal_state == 1u) {
        if (temp_mc >= kThermalCriticalMc) s->thermal_state = 2u;
        else if (temp_mc < (kThermalWarnMc - kThermalHysteresisMc)) s->thermal_state = 0u;
    } else {
        if (temp_mc < (kThermalCriticalMc - kThermalHysteresisMc)) {
            s->thermal_state = (temp_mc >= kThermalWarnMc) ? 1u : 0u;
        }
    }
}

inline UINT32 ThermalTopPerf(const State &s)
{
    if (s.thermal_state == 2u) return PerfForCapMhz(kThermalCriticalMhz);  /* perf 1 */
    if (s.thermal_state == 1u) return PerfForCapMhz(kThermalWarnMhz);      /* perf 4 */
    return kTopPerf;
}

/* 当前热控（HWMonitor cap 与 TSENS 兜底取更严者）允许的最高档。 */
inline UINT32 AllowedTop(const State &s, UINT32 perf_cap_mhz)
{
    const UINT32 cap = PerfForCapMhz(perf_cap_mhz);
    const UINT32 thermal = ThermalTopPerf(s);
    return ClampPerf(cap < thermal ? cap : thermal);
}

/* 单个 DCVS 决策拍：返回目标 perf_index（不修改 State::perf_index）。 */
inline UINT32 Step(State *s, const Inputs &in)
{
    if (!s) return kTopPerf;
    UpdateThermal(s, in.tsens_gpu_mc);
    const UINT32 top = AllowedTop(*s, in.perf_cap_mhz);
    if (s->fused) return kTopPerf;  /* 熔断：固定 670 MHz，忽略空闲/热控 */

    UINT64 idle_ns = ~0ull;  /* 从未提交 / 时间戳异常：视为长期空闲 */
    if ((in.last_submit_ns != 0u) && (in.now_ns >= in.last_submit_ns)) {
        idle_ns = in.now_ns - in.last_submit_ns;
    }
    const BOOL recent_submit = idle_ns < kActiveHoldNs;
    const BOOL active = in.work_pending || recent_submit || TouchBoost(in);

    UINT32 target;
    if (active) {
        target = top;                    /* 零延迟升频 / 热控压顶立即生效 */
    } else if (idle_ns < kMidIdleNs) {
        /* 连续空闲 250 ms .. < 600 ms：降到中档 442 MHz（受热控 cap 约束）。 */
        target = (top < kMidPerf) ? top : kMidPerf;
    } else {
        /* 连续空闲 >= 600 ms：降到最低省电档 305 MHz（受热控 cap 约束）。 */
        target = (top < kIdlePerf) ? top : kIdlePerf;
    }
    return ClampPerf(target);
}

/* 一次 GMU 切频成功：提交当前生效档并清掉连续失败计数。 */
inline VOID OnSwitchOk(State *s, UINT32 applied_perf)
{
    if (!s) return;
    s->perf_index = ClampPerf(applied_perf);
    s->err_streak = 0u;
}

/* 一次 GMU 切频失败：累计连续失败；达到阈值返回 true 并置 fused。
 * 熔断后 perf_index 记为顶档 7（调用方应做一次恢复到 670 MHz 的尝试后停 DCVS）。 */
inline BOOL OnSwitchError(State *s)
{
    if (!s) return false;
    if (s->fuse_threshold == 0u) s->fuse_threshold = kDefaultFuseThreshold;
    if (s->err_streak != 0xffffffffu) s->err_streak++;
    if (s->err_streak >= s->fuse_threshold) {
        s->fused = true;
        s->perf_index = kTopPerf;
        return true;
    }
    return false;
}

/* ---- Submit 路径（ISR/CP 锁内绝不调用，只在成功入环、锁外调用）---- */

inline VOID NoteSubmit(UINT64 now_ns)
{
    __atomic_store_n(&gLastSubmitNs, now_ns, __ATOMIC_RELEASE);
}

/* 当前生效档低于热控允许的顶档、且未熔断：需要唤醒 DCVS 线程。 */
inline BOOL BoostNeeded()
{
    if (__atomic_load_n(&gDcvsFused, __ATOMIC_RELAXED) != 0u) return false;
    const UINT32 cur = __atomic_load_n(&gCurPerfIndex, __ATOMIC_RELAXED);
    const UINT32 top = __atomic_load_n(&gDcvsTopPerf, __ATOMIC_ACQUIRE);
    return cur < top;
}

/* 无锁记一个唤醒令牌（真正的 thread_wakeup 在 A650Submit.cpp 的 kernel 分支做）。 */
inline VOID RequestWake()
{
    __atomic_store_n(&gDcvsWake, 1u, __ATOMIC_RELEASE);
}

} // namespace dcvs
} // namespace dagu_gpu
#endif

// SPDX-License-Identifier: GPL-2.0-only
/*
 * DaguVideoEntry.cpp - boot-argument entry, `video.*` console family, and the static
 * device instance.
 *
 * TWO HALVES, ONE FILE, ON PURPOSE
 *   The boot path and the console have to agree on exactly one thing: the state of the
 *   one Iris2Device.  Splitting them across TUs would mean exporting that state.  The
 *   only kernel-specific code here is the boot-argument read (guarded), so the console
 *   half is exercisable on the host unchanged.
 *
 * STATIC-FREE INITIALISATION
 *   Every file-scope object below is a POD with a constant initialiser or none at all,
 *   so this archive contributes no _GLOBAL__sub_I_ / __mod_init_func entry to the kext.
 *   Iris2Device itself is an aggregate for the same reason (see Iris2Device.h).
 *
 * CONSOLE CONVENTIONS (copied from package/Bluetooth/DaguBtProbe.cpp)
 *   `out(ctx, line)` receives one CRLF-terminated line at a time and may be called any
 *   number of times per command; the handler returns 1 only for `video.*` so the USB
 *   console can keep walking its handler list.
 */
#include "DaguVideoEntry.h"

#include <stdarg.h>
#include <string.h>

// The shared RPMh layer (package/_Qcom/rpmh). Its ARC-level aggregation is what the four
// OPP corners vote through (Iris2Power's kernel backend calls VoteArcBatch(kVideo, ...)),
// and `video.opp` prints the command database and the tracked rails verbatim -- on the
// device that is the first look at what the AOP actually published, on the host it turns
// into "not mapped" lines. Include path: package/ (on both the kernel builder's and this
// package's host-test include list).
#include "soc/Qcom/rpmh/DaguRpmh.h"

// HWMonitor v3（package/Common/hwmonitor）：本模块把 `vpu.*` 只读视图直接注册进注册中心，
// 消费者（kern.hw_mon_read / hwmon.* / HUD）因此不需要任何 video 专属 sysctl OID。仅在
// 内核构建可见（host 单测直接 #include 本文件，链接器不接受无定义的 weak 引用）。
#if defined(KERNEL)
#include "hwmonitor/HWMonitor.h"

/* HWMonitor `video.*` BASIC value slots (group "video"). They are pushed event-style from the
 * places that already own the state: bring-up, OPP changes, and the session open/close hooks
 * below. The last published active count skips redundant publishes on the per-frame path. */
static HwMonHandle gVideoFreqNode = HW_MON_INVALID_HANDLE;
static HwMonHandle gVideoActiveNode = HW_MON_INVALID_HANDLE;
static UINT32 gVideoPublishedActive = 0xFFFFFFFFu;
static VOID DaguVideoPublishMonitorFreq(VOID);
static VOID DaguVideoPublishMonitorActive(VOID);
static VOID DaguVideoPublishMonitorState(VOID);
#endif

#if defined(DAGU_VIDEO_HOST_TEST)
#include <stdio.h>
#else
extern "C" {
int snprintf(char* out, UINTN size, const char* format, ...);
int vsnprintf(char* out, UINTN size, const char* format, va_list ap);
}
// `boolean_t PE_parse_boot_argn(const char *, VOID*, int)` (pexpert/pexpert.h:347).
// Declared with the official return type: under extern "C" a BOOL/UINT32 spelling cannot
// be overloaded, and the wrong one fails to compile - the same note A650Irq.cpp carries.
extern "C" int PE_parse_boot_argn(const char* arg_string, VOID* arg_ptr, int max_arg);
#endif

// Optional, defined by M2 Wave 2's AppleD5500 IOService (force-loaded through its own archive).
// Weak on both sides: the Video module starts and works without ever seeing an IOService, and
// the service side owns every IOKit detail.  Kept out of the #if above so the host build sees
// the same declaration the kernel build does.
extern "C" void dagu_video_service_publish(void) __attribute__((weak_import));
// M2 Wave 3's status snapshot (services/AppleD5500.h), defined by the same archive. Weak for the
// same reason: `video.status` must print a line on a build that never linked the service, and the
// symbol resolving to 0 is exactly how that build is recognised.
extern "C" void dagu_video_service_stats(UINT32* published, UINT32* opens, UINT32* active,
                                         UINT32* frames, UINT32* errors)
    __attribute__((weak_import));
// v143: the per-stage microsecond trace (services/AppleD5500.h). Same weak contract as the
// counters above and purely additive -- the service archive grows one more `T` symbol and a build
// that never links it still answers `video.status` / `video.perf`, just with linked=0.
extern "C" void dagu_video_service_perf(struct VideoServicePerf* out)
    __attribute__((weak_import));

// v155 (M5.1 Wave 3): the VideoToolbox paravirtualization encoder service
// (services/VtParavirtService.cpp, its own TU of libDaguVideoService.a next to AppleD5500.cpp).
// Same weak trio pattern for the same reasons: the module publishes it only after a successful
// opt-in bring-up, a build without that archive still answers every `video.*` command, and the
// console never has to know an IOService exists.
extern "C" void dagu_video_enc_service_config(BOOL enable_hevc, UINT32 max_sessions)
    __attribute__((weak_import));
extern "C" void dagu_video_enc_service_publish(void) __attribute__((weak_import));
extern "C" void dagu_video_enc_service_stats(UINT32* published, UINT32* opens, UINT32* active,
                                             UINT32* frames, UINT32* errors)
    __attribute__((weak_import));

// M2 Wave 3's counters, in one place. The kernel build reaches them through the weak import above;
// a host build has no service archive at all -- and this host toolchain's ld64 rejects a
// weak_import reference that no object defines, while tests/ stubs the publish symbol per test --
// so the host branch reports "not linked" without ever naming the symbol.
struct VideoServiceStats {
  UINT32 published;
  UINT32 opens;
  UINT32 active;
  UINT32 frames;
  UINT32 errors;
  BOOL linked;
};

// v143: services/AppleD5500.h's DaguVideoPerfStats, mirrored for the same reason as the counters
// above (this TU is compiled into both the kernel archive and the host tests, and neither may take
// a dependency on an IOKit-adjacent header to print a number). Layout is fixed by C linkage:
// eleven UINT32 averages/maxima in this order, then the local `linked` flag which is NOT part of
// the service struct -- ReadVideoServicePerf() only hands the first eleven fields across.
struct VideoServicePerf {
  UINT32 frames;
  UINT32 annexb_avg_us;
  UINT32 annexb_max_us;
  UINT32 decode_avg_us;
  UINT32 decode_max_us;
  UINT32 copy_avg_us;
  UINT32 copy_max_us;
  UINT32 dirty_avg_us;
  UINT32 dirty_max_us;
  UINT32 total_avg_us;
  UINT32 total_max_us;
  UINT32 map_count;
  UINT32 map_avg_us;
  UINT32 map_max_us;
  BOOL linked;
};

VideoServiceStats ReadVideoServiceStats(void) {
  VideoServiceStats stats;
  stats.published = 0u;
  stats.opens = 0u;
  stats.active = 0u;
  stats.frames = 0u;
  stats.errors = 0u;
  stats.linked = false;
#if !defined(DAGU_VIDEO_HOST_TEST)
  if (&dagu_video_service_stats) {
    dagu_video_service_stats(&stats.published, &stats.opens, &stats.active, &stats.frames,
                             &stats.errors);
    stats.linked = true;
  }
#endif
  return stats;
}

// v155: services/VtParavirtService.h's five counters, mirrored for the same reason as the ones
// above (this TU is compiled into the kernel archive and into the host tests, and neither may take
// a dependency on an IOKit-adjacent header to print a number). `linked` is local, not part of the
// service struct: ReadEncServiceStats() only hands the five fields across.
struct VideoEncServiceStats {
  UINT32 published;
  UINT32 opens;
  UINT32 active;
  UINT32 frames;
  UINT32 errors;
  BOOL linked;
};

VideoEncServiceStats ReadEncServiceStats(void) {
  VideoEncServiceStats stats;
  stats.published = 0u;
  stats.opens = 0u;
  stats.active = 0u;
  stats.frames = 0u;
  stats.errors = 0u;
  stats.linked = false;
#if !defined(DAGU_VIDEO_HOST_TEST)
  if (&dagu_video_enc_service_stats) {
    dagu_video_enc_service_stats(&stats.published, &stats.opens, &stats.active, &stats.frames,
                                 &stats.errors);
    stats.linked = true;
  }
#endif
  return stats;
}

VideoServicePerf ReadVideoServicePerf(void) {
  VideoServicePerf perf;
  perf.frames = 0u;
  perf.annexb_avg_us = 0u;
  perf.annexb_max_us = 0u;
  perf.decode_avg_us = 0u;
  perf.decode_max_us = 0u;
  perf.copy_avg_us = 0u;
  perf.copy_max_us = 0u;
  perf.dirty_avg_us = 0u;
  perf.dirty_max_us = 0u;
  perf.total_avg_us = 0u;
  perf.total_max_us = 0u;
  perf.map_count = 0u;
  perf.map_avg_us = 0u;
  perf.map_max_us = 0u;
  perf.linked = false;
#if !defined(DAGU_VIDEO_HOST_TEST)
  if (&dagu_video_service_perf) {
    // The callee writes the leading DaguVideoPerfStats fields; `linked` stays ours.
    dagu_video_service_perf(&perf);
    perf.linked = true;
  }
#endif
  return perf;
}

namespace dagu_video {
namespace {

// --- file-scope state: all POD, all .bss -----------------------------------
Iris2Device g_device;
SelfTestResult g_selftest;
// `video.enctest` result, kept apart from g_selftest: the encode run has its own
// counters (frames/bytes/IDR NALs/loopback) and its own PASS/FAIL.
EncSelfTestResult g_enc_selftest;
UINT32 g_enc_selftest_valid = 0u;
UINT32 g_mask = 0u;
UINT32 g_bypass = 0u;
UINT32 g_opp = 0u;
UINT32 g_module_init_runs = 0u;
UINT32 g_module_init_started = 0u;
UINT32 g_selftest_valid = 0u;
UINT32 g_device_ready = 0u;

// --- v152 zero-copy NV12 state: one switch + three counters, all .bss -------------
// `dagu-video-zc=0` is the one-line rollback to the classic pre-queued copy path. The counters are
// the only extra state the fast path adds: a hit is a frame IRIS2 DMA'd straight into the caller's
// IOSurface, a fallback is a frame decoded into the internal OPB and memcpy'd out, and `mapped` is
// the number of live SMMU windows over foreign surfaces (map/unmap balanced).
//
// Atomic RMW, no lock: services/AppleD5500.cpp calls the two setters from its frame path while
// `video.status` may be printing from the console thread. A read race only ever shows a counter one
// frame behind, which is exactly what a telemetry line is allowed to do.
UINT32 g_zc_enabled = 1u;
UINT32 g_zc_hits = 0u;
UINT32 g_zc_fallbacks = 0u;
UINT32 g_zc_mapped = 0u;
UINT32 g_zc_invclean_gate = 1u;
UINT32 g_zc_invclean_skips = 0u;
UINT32 g_zc_invclean_runs = 0u;

// --- v155 (M5.1) VideoToolbox paravirtualized encoder service: three boot args, all .bss ------
// `dagu-video-enc` defaults to 1 only when `dagu-video` brings the module up (publishing happens
// after a successful BringUp(), so a `dagu-video=0` boot never reaches it). `-0` is the one-argument
// rollback to VideoToolbox's built-in codecs; `-hevc=0` makes `encs` advertise 'avc1' only; `-max`
// is the concurrent encode session limit, clamped 1..4 (VtParavirtCore::kMaxEncSessions).
UINT32 g_enc_enabled = 1u;
UINT32 g_enc_hevc = 1u;
UINT32 g_enc_max = 2u;

// --- v151 automatic OPP state: two flags, all .bss -------------------------
// `auto` is the default. Only an explicit `dagu-video-opp=<0..3>` (or `video.opp <n>`) sets the
// manual lock, and then the workload scheduler never overrides the user's corner.
//
// Both auto entry points run under the service's one hardware lock (AppleD5500.cpp g_hw_lock),
// which is also what orders the session counter they receive, so neither the flags nor the count
// need a lock here. `g_auto_high_sessions` is reset unconditionally the moment the last session
// closes: a client that exits abnormally can therefore leak at most the count, never the corner.
BOOL g_opp_manual_lock = false;
UINT32 g_auto_high_sessions = 0u;
// The corner this archive last programmed. Only a fallback: on the device CurrentOppLevel() reads
// the real videocc state, and this is what answers on a transport without the read hook.
UINT32 g_opp_applied = 0u;
// 1080p = 2,073,600 pixels. Anything above it is "high load": 1440p, 4K UHD/DCI, 4K portrait,
// 2560x2560, 3072x2304, 3840x1600. Compared as UINT64 so no product can wrap.
constexpr UINT64 kAutoOppPixelsAbove1080p = 1920ull * 1080ull;

// --- kona msm_vidc_calc_freq_iris2() constants ------------------------------------------------
// Verbatim from the open-source kona tree:
//   techpack/video/msm/vidc/msm_vidc_platform.c
//     kona_codec_data[]  H.264/HEVC DECODER -> vpp_cycles = 200, vsp_cycles = 25
//     kona_common_data[] qcom,fw-cycles = 326389, qcom,fw-vpp-cycles = 44156
//   kona-vidc.dtsi allowed VPU rates 240 / 338 / 366 / 444 MHz (opp 0..3 of kIris2OppTable).
// This device runs one work_route (WORKMODE_1, single pipe), so the multi-pipe overhead terms of
// the kernel function are intentionally absent: that is exactly its work_route == 1 path.
constexpr UINT64 kVppCyclesPerMb = 200ull;
constexpr UINT64 kVspCyclesPerMb = 25ull;
constexpr UINT64 kFwCycles = 326389ull;
constexpr UINT64 kFwVppCycles = 44156ull;
constexpr UINT32 kKonaVpuRateCount = 4u;
constexpr UINT64 kVpuRatesHz[kKonaVpuRateCount] = {240000000ull, 338000000ull, 366000000ull,
                                                   444000000ull};

const char* DeviceStateName(UINT32 s) {
  switch (s) {
    case state::kIdle: return "idle";
    case state::kOpened: return "opened";
    case state::kConfigured: return "configured";
    case state::kBuffered: return "buffered";
    case state::kLoaded: return "loaded";
    case state::kRunning: return "running";
    case state::kError: return "error";
    default: return "?";
  }
}

// --- console line emitter --------------------------------------------------
void Emit(void (*out)(VOID*, const char*), VOID* ctx, const char* format, ...) {
  if (out == nullptr) return;
  char line[224];
  va_list args;
  va_start(args, format);
  vsnprintf(line, sizeof(line), format, args);
  va_end(args);
  out(ctx, line);
}

// --- v143 per-stage microsecond trace --------------------------------------
// One line, avg/max per stage, all microseconds. Shared by `video.status` (only once frames were
// actually measured) and `video.perf` (always, including n=0), so the two can never drift apart.
void EmitPerfLine(void (*out)(VOID*, const char*), VOID* ctx, const VideoServicePerf& perf) {
  Emit(out, ctx,
       "[vid] perf n=%u tot=%u/%uus (annexb=%u/%u map=%u/%u(%u) dec=%u/%u copy=%u/%u dirty=%u/%u)\r\n",
       (unsigned)perf.frames, (unsigned)perf.total_avg_us, (unsigned)perf.total_max_us,
       (unsigned)perf.annexb_avg_us, (unsigned)perf.annexb_max_us,
       (unsigned)perf.map_avg_us, (unsigned)perf.map_max_us, (unsigned)perf.map_count,
       (unsigned)perf.decode_avg_us, (unsigned)perf.decode_max_us,
       (unsigned)perf.copy_avg_us, (unsigned)perf.copy_max_us,
       (unsigned)perf.dirty_avg_us, (unsigned)perf.dirty_max_us);
}

// `video.perf`: the same breakdown even before the first measured frame, so "no numbers yet" and
// "no service archive" are distinguishable answers instead of silence.
void PrintPerf(void (*out)(VOID*, const char*), VOID* ctx) {
  const VideoServicePerf perf = ReadVideoServicePerf();
  if (!perf.linked) {
    Emit(out, ctx, "[vid] perf unavailable: service archive not linked\r\n");
    return;
  }
  EmitPerfLine(out, ctx, perf);
}

// --- device bootstrap ------------------------------------------------------
// Installs the kernel transport the first time it is needed.  On the host the factory
// returns false, which is correct: the test installs its own transport through Device().
BOOL EnsureDevice() {
  if (g_device_ready != 0u) return g_device.hw_present();
  HwTransport transport;
  memset(&transport, 0, sizeof(transport));
  if (!BuildKernelTransport(&transport, g_bypass)) {
    g_device.Init(nullptr, nullptr, nullptr);
    g_device_ready = 1u;
    return false;
  }
  g_device.Init(&transport, nullptr, nullptr);
  g_device_ready = 1u;
  return true;
}

// `video.bringup` and the boot path share this so there is exactly one definition of
// "bring the core up".
INT32 BringUp() {
  if (!EnsureDevice()) {
    g_device.Log("bringup: no hardware transport (host build or missing pieces)");
    return kDevErrNoTransport;
  }
  if ((g_mask & 4u) != 0u) g_device.SetVerbose(true);
  if (g_device.booted()) return kDevOk;
  // The corner is a bring-up target, not a live switch: Boot() applies it right after the
  // power hook's 720 MHz boost, so an opt-in `dagu-video-opp=2` still starts from a known
  // good PLL/RCG state. `video.opp <n>` is the live path.
  g_device.target_opp = g_opp;
  const INT32 rc = g_device.Boot();
  if (rc == kDevOk) {
    // Read the corner back: Boot() never fails because of the OPP vote, so `target_opp` is only
    // the intent. The snapshot is the truth; a transport that cannot answer falls back to it.
    Iris2Power::Iris2ClockSnapshot snap;
    g_opp_applied = g_device.ReadClockSnapshot(&snap) ? snap.opp : g_device.target_opp;
  }
#if defined(KERNEL)
  DaguVideoPublishMonitorState();
#endif
  return rc;
}

// The corner actually programmed right now. The live snapshot is the truth (it is what
// `video.opp` prints); the tracked value only answers for a transport without the read hook.
UINT32 CurrentOppLevel() {
  if (g_device.booted()) {
    Iris2Power::Iris2ClockSnapshot snap;
    if (g_device.ReadClockSnapshot(&snap)) return snap.opp;
  }
  return g_opp_applied;
}

void SetSelfTestResult(INT32 rc) {
  (void)rc;
  g_selftest_valid = 1u;
}

}  // namespace

Iris2Device* Device() {
  if (g_device_ready == 0u) (void)EnsureDevice();
  return &g_device;
}

UINT32 BootMask() { return g_mask; }
UINT32 SmmuBypass() { return g_bypass; }
UINT32 TargetOpp() { return g_opp; }
BOOL ZeroCopyEnabled() { return (g_zc_enabled != 0u) ? true : false; }
BOOL ZeroCopyInvCleanGateEnabled() { return (g_zc_invclean_gate != 0u) ? true : false; }
#if defined(DAGU_VIDEO_HOST_TEST)
VOID SetZeroCopyInvCleanGateForTest(BOOL enabled) {
  g_zc_invclean_gate = enabled ? 1u : 0u;
}
#endif

VOID RecordZeroCopyInvCleanStat(BOOL skipped) {
  if (skipped) {
    (void)__atomic_add_fetch(&g_zc_invclean_skips, 1u, __ATOMIC_RELAXED);
  } else {
    (void)__atomic_add_fetch(&g_zc_invclean_runs, 1u, __ATOMIC_RELAXED);
  }
}

VOID RecordZeroCopyStat(BOOL hit) {
  if (hit) {
    (void)__atomic_add_fetch(&g_zc_hits, 1u, __ATOMIC_RELAXED);
  } else {
    (void)__atomic_add_fetch(&g_zc_fallbacks, 1u, __ATOMIC_RELAXED);
  }
}

// signed -> unsigned without the `0 - INT32_MIN` trap: only +/-1 is ever passed, but saturating at 0
// keeps a mismatched unmap from wrapping `mapped` to 4 billion and lying in `video.status`.
VOID RecordZeroCopyMapDelta(INT32 delta) {
  if (delta == 0) return;
  if (delta > 0) {
    (void)__atomic_add_fetch(&g_zc_mapped, static_cast<UINT32>(delta), __ATOMIC_RELAXED);
    return;
  }
  const UINT32 dec = static_cast<UINT32>(0 - static_cast<INT64>(delta));
  UINT32 cur = __atomic_load_n(&g_zc_mapped, __ATOMIC_RELAXED);
  for (;;) {
    const UINT32 next = (cur >= dec) ? (cur - dec) : 0u;
    if (__atomic_compare_exchange_n(&g_zc_mapped, &cur, next, false, __ATOMIC_RELAXED,
                                    __ATOMIC_RELAXED)) {
      return;
    }
  }
}
void SetBootMask(UINT32 mask, UINT32 smmu_bypass) {
  g_mask = mask;
  g_bypass = smmu_bypass;
}
void SetTargetOpp(UINT32 opp) { g_opp = opp; }
const SelfTestResult* LastSelfTest(BOOL* ever_ran) {
  if (ever_ran != nullptr) *ever_ran = (g_selftest_valid != 0u);
  return &g_selftest;
}

const EncSelfTestResult* LastEncSelfTest(BOOL* ever_ran) {
  if (ever_ran != nullptr) *ever_ran = (g_enc_selftest_valid != 0u);
  return &g_enc_selftest;
}
UINT32 ModuleInitRuns() { return g_module_init_runs; }

// --- v151/v152 OPP maths: kona msm_vidc_calc_freq_iris2() ------------------
//
// A freestanding transcription of the open-source kona DECODER branch
// (techpack/video/msm/vidc/msm_vidc_clocks.c, msm_vidc_calc_freq_iris2), for this board's
// single-pipe configuration: work_route = 1 makes the `/ work_route` division identity and drops
// the `> 1` multi-pipe overhead term, which is the only way this board runs (HFI_WORKMODE_1).
// Every intermediate is UINT64: the VSP term (fps * bytes * 8 * 135/100 * 3) is by far the biggest
// and already needs more than 32 bits at ~30 Mbps.
//
// fps handling: kona takes the stream's frame rate. 0 means "header not parsed yet", and 1..14 is
// the first-frame/thumbnail case that would otherwise pick the lowest corner for one huge IDR, so
// both are pinned to 30; the ceiling is the top of the rate table (240).
UINT32 CalcKonaDecoderOppLevel(UINT32 width, UINT32 height, UINT32 fps, UINT32 frame_bytes) {
  UINT32 eff_fps = fps;
  if (eff_fps == 0u || eff_fps < 15u) {
    eff_fps = 30u;
  } else if (eff_fps > 240u) {
    eff_fps = 240u;
  }
  const UINT64 mb_w = (static_cast<UINT64>(width) + 15ull) / 16ull;
  const UINT64 mb_h = (static_cast<UINT64>(height) + 15ull) / 16ull;
  const UINT64 mbs_per_sec = mb_w * mb_h * static_cast<UINT64>(eff_fps);

  // VPP: vpp_cycles_per_mb * MB/s, then max(5% minimum overhead, fps * fw_vpp_cycles).
  UINT64 vpp = mbs_per_sec * kVppCyclesPerMb;
  const UINT64 fw_vpp = static_cast<UINT64>(eff_fps) * kFwVppCycles;
  UINT64 vpp_overhead = vpp / 20ull;
  if (fw_vpp > vpp_overhead) vpp_overhead = fw_vpp;
  vpp += vpp_overhead;

  // VSP: compressed-byte entropy work -- fps * bytes * 8, CABAC 135/100, HFI_WORKMODE_1 x3, plus
  // the per-MB base cycles. kona's `base_cycles = 0` branch is the non-CABAC H.264 case only;
  // H.264 on this decoder is CABAC and HEVC takes the same 135/100 in the decoder branch.
  UINT64 vsp = static_cast<UINT64>(eff_fps) * static_cast<UINT64>(frame_bytes) * 8ull;
  vsp = (vsp * 135ull) / 100ull;
  vsp *= 3ull;
  vsp += mbs_per_sec * kVspCyclesPerMb;

  // FW: the firmware's own per-frame work, independent of the stream.
  const UINT64 fw = static_cast<UINT64>(eff_fps) * kFwCycles;

  UINT64 required = vpp;
  if (vsp > required) required = vsp;
  if (fw > required) required = fw;

  // Round up to the first allowed VPU rate; above 444 MHz saturate at NOM.
  for (UINT32 opp = 0u; opp < kKonaVpuRateCount; ++opp) {
    if (required <= kVpuRatesHz[opp]) return opp;
  }
  return kKonaVpuRateCount - 1u;
}

namespace {

// Raise the corner to `want` when it is above both the cached and the live level. Returns TRUE
// only when a vote actually landed. The steady-state path is two integer compares with no MMIO:
// the videocc snapshot (the truth) is read only when a raise is being considered, i.e. at most a
// handful of times per session. `want` is a CalcKonaDecoderOppLevel() result (0..3), 0 is a
// no-op here because lowering is the close path's job.
BOOL AutoOppRaise(UINT32 want, UINT32 width, UINT32 height, UINT32 fps, UINT32 frame_bytes) {
  if (want == 0u || want <= g_opp_applied) return false;
  Iris2Device* const d = Device();
  if (!d->booted()) return false;
  // Re-sync the cache with the real corner before committing to a raise, so a corner set from
  // outside this file (or a failed boot-time vote) cannot leave the cache lying.
  const UINT32 current = CurrentOppLevel();
  if (current != g_opp_applied) g_opp_applied = current;
  if (want <= current) return false;
  // A refused vote is logged and ignored: the session keeps running on the current corner.
  const INT32 rc = d->SetOppLevel(want);
  if (rc == 0) g_opp_applied = want;
#if defined(KERNEL)
  DaguVideoPublishMonitorFreq();
#endif
  d->Log("[vid] opp auto up %u (%s %uMHz) for %ux%u@%ufps b=%u rc=%d", (unsigned)want,
         kIris2OppTable[want].name, (unsigned)(kVpuRatesHz[want] / 1000000ull), (unsigned)width,
         (unsigned)height, (unsigned)fps, (unsigned)frame_bytes, (int)rc);
  return (rc == 0) ? true : false;
}

}  // namespace

// --- v151/v152 automatic OPP lifecycle -------------------------------------
//
// Caller contract (services/AppleD5500.cpp): one AutoOppOnSessionOpen() for every hardware session
// the service actually opened, one AutoOppOnDecodeFrame() per submitted access unit, one
// AutoOppOnSessionClose(remaining) for every session it closed, all while it holds its one
// hardware lock. `remaining_active_sessions` is passed in, never sampled here, so an IOKit
// clientClose()/teardown ordering can never make the count drift.
//
// Policy: monotone up within a session (a second, smaller session must never pull the corner out
// from under a running 4K stream), never down mid-frame; only the last close lowers to LOW_SVS.

VOID AutoOppOnSessionOpen(UINT32 width, UINT32 height, UINT32 initial_fps) {
#if defined(KERNEL)
  DaguVideoPublishMonitorFreq(); /* keep the frequency push slot live across early returns */
#endif
  const UINT64 px = static_cast<UINT64>(width) * static_cast<UINT64>(height);
  if (px > kAutoOppPixelsAbove1080p && g_auto_high_sessions != 0xFFFFFFFFu) {
    ++g_auto_high_sessions;  // display only: how many >1080p sessions are open
  }
  if (g_opp_manual_lock) return;
  // No frame size exists yet, so this is the header-only estimate; the per-frame calls refine it.
  (void)AutoOppRaise(CalcKonaDecoderOppLevel(width, height, initial_fps, 0u), width, height,
                     initial_fps, 0u);
#if defined(KERNEL)
  DaguVideoPublishMonitorActive();
#endif
}

VOID AutoOppOnDecodeFrame(UINT32 width, UINT32 height, UINT32 fps, UINT32 frame_bytes) {
#if defined(KERNEL)
  /* The encoder opens its hardware slot after AutoOppOnSessionOpen(); the first frame is the
   * earliest point this TU sees the new count, so refresh here (no-op when unchanged). */
  DaguVideoPublishMonitorActive();
#endif
  if (g_opp_manual_lock) return;          // pinned: one compare, no MMIO, no vote
  if (g_opp_applied >= kKonaVpuRateCount - 1u) return;  // already at NOM: cannot go higher
  const UINT32 want = CalcKonaDecoderOppLevel(width, height, fps, frame_bytes);
  (void)AutoOppRaise(want, width, height, fps, frame_bytes);
}

VOID AutoOppOnSessionClose(UINT32 remaining_active_sessions) {
#if defined(KERNEL)
  DaguVideoPublishMonitorActive(); /* the caller already closed the slot */
  DaguVideoPublishMonitorFreq();   /* keep the frequency push slot live across early returns */
#endif
  if (remaining_active_sessions != 0u) return;  // another session still runs: hold the corner
  g_auto_high_sessions = 0u;                    // last session gone -> no high-res session left
  if (g_opp_manual_lock) return;
  Iris2Device* const d = Device();
  if (!d->booted()) return;
  if (CurrentOppLevel() == 0u) return;  // already at LOW_SVS
  const INT32 rc = d->SetOppLevel(0u);
  if (rc == 0) {
    g_opp_applied = 0u;
    g_opp = 0u;  // automatic mode: the boot target is the low corner again
  }
#if defined(KERNEL)
  DaguVideoPublishMonitorFreq(); /* corner may have dropped */
#endif
  d->Log("[vid] opp auto idle -> 0 (LOW_SVS 240MHz) rc=%d", (int)rc);
}

BOOL OppManualLock() { return g_opp_manual_lock; }

// v155 (M5.1): `dagu-video-enc`. Read by `video.status` so a boot that opted out says so instead of
// looking like a failed publish.
BOOL EncServiceEnabled() { return (g_enc_enabled != 0u) ? TRUE : FALSE; }

}  // namespace dagu_video

// ---------------------------------------------------------------------------
// Kernel module entry
// ---------------------------------------------------------------------------
// Called exactly once from the boot thread through XNU's bsd/kern/bsd_init.c:
// patches/xnu/dagu-board-bsd-init.patch weak-calls dagu_board_init_run_bsd(), whose
// DaguBoardInit manifest runs this as L3 "video" (prio 20), right after L3 "gpu_bringup".
// Video is a standalone module: package/Display/ carries no reference to it at all.
//
// The call installs no OSMetaClass and takes neither sKextLock nor sStalledClassesLock, so it
// cannot deadlock against kext loading the way a nested OSKextLoadKextWithIdentifier can.
//
// BOOT TIMING: `dagu-video` is absent or 0 on this board, so the normal boot parses the
// arguments and returns after one DEBUG line -- no register read, no rail vote, no thread.
// When it *is* set, the PAS 9 / HFI bring-up below runs synchronously on this boot thread,
// exactly as it did from the old Display late-probe call site: an opt-in boot cost, not a
// default one.  There is deliberately no kernel thread and no deferred work item -- the
// module owns no lock that would need one, and a thread spawned from bsd_init would only add
// a second boot ordering to reason about.  `video.bringup` still runs it on demand from the
// USB console.
#if defined(KERNEL)
static VOID RegisterVideoMonitorNodes(VOID);
extern "C" VOID dagu_board_init_run_early(VOID) __attribute__((weak_import));
#endif

extern "C" void dagu_video_module_init(void) {
  using namespace dagu_video;
  // Idempotent, lock-free once-guard: bsd_init calls this once, and a second entry (a future
  // call site, a re-entrant boot path) must be a no-op rather than a second hardware bring-up.
  if (__atomic_exchange_n(&g_module_init_started, 1u, __ATOMIC_ACQ_REL) != 0u) return;
  g_module_init_runs++;

#if defined(KERNEL)
  // Wave 4 W4-2 (D8-3, A1, A5): bsd_init runs L0..L3 before launchd through the single board
  // hook (patches/xnu/dagu-board-bsd-init.patch -> dagu_board_init_run_bsd), so L0/L1 are
  // already ran when Video's L3 hook executes and this dispatch is an idempotent no-op.
  // It still matters for the standalone path (no board archive): fall back to hw_mon_init().
  if (dagu_board_init_run_early) dagu_board_init_run_early(); else hw_mon_init();
  RegisterVideoMonitorNodes();
  DaguVideoPublishMonitorState();
#endif

  UINT32 mask = g_mask;
  UINT32 bypass = g_bypass;
  UINT32 opp = g_opp;
  UINT32 zc = g_zc_enabled;
  UINT32 invclean_gate = g_zc_invclean_gate;
  UINT32 enc_enabled = g_enc_enabled;
  UINT32 enc_hevc = g_enc_hevc;
  UINT32 enc_max = g_enc_max;
  // v151: only an explicit, in-range `dagu-video-opp=` pins a corner. No bootarg means automatic:
  // the corner follows the workload (4K -> NOM, idle -> LOW_SVS).
  BOOL opp_explicit = false;
#if !defined(DAGU_VIDEO_HOST_TEST)
  {
    UINT32 value = 0u;
    if (PE_parse_boot_argn("dagu-video", &value, sizeof(value))) mask = value;
    value = 0u;
    if (PE_parse_boot_argn("dagu-video-smmu-bypass", &value, sizeof(value))) bypass = value;
    value = 0u;
    if (PE_parse_boot_argn("dagu-video-opp", &value, sizeof(value))) {
      // Out of range is treated as "not specified": the safe default is 720 MHz, never a
      // corner whose rail the boot chain did not vote.
      opp = (value < kIris2OppCount) ? value : 0u;
      if (value >= kIris2OppCount) {
        Device()->Log("dagu-video-opp=%u invalid (0..%u), using 0", (unsigned)value,
                      (unsigned)(kIris2OppCount - 1u));
      } else {
        opp_explicit = true;
      }
    }
    // v152: `dagu-video-zc=0` opts out of zero-copy NV12 for this boot (default 1). `zc` is
    // seeded from the current value, so an absent argument leaves the fast path on.
    value = 0u;
    if (PE_parse_boot_argn("dagu-video-zc", &value, sizeof(value))) zc = (value != 0u) ? 1u : 0u;
    // v153: `dagu-video-invclean-gate=0` forces unconditional `dc civac` before first SMMU map.
    value = 0u;
    if (PE_parse_boot_argn("dagu-video-invclean-gate", &value, sizeof(value))) {
      invclean_gate = (value != 0u) ? 1u : 0u;
    }
    // v155 (M5.1): the VideoToolbox paravirtualized encoder service. Every one of the three has a
    // usable default (on / HEVC on / 2 sessions), so an absent argument changes nothing; the seeds
    // above are those defaults, which is also what the host tests see.
    value = 0u;
    if (PE_parse_boot_argn("dagu-video-enc", &value, sizeof(value))) {
      enc_enabled = (value != 0u) ? 1u : 0u;
    }
    value = 0u;
    if (PE_parse_boot_argn("dagu-video-enc-hevc", &value, sizeof(value))) {
      enc_hevc = (value != 0u) ? 1u : 0u;
    }
    value = 0u;
    if (PE_parse_boot_argn("dagu-video-enc-max", &value, sizeof(value))) {
      // Clamped here rather than in the service: an out-of-range boot arg is a typo, and the safe
      // reading of a typo is "one session", never "the 6-slot pool".
      enc_max = value;
      if (enc_max < 1u) enc_max = 1u;
      if (enc_max > 4u) enc_max = 4u;
    }
  }
#endif
  g_mask = mask;
  g_bypass = bypass ? 1u : 0u;
  g_opp = opp;
  g_zc_enabled = zc;
  g_zc_invclean_gate = invclean_gate;
  g_enc_enabled = enc_enabled;
  g_enc_hevc = enc_hevc;
  g_enc_max = enc_max;
  g_opp_manual_lock = opp_explicit;

  Iris2Device* device = Device();
  if (mask == 0u) {
    // The default.  Nothing is mapped, no rail is voted, no register is read.
    device->Log("idle (dagu-video=0; use `video.bringup` to run it on demand)");
    return;
  }
  if ((mask & 1u) == 0u && (mask & 2u) == 0u) {
    // bit2 alone means "verbose, but do not boot" - accept it and say so.
    device->Log("verbose-only (dagu-video=0x%x); no bring-up requested", (unsigned)mask);
    device->SetVerbose(true);
    return;
  }
  device->SetVerbose((mask & 4u) != 0u);
  device->Log("module_init mask=0x%x smmu_bypass=%u", (unsigned)mask, (unsigned)g_bypass);

  const INT32 rc = BringUp();
  if (rc != kDevOk) {
    device->Log("module_init: bring-up failed rc=%d", (int)rc);
    return;
  }
  if ((mask & 2u) != 0u) {
    const INT32 src = RunH264SelfTest(device, &g_selftest);
    (void)src;
    SetSelfTestResult(src);
  }
  // Optional IOKit-facing half: M2 Wave 2's AppleD5500 publishes its IOService from here when
  // that archive is linked.  Weak, so a build without it stays quiet and the module keeps
  // working through the `video.*` console family alone.  The service owns every IOKit detail;
  // this call only hands it the "bring-up succeeded" moment.
  if (&dagu_video_service_publish) dagu_video_service_publish();
  // v155 (M5.1): the VideoToolbox paravirtualized encoder service. Same weak contract and same
  // place -- after a *successful* bring-up, so the service can never advertise an encoder over a
  // device that did not boot. The guest gates the whole paravirt encoder path on one dispatch_once
  // per process, so publishing here (boot thread, before videocodecd starts) is what makes
  // `_vtLoadParavirtualizedVideoEncoders` find us at all.
  if (&dagu_video_enc_service_publish) {
    if (g_enc_enabled != 0u) {
      if (&dagu_video_enc_service_config) {
        dagu_video_enc_service_config((g_enc_hevc != 0u) ? TRUE : FALSE, g_enc_max);
      }
      dagu_video_enc_service_publish();
      device->Log("module_init: VtParavirt enc service published (hevc=%u max=%u)",
                  (unsigned)g_enc_hevc, (unsigned)g_enc_max);
    } else {
      device->Log("module_init: VtParavirt enc service disabled (dagu-video-enc=0)");
    }
  }
  device->Log("module_init: done");
}

#if defined(DAGU_VIDEO_HOST_TEST)
extern "C" void ResetModuleInitForHostTest(void) {
  using namespace dagu_video;
  // Host tests only: one process exercises the idle path and then the enabled path.
  __atomic_store_n(&g_module_init_started, 0u, __ATOMIC_RELEASE);
}
#endif

// ---------------------------------------------------------------------------
// `video.*` console family
// ---------------------------------------------------------------------------
namespace dagu_video {
namespace {

void PrintStatus(void (*out)(VOID*, const char*), VOID* ctx) {
  Iris2Device* d = dagu_video::Device();
  const DeviceStats& stats = d->counters();
  Emit(out, ctx, "[vid] bootarg dagu-video=0x%x bypass=%u module_init=%u selftest=%u\r\n",
       (unsigned)dagu_video::BootMask(), (unsigned)dagu_video::SmmuBypass(),
       (unsigned)dagu_video::ModuleInitRuns(), (unsigned)g_selftest_valid);
  Emit(out, ctx, "[vid] state booted=%u pc_ready=%u ctrl_status=0x%08x ctrl_err=0x%08x "
                 "version=\"%s\"\r\n",
       (unsigned)(d->booted() ? 1u : 0u), (unsigned)d->pc_ready_seen,
       (unsigned)stats.ctrl_status_boot, (unsigned)stats.ctrl_status_error,
       (d->version()[0] != '\0') ? d->version() : "none");
  Emit(out, ctx, "[vid] hfi cmd=%u msg=%u dbg=%u timeouts=%u sys_init=%u err=%u "
                 "sess_init=%u last_err=0x%x\r\n",
       (unsigned)stats.cmd_sent, (unsigned)stats.msg_read, (unsigned)stats.dbg_read,
       (unsigned)stats.queue_timeouts, (unsigned)stats.sys_init_done,
       (unsigned)stats.sys_init_error, (unsigned)stats.session_init_done,
       (unsigned)stats.last_error);
  // Decoder/encoder capabilities the firmware advertised in SYS_INIT_DONE.  A zero
  // `dec` with valid=0 means the firmware did not report them (older build or a failed
  // SYS_INIT), which is exactly what a bring-up reader needs to tell apart.
  Emit(out, ctx, "[vid] caps valid=%u dec=0x%08x enc=0x%08x max_sess=%u\r\n",
       (unsigned)((d->sys_caps.has_codec_supported != false ||
                   d->sys_caps.has_max_sessions != false)
                      ? 1u
                      : 0u),
       (unsigned)d->sys_caps.dec_codecs, (unsigned)d->sys_caps.enc_codecs,
       (unsigned)d->sys_caps.max_sessions);
  const Iris2Session* p0 = d->PrimarySession();
  for (UINT32 i = 0; i < kDevMaxSessions; ++i) {
    if (d->sessions[i].in_use != 0u) { p0 = &d->sessions[i]; break; }
  }
  Emit(out, ctx, "[vid] sess sid=%u state=%s codec=0x%x %ux%u frame=%ux%u out=%u x %u "
                 "active=%u/%u peak=%u stray=%u\r\n",
       (unsigned)p0->sid, DeviceStateName(p0->session_state),
       (unsigned)p0->codec, (unsigned)p0->width, (unsigned)p0->height,
       (unsigned)p0->frame_width, (unsigned)p0->frame_height, (unsigned)p0->out_count,
       (unsigned)p0->out_size, (unsigned)d->ActiveSessionCount(),
       (unsigned)d->SessionCapacity(), (unsigned)d->PeakSessionCount(),
       (unsigned)d->stray_sid_msgs);
  Emit(out, ctx, "[vid] irq intid=%u attached=%u count=%u ack=%u spurious=%u wd=%u\r\n",
       (unsigned)stats.irq_intid, (unsigned)stats.irq_attached, (unsigned)stats.irq_count,
       (unsigned)stats.irq_ack, (unsigned)stats.irq_spurious,
       (unsigned)stats.irq_watchdog);
  Emit(out, ctx, "[vid] frames ebd=%u fbd=%u seq=%u insuff=%u last=%ux%u filled=%u "
                 "pic=0x%x flags=0x%08x\r\n",
       (unsigned)stats.ebd, (unsigned)stats.fbd, (unsigned)stats.seq_changed,
       (unsigned)stats.seq_changed_insufficient, (unsigned)stats.fbd_width,
       (unsigned)stats.fbd_height, (unsigned)stats.fbd_filled,
       (unsigned)stats.fbd_picture_type, (unsigned)stats.fbd_flags);
  if (g_selftest_valid != 0u) {
    Emit(out, ctx, "[vid] selftest %s frames=%u %ux%u y_crc=0x%08x y_nonzero=%u "
                   "uv_crc=0x%08x uv_nonzero=%u seq=%u ms=%u reason=\"%s\"\r\n",
         g_selftest.pass != 0u ? "PASS" : "FAIL", (unsigned)g_selftest.frames,
         (unsigned)g_selftest.width, (unsigned)g_selftest.height,
         (unsigned)g_selftest.y_crc32, (unsigned)g_selftest.y_nonzero,
         (unsigned)g_selftest.uv_crc32, (unsigned)g_selftest.uv_nonzero,
         (unsigned)g_selftest.seq_changes, (unsigned)g_selftest.elapsed_ms,
         g_selftest.reason);
  } else {
    Emit(out, ctx, "[vid] selftest not run (video.selftest)\r\n");
  }
  // M5.0 Wave 2: the encode half.  Only printed once it has run, so a build that never
  // encodes keeps the exact pre-M5.0 `video.status` line set.
  if (g_enc_selftest_valid != 0u) {
    Emit(out, ctx, "[vid] enctest %s rc=%d %s %ux%u stride=%u frames=%u bytes=%u "
                   "idr=%u sps=%u pps=%u vps=%u idr_nal=%u ms=%u loop=%u y_crc=0x%08x "
                   "reason=\"%s\"\r\n",
         g_enc_selftest.pass != 0u ? "PASS" : "FAIL", (int)g_enc_selftest.last_rc,
         g_enc_selftest.codec == iris2::codec::kHevc ? "hevc" : "h264",
         (unsigned)g_enc_selftest.width, (unsigned)g_enc_selftest.height,
         (unsigned)g_enc_selftest.use_stride_128, (unsigned)g_enc_selftest.frames_encoded,
         (unsigned)g_enc_selftest.total_bytes, (unsigned)g_enc_selftest.idr_bytes,
         (unsigned)g_enc_selftest.has_sps, (unsigned)g_enc_selftest.has_pps,
         (unsigned)g_enc_selftest.has_vps, (unsigned)g_enc_selftest.has_idr,
         (unsigned)g_enc_selftest.encode_ms, (unsigned)g_enc_selftest.loopback_pass,
         (unsigned)g_enc_selftest.loopback_y_crc32, g_enc_selftest.reason);
  }
  // M2 Wave 3's IOKit half. `published` is 1 only after AppleD5500 registered, `opens` counts user
  // clients that got past initWithTask(), `active` the ones still open, and frames/err are the
  // kSelDecodeFrame outcomes -- the four numbers a bring-up reader needs to tell "userland never
  // opened it" from "it opened and every frame failed".
  {
    const VideoServiceStats svc = ReadVideoServiceStats();
    if (svc.linked) {
      Emit(out, ctx,
           "[vid] service=AppleD5500 published=%u opens=%u active=%u frames=%u err=%u\r\n",
           (unsigned)svc.published, (unsigned)svc.opens, (unsigned)svc.active,
           (unsigned)svc.frames, (unsigned)svc.errors);
    } else {
      Emit(out, ctx, "[vid] service=AppleD5500 linked=0 (service archive not linked)\r\n");
    }
  }
  // v155 (M5.1): the VideoToolbox paravirtualization encoder service, in the same shape as the
  // AppleD5500 line above. `published` is 1 only after the driver registered, `opens` counts user
  // clients that got past initWithTask(), `active` the ones still open, and frames/err are the
  // `efrm` outcomes -- the four numbers that tell "videocodecd never opened it" apart from "it
  // opened and every frame failed". A boot with `dagu-video-enc=0` says disabled instead.
  {
    const VideoEncServiceStats enc = ReadEncServiceStats();
    if (enc.linked) {
      Emit(out, ctx,
           "[vid] service=VtParavirt published=%u opens=%u active=%u frames=%u err=%u\r\n",
           (unsigned)enc.published, (unsigned)enc.opens, (unsigned)enc.active,
           (unsigned)enc.frames, (unsigned)enc.errors);
    } else if (EncServiceEnabled() == FALSE) {
      Emit(out, ctx, "[vid] service=VtParavirt disabled (dagu-video-enc=0)\r\n");
    } else {
      Emit(out, ctx, "[vid] service=VtParavirt linked=0 (service archive not linked)\r\n");
    }
  }
  // v152: zero-copy telemetry. Printed once the feature is enabled (the default) or once a counter
  // has moved -- a `dagu-video-zc=0` boot that never decoded keeps the pre-v152 line set.
  {
    const UINT32 zc_hits = __atomic_load_n(&g_zc_hits, __ATOMIC_RELAXED);
    const UINT32 zc_fallbacks = __atomic_load_n(&g_zc_fallbacks, __ATOMIC_RELAXED);
    const UINT32 zc_mapped = __atomic_load_n(&g_zc_mapped, __ATOMIC_RELAXED);
    const UINT32 zc_inv_skips = __atomic_load_n(&g_zc_invclean_skips, __ATOMIC_RELAXED);
    const UINT32 zc_inv_runs = __atomic_load_n(&g_zc_invclean_runs, __ATOMIC_RELAXED);
    if (g_zc_enabled != 0u || zc_hits != 0u || zc_fallbacks != 0u || zc_mapped != 0u) {
      Emit(out, ctx,
           "[vid] zc enabled=%u hits=%u fallbacks=%u mapped=%u invgate=%u invskip=%u/%u\r\n",
           (unsigned)g_zc_enabled, (unsigned)zc_hits, (unsigned)zc_fallbacks,
           (unsigned)zc_mapped, (unsigned)g_zc_invclean_gate, (unsigned)zc_inv_skips,
           (unsigned)(zc_inv_skips + zc_inv_runs));
    }
  }
  // v143: one microsecond breakdown line, but only once a frame was measured -- an unopened
  // decoder prints nothing here (`video.perf` is the command that always answers).
  {
    const VideoServicePerf perf = ReadVideoServicePerf();
    if (perf.linked && perf.frames > 0u) EmitPerfLine(out, ctx, perf);
  }
}

void PrintRegs(void (*out)(VOID*, const char*), VOID* ctx) {
  Iris2Device* d = dagu_video::Device();
  const HwTransport* hw = d->transport();
  if (!d->hw_present() || hw->read32 == nullptr) {
    Emit(out, ctx, "[vid] regs unavailable: no MMIO transport (dagu-video=0?)\r\n");
    return;
  }
#if !defined(DAGU_VIDEO_HOST_TEST)
  if (d->ucregion.valid == 0u) {
    Emit(out, ctx, "[vid] regs unavailable: vidc@0x0aa00000 not powered (run video.bringup first)\r\n");
    return;
  }
#endif
  struct Row {
    UINT32 offset;
    const char* name;
  };
  static const Row kRows[] = {
      {iris2::regs::kCtrlInit, "CTRL_INIT"},
      {iris2::regs::kCtrlStatus, "CTRL_STATUS"},
      {iris2::regs::kUcRegionAddr, "UC_REGION_ADDR"},
      {iris2::regs::kUcRegionSize, "UC_REGION_SIZE"},
      {iris2::regs::kQtblAddr, "QTBL_ADDR"},
      {iris2::regs::kQtblInfo, "QTBL_INFO"},
      {iris2::regs::kSfrAddr, "SFR_ADDR"},
      {iris2::regs::kMmapAddr, "MMAP_ADDR"},
      {iris2::regs::kVersionInfo, "VERSION_INFO"},
      {iris2::regs::kCpuCsH2xSoftIntEn, "H2XSOFTINTEN"},
      {iris2::regs::kCpuCsX2Rpmh, "X2RPMh"},
      {iris2::regs::kCpuIcSoftInt, "CPU_IC_SOFTINT"},
      {iris2::regs::kWrapperIntrStatus, "WRAPPER_INTR_STATUS"},
      {iris2::regs::kWrapperIntrMask, "WRAPPER_INTR_MASK"},
  };
  Emit(out, ctx, "[vid] regs base=0x%08x ucregion_va=%p iova=0x%08x dma=0x%llx\r\n",
       (unsigned)iris2::regs::kVenusBase, d->ucregion.va, (unsigned)d->ucregion.iova,
       (unsigned long long)d->ucregion.dma);
  for (UINT32 i = 0; i < sizeof(kRows) / sizeof(kRows[0]); i += 2u) {
    const UINT32 a = hw->read32(hw->ctx, kRows[i].offset);
    if (i + 1u < sizeof(kRows) / sizeof(kRows[0])) {
      const UINT32 b = hw->read32(hw->ctx, kRows[i + 1u].offset);
      Emit(out, ctx, "[vid] reg %-20s 0x%08x   %-20s 0x%08x\r\n", kRows[i].name,
           (unsigned)a, kRows[i + 1u].name, (unsigned)b);
    } else {
      Emit(out, ctx, "[vid] reg %-20s 0x%08x\r\n", kRows[i].name, (unsigned)a);
    }
  }
  Emit(out, ctx, "[vid] queue words=%u qtbl_ready=%u\r\n", (unsigned)d->queue_words,
       (unsigned)(d->QueueTable()->ready() ? 1u : 0u));
  if (d->QueueTable()->ready()) {
    const iris2::HfiQueueHeader* q0 = d->QueueTable()->Header(iris2::kCmdQIndex);
    const iris2::HfiQueueHeader* q1 = d->QueueTable()->Header(iris2::kMsgQIndex);
    const iris2::HfiQueueHeader* q2 = d->QueueTable()->Header(iris2::kDbgQIndex);
    if (q0 && q1 && q2) {
      Emit(out, ctx, "[vid] qhdr CMD(r=%u w=%u @0x%08x) MSG(r=%u w=%u @0x%08x) DBG(r=%u w=%u @0x%08x)\r\n",
           (unsigned)q0->qhdr_read_idx, (unsigned)q0->qhdr_write_idx, (unsigned)q0->qhdr_start_addr,
           (unsigned)q1->qhdr_read_idx, (unsigned)q1->qhdr_write_idx, (unsigned)q1->qhdr_start_addr,
           (unsigned)q2->qhdr_read_idx, (unsigned)q2->qhdr_write_idx, (unsigned)q2->qhdr_start_addr);
    }
  }
}

void PrintSelfTest(void (*out)(VOID*, const char*), VOID* ctx, INT32 rc) {
  Emit(out, ctx, "[vid] selftest %s rc=%d frames=%u %ux%u y_nonzero=%u y_crc=0x%08x "
                 "uv_nonzero=%u uv_crc=0x%08x stream=%u crc=0x%08x seq=%u ms=%u "
                 "reason=\"%s\"\r\n",
       g_selftest.pass != 0u ? "PASS" : "FAIL", (int)rc, (unsigned)g_selftest.frames,
       (unsigned)g_selftest.width, (unsigned)g_selftest.height,
       (unsigned)g_selftest.y_nonzero, (unsigned)g_selftest.y_crc32,
       (unsigned)g_selftest.uv_nonzero, (unsigned)g_selftest.uv_crc32,
       (unsigned)g_selftest.stream_bytes, (unsigned)g_selftest.stream_crc32,
       (unsigned)g_selftest.seq_changes, (unsigned)g_selftest.elapsed_ms,
       g_selftest.reason);
}

// --- `video.opp`: OPP table, RPMh rails, live corner switch --------------------------------
//
// Two shapes, one command:
//   video.opp          read-only. The AOP's mmcx.lvl / mx.lvl entries (addr + every level),
//                      the RPMh counters and the live videocc snapshot. Never writes a TCS
//                      and never writes videocc.
//   video.opp <0..3>   latch the corner (rail first when rising, PLL first when falling --
//                      Iris2Power owns that order) and print the verdict plus the readback.

const char* OppName(UINT32 opp) {
  return (opp < kIris2OppCount) ? kIris2OppTable[opp].name : "?";
}

UINT32 Bit(UINT32 value, UINT32 mask) { return ((value & mask) != 0u) ? 1u : 0u; }

// One ARC resource exactly as the AOP published it. QueryResource() is the read-only cmd-db
// path: it parses the reserved-memory image and never touches an Active TCS.
void PrintRpmhResource(void (*out)(VOID*, const char*), VOID* ctx, const char* name) {
  dagu_qcom::RpmhResource res;
  memset(&res, 0, sizeof(res));
  const INT32 rc = dagu_qcom::QueryResource(name, &res);
  if (rc != dagu_qcom::kRpmhOk) {
    Emit(out, ctx, "[vid] rpmh %-8s unavailable rc=%d (cmd-db window not mapped)\r\n", name,
         (int)rc);
    return;
  }
  Emit(out, ctx, "[vid] rpmh %-8s addr=0x%08x levels=%u\r\n", name, (unsigned)res.addr,
       (unsigned)res.level_count);
  char table[160];
  UINTN at = 0u;
  table[0] = '\0';
  for (UINT32 i = 0; i < res.level_count && i < dagu_qcom::kMaxLevels; ++i) {
    const int n = snprintf(table + at, sizeof(table) - at, "%s%u", (i == 0u) ? "" : ",",
                           (unsigned)res.levels[i]);
    if (n <= 0 || (UINTN)n >= sizeof(table) - at) break;
    at += (UINTN)n;
  }
  // `lvl[i]` is what the AOP holds at index i; an ARC request carries the INDEX, so this is
  // the table a vote is resolved against (LookupLevelIndex, never clamped).
  Emit(out, ctx, "[vid] rpmh %-8s lvl[0..%u]={%s}\r\n", name, (unsigned)res.level_count,
       table);
}

// The tracked-rail aggregates: applied_vlvl is what the hardware was last told, video is
// this client's own vote. On a powered-off block both read 0.
void PrintRpmhRails(void (*out)(VOID*, const char*), VOID* ctx) {
  dagu_qcom::RpmhStats stats;
  dagu_qcom::GetStats(&stats);
  Emit(out, ctx,
       "[vid] rpmh init=%u cmd_db=%u rsc=%u injected=%u sends=%u fails=%u to=%u busy=%u "
       "lto=%u tcs=[%u,%u] tracked=%u\r\n",
       (unsigned)(stats.initialized ? 1u : 0u), (unsigned)(stats.cmdDbReady ? 1u : 0u),
       (unsigned)(stats.rscReady ? 1u : 0u), (unsigned)(stats.backendInjected ? 1u : 0u),
       (unsigned)stats.sends, (unsigned)stats.failures, (unsigned)stats.timeouts,
       (unsigned)stats.busy, (unsigned)stats.lockTimeouts, (unsigned)stats.tcs_used[0],
       (unsigned)stats.tcs_used[1], (unsigned)stats.tracked);
  const UINT32 video = static_cast<UINT32>(dagu_qcom::RpmhClient::kVideo);
  for (UINT32 i = 0; i < stats.tracked && i < dagu_qcom::kMaxArcResources; ++i) {
    const dagu_qcom::RpmhTrackInfo& a = stats.arcs[i];
    Emit(out, ctx, "[vid] rpmh track %-8s addr=0x%08x applied=%u/%u video=%u\r\n", a.name,
         (unsigned)a.addr, (unsigned)a.applied_vlvl, (unsigned)a.applied_idx,
         (unsigned)a.client_vlvl[video]);
  }
}

// The live videocc readback. Every field is a raw register value, so `div(mvs0=2 /3)` is a
// measurement rather than the inference it used to be.
void PrintOppSnapshot(void (*out)(VOID*, const char*), VOID* ctx) {
  Iris2Power::Iris2ClockSnapshot snap;
  if (!dagu_video::Device()->ReadClockSnapshot(&snap)) {
    Emit(out, ctx, "[vid] opp snapshot unavailable (not booted; run video.bringup)\r\n");
    return;
  }
  Emit(out, ctx,
       "[vid] opp=%u (%s) mode=0x%08x opmode=0x%x lock=%u update=%u outctrl=%u\r\n",
       (unsigned)snap.opp, OppName(snap.opp), (unsigned)snap.pll_mode,
       (unsigned)snap.pll_opmode, (unsigned)Bit(snap.pll_mode, Iris2Power::kPllLockDet),
       (unsigned)Bit(snap.pll_mode, Iris2Power::kPllUpdate),
       (unsigned)Bit(snap.pll_mode, Iris2Power::kPllOutCtrl));
  Emit(out, ctx,
       "[vid] pll0 L=0x%02x alpha=0x%04x rcg(cfg=0x%08x cmd=0x%08x) "
       "div(mvs0=%u /%u, mvs0c=%u /%u)\r\n",
       (unsigned)snap.pll_l, (unsigned)snap.pll_alpha, (unsigned)snap.mvs0_cfg_rcgr,
       (unsigned)snap.mvs0_cmd_rcgr, (unsigned)snap.mvs0_div,
       (unsigned)(snap.mvs0_div + 1u), (unsigned)snap.mvs0c_div,
       (unsigned)(snap.mvs0c_div + 1u));
}

// Which corner is which, printed once so a console reader does not have to know the table.
void PrintOppTable(void (*out)(VOID*, const char*), VOID* ctx) {
  for (UINT32 i = 0; i < kIris2OppCount; ++i) {
    const Iris2OppEntry& e = kIris2OppTable[i];
    Emit(out, ctx,
         "[vid] opp%d %-7s rcg=%uMHz vpu=%uMHz L=0x%02x alpha=0x%04x mmcx=%u mx=%u\r\n",
         (int)i, e.name, (unsigned)e.rcg_mhz, (unsigned)e.vpu_mhz, (unsigned)e.pll_l,
         (unsigned)e.pll_alpha, (unsigned)e.mmcx_vlvl, (unsigned)e.mx_vlvl);
  }
}

// How many user clients currently hold the decoder open. A live PLL latch is glitch-free, but
// a console reader wants to know whether a switch happened mid-stream.
UINT32 ActiveSessions() { return ReadVideoServiceStats().active; }

void PrintOpp(void (*out)(VOID*, const char*), VOID* ctx) {
  Iris2Device* d = dagu_video::Device();
  // v151: `mode=` says whether the workload scheduler may move the corner and `hi_sess=` how many
  // >1080p sessions are open since the last all-closed. The older columns keep their order and
  // spelling so the existing console assertions still match.
  const UINT32 opp_state = d->running() ? state::kRunning : d->PrimarySession()->session_state;
  Emit(out, ctx, "[vid] opp target=%u mode=%s hi_sess=%u active=%u state=%s booted=%u\r\n",
       (unsigned)dagu_video::TargetOpp(), (g_opp_manual_lock != false) ? "manual" : "auto",
       (unsigned)g_auto_high_sessions, (unsigned)ActiveSessions(),
       DeviceStateName(opp_state), (unsigned)(d->booted() ? 1u : 0u));
  PrintOppTable(out, ctx);
  PrintRpmhResource(out, ctx, "mmcx.lvl");
  PrintRpmhResource(out, ctx, "mx.lvl");
  PrintRpmhRails(out, ctx);
  PrintOppSnapshot(out, ctx);
}

// Strict "<0..3>" parse. No atoi(): "video.opp 3junk", "video.opp -1" and "video.opp 1 2"
// must all be refused rather than silently become a corner.
BOOL ParseOppLevel(const char* arg, UINT32* out) {
  while (*arg == ' ' || *arg == '\t') arg++;
  if (*arg < '0' || *arg > '9') return false;
  const UINT32 level = static_cast<UINT32>(*arg - '0');
  arg++;
  while (*arg == ' ' || *arg == '\t') arg++;
  if (*arg != '\0') return false;
  if (level >= kIris2OppCount) return false;
  *out = level;
  return true;
}

// Exact "auto": no atoi-like tolerance, same strictness as ParseOppLevel (so "video.opp autox",
// "video.opp auto 1" are refused rather than half-understood).
BOOL ParseOppAuto(const char* arg) {
  while (*arg == ' ' || *arg == '\t') arg++;
  if (strncmp(arg, "auto", 4) != 0) return false;
  arg += 4;
  while (*arg == ' ' || *arg == '\t') arg++;
  return (*arg == '\0') ? true : false;
}

BOOL SwitchOpp(void (*out)(VOID*, const char*), VOID* ctx, UINT32 level) {
  Iris2Device* d = dagu_video::Device();
  if (!d->booted()) {
    Emit(out, ctx, "[vid] opp refused: not booted (run video.bringup first)\r\n");
    return false;
  }
  // `active` is printed, not gated on: the Lucid latch is a hardware glitch-free update, so
  // switching between frames is legal. The line tells the reader what state the switch
  // happened in (the intended bring-up walk is: idle `video.opp 1` -> play frame 9 ->
  // `video.opp 2` -> `video.opp 3`).
  const UINT32 active = ActiveSessions();
  Emit(out, ctx, "[vid] opp switch %u (%s) active=%u%s\r\n", (unsigned)level,
       OppName(level), (unsigned)active,
       (active != 0u) ? " (mid-stream: PLL0 dynamic latch)" : " (idle)");
  const INT32 rc = d->SetOppLevel(level);
  const BOOL latched = (rc == 0) ? true : false;
  if (rc != 0) {
    Emit(out, ctx, "[vid] opp rc=%d refused; corner unchanged\r\n", (int)rc);
  } else {
    // v151: a latched manual corner also becomes the target a later `video.bringup` boots to.
    g_opp = level;
    g_opp_applied = level;
#if defined(KERNEL)
    DaguVideoPublishMonitorFreq();
#endif
    Emit(out, ctx, "[vid] opp rc=0 latched\r\n");
  }
  PrintOppSnapshot(out, ctx);
  PrintRpmhRails(out, ctx);
  return latched;
}

// `video.opp auto` (v151): hand the corner back to the workload scheduler. With nothing open this
// falls back immediately, exactly as the last session close would have; with a session running it
// holds the current corner and the scheduler takes over at the close.
void UseAutoOpp(void (*out)(VOID*, const char*), VOID* ctx) {
  g_opp_manual_lock = false;
  g_auto_high_sessions = 0u;
  Iris2Device* const d = dagu_video::Device();
  const UINT32 active = ActiveSessions();
  if (active == 0u && d->booted() && CurrentOppLevel() != 0u) {
    const INT32 rc = d->SetOppLevel(0u);
    if (rc == 0) {
      g_opp = 0u;
      g_opp_applied = 0u;
    }
#if defined(KERNEL)
    DaguVideoPublishMonitorFreq();
#endif
    Emit(out, ctx, "[vid] opp mode=auto idle -> 0 (LOW_SVS 240MHz) rc=%d\r\n", (int)rc);
    PrintOppSnapshot(out, ctx);
    PrintRpmhRails(out, ctx);
    return;
  }
  Emit(out, ctx, "[vid] opp mode=auto hi_sess=0 active=%u%s\r\n", (unsigned)active,
       (active != 0u) ? " (corner held until the last session closes)" : "");
}

// --- `video.enctest`: the hardware ENCODE self-test (+ loopback decode) ------------------
//
// Token grammar, order-free, space separated:
//   hevc | h264        codec (default H.264)
//   1080p | 720p | 480p | 128x128   geometry (default 128x128)
//   128s | stride128   use the NV12_128 input geometry (128/32/128/16) instead of the
//                      kona arm64 default 512/512/512/256 - the spec's one open question,
//                      so the first thing to try if the picture is sheared on silicon
//   noloop             skip the loopback decode (encode only)
// Anything else is refused by name rather than ignored: a typo must not silently run the
// default case and report PASS for a test the caller did not ask for.
struct EncTestArgs {
  UINT32 codec;
  UINT32 width;
  UINT32 height;
  UINT32 use_stride_128;
  UINT32 loopback;
};

// Match `token` against `word` for exactly `word`'s length, ending the token there.
BOOL TokenIs(const char* token, UINT32 len, const char* word) {
  const UINT32 n = static_cast<UINT32>(strlen(word));
  if (len != n) return false;
  return strncmp(token, word, n) == 0;
}

BOOL ParseEncTestArgs(const char* arg, EncTestArgs* out, CHAR8* bad, UINT32 bad_len) {
  if (out == nullptr) return false;
  out->codec = iris2::codec::kH264;
  out->width = 128u;
  out->height = 128u;
  out->use_stride_128 = 0u;
  out->loopback = 1u;
  if (arg == nullptr) return true;

  const char* p = arg;
  while (*p == ' ' || *p == '\t') p++;
  while (*p != '\0') {
    const char* start = p;
    while (*p != '\0' && *p != ' ' && *p != '\t') p++;
    const UINT32 len = static_cast<UINT32>(p - start);
    if (len != 0u) {
      BOOL ok = true;
      if (TokenIs(start, len, "hevc") || TokenIs(start, len, "h265")) {
        out->codec = iris2::codec::kHevc;
      } else if (TokenIs(start, len, "h264") || TokenIs(start, len, "avc")) {
        out->codec = iris2::codec::kH264;
      } else if (TokenIs(start, len, "1080p")) {
        out->width = 1920u;
        out->height = 1080u;
      } else if (TokenIs(start, len, "720p")) {
        out->width = 1280u;
        out->height = 720u;
      } else if (TokenIs(start, len, "480p")) {
        out->width = 640u;
        out->height = 480u;
      } else if (TokenIs(start, len, "128x128") || TokenIs(start, len, "128")) {
        out->width = 128u;
        out->height = 128u;
      } else if (TokenIs(start, len, "128s") || TokenIs(start, len, "stride128")) {
        out->use_stride_128 = 1u;
      } else if (TokenIs(start, len, "noloop")) {
        out->loopback = 0u;
      } else if (TokenIs(start, len, "loop")) {
        out->loopback = 1u;
      } else {
        ok = false;
      }
      if (!ok) {
        if (bad != nullptr && bad_len != 0u) {
          UINT32 n = 0u;
          while (n + 1u < bad_len && n < len) {
            bad[n] = start[n];
            ++n;
          }
          bad[n] = '\0';
        }
        return false;
      }
    }
    while (*p == ' ' || *p == '\t') p++;
  }
  return true;
}

void PrintEncSelfTest(void (*out)(VOID*, const char*), VOID* ctx, INT32 rc) {
  Emit(out, ctx, "[vid] enctest %s rc=%d %s %ux%u stride=%u frames=%u bytes=%u "
                 "idr=%u idr_crc=0x%08x sps=%u pps=%u vps=%u idr_nal=%u ms=%u "
                 "loop=%u y_nonzero=%u y_crc=0x%08x uv_nonzero=%u uv_crc=0x%08x "
                 "reason=\"%s\"\r\n",
       g_enc_selftest.pass != 0u ? "PASS" : "FAIL", (int)rc,
       g_enc_selftest.codec == iris2::codec::kHevc ? "hevc" : "h264",
       (unsigned)g_enc_selftest.width, (unsigned)g_enc_selftest.height,
       (unsigned)g_enc_selftest.use_stride_128, (unsigned)g_enc_selftest.frames_encoded,
       (unsigned)g_enc_selftest.total_bytes, (unsigned)g_enc_selftest.idr_bytes,
       (unsigned)g_enc_selftest.idr_crc32, (unsigned)g_enc_selftest.has_sps,
       (unsigned)g_enc_selftest.has_pps, (unsigned)g_enc_selftest.has_vps,
       (unsigned)g_enc_selftest.has_idr, (unsigned)g_enc_selftest.encode_ms,
       (unsigned)g_enc_selftest.loopback_pass,
       (unsigned)g_enc_selftest.loopback_y_nonzero,
       (unsigned)g_enc_selftest.loopback_y_crc32,
       (unsigned)g_enc_selftest.loopback_uv_nonzero,
       (unsigned)g_enc_selftest.loopback_uv_crc32, g_enc_selftest.reason);
}

void PrintHelp(void (*out)(VOID*, const char*), VOID* ctx) {
  // v151: `auto` is the default; both the new spelling and the old bracket form are printed so
  // the existing test_iris2_session.cpp `video.opp [0..3]` assertion keeps matching.
  Emit(out, ctx,
       "[vid] video.status | video.regs | video.bringup | video.opp [0..3|auto] "
       "(also: video.opp [0..3])\r\n");
  Emit(out, ctx, "[vid] video.selftest[ 1080p] | video.enctest[ hevc|1080p|128s|noloop] | "
                 "video.publish | video.perf | video.shutdown | video.help\r\n");
  Emit(out, ctx, "[vid] bootargs: dagu-video=<mask> dagu-video-smmu-bypass=<0|1> "
                 "dagu-video-opp=<0..3> (absent = opp auto)\r\n");
  // v155 (M5.1): the VideoToolbox paravirtualized encoder service. Its own line, so every
  // pre-existing `video.help` assertion keeps matching the lines it was written against.
  Emit(out, ctx, "[vid] video.encpublish | bootargs: dagu-video-enc=<0|1> "
                 "dagu-video-enc-hevc=<0|1> dagu-video-enc-max=<1..4>\r\n");
}

// Token compare that also accepts the command ending right after the token.
BOOL Is(const char* token, const char* word) {
  const UINTN n = strlen(word);
  return strncmp(token, word, n) == 0 &&
         (token[n] == '\0' || token[n] == ' ' || token[n] == '\t');
}

}  // namespace
}  // namespace dagu_video

extern "C" BOOL dagu_video_handle_command(const char* cmd, void (*out)(VOID*, const char*),
                                          VOID* ctx) {
  using namespace dagu_video;
  if (cmd == nullptr) return false;
  while (*cmd == ' ' || *cmd == '\t') cmd++;
  if (strncmp(cmd, "video.", 6) != 0) return false;
  const char* sub = cmd + 6;

  if (Is(sub, "status")) {
    PrintStatus(out, ctx);
    return true;
  }
  if (Is(sub, "regs")) {
    PrintRegs(out, ctx);
    return true;
  }
  if (Is(sub, "bringup")) {
    const INT32 rc = BringUp();
    if (rc != kDevOk) {
      Emit(out, ctx, "[vid] bringup FAIL rc=%d\r\n", (int)rc);
    } else {
      Emit(out, ctx, "[vid] bringup ok booted=1 version=\"%s\"\r\n",
           Device()->version()[0] != '\0' ? Device()->version() : "none");
      PrintStatus(out, ctx);
    }
    return true;
  }
  if (Is(sub, "selftest")) {
    // `video.selftest` runs the 128x128 I_PCM smoke test; `video.selftest 1080p` runs the
    // real 1920x1080 H.264 stream through the same session path (Level 4.0).
    const CHAR8* arg = sub + 8;  // strlen("selftest")
    while (*arg == ' ' || *arg == '\t') arg++;
    const BOOL want_1080p = (strncmp(arg, "1080p", 5) == 0) &&
                            (arg[5] == '\0' || arg[5] == ' ' || arg[5] == '\t');
    INT32 rc = BringUp();
    if (rc != kDevOk) {
      Emit(out, ctx, "[vid] selftest skipped: bring-up rc=%d\r\n", (int)rc);
      return true;
    }
    rc = want_1080p ? RunH264SelfTest1080p(Device(), &g_selftest)
                    : RunH264SelfTest(Device(), &g_selftest);
    g_selftest_valid = 1u;
    PrintSelfTest(out, ctx, rc);
    return true;
  }
  if (Is(sub, "enctest")) {
    // M5.0 Wave 2: hardware ENCODE self-test.  Same bring-up/lock discipline as
    // `video.selftest`; the run picks a FREE session slot, so an active decode stream
    // keeps running and the console only warns when the table is full.
    const CHAR8* arg = sub + 7;  // strlen("enctest")
    while (*arg == ' ' || *arg == '\t') arg++;
    EncTestArgs enc_args;
    CHAR8 bad[24];
    bad[0] = '\0';
    if (!ParseEncTestArgs(arg, &enc_args, bad, sizeof(bad))) {
      Emit(out, ctx, "[vid] enctest refused: \"%s\" is not an option "
                     "(use hevc|h264|1080p|720p|480p|128x128|128s|noloop)\r\n",
           bad);
      return true;
    }
    INT32 rc = BringUp();
    if (rc != kDevOk) {
      Emit(out, ctx, "[vid] enctest skipped: bring-up rc=%d\r\n", (int)rc);
      return true;
    }
    if (Device()->FindFreeSessionSlot() >= Device()->SessionCapacity()) {
      Emit(out, ctx, "[vid] enctest refused: all %u session slots are in use\r\n",
           (unsigned)Device()->SessionCapacity());
      return true;
    }
    EncSelfTestOptions opt;
    DefaultEncSelfTestOptions(enc_args.codec, enc_args.width, enc_args.height, &opt);
    opt.use_stride_128 = enc_args.use_stride_128;
    opt.run_loopback_decode = enc_args.loopback;
    rc = RunEncodeSelfTest(Device(), opt, &g_enc_selftest);
    g_enc_selftest_valid = 1u;
    PrintEncSelfTest(out, ctx, rc);
    return true;
  }
  if (Is(sub, "publish")) {
    // Publishes the AppleD5500 IOService on demand. Same weak pair as `video.status`: without the
    // service archive the command still answers, it just says so instead of doing nothing.
    if (&dagu_video_service_publish) {
      dagu_video_service_publish();
      const VideoServiceStats svc = ReadVideoServiceStats();
      Emit(out, ctx,
           "[vid] publish service=AppleD5500 published=%u opens=%u active=%u frames=%u err=%u\r\n",
           (unsigned)svc.published, (unsigned)svc.opens, (unsigned)svc.active,
           (unsigned)svc.frames, (unsigned)svc.errors);
    } else {
      Emit(out, ctx, "[vid] publish: service archive not linked\r\n");
    }
    return true;
  }
  if (Is(sub, "encpublish")) {
    // v155 (M5.1): publish the VideoToolbox paravirtualization service on demand, with the boot
    // arguments this boot parsed (or their defaults). Same weak trio as `video.publish`: without
    // the archive the command still answers, it just says so.
    if (&dagu_video_enc_service_publish) {
      if (&dagu_video_enc_service_config) {
        // An explicit `video.encpublish` overrides `dagu-video-enc=0`: the operator asked for the
        // service by name, exactly like `video.publish` overrides nothing (it has no switch).
        dagu_video_enc_service_config((g_enc_hevc != 0u) ? TRUE : FALSE, g_enc_max);
      }
      dagu_video_enc_service_publish();
      const VideoEncServiceStats enc = ReadEncServiceStats();
      Emit(out, ctx,
           "[vid] encpublish service=VtParavirt published=%u opens=%u active=%u frames=%u "
           "err=%u (enc=%u hevc=%u max=%u)\r\n",
           (unsigned)enc.published, (unsigned)enc.opens, (unsigned)enc.active,
           (unsigned)enc.frames, (unsigned)enc.errors, (unsigned)g_enc_enabled,
           (unsigned)g_enc_hevc, (unsigned)g_enc_max);
    } else {
      Emit(out, ctx, "[vid] encpublish: VideoToolbox paravirt service archive not linked\r\n");
    }
    return true;
  }
  if (Is(sub, "perf")) {
    PrintPerf(out, ctx);
    return true;
  }
  if (Is(sub, "opp")) {
    const char* arg = sub + 3;  // strlen("opp")
    while (*arg == ' ' || *arg == '\t') arg++;
    if (*arg == '\0') {
      PrintOpp(out, ctx);  // 100% read-only: cmd-db + counters + videocc snapshot
      return true;
    }
    if (ParseOppAuto(arg)) {
      UseAutoOpp(out, ctx);  // v151: release the manual pin, fall back now when idle
      return true;
    }
    UINT32 level = 0u;
    if (!ParseOppLevel(arg, &level)) {
      // Claim the command (so the console does not walk on) but refuse the argument.
      Emit(out, ctx, "[vid] opp refused: \"%s\" is not a corner (use video.opp 0|1|2|3)\r\n",
           arg);
      return true;
    }
    // v151: an explicit corner pins the mode only after SetOppLevel actually succeeds; a refused
    // switch must not lock AutoOpp out. The refusal text above is deliberately unchanged (console
    // tests match it).
    if (SwitchOpp(out, ctx, level)) g_opp_manual_lock = true;
    return true;
  }
  if (Is(sub, "help")) {
    PrintHelp(out, ctx);
    return true;
  }
  if (Is(sub, "shutdown")) {
    const INT32 rc = Device()->Shutdown();
#if defined(KERNEL)
    DaguVideoPublishMonitorState();
#endif
    Emit(out, ctx, "[vid] shutdown rc=%d booted=%u\r\n", (int)rc,
         (unsigned)(Device()->booted() ? 1u : 0u));
    return true;
  }
  // `video.` prefix but nothing we own: still claim it so the console reports an unknown
  // video command instead of silently passing it to the next handler.
  Emit(out, ctx,
       "[vid] unknown command; try video.status|regs|bringup|opp[ 0..3]|selftest[ 1080p]|"
       "enctest[ hevc|1080p|128s|noloop]|publish|perf|shutdown|help\r\n");
  return true;
}

#if defined(KERNEL)
// ---------------------------------------------------------------------------------------------
// HWMonitor v3: `vpu.*` 只读节点。
//
// 全部复用本文件已有的只读状态：videocc 快照（ReadClockSnapshot）、OPP 表、以及
// AppleD5500 / VtParavirt 服务计数器（weak，缺档案时自然是 0）。没有第二份真相，也没有
// 新的 MMIO 访问路径 —— 与 `video.status` / `video.opp` 打印的是同一批数。
//
// 注册而不是新增 OID：驱动只调 hw_mon_register()，`kern.hw_mon_read` / `hwmon.read` /
// `hwmon.list` / HUD 立刻就看得见，HWMonitor 核心一行都不用改。
// ---------------------------------------------------------------------------------------------
namespace {

using namespace dagu_video;

// 当前生效的 VPU 角：videocc 快照是真相；读不到时退回本模块跟踪的目标角。
UINT32 VideoLiveOpp()
{
  Iris2Power::Iris2ClockSnapshot snap;
  if (Device()->ReadClockSnapshot(&snap)) return snap.opp;
  return TargetOpp();
}

UINT32 VideoLiveVpuMhz()
{
  const UINT32 opp = VideoLiveOpp();
  return (opp < kIris2OppCount) ? kIris2OppTable[opp].vpu_mhz : 0u;
}

BOOL VideoNodeActive(VOID*, UINT64* out)
{
  Iris2Device* const d = Device();
  const UINT32 active = d->booted() ? d->ActiveSessionCount() : 0u;
  *out = (active != 0u) ? 1u : 0u;
  return true;
}

BOOL VideoNodeOpp(VOID*, UINT64* out)
{
  *out = VideoLiveOpp();
  return true;
}

BOOL VideoNodeMhz(VOID*, UINT64* out)
{
  *out = VideoLiveVpuMhz();
  return true;
}

BOOL VideoNodeDecFrames(VOID*, UINT64* out)
{
  *out = ReadVideoServiceStats().frames;
  return true;
}

BOOL VideoNodeEncFrames(VOID*, UINT64* out)
{
  *out = ReadEncServiceStats().frames;
  return true;
}

BOOL VideoNodeErrors(VOID*, UINT64* out)
{
  *out = static_cast<UINT64>(ReadVideoServiceStats().errors) +
         static_cast<UINT64>(ReadEncServiceStats().errors);
  return true;
}

UINTN VideoNodeOppName(VOID*, CHAR8* buf, UINTN cap)
{
  if (buf == nullptr || cap == 0u) return 0u;
  const char* name = OppName(VideoLiveOpp());
  UINTN n = 0;
  while (name[n] != '\0' && n + 1u < cap) {
    buf[n] = name[n];
    ++n;
  }
  return n;
}

// 一行状态：与 `video.status` / `video.opp` 同源，但不逐行展开（节点值有上限）。
UINTN VideoNodeStatus(VOID*, CHAR8* buf, UINTN cap)
{
  if (buf == nullptr || cap == 0u) return 0u;
  Iris2Device* d = Device();
  const UINT32 opp = VideoLiveOpp();
  const UINT32 state_now = d->running() ? state::kRunning : d->PrimarySession()->session_state;
  const UINT64 errs = static_cast<UINT64>(ReadVideoServiceStats().errors) +
                      static_cast<UINT64>(ReadEncServiceStats().errors);
  const INT32 n = snprintf(
      buf, cap, "state=%s booted=%u opp=%u(%s) target=%u mode=%s active=%u dec=%u enc=%u err=%u",
      DeviceStateName(state_now), (unsigned)(d->booted() ? 1u : 0u), (unsigned)opp,
      OppName(opp), (unsigned)TargetOpp(), (g_opp_manual_lock != false) ? "manual" : "auto",
      (unsigned)ActiveSessions(), (unsigned)ReadVideoServiceStats().frames,
      (unsigned)ReadEncServiceStats().frames, (unsigned)errs);
  if (n <= 0) return 0u;
  return (static_cast<UINTN>(n) < cap) ? static_cast<UINTN>(n) : (cap - 1u);
}

void RegisterNodes()
{
    /* 型号/活跃/频率/错误数：前端总览的 BASIC 面。
     * OPP 与编解码帧数是 DETAIL；多行诊断行是 DEBUG（只有显式打开才会触发格式化）。 */
    (void)hw_mon_register_str("vpu.model", "vpu", "", HW_MON_LVL_BASIC,
                                "IRIS2 (AppleD5500 / VtParavirt)");

    struct Entry {
        const char* path;
        const char* unit;
        UINT32 level;
        HwMonReadU64Fn fn;
    };
    const Entry numeric[] = {
        {"vpu.active", "", HW_MON_LVL_BASIC, &VideoNodeActive},
        {"vpu.freq_mhz", "MHz", HW_MON_LVL_BASIC, &VideoNodeMhz},
        {"vpu.errors", "", HW_MON_LVL_BASIC, &VideoNodeErrors},
        {"vpu.opp", "", HW_MON_LVL_DETAIL, &VideoNodeOpp},
        {"vpu.dec_frames", "", HW_MON_LVL_DETAIL, &VideoNodeDecFrames},
        {"vpu.enc_frames", "", HW_MON_LVL_DETAIL, &VideoNodeEncFrames},
    };
    for (UINTN i = 0; i < sizeof(numeric) / sizeof(numeric[0]); ++i) {
        HwMonNodeDesc desc{};
        desc.path = numeric[i].path;
        desc.group = "vpu";
        desc.unit = numeric[i].unit;
        desc.kind = HW_MON_PULL;
        desc.level = numeric[i].level;
        desc.read_u64_fn = numeric[i].fn;
        (void)hw_mon_register(&desc);
    }

    HwMonNodeDesc desc{};
    desc.group = "vpu";
    desc.unit = "";
    desc.kind = HW_MON_PULL;
    desc.path = "vpu.opp_name";
    desc.level = HW_MON_LVL_DETAIL;
    desc.read_fn = &VideoNodeOppName;
    (void)hw_mon_register(&desc);

    /* 多行诊断：只有 DEBUG 打开时才可能被读（掩码关闭时回调根本不会被调用）。 */
    desc.path = "vpu.diag.status";
    desc.level = HW_MON_LVL_DEBUG;
    desc.read_fn = &VideoNodeStatus;
    (void)hw_mon_register(&desc);

    /* DaguDiag v2 `video` group: BASIC push slots. `video.active` is the live hardware
     * session count (decode + encode share the six-slot table) and `video.freq_mhz` is the
     * current VPU corner in MHz. Both are 0 before bring-up. multi_writer is set because the
     * session hooks (hardware lock) and the `video.opp` console run on different threads. */
    HwMonValueDesc vdesc{};
    vdesc.group = "video";
    vdesc.kind = HW_MON_U64;
    vdesc.level = HW_MON_LVL_BASIC;
    vdesc.perms = HW_MON_PERM_R;
    vdesc.multi_writer = 1u;
    vdesc.path = "video.freq_mhz";
    vdesc.unit = "MHz";
    gVideoFreqNode = hw_mon_register_value(&vdesc);
    vdesc.path = "video.active";
    vdesc.unit = "";
    gVideoActiveNode = hw_mon_register_value(&vdesc);
}

}  // namespace

/* ---- `video.*` value slot pump ------------------------------------------- */

/* Current VPU frequency: the live videocc snapshot is the truth; fall back to the target
 * corner if the transport cannot answer. Not booted -> 0 (no rail voted, no clock running). */
static VOID DaguVideoPublishMonitorFreq(VOID)
{
  if (gVideoFreqNode == HW_MON_INVALID_HANDLE) return;
  Iris2Device* const d = dagu_video::Device();
  UINT32 mhz = 0u;
  if (d->booted()) {
    Iris2Power::Iris2ClockSnapshot snap;
    const UINT32 opp = d->ReadClockSnapshot(&snap) ? snap.opp : dagu_video::TargetOpp();
    mhz = (opp < dagu_video::kIris2OppCount) ? dagu_video::kIris2OppTable[opp].vpu_mhz : 0u;
  }
  (void)hw_mon_publish_u64(gVideoFreqNode, (UINT64)mhz);
}

/* Active hardware sessions (decode + encode share Iris2Device's slot table). The cached value
 * makes the per-frame refresh a single compare when nothing changed. */
static VOID DaguVideoPublishMonitorActive(VOID)
{
  if (gVideoActiveNode == HW_MON_INVALID_HANDLE) return;
  Iris2Device* const d = dagu_video::Device();
  const UINT32 active = d->booted() ? d->ActiveSessionCount() : 0u;
  if (active == gVideoPublishedActive) return;
  gVideoPublishedActive = active;
  (void)hw_mon_publish_u64(gVideoActiveNode, (UINT64)active);
}

static VOID DaguVideoPublishMonitorState(VOID)
{
  DaguVideoPublishMonitorFreq();
  gVideoPublishedActive = 0xFFFFFFFFu; /* force the active slot through even if it is 0 */
  DaguVideoPublishMonitorActive();
}

static VOID RegisterVideoMonitorNodes(VOID) { RegisterNodes(); }
#endif  // KERNEL

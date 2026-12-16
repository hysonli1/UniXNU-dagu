// SPDX-License-Identifier: GPL-2.0-only
/*
 * DaguVideoEntry.h - the two kernel-side entry points for the Video package.
 *
 *   dagu_video_module_init()           boot-argument driven, one-shot bring-up
 *   dagu_video_handle_command(...)     the `video.*` family the USB CDC console forwards
 *
 * Both are `extern "C"` with plain C types so DaguUsbCdc.cpp can weak-import the command
 * handler exactly the way it weak-imports dagu_wifi_handle_command() and friends: the
 * console must answer every command it already owns on a build without this archive.
 *
 * VIDEO IS A STANDALONE MODULE
 *   dagu_video_module_init() is reached from XNU's bsd/kern/bsd_init.c through the single
 *   board hook patches/xnu/dagu-board-bsd-init.patch -> dagu_board_init_run_bsd(): the
 *   DaguBoardInit manifest runs it as L3 "video" (prio 20), right after L3 "gpu_bringup".
 *   Nothing in package/Display/ references this archive any more: the Video module owns its
 *   own entry point, takes no IOKit class, takes no sKextLock/sStalledClassesLock and does
 *   not depend on Display, Storage or the GPU having run first.  The companion optional entry point
 *   dagu_video_service_publish() (weak, defined by M2 Wave 2's AppleD5500 IOService) is
 *   called by this module after a successful opt-in bring-up, so the service publishes
 *   itself without this file ever knowing about IOKit.
 *
 * BOOT ARGUMENTS (mirroring `dagu-wifi` / `dagu-bt` shape)
 * ------------------------------------------------------
 *   dagu-video=<mask>              default 0 -> the module touches no hardware at all
 *     bit0 = 1   Boot(): power -> SMMU -> ucregion -> PAS 9 -> CTRL_STATUS -> SYS_INIT
 *                plus SYS_IMAGE_VERSION
 *     bit1 = 2   also run RunH264SelfTest() (implies bit0)
 *     bit2 = 4   verbose HFI packet logging (every command/response line)
 *   dagu-video-smmu-bypass=<0|1>   default 0 -> SMMU stage-1 with venus_ns SID 0x2100
 *   dagu-video-opp=<0|1|2|3>       default 0 -> LOW_SVS / 720 MHz, the corner XBL hands us.
 *                                  1..3 are SVS / SVS_L1 / NOM (the four legal corners of
 *                                  video_cc_mvs0_clk_src, videocc-kona.c:277-284). Applied
 *                                  after Boot()'s 720 MHz boost through the rail+PLL0 latch;
 *                                  a refusal only logs and leaves 720 MHz. `video.opp` moves
 *                                  corners live from the console.
 *
 * The default of 0 is deliberate: on a machine where nobody asked for video, this module
 * must not vote a rail, map a window or touch the SMMU.  `video.bringup` exists so the
 * bring-up can be run on demand from the console instead.
 */
#ifndef DAGU_VIDEO_DAGUVIDEOENTRY_H
#define DAGU_VIDEO_DAGUVIDEOENTRY_H

#include "types.h"

#include "Iris2Device.h"
#include "Iris2EncSelfTest.h"
#include "Iris2SelfTest.h"

namespace dagu_video {

// The one device instance.  Lazily Initialised on first use; before that it is a zeroed
// aggregate with no transport, which every method tolerates.
Iris2Device* Device();

// Boot-argument values as parsed by dagu_video_module_init().  `mask()` is what
// `video.status` prints.
UINT32 BootMask();
UINT32 SmmuBypass();
// `dagu-video-opp`: the corner Boot() tries after the 720 MHz boost (0..3, default 0).
UINT32 TargetOpp();

// v152: zero-copy NV12 (`dagu-video-zc=<1|0>`, default 1).
//
// With this on, services/AppleD5500.cpp maps the caller's IOSurface page by page into the SMMU and
// hands IRIS2 that IOVA, so the decoder DMAs a finished NV12 frame straight into the surface the
// userland already owns: no IRIS2-OPB -> IOSurface memcpy, no cache sweep of the destination. With
// it off (`dagu-video-zc=0`) AppleD5500 leaves every zero-copy backend hook null and the classic
// pre-queued internal OPB + CopyIris2Nv12ToSurface path runs exactly as it did before v152.
//
// Both the flag and the counters below live in this TU on purpose: the service archive then needs
// no new exported symbol, `host-service-stubs` needs no new stub, and `video.status` can print the
// numbers on a build that never linked the service at all.
BOOL ZeroCopyEnabled();

// v152 zero-copy telemetry, folded into `video.status` as one line:
//   RecordZeroCopyStat(hit)       one COMPLETED frame. hit=true: IRIS2 DMA'd it straight into the
//                                 surface (no copy); false: it was decoded into the internal OPB
//                                 and copied (the classic path).
//   RecordZeroCopyMapDelta(+/-1)  one foreign-surface SMMU mapping created (map) / released
//                                 (unmap). A steady stream is 1 per surface slot, not per frame.
// Lock-free (atomic RMW), never fail, never block: they are counters, not control flow.
VOID RecordZeroCopyStat(BOOL hit);
VOID RecordZeroCopyMapDelta(INT32 delta);

// v153: fail-closed `dc civac` skip gate for non-cacheable IOSurface pool pages
// (`dagu-video-invclean-gate=<1|0>`, default 1). When enabled, MapSurfaceIovaThunk probes
// pmap_cache_attributes on every 4 KB page of the surface and skips the ~4.5 ms `dc civac`
// only when EVERY kernel-managed DRAM page is VM_MEM_NOT_CACHEABLE. Setting `=0` forces
// the v152 unconditional `dc civac` path.
BOOL ZeroCopyInvCleanGateEnabled();
#if defined(DAGU_VIDEO_HOST_TEST)
VOID SetZeroCopyInvCleanGateForTest(BOOL enabled);
#endif
VOID RecordZeroCopyInvCleanStat(BOOL skipped);

// v151/v152 automatic OPP scheduling, aligned with the open-source kona kernel's
// msm_vidc_calc_freq_iris2() (techpack/video/msm/vidc/msm_vidc_clocks.c): the required VPU
// frequency is max(VPP, VSP, FW) cycles from the stream geometry, fps and compressed frame size,
// then rounded UP to the first of the four allowed VPU rates. The constants are kona's own
// (kona_codec_data H.264/HEVC decoder vpp=200 vsp=25, kona_common_data fw=326389 fw_vpp=44156).
//
// This TU is the pure, freestanding half: no IOKit, no allocation, no state. AppleD5500.cpp feeds
// it the session geometry at open and each frame's fps/annexb length, and owns the throttling.
UINT32 CalcKonaDecoderOppLevel(UINT32 width, UINT32 height, UINT32 fps, UINT32 frame_bytes);

// Lifecycle, called by services/AppleD5500.cpp under its one hardware lock:
//   AutoOppOnSessionOpen(w,h,fps)   first guess from the session header (no frame size yet).
//                                   Raises the corner when the estimate needs a higher one.
//   AutoOppOnDecodeFrame(w,h,...)   per-frame refinement from the real compressed size. It only
//                                   ever RAISES the corner (never lowers it mid-session) and does
//                                   nothing once the corner is already high enough, so a steady
//                                   stream costs two compares and no PLL write.
//   AutoOppOnSessionClose(n)        n == 0 votes LOW_SVS (opp 0) again; n > 0 holds the corner.
//
// Neither call ever fails a session or blocks playback: a refused vote is logged and playback
// continues on the current corner. All are no-ops while `video.opp <0..3>` (or an explicit
// `dagu-video-opp=`) has pinned a corner; `video.opp auto` releases that pin.
VOID AutoOppOnSessionOpen(UINT32 width, UINT32 height, UINT32 initial_fps = 30u);
VOID AutoOppOnDecodeFrame(UINT32 width, UINT32 height, UINT32 fps, UINT32 frame_bytes);
VOID AutoOppOnSessionClose(UINT32 remaining_active_sessions);

// TRUE while a corner has been pinned (`video.opp <0..3>` or an explicit `dagu-video-opp=`).
BOOL OppManualLock();

// v155 (M5.1 Wave 3): `dagu-video-enc=<0|1>` — whether this boot asked for the VideoToolbox
// paravirtualization encoder service (`AppleVideoToolboxParavirtualizationDriver`, published by
// services/VtParavirtService.cpp's own archive). Default 1 whenever `dagu-video` brings the module
// up, so the service appears by default and `dagu-video-enc=0` is the one-argument rollback to
// VideoToolbox's built-in codecs. Reported by `video.status`; the publish decision itself is made
// in dagu_video_module_init() so a failed bring-up can never publish a service over a dead device.
BOOL EncServiceEnabled();

// Programmatic override, for the host test only: the kernel build reads the real boot
// arguments in dagu_video_module_init() and never consults these.
VOID SetBootMask(UINT32 mask, UINT32 smmu_bypass);
VOID SetTargetOpp(UINT32 opp);

// Last self-test outcome, plus whether one has ever run.
const SelfTestResult* LastSelfTest(BOOL* ever_ran);

// Last `video.enctest` outcome (M5.0 Wave 2: the hardware ENCODE self-test, with the
// loopback decode), plus whether one has ever run.  Separate from the decode result on
// purpose: the two answer different questions and a caller may run either one first.
const EncSelfTestResult* LastEncSelfTest(BOOL* ever_ran);

// How many times dagu_video_module_init() has been entered (0 = never offered the boot
// arguments, e.g. `dagu-video` absent and the module never touched).
UINT32 ModuleInitRuns();

}  // namespace dagu_video

extern "C" {

// Called exactly once from XNU's bsd/kern/bsd_init.c (weak import), i.e. the Video module is
// started by the kernel itself and by nothing else.  Idempotent: a second entry is a no-op.
// A no-op unless `dagu-video` is set, so a build without the archive and a boot that does not
// opt in both behave exactly as before.
VOID dagu_video_module_init(void);

#if defined(DAGU_VIDEO_HOST_TEST)
// Host tests only (the kernel never sees this symbol): clears the once-guard so one process
// can exercise the idle path and then the enabled path.  Not a production reset.
VOID ResetModuleInitForHostTest(void);
#endif

// `video.status` / `video.regs` / `video.bringup` / `video.selftest` / `video.shutdown`.
// Returns true when the command belonged to this module (and was answered), false
// otherwise.
//
// The return type is `BOOL` because that is exactly what the caller declares:
// package/UsbDagu/DaguUsbCdc.cpp weak-imports this symbol as
// `extern "C" BOOL dagu_wifi_handle_command(...)` and `package/Common/types.h:41`
// defines BOOL as `BOOL`.  Under extern "C" the spelling has to match or the value the
// console tests is not the value this function returns.
BOOL dagu_video_handle_command(const char* cmd, void (*out)(VOID* ctx, const char* str),
                               VOID* ctx);

}  // extern "C"

#endif  // DAGU_VIDEO_DAGUVIDEOENTRY_H

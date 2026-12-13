// SPDX-License-Identifier: GPL-2.0-only
/*
 * DaguVideoEntry.h - the two kernel-side entry points for the Video package.
 *
 *   dagu_video_late_start()            boot-argument driven, one-shot bring-up
 *   dagu_video_handle_command(...)     the `video.*` family the USB CDC console forwards
 *
 * Both are `extern "C"` with plain C types so DaguUsbCdc.cpp can weak-import the command
 * handler exactly the way it weak-imports dagu_wifi_handle_command() and friends: the
 * console must answer every command it already owns on a build without this archive.
 *
 * BOOT ARGUMENTS (mirroring `dagu-wifi` / `dagu-bt` shape)
 * ------------------------------------------------------
 *   dagu-video=<mask>              default 0 -> the module touches no hardware at all
 *     bit0 = 1   Boot(): power -> SMMU -> ucregion -> PAS 9 -> CTRL_STATUS -> SYS_INIT
 *                plus SYS_IMAGE_VERSION
 *     bit1 = 2   also run RunH264SelfTest() (implies bit0)
 *     bit2 = 4   verbose HFI packet logging (every command/response line)
 *   dagu-video-smmu-bypass=<0|1>   default 0 -> SMMU stage-1 with venus_ns SID 0x2100
 *
 * The default of 0 is deliberate: on a machine where nobody asked for video, this module
 * must not vote a rail, map a window or touch the SMMU.  `video.bringup` exists so the
 * bring-up can be run on demand from the console instead.
 */
#ifndef DAGU_VIDEO_DAGUVIDEOENTRY_H
#define DAGU_VIDEO_DAGUVIDEOENTRY_H

#include "types.h"

#include "Iris2Device.h"
#include "Iris2SelfTest.h"

namespace dagu_video {

// The one device instance.  Lazily Initialised on first use; before that it is a zeroed
// aggregate with no transport, which every method tolerates.
Iris2Device* Device();

// Boot-argument values as parsed by the last dagu_video_late_start().  `mask()` is what
// `video.status` prints.
UINT32 BootMask();
UINT32 SmmuBypass();

// Programmatic override, for the host test only: the kernel build reads the real boot
// arguments in dagu_video_late_start() and never consults these.
VOID SetBootMask(UINT32 mask, UINT32 smmu_bypass);

// Last self-test outcome, plus whether one has ever run.
const SelfTestResult* LastSelfTest(BOOL* ever_ran);

// How many times dagu_video_late_start() has been entered (0 = never offered the boot
// arguments, e.g. `dagu-video` absent and the module never touched).
UINT32 LateStartRuns();

}  // namespace dagu_video

extern "C" {

// Called once from the boot path after IOKit is up.  A no-op unless `dagu-video` is set.
VOID dagu_video_late_start(void);

// `video.status` / `video.regs` / `video.bringup` / `video.selftest` / `video.shutdown`.
// Returns true when the command belonged to this module (and was answered), false
// otherwise.
//
// The return type is `BOOL` because that is exactly what the caller declares:
// package/UsbDagu/DaguUsbCdc.cpp weak-imports this symbol as
// `extern "C" BOOL dagu_wifi_handle_command(...)` and `package/common/types.h:41`
// defines BOOL as `BOOL`.  Under extern "C" the spelling has to match or the value the
// console tests is not the value this function returns.
BOOL dagu_video_handle_command(const char* cmd, void (*out)(VOID* ctx, const char* str),
                               VOID* ctx);

}  // extern "C"

#endif  // DAGU_VIDEO_DAGUVIDEOENTRY_H

/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * VtParavirtService.h - the C entry points of the M5.1 Wave 3 VideoToolbox paravirtualization
 * service archive (`AppleVideoToolboxParavirtualizationDriver` + `...UserClient`).
 *
 * The service itself lives in VtParavirtService.cpp and is the kernel half of Apple's
 * `,ver=3` paravirtualized-encoder ABI (see _work/modules/video/m51-vtparavirt-ver3-spec.md):
 * it is the IOService the guest's VideoToolboxParavirtualizationSupport.framework matches by
 * class name, opens with IOServiceOpen(type 0), hands a notification port and then drives with
 * five selectors (0 buffers, 1/2 register/deregister guest UUID, 3 message, 4 drained). The
 * protocol state machine behind it is services/VtParavirtCore.h (pure C++, host tested);
 * hardware encode is services/VtParavirtCore.h's VtParavirtHostOps over core/Iris2Device.h and
 * the module's one `dagu_video_hw_lock()`.
 *
 * This header is the deliberate mirror of AppleD5500.h: it includes nothing but types.h, so
 * `core/DaguVideoEntry.cpp` can weak-import the four entry points without pulling a single
 * <IOKit/...> header into the console half of the module, and a build without this archive
 * still compiles and behaves exactly as it did before (the weak references resolve to 0 and
 * the `video.*` console family keeps working).
 *
 * Signatures are fixed by C linkage: the consumer declares them itself
 * (`__attribute__((weak_import))`), and under extern "C" a mismatched spelling is not an
 * overload, it is a link error. UINT32 pointers, not UINT32N.
 */
#ifndef DAGU_VT_PARAVIRT_SERVICE_H
#define DAGU_VT_PARAVIRT_SERVICE_H

#include "types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Configure the service before it is published (boot arguments `dagu-video-enc-hevc` /
 * `dagu-video-enc-max`). Both values are snapshotted by every user client that starts afterwards,
 * so this must run before dagu_video_enc_service_publish(); a second call after publish is
 * accepted but only affects clients opened later.
 *   enable_hevc   FALSE => `encs` advertises 'avc1' only
 *   max_sessions  concurrent encode sessions, clamped to 1..4 (VtParavirtCore::kMaxEncSessions);
 *                 0 selects VtParavirtCore::kDefaultMaxSessions (2) */
VOID dagu_video_enc_service_config(BOOL enable_hevc, UINT32 max_sessions);

/* Publish class `AppleVideoToolboxParavirtualizationDriver`: allocate the instance ->
 * init() -> setName("AppleVideoToolboxParavirtualizationDriver") ->
 * setProperty("IOUserClientClass", "AppleVideoToolboxParavirtualizationUserClient") ->
 * attach(IOService::getPlatform()) -> start() -> registerService(kIOServiceSynchronous).
 *
 * Idempotent and safe on any normal kernel thread: the first caller wins, a second one is a
 * no-op, and a failure is final for the boot (a missing metaclass does not appear later).
 * Called from `dagu_video_module_init()` after a successful bring-up and from `video.encpublish`.
 *
 * It must happen before `videocodecd` starts: the guest side gates the whole encoder path on one
 * dispatch_once (`_vtLoadParavirtualizedVideoEncoders`), so a process that asked before the
 * service existed keeps VideoToolbox's own codecs for its lifetime. */
VOID dagu_video_enc_service_publish(VOID);

/* TRUE once the driver is attached, started and registered -- the state userland's
 * IOServiceGetMatchingServices("AppleVideoToolboxParavirtualizationDriver") + IOServiceOpen
 * need. */
BOOL dagu_video_enc_service_published(VOID);

/* Cheap one-line snapshot for `video.status`; every out pointer may be NULL.
 *   out_published  1 when the service is registered (same value as ..._published)
 *   out_opens      user clients that completed initWithTask() since boot
 *   out_active     of those, the ones still between start() and stop()/clientClose()
 *   out_frames     `efrm` frames that produced a bitstream (VtParavirtHostOps::enc_encode == 0)
 *   out_errors     `efrm` frames that did not (plus message/send failures counted in the shell) */
VOID dagu_video_enc_service_stats(UINT32 *out_published, UINT32 *out_opens, UINT32 *out_active,
                                  UINT32 *out_frames, UINT32 *out_errors);

#ifdef __cplusplus
}
#endif

#endif /* DAGU_VT_PARAVIRT_SERVICE_H */

/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* M2 Audio Phase D: the kernel half of the dagu CoreAudio AudioServerPlugIn.
 *
 * One TU (`DaguAudioService.cpp`) owns two metaclasses whose parents (IOService /
 * IOUserClient) are built into __kernel__:
 *
 *   DaguAudio             the IOService the plug-in finds by IOServiceMatching("DaguAudio");
 *                         it carries IOUserClientClass = "DaguAudioUserClient" and the sandbox
 *                         grant for audiomxd/mediaserverd.
 *   DaguAudioUserClient   the IOUserClient that maps the shared control page / output ring
 *                         (DAGU_AUDIO_MEM_*) and takes the four streaming selectors plus the
 *                         19.2 MHz host-clock patch (DAGU_AUDIO_SEL_SET_HOST_CLOCK).
 *
 * Because both parents are in __kernel__, the class registration has to run during XNU's
 * single-threaded early boot: the object keeps its own __DATA,__mod_init_func entry (one 8-byte
 * function pointer, __GLOBAL__sub_I_DaguAudioService.cpp), exactly like
 * package/Sensors/hub/DaguPowerSource.cpp and DaguGpuBringUpService.cpp. Nothing here may use
 * OSMetaClass::preModLoad()/postModLoad(): doing that from a runtime thread is the v11 AB-BA
 * deadlock against OSKext::load() (sStalledClassesLock vs sKextLock).
 * scripts/dagu/dagu-audio-hal.py enforces all of that plus the exported symbols below, and builds
 * this TU into its own archive (libDaguAudioHal.a) so libDaguAudio.a keeps its zero-entry gate.
 */
#ifndef DAGU_AUDIO_SERVICE_H
#define DAGU_AUDIO_SERVICE_H

#include "types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Publish class DAGU_AUDIO_CLASS ("DaguAudio"). Initialises the streaming engine first
 * (dagu_audio_stream_init: shared control page + output ring, ticks_per_frame_q32), then
 * allocates / init()s / names / decorates / attaches / starts / registerService()s the service --
 * the same order J716fAudioService.cpp:138-152 proved on this XNU.
 *
 * Called from the board glue and from the `audio.hal` console command, on a normal kernel thread:
 * by then early boot has already registered the metaclasses. Idempotent -- after a successful
 * publish further calls are a no-op; a failed attempt is final for the boot and logged once. */
VOID dagu_audio_service_publish(VOID);

/* TRUE once the service is attached, started and registered: the state the plug-in's
 * IOServiceGetMatchingServices("DaguAudio") + IOServiceOpen need. FALSE before publish, while a
 * publish is in flight, and after one failed. */
BOOL dagu_audio_service_published(VOID);

/* User clients that completed DaguAudioUserClient::initWithTask() since boot (the plug-in opens
 * one; the count is the cheap "did userland actually connect" check). */
UINT32 dagu_audio_service_client_opens(VOID);

#ifdef __cplusplus
}
#endif

#endif /* DAGU_AUDIO_SERVICE_H */

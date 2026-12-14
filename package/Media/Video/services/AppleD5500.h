/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * AppleD5500.h - the C entry points of the M2 Wave 3 IOKit service archive.
 *
 * The service itself (`AppleD5500` + `AppleD5500UserClient`, see AppleD5500.cpp) is the kernel
 * half of the VideoToolbox-style decoder ABI: userland matches IOService("AppleD5500"), opens a
 * user client of type d5500::kUserClientType and drives the 8 selectors of
 * include/AppleD5500Abi.h, which services/AppleD5500Core.h implements as a pure C++ state machine.
 *
 * These three symbols are what the rest of the kernel may name. Everything IOKit lives in the
 * .cpp: this header includes nothing but types.h, so `core/DaguVideoEntry.cpp` can weak-import it
 * without pulling a single <IOKit/...> header into the console half of the module, and a build
 * without this archive still compiles and behaves exactly as before (the weak references resolve
 * to 0 and the `video.*` console family keeps working).
 *
 * Signatures are fixed by C linkage: the consumer declares them itself
 * (`__attribute__((weak_import))`), and under extern "C" a mismatched spelling is not an overload,
 * it is a link error. UINT32 pointers, not UINT32N.
 */
#ifndef DAGU_APPLE_D5500_SERVICE_H
#define DAGU_APPLE_D5500_SERVICE_H

#include "types.h"

/* v143: per-stage microsecond breakdown of the sel2 frame path, averaged over every frame a
 * user client completed since boot. Everything is a plain UINT32 so the console half can mirror
 * the struct without pulling an IOKit header in; averages are integer microseconds and 0 while
 * no frame has completed (or while no clock is injected). */
struct DaguVideoPerfStats {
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
    /* v153: one-time lazy SMMU map timing split out of decode_avg_us/decode_max_us so dec=
     * reflects pure hardware decode while map= reports surface-map latency separately. */
    UINT32 map_count;
    UINT32 map_avg_us;
    UINT32 map_max_us;
};

#ifdef __cplusplus
extern "C" {
#endif

/* Publish class `AppleD5500` (d5500::kServiceName). Allocates the global hardware serialisation
 * lock, then init -> setName("AppleD5500") -> IOUserClientClass "AppleD5500UserClient" +
 * HEVCSupported=true -> attach(IOService::getPlatform()) -> start -> registerService().
 *
 * Idempotent and safe on any normal kernel thread: the first caller wins, a second one is a
 * no-op, and a failure is final for the boot (a missing metaclass does not appear later).
 * Called from `dagu_video_module_init()` after a successful bring-up and from `video.publish`. */
VOID dagu_video_service_publish(VOID);

/* TRUE once the service is attached, started and registered -- the state userland's
 * IOServiceGetMatchingServices("AppleD5500") + IOServiceOpen need. */
BOOL dagu_video_service_published(VOID);

/* Cheap one-line snapshot for `video.status`; every out pointer may be NULL.
 *   out_published  1 when the service is registered (same value as dagu_video_service_published)
 *   out_opens      user clients that completed initWithTask() since boot
 *   out_active     of those, the ones still between start() and stop()/clientClose()
 *   out_frames     kSelDecodeFrame calls that returned kD5500Ok
 *   out_errors     kSelDecodeFrame calls that returned anything else */
VOID dagu_video_service_stats(UINT32 *out_published, UINT32 *out_opens, UINT32 *out_active,
                              UINT32 *out_frames, UINT32 *out_errors);

/* v143: the same frame path, decomposed into microseconds (AppleD5500Core.h's
 * D5500PerfSnapshot, accumulated across every session). `frames` is the divisor, so it is 0
 * until a frame has actually been measured and every *_avg_us is then 0 too. Additive next to
 * the four counters above: nothing is removed, and a build that only reads stats is unaffected. */
VOID dagu_video_service_perf(DaguVideoPerfStats *out);

#ifdef __cplusplus
}
#endif

#endif /* DAGU_APPLE_D5500_SERVICE_H */

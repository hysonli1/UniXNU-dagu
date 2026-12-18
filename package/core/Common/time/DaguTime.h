/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Monotonic millisecond clock shared across kernel drivers and host tests.
 *
 * Replaces per-driver `nowMs()` copies (Audio, Sensors, Wifi, Usb). Header-only static inline
 * with zero static constructors and C/C++ compatibility. */
#ifndef DAGU_TIME_H
#define DAGU_TIME_H

#include "types.h"

#if defined(KERNEL) && !defined(DAGU_TIME_HOST_TEST)
#include <kern/clock.h>
#include <mach/mach_time.h>
#else
#include <time.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

static inline UINT64 daguMs64(VOID)
{
#if defined(KERNEL) && !defined(DAGU_TIME_HOST_TEST)
    UINT64 nanoseconds = 0u;
    absolutetime_to_nanoseconds(mach_absolute_time(), &nanoseconds);
    return nanoseconds / 1000000ull;
#else
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0u;
    return (UINT64)ts.tv_sec * 1000ull + (UINT64)ts.tv_nsec / 1000000ull;
#endif
}

static inline UINT32 daguMs(VOID)
{
    return (UINT32)daguMs64();
}

#ifdef __cplusplus
}
#endif

#endif /* DAGU_TIME_H */

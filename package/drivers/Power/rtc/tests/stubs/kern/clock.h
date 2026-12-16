/* Compile-only stand-in for <kern/clock.h>, used ONLY by
 * package/Power/rtc/tests/run-host-tests.sh to type-check package/Power/rtc/DaguRtc.cpp on a host with
 * no XNU headers.
 *
 * The two exports are the ones the driver calls, with the kernel's own declarations
 * (osfmk/kern/clock.h:186-192 in this tree):
 *
 *   typedef unsigned long clock_sec_t;          // __LP64__: 64-bit
 *   typedef unsigned int  clock_usec_t;
 *   extern void clock_set_calendar_microtime(clock_sec_t secs, clock_usec_t microsecs);
 *   extern void clock_get_calendar_microtime(clock_sec_t *secs, clock_usec_t *usecs);
 *
 * `unsigned long` is UINT64 on the arm64 kernel and on a 64-bit host, so UINT64 keeps the same width
 * (and the same implicit-conversion behaviour at the call site).
 */
#ifndef DAGU_RTC_TEST_STUB_KERN_CLOCK_H
#define DAGU_RTC_TEST_STUB_KERN_CLOCK_H

#include "types.h"

typedef UINT64 clock_sec_t;
typedef UINT32 clock_usec_t;

extern "C" VOID clock_set_calendar_microtime(clock_sec_t secs, clock_usec_t microsecs);
extern "C" VOID clock_get_calendar_microtime(clock_sec_t *secs, clock_usec_t *usecs);

#endif /* DAGU_RTC_TEST_STUB_KERN_CLOCK_H */

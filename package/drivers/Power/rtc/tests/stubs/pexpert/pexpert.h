/* Compile-only stand-in for <pexpert/pexpert.h>, used ONLY by
 * package/Power/rtc/tests/run-host-tests.sh to type-check package/Power/rtc/DaguRtc.cpp on a host with
 * no XNU headers.
 *
 * It declares exactly the one XNU export the driver reads its boot argument through. Its real
 * declaration is `boolean_t PE_parse_boot_argn(const char *arg_string, void *arg_ptr, int max_arg)`;
 * boolean_t is an unsigned int and `int` is INT32 on arm64, so UINT32/INT32 here are the same ABI
 * (D-019's extern "C" exception, narrowed to the type spelling).
 */
#ifndef DAGU_RTC_TEST_STUB_PEXPERT_H
#define DAGU_RTC_TEST_STUB_PEXPERT_H

#include "types.h"

extern "C" UINT32 PE_parse_boot_argn(const CHAR8 *arg_string, void *arg_ptr, INT32 max_arg);

#endif /* DAGU_RTC_TEST_STUB_PEXPERT_H */

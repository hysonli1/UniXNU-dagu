/* Compile-only stand-in for <pexpert/pexpert.h>, used ONLY by
 * package/Bluetooth/tests/run-host-tests.sh to type-check package/Bluetooth/DaguBtProbe.cpp on a host with no
 * SDK and no XNU headers.
 *
 * It declares exactly the one XNU export the probe reads its boot arguments through. Its real
 * declaration is `boolean_t PE_parse_boot_argn(const char *arg_string, void *arg_ptr, int
 * max_arg)`; boolean_t is an unsigned int and `int` is INT32 on arm64, so UINT32/INT32 here are
 * the same ABI (D-019's extern "C" exception, narrowed to the type spelling). */
#ifndef DAGU_BT_TEST_STUB_PEXPERT_H
#define DAGU_BT_TEST_STUB_PEXPERT_H

#include "types.h"

extern "C" UINT32 PE_parse_boot_argn(const CHAR8 *arg_string, void *arg_ptr, INT32 max_arg);

#endif /* DAGU_BT_TEST_STUB_PEXPERT_H */

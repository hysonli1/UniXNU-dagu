/* Compile-only stand-in for <libkern/libkern.h>, used ONLY by
 * package/Bluetooth/tests/run-host-tests.sh to type-check
 * package/Bluetooth/DaguBtSkywalk.cpp on a host with no XNU headers.
 *
 * Nothing links against it. These are the four C library names a kernel TU normally gets from
 * libkern; on the host they come from the SDK instead, so the stub only fixes the spellings the
 * kernel accepts (`strlcpy`, not `strncpy`) and lets the real headers supply the bodies. */
#ifndef DAGU_BT_TEST_STUB_LIBKERN_LIBKERN_H
#define DAGU_BT_TEST_STUB_LIBKERN_LIBKERN_H

#include "types.h"

#include <sys/types.h>

extern "C" {
void *memcpy(void *dst, const void *src, size_t n);
void *memset(void *dst, int c, size_t n);
size_t strlcpy(char *dst, const char *src, size_t size);
size_t strlen(const char *s);
int snprintf(char *buf, size_t size, const char *fmt, ...);
}

#endif /* DAGU_BT_TEST_STUB_LIBKERN_LIBKERN_H */

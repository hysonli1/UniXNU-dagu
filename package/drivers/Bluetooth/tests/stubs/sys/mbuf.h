/* Compile-only stand-in for <sys/mbuf.h>, used ONLY by
 * package/Bluetooth/tests/run-host-tests.sh to type-check
 * package/Bluetooth/DaguBtSkywalk.cpp on a host with no XNU headers.
 *
 * Nothing links against it. The `kern_ctl` send callback receives an mbuf and must free it on
 * every path -- including the EOPNOTSUPP one -- so the free is the only name declared. */
#ifndef DAGU_BT_TEST_STUB_SYS_MBUF_H
#define DAGU_BT_TEST_STUB_SYS_MBUF_H

#include "types.h"

typedef struct stub_mbuf *mbuf_t;

extern "C" void mbuf_freem(mbuf_t m);

#endif /* DAGU_BT_TEST_STUB_SYS_MBUF_H */

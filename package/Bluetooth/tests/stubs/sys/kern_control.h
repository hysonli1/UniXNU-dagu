/* Compile-only stand-in for <sys/kern_control.h>, used ONLY by
 * package/Bluetooth/tests/run-host-tests.sh to type-check
 * package/Bluetooth/DaguBtSkywalk.cpp on a host with no XNU headers.
 *
 * Nothing links against it. The five callback typedefs are XNU's own, in XNU's order, because
 * `kern_ctl_reg`'s field types are what the kernel C++ build checks: a wrong `size_t`/`u_int32_t`
 * placement is a hard error there and is caught here first. `MAX_KCTL_NAME` is 96, which is why
 * `DaguBtSkCore.h` pins the ctl name's capacity against it. */
#ifndef DAGU_BT_TEST_STUB_SYS_KERN_CONTROL_H
#define DAGU_BT_TEST_STUB_SYS_KERN_CONTROL_H

#include "types.h"

#include <sys/mbuf.h> /* mbuf_t: the send callback's argument */
#include <sys/types.h>

#define MAX_KCTL_NAME 96

/* `struct sockaddr_ctl`'s only field this transport reads. `sc_unit` is what a connect/disconnect
 * carries, and the single client slot is keyed on it. */
struct sockaddr_ctl {
    UINT8  sc_len;
    UINT8  sc_family;
    UINT16 ss_sysaddr;
    UINT32 sc_id;
    UINT32 sc_unit;
    UINT32 sc_reserved[5];
};

typedef struct stub_kern_ctl *kern_ctl_ref;

typedef errno_t (*ctl_connect_func_t)(kern_ctl_ref, struct sockaddr_ctl *, void **);
typedef errno_t (*ctl_disconnect_func_t)(kern_ctl_ref, u_int32_t, void *);
typedef errno_t (*ctl_send_func_t)(kern_ctl_ref, u_int32_t, void *, mbuf_t, int);
typedef errno_t (*ctl_setopt_func_t)(kern_ctl_ref, u_int32_t, void *, int, void *, size_t);
typedef errno_t (*ctl_getopt_func_t)(kern_ctl_ref, u_int32_t, void *, int, void *, size_t *);
typedef void (*ctl_rcvd_func_t)(kern_ctl_ref, u_int32_t, void *, int);

#define CTL_FLAG_REG_SOCK_STREAM 0x1u

struct kern_ctl_reg {
    char ctl_name[MAX_KCTL_NAME];
    UINT32 ctl_id;
    UINT32 ctl_flags;
    UINT32 ctl_maxunit;
    ctl_connect_func_t ctl_connect;
    ctl_disconnect_func_t ctl_disconnect;
    ctl_send_func_t ctl_send;
    ctl_setopt_func_t ctl_setopt;
    ctl_getopt_func_t ctl_getopt;
    ctl_rcvd_func_t ctl_rcvd;
};

extern "C" {
errno_t ctl_register(struct kern_ctl_reg *kctl, kern_ctl_ref *kctlref);
errno_t ctl_deregister(kern_ctl_ref kctlref);
}

#endif /* DAGU_BT_TEST_STUB_SYS_KERN_CONTROL_H */

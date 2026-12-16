/* Compile-only stand-in for <sys/sysctl.h>, used ONLY by
 * package/Bluetooth/tests/run-host-tests.sh to type-check
 * package/Bluetooth/DaguBtSkywalk.cpp on a host with no XNU headers.
 *
 * Nothing links against it. It carries the *dynamic* registration surface -- `struct sysctl_oid`
 * with the field names `SYSCTL_ADD_PROC` expands to, `sysctl_register_oid()`, and the
 * `SYSCTL_DECL(_kern)` child list -- because the Skywalk half must never emit a file-scope
 * `SYSCTL_PROC` (a linker-set oid in a force-loaded archive is a static initializer by another
 * name). `SYSCTL_OUT` is the three-argument form every handler in XNU writes. */
#ifndef DAGU_BT_TEST_STUB_SYS_SYSCTL_H
#define DAGU_BT_TEST_STUB_SYS_SYSCTL_H

#include "types.h"

#include <sys/types.h>

#define OID_AUTO (-1)

#define CTLTYPE_NODE   1
#define CTLTYPE_INT    2
#define CTLTYPE_STRING 3

#define CTLFLAG_RD     0x80000000u
#define CTLFLAG_WR     0x40000000u
#define CTLFLAG_LOCKED 0x00080000u
/* 0x04000000, the value bsd/sys/sysctl.h gives CTLFLAG_OID2. Setting it is what makes
 * sysctl_register_oid() accept a dynamic oid at all: kern_newsysctl.c:263-285 panics on a
 * kind without the flag, and again when `oid_version` != SYSCTL_OID_VERSION. */
#define CTLFLAG_OID2   0x04000000u
#define SYSCTL_OID_VERSION 1

struct sysctl_oid;
struct sysctl_req;

#define SYSCTL_HANDLER_ARGS \
    struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req

struct sysctl_oid_list {
    struct sysctl_oid *slh_first;
};

struct sysctl_oid {
    struct sysctl_oid_list *oid_parent;
    struct sysctl_oid *oid_link_next; /* real: SLIST_ENTRY(sysctl_oid) oid_link */
    int oid_number;
    int oid_kind;
    void *oid_arg1;
    int oid_arg2;
    const char *oid_name;
    int (*oid_handler)(SYSCTL_HANDLER_ARGS);
    const char *oid_fmt;
    int oid_refcnt;
    unsigned int oid_flags;
    const char *oid_descr;
    int oid_version; /* SYSCTL_OID_VERSION; checked by sysctl_register_oid() */
};

struct sysctl_req {
    void *oldptr;
    size_t oldlen;
    void *newptr;
    size_t newlen;
};

/* `SYSCTL_DECL(_kern)` declares the kern node's own child list, which is where the three
 * `kern.qbt_*` oids are attached. */
#define SYSCTL_DECL(name) extern struct sysctl_oid_list sysctl_##name##_children

#define SYSCTL_OUT(req, arg, len) sysctl_stub_out((req), (arg), (len))

extern "C" {
int sysctl_stub_out(struct sysctl_req *req, const void *data, size_t length);
errno_t sysctl_register_oid(struct sysctl_oid *oidp);
void sysctl_unregister_oid(struct sysctl_oid *oidp);
}

#endif /* DAGU_BT_TEST_STUB_SYS_SYSCTL_H */

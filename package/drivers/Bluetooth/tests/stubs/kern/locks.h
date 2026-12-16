/* Compile-only stand-in for <kern/locks.h>, used ONLY by
 * package/Bluetooth/tests/run-host-tests.sh to type-check
 * package/Bluetooth/DaguBtSkywalk.cpp on a host with no XNU headers.
 *
 * Nothing links against it. Only the group + mutex pair the Skywalk half allocates at first start
 * is declared: the transport never takes a lock in interrupt context, so a spinlock or a read
 * lock here would be surface this stub should not hide. */
#ifndef DAGU_BT_TEST_STUB_KERN_LOCKS_H
#define DAGU_BT_TEST_STUB_KERN_LOCKS_H

#include "types.h"

typedef struct stub_lck_grp *lck_grp_t;
typedef struct stub_lck_grp_attr *lck_grp_attr_t;
typedef struct stub_lck_mtx *lck_mtx_t;
typedef struct stub_lck_attr *lck_attr_t;

extern "C" {
lck_grp_t *lck_grp_alloc_init(const char *name, lck_grp_attr_t *attr);
lck_mtx_t *lck_mtx_alloc_init(lck_grp_t *grp, lck_attr_t *attr);
void lck_mtx_lock(lck_mtx_t *mtx);
void lck_mtx_unlock(lck_mtx_t *mtx);
}

#endif /* DAGU_BT_TEST_STUB_KERN_LOCKS_H */

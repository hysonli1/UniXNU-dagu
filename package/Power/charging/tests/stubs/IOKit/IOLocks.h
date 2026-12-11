/* Compile-only stand-in for <IOKit/IOLocks.h>, used ONLY by package/Power/charging/tests/run-host-tests.sh
 * to type-check package/Power/charging/DaguCharging.cpp on a host with no SDK and no IOKit.
 *
 * IOLock is an opaque handle in XNU (libkern/c++/IOLocks.h exposes IOLockAlloc/IOLockFree and the
 * IOLockLock/IOLockUnlock/... family), so a forward declaration of the incomplete type plus the three
 * functions the driver calls is the entire surface it needs. Nothing links against this.
 */
#ifndef DAGU_CHG_TEST_STUB_IOLOCKS_H
#define DAGU_CHG_TEST_STUB_IOLOCKS_H

#include "types.h"

struct _IOLock; /* opaque in IOKit */
typedef struct _IOLock IOLock;

extern "C" {
IOLock *IOLockAlloc(void);
void IOLockFree(IOLock *lock);
void IOLockLock(IOLock *lock);
void IOLockUnlock(IOLock *lock);
}

#endif /* DAGU_CHG_TEST_STUB_IOLOCKS_H */

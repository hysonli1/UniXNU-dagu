/* Compile-only stand-in for <IOKit/IOLib.h>, used ONLY by
 * package/Power/charging/tests/run-host-tests.sh to type-check package/Power/charging/DaguCharging.cpp on
 * a host with no SDK and no IOKit.
 *
 * It is not a fake implementation: nothing links against it and no call in it does anything. Its whole job
 * is to keep the *surface* the driver uses honest. That is currently one function -- IOSleep(), the delay
 * of the module's own 1 s supervisor thread -- and it is declared the way IOKit declares it:
 * `void IOSleep(unsigned millisecondTimeout)`, i.e. a 32-bit count of milliseconds. A typo, a wrong
 * argument type or an extra argument fails here instead of in the kernel build.
 */
#ifndef DAGU_CHG_TEST_STUB_IOLIB_H
#define DAGU_CHG_TEST_STUB_IOLIB_H

#include "types.h"

extern "C" {
/* IOKit/IOLib.h: the machine-dependent delay, milliseconds. */
void IOSleep(unsigned millisecondTimeout);
}

#endif /* DAGU_CHG_TEST_STUB_IOLIB_H */

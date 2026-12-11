/* Compile-only stand-in for <IOKit/IOReturn.h>, used ONLY by
 * package/Bluetooth/tests/run-host-tests.sh to type-check package/Bluetooth/DaguBtIrqTransport.cpp
 * on a host with no SDK and no IOKit.
 *
 * It is not a fake implementation: nothing links against it and no call in it does anything. Its
 * whole job is to keep the *surface* the interrupt engine uses honest -- the IOReturn word that
 * `armcpu_spi_attach()` returns and the one success constant the attach compares against -- so a
 * wrong type or a wrong constant fails here instead of in the kernel build. The real declaration
 * is IOKit/IOReturn.h (`typedef kern_return_t IOReturn`, and the kIOReturn* values are the Mach
 * error codes with the system bit set).
 *
 * The values below are the real ones (0 for success, 0xe00002d7 for not-ready) because the engine
 * prints the raw word when an attach is refused and a session compares it against the kernel log. */
#ifndef DAGU_BT_TEST_STUB_IORETURN_H
#define DAGU_BT_TEST_STUB_IORETURN_H

#include "types.h"

typedef INT32 IOReturn; /* kern_return_t is an int */

#define kIOReturnSuccess        ((IOReturn)0)
#define kIOReturnNotReady       ((IOReturn)0xe00002d7)
#define kIOReturnExclusiveAccess ((IOReturn)0xe00002c5)
#define kIOReturnNoResources    ((IOReturn)0xe00002be)

#endif /* DAGU_BT_TEST_STUB_IORETURN_H */

/* Compile-only stand-in for <IOKit/IODeviceTreeSupport.h>, used ONLY by
 * package/Bluetooth/tests/run-host-tests.sh to type-check package/Bluetooth/DaguBtProbe.cpp on a
 * host with no SDK and no IOKit.
 *
 * The real header is where `gIODTPlane` and the `IODT*` helpers live, and the probe includes it
 * only for that plane: `IORegistryEntry::fromPath("/chosen", gIODTPlane)`. So the whole stub is
 * the plane declaration, kept in one place -- tests/stubs/IOKit/IOService.h -- and included here
 * so the probe's own include list is the kernel's, not one rewritten for the host.
 *
 * Nothing links against this and no call in it does anything. */
#ifndef DAGU_BT_TEST_STUB_IODEVICETREESUPPORT_H
#define DAGU_BT_TEST_STUB_IODEVICETREESUPPORT_H

#include "IOKit/IOService.h" /* gIODTPlane, IORegistryEntry */

#endif /* DAGU_BT_TEST_STUB_IODEVICETREESUPPORT_H */

/* Compile-only stand-in for <IOKit/IOLib.h>. See IOMemoryDescriptor.h in this directory for why
 * these files exist.
 *
 * Both Wi-Fi translation units declare IODelay()/IOSleep() themselves (they are the only two lib
 * functions the sequences call), so this header deliberately declares nothing: its job is to make
 * `#include <IOKit/IOLib.h>` resolve, and to *not* provide IOLog, which AGENTS.md 3.1 forbids in a
 * new module (logging goes through package/Common/DebugUtil). If one of the TUs starts calling
 * IOLog/IOMalloc, it fails here first. */
#ifndef DAGU_WIFI_TEST_STUB_IOLIB_H
#define DAGU_WIFI_TEST_STUB_IOLIB_H

#endif /* DAGU_WIFI_TEST_STUB_IOLIB_H */

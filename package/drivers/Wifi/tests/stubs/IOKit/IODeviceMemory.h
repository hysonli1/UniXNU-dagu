/* Compile-only stand-in for <IOKit/IODeviceMemory.h>. See IOMemoryDescriptor.h in this directory for
 * why these files exist.
 *
 * The one surface DaguWifiPhaseC.cpp's kernel half uses: the physical-range constructor and the
 * inherited map(). It is the same object `DaguUsbCdc.cpp:mapRangeUncached()` uses to look at a DMA
 * range it already owns (`IODeviceMemory::withRange(...)->map(kIOMapAnywhere | kIOMapInhibitCache)`),
 * which is the pattern `peekPhysicalWord0()` copies. Keeping the base class here (rather than
 * repeating map()) is what makes an `IODeviceMemory *` usable where the real class is used: in XNU
 * IODeviceMemory is an IOMemoryDescriptor, and a stub that forgot that would accept code the kernel
 * rejects. */
#ifndef DAGU_WIFI_TEST_STUB_IODEVICEMEMORY_H
#define DAGU_WIFI_TEST_STUB_IODEVICEMEMORY_H

#include "IOMemoryDescriptor.h"

class IODeviceMemory : public IOMemoryDescriptor {
public:
    static IODeviceMemory *withRange(IOPhysicalAddress start, IOByteCount withLength);
};

#endif /* DAGU_WIFI_TEST_STUB_IODEVICEMEMORY_H */

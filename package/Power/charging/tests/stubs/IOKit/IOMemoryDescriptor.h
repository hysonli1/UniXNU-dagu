/* Compile-only stand-in for <IOKit/IOMemoryDescriptor.h>, used ONLY by
 * package/Power/charging/tests/run-host-tests.sh to type-check package/Power/charging/DaguCharging.cpp
 * on a host with no SDK and no IOKit.
 *
 * It is not a fake implementation: nothing links against it and no call in it does anything. Its whole
 * job is to keep the *surface* the driver uses honest -- the exact constructor signature (physical
 * address, byte count, direction), the one-argument map() form and the two option constants -- so a
 * typo, a wrong argument count or a wrong type fails here instead of in the kernel build. If IOKit
 * ever changes that surface, this file must change with it; the real declaration is
 * IOKit/IOMemoryDescriptor.h + IOKit/IOTypes.h.
 *
 * Which is also why the types are spelled with package/Common/types.h: IOPhysicalAddress is an arm64
 * 64-bit address and IOByteCount a 64-bit length, so UINT64 is the same ABI the kernel build sees.
 */
#ifndef DAGU_CHG_TEST_STUB_IOMEMORYDESCRIPTOR_H
#define DAGU_CHG_TEST_STUB_IOMEMORYDESCRIPTOR_H

#include "types.h"

typedef UINT64 IOPhysicalAddress;
typedef UINT64 IOByteCount;
typedef UINT32 IOOptionBits;
typedef UINT32 IODirection; /* enum in IOKit; an int-sized value either way */

/* IOTypes.h values the driver passes to map(). */
enum {
    kIODirectionNone = 0x0,
    kIOMapAnywhere = 0x00000001,
    kIOMapInhibitCache = 0x00000020,
};

class IOMemoryMap {
public:
    ADDRESS getVirtualAddress() const; /* vm_address_t, i.e. the pointer-width address */
    void release();                   /* OSObject::release() -- IOMemoryMap is an OSObject */
};

class IOMemoryDescriptor {
public:
    static IOMemoryDescriptor *withPhysicalAddress(IOPhysicalAddress address, IOByteCount withLength,
                                                   IODirection withDirection);
    IOMemoryMap *map(IOOptionBits options = 0);
    void release(); /* OSObject::release() */
};

#endif /* DAGU_CHG_TEST_STUB_IOMEMORYDESCRIPTOR_H */

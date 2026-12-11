/* Compile-only stand-in for <IOKit/IOBufferMemoryDescriptor.h>. See IOMemoryDescriptor.h in this
 * directory for why these files exist; this one covers the *one* allocator Phase B uses, so the
 * argument order of inTaskWithPhysicalMask() is checked on the host instead of on the device:
 *
 *   inTaskWithPhysicalMask(task, options, capacity, physicalMask)
 *
 * `options` must carry kIOMemoryPhysicallyContiguous for the 8 MiB arena to be a single run, and
 * `physicalMask` is an address *mask* (every set bit may be non-zero), not a size. Getting either
 * one wrong is a `berr=-26` on the device and a compile error here. */
#ifndef DAGU_WIFI_TEST_STUB_IOBUFFERMEMORYDESCRIPTOR_H
#define DAGU_WIFI_TEST_STUB_IOBUFFERMEMORYDESCRIPTOR_H

#include "IOMemoryDescriptor.h"

enum {
    kIOMemoryPageable           = 0x00000001,
    kIOMemoryPurgeable          = 0x00000002,
    kIOMemoryVenable            = 0x00000004,
    kIOMemoryPhysicallyContiguous = 0x00000080,
};

class IOBufferMemoryDescriptor : public IOMemoryDescriptor {
public:
    static IOBufferMemoryDescriptor *inTaskWithPhysicalMask(task_t inTask, IOOptionBits options,
                                                            mach_vm_size_t capacity,
                                                            mach_vm_address_t physicalMask);
    virtual IOByteCount getPhysicalSegment(IOByteCount offset, IOByteCount *length,
                                          IOOptionBits options = 0);
    void  *getBytesNoCopy();
    virtual IOReturn prepare(IODirection forDirection = kIODirectionNone);
    virtual IOReturn complete(IODirection forDirection = kIODirectionNone);
};

#endif /* DAGU_WIFI_TEST_STUB_IOBUFFERMEMORYDESCRIPTOR_H */

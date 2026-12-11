/* Compile-only stand-in for <IOKit/IOMemoryDescriptor.h>, used ONLY by
 * package/Wifi/tests/run-host-tests.sh to type-check the kernel half of
 * package/Wifi/DaguWifiPhaseA.cpp and DaguWifiPhaseB.cpp on a host with no kernel IOKit.
 *
 * It is not an implementation: nothing links against it and no call in it does anything. Its whole
 * job is to keep the *surface* the two translation units use honest -- the exact constructor
 * signature (physical address, byte count, direction), the one-argument map() form, the constants
 * and the two types XNU spells differently from package/common/types.h -- so a wrong argument count,
 * a wrong type or a typo fails here instead of in the kernel build. If IOKit changes that surface,
 * this file must change with it; the real declarations are IOKit/IOMemoryDescriptor.h,
 * IOKit/IOTypes.h and IOKit/IOBufferMemoryDescriptor.h.
 *
 * The same pattern (and this comment's reasoning) is package/Bluetooth/tests/stubs/IOKit/
 * IOMemoryDescriptor.h. */
#ifndef DAGU_WIFI_TEST_STUB_IOMEMORYDESCRIPTOR_H
#define DAGU_WIFI_TEST_STUB_IOMEMORYDESCRIPTOR_H

#include "types.h"

/* IOKit/IOTypes.h spellings. IOPhysicalAddress and IOByteCount are 64-bit on arm64; IODirection is
 * an enum whose storage is int-sized, which is why the kernels pass it through IOOptionBits. */
typedef UINT64 IOPhysicalAddress;
typedef UINT64 IOByteCount;
typedef UINT32 IOOptionBits;
typedef UINT32 IODirection;
typedef int    IOReturn;

/* mach/vm_types.h, reached through IOKit in the kernel build. */
typedef UINT64  mach_vm_address_t;
typedef UINT64  mach_vm_size_t;
typedef ADDRESS vm_address_t;

/* task_t is an opaque kernel object; the .cpp only ever passes the global kernel_task through. */
struct task;
typedef struct task *task_t;
extern task_t kernel_task;

enum {
    kIODirectionNone  = 0x0,
    kIODirectionIn    = 0x1,
    kIODirectionOut   = 0x2,
    kIODirectionInOut = 0x3,

    /* IOPartition: physical-address masks and cache modes. */
    kIOMapAnywhere          = 0x00000001,
    kIOMapInhibitCache      = 0x00000020,
    kIOMapWriteCombineCache = 0x00002000,

    kIOReturnSuccess = 0,
};

class IOMemoryMap {
public:
    vm_address_t getVirtualAddress() const; /* pointer-width address, as in IOMemoryMap */
    void release();                         /* OSObject::release() -- IOMemoryMap is an OSObject */
};

class IOMemoryDescriptor {
public:
    static IOMemoryDescriptor *withPhysicalAddress(IOPhysicalAddress address, IOByteCount withLength,
                                                   IODirection withDirection);
    IOMemoryMap *map(IOOptionBits options = 0);
    IOReturn     complete(IODirection forDirection = kIODirectionNone);
    void release(); /* OSObject::release() */
};

#endif /* DAGU_WIFI_TEST_STUB_IOMEMORYDESCRIPTOR_H */

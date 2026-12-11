/* Compile-only stand-in for <libkern/c++/OSData.h>, used ONLY by
 * package/Bluetooth/tests/run-host-tests.sh to type-check package/Bluetooth/DaguBtProbe.cpp on a
 * host with no SDK and no IOKit.
 *
 * It is not a fake implementation: nothing links against it and no call in it does anything. Its
 * whole job is to keep the *surface* the identity publication uses honest -- the property object
 * `IORegistryEntry::getProperty()` hands back, the length/bytes pair `/chosen`'s `unique-chip-id`
 * is read through, and the `OSDynamicCast(Type, object)` call form -- so a wrong return type or a
 * forgotten cast fails here instead of in the kernel build. The real declarations are
 * libkern/c++/OSData.h and libkern/c++/OSObject.h.
 *
 * One deliberate difference from the real header: there, `OSDynamicCast` is a macro built on
 * `safeMetaCast` with the class's meta class; here the same call form resolves to a plain cast,
 * because the runtime half of the check is exactly what -fsyntax-only cannot test anyway. */
#ifndef DAGU_BT_TEST_STUB_OSDATA_H
#define DAGU_BT_TEST_STUB_OSDATA_H

#include "types.h"

class OSObject {
public:
    virtual void retain();
    virtual void release();
};

/* Only ever a pointer in the identity path (IOService::init's argument). */
class OSDictionary;

class OSData : public OSObject {
public:
    UINT32 getLength() const; /* `unsigned int` in libkern */
    const void *getBytesNoCopy() const;
};

/* The real form is the macro in libkern/c++/OSObject.h: OSDynamicCast(Type, object). Keeping the
 * same spelling here means the kernel TU is type-checked against the shape it actually compiles
 * against, not against a hand-written helper. */
#define OSDynamicCast(type, object) ((type *)(void *)(object))

#endif /* DAGU_BT_TEST_STUB_OSDATA_H */

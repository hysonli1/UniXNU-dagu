/* Compile-only stand-in for <IOKit/IOService.h>, used ONLY by
 * package/Bluetooth/tests/run-host-tests.sh to type-check package/Bluetooth/DaguBtProbe.cpp on a
 * host with no SDK and no IOKit.
 *
 * It is not a fake implementation: nothing links against it and no call in it does anything. Its
 * whole job is to keep the *surface* the identity publication (`dagu_bt_publish_identity()`,
 * DaguBtSkCore.h §9.1) uses honest, so that a wrong argument count or a wrong return type fails
 * here instead of in a full kernel build. The reference for that surface is
 * `refs/other/SM8150_UniXNU-j716f-Denis0x00/package/wireless/J716fWcnProbe.cpp:2099-2152`; the
 * real declarations are IOKit/IOService.h, IOKit/IORegistryEntry.h and
 * IOKit/IODeviceTreeSupport.h.
 *
 * What is deliberately NOT here: every overload the probe does not call. A stub that declares
 * `setProperty` in six shapes would let a wrong one compile on the host and fail on the device,
 * which is the opposite of the point. */
#ifndef DAGU_BT_TEST_STUB_IOSERVICE_H
#define DAGU_BT_TEST_STUB_IOSERVICE_H

#include "types.h"
#include "libkern/c++/OSData.h" /* OSObject, OSDictionary, OSDynamicCast */

/* Opaque: the probe only ever passes the DT plane through, never dereferences it. */
class IORegistryPlane;

/* A registry node, reduced to what the identity path does with it: find one by path, read and
 * write properties by name, name it, and put it in the tree. */
class IORegistryEntry : public OSObject {
public:
    static IORegistryEntry *fromPath(const CHAR8 *path, const IORegistryPlane *plane);

    bool setName(const CHAR8 *name);
    OSObject *getProperty(const CHAR8 *key) const;
    /* The two shapes the publication uses: a C string (`device_type`) and a byte buffer with a
     * length (`local-mac-address`, `transport-encoding`/`-speed`). Both answer bool in XNU. */
    bool setProperty(const CHAR8 *key, const CHAR8 *value);
    bool setProperty(const CHAR8 *key, void *bytes, unsigned int length);
};

class IOService : public IORegistryEntry {
public:
    virtual bool init(OSDictionary *dictionary = nullptr);
    /* `attach()` owns nothing on FALSE; `registerService()` is what makes the object enumerable. */
    bool attach(IOService *provider);
    void registerService();

    /* The parent every published service hangs from. */
    static IOService *getPlatform();
};

/* The device-tree plane, declared but not defined: the host half never walks it. */
extern const IORegistryPlane *gIODTPlane;

#endif /* DAGU_BT_TEST_STUB_IOSERVICE_H */

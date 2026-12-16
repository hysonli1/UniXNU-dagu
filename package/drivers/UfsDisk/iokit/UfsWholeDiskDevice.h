/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* package/UfsDisk/iokit/UfsWholeDiskDevice.h
 *
 * The one and only block device the single-container board publishes: `disk0`, the 47.00 GiB RW
 * region of the `unixnu` partition, seen by Apple's IOStorageFamily as a 512-byte-sector whole disk.
 *
 * Layer D of package/UfsDisk (see ../ARCHITECTURE.md). Everything the class does on the data path
 * is delegated to the zero-IOKit engine contract (include/UfsEngineContract.h), so this file is the
 * only place where an IOStorageFamily virtual is answered.
 *
 * ABI note (measured, not assumed): compiled with TARGET_OS_OSX=0 the pinned IOBlockStorageDevice
 * has 190 vtable slots, with reportMediaState at 179 and doAsyncReadWrite at 184. The build script
 * (scripts/dagu/dagu-ufs-disk.py) prepends the iPhoneOS SDK's TargetConditionals.h to force that,
 * exactly like scripts/dagu/dagu-ufs-native.py does for the legacy driver.
 */
#ifndef DAGU_UFSDISK_WHOLE_DISK_DEVICE_H
#define DAGU_UFSDISK_WHOLE_DISK_DEVICE_H

#include "types.h"

#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/storage/IOBlockStorageDevice.h>
#include <IOKit/storage/IOStorage.h>

class UfsWholeDiskDevice : public IOBlockStorageDevice
{
    OSDeclareDefaultStructors(UfsWholeDiskDevice)

public:
    /* Geometry of the RW region, straight from dagu_ufsdisk::partitionScanAndValidate():
     * absolute 4 KiB LBA of disk0 inside UFS LUN 0 and its length in 4 KiB blocks. Touches no
     * hardware; called between init() and attach(). */
    bool configure(UINT64 firstLba4k, UINT64 blocks4k);

    /* Allocate, init, attach and start one whole-disk device below `provider`.
     * Returns the started (online) device with one reference held by the caller, or nullptr after
     * logging the step that failed. Never panics: a storage error has to stay diagnosable. */
    static UfsWholeDiskDevice *publish(IOService *provider, UINT64 firstLba4k, UINT64 blocks4k);

    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    void free() override;

    /* --- IOBlockStorageDevice pure virtuals --- */
    IOReturn doEjectMedia() override;
    IOReturn doFormatMedia(UInt64 byteCapacity) override;
    UInt32   doGetFormatCapacities(UInt64 *capacities, UInt32 capacitiesMaxCount) const override;
    char *   getVendorString() override;
    char *   getProductString() override;
    char *   getRevisionString() override;
    char *   getAdditionalDeviceInfoString() override;
    IOReturn reportBlockSize(UInt64 *blockSize) override;
    IOReturn reportEjectability(bool *isEjectable) override;
    IOReturn reportMaxValidBlock(UInt64 *maxBlock) override;
    IOReturn reportMediaState(bool *mediaPresent, bool *changedState) override;
    IOReturn reportRemovability(bool *isRemovable) override;
    IOReturn reportWriteProtection(bool *isWriteProtected) override;
    IOReturn getWriteCacheState(bool *enabled) override;
    IOReturn setWriteCacheState(bool enabled) override;

    /* --- IOBlockStorageDevice could-be-overridden virtuals that must be honest here --- */
    IOReturn doSynchronizeCache() override;
    IOReturn doSynchronize(UInt64 block, UInt64 nblks, IOStorageSynchronizeOptions options) override;
    IOReturn doAsyncReadWrite(IOMemoryDescriptor *buffer, UInt64 block, UInt64 nblks,
                              IOStorageAttributes *attributes,
                              IOStorageCompletion *completion) override;

    /* Media size in bytes (0 until configure() succeeds); used by the volume lookup to sanity-check
     * that an IOMedia really hangs off this whole disk. */
    UINT64 mediaBytes() const { return fBytes; }

    /* True once start() has published the service and I/O may be issued. */
    bool isOnline() const { return fOnline; }

private:
    UINT64 fFirstLba4k = 0;
    UINT64 fBlocks4k   = 0;
    UINT64 fBytes      = 0;
    bool   fOnline     = false;
};

#endif /* DAGU_UFSDISK_WHOLE_DISK_DEVICE_H */

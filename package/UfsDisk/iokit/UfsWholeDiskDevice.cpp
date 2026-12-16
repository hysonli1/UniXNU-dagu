/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* package/UfsDisk/iokit/UfsWholeDiskDevice.cpp
 *
 * disk0: the 47.00 GiB whole disk of the `unixnu` partition, as an IOBlockStorageDevice.
 *
 * Every method below is a thin, honest translation of one IOStorageFamily virtual into the
 * zero-IOKit engine contract. Three rules govern this file:
 *
 *   1. Never panic on an I/O error. A bad block has to surface as kIOReturnIOError through the
 *      request's completion action, exactly like a real SSD does, so APFS can retry or fail the
 *      single request instead of taking the machine down.
 *   2. Never lie about the medium. Writable, non-removable, non-ejectable, cache enabled, and a
 *      stable 512-byte logical sector, because the inner GPT and every APFS 4 KiB block were laid
 *      out for that (include/UfsGptLayout.h, include/UfsBlockPlan.h).
 *   3. Report the two characteristic dictionaries SpaceAttribution and libMobileGestalt need:
 *      `Device Characteristics: Medium Type = Solid State` and
 *      `Protocol Characteristics: Physical Interconnect = Apple Fabric, Location = Internal`.
 *      Without the second one "iPad Storage" reports Zero KB even though the disk is fine.
 *
 * The class initializer emitted for this file (`__GLOBAL__sub_I_UfsWholeDiskDevice.cpp`) is removed
 * from __DATA,__mod_init_func by scripts/dagu/dagu-ufs-disk.py and invoked by hand from
 * UfsBootstrap.cpp, after IOStorageFamily has been loaded: constructing the metaclass any earlier
 * leaves the superclass chain unresolved and the class unregistrable.
 */
#include "UfsWholeDiskDevice.h"

#include "UfsDiskAbi.h"
#include "UfsEngineContract.h"

#include "DebugUtil/DebugUtil.h"

#include <IOKit/IOLib.h>
#include <IOKit/IOBSD.h>
#include <IOKit/storage/IOStorageDeviceCharacteristics.h>
#include <IOKit/storage/IOStorageProtocolCharacteristics.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>

OSDefineMetaClassAndStructors(UfsWholeDiskDevice, IOBlockStorageDevice)

namespace {

constexpr UINT64 kSectorBytes = UFSDISK_LOGICAL_SECTOR_BYTES;

/* IOMemoryDescriptor -> UfsUserBufferOps bridge. `copyFromUser` moves caller bytes into a kernel
 * buffer (write path), `copyToUser` moves kernel bytes back into the caller's pages (read path);
 * names are from the engine's point of view, i.e. relative to the XNU user of the disk. */
UINT64 descriptorRead(VOID *ctx, UINT64 bufByteOffset, VOID *dstKernelVa, UINT64 byteLen)
{
    IOMemoryDescriptor *descriptor = static_cast<IOMemoryDescriptor *>(ctx);
    return static_cast<UINT64>(descriptor->readBytes(static_cast<IOByteCount>(bufByteOffset),
                                                    dstKernelVa,
                                                    static_cast<IOByteCount>(byteLen)));
}

UINT64 descriptorWrite(VOID *ctx, UINT64 bufByteOffset, const VOID *srcKernelVa, UINT64 byteLen)
{
    IOMemoryDescriptor *descriptor = static_cast<IOMemoryDescriptor *>(ctx);
    return static_cast<UINT64>(descriptor->writeBytes(static_cast<IOByteCount>(bufByteOffset),
                                                     srcKernelVa,
                                                     static_cast<IOByteCount>(byteLen)));
}

/* Engine status -> IOReturn. kIOReturnSuccess happens to be 0, but map explicitly so a future
 * status code cannot silently alias success. */
IOReturn returnFromStatus(INT32 status)
{
    switch (status) {
    case dagu_ufsdisk::kUfsStatusOk:          return kIOReturnSuccess;
    case dagu_ufsdisk::kUfsStatusBadArgument: return kIOReturnBadArgument;
    case dagu_ufsdisk::kUfsStatusNotReady:    return kIOReturnNotReady;
    case dagu_ufsdisk::kUfsStatusIoError:     return kIOReturnIOError;
    default:                                  return kIOReturnError;
    }
}

} /* namespace */

bool UfsWholeDiskDevice::configure(UINT64 firstLba4k, UINT64 blocks4k)
{
    if (!blocks4k) {
        LOG_ERROR(TAG_UFS, UFS_CORE, "disk0: refusing empty geometry\n");
        return false;
    }
    fFirstLba4k = firstLba4k;
    fBlocks4k   = blocks4k;
    fBytes      = blocks4k * UFSDISK_PHYS_BLOCK_BYTES;
    LOG_DEBUG(TAG_UFS, UFS_CORE, "disk0: first4k=%llu blocks4k=%llu bytes=%llu\n",
              static_cast<unsigned long long>(fFirstLba4k),
              static_cast<unsigned long long>(fBlocks4k),
              static_cast<unsigned long long>(fBytes));
    return true;
}

UfsWholeDiskDevice *UfsWholeDiskDevice::publish(IOService *provider, UINT64 firstLba4k, UINT64 blocks4k)
{
    if (!provider) {
        LOG_ERROR(TAG_UFS, UFS_CORE, "disk0: no provider to attach to\n");
        return nullptr;
    }

    UfsWholeDiskDevice *device = OSTypeAlloc(UfsWholeDiskDevice);
    if (!device) {
        LOG_ERROR(TAG_UFS, UFS_CORE, "disk0: allocation failed\n");
        return nullptr;
    }
    if (!device->init(nullptr) || !device->configure(firstLba4k, blocks4k)) {
        LOG_ERROR(TAG_UFS, UFS_CORE, "disk0: init/configure failed\n");
        device->release();
        return nullptr;
    }
    if (!device->attach(provider)) {
        LOG_ERROR(TAG_UFS, UFS_CORE, "disk0: attach failed\n");
        device->release();
        return nullptr;
    }
    if (!device->start(provider)) {
        LOG_ERROR(TAG_UFS, UFS_CORE, "disk0: start failed\n");
        device->detach(provider);
        device->release();
        return nullptr;
    }
    return device;
}

bool UfsWholeDiskDevice::start(IOService *provider)
{
    if (!fBytes || !IOBlockStorageDevice::start(provider)) {
        return false;
    }

    /* The medium is flash. IOMediaBSDClient answers DKIOCISSOLIDSTATE from this dictionary, which
     * any media above this device inherits: without it XNU treats the disk as rotating and applies
     * spin-up throttles, small read-ahead and page-in clusters, and drops MNTK_SSD. */
    OSDictionary *characteristics = OSDictionary::withCapacity(1);
    OSString *medium = OSString::withCString(kIOPropertyMediumTypeSolidStateKey);
    if (characteristics && medium &&
        characteristics->setObject(kIOPropertyMediumTypeKey, medium)) {
        setProperty(kIOPropertyDeviceCharacteristicsKey, characteristics);
    } else {
        LOG_WARN(TAG_UFS, UFS_CORE, "disk0: Solid State characteristic not published\n");
    }
    OSSafeReleaseNULL(medium);
    OSSafeReleaseNULL(characteristics);

    /* Internal + Apple Fabric. SpaceAttribution (SAVolumeSizer) and StorageData read these to decide
     * that this is built-in storage; when the location is missing the volume is sized as external
     * and "iPad Storage" shows Zero KB. Two entries, so this is not cosmetic. */
    OSDictionary *protocol = OSDictionary::withCapacity(2);
    OSString *interconnect = OSString::withCString(kIOPropertyPhysicalInterconnectTypeAppleFabric);
    OSString *location = OSString::withCString(kIOPropertyInternalKey);
    if (protocol && interconnect && location &&
        protocol->setObject(kIOPropertyPhysicalInterconnectTypeKey, interconnect) &&
        protocol->setObject(kIOPropertyPhysicalInterconnectLocationKey, location)) {
        setProperty(kIOPropertyProtocolCharacteristicsKey, protocol);
    } else {
        LOG_WARN(TAG_UFS, UFS_CORE, "disk0: protocol characteristics not published\n");
    }
    OSSafeReleaseNULL(interconnect);
    OSSafeReleaseNULL(location);
    OSSafeReleaseNULL(protocol);

    fOnline = true;
    registerService();

    LOG_INFO(TAG_UFS, UFS_CORE, "disk0: online, %llu sectors of %llu B\n",
             static_cast<unsigned long long>(fBytes / kSectorBytes),
             static_cast<unsigned long long>(fBytes));
    return true;
}

void UfsWholeDiskDevice::stop(IOService *provider)
{
    fOnline = false;
    IOBlockStorageDevice::stop(provider);
}

void UfsWholeDiskDevice::free()
{
    IOBlockStorageDevice::free();
}

/* --- Identity strings --- */

char *UfsWholeDiskDevice::getVendorString()
{
    return const_cast<char *>("UniXNU");
}

char *UfsWholeDiskDevice::getProductString()
{
    return const_cast<char *>("dagu UFS LUN 0 single APFS container");
}

char *UfsWholeDiskDevice::getRevisionString()
{
    return const_cast<char *>("1.0");
}

char *UfsWholeDiskDevice::getAdditionalDeviceInfoString()
{
    return const_cast<char *>("47 GiB whole disk (logical 512 B, physical 4096 B, 4 KiB aligned)");
}

/* --- Media description --- */

IOReturn UfsWholeDiskDevice::reportBlockSize(UInt64 *blockSize)
{
    if (!blockSize) {
        return kIOReturnBadArgument;
    }
    *blockSize = kSectorBytes;
    return kIOReturnSuccess;
}

IOReturn UfsWholeDiskDevice::reportMaxValidBlock(UInt64 *maxBlock)
{
    if (!maxBlock || !fBytes) {
        return kIOReturnBadArgument;
    }
    *maxBlock = (fBytes / kSectorBytes) - 1ULL;
    return kIOReturnSuccess;
}

IOReturn UfsWholeDiskDevice::reportEjectability(bool *isEjectable)
{
    if (!isEjectable) {
        return kIOReturnBadArgument;
    }
    *isEjectable = false;
    return kIOReturnSuccess;
}

IOReturn UfsWholeDiskDevice::reportRemovability(bool *isRemovable)
{
    if (!isRemovable) {
        return kIOReturnBadArgument;
    }
    *isRemovable = false;
    return kIOReturnSuccess;
}

IOReturn UfsWholeDiskDevice::reportWriteProtection(bool *isWriteProtected)
{
    if (!isWriteProtected) {
        return kIOReturnBadArgument;
    }
    *isWriteProtected = false;
    return kIOReturnSuccess;
}

IOReturn UfsWholeDiskDevice::reportMediaState(bool *mediaPresent, bool *changedState)
{
    if (!mediaPresent) {
        return kIOReturnBadArgument;
    }
    *mediaPresent = fOnline;
    if (changedState) {
        *changedState = false;
    }
    return kIOReturnSuccess;
}

IOReturn UfsWholeDiskDevice::getWriteCacheState(bool *enabled)
{
    if (!enabled) {
        return kIOReturnBadArgument;
    }
    /* Honest report: the UFS device has a write cache and the engine relies on SYNCHRONIZE CACHE
     * (doSynchronizeCache / doSynchronize) to make APFS checkpoints durable. Claiming otherwise
     * would make the filesystem skip the barriers it needs. */
    *enabled = true;
    return kIOReturnSuccess;
}

IOReturn UfsWholeDiskDevice::setWriteCacheState(bool enabled)
{
    /* The cache stays on: there is no non-flushing write path to fall back to, and the hardware
     * cache is what makes 4 KiB random writes acceptable. Report success, like a fixed disk that
     * cannot change the setting. */
    (void)enabled;
    return kIOReturnSuccess;
}

/* --- Format / eject: unsupported, but never fatal --- */

IOReturn UfsWholeDiskDevice::doEjectMedia()
{
    return kIOReturnUnsupported;
}

IOReturn UfsWholeDiskDevice::doFormatMedia(UInt64 byteCapacity)
{
    (void)byteCapacity;
    return kIOReturnUnsupported;
}

UInt32 UfsWholeDiskDevice::doGetFormatCapacities(UInt64 *capacities, UInt32 capacitiesMaxCount) const
{
    (void)capacities;
    (void)capacitiesMaxCount;
    return 0;
}

/* --- Cache flush --- */

IOReturn UfsWholeDiskDevice::doSynchronizeCache()
{
    if (!fOnline) {
        return kIOReturnNotReady;
    }
    const INT32 status = dagu_ufsdisk::engineSyncCache();
    if (status != dagu_ufsdisk::kUfsStatusOk) {
        LOG_ERROR(TAG_UFS, UFS_IO, "disk0: SYNCHRONIZE CACHE failed (%d)\n", static_cast<int>(status));
        return kIOReturnIOError;
    }
    return kIOReturnSuccess;
}

IOReturn UfsWholeDiskDevice::doSynchronize(UInt64 block, UInt64 nblks,
                                           IOStorageSynchronizeOptions options)
{
    /* A UFS SYNCHRONIZE CACHE(10) drains the whole device cache; a range flush is not expressible,
     * so a range request is satisfied by the full flush (always stronger than asked for). */
    (void)block;
    (void)nblks;
    (void)options;
    return doSynchronizeCache();
}

/* --- The data path --- */

IOReturn UfsWholeDiskDevice::doAsyncReadWrite(IOMemoryDescriptor *buffer, UInt64 block, UInt64 nblks,
                                              IOStorageAttributes *attributes,
                                              IOStorageCompletion *completion)
{
    if (!buffer || !completion || !completion->action || !nblks) {
        return kIOReturnBadArgument;
    }
    if (!fOnline || !fBytes) {
        return kIOReturnNotReady;
    }

    const UINT64 totalSectors = fBytes / kSectorBytes;
    if (block >= totalSectors || nblks > totalSectors - block) {
        LOG_ERROR(TAG_UFS, UFS_IO, "disk0: request past end (block=%llu nblks=%llu of %llu)\n",
                  static_cast<unsigned long long>(block),
                  static_cast<unsigned long long>(nblks),
                  static_cast<unsigned long long>(totalSectors));
        return kIOReturnBadArgument;
    }

    const UINT64 byteLen = nblks * kSectorBytes;
    const IOByteCount bufferBytes = buffer->getLength();
    if (bufferBytes < static_cast<IOByteCount>(byteLen)) {
        LOG_ERROR(TAG_UFS, UFS_IO, "disk0: descriptor too small (%llu < %llu)\n",
                  static_cast<unsigned long long>(bufferBytes),
                  static_cast<unsigned long long>(byteLen));
        return kIOReturnBadArgument;
    }

    const IODirection direction = buffer->getDirection();
    const bool isRead = (direction & kIODirectionIn) != 0;
    const bool isWrite = !isRead && (direction & kIODirectionOut) != 0;
    if (!isRead && !isWrite) {
        return kIOReturnBadArgument;
    }

    dagu_ufsdisk::UfsUserBufferOps bufferOps = {};
    bufferOps.ctx = buffer;
    bufferOps.copyFromUser = descriptorRead;
    bufferOps.copyToUser = descriptorWrite;

    UINT64 done = 0;
    INT32 status = dagu_ufsdisk::kUfsStatusError;
    if (isRead) {
        status = dagu_ufsdisk::engineReadSectors512(block, nblks, bufferOps, &done);
    } else {
        const bool fua = attributes && ((attributes->options & kIOStorageOptionForceUnitAccess) != 0);
        status = dagu_ufsdisk::engineWriteSectors512(block, nblks, fua, bufferOps, &done);
    }

    const IOReturn result = returnFromStatus(status);
    if (result != kIOReturnSuccess) {
        LOG_ERROR(TAG_UFS, UFS_IO, "disk0: %s failed status=%d block=%llu nblks=%llu done=%llu\n",
                  isRead ? "read" : "write", static_cast<int>(status),
                  static_cast<unsigned long long>(block),
                  static_cast<unsigned long long>(nblks),
                  static_cast<unsigned long long>(done));
    }

    /* The submission itself always succeeded once the request was accepted: the result of the
     * transfer travels through the completion action, which is the contract IOBlockStorageDriver
     * expects. Returning the error here as well would report it twice. */
    completion->action(completion->target, completion->parameter, result, done);
    return kIOReturnSuccess;
}

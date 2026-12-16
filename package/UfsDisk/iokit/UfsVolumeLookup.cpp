/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* package/UfsDisk/iokit/UfsVolumeLookup.cpp
 *
 * The two answers the single-container XNU patch needs from the storage stack, plus a compatibility
 * stub for the retired owner-trust path.
 *
 *   native_ufs_single_disk_root_authorized(root_dev)
 *       "is this dev_t an IOMedia whose provider chain ends at my UfsWholeDiskDevice?"
 *       Used instead of FSIOC_KERNEL_ROOTAUTH so the root volume of the one APFS container on the
 *       one whole disk is authorized by construction rather than by an owner signature.
 *
 *   native_ufs_volume_device(uuid, ...)
 *       "find the Data volume of this container and give me /dev/name, dev_t and Size."
 *       Used for the writable Data volume of the same container. Three selectors are accepted:
 *       a 36-character UUID (exact "UUID" property match), "AUTO", or "Data" (the volume the image
 *       builder creates): the latter two take the one leaf volume named "Data" whose UUID is not
 *       the root volume's, proving to be unique by scanning the whole registry. `ufsdisk-data-uuid`
 *       on the boot command line overrides whichever selector was compiled in. It must be tolerant
 *       of APFS publishing volume media asynchronously: after EPSS raises the CPU clock the
 *       container probe can finish long after the mount of `/`, so there is a 100 x 100 ms
 *       back-off. Inside one attempt it also waits for IOMediaBSDClient to have attached
 *       BSD Name/Major/Minor, because those are set by a separate client that does not exist at
 *       media creation time.
 *
 * Neither function performs I/O or writes anything; both are read-only registry queries, safe to
 * call from the mount path.
 */
#include "UfsWholeDiskDevice.h"

#include "UfsDiskAbi.h"

#include "DebugUtil/DebugUtil.h"

#include <IOKit/IOBSD.h>
#include <IOKit/IOLib.h>
#include <IOKit/IORegistryEntry.h>
#include <IOKit/IOService.h>
#include <IOKit/storage/IOMedia.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSIterator.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <pexpert/pexpert.h>

#include <sys/types.h>

namespace {

/* 100 attempts x 100 ms = 10 s: the ceiling chosen in the design book for the Data volume to show
 * up after the root mount. Kept identical to the legacy driver's owner-data wait. */
constexpr unsigned kLookupAttempts = 100;
constexpr UINT32   kLookupStepMs   = 100;
constexpr unsigned kMaxRegistryScan = 512;

/* Single-container selection: the writable volume is the one APFS volume of the container named
 * "Data" that is NOT the root volume. The root (OS) UUID never changes - it is the OS volume of the
 * image - while the Data volume is created by the offline image builder, so its own UUID does not
 * exist yet when the kernel is compiled. Selecting it by name plus "everything but the root" keeps
 * the kernel build independent of the image build; the uniqueness check below is what keeps a
 * second volume from ever being mounted over /private/var by mistake.
 *
 * `ufsdisk-data-uuid=<UUID>` on the boot command line overrides the compiled-in selector with an
 * exact UUID, so a bring-up run can pin one specific volume without rebuilding the kernel. */
constexpr const char *kDataVolumeName = "Data";
constexpr const char *kRootVolumeUuid = "04769D26-2CA0-4825-B443-E2E5F88300F2";
constexpr const char *kDataUuidBootArg = "ufsdisk-data-uuid";
constexpr unsigned    kUuidTextLength = 36;

/* Is `entry`, or any ancestor in the service plane, the whole-disk device we published? A parent
 * chain of depth 64 is far more than the disk0s1s2 -> AppleAPFSVolume -> ... -> UfsWholeDiskDevice
 * chain ever needs, and it bounds a malformed registry. */
bool hasWholeDiskAncestor(IORegistryEntry *entry)
{
    for (unsigned depth = 0; depth < 64 && entry; ++depth) {
        if (OSDynamicCast(UfsWholeDiskDevice, entry) != nullptr) {
            return true;
        }
        entry = entry->getParentEntry(gIOServicePlane);
    }
    return false;
}

/* Case-insensitive equality for UUID strings. APFS reports upper case today, but a volume created by
 * another tool may not, and a UUID match must not depend on that. */
bool uuidEquals(const CHAR8 *left, const CHAR8 *right)
{
    if (!left || !right) {
        return false;
    }
    for (;; ++left, ++right) {
        CHAR8 a = *left;
        CHAR8 b = *right;
        if (a >= 'a' && a <= 'z') {
            a = static_cast<CHAR8>(a - 'a' + 'A');
        }
        if (b >= 'a' && b <= 'z') {
            b = static_cast<CHAR8>(b - 'a' + 'A');
        }
        if (a != b) {
            return false;
        }
        if (!a) {
            return true;
        }
    }
}

bool bsdIdentity(IOService *media, CHAR8 *nameOut, UINTN nameCapacity,
                 UINT32 *majorOut, UINT32 *minorOut)
{
    OSString *name = OSDynamicCast(OSString, media->getProperty(kIOBSDNameKey));
    OSNumber *majorNumber = OSDynamicCast(OSNumber, media->getProperty(kIOBSDMajorKey));
    OSNumber *minorNumber = OSDynamicCast(OSNumber, media->getProperty(kIOBSDMinorKey));
    if (!name || !majorNumber || !minorNumber) {
        return false;
    }
    const CHAR8 *cString = name->getCStringNoCopy();
    if (!cString || !cString[0]) {
        return false;
    }
    strlcpy(nameOut, cString, nameCapacity);
    *majorOut = static_cast<UINT32>(majorNumber->unsigned32BitValue());
    *minorOut = static_cast<UINT32>(minorNumber->unsigned32BitValue());
    return true;
}

/* Is this selector a name rather than a UUID? "AUTO" is the compiled-in default of the single
 * container mode; "Data" is the same request spelled the way the volume is named. */
bool isAutoSelector(const CHAR8 *selector)
{
    return selector && (uuidEquals(selector, "AUTO") || uuidEquals(selector, kDataVolumeName));
}

/* A UUID string is exactly 36 characters; anything else was meant as a volume name. */
bool isUuidText(const CHAR8 *text)
{
    unsigned length = 0;
    while (text[length]) {
        ++length;
    }
    return length == kUuidTextLength;
}

/* One pass over the IOMedia services. Returns true only when the media with this UUID exists, hangs
 * off our whole disk, and already carries a complete BSD identity. */
bool findVolumeMedia(const CHAR8 *uuid, CHAR8 *bsdPathOut, UINTN pathCapacity,
                     INT32 *devOut, UINT64 *bytesOut)
{
    OSDictionary *matching = IOService::serviceMatching(kIOMediaClass);
    OSIterator *iterator = matching ? IOService::getMatchingServices(matching) : nullptr;
    bool found = false;
    unsigned scanned = 0;

    while (iterator && !found && scanned++ < kMaxRegistryScan) {
        IOService *media = OSDynamicCast(IOService, iterator->getNextObject());
        if (!media) {
            break;
        }
        OSString *identifier = OSDynamicCast(OSString, media->getProperty("UUID"));
        if (!identifier || !uuidEquals(identifier->getCStringNoCopy(), uuid)) {
            continue;
        }
        if (!hasWholeDiskAncestor(media)) {
            continue;
        }
        CHAR8 name[64] = {};
        UINT32 volumeMajor = 0;
        UINT32 volumeMinor = 0;
        if (!bsdIdentity(media, name, sizeof(name), &volumeMajor, &volumeMinor)) {
            /* The media exists but IOMediaBSDClient has not published the BSD node yet: keep polling
             * rather than reporting the volume missing. */
            LOG_DEBUG(TAG_UFS, UFS_CORE, "volume %s: waiting for BSD identity\n", uuid);
            continue;
        }
        OSNumber *size = OSDynamicCast(OSNumber, media->getProperty(kIOMediaSizeKey));
        const UINT64 mediaBytes = size ? static_cast<UINT64>(size->unsigned64BitValue()) : 0ULL;
        snprintf(bsdPathOut, pathCapacity, "/dev/%s", name);
        *devOut = static_cast<INT32>(makedev(volumeMajor, volumeMinor));
        *bytesOut = mediaBytes;
        LOG_INFO(TAG_UFS, UFS_CORE, "volume %s: %s dev=%u/%u bytes=%llu\n", uuid, bsdPathOut,
                 static_cast<unsigned>(volumeMajor), static_cast<unsigned>(volumeMinor),
                 static_cast<unsigned long long>(mediaBytes));
        found = true;
    }

    OSSafeReleaseNULL(iterator);
    OSSafeReleaseNULL(matching);
    return found;
}

/* One pass over the IOMedia services looking for THE writable volume of the single container: a
 * leaf media below our whole disk, named "Data", carrying a UUID that is not the root volume's, and
 * already published with a complete BSD identity.
 *
 * Uniqueness is the safety property: this feeds `mount("apfs", "/private/var", ...)`, and a wrong
 * pick would put the root volume read-write over /private/var. The scan therefore runs to the end
 * of the registry instead of stopping at the first hit, and a second match rejects the whole
 * attempt (the caller keeps polling and eventually reports the failure). */
bool findDataVolumeMedia(CHAR8 *bsdPathOut, UINTN pathCapacity, INT32 *devOut, UINT64 *bytesOut)
{
    OSDictionary *matching = IOService::serviceMatching(kIOMediaClass);
    OSIterator *iterator = matching ? IOService::getMatchingServices(matching) : nullptr;
    IOService *candidate = nullptr;
    unsigned matches = 0;
    unsigned scanned = 0;

    while (iterator && scanned++ < kMaxRegistryScan) {
        IOService *media = OSDynamicCast(IOService, iterator->getNextObject());
        if (!media) {
            break;
        }
        if (!hasWholeDiskAncestor(media)) {
            continue;
        }
        /* The registry entry name under the service plane is what IOMedia is registered as
         * ("Data"); the "Name" property is accepted too, because not every publication sets the
         * entry name. */
        const CHAR8 *entry = media->getName(gIOServicePlane);
        OSString *property = OSDynamicCast(OSString, media->getProperty("Name"));
        const CHAR8 *named = property ? property->getCStringNoCopy() : nullptr;
        if (!(entry && uuidEquals(entry, kDataVolumeName)) &&
            !(named && uuidEquals(named, kDataVolumeName))) {
            continue;
        }
        OSBoolean *leaf = OSDynamicCast(OSBoolean, media->getProperty(kIOMediaLeafKey));
        if (leaf != kOSBooleanTrue) {
            continue;
        }
        OSString *identifier = OSDynamicCast(OSString, media->getProperty("UUID"));
        const CHAR8 *uuid = identifier ? identifier->getCStringNoCopy() : nullptr;
        if (!uuid || !uuid[0] || uuidEquals(uuid, kRootVolumeUuid)) {
            continue;
        }
        CHAR8 name[64] = {};
        UINT32 volumeMajor = 0;
        UINT32 volumeMinor = 0;
        if (!bsdIdentity(media, name, sizeof(name), &volumeMajor, &volumeMinor)) {
            /* Published, but IOMediaBSDClient has not attached yet: keep polling. */
            continue;
        }
        ++matches;
        candidate = media;
        if (matches > 1) {
            break;
        }
    }

    OSSafeReleaseNULL(iterator);
    OSSafeReleaseNULL(matching);

    if (matches != 1 || !candidate) {
        if (matches > 1) {
            LOG_WARN(TAG_UFS, UFS_CORE, "Data volume: %u candidates named \"%s\" - refusing to guess\n",
                     matches, kDataVolumeName);
        }
        return false;
    }

    CHAR8 name[64] = {};
    UINT32 volumeMajor = 0;
    UINT32 volumeMinor = 0;
    if (!bsdIdentity(candidate, name, sizeof(name), &volumeMajor, &volumeMinor)) {
        return false;
    }
    OSNumber *size = OSDynamicCast(OSNumber, candidate->getProperty(kIOMediaSizeKey));
    const UINT64 mediaBytes = size ? static_cast<UINT64>(size->unsigned64BitValue()) : 0ULL;
    snprintf(bsdPathOut, pathCapacity, "/dev/%s", name);
    *devOut = static_cast<INT32>(makedev(volumeMajor, volumeMinor));
    *bytesOut = mediaBytes;
    LOG_INFO(TAG_UFS, UFS_CORE, "Data volume: %s dev=%u/%u bytes=%llu (selected by name)\n", bsdPathOut,
             static_cast<unsigned>(volumeMajor), static_cast<unsigned>(volumeMinor),
             static_cast<unsigned long long>(mediaBytes));
    return true;
}

} /* namespace */

extern "C" INT32 native_ufs_single_disk_root_authorized(INT32 root_dev)
{
    if (root_dev <= 0) {
        return 0;
    }
    const UINT32 wantedMajor = static_cast<UINT32>(major(static_cast<uint32_t>(root_dev)));
    const UINT32 wantedMinor = static_cast<UINT32>(minor(static_cast<uint32_t>(root_dev)));

    OSDictionary *matching = IOService::serviceMatching(kIOMediaClass);
    OSIterator *iterator = matching ? IOService::getMatchingServices(matching) : nullptr;
    bool authorized = false;
    unsigned scanned = 0;

    while (iterator && !authorized && scanned++ < kMaxRegistryScan) {
        IOService *media = OSDynamicCast(IOService, iterator->getNextObject());
        if (!media) {
            break;
        }
        OSNumber *mediaMajor = OSDynamicCast(OSNumber, media->getProperty(kIOBSDMajorKey));
        if (!mediaMajor || static_cast<UINT32>(mediaMajor->unsigned32BitValue()) != wantedMajor) {
            continue;
        }
        OSNumber *mediaMinor = OSDynamicCast(OSNumber, media->getProperty(kIOBSDMinorKey));
        if (!mediaMinor || static_cast<UINT32>(mediaMinor->unsigned32BitValue()) != wantedMinor) {
            continue;
        }
        authorized = hasWholeDiskAncestor(media);
    }

    OSSafeReleaseNULL(iterator);
    OSSafeReleaseNULL(matching);

    LOG_INFO(TAG_UFS, UFS_CORE, "root auth: dev=%u/%u %s\n",
             static_cast<unsigned>(wantedMajor), static_cast<unsigned>(wantedMinor),
             authorized ? "on disk0" : "not on disk0");
    return authorized ? 1 : 0;
}

extern "C" INT32 native_ufs_volume_device(const CHAR8 *uuid_cstr, CHAR8 *bsd_path_out, UINTN path_cap,
                                          INT32 *dev_out, UINT64 *bytes_out)
{
    if (!uuid_cstr || !uuid_cstr[0] || !bsd_path_out || path_cap < 8 || !dev_out || !bytes_out) {
        return 0;
    }
    bsd_path_out[0] = '\0';
    *dev_out = 0;
    *bytes_out = 0;

    /* An exact UUID on the command line always wins over the compiled-in selector: it lets one
     * bring-up run address a specific volume without a kernel rebuild. */
    const CHAR8 *selector = uuid_cstr;
    CHAR8 override[64] = {};
    if (PE_parse_boot_argn(kDataUuidBootArg, override, sizeof(override)) && override[0]) {
        if (isUuidText(override) || isAutoSelector(override)) {
            selector = override;
            LOG_INFO(TAG_UFS, UFS_CORE, "volume selector: boot-arg %s=%s overrides %s\n",
                     kDataUuidBootArg, override, uuid_cstr);
        } else {
            LOG_WARN(TAG_UFS, UFS_CORE, "boot-arg %s=%s is not a 36-character UUID, ignored\n",
                     kDataUuidBootArg, override);
        }
    }

    const bool byName = isAutoSelector(selector);
    for (unsigned attempt = 0; attempt < kLookupAttempts; ++attempt) {
        const bool found = byName
            ? findDataVolumeMedia(bsd_path_out, path_cap, dev_out, bytes_out)
            : findVolumeMedia(selector, bsd_path_out, path_cap, dev_out, bytes_out);
        if (found) {
            return 1;
        }
        if (attempt + 1 < kLookupAttempts) {
            IOSleep(kLookupStepMs);
        }
    }

    LOG_WARN(TAG_UFS, UFS_CORE, "volume %s not published after %u ms\n", selector,
             static_cast<unsigned>(kLookupAttempts * kLookupStepMs));
    return 0;
}

extern "C" INT32 native_ufs_block_authenticates(IOService *provider, const CHAR8 *uuid, UINT8 *digest)
{
    /* Single-container board: root authorization is structural (a volume of the one whole disk),
     * there is no owner-signed manifest to authenticate against. Never claim a mismatch either,
     * so a caller that only asks "does this block device authenticate" sees "not applicable". */
    (void)provider;
    (void)uuid;
    (void)digest;
    return 0;
}

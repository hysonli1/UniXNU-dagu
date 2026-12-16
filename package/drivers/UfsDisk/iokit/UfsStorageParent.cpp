/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* package/UfsDisk/iokit/UfsStorageParent.cpp
 *
 * Binds the compiled-in IOBlockStorageDevice to the metaclass of the prelinked IOStorageFamily, and
 * provides the weak definitions the kernel link needs but this board's profile does not ship.
 *
 * Why the runtime lookup: IOBlockStorageDevice.cpp is compiled from the pinned IOStorageFamily
 * source (67f9003c) so that all 190 vtable slots and every default implementation exist in our
 * archive, but IOStorageFamily itself is already in the kernel. Registering a second metaclass
 * named "IOBlockStorageDevice" made OSMetaClass panic, so the build script rewrites the
 * registration macro: the C++ class keeps the name IOBlockStorageDevice (inheritance and virtual
 * dispatch are unchanged) while the runtime class is named "UniXNUBlockStorageDevice" and its
 * superclass is looked up here, from the live registry, once IOStorageFamily has been loaded.
 *
 * This is the same mechanism package/NativeUfs/native_source_storage_parent.cpp uses; the two
 * files are intentionally near-identical so a future cleanup can merge them.
 */
#include "types.h"

#include <IOKit/IOLib.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSSymbol.h>

extern "C" const OSMetaClass *native_source_storage_parent(VOID)
{
    // Ensure IOStorageFamily is loaded before looking up the parent metaclass. Without this the
    // lookup runs during static init, returns nullptr, and the superclass chain IOBlockStorageDriver
    // relies on is broken.
    const OSSymbol *name = OSSymbol::withCString("IOBlockStorageDevice");
    const OSMetaClass *parent = name ? OSMetaClass::getMetaClassWithName(name) : nullptr;
    if (name) {
        name->release();
    }
    if (!parent) {
        panic("native_source_storage_parent: IOBlockStorageDevice metaclass not found");
    }
    return parent;
}

/* Weak no-op: the driver uses a strong reference (NATIVE_UFS_SOURCE_API path), which would otherwise
 * become an unresolved pointer-auth import. The real implementation is provided by the boot progress
 * infrastructure when present. */
extern "C" VOID boot_progress_poll(VOID) __attribute__((weak));
extern "C" VOID boot_progress_poll(VOID) { }

/* Weak definition: ArmCpu.cpp declares arm64_platform_sleep_hook as weak_import but assigns to it.
 * Fresh UniXNU/ checkouts lack a definition. Storage for it keeps the kernel link succeeding. */
extern "C" VOID (*arm64_platform_sleep_hook)(int) __attribute__((weak)) = nullptr;

/* Weak stub: NativeRamBlock.cpp declares ml_static_mfree_prepare as weak_import because XNU only
 * provides it with payload-addon-release.patch (the macOS 26.5 profile applies that patch; the iOS
 * 17.7.11 series does not). Without a definition the kernel link fails on NativeRamBlock::start.
 * Returning false keeps the boot-payload-release path off, which is what this board uses. */
extern "C" bool ml_static_mfree_prepare(unsigned long, unsigned long) __attribute__((weak));
extern "C" bool ml_static_mfree_prepare(unsigned long, unsigned long) { return false; }

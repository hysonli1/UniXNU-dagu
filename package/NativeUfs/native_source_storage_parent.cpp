#include "types.h"
#include <IOKit/IOLib.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSSymbol.h>
#include <libkern/OSKextLib.h>

extern "C" const OSMetaClass *native_source_storage_parent(VOID)
{
    // Ensure IOStorageFamily is loaded before looking up the parent metaclass.
    // Without this, the lookup runs during static init and returns nullptr,
    // breaking the superclass chain that IOBlockStorageDriver relies on.
    // OSKextLoadKextWithIdentifier removed: too early in static init for this board.
    const OSSymbol *name = OSSymbol::withCString("IOBlockStorageDevice");
    const OSMetaClass *parent = name ? OSMetaClass::getMetaClassWithName(name) : nullptr;
    if (name) name->release();
    if (!parent) panic("native_source_storage_parent: IOBlockStorageDevice metaclass not found");
    return parent;
}

// Weak no-op: the driver uses a strong reference (NATIVE_UFS_SOURCE_API path)
// which would otherwise be an unresolved pointer-auth import. The real
// implementation is provided by the boot progress infrastructure when present.
extern "C" VOID boot_progress_poll(VOID) __attribute__((weak));
extern "C" VOID boot_progress_poll(VOID) { }

// Weak definition: ArmCpu.cpp declares arm64_platform_sleep_hook as weak_import
// but assigns to it. Fresh UniXNU/ checkouts lack a definition. This provides
// storage so the kernel link succeeds.
extern "C" VOID (*arm64_platform_sleep_hook)(int) __attribute__((weak)) = nullptr;

// Weak stub: drivers/RamBlock/NativeRamBlock.cpp declares ml_static_mfree_prepare as
// weak_import because XNU only provides it with payload-addon-release.patch (the macOS
// 26.5 profile applies that patch; the iOS 17.7.11 series does not). Without a
// definition the kernel link fails on NativeRamBlock::start. Returning false simply
// keeps the boot-payload-release path off, which is what this board uses.
extern "C" bool ml_static_mfree_prepare(unsigned long, unsigned long) __attribute__((weak));
extern "C" bool ml_static_mfree_prepare(unsigned long, unsigned long) { return false; }

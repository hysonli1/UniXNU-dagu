#include <IOKit/IOLib.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSSymbol.h>
#include <libkern/OSKextLib.h>

extern "C" const OSMetaClass *native_source_storage_parent(void)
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

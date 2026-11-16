#include <IOKit/IOLib.h>
#include <libkern/c++/OSMetaClass.h>

extern "C" const OSMetaClass *native_source_storage_parent(void)
{
    const OSSymbol *name = OSSymbol::withCString("IOBlockStorageDevice");
    const OSMetaClass *parent = name ? OSMetaClass::getMetaClassWithName(name) : nullptr;
    if (name) name->release();
    return parent;
}

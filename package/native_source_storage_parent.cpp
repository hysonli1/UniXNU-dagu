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
    // Return the real IOBlockStorageDevice metaclass from the prelinked kernel.
    // Address verified: __PRELINK_DATA 0xfffffff006af3328, delta -0x1000000 from
    // kernelcache 0xfffffff007af3328 (adrp+add from slot7 getMetaClass).
    // This avoids the static-init timing issue of OSKextLoadKextWithIdentifier.
    return reinterpret_cast<const OSMetaClass *>(0xfffffff006af3328ULL);
}

/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* package/UfsDisk/compat/UfsRamBlockStoreBridge.cpp
 *
 * [Layer E] The persistent-store interface NativeRamBlock.o expects from the storage driver.
 *
 * NativeRamBlock keeps its Data seed on the `unixnu` partition through seven `native_ufs_store_*`
 * entry points that the legacy NativeUfs.cpp used to export (mode/open/read/write/write_cached/
 * sync/gpt_check). Those references are `__attribute__((weak_import))`, but a kernel link is static:
 * an unresolved weak import is still an undefined symbol there, so
 * `-Wl,-force_load,libUfsDisk.a` fails to link the moment NativeRamBlock.o is a member and nothing
 * defines them (measured: 7 undefined symbols from NativeRamBlock::attachStore/directReadWrite).
 *
 * In the single-container board the RAM disk exists for exactly one reason - the UEFI payload's
 * `gpu-addon` / `_SysHook` archive, which NativeRamBlock hands to bsd/kern/kern_exec.c - and the
 * 32 GiB Data shadow disk that used the store is gone: /private/var is a real APFS volume of the
 * same 47 GiB container, written through UfsBlockEngine. So the honest answer to "is there a
 * persistent Data store?" is no:
 *
 *   native_ufs_store_mode() returns 0, which makes NativeRamBlock::attachStore() return before it
 *   even looks at the rest of the interface. That is the same path a board without `data-persist`
 *   took, so the RAM disk still starts, still publishes `/chosen/memory-map/GpuAddon` to the kernel,
 *   and simply never claims a byte of the partition.
 *
 * The other six are required only because their addresses are taken; they refuse if a future caller
 * ever invokes them anyway. No hardware is touched here.
 */
#include "types.h"

#include "UfsDiskAbi.h"

#include "DebugUtil/DebugUtil.h"

extern "C" {

/* 0 = no persistent store: NativeRamBlock runs from the seed alone (or, with no seed, serves only
 * the GPU addon). */
unsigned native_ufs_store_mode(VOID)
{
    return 0U;
}

/* Returns 1 and the first absolute 4096-byte LBA of the window, 0 on refusal (reason in *why). */
int native_ufs_store_open(UINT64 blocks, UINT64 *firstLba, const CHAR8 **why)
{
    (void)blocks;
    if (firstLba) {
        *firstLba = 0;
    }
    if (why) {
        *why = "single-apfs container has no RAM seed store";
    }
    LOG_DEBUG(TAG_UFS, UFS_CORE, "RamBlock store: refused (single-APFS container)\n");
    return 0;
}

int native_ufs_store_read(UINT64 block, UINT32 blocks, VOID *dst)
{
    (void)block;
    (void)blocks;
    (void)dst;
    return 0;
}

int native_ufs_store_write(UINT64 block, UINT32 blocks, const VOID *src)
{
    (void)block;
    (void)blocks;
    (void)src;
    return 0;
}

/* Write without forced unit access; present so a write-back store would be possible at all. */
int native_ufs_store_write_cached(UINT64 block, UINT32 blocks, const VOID *src)
{
    (void)block;
    (void)blocks;
    (void)src;
    return 0;
}

int native_ufs_store_sync(VOID)
{
    return 0;
}

/* Non-zero when the store's own GPT disagrees with the running layout: nothing to check without a
 * store. */
unsigned native_ufs_store_gpt_check(VOID)
{
    return 0U;
}

} /* extern "C" */

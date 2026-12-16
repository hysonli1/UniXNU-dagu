/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* package/UfsDisk/compat/UfsLogWindowBridge.cpp
 *
 * [Layer E] Tail diagnostic windows of the `unixnu` partition: the 32 MiB BootLog window and the
 * 256 MiB export region below it, exported under the same `native_ufs_log_*` /
 * `native_ufs_export_*` C names the board's log writer (package/Common/bootlog/BootLog.cpp) and
 * `_work/tools` pull-bootlog already speak, byte for byte.
 *
 * Geometry: the last 73,728 4 KiB blocks of `unixnu` (= kExportBlocks 65,536 + kLogReserveBlocks
 * 8,192), i.e.
 *
 *     unixnu:  [ disk0 47.0000 GiB ................ ][ 1.0000 GiB reserve ]
 *                                                    ^                 ^
 *                    export 256 MiB --------------'                  |
 *                                                    log 32 MiB -----'
 *
 * Both windows sit inside one immutable write-fence window registered here, so the physical
 * write gate of the HAL accepts exactly [`unixnuEnd - 73,728`, `unixnuEnd`) and nothing else.
 * The bridge is off unless `log=1` is on the kernel command line, and it refuses (with the same
 * reason strings the old driver produced) when the partition geometry has not been validated by
 * Layer C yet, when the reserve is smaller than the two windows, or when the fence window was
 * already taken.
 *
 * No global here needs a dynamic initializer.
 */
#include "types.h"

#include <libkern/libkern.h>
#include <pexpert/pexpert.h>

#include "UfsDiskAbi.h"
#include "UfsEngineContract.h"
#include "UfsRegs.h"
#include "DebugUtil/DebugUtil.h"

namespace dagu_ufsdisk {
namespace {

/* The diagnostic log is always the last kLogReserveBlocks of `unixnu`; the export region is the
 * kExportBlocks immediately below it. Both sizes come from the frozen ABI header. */
constexpr UINT64 kLogBlocks = UFSDISK_BOOTLOG_BLOCKS_4K;   /*   8,192 blocks =  32 MiB */
constexpr UINT64 kExportBlocks = UFSDISK_EXPORT_BLOCKS_4K; /*  65,536 blocks = 256 MiB */
constexpr UINT64 kWindowBlocks = kLogBlocks + kExportBlocks;

/* First absolute 4 KiB LBA of the log window (0 until it is open). */
UINT64 gLogFirstLba;
UINT64 gLogBlocks;
/* First absolute 4 KiB LBA of the export window (== gLogFirstLba - kExportBlocks). */
UINT64 gExportFirstLba;

/* `log=1` gates the whole bridge, exactly as the old driver's logMode() did. */
BOOL logEnabled(VOID)
{
    UINT32 value = 0;
    if (!PE_parse_boot_argn("log", &value, sizeof(value)) || value > 1U) return FALSE;
    return value != 0U;
}

/* 32 blocks (128 KiB) per command: the staged slot data area, which is what BootLog's 4 KiB
 * writes and the export writer both use. */
constexpr UINT32 kChunkBlocks = UFSDISK_SLOT_DATA_MAX_BYTES / 4096U;

INT32 writeRange(UINT64 first, UINT64 rel, UINT32 blocks, const VOID *src)
{
    while (blocks != 0U) {
        const UINT32 chunk = blocks > kChunkBlocks ? kChunkBlocks : blocks;
        const INT32 status = halWrite4k(0, first + rel, chunk, src, FALSE);
        if (status != kUfsStatusOk) return status;
        src = static_cast<const UINT8 *>(src) + static_cast<UINT64>(chunk) * 4096ULL;
        rel += chunk;
        blocks -= chunk;
    }
    return kUfsStatusOk;
}

INT32 readRange(UINT64 first, UINT64 rel, UINT32 blocks, VOID *dst)
{
    while (blocks != 0U) {
        const UINT32 chunk = blocks > kChunkBlocks ? kChunkBlocks : blocks;
        const INT32 status = halRead4k(0, first + rel, chunk, dst);
        if (status != kUfsStatusOk) return status;
        dst = static_cast<UINT8 *>(dst) + static_cast<UINT64>(chunk) * 4096ULL;
        rel += chunk;
        blocks -= chunk;
    }
    return kUfsStatusOk;
}

} /* namespace */
} /* namespace dagu_ufsdisk */

using namespace dagu_ufsdisk;

/* ============================================================================================
 * BootLog / export C ABI (see include/UfsDiskAbi.h section 2)
 * ============================================================================================ */

/* Returns 1 with the log window's first absolute 4 KiB LBA and its size in 4 KiB blocks; 0 on
 * refusal, with a static reason string in *why (may be null). */
extern "C" INT32 native_ufs_log_open(UINT64 *firstLba, UINT64 *blocks, const CHAR8 **why)
{
    const CHAR8 *reason = "";
    INT32 ok = 0;
    UnixnuDiskGeometry geom{};
    if (!dagu_ufsdisk::logEnabled()) {
        reason = "off";
    } else if (!dagu_ufsdisk::partitionGetGeometry(&geom) || !geom.valid) {
        reason = "no root layout";
    } else if (!dagu_ufsdisk::halIsReady()) {
        reason = "no transport";
    } else if (dagu_ufsdisk::gLogBlocks != 0U) {
        reason = "already open";
    } else if (geom.logReserveBlocks4k < dagu_ufsdisk::kWindowBlocks ||
               geom.unixnuBlocks4k < dagu_ufsdisk::kWindowBlocks) {
        reason = "reserve too small for the log";
    } else {
        const UINT64 end = geom.unixnuFirst4k + geom.unixnuBlocks4k;
        const UINT64 logFirst = end - dagu_ufsdisk::kLogBlocks;
        const UINT64 windowFirst = end - dagu_ufsdisk::kWindowBlocks;
        /* The two windows must be inside the reserve the design book pins at the end of
         * `unixnu`, never inside disk0. */
        if (geom.logReserveBlocks4k != 0U &&
            windowFirst < geom.logReserveFirst4k) {
            reason = "log window outside the reserve";
        } else if (!dagu_ufsdisk::halRegisterLogFence(windowFirst, dagu_ufsdisk::kWindowBlocks)) {
            reason = "window refused";
        } else {
            dagu_ufsdisk::gLogFirstLba = logFirst;
            dagu_ufsdisk::gLogBlocks = dagu_ufsdisk::kLogBlocks;
            dagu_ufsdisk::gExportFirstLba = windowFirst;
            if (firstLba) *firstLba = logFirst;
            if (blocks) *blocks = dagu_ufsdisk::kLogBlocks;
            ok = 1;
            LOG_INFO(TAG_UFS, UFS_CORE,
                     "bootlog window [%llx, +%llu) export [%llx, +%llu) 4k blocks\n",
                     static_cast<unsigned long long>(logFirst),
                     static_cast<unsigned long long>(dagu_ufsdisk::kLogBlocks),
                     static_cast<unsigned long long>(windowFirst),
                     static_cast<unsigned long long>(dagu_ufsdisk::kExportBlocks));
        }
    }
    if (why) *why = reason;
    return ok;
}

/* Write `blocks` 4 KiB blocks at block offset `rel` inside the log window. */
extern "C" INT32 native_ufs_log_write(UINT64 rel, UINT32 blocks, const VOID *src)
{
    if (dagu_ufsdisk::gLogBlocks == 0U || src == nullptr || blocks == 0U ||
        rel >= dagu_ufsdisk::gLogBlocks || blocks > dagu_ufsdisk::gLogBlocks - rel) {
        return 0;
    }
    return dagu_ufsdisk::writeRange(dagu_ufsdisk::gLogFirstLba, rel, blocks, src) == kUfsStatusOk
               ? 1
               : 0;
}

/* Read back inside the log window (same coordinate system as the write): the writer needs the
 * previous boot's header to tell a crash from a clean shutdown. */
extern "C" INT32 native_ufs_log_read(UINT64 rel, UINT32 blocks, VOID *dst)
{
    if (dagu_ufsdisk::gLogBlocks == 0U || dst == nullptr || blocks == 0U ||
        rel >= dagu_ufsdisk::gLogBlocks || blocks > dagu_ufsdisk::gLogBlocks - rel) {
        return 0;
    }
    return dagu_ufsdisk::readRange(dagu_ufsdisk::gLogFirstLba, rel, blocks, dst) == kUfsStatusOk
               ? 1
               : 0;
}

extern "C" INT32 native_ufs_log_sync(VOID)
{
    if (dagu_ufsdisk::gLogBlocks == 0U) return 0;
    return dagu_ufsdisk::halSyncCache() == kUfsStatusOk ? 1 : 0;
}

/* From a panic, before the writes that keep its message: later commands no longer wait on the
 * slot pool lock (the last slot is reserved for this path). 1 = the log is open. */
extern "C" INT32 native_ufs_log_panic(VOID)
{
    dagu_ufsdisk::halEnterPanicMode();
    return dagu_ufsdisk::gLogBlocks != 0U ? 1 : 0;
}

/* The export region below the log: its size in 4 KiB blocks once the log is open, else 0. */
extern "C" UINT64 native_ufs_export_blocks(VOID)
{
    return dagu_ufsdisk::gLogBlocks != 0U ? dagu_ufsdisk::kExportBlocks : 0U;
}

extern "C" INT32 native_ufs_export_write(UINT64 rel, UINT32 blocks, const VOID *src)
{
    if (dagu_ufsdisk::gLogBlocks == 0U || src == nullptr || blocks == 0U ||
        rel >= dagu_ufsdisk::kExportBlocks || blocks > dagu_ufsdisk::kExportBlocks - rel) {
        return 0;
    }
    return dagu_ufsdisk::writeRange(dagu_ufsdisk::gExportFirstLba, rel, blocks, src) == kUfsStatusOk
               ? 1
               : 0;
}

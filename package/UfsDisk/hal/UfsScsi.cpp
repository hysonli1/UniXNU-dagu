/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* package/UfsDisk/hal/UfsScsi.cpp
 *
 * [Layer B] SCSI block layer + physical write fence, and the definition of every
 * `dagu_ufsdisk::hal*` entry point declared in include/UfsDiskAbi.h.
 *
 * Two defects of the old package/NativeUfs write path are fixed here, both called out in the
 * single-APFS design (section 4, Layer B):
 *
 *  1. **Large-write segmentation.** The old `hostWrite4k` refused more than 1 MiB and, below
 *     that, split straight into 32-block (128 KiB) staged copies, so a page-aligned 4 MiB write
 *     never reached the zero-copy PRDT path. The step is now
 *     `step = (blocks4k > 256) ? 256 : 32`, i.e. the same rule `hostRead4k` already used: a
 *     > 1 MiB aligned write still becomes one zero-copy PRDT command per 1 MiB.
 *
 *  2. **Cache flush semantics.** `halSyncCache()` used to require the old data-store window to
 *     be open (`gStoreOpen`), so in the new single-APFS stack - where disk0 is a whole-disk
 *     window - it would have refused every APFS checkpoint barrier. It now keys off
 *     `gWriteFence.hasAnyOpenWindow()` and reports success when nothing was ever writable.
 *
 * Every global here is trivially zero- / constant-initialised: the fence is a `constexpr`
 * constructor, so this TU contributes no `__mod_init_func` slot.
 */
#include "types.h"

#include <libkern/libkern.h> /* memcpy / snprintf in the kernel C library */

#include "UfsWriteFence.h"
#include "UfsScsi.h"
#include "UfsController.h"
#include "DebugUtil/DebugUtil.h"

namespace dagu_ufsdisk {
namespace {

/* The single write fence of the driver. `WriteFence`'s constructor is `constexpr`, so this is
 * constant-initialised (.bss) and needs no initializer slot. */
WriteFence gWriteFence;

/* Block-layer counters, for `halFormatStats` / the boot log. */
UINT64 gReadOps;
UINT64 gWriteOps;
UINT64 gReadBytes;
UINT64 gWriteBytes;
UINT64 gSyncOps;
UINT64 gIoErrors;
UINT64 gBadArgument;
UINT64 gFenceRejects;
UINT64 gRmwShadow; /* reads that had to go through the staged area (no zero-copy) */

UINT64 countOf(const UINT64 &value)
{
    return __atomic_load_n(&value, __ATOMIC_RELAXED);
}

VOID bump(UINT64 &value)
{
    __atomic_fetch_add(&value, 1, __ATOMIC_RELAXED);
}

VOID bumpBy(UINT64 &value, UINT64 amount)
{
    __atomic_fetch_add(&value, amount, __ATOMIC_RELAXED);
}

INT32 readChunk(UINT8 lun, UINT64 lba4k, UINT32 blocks4k, VOID *dst);

/* WRITE(10) of one command's worth of blocks. `prd`/`prds` describe the zero-copy buffer when
 * the caller's pages qualify, otherwise the slot's staged data area is filled with memcpy. */
INT32 writeCommand(UINT8 lun, UINT64 lba4k, UINT32 blocks4k, const VOID *src, BOOL fua)
{
    UINT8 cdb[10] = {kScsiWrite10,
                     static_cast<UINT8>(fua ? kScsiWrite10Fua : 0U),
                     static_cast<UINT8>(lba4k >> 24),
                     static_cast<UINT8>(lba4k >> 16),
                     static_cast<UINT8>(lba4k >> 8),
                     static_cast<UINT8>(lba4k),
                     0,
                     static_cast<UINT8>(blocks4k >> 8),
                     static_cast<UINT8>(blocks4k),
                     0};
    PrdEntry prd[kUfsMaxPrds];
    const unsigned prds =
        blocks4k <= kUfsMaxXferBlocks
            ? hal::buildPrds(src, static_cast<UINT64>(blocks4k) * 4096ULL, prd)
            : 0U;
    hal::noteCommandPath(prds != 0U);
    if (prds == 0U) bump(gRmwShadow);
    UINT32 scsi = 0xFFFFU;
    INT32 status;
    for (UINT32 attempt = 0;; ++attempt) {
        if (prds != 0U) {
            status = hal::scsiCommandAnySlot(lun, cdb, 10, kUfsDirToDevice, blocks4k * 4096U,
                                             kUfsTimeoutReadWrite, &scsi, prd, prds, src);
        } else {
            /* Staged: copy the caller's payload into the slot's DMA data area before issuing
             * WRITE(10). Callers with non-page-aligned buffers (e.g. BootLog header/state static
             * 4 KiB blocks) take this path; omitting the memcpy previously wrote all-zero blocks. */
            hal::CommandSlot slot{};
            if (!hal::slotTake(&slot)) return kUfsStatusNotReady;
            memcpy(slot.data, src, blocks4k * 4096U);
            status = hal::scsiCommand(slot, lun, cdb, 10, kUfsDirToDevice, blocks4k * 4096U,
                                      kUfsTimeoutReadWrite, &scsi);
            hal::slotGive(slot);
        }
        if (!hal::scsiRetryable(status, scsi, attempt)) break;
    }
    return status;
}

/* READ(10) of `blocks4k` 4 KiB blocks into `dst`: one zero-copy command of up to 1 MiB when the
 * destination qualifies, else staged commands of up to 128 KiB, else recursion over 1 MiB
 * pieces (each retried for zero copy) so an aligned multi-MiB read still uses the PRDT. */
INT32 readChunk(UINT8 lun, UINT64 lba4k, UINT32 blocks4k, VOID *dst)
{
    if (!hal::controllerReady()) return kUfsStatusNotReady;
    if (!dst || blocks4k == 0U) return kUfsStatusBadArgument;
    if (lba4k > 0xFFFFFFFFULL - (static_cast<UINT64>(blocks4k) - 1ULL)) {
        bump(gBadArgument);
        return kUfsStatusBadArgument;
    }
    PrdEntry prd[kUfsMaxPrds];
    const unsigned prds =
        blocks4k <= kUfsMaxXferBlocks
            ? hal::buildPrds(dst, static_cast<UINT64>(blocks4k) * 4096ULL, prd)
            : 0U;
    if (prds == 0U && blocks4k > kUfsMaxStagedBlocks) {
        const UINT32 step = blocks4k > kUfsMaxXferBlocks ? kUfsMaxXferBlocks : kUfsMaxStagedBlocks;
        for (UINT32 done = 0; done < blocks4k; done += step) {
            const UINT32 chunk = blocks4k - done > step ? step : blocks4k - done;
            const INT32 status =
                readChunk(lun, lba4k + done, chunk, static_cast<UINT8 *>(dst) + done * 4096ULL);
            if (status != kUfsStatusOk) return status;
        }
        return kUfsStatusOk;
    }
    UINT8 cdb[10] = {kScsiRead10,
                     0,
                     static_cast<UINT8>(lba4k >> 24),
                     static_cast<UINT8>(lba4k >> 16),
                     static_cast<UINT8>(lba4k >> 8),
                     static_cast<UINT8>(lba4k),
                     0,
                     static_cast<UINT8>(blocks4k >> 8),
                     static_cast<UINT8>(blocks4k),
                     0};
    hal::noteCommandPath(prds != 0U);
    if (prds == 0U) bump(gRmwShadow);
    UINT32 scsi = 0xFFFFU;
    INT32 status;
    for (UINT32 attempt = 0;; ++attempt) {
        if (prds != 0U) {
            status = hal::scsiCommandAnySlot(lun, cdb, 10, kUfsDirFromDevice, blocks4k * 4096U,
                                             kUfsTimeoutReadWrite, &scsi, prd, prds, dst);
        } else {
            /* Staged: the device writes the slot's data area, then it is copied out. */
            hal::CommandSlot slot{};
            if (!hal::slotTake(&slot)) return kUfsStatusNotReady;
            status = hal::scsiCommand(slot, lun, cdb, 10, kUfsDirFromDevice, blocks4k * 4096U,
                                      kUfsTimeoutReadWrite, &scsi);
            if (status == kUfsStatusOk) memcpy(dst, slot.data, blocks4k * 4096U);
            hal::slotGive(slot);
        }
        if (!hal::scsiRetryable(status, scsi, attempt)) break;
    }
    return status;
}

} /* namespace */

/* ============================================================================================
 * Write fence registration
 * ============================================================================================ */

namespace hal {

BOOL registerLogFence(UINT64 firstLba4k, UINT64 blocks4k)
{
    const BOOL opened = gWriteFence.openLog(firstLba4k, blocks4k);
    if (opened) {
        LOG_INFO(TAG_UFS, UFS_IO, "log/export write window [%llx, +%llu) 4k blocks\n",
                 static_cast<unsigned long long>(firstLba4k),
                 static_cast<unsigned long long>(blocks4k));
    } else {
        LOG_ERROR(TAG_UFS, UFS_IO, "log write window [%llx, +%llu) refused\n",
                  static_cast<unsigned long long>(firstLba4k),
                  static_cast<unsigned long long>(blocks4k));
    }
    return opened;
}

BOOL registerDiskFence(UINT64 firstLba4k, UINT64 blocks4k)
{
    const BOOL opened = gWriteFence.openDisk(firstLba4k, blocks4k);
    if (opened) {
        LOG_INFO(TAG_UFS, UFS_IO, "disk0 write window [%llx, +%llu) 4k blocks\n",
                 static_cast<unsigned long long>(firstLba4k),
                 static_cast<unsigned long long>(blocks4k));
    } else {
        LOG_ERROR(TAG_UFS, UFS_IO, "disk0 write window [%llx, +%llu) refused\n",
                  static_cast<unsigned long long>(firstLba4k),
                  static_cast<unsigned long long>(blocks4k));
    }
    return opened;
}

BOOL writeAllowed(UINT8 lun, UINT64 lba4k, UINT32 blocks4k)
{
    return gWriteFence.allows(lun, lba4k, blocks4k);
}

/* ============================================================================================
 * Block I/O
 * ============================================================================================ */

INT32 read4k(UINT8 lun, UINT64 lba4k, UINT32 blocks4k, VOID *dstKernelVa)
{
    if (blocks4k == 0U || dstKernelVa == nullptr) {
        bump(gBadArgument);
        return kUfsStatusBadArgument;
    }
    const INT32 status = readChunk(lun, lba4k, blocks4k, dstKernelVa);
    if (status == kUfsStatusOk) {
        bump(gReadOps);
        bumpBy(gReadBytes, static_cast<UINT64>(blocks4k) * 4096ULL);
    } else {
        bump(gIoErrors);
    }
    return status;
}

/* The fence is checked before anything else, including a readiness test: a write outside the
 * two registered windows is a programming error and is reported as one. */
INT32 write4k(UINT8 lun, UINT64 lba4k, UINT32 blocks4k, const VOID *srcKernelVa, BOOL fua)
{
    if (!gWriteFence.allows(lun, lba4k, blocks4k)) {
        bump(gFenceRejects);
        LOG_ERROR(TAG_UFS, UFS_IO, "write outside the fence: lun=%u lba=%llx blocks=%u\n", lun,
                  static_cast<unsigned long long>(lba4k), blocks4k);
        return kUfsStatusBadArgument;
    }
    if (!hal::controllerReady()) return kUfsStatusNotReady;
    if (srcKernelVa == nullptr ||
        lba4k > 0xFFFFFFFFULL - (static_cast<UINT64>(blocks4k) - 1ULL)) {
        bump(gBadArgument);
        return kUfsStatusBadArgument;
    }
    PrdEntry prd[kUfsMaxPrds];
    const unsigned prds =
        blocks4k <= kUfsMaxXferBlocks
            ? hal::buildPrds(srcKernelVa, static_cast<UINT64>(blocks4k) * 4096ULL, prd)
            : 0U;
    if (prds == 0U && blocks4k > kUfsMaxStagedBlocks) {
        /* Fix for the old `hostWrite4k` degradation: keep the 1 MiB step for anything larger
         * than one zero-copy command, so every 1 MiB of an aligned multi-MiB write gets its own
         * PRDT command (and the recursive call retries zero copy for each piece) instead of
         * falling to 128 KiB memcpy staging. */
        const UINT32 step = blocks4k > kUfsMaxXferBlocks ? kUfsMaxXferBlocks : kUfsMaxStagedBlocks;
        for (UINT32 done = 0; done < blocks4k; done += step) {
            const UINT32 chunk = blocks4k - done > step ? step : blocks4k - done;
            const INT32 status = write4k(
                lun, lba4k + done, chunk, static_cast<const UINT8 *>(srcKernelVa) + done * 4096ULL,
                fua);
            if (status != kUfsStatusOk) return status;
        }
        return kUfsStatusOk;
    }
    const INT32 status = writeCommand(0, lba4k, blocks4k, srcKernelVa, fua);
    if (status == kUfsStatusOk) {
        bump(gWriteOps);
        bumpBy(gWriteBytes, static_cast<UINT64>(blocks4k) * 4096ULL);
    } else {
        bump(gIoErrors);
    }
    return status;
}

/* Every write that completed before this call is on the medium when it returns. With no write
 * window open the driver cannot have written anything, so the flush succeeds trivially (the
 * old code refused, which would have broken every APFS checkpoint barrier in the new stack). */
INT32 syncCache(VOID)
{
    if (!hal::controllerReady()) return kUfsStatusNotReady;
    if (!gWriteFence.hasAnyOpenWindow()) return kUfsStatusOk;
    UINT8 cdb[10] = {kScsiSynchronizeCache10, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    UINT32 scsi = 0xFFFFU;
    INT32 status;
    for (UINT32 attempt = 0;; ++attempt) {
        status = hal::scsiCommandAnySlot(0, cdb, 10, kUfsDirNone, 0, kUfsTimeoutSyncCache, &scsi);
        if (!hal::scsiRetryable(status, scsi, attempt)) break;
    }
    if (status == kUfsStatusOk) {
        bump(gSyncOps);
    } else {
        bump(gIoErrors);
        LOG_ERROR(TAG_UFS, UFS_IO, "SYNCHRONIZE CACHE failed status=%d scsi=%04x\n", status, scsi);
    }
    return status;
}

VOID getBlockStats(BlockEngineStats *outStats)
{
    if (!outStats) return;
    outStats->readOps = countOf(gReadOps);
    outStats->writeOps = countOf(gWriteOps);
    outStats->aligned4kReadOps = countOf(gReadOps) - countOf(gRmwShadow);
    outStats->aligned4kWriteOps = countOf(gWriteOps);
    outStats->rmwReadOps = countOf(gRmwShadow);
    outStats->rmwWriteOps = 0;
    outStats->syncOps = countOf(gSyncOps);
    outStats->ioErrors = countOf(gIoErrors);
    outStats->readBytes = countOf(gReadBytes);
    outStats->writeBytes = countOf(gWriteBytes);
}

VOID formatBlockText(CHAR8 *out, UINTN size)
{
    if (!out || size == 0U) return;
    const WriteWindowRange disk = gWriteFence.diskWindow();
    const WriteWindowRange log = gWriteFence.logWindow();
    snprintf(out, size,
             "rd=%llu/%lluMB wr=%llu/%lluMB sync=%llu eio=%llu badarg=%llu fence=%llu staged=%llu "
             "disk=%u/%llx+%llu log=%u/%llx+%llu",
             static_cast<unsigned long long>(countOf(gReadOps)),
             static_cast<unsigned long long>(countOf(gReadBytes) >> 20),
             static_cast<unsigned long long>(countOf(gWriteOps)),
             static_cast<unsigned long long>(countOf(gWriteBytes) >> 20),
             static_cast<unsigned long long>(countOf(gSyncOps)),
             static_cast<unsigned long long>(countOf(gIoErrors)),
             static_cast<unsigned long long>(countOf(gBadArgument)),
             static_cast<unsigned long long>(countOf(gFenceRejects)),
             static_cast<unsigned long long>(countOf(gRmwShadow)), disk.open ? 1U : 0U,
             static_cast<unsigned long long>(disk.first4k),
             static_cast<unsigned long long>(disk.blocks4k), log.open ? 1U : 0U,
             static_cast<unsigned long long>(log.first4k),
             static_cast<unsigned long long>(log.blocks4k));
}

} /* namespace hal */

/* ============================================================================================
 * Frozen ABI entry points (include/UfsDiskAbi.h, namespace dagu_ufsdisk)
 * ============================================================================================ */

BOOL halBringUp(const CHAR8 **why)
{
    return hal::controllerBringUp(why);
}

BOOL halIsReady(VOID)
{
    return hal::controllerReady();
}

VOID halEnterPanicMode(VOID)
{
    hal::controllerEnterPanicMode();
}

BOOL halIsPanicMode(VOID)
{
    return hal::controllerPanicMode();
}

BOOL halRegisterLogFence(UINT64 firstLba4k, UINT64 blocks4k)
{
    return hal::registerLogFence(firstLba4k, blocks4k);
}

BOOL halRegisterDiskFence(UINT64 firstLba4k, UINT64 blocks4k)
{
    return hal::registerDiskFence(firstLba4k, blocks4k);
}

BOOL halWriteAllowed(UINT8 lun, UINT64 lba4k, UINT32 blocks4k)
{
    return hal::writeAllowed(lun, lba4k, blocks4k);
}

INT32 halRead4k(UINT8 lun, UINT64 lba4k, UINT32 blocks4k, VOID *dstKernelVa)
{
    return hal::read4k(lun, lba4k, blocks4k, dstKernelVa);
}

INT32 halWrite4k(UINT8 lun, UINT64 lba4k, UINT32 blocks4k, const VOID *srcKernelVa, BOOL fua)
{
    return hal::write4k(lun, lba4k, blocks4k, srcKernelVa, fua);
}

INT32 halSyncCache(VOID)
{
    return hal::syncCache();
}

UINT64 halDmaAddress(const VOID *kernelVa)
{
    return hal::dmaAddress(kernelVa);
}

INT32 halDmeGet(UINT32 attribute, UINT32 selector, UINT32 *value)
{
    return hal::dmeGet(attribute, selector, value);
}

VOID halSlotStats(UINT32 *slots, UINT32 *peak, UINT64 *waits)
{
    hal::slotPoolStats(slots, peak, waits);
}

VOID halFormatStats(CHAR8 *out, UINTN size)
{
    if (!out || size == 0U) return;
    CHAR8 transport[512];
    CHAR8 block[384];
    hal::formatTransportText(transport, sizeof(transport));
    hal::formatBlockText(block, sizeof(block));
    snprintf(out, size, "UFS %s | %s", block, transport);
}

} /* namespace dagu_ufsdisk */

/* ============================================================================================
 * Legacy C symbol names still referenced by the board's diagnostics
 * ============================================================================================ */

/* Legacy convention, kept byte for byte: 1 with *value filled, 0 on refusal. `*value` is
 * 0xffff0000 | result code when the UIC command itself reported an error, 0xffffffff otherwise. */
extern "C" INT32 native_ufs_dme_get(UINT32 attribute, UINT32 selector, UINT32 *value)
{
    return dagu_ufsdisk::halDmeGet(attribute, selector, value) == dagu_ufsdisk::kUfsStatusOk ? 1 : 0;
}

extern "C" VOID native_ufs_slot_stats(UINT32 *slots, UINT32 *peak, UINT64 *waits)
{
    dagu_ufsdisk::halSlotStats(slots, peak, waits);
}

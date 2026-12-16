/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* package/UfsDisk/hal/UfsScsi.h
 *
 * [Layer B] SCSI block layer on top of the UFSHCI transport: READ(10) / WRITE(10) with FUA,
 * SYNCHRONIZE CACHE(10), BUSY / TASK SET FULL retry, and the physical write fence
 * (include/UfsWriteFence.h) that gates **every** write.
 *
 * The public entry points of this layer are the `dagu_ufsdisk::hal*` functions declared in
 * include/UfsDiskAbi.h - this header only adds the pieces UfsController.cpp and the unit
 * tests need to see, and keeps zero IOKit types.
 *
 * Write policy (the only place this driver writes):
 *   - LUN 0 only. LUN 1..N (xbl, boot, modem, fsg, ...) are strictly read-only.
 *   - Every write must lie completely inside one of the two registered immutable windows:
 *       * the front 47.00 GiB of `unixnu`  (disk0, opened by the bootstrap), or
 *       * the tail 73,728 blocks = 256 MiB export + 32 MiB log (opened by the compat bridge).
 *     `halWrite4k` checks the fence as its very first statement, so a planner bug can never
 *     reach the hardware; an out-of-window request is refused with kUfsStatusBadArgument.
 */
#ifndef DAGU_UFSDISK_HAL_SCSI_H
#define DAGU_UFSDISK_HAL_SCSI_H

#include "types.h"
#include "UfsDiskAbi.h"
#include "UfsEngineContract.h"
#include "UfsRegs.h"

namespace dagu_ufsdisk {
namespace hal {

/* Register the two write windows. Each may be opened once per boot and they must not overlap;
 * both are additionally checked to stay inside the 32-bit LBA range of WRITE(10). */
BOOL registerLogFence(UINT64 firstLba4k, UINT64 blocks4k);
BOOL registerDiskFence(UINT64 firstLba4k, UINT64 blocks4k);
BOOL writeAllowed(UINT8 lun, UINT64 lba4k, UINT32 blocks4k);

/* 4 KiB block I/O on LUN `lun`. `dst`/`src` must be 4 KiB aligned to get the zero-copy path
 * (any block count); otherwise the transfer goes through the slot's staged data area in
 * 32-block (128 KiB) pieces. Writes additionally require the fence and `fua` sets FUA in the
 * WRITE(10) CDB. */
INT32 read4k(UINT8 lun, UINT64 lba4k, UINT32 blocks4k, VOID *dstKernelVa);
INT32 write4k(UINT8 lun, UINT64 lba4k, UINT32 blocks4k, const VOID *srcKernelVa, BOOL fua);

/* SYNCHRONIZE CACHE(10) over the whole LUN. Succeeds without a command when no write window is
 * open: there is then nothing this driver could have written and left in the device cache. */
INT32 syncCache(VOID);

/* Block-layer + fence telemetry, appended after the transport's own line. */
VOID formatBlockText(CHAR8 *out, UINTN size);
VOID getBlockStats(BlockEngineStats *outStats);

} /* namespace hal */
} /* namespace dagu_ufsdisk */

#endif /* DAGU_UFSDISK_HAL_SCSI_H */

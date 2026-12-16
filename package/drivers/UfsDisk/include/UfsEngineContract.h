/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* package/UfsDisk/include/UfsEngineContract.h
 *
 * Clean, zero-IOKit, zero-RTTI contract between Layer C (`engine/`) and Layer D (`iokit/`).
 *
 * Allows the exact production `UfsBlockEngine` code (3-phase decomposition, 64-slot ascending
 * bitmask stripe lock, and 16 x 128 KiB page-aligned DMA buffer pool) to run unchanged in both:
 *   - XNU kernel (`IOLock` + `IOBufferMemoryDescriptor` + `halRead4k/halWrite4k/halSyncCache`), and
 *   - macOS host unit tests (`pthread_mutex_t` + `posix_memalign(4096)` + simulated RAM backend).
 */
#ifndef DAGU_UFSDISK_ENGINE_CONTRACT_H
#define DAGU_UFSDISK_ENGINE_CONTRACT_H

#include "UfsDiskAbi.h"

namespace dagu_ufsdisk {

/* Status codes returned by engine & HAL (0 == success, matching kIOReturnSuccess == 0) */
inline constexpr INT32 kUfsStatusOk          = 0;
inline constexpr INT32 kUfsStatusError       = -1;
inline constexpr INT32 kUfsStatusBadArgument = -2;
inline constexpr INT32 kUfsStatusNotReady    = -3;
inline constexpr INT32 kUfsStatusIoError     = -5;

/* Caller buffer copy callbacks (bridges XNU IOMemoryDescriptor::readBytes/writeBytes or host RAM) */
struct UfsUserBufferOps {
    VOID   *ctx;
    /* Copy `byteLen` bytes FROM caller's buffer at `bufByteOffset` INTO `dstKernelVa` (for WRITE) */
    UINT64 (*copyFromUser)(VOID *ctx, UINT64 bufByteOffset, VOID *dstKernelVa, UINT64 byteLen);
    /* Copy `byteLen` bytes FROM `srcKernelVa` INTO caller's buffer at `bufByteOffset` (for READ) */
    UINT64 (*copyToUser)(VOID *ctx, UINT64 bufByteOffset, const VOID *srcKernelVa, UINT64 byteLen);
};

/* Physical 4 KiB block backend callbacks (defaults to halRead4k / halWrite4k / halSyncCache on LUN 0) */
struct UfsPhysBackendOps {
    VOID  *ctx;
    INT32 (*read4k)(VOID *ctx, UINT64 absLba4k, UINT32 blocks4k, VOID *dstPageAlignedVa);
    INT32 (*write4k)(VOID *ctx, UINT64 absLba4k, UINT32 blocks4k, const VOID *srcPageAlignedVa, BOOL fua);
    INT32 (*syncCache)(VOID *ctx);
};

/* Kernel singleton engine lifecycle & I/O entry points (implemented in engine/UfsBlockEngine.cpp) */
BOOL  engineInit(UINT64 disk0FirstLba4k, UINT64 disk0Blocks4k,
                 const UfsPhysBackendOps *customBackend = nullptr);
VOID  engineShutdown(VOID);
BOOL  engineIsInitialized(VOID);

INT32 engineReadSectors512(UINT64 sector512, UINT64 count512,
                           const UfsUserBufferOps &bufOps, UINT64 *bytesDoneOut);
INT32 engineWriteSectors512(UINT64 sector512, UINT64 count512, BOOL fua,
                            const UfsUserBufferOps &bufOps, UINT64 *bytesDoneOut);
INT32 engineSyncCache(VOID);
VOID  engineGetStats(BlockEngineStats *outStats);

} /* namespace dagu_ufsdisk */

#endif /* DAGU_UFSDISK_ENGINE_CONTRACT_H */

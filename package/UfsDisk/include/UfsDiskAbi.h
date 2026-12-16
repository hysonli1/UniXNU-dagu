/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* package/UfsDisk/include/UfsDiskAbi.h
 *
 * Single source of truth for:
 *   1. Physical/logical geometry constants of the 48.00 GiB `unixnu` partition (47.00 GiB RW disk0
 *      + 1.00 GiB tail diagnostic reserve, with LBA-40 4 KiB-aligned inner Apple_APFS partition);
 *   2. Every `extern "C"` symbol exported by libUfsDisk.a to XNU, Audio, Display, BootLog, and
 *      UsbDagu;
 *   3. Internal layer boundaries (hal <-> engine <-> iokit <-> compat), free of IOKit headers so
 *      every pure layer and host test compiles cleanly on macOS.
 */
#ifndef DAGU_UFSDISK_ABI_H
#define DAGU_UFSDISK_ABI_H

#include "types.h"

#ifndef TRUE
#define TRUE ((BOOL)1)
#endif
#ifndef FALSE
#define FALSE ((BOOL)0)
#endif

#ifdef __cplusplus
class OSMetaClass;
class IOService;
#endif

/* ============================================================================================
 * 1. Canonical Geometry Constants
 * ============================================================================================ */
#define UFSDISK_PHYS_BLOCK_BYTES          4096ULL
#define UFSDISK_LOGICAL_SECTOR_BYTES      512ULL
#define UFSDISK_SECTORS_PER_PHYS_BLOCK    8ULL

/* Outer LUN 0 `unixnu` partition: 0x113AF00 .. 0x1D3AEFF = 12,582,912 x 4 KiB = 48.0000 GiB */
#define UFSDISK_UNIXNU_TOTAL_BLOCKS_4K    12582912ULL
#define UFSDISK_DISK0_BLOCKS_4K           12320768ULL  /* 47.0000 GiB = 50,465,865,728 B */
#define UFSDISK_LOGRESERVE_BLOCKS_4K      262144ULL    /*  1.0000 GiB =  1,073,741,824 B */

/* Tail diagnostic sub-windows inside the 1.00 GiB reserve (compatible with BootLog / pull-bootlog) */
#define UFSDISK_BOOTLOG_BLOCKS_4K         8192ULL      /*  32 MiB at very end of unixnu */
#define UFSDISK_EXPORT_BLOCKS_4K          65536ULL     /* 256 MiB immediately below bootlog */

/* Inner 512 B GPT geometry on disk0 (98,566,144 x 512 B sectors) */
#define UFSDISK_DISK0_SECTORS_512         (UFSDISK_DISK0_BLOCKS_4K * UFSDISK_SECTORS_PER_PHYS_BLOCK)
#define UFSDISK_INNER_APFS_FIRST_LBA_512  40ULL        /* 40 * 512 = 20,480 B = 5 * 4096 B (4K aligned) */
#define UFSDISK_INNER_APFS_SECTORS_512    98566064ULL  /* 12,320,758 * 8 sectors (exact 4K multiple) */

/* Concurrency & DMA pool sizing */
#define UFSDISK_STRIPE_COUNT              64U
#define UFSDISK_DMA_POOL_BUFS             16U
#define UFSDISK_DMA_BUF_BYTES             (128U * 1024U) /* 32 x 4 KiB per buffer */
#define UFSDISK_MAX_XFER_BYTES            (1024U * 1024U)
#define UFSDISK_SLOT_DATA_MAX_BYTES       (128U * 1024U)
#define UFSDISK_MAX_PRDS                  64U

#ifdef __cplusplus
static_assert(UFSDISK_DISK0_BLOCKS_4K + UFSDISK_LOGRESERVE_BLOCKS_4K == UFSDISK_UNIXNU_TOTAL_BLOCKS_4K,
              "47 GiB disk0 + 1 GiB reserve must equal 48 GiB unixnu partition");
static_assert((UFSDISK_INNER_APFS_FIRST_LBA_512 * UFSDISK_LOGICAL_SECTOR_BYTES) % UFSDISK_PHYS_BLOCK_BYTES == 0,
              "Inner APFS partition start must be 4 KiB aligned");
static_assert((UFSDISK_INNER_APFS_SECTORS_512 % UFSDISK_SECTORS_PER_PHYS_BLOCK) == 0,
              "Inner APFS partition length must be an exact multiple of 4 KiB");
#endif

/* ============================================================================================
 * 2. External C ABI Contract (must match all kernel/module consumers byte-for-byte)
 * ============================================================================================ */
#ifdef __cplusplus
extern "C" {
#endif

/* XNU early storage bootstrap & IOBlockStorageDevice metaclass parent */
VOID native_source_storage_start(VOID);
#ifdef __cplusplus
const OSMetaClass *native_source_storage_parent(VOID);
IOService *native_ufs_source_create(VOID);
#endif

/* Multi-LUN read-only partition lookup & read (used by package/Audio ADSP loader) */
INT32 native_ufs_part_find(const CHAR8 *name, UINT32 *lun, UINT64 *first, UINT64 *blocks);
INT32 native_ufs_part_read(UINT32 lun, UINT64 lba, UINT32 blocks, VOID *dst);

/* Tail BootLog & export window (used by package/Common/bootlog/BootLog.cpp & panic flush) */
INT32  native_ufs_log_open(UINT64 *firstLba, UINT64 *blocks, const CHAR8 **why);
INT32  native_ufs_log_write(UINT64 rel, UINT32 blocks, const VOID *src);
INT32  native_ufs_log_read(UINT64 rel, UINT32 blocks, VOID *dst);
INT32  native_ufs_log_sync(VOID);
INT32  native_ufs_log_panic(VOID);
UINT64 native_ufs_export_blocks(VOID);
INT32  native_ufs_export_write(UINT64 rel, UINT32 blocks, const VOID *src);

/* Display DPU Stage-1 SMMU scanout bridge (used by patches/dagu-display-scanout-kona.patch & UsbDagu) */
extern volatile UINT32 native_ufs_dpu_smmu[24];
extern volatile UINT32 native_ufs_dpu_state;
extern volatile UINT32 native_ufs_dpu_check[8];
UINT32 native_ufs_dpu_live(unsigned reg);
UINT32 native_ufs_dpu_map(unsigned slot, const UINT64 *pages, unsigned count);

/* Single-APFS XNU root auth &同容器 Data volume lookup (used by dagu-single-apfs-mount.patch) */
INT32 native_ufs_single_disk_root_authorized(INT32 root_dev);
INT32 native_ufs_volume_device(const CHAR8 *uuid_cstr, CHAR8 *bsd_path_out, UINTN path_cap,
                               INT32 *dev_out, UINT64 *bytes_out);
#ifdef __cplusplus
INT32 native_ufs_block_authenticates(IOService *provider, const CHAR8 *uuid, UINT8 *digest);
#endif

/* Diagnostics & telemetry */
VOID  native_ufs_stats_text(CHAR8 *out, UINTN size);
VOID  native_ufs_progress_text(CHAR8 *out, UINTN size);
INT32 native_ufs_dme_get(UINT32 attribute, UINT32 selector, UINT32 *value);
VOID  native_ufs_slot_stats(UINT32 *slots, UINT32 *peak, UINT64 *waits);

#ifdef __cplusplus
} /* extern "C" */
#endif

/* ============================================================================================
 * 3. Internal Layer Interfaces (C++ only, zero IOKit headers)
 * ============================================================================================ */
#ifdef __cplusplus
namespace dagu_ufsdisk {

struct PrdEntry {
    UINT64 addr;
    UINT32 bytes;
};

struct UnixnuDiskGeometry {
    BOOL   valid;
    UINT64 unixnuFirst4k;      /* Expected 0x113AF00 on dagu, discovered dynamically from LUN 0 GPT */
    UINT64 unixnuBlocks4k;     /* Expected >= UFSDISK_UNIXNU_TOTAL_BLOCKS_4K */
    UINT64 disk0First4k;       /* == unixnuFirst4k */
    UINT64 disk0Blocks4k;      /* == unixnuBlocks4k - UFSDISK_LOGRESERVE_BLOCKS_4K (47.00 GiB on dagu) */
    UINT64 logReserveFirst4k;  /* == disk0First4k + disk0Blocks4k */
    UINT64 logReserveBlocks4k; /* == UFSDISK_LOGRESERVE_BLOCKS_4K (1.00 GiB) */
    BOOL   innerGptValid;
    UINT64 apfsPartFirst512;   /* Expected 40 (4 KiB aligned) */
    UINT64 apfsPartSectors512;
};

struct BlockEngineStats {
    UINT64 readOps;
    UINT64 writeOps;
    UINT64 aligned4kReadOps;
    UINT64 aligned4kWriteOps;
    UINT64 rmwReadOps;         /* Partial-4K reads */
    UINT64 rmwWriteOps;        /* Partial-4K read-modify-writes */
    UINT64 syncOps;
    UINT64 ioErrors;
    UINT64 readBytes;
    UINT64 writeBytes;
};

/* Layer B: HAL (implemented in hal/UfsController.cpp & hal/UfsScsi.cpp) */
BOOL   halBringUp(const CHAR8 **why);
BOOL   halIsReady(VOID);
VOID   halEnterPanicMode(VOID);
BOOL   halIsPanicMode(VOID);
BOOL   halRegisterLogFence(UINT64 firstLba4k, UINT64 blocks4k);
BOOL   halRegisterDiskFence(UINT64 firstLba4k, UINT64 blocks4k);
BOOL   halWriteAllowed(UINT8 lun, UINT64 lba4k, UINT32 blocks4k);
INT32  halRead4k(UINT8 lun, UINT64 lba4k, UINT32 blocks4k, VOID *dstKernelVa);
INT32  halWrite4k(UINT8 lun, UINT64 lba4k, UINT32 blocks4k, const VOID *srcKernelVa, BOOL fua);
INT32  halSyncCache(VOID);
UINT64 halDmaAddress(const VOID *kernelVa);
INT32  halDmeGet(UINT32 attribute, UINT32 selector, UINT32 *value);
VOID   halSlotStats(UINT32 *slots, UINT32 *peak, UINT64 *waits);
VOID   halFormatStats(CHAR8 *out, UINTN size);

/* Layer C: Partition Table (implemented in engine/UfsPartitionTable.cpp) */
BOOL partitionScanAndValidate(UnixnuDiskGeometry *outGeom, const CHAR8 **why);
BOOL partitionGetGeometry(UnixnuDiskGeometry *outGeom);

/* Layer E: Compat Bridges (implemented in compat/) */
VOID compatInitDpuScanout(VOID);

} /* namespace dagu_ufsdisk */
#endif /* __cplusplus */

#endif /* DAGU_UFSDISK_ABI_H */

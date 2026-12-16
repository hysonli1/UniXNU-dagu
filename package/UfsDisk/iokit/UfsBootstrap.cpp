/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* package/UfsDisk/iokit/UfsBootstrap.cpp
 *
 * `native_source_storage_start()`: the single entry point that turns the `unixnu` partition into one
 * writable `disk0` during early kernel init (called from bsd/kern/bsd_init.c right after vfsinit()
 * by patches/xnu/dagu-single-apfs-mount.patch, the same hook the legacy driver used).
 *
 * Why by hand instead of a matching personality: the C++ class initializers that register our
 * IOBlockStorageDevice subclass live in __DATA,__mod_init_func, and those run before
 * IOStorageFamily's own classes exist. The build script therefore removes them from the object
 * files (scripts/dagu/dagu-ufs-disk.py) and this file runs them explicitly, inside the
 * preModLoad/postModLoad bracket a kext load would have provided. Ordering, once, in this order:
 *
 *   1. open this module's DebugUtil masks (the earliest console this unit has);
 *   2. load IOStorageFamily, then register the storage classes;
 *   3. bring the UFSHCI controller up, then scan and validate the 4 KiB outer GPT and the inner
 *      512-byte GPT. A rejected inner GPT (for instance a stale SHNGROOT image) stops here with a
 *      printed reason and *no block write at all*;
 *   4. open the tail log window first (BootLog v6: prepare -> boot anchor -> 400 ms writer thread),
 *      then the 47 GiB data write fence (log before disk);
 *   5. engineInit() and publish the one and only UfsWholeDiskDevice (disk0);
 *   6. start NativeRamBlock, which the UEFI payload's gpu-addon=1 and _SysHook still need.
 *
 * This file also exports the diagnostics the board's log and the USB console read
 * (native_ufs_stats_text / native_ufs_progress_text) and the compatibility
 * native_ufs_source_create().
 */
#include "types.h"

#include "UfsDiskAbi.h"
#include "UfsEngineContract.h"
#include "UfsWholeDiskDevice.h"

#include "DebugUtil/DebugUtil.h"

#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/libkern.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>
#include <kern/thread.h>

/* The compiler emits these from each translation unit's static initializers. clang rejects asm
 * labels on block-scope declarations, so they live at file scope. */
/* The kernel's own kmod record: its name is what OSMetaClass::preModLoad() wants as the module
 * identifier for the classes we are about to register. */
extern kmod_info_t g_kernel_kmod_info;

extern "C" void native_ufs_base_classes_init(void) __asm__("__GLOBAL__sub_I_IOBlockStorageDevice.cpp");
extern "C" void native_ufs_device_classes_init(void) __asm__("__GLOBAL__sub_I_UfsWholeDiskDevice.cpp");
/* Weak: the archive only carries NativeRamBlock.o when the build found it (build/ram-block), and a
 * missing RAM disk is a degraded board, not a broken storage driver. */
extern "C" VOID native_ufs_ram_classes_init(VOID) __attribute__((weak_import))
    __asm__("__GLOBAL__sub_I_NativeRamBlock.cpp");

/* package/Common/bootlog/BootLog.cpp: the v6 tail-window writer. Called from the same two points
 * the legacy driver used (NativeUfs.cpp startRoot): open + anchor first, then start the writer. */
extern "C" int  boot_log_prepare(void);
extern "C" void boot_log_mark_boot(void);
extern "C" void boot_log_tick(unsigned now);

/* BootLog's `[dagu] beat ... store: rd/wr/err/max` line reads these counters directly. In
 * BootLog.cpp they are weak definitions, so without a strong one here they stay frozen at zero and
 * the heartbeat would claim the medium is idle while APFS hammers it. Refreshed every five seconds,
 * which is the beat period. BlockEngineStats exposes one total ioErrors count, not a per-direction
 * split, so the middle field carries the total: any non-zero value still says the medium is failing,
 * and the engine counters themselves are always available through native_ufs_stats_text(). */
extern "C" volatile UINT64 native_ufs_store_rd_ops = 0;
extern "C" volatile UINT64 native_ufs_store_wr_ops = 0;
extern "C" volatile UINT64 native_ufs_store_rd_errs = 0;
extern "C" volatile UINT64 native_ufs_store_wr_errs = 0;
extern "C" volatile UINT64 native_ufs_store_param_errs = 0;
extern "C" volatile UINT64 native_ufs_store_max_ticks = 0;

namespace {

/* Diagnostics are read from an IRQ or a panic path, so every field here is a plain word updated by
 * the boot thread only, and nothing here is allocated or locked after bring-up. */
volatile UINT32 gStartAttempted = 0;
volatile UINT32 gClassesRegistered = 0;
volatile UINT32 gHalReady = 0;
volatile UINT32 gGeometryValid = 0;
volatile UINT32 gEngineReady = 0;
volatile UINT32 gPublished = 0;
volatile UINT32 gRamBlockState = 0; /* 0 = not tried, 1 = started, 2 = unavailable, 3 = failed */
volatile UINT64 gPublishedBytes = 0;
dagu_ufsdisk::UnixnuDiskGeometry gGeometry = {};
CHAR8 gLastError[128] = "not started";
UfsWholeDiskDevice *gWholeDisk = nullptr;

VOID setLastError(const CHAR8 *reason)
{
    strlcpy(gLastError, reason && reason[0] ? reason : "unspecified", sizeof(gLastError));
}

/* Publish the single whole disk under the platform expert, the way a kext-attached storage device
 * would be. Keeps the reference: exactly one UfsWholeDiskDevice may ever exist on this board. */
IOService *publishWholeDisk(UINT64 firstLba4k, UINT64 blocks4k)
{
    OSDictionary *matching = IOService::serviceMatching("IOPlatformExpertDevice");
    IOService *provider = matching ? IOService::waitForMatchingService(matching, 5000000000ULL) : nullptr;
    OSSafeReleaseNULL(matching);
    if (!provider) {
        setLastError("platform expert unavailable");
        LOG_ERROR(TAG_UFS, UFS_CORE, "disk0: platform expert device not found\n");
        return nullptr;
    }

    gWholeDisk = UfsWholeDiskDevice::publish(provider, firstLba4k, blocks4k);
    if (!gWholeDisk) {
        setLastError("disk0 publication failed");
        return nullptr;
    }
    gPublishedBytes = gWholeDisk->mediaBytes();
    __atomic_store_n(&gPublished, 1u, __ATOMIC_RELEASE);
    LOG_INFO(TAG_UFS, UFS_CORE, "disk0: published %llu B\n",
             static_cast<unsigned long long>(gPublishedBytes));
    return gWholeDisk;
}

/* NativeRamBlock: nothing here reads or writes the disk. It stays because the UEFI payload hands the
 * GPU add-on and the _SysHook manifest through the RAM block, and those consumers are still live on
 * this board even though the Data seed no longer exists in the single-container world. */
VOID startNativeRamBlock(VOID)
{
    /* Seedless single-APFS payloads carry no PackedRAMDisk/RAMDisk in /chosen/memory-map
     * (GPU add-on uses /chosen/memory-map/GpuAddon directly, not NativeRamBlock). Skip cleanly
     * instead of calling NativeRamBlock::start() and emitting a false [E] boot error. */
    IORegistryEntry *memMap = IORegistryEntry::fromPath("/chosen/memory-map", gIODTPlane);
    const bool hasRamSeed =
        memMap && (memMap->getProperty("PackedRAMDisk") || memMap->getProperty("RAMDisk"));
    if (memMap) {
        memMap->release();
    }
    if (!hasRamSeed) {
        __atomic_store_n(&gRamBlockState, 0u, __ATOMIC_RELEASE);
        LOG_INFO(TAG_UFS, UFS_CORE, "NativeRamBlock: skipped (no RAMDisk in /chosen/memory-map)\n");
        return;
    }

    IOService *resources = IOService::getResourceService();
    IOService *ram = OSDynamicCast(IOService, OSMetaClass::allocClassWithName("NativeRamBlock"));
    if (!ram || !resources) {
        __atomic_store_n(&gRamBlockState, 2u, __ATOMIC_RELEASE);
        LOG_WARN(TAG_UFS, UFS_CORE, "NativeRamBlock: unavailable (class %p, IOResources %p)\n",
                 static_cast<const void *>(ram), static_cast<const void *>(resources));
        if (ram) {
            ram->release();
        }
        return;
    }
    const CHAR8 *step = !ram->init() ? "init" : !ram->attach(resources) ? "attach" :
                        !ram->start(resources) ? "start" : nullptr;
    if (step) {
        __atomic_store_n(&gRamBlockState, 3u, __ATOMIC_RELEASE);
        LOG_ERROR(TAG_UFS, UFS_CORE, "NativeRamBlock: %s failed\n", step);
        ram->release();
        return;
    }
    __atomic_store_n(&gRamBlockState, 1u, __ATOMIC_RELEASE);
    LOG_INFO(TAG_UFS, UFS_CORE, "NativeRamBlock: started (gpu-addon/_SysHook)\n");
}

/* Load APFS once the block device exists, so volumes can be recognised and published. A failure is
 * reported but not fatal: without it nothing mounts, and the log has to survive long enough to say
 * why instead of panicking inside the storage driver. */
VOID loadApfs(VOID)
{
    const OSReturn status = OSKextLoadKextWithIdentifier("com.apple.filesystems.apfs");
    if (status != kOSReturnSuccess) {
        LOG_ERROR(TAG_UFS, UFS_CORE, "APFS load failed %x; volumes may not appear\n",
                  static_cast<unsigned>(status));
        return;
    }
    LOG_INFO(TAG_UFS, UFS_CORE, "APFS loaded\n");
}

VOID refreshStoreTelemetry(VOID)
{
    if (__atomic_load_n(&gEngineReady, __ATOMIC_ACQUIRE) == 0) {
        return;
    }
    dagu_ufsdisk::BlockEngineStats stats = {};
    dagu_ufsdisk::engineGetStats(&stats);
    __atomic_store_n(&native_ufs_store_rd_ops, stats.readOps, __ATOMIC_RELAXED);
    __atomic_store_n(&native_ufs_store_wr_ops, stats.writeOps, __ATOMIC_RELAXED);
    __atomic_store_n(&native_ufs_store_wr_errs, stats.ioErrors, __ATOMIC_RELAXED);
}

VOID storeTelemetryThread(VOID *, wait_result_t)
{
    for (;;) {
        refreshStoreTelemetry();
        IOSleep(5000);
    }
}

VOID startStoreTelemetry(VOID)
{
    refreshStoreTelemetry();
    thread_t thread = nullptr;
    if (kernel_thread_start(storeTelemetryThread, nullptr, &thread) == KERN_SUCCESS) {
        thread_deallocate(thread);
    }
}

} /* namespace */

extern "C" IOService *native_ufs_source_create(VOID)
{
    /* Compatibility export for the legacy source-storage API. The single-container boot path
     * publishes the device from native_source_storage_start(); returning a second instance here
     * would give the system two disk0 candidates, so after publication this reports nothing. */
    if (__atomic_load_n(&gPublished, __ATOMIC_ACQUIRE) != 0) {
        return nullptr;
    }
    UfsWholeDiskDevice *device = OSTypeAlloc(UfsWholeDiskDevice);
    if (!device) {
        return nullptr;
    }
    if (!device->init(nullptr) || !device->configure(gGeometry.disk0First4k, gGeometry.disk0Blocks4k)) {
        device->release();
        return nullptr;
    }
    return device;
}

extern "C" VOID native_source_storage_start(VOID)
{
    UINT32 expected = 0;
    if (!__atomic_compare_exchange_n(&gStartAttempted, &expected, 1u, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        return;
    }

    /* 1. Our own log gates. Zero by default (DebugUtil v2), so open I/W/E here and let
     *    dagu-log-ufs-{v,d,i,w,e} widen them. */
    DebugUtil::SetMasks(TAG_UFS, MASK_I | MASK_W | MASK_E, MASK_SUB_ALL);
    DebugUtil::ApplyBootArgs(TAG_UFS, MASK_ALL);

    /* 2. IOStorageFamily first, then the class initializers that were stripped from
     *    __DATA,__mod_init_func, bracketed exactly like a kext load. */
    const OSReturn kextStatus = OSKextLoadKextWithIdentifier("com.apple.iokit.IOStorageFamily");
    if (kextStatus != kOSReturnSuccess) {
        setLastError("IOStorageFamily load failed");
        panic("UfsDisk: IOStorageFamily load failed %x", kextStatus);
    }
    VOID *loadHandle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!loadHandle) {
        setLastError("class registration could not start");
        panic("UfsDisk: cannot begin class registration");
    }
    native_ufs_base_classes_init();
    native_ufs_device_classes_init();
    if (&native_ufs_ram_classes_init) {
        native_ufs_ram_classes_init();
    }
    const OSReturn registered = OSMetaClass::postModLoad(loadHandle);
    if (registered != kOSReturnSuccess) {
        setLastError("class registration failed");
        panic("UfsDisk: class registration failed %x", registered);
    }
    __atomic_store_n(&gClassesRegistered, 1u, __ATOMIC_RELEASE);
    LOG_INFO(TAG_UFS, UFS_CORE, "classes registered\n");

    /* 3. Controller, display scan-out bridge, then the two GPTs. Nothing is written here. */
    const CHAR8 *why = "not attempted";
    if (!dagu_ufsdisk::halBringUp(&why)) {
        setLastError(why);
        LOG_ERROR(TAG_UFS, UFS_SMMU, "UFS bring-up failed: %s\n", why ? why : "?");
        return;
    }
    __atomic_store_n(&gHalReady, 1u, __ATOMIC_RELEASE);
    dagu_ufsdisk::compatInitDpuScanout();

    if (!dagu_ufsdisk::partitionScanAndValidate(&gGeometry, &why)) {
        setLastError(why);
        /* Rejected geometry is a build/image problem (for example an inner partition still at the
         * old SHNGROOT offset instead of 512-byte LBA 40). Say so and touch nothing. */
        LOG_ERROR(TAG_UFS, UFS_CORE, "geometry rejected: %s\n", why ? why : "?");
        LOG_ERROR(TAG_UFS, UFS_CORE, "  unixnu first4k=%llu blocks4k=%llu disk0 blocks4k=%llu "
                                     "inner apfs@%llu +%llu\n",
                  static_cast<unsigned long long>(gGeometry.unixnuFirst4k),
                  static_cast<unsigned long long>(gGeometry.unixnuBlocks4k),
                  static_cast<unsigned long long>(gGeometry.disk0Blocks4k),
                  static_cast<unsigned long long>(gGeometry.apfsPartFirst512),
                  static_cast<unsigned long long>(gGeometry.apfsPartSectors512));
        return;
    }
    __atomic_store_n(&gGeometryValid, 1u, __ATOMIC_RELEASE);
    LOG_INFO(TAG_UFS, UFS_CORE, "geometry ok: disk0 %llu x 4096 B at LUN0 4k #%llu\n",
             static_cast<unsigned long long>(gGeometry.disk0Blocks4k),
             static_cast<unsigned long long>(gGeometry.disk0First4k));

    /* 4. Write fences and the log hook. Order is mandatory: the tail log window is opened first,
     *    then the 47 GiB data window, so the data fence never has to be relaxed to let the log out.
     *
     *    The window is opened through BootLog's boot_log_prepare() and not by calling
     *    native_ufs_log_open() here. prepare() is the single owner of the window (it calls
     *    native_ufs_log_open internally, which also registers the log write fence), and the bridge
     *    refuses a second open with "already open" -- so an explicit open first would leave BootLog's
     *    writer thread retrying prepare() forever and nothing would ever be logged. prepare() ->
     *    boot_log_mark_boot() -> boot_log_tick() is exactly the legacy driver's sequence. */
    UINT32 logEnabled = 0;
    PE_parse_boot_argn("log", &logEnabled, sizeof(logEnabled));
    if (logEnabled) {
        if (boot_log_prepare()) {
            LOG_INFO(TAG_UFS, UFS_CORE, "tail log window open (boot_log v6)\n");
            boot_log_mark_boot();
            boot_log_tick(0);
            startStoreTelemetry();
        } else {
            LOG_WARN(TAG_UFS, UFS_CORE, "tail log window unavailable; booting without logs\n");
        }
    }
    if (!dagu_ufsdisk::halRegisterDiskFence(gGeometry.disk0First4k, gGeometry.disk0Blocks4k)) {
        setLastError("disk write fence rejected");
        LOG_ERROR(TAG_UFS, UFS_CORE, "disk write fence rejected; nothing published\n");
        return;
    }

    /* 5. Engine, then the one and only disk0. */
    if (!dagu_ufsdisk::engineInit(gGeometry.disk0First4k, gGeometry.disk0Blocks4k)) {
        setLastError("engine init failed");
        LOG_ERROR(TAG_UFS, UFS_CORE, "engine init failed; nothing published\n");
        return;
    }
    __atomic_store_n(&gEngineReady, 1u, __ATOMIC_RELEASE);
    if (!publishWholeDisk(gGeometry.disk0First4k, gGeometry.disk0Blocks4k)) {
        return;
    }
    loadApfs();

    /* 6. RAM block last: it is independent of the disk and must not delay disk0. */
    startNativeRamBlock();
}

extern "C" VOID native_ufs_stats_text(CHAR8 *out, UINTN size)
{
    if (!out || size < 2) {
        return;
    }
    out[0] = '\0';

    /* Both readers are safe from any context, but neither may touch a subsystem that was never
     * brought up: `ufs stats` can be typed before storage start has run. */
    dagu_ufsdisk::BlockEngineStats stats = {};
    if (__atomic_load_n(&gEngineReady, __ATOMIC_ACQUIRE) != 0) {
        dagu_ufsdisk::engineGetStats(&stats);
    }

    const int used = snprintf(out, size,
                              "UFS disk0 %llu B (%llu x 512 B) published=%u engine=%u\n"
                              "  io: read=%llu write=%llu bytes=%llu/%llu\n"
                              "  path: aligned4k r=%llu w=%llu  rmw r=%llu w=%llu  "
                              "sync=%llu ioErrors=%llu\n",
                              static_cast<unsigned long long>(gPublishedBytes),
                              static_cast<unsigned long long>(gPublishedBytes / UFSDISK_LOGICAL_SECTOR_BYTES),
                              static_cast<unsigned>(__atomic_load_n(&gPublished, __ATOMIC_ACQUIRE)),
                              static_cast<unsigned>(__atomic_load_n(&gEngineReady, __ATOMIC_ACQUIRE)),
                              static_cast<unsigned long long>(stats.readOps),
                              static_cast<unsigned long long>(stats.writeOps),
                              static_cast<unsigned long long>(stats.readBytes),
                              static_cast<unsigned long long>(stats.writeBytes),
                              static_cast<unsigned long long>(stats.aligned4kReadOps),
                              static_cast<unsigned long long>(stats.aligned4kWriteOps),
                              static_cast<unsigned long long>(stats.rmwReadOps),
                              static_cast<unsigned long long>(stats.rmwWriteOps),
                              static_cast<unsigned long long>(stats.syncOps),
                              static_cast<unsigned long long>(stats.ioErrors));
    if (used <= 0 || static_cast<UINTN>(used) >= size) {
        return;
    }
    /* HAL rows (slots, polls, DMA) append after the engine counters, again only once the controller
     * exists. */
    if (__atomic_load_n(&gHalReady, __ATOMIC_ACQUIRE) != 0) {
        dagu_ufsdisk::halFormatStats(out + static_cast<UINTN>(used), size - static_cast<UINTN>(used));
    }
}

extern "C" VOID native_ufs_progress_text(CHAR8 *out, UINTN size)
{
    if (!out || size < 2) {
        return;
    }
    snprintf(out, size,
             "UFS disk0 progress: classes=%u hal=%u geom=%u engine=%u published=%u ram=%u\n"
             "  unixnu 4k #%llu +%llu  disk0 +%llu  apfs@%llu +%llu  last=%s\n",
             static_cast<unsigned>(__atomic_load_n(&gClassesRegistered, __ATOMIC_ACQUIRE)),
             static_cast<unsigned>(__atomic_load_n(&gHalReady, __ATOMIC_ACQUIRE)),
             static_cast<unsigned>(__atomic_load_n(&gGeometryValid, __ATOMIC_ACQUIRE)),
             static_cast<unsigned>(__atomic_load_n(&gEngineReady, __ATOMIC_ACQUIRE)),
             static_cast<unsigned>(__atomic_load_n(&gPublished, __ATOMIC_ACQUIRE)),
             static_cast<unsigned>(__atomic_load_n(&gRamBlockState, __ATOMIC_ACQUIRE)),
             static_cast<unsigned long long>(gGeometry.unixnuFirst4k),
             static_cast<unsigned long long>(gGeometry.unixnuBlocks4k),
             static_cast<unsigned long long>(gGeometry.disk0Blocks4k),
             static_cast<unsigned long long>(gGeometry.apfsPartFirst512),
             static_cast<unsigned long long>(gGeometry.apfsPartSectors512),
             gLastError);
}

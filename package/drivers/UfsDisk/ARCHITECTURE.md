# UfsDisk: single 47 GiB APFS container over UFS LUN 0 `unixnu`

`libUfsDisk.a` replaces the legacy three-container driver, now archived at
`package/_NO_USE/NativeUfs/` (outside the build path: `scripts/dagu/dagu.mk` no longer includes its
`build.mk`, and `configs/dagu_defconfig` points `CONFIG_XNU_NATIVE_UFS_ARCHIVE` at this archive).
It publishes **one** writable whole disk, `disk0`, covering the first
47.00 GiB of the 48.00 GiB `unixnu` partition; the container's two APFS volumes (`/` and
`/private/var`) share one 47 GiB dynamic space pool, so every Apple capacity contract agrees.

System design book (authoritative for the why): `_work/modules/storage/single-apfs-design.md`.
This file records what the code guarantees and how it is built.

---

## 1. Layers (bottom never includes upward)

```
include/   pure contracts and algorithms: UfsDiskAbi.h, UfsEngineContract.h, UfsWriteFence.h,
           UfsGptLayout.h, UfsBlockPlan.h, UfsRegs.h            (0 IOKit, host-testable)
hal/       UFSHCI controller + SCSI transport + SMMU, DMA slot pool, physical write fence
engine/    UfsStripeLock (64-slot ordered bitmask), UfsDmaPool (16 x 128 KiB), UfsBlockEngine
           (3-phase 512 B -> [head RMW | aligned 4K bulk | tail RMW]), UfsPartitionTable
iokit/     this layer only: UfsWholeDiskDevice (IOBlockStorageDevice), UfsVolumeLookup,
           UfsStorageParent (metaclass parent + weak fallbacks), UfsBootstrap (start entry)
compat/    historical bridges that must not pollute the pure layers: tail log/export window
           (UfsLogWindowBridge), the Display DPU scan-out SMMU bridge (UfsDpuScanoutBridge) and the
           RAM-disk persistent-store interface NativeRamBlock.o takes the address of
           (UfsRamBlockStoreBridge; mode 0, so the RAM disk only serves the UEFI payload's
           `gpu-addon` and `package/core/SysHook/` plumbing and never claims a byte of the partition -
           a kernel link is static, so those weak imports still have to resolve)
tests/     host unit tests (clang++ on macOS, signed ad-hoc, no kernel needed)
```

`iokit/` is the only place an IOStorageFamily virtual is answered. Everything below it talks to
`include/UfsEngineContract.h` (`engineReadSectors512`, `engineWriteSectors512`, `engineSyncCache`,
`engineGetStats`) and `include/UfsDiskAbi.h` (HAL and partition-table entry points), which is why the
whole engine can be unit-tested on the host against a RAM backend.

## 2. Geometry invariants (asserted at compile time and re-validated at boot)

| Region | `unixnu`-relative 4 KiB blocks | Size | Exposure |
|---|---|---|---|
| Region 0: `disk0` | `0 .. 12,320,767` | 50,465,865,728 B (47.0000 GiB) | RW, published as the only whole disk |
| Region 1: reserve | `12,320,768 .. 12,582,911` | 1,073,741,824 B (1.0000 GiB) | never published; `export` 65,536 blocks + `log` 8,192 blocks at the tail |

- `UfsDiskAbi.h` `static_assert`s: `disk0 + reserve == unixnu`; inner APFS start `512 B LBA 40`
  (`20,480 B = 5 x 4096 B`) is 4 KiB aligned; partition length `98,566,064` sectors is a multiple of
  8 sectors. The board therefore sees 1:1 4 KiB physical/logical alignment and ~0 RMW traffic.
- Logical sector is 512 B, physical 4 KiB. `reportBlockSize`/`reportMaxValidBlock` derive only from
  `blocks4k`, so `data0 "Size"` is always exactly `blocks4k x 4096` — the number
  `libMobileGestalt NANDSize()` and `StorageData` must agree on.
- `partitionScanAndValidate()` is the only source of geometry. If the inner GPT is not the
  LBA-40-aligned Apple_APFS layout (a stale `SHNGROOT` image, for instance), bring-up stops with a
  printed reason and **no block write at all** — fail closed, never "repair".

## 3. Boot sequence (`iokit/UfsBootstrap.cpp`, called from `bsd_init.c` after `vfsinit()`)

1. `DebugUtil::SetMasks(TAG_UFS, I|W|E)` + `ApplyBootArgs` (masks start at zero; `dagu-log-ufs-*`
   widens them to V/D).
2. `OSKextLoadKextWithIdentifier("com.apple.iokit.IOStorageFamily")`, then `preModLoad` ->
   `__GLOBAL__sub_I_IOBlockStorageDevice.cpp` -> `__GLOBAL__sub_I_UfsWholeDiskDevice.cpp` ->
   weak `__GLOBAL__sub_I_NativeRamBlock.cpp` -> `postModLoad`.
3. `halBringUp()` -> `compatInitDpuScanout()` -> `partitionScanAndValidate()`.
4. Write fences and the BootLog v6 hook, **log before disk**. The tail window is opened through
   `boot_log_prepare()`, not by calling `native_ufs_log_open()` from here: `prepare()` is the single
   owner of the window (it calls `native_ufs_log_open()` internally, which also registers the log
   write fence), and the bridge answers a second open with `"already open"` — so an explicit open
   first would starve BootLog's writer in `while (!boot_log_prepare())` for the whole boot. The
   sequence is the legacy driver's, `package/_NO_USE/NativeUfs/NativeUfs.cpp` startRoot: `boot_log_prepare()` →
   `boot_log_mark_boot()` (state=1/rounds=0 anchor on media immediately) → `boot_log_tick(0)`
   (starts the 400 ms writer thread that keeps committing rounds) → `startStoreTelemetry()` (the
   5 s refresh of `native_ufs_store_{rd,wr}_ops`/`_errs`, which BootLog's `[dagu] beat ... store:`
   line reads directly; without a strong definition those stay undefined-weak and the beat line
   silently degrades to its reduced form). `halRegisterDiskFence(disk0First4k, disk0Blocks4k)` then
   opens the 47 GiB data window, unconditionally — without it every write is refused — but always
   second, so the log window is never re-opened inside an already-fenced range.
5. `engineInit()` -> publish the single `UfsWholeDiskDevice` under `IOPlatformExpertDevice` ->
   load `com.apple.filesystems.apfs`.
6. Start `NativeRamBlock` (independent of the disk, so it runs last). It still carries the UEFI
   payload's `gpu-addon=1` and `package/core/SysHook/` plumbing.

Idempotent: an atomic compare-exchange makes a second call a no-op.

### Why the class initializers are called by hand
`OSDefineMetaClassAndStructors` emits a static initializer that builds the metaclass. It cannot run
from `__DATA,__mod_init_func` (the kernel does not run that for a force-loaded archive, and even if
it did, it runs before IOStorageFamily's classes exist — that is what produced
`Couldn't alloc class "NativeUfs"` / duplicate-metaclass panics on the legacy driver). The build
script removes the section and globalizes the symbol; this file calls it inside the
`preModLoad`/`postModLoad` bracket exactly like a kext load would.

## 4. `UfsWholeDiskDevice` contract

| Virtual | Answer |
|---|---|
| `reportBlockSize` | `512` |
| `reportMaxValidBlock` | `(blocks4k x 4096 / 512) - 1` |
| `reportWriteProtection` / `reportRemovability` / `reportEjectability` | `false` |
| `reportMediaState` | `*mediaPresent = online`, `*changedState = false` |
| `getWriteCacheState` | `true` (the UFS cache is real; barriers run through `doSynchronize*`) |
| `setWriteCacheState` | `kIOReturnSuccess` (the cache cannot be disabled) |
| `doSynchronizeCache` / `doSynchronize` | `engineSyncCache()` -> `kIOReturnSuccess` or `kIOReturnIOError`; a range flush is served by the full `SYNCHRONIZE CACHE(10)` |
| `doAsyncReadWrite` | `kIODirectionIn` -> `engineReadSectors512`; `kIODirectionOut` -> `engineWriteSectors512` with FUA from `kIOStorageOptionForceUnitAccess`; caller buffer access through `IOMemoryDescriptor::readBytes`/`writeBytes` in `UfsUserBufferOps` |
| `doEjectMedia`, `doFormatMedia`, `doGetFormatCapacities` | unsupported / 0 |

**No I/O error ever panics.** A failed transfer becomes `kIOReturnIOError` (or
`BadArgument`/`NotReady`) delivered through `completion->action(target, parameter, status, done)`,
and `doAsyncReadWrite` itself returns `kIOReturnSuccess` because the submission succeeded — the same
contract `IOBlockStorageDriver` relies on for every real SSD.

`start()` publishes both characteristic dictionaries the userspace sizing stack reads:
`Device Characteristics: { "Medium Type": "Solid State" }` and
`Protocol Characteristics: { "Physical Interconnect": "Apple Fabric",
"Physical Interconnect Location": "Internal" }`. Missing the second one makes SpaceAttribution size
the volume as external and "iPad Storage" show `Zero KB`.

## 5. External C ABI (single declaration source: `include/UfsDiskAbi.h`)

- `native_source_storage_start()`, `native_source_storage_parent()`, `native_ufs_source_create()`
- `native_ufs_part_find()`, `native_ufs_part_read()` (Audio ADSP firmware partitions)
- `native_ufs_log_{open,write,read,sync,panic}()`, `native_ufs_export_{blocks,write}()` (BootLog)
- `native_ufs_dpu_smmu/state/check[]`, `native_ufs_dpu_{live,map}()` (Display scan-out, UsbDagu)
- `native_ufs_single_disk_root_authorized()`, `native_ufs_volume_device()`,
  `native_ufs_block_authenticates()` (XNU mount patch)
- `native_ufs_stats_text()`, `native_ufs_progress_text()`, `native_ufs_dme_get()`,
  `native_ufs_slot_stats()`

`native_ufs_single_disk_root_authorized(root_dev)` answers structurally: the `IOMedia` whose
`BSD Major`/`BSD Minor` equal `major(root_dev)`/`minor(root_dev)` must have a `UfsWholeDiskDevice`
ancestor in `gIOServicePlane` (bounded 64-level walk). `native_ufs_volume_device(uuid, ...)` finds
the `IOMedia` with that `UUID` (case-insensitive) under the same ancestor and waits up to
`100 x 100 ms` for `IOMediaBSDClient` to publish `BSD Name`/`BSD Major`/`BSD Minor`, then writes
`/dev/<name>`, `makedev(major, minor)` and `Size`. The back-off exists because APFS publishes volume
media asynchronously — after EPSS raises the CPU clock the probe can finish well after `/` mounts.

## 6. Concurrency and lock order (module-wide invariant, enforced by the host tests)

Three lock classes only, strictly one-directional, and **no completion action is ever invoked while
a lock is held**:

```
L1  UfsStripeLock::lockMask(mask)   bits 0 -> 63 strictly ascending (__builtin_ctzll)
 L2 UfsDmaPool::acquire()           held only while taking a buffer slot
  L3 UfsController::slotTake()      FIFO command slot, released before the transfer starts
```

Ascending-only acquisition rules out AB-BA deadlock; putting aligned 4 KiB writes and partial-4 KiB
RMW under the same bitmap rules out the tearing where an RMW write-back silently reverts an aligned
write to the same physical block. `native_ufs_log_panic()` sets the panic flag and then uses a
reserved slot 31 with straight register polling, touching no `IOLock`, so a panic inside any locked
region still lands in the tail log.

## 7. Build (`build.mk` -> `scripts/dagu/dagu-ufs-disk.py`)

`ARCHIVE := $(TREE)/build/dagu/libUfsDisk.a`; `EXTRA_DEPS` tracks
`build/ram-block/NativeRamBlock.o`. The script compiles every `hal/`, `engine/`, `iokit/`, `compat/`
`.cpp` plus `IOBlockStorageDevice.cpp` (pinned IOStorageFamily 67f9003c), `BootLog.cpp` and a
**private copy** of `NativeRamBlock.o`, then archives. Two build details are ABI-critical:

Each layer directory is its own include root, so an upper layer names a lower layer's header
directly (`compat/UfsDpuScanoutBridge.cpp` → `"UfsController.h"`) instead of growing `../` paths.
The engine's stripe/DMA pools hold `IOBufferMemoryDescriptor`, which lives in
`<IOKit/IOBufferMemoryDescriptor.h>` (not `IOMemoryDescriptor.h`, which only forward-uses it);
`UfsStripeLock.h` and `UfsDmaPool.h` include it in their non-`UFSDISK_HOST_TEST` branch. Because
the tree's `-Weverything` set is dropped and replaced with `-Wall -Wextra -Werror`, the script also
carries `-Wno-deprecated-anon-enum-enum-conversion` for Apple's own `kIODirectionInOut |
kIOMemoryPhysicallyContiguous` mixtures — the same suppression the kernel build applies.

1. The iPhoneOS SDK's `TargetConditionals.h` is placed ahead of the include path so
   `TARGET_OS_OSX=0`. With the tree's macOS copy (`=1`) the pinned header compiles four extra legacy
   virtuals, giving 194 slots and moving `reportMediaState` from slot 179 to 181 — the stock
   `IOBlockStorageDriver` then calls `reportLockability`'s default (`kIOReturnUnsupported`), no
   `IOMedia` is created and root never mounts. With `=0` the class matches the kernel's 190-slot ABI
   (blockSize 176, maxValidBlock 178, mediaState 179, doAsyncReadWrite 184, doSynchronize 188).
2. `IOBlockStorageDevice.cpp`'s registration macro is rewritten to runtime class
   `UniXNUBlockStorageDevice` with its superclass fetched from `native_source_storage_parent()`, so
   the prelinked IOStorageFamily is reused instead of duplicated.

The script self-checks the archive with `llvm-nm`: every symbol in `UfsDiskAbi.h` must be defined, so
a partially populated tree fails here instead of at kernel link time. `--allow-incomplete` exists
only for Wave-1 parallel development.

`ar` runs with `ZERO_AR_DATE=1`, so two builds over unchanged sources produce a byte-identical
`libUfsDisk.a` and the artifact can be compared by sha256 (same reason the XNU build sets it).
Invocation is `UNIXNU_DEVICE=<device> python3 scripts/dagu/dagu-ufs-disk.py --tree <tree>`, or with
no arguments from inside the tree, which is how `build.mk`'s `CUSTOM_BUILD` calls it.

Verification for this layer: all four `iokit/*.cpp` compile clean with the kernel compile record
(`-Wall -Wextra -Werror`, `-mkernel`, `TARGET_OS_OSX=0`), and the produced
`__ZTV18UfsWholeDiskDevice` is byte-for-byte the same size as the proven `NativeUfsBlock` vtable
(0x608), i.e. the same 190-slot layout with no added virtuals.

Full-module gate (all four layers landed, re-measured 2026-12-17): `libUfsDisk.a` = 16 objects
(13 module objects + `IOBlockStorageDevice.o` + `BootLog.o` + `NativeRamBlock.o`), sha256
`ee6e4235…ffeaf4c`, 21/21 C ABI symbols of the script's `REQUIRED_SYMBOLS` gate plus 3 exported
data symbols (`native_ufs_dpu_{state,check,smmu}`) and the 6 store-telemetry symbols defined,
0 duplicate strong symbols, 0 `__mod_init_func` bytes in every member,
`__ZTV18UfsWholeDiskDevice` span 0x608, host suite 67,573 checks PASS under ASan/UBSan
(3 suites: 347 / 53,504 / 13,722).

## 8. Rollback

`package/_NO_USE/NativeUfs/` is untouched and outside the build. Switching back is three steps:
`git mv package/_NO_USE/NativeUfs package/drivers/NativeUfs`, restore the
`CONFIG_XNU_NATIVE_UFS_ARCHIVE="{tree}/build/dagu/libNativeUfs.a"` line in `configs/dagu_defconfig`
(and comment out the `libUfsDisk.a` one), and flip the include in `scripts/dagu/dagu.mk` back.
Nothing in this module has to change, and the two archives can never be linked together (both export
`native_source_storage_start`).

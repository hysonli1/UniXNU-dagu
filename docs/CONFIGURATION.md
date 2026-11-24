# Current configuration snapshot (2026-11-18)

Everything on this page was read from the files it names, not from memory. When a document
elsewhere disagrees with this page, check the file first; older documents describe earlier
states and several of them are deliberately kept as history.

## `board.toml` — the authoritative board definition

| Key | Value |
| --- | --- |
| `[board] name` | `dagu` |
| `[board] soc` | `SM8250-AC`, `soc_source = "sm8250"` |
| `[board] os_profile` | `ipados-17.7.11-21H461` |
| `[kernel] defconfig` | `dagu_defconfig` |
| `[device_tree] source` | `device:dts/dagu.dts`, include dir `soc:dts` |
| `[payload] dram_size` | `0x1c0000000` (7 GiB) |
| `[payload] size_mib` | 160 |
| `[payload] title` | `UniXNU - iPadOS 17.7.11` |
| `[payload] timeout` | 30 (menu stays readable during bring-up) |
| `[payload.install]` | second entry `Install and boot`, confirm args `["", "data-reset=1"]` |

### Components

```toml
include = ["ArmDTPlatform", "ArmCpu", "SoftwareAES", "XnuPrelink", "DarwinBoot", "ShengUfs", "RamBlock", "VerifiedRoot"]
```

### Kernel arguments

```toml
kernel_args = ["-v", "serial=3", "native-ufs-root=1", "native-ufs-diagnostics=1", "log=1",
               "msgbuf=1048576", "kextlog=0xff", "data-persist=2",
               "offline-mobile-graphics-load=1", "vsync=60", "vsync-fixed=1",
               "offline-legacy-pm=1", "offline-legacy-phase=4", "offline-legacy-register=1",
               "offline-legacy-gop=1", "offline-legacy-transfer=1", "offline-legacy-cpu-present=1",
               "offline-legacy-retire=1", "offline-legacy-validate=1",
               "-apfs_shared_datavolume", "smp=1", "armcpu-spi-ipi=1", "armcpu-self-ipi=1",
               "armcpu-diagnostics=1",
               "dagu-adreno=18", "dagu-a650=3", "dagu-a650-stub=2", "dagu-a650-bp=99"]
```

**GPU / 诊断开关（dagu 私有，`DaguA650GmuEntry.c` 解析）**

| 参数 | 取值 | 作用 |
|---|---|---|
| `dagu-adreno` | `18` | 启动 `Adreno650Vm` IOService 骨架（不含 GPU 上电）|
| `dagu-a650` | `0..3` | A650 kit 层级：0 关、1 只打印形状、2 加三个入口地址、3 真正跑 GMU 冷启动 |
| `dagu-a650-stub` | `0/1/2` | 固件替换：0 用真实 `a650_gmu.bin`；1 是 4 字节 `b .` 桩；**2 是自写微固件 oracle**（写 breadcrumb + 共享内存后自旋），见 `docs/gpu-re/05-FINDINGS-20261124.md` |
| `dagu-a650-bp` | `0..99` | 进入该 phase 时原地自旋（挂住而不是重启），用于判定"走到哪一步" |

`offline-legacy-*` 一组是启动阶段探针（`offline-legacy-phase` 指定停在哪一阶段并在 framebuffer 上画进度），
`offline-mobile-graphics-load=1` 让离线渲染路径接管 GPU 加载。`armcpu-*` 与 `smp=1` 是次要核启动
（`drivers/ArmCpu/ArmCpu.cpp`，PSCI CPU_ON）。

`native-ufs-root=1` selects the root publication path. `native-ufs-diagnostics=1` makes the
driver panic with its own stage name and register dump instead of returning silently; keep it
while the ABI binding is incomplete, because a silent failure is indistinguishable from the
driver not running at all.

`msgbuf=1048576` raises the kernel message buffer from `CONFIG_MSG_BSIZE` (128 KiB) to the
`MAX_MSG_BSIZE` cap (1 MiB, `bsd/kern/subr_log.c` `log_setsize`, applied from
`oslog_init_msgbuf` when memory management is up). `package/BootLog.cpp` follows with
`LogMsgBlocks = 256`: the log window's linear message area is one kernel buffer, so the two
values move together.

`data-persist=2` opens ShengUfs's persistent store window for writes
(`native_ufs_store_mode`, `board.toml` note has the block reason). The overlay itself was
created once, by a boot that also carried `data-reset=1`: a blank window is otherwise kept
untouched (`persist::Open::Kept`) and the Data volume stays read-only. Now every boot resumes
it (`persist::Open::Resumed`), and the reset lives in the `[payload.install]` confirmation
below, never in this list: `data-reset` here would drop the written pages on every boot.

### ADT

| Key | Value | Source |
| --- | --- | --- |
| `[payload.adt] chip_id` | `0x164` (=356) | board identity, HEX parsed by devicetree.py |
| `[payload.adt] unique_chip_id` | `required` (supplied by `--unique-chip-id`) | |
| `[payload.adt] root_match_volume_uuid` | `04769D26-2CA0-4825-B443-E2E5F88300F2` | measured from the IPSW OS volume |
| `[adt.defaults.u32] vmm-present` | `1` | makes AMFI stop waiting for PMGR |
| `[adt.defaults.u32] sleep-disabled` | `1` | keeps the kernel from idling the platform |

The UUID was read with `hdiutil attach` on `044-76040-038.dmg` from the target IPSW and
`diskutil info` on its System volume, which reported name
`DawnUpdate21H461.J120J121J207J208OS` and that UUID. It matches the value
`scripts/build-owner-os-policy.py` pins for the same image.

### os_overrides — patch deduplication

```toml
[os_overrides."ipados-17.7.11-21H461".kernel]
patch_series = ["arch:patches/xnu/series", "soc:patches/xnu/series", "device:patches/xnu/series"]
```

The official OS profile series includes `zzz-boot-progress.patch`, which the device series
also lists (after `sheng-platform-power`, for the `#if XNU_SHENG_PMGR` block ordering).
This override replaces the OS layer entirely, eliminating the duplicate. The two
`component:XnuPrelink` patches from the OS series are re-listed at the top of the device series.

### Build archives

The `[kernel] archives` list includes device-specific scripts from `UniXNU-dagu/scripts/`:

| Script | Purpose |
| --- | --- |
| `build-sheng-ufs-dagu.py` | ShengUfs driver with iOS TargetConditionals + VerifiedRoot |
| `build-platform-power-dagu.py` | PMGR shim |
| `build-verified-root-probe.py` | VerifiedRoot probe (signed hash tables) |
| `build-arm-driver.py` | Shared driver build (same-name override with iOS TargetConditionals) |

### Storage geometry

```toml
[userdata]
first_lba = 0x113AF00      # 18067200, unixnu start
last_lba  = 0x1D3AEFF      # 30650111, unixnu end
lba_bytes = 4096
```

**This is the unixnu partition, not userdata.** The dual-boot split left userdata at
LBA 2686976..18067199 (58.67 GiB) for Android and created unixnu at
LBA 18067200..30650111 (48 GiB) for UniXNU. `[userdata]` in this file describes the
partition the root image goes into, and after the split that is unixnu.

### Data volume and its persistent store

The writable `/private/var` comes from the packed Data seed
(`UniXNU/.cache/firmware/data-21H461.dbr`: `DBRDISK1`, version 1, 4096-byte pages,
34,359,738,368 logical bytes = 32 GiB, 6 extents, 1,056,896 bytes of packed nonzero pages) that
DarwinBoot hands over as `PackedRAMDisk`, so RamBlock publishes it as `disk2` and
`kern_exec.c`'s `native_owner_data_prepare` mounts `disk2s1` at `/private/var`.

A disk above 2 GiB has no volatile mode in `drivers/RamBlock/NativeRamBlock.cpp`: reads are
served from the seed, and every write returns `kIOReturnNotReady` until the persistent store is
attached (that is the `disk2: device is not ready` loop in `bootlog/boot-data3-20261118`).
The store is a window at the end of the unixnu partition, sized `1 + bitmap + pages`:

| Quantity | Value |
| --- | --- |
| partition | 12,582,912 × 4096 = 48 GiB (`0x113AF00..0x1D3AEFF`) |
| pages for the 32 GiB seed | 8,388,608 |
| bitmap blocks | 256 |
| store window | 8,388,865 blocks = 32 GiB + 1 MiB |
| `log-reserve` default | 262,144 blocks (1 GiB) at the partition end |
| flashed root image | 9,382,658,048 bytes = 2,290,688 blocks |
| store first LBA (relative) | 3,931,903 = 15.0 GiB, clear of the image |
| slack after image and reserve | 1,640,191 blocks ≈ 6.25 GiB |

`native_ufs_store_open` refuses the window unless `partition - blocks - reserve >= imageBlocks +
1024`, so the numbers above are checked by the driver at boot, not by hand.

### Reading the Data volume offline

`scripts/dump-data-store.py` computes the same geometry from `board.toml` and the seed, reads the
store header and bitmap over adb (a rooted shell or TWRP recovery), and pulls only the pages the
bitmap names into `store-pages.bin` plus `store-manifest.json` (runs, hashes, geometry).
`scripts/rebuild-data-image.py` lays those pages over the seed into a sparse image that macOS
attaches read-only, so the persisted `/private/var` (crash reports, containers) can be inspected
without a second dump path inside the kernel.

Verified end to end against a synthetic store (three pages, fake adb, page offsets checked after
the rebuild, and a seed-only rebuild that attaches as `/Volumes/Data` on macOS 14.5). The dump
itself has not been run against the tablet yet. The store moves if the seed's logical size or
`log-reserve` changes, so both scripts derive it rather than hard-coding an LBA.

## Device tree — `dts/dagu.dts`

| Node | Setting |
| --- | --- |
| `memory@c0000000` | `reg = <0 0xc0000000 0x1 0xc0000000>`, bank 1 only, 7 GiB |
| `&ufs` | `status = "okay"`, `phys = <&ufsphy>`, `lanes-per-direction = <2>` |
| `&ufsphy` | `status = "okay"`, `#phy-cells = <0>`, `lanes-per-direction = <2>` |

### Two deliberate omissions

**No `interrupts` on `&ufs`.** Measured: adding `interrupts = <0 0x109 4 0>` freezes the boot
right after the DarwinBoot bar, while `status` alone boots and `status` plus the PHY link also
boots. The driver polls for completion, so the property buys nothing.

**Bank 0 of DRAM is not described.** It holds hyp, smem and PIL reservations, and merging it
needs the `window-memory-excluded-ranges` patch which exists only for xnu-12377, not for the
xnu-10063.141.1 this profile uses. `PORTING-LOG.md` records the three options and why bank 1
alone was chosen for bring-up.

## Kernel patches

`patches/xnu/series` applies, in this order:

| Patch | Purpose |
| --- | --- |
| `dagu-driverkit-headers.patch` | creates the DriverKit/TrustCache headers newer xnu omits, so the build needs no raw.githubusercontent.com |
| `arch:patches/xnu/sheng-platform-power.patch` | adds the `XNU_SHENG_PMGR` block to `bsd_init` |
| `arch:patches/xnu/zzz-boot-progress.patch` | boot progress hooks; needs the block above |
| `dagu-video-physical.patch` | map the frame buffer the firmware hands over |
| `dagu-kprintf-release.patch` | kprintf and panic output in RELEASE |
| `dagu-source-storage-runtime.patch` | call `native_source_storage_start()` after `vfsinit` |
| `dagu-owner-cache-report.patch` | print the root/cache decision before the hard panic |
| `dagu-bootlog-panic-flush.patch` | first panic flush at the top of `panic_trap_to_debugger` |
| `dagu-panic-capture.patch` | 64 KiB `debug_buf`, debugger entry line, backtrace, three flushes |
| `dagu-death-report.patch` | `psignal` names a fatal signal; `exit1` prints a launcher child's wait status and exit reason |
| `dagu-trap-report.patch` | `sleh_synchronous` prints pid/comm/pc/lr/far/esr for a user-mode synchronous exception |
| `dagu-trap-record.patch` | traps are recorded (interrupts are off there) and `exit1` prints the newest one for a signal death |

Measured: power alone applies; progress alone fails hunk 4 of `bsd/kern/bsd_init.c`; power then
progress applies cleanly; both dagu patches apply on top.

`dagu-death-report.patch` exists because the crash report that would name SpringBoard's death is
an `.ips` under `/private/var/mobile/Library/Logs/CrashReporter`, which is data protected on a
boot that never reaches the lock screen: a dump of the Data volume after the first
`data-persist=2` boot held no report at all. The patch prints the same first facts into the kernel
log, which the boot log already captures.

## ShengUfs board patch

`patches/shengufs-dagu.patch` holds every board change to the fetched driver, and
`scripts/build-sheng-ufs-dagu.py` applies it before compiling. Verified by reverting the driver
to pristine and running the build: it reports `board patch applied` and all changes return.

| Change | Reason |
| --- | --- |
| `GccUfs.h` SM8250 offsets | every UFS branch sits 8 to 24 bytes below the SM8550 value |
| timing declarations hoisted | they sat inside `#if NATIVE_VERIFIED_BLOCK` and broke the build without that flag |
| SMMU stream `0x60` to `0x0e0` | `sm8250.dtsi` declares `iommus = <&apps_smmu 0x0e0 0>, <&apps_smmu 0x4e0 0>` |
| stale stream-match release | the firmware leaves the stream mapped to a bank of its choosing |
| context-bank probes 8 to 64 | this SoC reports 74 banks and the firmware keeps the top ones |
| root partition name `userdata` to `unixnu` | after the split the root image lives in unixnu |

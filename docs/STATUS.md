# Status 2026-11-15: kernel log visible, boot reaches init_boot

> **Historical. Read the 2026-11-16 update at the end of this file for the current state.**
> Partitions have since been written: userdata was split and the root image was flashed into
> the new unixnu partition.

Xiaomi Pad 5 Pro 12.4 (dagu, 22081281AC, SM8250-AC, 8 GB). At the time of this section all
tests used fastboot boot and no partition had been written.

This file supersedes STATUS-2026-11-14.md. The earlier conclusions were drawn from
the entry probe bars and reset timings because the kernel printed nothing; the kernel
log is now visible and the picture is much better than those inferences suggested.

## What the kernel log now shows

~~~
Darwin Image4 Validator Version 6.3.8: root:appleImage4-257.140.2-280/RELEASE_ARM64
calling apo_policy_init for AppleImage4
Security policy loaded: AppleImage4 hooks
AMFI: queried model name from device tree: iPad7,1
Security policy loaded: Apple Mobile File Integrity (AMFI)
Security policy loaded: Seatbelt sandbox policy (Sandbox)
attempting to load 2 external trust cache modules
loaded external trust cache module: 0
loaded external trust cache module: 1
completed loading external trust cache modules

bsd_init: calling kauth_init ... chgproccnt ... kmem_suballoc ... bsd_bufferinit
apfs_module_start:232: load: com.apple.filesystems.apfs, v2236.140.6 ... load succeeded
bsd_init: calling vfsinit ... mbinit ... knote_init ... dlil_init (self-tests PASSED)
bsd_init: calling socketinit ... domaininit ... sysctl_mib_init ... bsd_autoconf
bsd_init: calling init_boot

IONVRAMController::serializeVariables:615 - No _nvramController
IONVRAMController::serializeVariables failed, ret=0x220
MACH Reboot
~~~

So the whole OSFMK bootstrap, the BSD layer, the security stack and the APFS driver all
come up. The boot stops at init_boot, right after the root volume should have been
mounted, and the kernel calls halt_all_cpus(TRUE), which prints MACH Reboot. That is a
deliberate restart, not a panic.

The missing piece is the root file system: the userdata partition still holds the
original Android data, and payload.json had trust_cache_sha256 null until the trust
cache bundle was added in this session.

## Corrections to the 2026-11-14 notes

| Earlier claim | What the kernel log shows |
| --- | --- |
| stopped inside bsd_init before vfs_mountroot | bsd_init runs to completion, including init_boot |
| vfsinit might be the stop | vfsinit, mbinit, dlif_init, apfs all succeed |
| PE_init_platform or PE_init_printf hung | they always passed; the probe points were not on the executed path or were never reached |

The lesson is recorded in PORTING-LOG.md: a negative probe result is only meaningful
once the probe is known to fire on that path, and a kernel that cannot print makes
every such inference weak.

## UEFI stage failures, re-evaluated with the kernel log in hand

These three have been visible since the first firmware build. None of them stops the
kernel: it reaches init_boot with all of them present.

| Failure | What it is | Effect now | Effect later |
| --- | --- | --- | --- |
| SPSSDxe start failed: Load Error | Secure Processor SubSystem DXE driver never starts | none observed | TZ-backed services (keymaster, secure storage) may lack a prerequisite |
| AcpiPlatform start failed: 00000001 | ACPI tables are not installed | none: XNU uses the ADT | only if something needs ACPI |
| PlatformUpdateSmBiosType17: Failed to get DDR Speeds | SMBIOS type 17 lacks DDR speed fields | cosmetic | cosmetic |

Two more errors appear in the kernel log itself:

| Failure | Reading | Action |
| --- | --- | --- |
| AppleImage4: failed to read nonce slot data: 2 | nonce slots live in the Secure Enclave, which this SoC does not have | cannot be fixed; AppleImage4 continues |
| AppleARMRootPerfManifest: Failed to find entry /chosen/LBoot (and boot-manifest-hash) | AppleARMRootPerf wants iBoot boot-manifest properties that no third-party loader can produce | injectable through [payload.adt.chosen] but the format is private; leave alone unless something needs it |
| IONVRAMController::serializeVariables - No _nvramController | the ADT does carry the CHRP NVRAM proxy (empty_nvram_proxy() in devicetree.py fills nvram-bank-size and nvram-proxy-data unconditionally), so this is a service ordering issue, most likely downstream of the failed init | revisit only if it persists after the root mount works |

## Artefacts from this session

| File | Size | sha256 |
| --- | --- | --- |
| boot-full.img (visible kernel log + trust cache) | 203370496 | 16bf0e591bde8cf3f72fe683c90f7de9426a31016d5bbb2b94150a1a6209ab3f |
| userdata-root.img | 9382658048 | on the Windows host, ready to flash |
| trust.bundle | 61356 | two modules at offsets [2478, 76] |

## Next step

1. fastboot flash userdata userdata-root.img (destructive, needs approval), then boot
   boot-full.img again. With a root volume present, init_boot can mount it and the boot
   should move past MACH Reboot, or fail at a later, more specific point.
2. Only if the NVRAM error survives that: investigate whether IODTNVRAM is published
   late rather than missing.
3. Later: SPSSDxe, and the pipa Qualcomm binaries, when TZ-backed services matter.

---

## Update 2026-11-16 05:00: UFS reads, dual-boot split in place

The statements above are superseded: partitions **have** been written now.

### Current state

| Item | State |
| --- | --- |
| UFS driver | runs, reads the GPT, completes SCSI commands (`ocs=0000`) |
| Root image | flashed into the new `unixnu` partition, prefix hash verified |
| Dual boot | userdata 58.67 GiB with Android booting, unixnu 48 GiB for UniXNU |
| Kernel boot | reaches media publication, then `instruction fetch abort` |

### The open problem

The driver publishes a block device and XNU calls back into it, which faults at
`NativeUfsBlock::doSynchronize` through vtable slot 172. The cause is incomplete ABI
binding: `patches/shengufs-dagu.patch` binds 15 storage symbols but not the 194-slot
dispatch table, and the original table has 6 null slots that a partial binding cannot fill.

`docs/porting/driver-development.md` section 4 requires class layout, virtual method slots
and symbol bindings together; only the third is in place.

### The blocker to fixing it

`scripts/audit-storage-interface.py` produces the binding data but requires
`build/darwinboot-storage-native-metadata/gdb-stop.json`, a QEMU observation. This machine
has no `qemu-system-aarch64`, no package manager and no working network, so the observation
cannot be produced here. VerifiedRoot, the other prerequisite, is present and matches its pin.

See `MILESTONE-2026-11-16-UFS-DUALBOOT.md` for the full account, including the two
detours that cost most of this session and the measurements that ended them.

---

## Update 2026-11-17 20:15: 内核已走完 bsd_init，卡在 AMFI 拒绝 adhoc 签名

上一节的 vtable 槽 172 / `instruction fetch abort` 已不再是问题。存储链全程贯通，内核起完 `bsd_init`，卡在加载用户态 init 的签名校验。

### 本次启动的完整时间线（bootlog `untagged-1ec1696bc`，state=5 panic 落盘，329 行 kmsg）

| 阶段 | 关键日志 |
| --- | --- |
| 内核入口 | `Darwin Kernel Version 23.6.0 ... Nov 17 2026 ... DEVELOPMENT_ARM64_BCM2837` |
| 中断/调试接口 | `pe_arm_map_interrupt_controller: failed to find the interrupt-controller.`、`failed to find cpu-debug-interface`（无碍） |
| 存储发布 | `NativeUfs: SystemOS volume 8846FE78-... ready`、`NativeUfs: published OS`、`NativeUfs: OS volume 04769D26-... ready` |
| GPT/分区 | `disk2s1`、`disk3`（1483776 blocks × 4096）定位正确 |
| APFS | `nx_mount: checkpoint search: largest xid 418`、`apfs_vfsop_mount: Promoter has been locked`、`handle_mount: vol-uuid 04769D26-... (unencrypted; flags: 0x1; features: 8.0.12)` |
| 根卷认证 | `is_root_hash_authentication_required: Root Volume, root hash authentication is required`（仅声明必检，未提供 manifest，见下） |
| bsd_init | `bsd_init: vfs_mountroot` → `VFS_ROOT` → `devfs_kernel_mount` → `siginit` → `bsd_utaskbootstrap` → `mountroot_post_hook` → **`bsd_init: done`** |
| init 加载 | `load_init_program: attempting to load /usr/appleinternal/sbin/launchd.development` → `attempting to load /sbin/launchd` |
| 失败 | AMFI 连续拒绝 `/sbin/launchd` 与 `/usr/lib/dyld`，见下 |

### 失败点原文

```
AMFI: '/sbin/launchd' is adhoc signed.
AMFI: '/sbin/launchd': unsuitable CT policy 0 for this platform/device, rejecting signature.
AMFI: code signature validation failed.
validation of code signature failed through MACF policy: 1
check_signature[pid: 1]: error = 1
proc 1: load code signature error 4 for file "launchd"
AMFI: '/usr/lib/dyld' is adhoc signed.
AMFI: '/usr/lib/dyld': unsuitable CT policy 0 for this platform/device, rejecting signature.
AMFI: hook..execve() killing pid 1: dyld signature cannot be verified. You either have a corrupt
      system image or are trying to run an unsigned application outside of a supported development configuration.
Sandbox: hook..execve() killing <unsigned>[pid=1, uid=0]: only launchd is allowed to spawn untrusted binaries
```

### 结论：不是我们弄丢了签名，源镜像我方就是这么签的

把 Mac 上已挂载的同一卷（`/Volumes/DawnUpdate21H461.J120J121J207J208OS`，与日志里挂载的根卷同名）直接用 `codesign -dvvv` 验证：

```
# /sbin/launchd
Identifier=com.apple.xpc.launchd
CodeDirectory v=20400 size=4526 flags=0x2(adhoc) hashes=131+7 location=embedded
CDHash=1d52c69747dffc4b1937d241bdbc9cee3b22df18
Signature=adhoc          TeamIdentifier=not set

# /usr/lib/dyld
Identifier=com.apple.darwin.ignition
CodeDirectory v=20400 size=7314 flags=0x2(adhoc) hashes=223+2 location=embedded
CDHash=b479f90e05545314cb843410c3d98ef84d926710
Signature=adhoc
```

即：这个 "DawnUpdate … OS" 卷里的系统二进制本身只有 adhoc 代码目录、没有 Apple 的 CMS 签名（`dyld` 的标识符还是 `com.apple.darwin.ignition`，属于更新/ignition 载荷形态）。真机上这类 adhoc 系统二进制的信任来自 **SSV 根哈希 / 静态信任缓存**，而不是二进制自带的签名。

### 为什么 AMFI 在真机上能接受、在 dagu 上不行

两条信任来源目前都缺：

1. **SSV / iBoot 转发的根哈希缺失** —— 日志里 `import_iboot_forwarded_roothash:3496: apfs_extract_root_hash_and_manifest failed with error: No such file or directory (2)`，以及 `apfs_vfsop_mount:2714: disk3s1 failed to find named root snapshot: Need authenticator (81)`。第三方 loader 没有 iBoot 的 boot-manifest，根哈希链没建立，AMFI 也就没有"卷级"信任可用。
2. **信任缓存里没有这两个 cdhash** —— 实测在 `boot/boot.img`、`payload/payload.img` 中都搜不到 `1d52c697…`（launchd）和 `b479f90e…`（dyld）。当前 trust bundle 仍是「2 个原样 Apple 静态/System 模块」的形态，不含根卷里这批 adhoc 二进制。

### 下一步（三条路，可先做 1 再决定 2/3）

1. **先关 AMFI 看后续**（单次实验，最快知道 launchd 之后还有什么坑）：`amfi_get_out_of_my_way=1`，必要时叠加 `amfi_allow_any_signature=1` / `cs_enforcement_disable=1`。这几个 boot-arg 字符串确实在本内核里（`strings kernel.macho` 可见 `amfi_get_out_of_my_way`、`amfi_allow_any_signature`、`cs_enforcement_disable`）。注意这只是 bring-up 手段，不能作为交付形态。
2. **补信任缓存（工程可行）**：用现成工具（`scripts/bundle-ipsw-trust.py`、`make-owner-trust-bundle.py`、`trust-append-module.py`）为根卷二进制生成一个 owner/extra v2 模块追加进 trust bundle。远期为整卷二进制生成，短期先放 `launchd` + `dyld` + `libSystem*`，按 AMFI 日志逐条迭代。需要确认 AMFI 的判定顺序是否「信任缓存优先于 CT policy 检查」。
3. **补齐根哈希链（架构正确，成本最高）**：让 payload/ADT 提供 `/chosen` 下的 root hash / boot-manifest 相关属性，使 `import_iboot_forwarded_roothash` 成功、APFS 走 sealed root snapshot，从而恢复卷级信任。相关机制在 `scripts/unixnu/root_policies.py` 与 `[payload.adt]` 里。

### 同一次启动里的其它观察（先记下，不阻塞）

| 观察 | 说明 |
| --- | --- |
| `Failed to open swap file 30`（EROFS） + `vm_swap_create_file failed @ 430 secs` | 根卷只读，swap 建不起来；紧接着 `memorystatus: Pressure level has increased from 0 to 1. Scheduling jetsam.`。launchd 之后进入用户态会更快撞内存压力，需要单独计划可写 swap 卷或放宽 jetsam |
| `IONVRAMCHRPHandler.cpp:serializeVariables:615 - No _nvramController` | 已知问题，`e00002d8`，与之前记录一致 |
| `AppleImage4: magazine[cptx]/[zine] ... cannot be written: 30` | 同一 EROFS 原因，Secure Enclave 相关写入失败，非本阶段阻塞点 |
| BootLog 本身工作正常 | `rounds=0` 但 `state=5`、`msgbuf 24983 字节`，说明这轮是 panic flush 落盘；取日志链路可用 |

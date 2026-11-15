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

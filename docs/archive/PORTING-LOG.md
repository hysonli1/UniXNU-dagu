# dagu porting log

Xiaomi Pad 5 Pro 12.4 (dagu), SM8250-AC, iPadOS 17.7.11 21H461.
Started from scratch from UniXNU/examples/device. The old unixnu-dagu project is not reused.

## Step 1: create device repo from template
- Copied examples/device to UniXNU-dagu, renamed configs/dagu_defconfig and dts/dagu.dts.
- Purpose: the device repo holds board-specific facts (RAM, panel, touch, firmware paths).
- Status: template placeholders still unfilled.

## Decision point: DRAM layout (pending user confirmation)

Measured from the stock FDT: two DRAM banks, 0x80000000+0x3bb00000 and 0xc0000000+0x1c0000000, hole 0xbbb00000-0xc0000000.
The ADT generator (scripts/unixnu/devicetree.py) accepts exactly one memory node with one reg range, otherwise it fails with: ADT handoff requires one contiguous DRAM range.

Options:
1. Use only bank 1 (0xc0000000, 7 GiB) as DRAM. Contiguous, no kernel change, fastest to verify. Loses about 0.94 GiB, most of which bank 0 already holds as hyp/smem/PIL reservations. Recommended for first bring-up.
2. Describe one span over both banks and exclude the hole through /chosen/darwinboot-memory-excluded. Needs an XNU patch: only profiles/os/macos-27.3-26C5035r/patches/xnu-12377/window-memory-excluded-ranges.patch (461 lines, pmap.c, arm_vm_init.c, vm_unix.c) exists, and it targets xnu-12377. Our profile uses xnu-10063.141.1, so it must be re-adapted, not copied.
3. Use only bank 0: too small, rejected.

Follow-up task: after first boot works, port the excluded-ranges patch to xnu-10063.141.1 to recover bank 0.



## Progress checkpoint 2026-11-14 10:17

Completed:
- Filled board.toml with dagu hardware values (chip_id 356, dram_size 0x1c0000000)
- Wrote dts/dagu.dts: memory bank1 only (0xc0000000+7GiB), includes sm8250.dtsi
- Fixed Python dependency: installed tomli for 3.9, found system Python 3.12
- Verified defconfig resolves successfully
- Updated all required git submodules (XnuPrelink, ArmCpu, ArmDTPlatform, DarwinBoot, SoftwareAES)
- Ran unixnu status: 38 patches listed, including SM8250 SMP patches and XnuPrelink patches

Next: fetch kernel sources and apply patches to verify SM8250 SMP patches work with xnu-10063.141.1


## Milestone: Kernel compiled successfully (2026-11-14 11:18)

- Kernel binary: mach.development.bcm2837 (15 MB, arm64 Mach-O)
- SM8250 SMP patches applied: native-smp-secondary, native-smp-type-clusters
- Build artifacts: unstripped kernel (20 MB), dSYM, static archive (121 MB)
- Symbol count: 68,527
- Configuration: mockfs disabled, boot-progress skipped (line mismatch)

Next: compile device tree (dagu.dtb) and generate ADT


## Milestone: UEFI firmware and boot image built (2026-11-14 12:07)

### uefi-dagu repository
- Created ../uefi-dagu from Project-Silicium/Mu-Silicium commit fb4efb37b4ac289ce83ad94c7acb73defb87955c (full tree committed).
- Board package Platforms/Xiaomi/daguPkg derived from pipaPkg (pipa = Xiaomi Pad 6, same SM8250-AC): new GUID, SMBIOS Pad 5 Pro 12.4 / dagu / 22081281AC, frame buffer 1600x2560, Binaries/dagu INF paths.
- Resources/Configs/dagu.toml: FD base 0x9FC00000, size 0x300000 (also free in dagu's stock tree).
- Resources/DTBs/dagu.dtb = tablet's own /sys/firmware/fdt (939166 bytes, sha256 11debe3b...9784).
- Submodules pinned from upstream gitlinks: Binaries 9f4dbfd (sparse pipa), Common/Mu 566cf5c, Common/Mu_OEM_Sample 9292f92, Silicium-ACPI 8c4cdc4.
- ACPI: copied Silicium-ACPI/Platforms/Xiaomi/pipa to dagu (precompiled Kona tables; XNU uses the ADT, so ACPI is not load-bearing yet).
- BootShim.S patched: image_size = (_Payload - _Head) + FD_SIZE, because UniXNU bootimg requires the header to describe shim plus FD.

### Known deviation: Qualcomm binaries
Device-Binaries has no dagu directory. scripts/prepare-dagu-firmware.py copies Binaries/pipa to Binaries/dagu so the daguPkg INFs resolve. UFS/display/PMIC/USB drivers are therefore pipa's SM8250 builds. Replace with dagu-extracted drivers when available.

### Host environment fixes (macOS 14.5, no Homebrew)
- Python 3.12 at /Library/Frameworks/Python.framework/Versions/3.12; ~/bin/python3 wrapper so build scripts get tomllib.
- cmake 4.4.4 via pip; dtc 1.6.1 built from source (make NO_PYTHON=1 NO_YAML=1); mtools 4.0.43 built from source.
- lld/lld-link, llvm-objcopy, llvm-nm via micromamba (conda-forge lld + llvm-tools), plus conda-forge bash 5 because BaseTools wrappers use ${BASH_SOURCE[-1]} (macOS bash 3.2 fails).
- edk2 (Mu_Basecore) submodules initialized: Brotli (BaseTools and MdeModulePkg), libfdt, mipisyst, oniguruma, libspdm, cmocka, googletest, subhook.
- BaseTools C tools rebuilt completely so LzmaCompress, TianoCompress and BrotliCompress exist.
- board.toml defines ENABLE_SECUREBOOT = "0": SiliciumPkg evaluates "#if ENABLE_SECUREBOOT == 1" and an empty define is a preprocessor error.

### Artifacts
- Firmware: uefi-dagu/Build/daguPkg/DEBUG_CLANGPDB/FV/SILICIUM_UEFI.fd, 3145728 bytes.
- Payload: out/.../payload/payload.img 201326592 bytes.
- Kernel: out/.../kernel/kernel.macho 53776384 bytes.
- Boot image: out/.../boot/boot.img 203444224 bytes, image_sha256 bdb09df4de467d233b79c4a83cfff3e88da26e627c2c177d00fe762444e57aab.
- Firmware-only test image: boot-fw-only.img 2117632 bytes.

### Not yet done on this path
- Trust cache bundle and Data ramdisk seed: payload currently has none, so the menu will list no bootable entry.
- userdata images: not built.
- First boot on hardware: not attempted.


## First boot attempts (2026-11-14 12:20-12:35)

### Attempt 1: firmware-only image (DEBUG), fastboot boot
- fastboot accepted the image: "Sending boot.img OKAY", "Booting OKAY". No partition written.
- Device reset back to Android; ro.boot.bootreason=bootloader, Android uptime confirms the reset.
- Screen: firmware debug log scrolled, no menu UI, then reset.

### Attempt 2: full image with payload (DEBUG), fastboot boot
- Same path; screen photograph shows DXE drivers loading: NpaDxe, PdcDxe, VcsDxe, ClockDxe, SPMI, ShmBridge, Scal, TLMM, PmicDxe, SdccDxe, then:
  - "AllocatePoolPages: failed to allocate 30 pages" (twice)
  - "ASSERT_EFI_ERROR (Status = Out of Resources)"
  - "ASSERT UncachedMemoryAllocationLib.c +389: !EFI_ERROR (Status)"
  - assert raised while dispatching TzDxe.efi
- Root causes identified:
  1. The daguPkg DSC/FDF copied from pipa lacked the required UniXNU integration: UniXNU application, UniXNUDxe, UniXNURamDiskDxe and DarwinBoot were not in the firmware volume, so no menu could appear.
  2. DEBUG build: the TzDxe assert is fatal in DEBUG; release builds compile ASSERT out.
- Fix applied: added those four modules plus UniXNULib and PcdUniXNUDeviceModel="dagu"; built the RELEASE target.

### Next: manual boot test (user-controlled)
- Image: boot-release.img, 203366400 bytes, sha256 48ff78e663b9564a908c9ae85e303aa54b5699b2a502feadbbe8dec837089230
- Payload menu timeout raised to 30 s so the menu stays visible for a photograph.


## Digital firmware log capture (2026-11-14 13:16)

Problem: firmware output only reached the framebuffer, several pages long, impractical to photograph.

Approach: board-owned debug logging that needs no menu and no serial port.
- package/DaguPkg: device kit (mapped into the tree as kits/dagu).
  - Library/DaguDebugLib: DebugLib instance adapted from MdePkg BaseDebugLibSerialPort. It still writes to SerialPortWrite (the framebuffer console) and appends the same text to a 1 MiB reserved RAM buffer at PcdDaguLogBufferBase (0x9E400000, declared as a Reserved region in MemoryMapLib).
  - Driver/DaguLogDxe: every 500 ms rewrites \\DAGU.LOG on every writable SimpleFileSystem with the buffer contents. Depex on gEfiSimpleFileSystemProtocolGuid.
- The tablet's logfs partition (8 MiB, sda13) is formatted FAT16 from Android so the firmware FAT driver can mount it; the original 8 MiB content was saved as inputs/logfs.bin before overwriting and can be written back with dd.
- Recovery of a crashed boot: reboot to Android, dd /dev/block/by-name/logfs, pull, then mdir/mcopy with mtools to read DAGU.LOG.

Scope of the change: one DebugLib override, one driver, one reserved memory region, one PCD pair, and a FAT16 volume in the existing logfs partition. No other driver, memory region or boot path was touched.


## Firmware log capture works; DXE heap fix confirmed (2026-11-14 13:30)

- The DaguDebugLib + DaguLogDxe path works: after the test boot, logfs (FAT16) contained DAGU.LOG, 10352 bytes, with the whole firmware log.
- Evidence saved as dagu-measured/DAGU-heap141.log.
- The 141 MiB DXE heap fixed the earlier failure: TzDxe.efi loads and no ASSERT Out of Resources appears. DxeCore now reports one conventional region 0x92F00000-0x9BBFFFFF.
- Firmware reaches BDS: every driver loads, RamManagerDxe maps RAM ranges, Smbios and ACPI tables install, Fat installs twice (payload volume and the logfs partition), BDS prints "[Bds]Booting Internal Storage", then the firmware hangs because the firmware volume has no boot option: the UniXNU application was still reverted at that point.
- Non-fatal errors kept for later: SPSSDxe start failed with Load Error; AcpiPlatform start failed (00000001); PlatformUpdateSmBiosType17 could not read DDR speeds.
- Next single change: add the documented UniXNU integration (menu application, UniXNUDxe registrar, UniXNURamDiskDxe payload volume, DarwinBoot loader). The firmware keeps DEBUG and the log capture, so a further stall is readable from logfs.


## Milestone summary

The menu milestone and the full file/pitfall inventory now live in
docs/archive/MILESTONE-2026-11-14-MENU.md. Keep that file updated at each milestone; this
log stays the chronological record.


## Entry probe on dagu (2026-11-14 evening)

The XNU entry probe from UniXNU targets the reference kernel layout: its code caves sit
right after the entry point. This board's kernel links elsewhere, so the probe stopped
with "Padding at 0xfffffff0073fe500 is not empty".

* A free zero run inside __TEXT_EXEC was located at 0xFFFFFFF0073F92D8 (0xD29 bytes).
* (removed 2026-11-21) the entry probe tool used to accept UNIXNU_PROBE_CAVE_BASE; the variable still names the cave base the payload uses
  to use a cave from the actual kernel layout (local edit, not upstream).
* board.toml [payload] entry_probe_reset_delay = 6 enables the probe: blue bar = kernel
  entry with the MMU off, magenta bar = just before the MMU is enabled, reset about six
  seconds after the MMU is on.
* panic_screen stays off: its padding cave is occupied in this kernel build.


## Kernel bisect result: PE_create_console (2026-11-14 night)

Entry probe bisect along _arm_init, one reset point per build:

| Reset after | Result | Conclusion |
| --- | --- | --- |
| MMU enable + 6 s | reset | kernel entry, early init and MMU enable all succeed |
| _arm_vm_init | reset | virtual memory bootstrap returns |
| _PE_init_platform (call 2) | hang | stuck inside the platform init called with vm_initialized=TRUE |
| _pe_arm_init_interrupts | hang | stuck in interrupt/timer init |
| _kernel_startup_initialize_upto | reset (after ~6 s) | startup subsystem init returns |
| _PE_create_console | hang | PE_create_console() never returns |

Root cause in vc_initialize() (osfmk/console/video_console.c):

    newVideoVirt = boot_vinfo->v_baseAddr;
    makeMapping  = (kernel_map == VM_MAP_NULL) || (0 != (1 & newVideoVirt));

arm_vm_init has already created kernel_map, and DarwinBoot handed XNU the raw
physical frame buffer 0x9C000000 whose low bit is clear. makeMapping therefore
stayed FALSE, the kernel took the physical address as a kernel virtual address
and faulted on the first write.

Fix: DarwinBoot sets the low bit in the boot_args copy only (drivers/DarwinBoot,
local edit of the submodule, not upstream):

    Args->Video[0] |= 1;

The kernel then keeps v_physaddr = 0x9C000000 & ~3 and maps the frame buffer
through ml_io_map_unmappable(), which is what vc_initialize does for every Apple
board. The local Video array keeps the raw address so the green handoff bar and
the diagnostic text still paint.

Expected side benefit: once the video console is up, kernel printf output and a
panic message can reach the panel, which this tablet needs because it has no
serial console.


## Correction: the framebuffer physical bit was the wrong tool (2026-11-14 21:45)

The previous attempt set the low bit of boot_args.Video[0] in DarwinBoot so that
vc_initialize() would take its mapping branch. That broke the kernel entry: the
entry probe reads v_baseAddr and stores the bar with aligned 8-byte writes

    ldr x1, [x0, #0x28]     ; v_baseAddr = 0x9C000001 after the bit
    stp w6, w6, [x1], #8    ; unaligned 8-byte store with the MMU off

so the first instruction after the branch to the cave faulted. The screen showed
the green handoff bar only, with no blue or magenta bar, which is exactly the
signature of "the probe never ran".

DarwinBoot is back to the plain physical address. The kernel side now owns the
decision, in a device patch: patches/xnu/dagu-video-physical.patch makes
vc_initialize() map the frame buffer unconditionally. kernel_map == VM_MAP_NULL
already implied a mapping, so the only behaviour that changes is the case this
board hits: an already-initialised kernel map plus a physical address.

Expected: three bars again, then a reset about six seconds after the MMU is on if
PE_create_console() returns, and kernel printf output on the panel once the video
console exists.


## Back to the three-bar baseline (2026-11-14 22:00)

Reverted the board files to f80855d and removed patches/xnu/dagu-video-physical.patch,
then rebuilt everything from scratch: kernel work tree, build directory and the whole
RELEASE_CLANGPDB firmware output were deleted first, so no cached artefact could leak
into the image.

State of this build:
- device repository: board.toml and patches/xnu/series as of f80855d
  (entry_probe_reset_delay = 6, no reset_after, no device XNU patch)
- firmware: rebuilt 21:52 from a clean Build directory, DarwinBoot without the low bit
- kernel: full rebuild 21:59, patch list without dagu-video-physical.patch
- image: boot-base.img, 203370496 bytes,
  sha256 6cd237bcdcf8f2265cd89a8785d13fd407ad419989dcbe64d5e091f6aa41b153

Lessons recorded for the rest of the bring-up:
1. A change to DarwinBoot or any DXE driver needs "build firmware"; a change to the
   kernel patch series needs "build kernel" then "build prelink". Rebuilding only the
   payload silently keeps the old code in the image.
2. Deleting out/<device>/.../tree/.cache/xnu-work forces a fresh source download.
   prepare-xnu-source.py can fail with an SSL handshake timeout; retrying the kernel
   step is enough, it succeeded on the second attempt.
3. Always compare the artefact timestamps (SILICIUM_UEFI.fd, DarwinBoot.obj,
   mach.development...) before trusting a test result.


## First trustworthy test of the video patch (2026-11-14 22:17)

Why the earlier attempts proved nothing:
- boot-vf.img changed DarwinBoot but only rebuilt the payload, so the firmware still
  had the old driver.
- boot-vf2.img rebuilt the firmware with "Args->Video[0] |= 1", which broke the entry
  probe's aligned 8-byte stores and left only the green bar.
- boot-vp.img reverted that bit but its script never ran "build firmware", so the image
  carried the old firmware plus the new kernel. The patch was never exercised.
- boot-vid1.img rebuilt the kernel but the kernel step failed on the Apple header
  download and prelink silently reused the previous object.

This build is controlled:
- firmware untouched (21:52 clean baseline, DarwinBoot without the low bit)
- kernel rebuilt with patches/xnu/dagu-video-physical.patch (makeMapping = TRUE
  confirmed at video_console.c:2850 before compiling)
- entry probe stage 4 after _PE_create_console, so a reset means the call returned
- image: boot-vid2.img, sha256 85e9ec9567e9f512d7e4facee012289d1d387f890fd186c3ae9e18901f4db116

Build rule that caught the bad cases: after every kernel change, check that
prepare-xnu-source.py succeeded, that video_console.c holds the expected edit, and that
kernel.macho is newer than the kernel object. prepare-xnu-source.py fails often on the
SSL handshake; retrying the kernel step is enough and it succeeded on attempt 2.


## Root cause of the PE_create_console hang: the Apple pram address (2026-11-14 22:47)

Disassembly of PE_create_console (0xfffffff00796d474) shows check_for_panic_log inlined as
its first action:

    mov w0, #0x3c0fc000     ; PLATFORM_PANIC_LOG_PADDR
    mov w1, #0x4000
    bl  _ml_io_map_wcomb
    ldr w8, [x0]            ; first word of the mapped region

PLATFORM_PANIC_LOG_PADDR is defined in pexpert/pexpert/arm64/BCM2837.h, the Raspberry Pi
machine header this port builds with: 0x3c0fc000 is an Apple pram address that does not
exist on dagu, where RAM starts at 0x80000000. check_for_panic_log therefore mapped an
absent physical page and dereferenced it, stopping the boot inside PE_create_console
before the video console was ever set up.

patches/xnu/native-dt-panic-region.patch already provides the switch:

    #if defined(PLATFORM_PANIC_LOG_PADDR) && !(defined(XNU_DT_PANIC_REGION) && XNU_DT_PANIC_REGION)

With CONFIG_XNU_DT_PANIC_REGION=y the function takes the device tree branch, and the ADT
this board gets has no pram node, so it returns without mapping anything. The patch also
adds size, overflow, zero-address and mapping-failure checks to that branch.

Probe bisect that led here (all points verified in the disassembly):
- reset before PE_create_console in _arm_init: fires, so the earlier kprintf is fine
- reset before ml_io_map_unmappable in _initialize_screen: never fires
- hence the stop is between entering PE_create_console and calling initialize_screen,
  which is check_for_panic_log.

Image: boot-panicfix.img, sha256 055c9ea7bbc8ba0af21155b36ba2f5bdcdf4721f34149fb8aecf9d848a7bd2bc
(firmware untouched at 21:52, kernel rebuilt 22:46).


## Milestone: arm_init completes; kernel_bootstrap reached (2026-11-14 23:00)

After the device tree panic region fix the boot walks straight through the rest of arm_init:

| Point | Result |
| --- | --- |
| PE_create_console | passes (was the hang) |
| PE_init_platform(TRUE) after call 2 | passes |
| machine_startup call site | reached (immediate reset from the probe) |

The stop was never in the platform code: PE_create_console runs before PE_init_printf and
PE_init_platform in arm_init, so every earlier bisect point reported "hung" simply because
execution never got that far.

Next stage is kernel_bootstrap. Its first action is printf("%s\n", version), which now goes
through PE_putc set by PE_init_printf, then scale_setup, then vm_mem_bootstrap.


## Milestone: kernel bootstrap reaches bsd_init (2026-11-14 23:25)

The entry probe walked the whole kernel bootstrap. Every point below returned:

arm_init:            arm_vm_init, kernel_startup_initialize_upto, PE_create_console,
                     PE_init_platform(TRUE), machine_startup
kernel_bootstrap:    printf(version), scale_setup, vm_mem_bootstrap, console_init,
                     stackshot_init, sched_init, mac_policy_init, PMAP_ACTIVATE_KERNEL,
                     mapping_free_prime, machine_init, clock_init, task_init,
                     thread_init, workq_init, exception_init, kernel_thread_create,
                     load_context
kernel_bootstrap_thread: idle_thread_create, sched_startup, PE_init_iokit,
                     initialize_screen(kPEAcquireScreen), ..., bsd_init (reached)

Two fixes carried the boot through:

1. CONFIG_XNU_DT_PANIC_REGION=y. check_for_panic_log() mapped the BCM2837 machine
   header's PLATFORM_PANIC_LOG_PADDR 0x3c0fc000, an Apple pram address absent on this
   board, and faulted inside PE_create_console(). With the device tree region selected
   the ADT has no pram node, so the function returns.
2. patches/xnu/dagu-video-physical.patch (makeMapping = TRUE). Kept for the frame
   buffer path; it was not the cause of the earlier hang but is the correct behaviour
   for a board that always receives a physical address.

Kernel console output: RELEASE builds leave disable_kprintf_output = true, so kprintf
prints nothing on this target. panic() output is separate and is what to watch from
here on.

Next stage is BSD: bsd_init() mounts the root volume, and the payload currently has no
trust cache, no Data seed and no userdata image, so a panic at mount is expected.


## Confirmed: the boot stops waiting for the root volume (2026-11-14 23:40)

Probe before vfs_mountroot in bsd_init fired, so every BSD layer step before the root
mount completes. The panel then holds the menu with the three bars left over from the
entry probe, and the device cycles back into the image after the reset.

That is the expected wall: payload.json still reports trust_cache_sha256 null and no Data
seed, and no userdata image has ever been built or flashed. bsd_init retries the root
mount and sleeps, which is why there is no panic text.

Next step is the root file system, all three parts:
- ./unixnu build userdata   (OS and SystemOS volumes from the iPadOS 17.7.11 IPSW)
- trust cache extracted from the same IPSW
- Data ramdisk seed

Then fastboot flash userdata, which writes the 106.7 GiB partition for the first time.

## Root file system prepared; kernel output made visible (2026-11-15 00:25)

### Step 1: kernel output

Three separate gates kept the kernel silent, all now handled by
patches/xnu/dagu-kprintf-release.patch:

1. pe_kprintf.c clears disable_kprintf_output only under DEBUG or DEVELOPMENT; this port
   builds RELEASE. Cleared unconditionally now (disable_serial_output too, which also gates
   unbuffered panic output).
2. vc_initialize() calls gc_enable(FALSE) for kPEAcquireScreen, and that sets
   disableConsoleOutput back to TRUE so the boot progress image can own the screen. The
   patch turns text output back on right after that call.
3. bsd_init.c hard-codes DEBUG_BSDINIT 0, so bsd_init_kprintf() is an empty macro. Set to 1
   so the "calling vfsinit" style lines are compiled in.

### Step 3: root file system

| Part | Result |
| --- | --- |
| userdata image | out/.../userdata/userdata-root.img, 9,382,658,048 bytes (8.74 GiB), built from the IPSW OS (4918 MiB) and Cryptex1,SystemOS (3150 MiB) volumes |
| trust cache | bundled with scripts/bundle-ipsw-trust.py from StaticTrustCache (58 KiB) and Cryptex1,SystemTrustCache (1.8 KiB) -> trust.bundle, 61356 bytes, modules at offsets [2478, 76] |
| Data seed | not required: the kernel config has no XNU_OWNER_DATA_MOUNT |

board.toml gained the [userdata] geometry measured from the tablet GPT:
first_lba 0x290000, last_lba 0x1D3AFFA, lba_bytes 4096.

> **Superseded 2026-11-16.** That geometry described the unsplit tablet. After the dual-boot
> split `[userdata]` carries the unixnu partition instead: `first_lba 0x113AF00`,
> `last_lba 0x1D3AEFF`, `lba_bytes 4096` (48 GiB). The image size above is unchanged and still
> fits. See `MILESTONE-2026-11-16-UFS-DUALBOOT.md`.

payload.json now reports trust_cache_sha256
7416ca4f8377146626bb284e2133c76bee6cb4e3ee0af5d648b186235a7323a7.

### Artefacts

| File | Size | sha256 |
| --- | --- | --- |
| boot-full.img (kernel with output + payload with trust cache) | 203370496 | 63a7f4d8760b163b0befd9ea77267e176c992418586d64cf1cd418acc6047940 |
| userdata-root.img | 9382658048 | transferred to the Windows host for flashing |

### Step 4 is the only destructive one

fastboot flash userdata writes the 106.7 GiB partition and erases its current contents.
It waits for explicit approval.

## Documentation layout (2026-11-15)

There is now a single _work/index.md that always describes the current state.
Dated STATUS-* files were retired: the 2026-11-14 one is superseded because its
conclusions came from probe bars and reset timings before the kernel could print.
History stays in this PORTING-LOG, newest last.

## boot.img shrunk to fit slot b (2026-11-15 02:56)

payload.size_mib went from 192 to 124, so the boot image now fits a boot slot with
room to spare:

| Item | Bytes |
| --- | --- |
| payload.img | 130,023,424 (124 MiB); contents use 53,949,540, 75,042,816 free |
| boot-128.img | 132,067,328 (125.9 MiB) |
| boot_b partition | 201,326,592 (192 MiB), so 69,259,264 spare |

Nothing was removed from the payload: kernel.macho 53,874,688 bytes, trust cache 61,356,
ADT 13,496, unixnu.toml 331.

### Slot comparison (measured on the tablet)

| Target | sha256 of the first 128 MiB |
| --- | --- |
| firmware images/boot.img | e8b4b6c5662ce9ff962fca0b865c88974b58ebc97799cd5e537739aace411b41 |
| device boot_b | e8b4b6c5662ce9ff962fca0b865c88974b58ebc97799cd5e537739aace411b41 (matches: untouched factory image) |
| device boot_a | 281bcef48243a9f81e269e428412d63a9d784d300a9deb19f38742ae9ee7a9ee (Magisk patched) |

The firmware package boot.img is 134,217,728 bytes while the partition is 201,326,592, so
the comparison uses the first 128 MiB of each slot.

flash_all.bat in the MIUI package does not touch the partition table: it only erases
boot_ab, metadata and imagefv_ab. Changing the GPT therefore would not be undone by
reflashing the factory package, which is why sharing the existing userdata partition
(through a UniXNU root window at an offset) is the safer dual-boot shape.

Artifact: boot-128.img, 132,067,328 bytes,
sha256 10b516e33070cfe39a18a93c3cb3895f768224e5d38c9f122a44cc5e6e445662.

## Advanced Logger QR export: attempted, reverted (2026-11-15 03:35)

Goal: enable Tools -> Advanced Logger in the UniXNU menu so the firmware log can be
scanned as QR codes, removing the adb step from log collection.

### What is already in the tree

| Piece | Location |
| --- | --- |
| QR renderer plugin | UniXNU/package/UniXNUPkg/Driver/AdvancedLogDxe |
| Log producer | uefi-dagu/Common/Mu/AdvLoggerPkg |
| QR encoder | uefi-dagu/Common/Mu/MsGraphicsPkg/Library/QrEncoderLib |

### Wiring attempted

- dagu.dsc: AdvancedLoggerLib (Dxe + DxeCore), AdvancedLoggerAccessLib, QrEncoderLib,
  PcdAdvancedLoggerPages 16, AdvancedLogDxe component.
- dagu.fdf: the AdvancedLogDxe INF inside [FV.FvMain].
- DaguDebugLib: call AdvancedLoggerWrite next to SerialPortWrite, so the FAT log and the
  Advanced Logger buffer are both fed.
- board.toml: tools = true.

### Obstacles hit, in order

| Error | Cause |
| --- | --- |
| expected [FD.] near line 77 | the INF was appended after !include Common.fdf.inc, which ends in [Rule.*] sections; it must sit inside [FV.FvMain] |
| Module type SEC not supported by AdvancedLoggerLib/Dxe | DaguDebugLib now links the Dxe library, and SEC/PEI cannot consume it; need Null DebugLib for early stages |
| Module type DXE_RUNTIME_DRIVER not supported | same reason; RuntimeDxe needs its own mapping |
| Library/AdvancedLoggerLib.h not found | AutoGen emits -I$(WORKSPACE)/Common/Mu/AdvLoggerPkg/Include for packages found through PACKAGES_PATH, but the header still did not resolve; adding AdvLoggerPkg.dec to the INF [Packages] and a [BuildOptions] include flag did not fix it |

The last one is the blocker: the DaguDebugLib module builds with include paths that do not
reach AdvLoggerPkg headers in this checkout, and the attempts above did not change that.

### State after revert

- uefi-dagu and UniXNU-dagu are clean; dagu.dsc, dagu.fdf, DaguDebugLib and board.toml are back.
- The firmware remains the working 21:52 RELEASE build.
- boot-128.img and boot-dbg.img (both 132067328 bytes) are unaffected.
- The payload keeps debug=0x14e and kextlog=0xfff (commit e4298d7).

### If this is picked up again

Budget a full session and try in this order: first make one trivial consumer of
AdvLoggerPkg compile (a test DXE driver that only includes the header), so the include-path
question is answered without the DebugLib entanglement. Only then wire DaguDebugLib, and
keep the FAT log path working in parallel. The logfs channel already covers firmware logs,
so this remains an optimisation rather than a blocker.

## QR export settled on the reliable profile (2026-11-15 08:35)

The fast (1320/1700) and turbo (2921) profiles were implemented and did work, but the
larger symbols read back inconsistently on the panel. The export is back to the
systematic 720-byte profile and the LT fountain encoder was removed:

- ONESEND_BLOCK_RELIABLE 720, profile byte 0, no fountain code.
- mBlockLength is a fixed 720; the three larger profiles are gone.
- Frame cadence stays aligned with OneSend: 1000/500/250/180/125 ms, default 250.

Two fixes from the earlier work are kept because they addressed real defects:

| Fix | Symptom it removes |
| --- | --- |
| Back buffer cached in a static, allocated once | A second visit to Tools -> Advanced Logger could not get the same 11 MB block back and appeared to hang |
| Transcript budget 1 MiB | The ring holds 8 MiB; formatting all of it on a second visit took long enough to look like a hang |

What remains from the protocol investigation, kept in QR-LOG.md: only four block lengths
are legal, the profile byte in the header must match, and the QR region must use the full
panel height because the symbol is square.

## Kernel console scroll fixed; UFS nodes broke the boot (2026-11-15 10:00)

### The console printed but never scrolled

The earlier visibility patch did this:

~~~c
gc_enable( !graphics_now );    /* graphics_now is true, so this is gc_enable(FALSE) */
disableConsoleOutput = FALSE;
gc_enabled = TRUE;             /* set by hand */
~~~

`gc_enable(FALSE)` frees the character ring and sets `gc_buffer_size = 0`. Painting
worked because `gc_enabled` had been forced true, but the very first statement of
`gc_scroll_up()` is `if (!gc_buffer_size) return;`, so every new line overwrote the
previous one and the panel only ever showed the last line.

Fixed by calling `gc_enable(TRUE)` instead of flipping the flag: that allocates the ring,
sets `gc_buffer_size` and enables the console. Scroll, and therefore the whole log, works.

### Adding the UFS nodes to the board DTS killed the boot

With `&ufs { status = "okay"; ... }` and `&ufsphy { status = "okay"; ... }` in
`dts/dagu.dts`, the boot shows the DarwinBoot green bar and then freezes: no kernel log at
all. Removing those nodes restores the normal kernel log immediately, so the device tree is
the trigger, not the kernel patch or the log buffer size.

Not yet isolated which property does it. Candidates, in order of suspicion:

1. `phys = <&ufsphy>` plus `#phy-cells` creates a provider/client link that IOKit may act on.
2. `interrupts = <0 0x109 4 0>` makes the platform expert try to install GIC SPI 265.
3. `status = "okay"` alone turns a previously disabled node into one the expert enumerates.

Until that is understood, the UFS work continues **without** device tree changes: ShengUfs
addresses the controller through compiled-in constants, so the board DTS does not need the
nodes at all.

State of the tree after this session:

| Item | State |
| --- | --- |
| `dts/dagu.dts` | reverted to the memory-only original (`fe0bc83`) |
| log buffer | 1 MiB, the original size |
| kernel console scroll | fixed (`6195adc`) |
| UFS probe in DaguLogDxe | present, read-only, reports the controller as ready |

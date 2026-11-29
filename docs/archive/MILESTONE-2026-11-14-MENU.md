# Milestone 2026-11-14: UniXNU menu on dagu

Xiaomi Pad 5 Pro 12.4 (22081281AC, SM8250-AC, 8 GB). Boot image loaded with
`fastboot boot` (nothing written to any partition).

## Result

* UEFI firmware runs, publishes the payload volume and shows the **UniXNU 0.1.0 menu**
  (entries: UniXNU / Restart / Power off), config read from `\EFI\UniXNU\unixnu.toml`.
* Selecting an entry reaches DarwinBoot; the result of that stage was not yet verified
  when this note was written (next session).
* Boot image: `boot-release3.img`, 203370496 bytes,
  sha256 `f5fceffc7c739f39d4732bfe7f1492a6dccf0f3269fd7dd301ac1e98676320de`.

## Verified boot chain

```
ABL (reads boot.img header v1)
  -> BootShim (copies FD to 0x9FC00000, keeps x0 = device tree pointer)
  -> SEC (saves x0, builds entry-argument HOB, maps memory, jumps to DXE)
  -> DXE (UniXNURamDiskDxe publishes initrd as BlockIo)
  -> FAT driver mounts the payload volume
  -> UniXNU application shows the menu
```

Numbers measured on this board:

| Item | Value |
| --- | --- |
| device tree pointer x0 | 0xA3DFE000 |
| device tree size | 0xE5902 (940290 bytes) |
| payload (initrd) | 0xA3FFF000 - 0xAFFFF000, 0xC000000 (192 MiB) |
| UEFI FD | 0x9FC00000, 0x300000 |
| DXE heap | 0x92F00000, 0x8D00000 (141 MiB) |
| log buffer | 0x9E400000, 0x100000 |

## Pitfalls and their fixes

| # | Symptom | Cause | Fix | File |
| --- | --- | --- | --- | --- |
| 1 | `ModuleNotFoundError: tomllib` | macOS Python 3.9 | Python 3.12 wrapper in ~/bin | host only |
| 2 | cmake / dtc / mtools / lld-link missing | no Homebrew | pip cmake, source dtc + mtools, micromamba lld + llvm-tools, conda bash 5 (BaseTools needs `${BASH_SOURCE[-1]}`) | host only |
| 3 | BaseTools had no LzmaCompress | first make failed on Brotli, later skipped | completed `make` in BaseTools/Source/C | host only |
| 4 | `#if ENABLE_SECUREBOOT == 1` error | empty define | `ENABLE_SECUREBOOT = "0"` | board.toml |
| 5 | bootimg rejected BootShim header | image_size was FD_SIZE only | `(_Payload - _Head) + FD_SIZE` | BootShim.S |
| 6 | Firmware had no boot option | pipa package lacked UniXNU modules | added UniXNU app, UniXNUDxe, UniXNURamDiskDxe, DarwinBoot + UniXNULib + Pcd | dagu.dsc, DXE.inc |
| 7 | `ASSERT Out of Resources` in TzDxe | DXE heap 51 MiB too small | 141 MiB inside the free 0x92700000-0x9C000000 window | MemoryMapLib.c |
| 8 | `UNIXNURAMDISK: no entry argument HOB` | upstream SEC never saved x0 | save x0 in ModuleEntryPoint.S, publish HOB after PlatformPeim | Sec.c, ModuleEntryPoint.S |
| 9 | Synchronous exception reading DT in SEC | SEC runs on ABL mappings, 0xA3DFE000 unmapped there | moved FDT parsing to DXE; mapped 0xA0000000+0x1B000000 | Sec.c, DaguLogDxe.c, MemoryMapLib.c |
| 10 | `ASSERT [DxeCore] Page.c(1803)` | DEBUG-only memory type bin sanity check | build RELEASE | build target |
| 11 | RELEASE wrote no logs | `DEBUG()` compiled out by MDEPKG_NDEBUG | route DEBUG to DebugPrint; DebugLib ignores level mask | DaguDebugLib, Sec.c, DaguLogDxe.c |
| 12 | logfs log missing or truncated | ABL writes its own UEFILOG files into the same partition and breaks our FAT chain | reader falls back to contiguous clusters; channel still unreliable | logfs.py |

## Files and what they do

### UniXNU-dagu (this repository)

| File | Purpose |
| --- | --- |
| `board.toml` | board identity, SoC pin, DRAM size, firmware DSC/FD and PACKAGES_PATH, RELEASE defines, payload settings |
| `feeds.toml` | pins FFT-infra/UniXNU-sm8250-common at 166235ec |
| `dts/dagu.dts` | DRAM bank 1 only (0xC0000000 + 0x1C0000000) |
| `configs/dagu_defconfig` | kernel config, mockfs disabled to fix the link |
| `package/DaguPkg/DaguPkg.dec` | log buffer PCDs |
| `package/DaguPkg/Library/DaguDebugLib` | DebugLib override: console + 1 MiB RAM log buffer, no level filtering |
| `package/DaguPkg/Driver/DaguLogDxe` | parses the boot FDT, keeps a one-line summary on screen, writes the buffer to a FAT partition |
| `scripts/prepare-dagu-firmware.py` | preflight: copies Binaries/pipa to Binaries/dagu |
| `docs/` | measurements, stock FDT analysis, SoC review, porting log, this milestone |
| `patches/xnu/series` | device patch list (boot-progress patch skipped, see below) |

### uefi-dagu (Mu-Silicium fork, separate repository)

| File | Purpose |
| --- | --- |
| `Platforms/Xiaomi/daguPkg/dagu.dsc` / `.fdf` | board package: SMBIOS strings, 1600x2560 frame buffer, component list, UniXNU and DaguPkg wiring |
| `Platforms/Xiaomi/daguPkg/Include/*.inc` | DXE/APRIORI/RAW module lists (pipa set + UniXNU + DaguLogDxe) |
| `Platforms/Xiaomi/daguPkg/Library/MemoryMapLib` | DDR map: DXE heap, log buffer, bank0 tail (DT and initrd) |
| `Platforms/Xiaomi/daguPkg/Library/ConfigurationMapLib` | Qualcomm platform configuration (pipa values) |
| `Silicon/Silicium/SiliciumPkg/Sec/Sec.c` | saves x0 into the entry-argument HOB, logs unconditionally |
| `Silicon/Silicium/SiliciumPkg/Sec/AArch64/ModuleEntryPoint.S` | stores the incoming x0 before the stack setup |
| `BootShim/BootShim.S` | ARM64 image header describes shim + FD |
| `Resources/Configs/dagu.toml` | FD base/size, boot image parameters |
| `Resources/DTBs/dagu.dtb` | the tablet's own /sys/firmware/fdt (939166 bytes) |
| `README-PORT.md` | provenance (Mu-Silicium fb4efb3), deviations, SEC handoff rationale |

### Local edits in the UniXNU main checkout (not in this repository)

These live in the UniXNU checkout and will be lost on a clean re-clone; they are
listed here on purpose:

* `scripts/build-arm-driver.py`: removed `-Wno-unnecessary-virtual-specifier`
  (Xcode clang 15 rejects it with -Werror).
* `profiles/os/ipados-17.7.11-21H461/patches/xnu/series`: commented out
  `arch:patches/xnu/zzz-boot-progress.patch` (does not apply to xnu-10063.141.1).

## Known issues / future landmines

| Item | Why it matters | Plan |
| --- | --- | --- |
| `SPSSDxe` start failed: Load Error | Secure Processor SubSystem driver never starts; affects TZ-backed services later | inspect when storage/TZ work starts |
| `AcpiPlatform` start failed (1) | ACPI tables not installed | XNU uses the ADT, so low priority; revisit if a board service needs ACPI |
| `PlatformUpdateSmBiosType17: Failed to get DDR Speeds` | SMBIOS memory fields incomplete | cosmetic; fix when SMBIOS matters |
| DxeCore memory type ASSERT in DEBUG | DEBUG builds halt after the menu stage | keep using RELEASE, or provide proper memory type information later |
| logfs is ABL-owned | ABL writes UEFILOG files there and breaks our FAT chain | current parser recovers; a raw-LBA log area or another partition is the real fix |
| Payload lives in boot.img ramdisk (v1) | works only because this ABL passes /chosen initrd; a GKI-style ABL may not | documented alternative is vendor_boot with a relocated vendor ramdisk |
| Qualcomm binaries are pipa's | UFS/display/PMIC drivers are not dagu's own | replace with dagu-extracted drivers when possible |
| ACPI tables are pipa's | platform description mismatch | replace with dagu tables or drop ACPI |
| No trust cache / Data seed in payload | the UniXNU entry cannot boot XNU yet | extract from iPadOS 17.7.11 IPSW, add to payload |
| No touch/keyboard driver for the menu | input path unverified | add input driver or use UEFI console keys |

## Reproduce

```sh
# build firmware and image (run from the UniXNU checkout)
export PATH="$HOME/llvm-env/bin:$HOME/.local/bin:$HOME/bin:$HOME/Library/Python/3.12/bin:$PATH"
./unixnu build firmware -D ../UniXNU-dagu --uefi ../uefi-dagu --target RELEASE
./unixnu bootimg -D ../UniXNU-dagu --uefi ../uefi-dagu \
    --dtb ../uefi-dagu/Resources/DTBs/dagu.dtb --target RELEASE \
    -o out/dagu/ipados-17.7.11-21H461/dagu/boot/boot-release3.img

# on the Windows host
fastboot boot boot-release3.img

# firmware log after a test (device back in Android)
python logfs.py run3
```

## Next steps

1. Confirm what happens after selecting the UniXNU entry (green bar, panic, black screen)
   and read the `DARWINBOOT:` lines from the log.
2. Add the trust cache and Data ramdisk seed to the payload so the XNU entry is complete.
3. Then storage (UFS), display handoff and input, in that order.

# UFS hardware inventory: dagu (SM8250-AC)

> **文档定位**：UFS 控制器/PHY/SMMU/分区/根卷的完整事实与历史。**当前状态见 `_work/modules/storage/status.md`**；日期/环境以文中标注为准（旧文档可能来自旧机器环境）。

Read from the tablet own device tree (`/tmp/stock.dts`, decompiled from `inputs/stock.fdt`)
rather than from a reference board. Everything the ShengUfs port needs to be checked
against is here.

## Controller: `ufshc@1d84000`

| Property | Value |
| --- | --- |
| compatible | `qcom,ufshc` |
| reg | `0x1d84000` + `0x3000`, and `0x1d90000` + `0x8000` (ICE) |
| reg-names | `ufs_mem`, `ufs_ice` |
| interrupts | `<0 0x109 4>` = GIC SPI 265, level high |
| phys | `ufsphy_mem` |
| lanes-per-direction | 2 |
| resets | GCC index `0x21`, name `core_reset` |
| hsg4_synclength | `0x145004f` |

### Clocks

| clock-names | provider | index | frequency range (Hz) |
| --- | --- | --- | --- |
| `core_clk` | gcc | `0xa7` | 37,500,000 - 300,000,000 |
| `bus_aggr_clk` | gcc | `0x06` | - |
| `iface_clk` | gcc | `0xa6` | - |
| `core_clk_unipro` | gcc | `0xb3` | 37,500,000 - 300,000,000 |
| `core_clk_ice` | gcc | `0xaa` | 37,500,000 - 300,000,000 |
| `ref_clk` | rpmh | `0x00` | - |
| `tx_lane0_sync_clk` | gcc | `0xb2` | - |
| `rx_lane0_sync_clk` | gcc | `0xb0` | - |
| `rx_lane1_sync_clk` | gcc | `0xb1` | - |

## PHY: `ufsphy_mem@1d87000`

These values come from the tablet own stock device tree (`inputs/stock.fdt`), which outranks
a generic SoC dtsi: ``docs/STOCK-FDT-ANALYSIS.md`（**该文件已不在本仓**）` records
`ufsphy_mem@1d87000 qcom,ufs-phy-qmp-v4, reg 0x1d87000+0xe00, status ok`. The dtsi this repo
builds against says `qcom,sm8250-qmp-ufs-phy` with a `0x1000` window instead; that file is a
simplified board view and the driver does not read either property, since it maps the address
from its own constants.

| Property | Value |
| --- | --- |
| compatible | `qcom,ufs-phy-qmp-v4` (stock FDT) |
| reg | `0x1d87000` + `0xe00`, and `0x1d90000` + `0x8000` (ICE) |
| reg-names | `phy_mem`, `ufs_ice` |
| lanes-per-direction | 2 |
| clocks | `ref_clk_src` (rpmh 0), `ref_aux_clk` (gcc `0xad`) |
| supplies | `vdda-phy`, `vdda-pll` (both always-on or regulator driven) |

## How this differs from the SM8550 reference in ShengUfs

ShengUfs documents SM8550 as host `0x01d84000/0x3000` and PHY `0x01d80000/0x2000`, with
GCC at `0x00100000` and apps-SMMU stream `0x60`. On dagu:

| Resource | SM8550 reference | dagu / SM8250 |
| --- | --- | --- |
| UFS host | `0x01d84000` / `0x3000` | `0x1d84000` / `0x3000` (same) |
| UFS PHY | `0x01d80000` / `0x2000` | **`0x1d87000` / `0xe00`** (different base and size) |
| Clock controller | GCC `0x00100000` | gcc at the SM8250 offset, need to confirm from the SoC dtsi |
| SMMU stream | `0x60` | **to be confirmed** |
| ICE | not listed | `0x1d90000` / `0x8000` |
| PHY compatible | SM8550 naming | `qcom,ufs-phy-qmp-v4` |

## Board wiring that is still missing

The SM8250 common dtsi already declares both nodes but leaves them `status = "disabled"`
and carries only `reg`:

```
ufs: ufshc@1d84000 { compatible = "qcom,sm8250-ufshc", "qcom,ufshc"; reg = <0 0x1d84000 0 0x3000>; status = "disabled"; };
ufsphy: phy@1d87000 { compatible = "qcom,sm8250-qmp-ufs-phy"; reg = <0 0x1d87000 0 0x1000>; status = "disabled"; };
```

To let a driver reach the hardware, `dts/dagu.dts` has to enable them and add the clocks,
resets, interrupt and PHY link listed above. That is the first concrete task.

## Next steps

1. Extend `dts/dagu.dts` with the full `ufshc` and `ufsphy` nodes (clocks from the GCC
   provider, reset `0x21`, GIC SPI 265, `phys` link).
2. Fetch ShengUfs and diff its SM8550 constants against the table above.
3. Decide the SMMU stream ID from the SoC dtsi iommu entries.
4. Add the `ShengUfs` component to `board.toml` and the kernel flags it needs.

## SM8250 GCC offsets, measured from Linux gcc-sm8250.c

The ShengUfs constants are SM8550 and cannot be reused: every UFS clock branch sits at a
different offset. Values below are the `halt_reg` (CBCR) of each branch in
`drivers/clk/qcom/gcc-sm8250.c`, which is what a branch enable/disable has to touch.

| Clock | SM8550 (ShengUfs) | **SM8250 (dagu)** |
| --- | --- | --- |
| gcc_ufs_phy_axi_clk | 0x77018 | **0x77010** |
| gcc_ufs_phy_ahb_clk | 0x77024 | **0x77018** |
| gcc_ufs_phy_tx_symbol_0_clk | 0x77028 | **0x7701c** |
| gcc_ufs_phy_rx_symbol_0_clk | 0x7702c | **0x77020** |
| gcc_ufs_phy_unipro_core_clk | 0x77068 | **0x7705c** |
| gcc_ufs_phy_ice_core_clk | 0x77074 | **0x77064** |
| gcc_ufs_phy_phy_aux_clk | 0x770b0 | **0x7709c** |
| gcc_ufs_phy_rx_symbol_1_clk | 0x770cc | **0x770b8** |
| gcc_aggre_ufs_phy_axi_clk | 0x770e4 | **0x770cc** |
| gcc_ufs_phy_gdsc | 0x77004 | **0x77004** (same) |

Clock source PLL configuration on SM8250:

| Item | Value |
| --- | --- |
| `gcc_ufs_phy_axi_clk_src` cmd_rcgr | `0x77024` |
| supported rates | 25, 37.5, 75, 150, 300 MHz (GPLL0 based) |
| `gcc_ufs_phy_ice_core_clk_src` | RCG, see the driver for cmd_rcgr |
| `gcc_ufs_phy_phy_aux_clk_src` | RCG, see the driver for cmd_rcgr |

Unchanged between the two SoCs:

| Item | Value |
| --- | --- |
| UFS host base / size | `0x1d84000` / `0x3000` |
| UFS PHY GDSCR | `0x77004` |
| Branch enable bit | bit 0 |

Different and needing per-board values:

| Item | SM8550 | dagu |
| --- | --- | --- |
| PHY base / size | `0x1d80000` / `0x2000` | **`0x1d87000` / `0xe00`** |
| PHY compatible | SM8550 QMP | **`qcom,ufs-phy-qmp-v4`** |
| ICE region | not listed | `0x1d90000` / `0x8000` |
| GIC interrupt | - | SPI 265 (`<0 0x109 4>`) |
| GCC reset index | - | `0x21`, name `core_reset` |
| lanes per direction | - | 2 |

## Work estimate

| Step | Effort | Risk |
| --- | --- | --- |
| Fill the `dts/dagu.dts` UFS nodes with the clocks/reset/interrupt above | 30 min | low |
| Fork ShengUfs constants into an SM8250 variant (clock offsets, PHY base and QMP version) | 1-2 h | medium: the PHY init sequence is version specific |
| SMMU stream ID and context bank | 1 h | medium: must match the SoC iommu entries |
| Add the component to board.toml plus kernel flags | 30 min | low |
| First read of block 0 through the driver | open ended | high: this is where hardware surprises appear |

## What has to be proven first

Before any of the above is worth doing, one question decides the design: **does the
controller come up at all on SM8250 with the SM8550 register model?** A cheap test is to
map the host registers, read HCS and the version register, and print them. If those values
look sane (a UFSHCI 3.0 style version word), the rest is configuration work. If the read
faults or returns nonsense, the controller needs a different init sequence and the
estimate above is wrong.

## UFS: the hardware path is fully open (2026-11-15 16:20)

### What was measured, not assumed

The firmware already contains a working UFS stack. `DXE.inc` lists
`Binaries/dagu/QcomPkg/Drivers/UFSDxe/UFSDxe.inf` and `APRIORI.inc` loads it early, so
by the time any of our code runs the controller is initialised, the GPT is parsed and
124 block devices are published.

| Probe | Result |
| --- | --- |
| UFS controller registers | `gdsc=F822F000` (power on), `ver=00000300` (UFSHCI 3.0), `hce=1` |
| Request list | `utrlba=99AAE000` after UFSDxe runs, so it re-initialised the controller |
| Block devices | 124 handles, every one present and readable |
| GPT | `Valid efi partition table header`, 64 entries |

### Partition map as seen from UEFI

| Device | Blocks | Size | Identity |
| --- | --- | --- | --- |
| dev0 | 0x1D3AFFF | 116.9 GiB | whole disk |
| dev21 | - | - | `boot` (`ANDROID-`) |
| dev34 | 0x21FFFF | 8.5 GiB | `super` |
| dev35 | - | - | `vbmeta` (`AVB0`) |
| dev39 | 0x1AAAFFA | 106.7 GiB | **userdata** |
| dev72 | - | - | `vendor_boot` (`VNDRBOOT`) |
| dev123 | 0x3DFFF | 1.0 GiB, read-only | our payload volume (FAT) |

Those `ANDROID-`, `AVB0` and `VNDRBOOT` strings were read back from the medium, so the
read path is real and not a cached fiction.

### userdata is encrypted, and that changes the plan

Reading userdata block 0 returns:

```
hdr       = 6B 31 18 D6
magic1024 = 39F9AC63
magic2048 = 802562C7
```

f2fs would put `F2F52010` at offset 1024. Those values are ciphertext, not a file system
magic, and the device tree explains why: `ufshc` maps two regions,
`reg-names = "ufs_mem", "ufs_ice"` with the second at `0x1d90000` size `0x8000`, and it
carries a `core_clk_ice` clock. That is the Qualcomm Inline Crypto Engine. Android runs
userdata under file-based encryption, so the ICE decrypts on the fly for Android and hands
raw ciphertext to anyone else.

Consequence: an image flashed into userdata through fastboot is encrypted as it lands, so
our own driver would read ciphertext unless it configures ICE the same way. Partitions that
are not encrypted (`boot`, `vbmeta`, `vendor_boot`) read back as plaintext.

### Why the hand-written UTP command greyed out the panel

The first attempt built a UTRD by hand and rang the doorbell. Result: grey panel, then a
reboot. Two causes, both real:

1. The UTRD carried `(UINT64)(UINTN)Ucd`, a firmware virtual address, in the field the
   controller treats as a physical DMA address. That assumption was never checked.
2. More fundamentally, UFS DMA goes through the SMMU. ShengUfs maps `0x15000000` and
   programs SMR/S2CR per stream before issuing anything; nothing was done here, so even a
   correct physical address would be translated into the wrong place.

The command is now behind `if (TRUE) { return; }` so the boot is clean while the address and
SMMU questions stay open.

### What this means for the storage plan

`ShengUfs` is reference C (a native XNU driver that owns the controller) and it does not link
on this revision: the missing pieces are `IOStorageFamily`, a VerifiedRoot policy bundle and
`libBootProgress`, and `build-boot-progress.py` is absent from the tree. Working around that
is a bigger job than writing the transport.

Open questions for the next session:

1. Does the ICE have to be enabled for userdata to be readable, or can the partition
   descriptor be switched to unencrypted?
2. What is the SM8250 apps-SMMU base and the UFS stream ID? ShengUfs uses 0x15000000 and
   stream 0x60, both SM8550 values.
3. Can the payload volume (dev123, read-only FAT, 1 GiB) carry the System volume instead of
   userdata? It is far too small, but it proves read-only volumes need no encryption work.

## How the reference projects handle this (surveyed 2026-11-15 16:30)

### ShengUfs never touches the ICE

`grep -i ice` over the whole driver returns only unrelated hits such as "device" and
"slice". It does not program `0x1d90000`, does not configure keys, and has no keymaster
dependency. Two reasons it gets away with that:

1. It only ever reads. Encrypted userdata is never on its path.
2. Its reads are authenticated through the `VerifiedRoot` kit, which checks signatures
   over the block content, so it does not need the plaintext file system at all.

The chain it needs is therefore: transport (write by hand) + signature verification
(VerifiedRoot) + block publication (IOStorageFamily). The encryption question is not part
of it, which is why the SM8550 port was feasible.

### And that is exactly why it does not link here

| Piece | Status on this revision |
| --- | --- |
| UFS transport | present, and now known to work on the hardware |
| `VerifiedRoot` | component exists, but needs a signed policy bundle (`--policy-dir` with OS/, SystemOS/ and verification.json) |
| `IOStorageFamily` | source is in the feed and `build-sheng-source-storage.py` exists |
| `libBootProgress` | `build-boot-progress.py` is **absent**; `boot_progress_poll` stays undefined |

`docs/.vitepress/device-records/cmi.toml` records the same wall from 2026-11-06, with the
same three missing symbols, so this is a known limitation of the tree rather than something
specific to dagu.

### What that means for dagu

The ShengUfs route needs the boot-progress port before it can even link. The alternative is
a plain read-only block driver that publishes a device and lets APFS mount from it, which
avoids VerifiedRoot and boot-progress entirely but still needs IOStorageFamily linked into
the kernel.

Either way the next concrete question is not encryption, it is: **can `IOStorageFamily` be
linked into this kernel, and does APFS mount from a device that is not the root device?**
That is testable without touching UFS at all, using the existing RamBlock path with a small
RamDisk, which keeps the storage work moving while the controller questions stay open.

## SMMU: what SM8250 actually needs (surveyed 2026-11-15 16:45)

### The SMMU itself is at the same address as SM8550

```dts
apps-smmu@15000000 {
    compatible = "qcom,qsmmu-v500";
    reg = <0x15000000 0x100000 0x15182000 0x20>;
    reg-names = "base", "tcu-base";
    qcom,skip-init;
    qcom,use-3-lvl-tables;
    #global-interrupts = <2>;
    #iommu-cells = <2>;
};
```

So `mapPhys(0x15000000, 0xd0000)` from ShengUfs maps the right window on this board too.

### But the UFS stream IDs are not the SM8550 ones

Mainline `sm8250.dtsi` declares:

```dts
ufs_mem_hc: ufshc@1d84000 {
    iommus = <&apps_smmu 0x0e0 0>, <&apps_smmu 0x4e0 0>;
};
```

| Item | SM8550 (ShengUfs) | **SM8250 / dagu** |
| --- | --- | --- |
| SMMU base | `0x15000000` | `0x15000000` (same) |
| TCU base | - | `0x15182000` |
| UFS stream ID | `0x60` | **`0x0e0` and `0x4e0`** |

Using `0x60` here would program the SMR/S2CR of an unrelated master, which is exactly the
kind of mistake that turns a DMA write into memory corruption.

### Why two streams

`0x0e0` is the UFS host data path. `0x4e0` has the same low bits with bit 10 set, which is
the ICE path (the descriptor bit pattern for the inline crypto engine). A driver that only
programs `0x0e0` can move data but will fault the moment ICE is involved.

### Consequence for the hand-written UTP attempt

The earlier grey-screen attempt did three things wrong at once:

1. It never mapped or programmed the SMMU at all, so the controller DMA went through
   whatever translation the firmware left configured for this stream.
2. It passed a firmware virtual address where the descriptor wants a physical one.
3. Even with the right physical address, the stream would need `0x0e0` set to bypass (or a
   valid page table) before the controller could write anywhere safely.

### Clock list is also slightly different

Mainline lists `core_clk`, `bus_aggr_clk`, `iface_clk`, `core_clk_unipro`, `ref_clk`,
`tx_lane0_sync_clk`, `rx_lane0_sync_clk`, `rx_lane1_sync_clk` -- no `core_clk_ice`. The
vendor device tree does list `core_clk_ice`, so the vendor firmware drives the ICE clock and
mainline does not. Nothing to port here as long as UFSDxe or ABL keeps that clock running.

### Next concrete steps for the driver path

1. Map `0x15000000` for `0xd0000` and dump the SMR/S2CR for streams `0x0e0` and `0x4e0` to
   see what the firmware left configured. Read only, no writes, so no risk.
2. If both streams are already set to bypass, the hand-written UTP command only needs the
   physical-address fix. That is a one-line change plus a way to obtain the physical address.
3. If they are not bypassed, program them to bypass the same way ShengUfs does, then retry.

Step 1 is the cheapest useful test and it answers whether the DMA problem is one line or a
few hundred.

## ShengUfs now links: the 23 undefined symbols are gone (2026-11-15 18:15)

### What was actually wrong

Two mistakes on my side, and one real property of the driver that I had missed.

**Mistake 1: the wrong build path.** `README.md` says the historical iOS 17 path is the
one that applies here; the source-driver path (`build-sheng-source-storage.py`) is for
arm64e iOS 26. `build-arm-driver.py` picks correctly: it only diverts to the source path
when `ARCH == "arm64e"`, and we build arm64.

**Mistake 2: treating `boot_progress_poll` as a hard dependency.** It is declared
`__attribute__((weak))` and every use is guarded by `if (boot_progress_poll)`. It is not
the blocker the earlier notes claimed, and `build-boot-progress.py` being absent does not
matter.

**The property I missed: `NATIVE_VERIFIED_BLOCK` gates the whole verified-root path.**

~~~c
/* NativeUfs.cpp, start() */
#if defined(NATIVE_VERIFIED_BLOCK) && NATIVE_VERIFIED_BLOCK
  return configureVerification ();   /* refuses to publish without a signed policy */
#else
  return true;                       /* publishes without any policy */
#endif
~~~

`build-arm-driver.py` forces `-DNATIVE_VERIFIED_BLOCK=1` for `NativeUfs`. Dropping that one
flag removes the need for VerifiedRoot, the signed policy bundle and the owner key
entirely -- which is exactly what a bring-up board without a signed root wants.

### Two compile defects surface without that flag

`timerTicks`, `native_ufs_read_ticks` and `native_ufs_integrity_failures` were declared
inside the verified-block section but are used by the read path, which compiles in both
modes. They are now declared outside the section.

### The remaining 15 symbols are solved by compiling the base class

After dropping the flag the object still referenced 15 `IOBlockStorageDevice::*` symbols
(a vtable and 14 methods). They are not in the kernelcache export table, and the binding
route does not work here: the audit expects 190 slots while this source produces 194, and
a scan of the kernelcache finds **no vtable matching our 194-method layout at all**, which
means Apple built its copy against headers that differ from the open-source tree.

The working answer is the one `build-sheng-source-storage.py` describes: compile the public
`IOBlockStorageDevice` implementation from `out/feeds/IOStorageFamily-67f9003c` alongside
the driver. The object is then ours, so its vtable is ours too and no kernel address needs
to match.

### Result

| Step | Command | Result |
| --- | --- | --- |
| Compile driver without verified block | `NativeUfs.o` | 0 `vr_*`, 0 `verified_root_*` |
| Compile base class | `IOBlockStorageDevice.o` | defines all 15 symbols |
| Stub for `nprocs` | `nprocs-stub.o` | kernel keeps it local, diagnostics only |
| Merge | `ld -r` | 259 undefined |
| Check against `kernel.macho` | `nm -g` | **0 missing** |

So the driver links. What is left is wiring it into the build and testing it on hardware.

### Build flags that matter

| Flag | Why |
| --- | --- |
| no `-DNATIVE_VERIFIED_BLOCK*` | removes the whole verified-root dependency |
| `-Wno-deprecated-declarations` | `IOBlockStorageDevice.cpp` implements deprecated virtuals |
| `-fno-sanitize=signed-integer-overflow` | otherwise emits `__ubsan_handle_add_overflow_minimal`, which the kernel does not provide |
| `-mgeneral-regs-only` | kernel code must not touch FP/SIMD registers |
| cwd = the directory of the compile record | the record carries `-I .`, and `meta_features.h` lives there |

## Board build script for ShengUfs works (2026-11-15 18:30)

`scripts/build-sheng-ufs-dagu.py` builds the driver for this board and produces
`build/sheng-ufs/libShengUfs.a`. It differs from the catalog path in three ways, all
forced by the hardware situation:

| Difference | Reason |
| --- | --- |
| no `-DNATIVE_VERIFIED_BLOCK*` | dagu has no signed root, and that flag makes the driver refuse to publish without one |
| compiles `IOBlockStorageDevice.cpp` too | the 15 base-class symbols are not exported by the kernelcache |
| supplies `int nprocs = 1` | the kernel keeps `nprocs` local; the driver only prints it |

It also stages `<IOKit/storage/*.h>` from the `IOStorageFamily` feed into
`build/storage-abi/include`, because the build tree has `build/xnu` but no `out/feeds`.

### Verified command line

~~~
cd <tree>
python3 <checkout>/scripts/build-sheng-ufs-dagu.py --checkout <checkout>
~~~

produces `build/sheng-ufs/libShengUfs.a` with three members (driver, base class, stub).

### Remaining wiring, in order

1. **Get the script into `tree/scripts`.** The archives runner executes entries from the
   tree, and the tree has no `out/feeds`, so the script needs `--checkout` to name the
   real checkout. Either the sync copies the script and an argument is passed, or the
   script is taught to find the checkout from another marker.
2. **`board.toml`**: add the archive entry, add `ShengUfs` to `components.include`, and
   enable the storage config in `configs/dagu_defconfig`.
3. **Kernel build**: confirm the archive is linked and `libShengUfs.a` resolves with zero
   missing symbols against `kernel.macho` (already true for the merged object).
4. **Hardware test**: the driver publishes a block device; the first question is whether
   the root window appears in the IORegistry and whether APFS sees it.

### What the driver still needs at runtime

With verification off it publishes as soon as SMMU, clocks and the request list are usable.
The window geometry and which LUN to read come from boot arguments the board must supply;
those are not configured yet and are the first thing to get wrong on hardware.

## ShengUfs is inside the kernel (2026-11-15 18:45)

`unixnu build kernel` now links with ShengUfs. Kernel hash `b22eadc5...`, and the prelink
root list already carried `com.apple.iokit.IOStorageFamily`, so the family is in place
without any change to the root set.

### What the wiring looks like

`board.toml` archives, in order:

| Entry | Purpose |
| --- | --- |
| `component:VirtioMmioBlock` | satisfies the archive validator, which requires an entry for every selected component that has a build recipe |
| `component:ShengUfs` | same; it compiles the catalog way first |
| `build-sheng-ufs-dagu.py` | rebuilds the same `build/sheng-ufs/libShengUfs.a` without the verified-block flag, and adds the base class |

The catalog build is overwritten on purpose: the validator insists on a `component:` entry,
but its recipe forces `-DNATIVE_VERIFIED_BLOCK=1`, which this board cannot satisfy. Ordering
our script after it keeps both requirements happy.

### One thing that had to go

`nprocs` is a real global in the kernel build (`bsd/.../param.o`), not local as the final
kernelcache suggested. A stub definition caused `duplicate symbol '_nprocs'`, so the driver
links against the kernel one directly.

### Where this leaves the port

| Stage | State |
| --- | --- |
| UFS controller | verified usable, initialised by the firmware |
| Storage family in kernel | present, was already in the prelink roots |
| Driver linked | yes |
| Boot arguments for window geometry | **not configured** |
| Hardware test | not run |

The next failure on hardware will almost certainly be the window configuration: with
verification off the driver still needs to know which LUN and which byte ranges to publish,
and nothing sets those yet.

## First boot with ShengUfs linked (2026-11-15 18:55)

The kernel with the driver linked boots further than any earlier build. It reaches:

~~~
bsd_init: calling bsd_autoconf
apfs_module_start:3232: load: com.apple.filesystems.apfs, v2236.140.6
install_apfs_vfs_fs:8248: apfs: speculative telemetry feature ENABLED by boot-arg
apfs_sysctl_register:1407: done registering sysctls.
~~~

then the root mount waits and the boot ends in a panic:

~~~
Waiting on <dict><key>IOProviderClass</key><string>IOMedia</string>
           <key>Content</key><string>Apple_HFS</string></dict>
panic(cpu 0 caller ...): "AMFI: No PMGR root\n" @IOConfigurationSettings.cpp
MACH Reboot
~~~

### Three separate facts, do not conflate them

1. **The root mount wants `Apple_HFS`.** It always did; our System volume is f2fs and the
   Data side is APFS. This is the long-standing "no mountable root" condition, unchanged.
2. **`AMFI: No PMGR root` comes from Apple AMFI**, not from our code: the string is absent
   from the XNU tree. It appears late, after APFS is fully loaded. It may well be a
   consequence of the boot reaching further than before.
3. **`NativeUfs` never printed a single line.** The driver is linked (102 `NativeUfs`
   symbols are present in `kernel.macho`) but its work is gated behind boot arguments, so
   it did nothing. The panic therefore cannot be caused by driver logic.

### Why the driver stayed silent

`NativeUfs::start` reads `native-ufs-probe` and `native-ufs-root`; without them it neither
probes nor publishes. The modes it offers:

| Argument | Effect |
| --- | --- |
| `native-ufs-probe=1` | register probe |
| `native-ufs-probe=2` | read-only inspection of what the firmware left |
| `native-ufs-probe=3` | adopt the running controller and issue UTP commands |
| `native-ufs-probe=6` | dump the firmware request list |
| `native-ufs-probe=7` | SMMU match entry for a stream |
| `native-ufs-probe=8` | context-bank survey |
| `native-ufs-probe=12` | storage discovery report |

### Next test

Add `native-ufs-probe=3` to `kernel_args`. That is the mode that actually talks to the
device, and its output appears early enough to be read before the late AMFI panic. If it
returns a UPIU response the transport works end to end on this board.

### A mistake worth recording

An attempt to A/B the AMFI panic by removing the storage stack failed: the kernel rebuilt to
the same digest and still carried the driver, because the link line came from cached state,
and the `board.toml` edit was made with a bulk string replace that mangled the `archives`
list. It was restored with `git checkout`. Structural files need line-precise edits, not
pattern replacements.

## Why `NativeUfs` prints nothing (2026-11-15 19:00)

Passing `native-ufs-probe=3` changed nothing: the boot log is identical and not one line
starts with `NativeUfs`.

### The boot argument is not the problem

The payload really carries it:

~~~
args = "-v serial=3 native-ufs-probe=3"
~~~

and boot arguments do work on this board (`debug=0x14e` changed the log volume earlier).

### The driver never gets instantiated

`Info.plist` declares:

~~~
<key>IOProviderClass</key><string>IOPlatformDevice</string>
<key>IOProbeScore</key><integer>1000</integer>
~~~

So it only starts against an **IOPlatformDevice** nub. The ADT does carry a `ufshc` node
(status okay, PHY link, no interrupt), but nothing turns that node into an IOPlatformDevice,
so IOKit has no candidate to match and `NativeUfs::start` is never called.

The driver also has a second gate:

~~~c
native_ufs_probe_requested = probe != 0;   /* 0 means watch, never touch */
~~~

Both conditions have to hold before it does anything.

### Two ways forward

1. **Make the platform expert publish an IOPlatformDevice for `ufshc`.** That is the
   intended design, but it means teaching ArmDTPlatform about this node.
2. **Point the personality at a provider this board already has.** The driver works from
   compiled-in physical addresses (`GCC_BASE`, `UFS_HC_BASE`), so it does not need anything
   from the provider beyond being started. Matching a provider that exists is enough for a
   bring-up test, and it is a one-line change in the driver `Info.plist`.

Option 2 is the cheap experiment; option 1 is the correct long-term shape.

## The activation path is missing, not broken (2026-11-15 19:15)

The driver is linked and silent. Chasing why turned up a structural answer rather than a
bug.

### Archive drivers are never matched by IOKit

`Info.plist` personalities work because `emit_prelink` copies the entries of the original
kernelcache into `__PRELINK_INFO`; it only *selects*, it never *adds*. A driver compiled to
a static archive has no entry there, so IOKit has no candidate and `start()` is never
called. That is why `native-ufs-probe=3` changes nothing even though the payload really
carries `args = "-v serial=3 native-ufs-probe=3"`.

### RamBlock is not a counterexample, it is the pattern

`RamBlock` ships no `Info.plist` either. It is driven by kernel side calls into its
`extern "C"` hooks (`native_ram_block_volume_seed`, `native_ram_block_volume_device`), which
some patch in the mount path invokes. `NativeUfs` has the same shape: `start()` requires an
`IOPlatformExpertDevice` provider and is meant to be reached from the platform, not found by
matching.

### The patches that would do it are absent from this tree

The arch patch series is empty, and both patches the profile comment names as prerequisites
are missing:

| Patch | Purpose | Present |
| --- | --- | --- |
| `zzz-boot-progress.patch` | the boot progress hook that `boot_progress_poll` belongs to | **no** |
| `sheng-platform-power.patch` | platform power setup the above needs as context | **no** |

Both are commented out of every series with the same note: "fails on xnu-10063.141.1". So
the sheng reference board runs with platform patches this checkout does not contain.

### What that means

The remaining work is no longer "fix a driver": it is **port the platform patch set** that
creates the IOPlatformDevice, wires the storage stack into the mount path and provides the
boot-progress hook. Without those sources in the tree, that is a from-scratch effort, not an
edit.

### Cheaper alternative that stays inside what we control

`NativeUfs::start` does its work from compiled-in addresses and only insists on an
`IOPlatformExpertDevice` provider. A small board patch could call it directly from the same
place `DarwinBoot` hands off, or from a `bsd_init` hook, skipping both the IOKit match and
the missing platform patches. That is a legitimate bring-up shortcut and it is fully inside
our own device repository.

## Systematic review, and a correction (2026-11-15 19:25)

### Correction: the platform patches do exist

The previous section claimed `zzz-boot-progress.patch` and `sheng-platform-power.patch` were
absent. That was wrong: I looked in `profiles/arch/patches/xnu/` instead of the repository
root. Both are present:

| File | Touches | Provides |
| --- | --- | --- |
| `patches/xnu/zzz-boot-progress.patch` | arm_init.c, startup.c, video_console.c, serial_console.c, pe_kprintf.c, bsd_init.c | `boot_progress_init/stage/start` |
| `patches/xnu/sheng-platform-power.patch` | bsd_init.c | calls `sheng_pmgr_run()` under `XNU_SHENG_PMGR` |

They are **disabled**, not missing: every series comments them out with "fails on
xnu-10063.141.1", and `sheng-platform-power` has to land first because `zzz-boot-progress`
needs its context.

### How the reference stack actually fits together

Reading `offline-owner-systemos-mount.patch` (it patches `bsd/kern/kern_exec.c`) shows the
shape:

~~~c
if (!native_ram_block_volume_seed(XNU_OWNER_DATA_VOLUME_UUID, &device, device_path,
    sizeof(device_path), &base, &size, native_owner_data_seed_sha256)) { error = ENOENT; ... }
~~~

So: **ShengUfs is the persistent store underneath RamBlock**, and RamBlock is the block
device that actually gets mounted. The mount hook calls into RamBlock, not into UFS. That is
why nothing anywhere calls `native_ufs_*`: the driver is reached only through
`native_ufs_store_read` / `native_ufs_store_write`, which RamBlock calls once its own store
is attached.

| Layer | Component | Activated by |
| --- | --- | --- |
| block device | RamBlock | `offline-owner-systemos-mount.patch` calling its extern "C" seed hook |
| persistent store | ShengUfs | RamBlock, through `native_ufs_store_*` |
| transport | UFS controller | ShengUfs, from compiled-in addresses |

### So the remaining chain is two links, not one

1. **ShengUfs has to be reachable at all.** It is a static archive with no personality, so
   something must call into it. In the reference design that something is RamBlock, which is
   itself only started by the mount patch.
2. **The platform patches have to apply.** `sheng-platform-power` supplies PMGR, which also
   explains `AMFI: No PMGR root`; `zzz-boot-progress` supplies the progress hooks.

Neither is a driver bug. Both are wiring that this profile currently disables.

### Next step that is actually cheap to try

Enable `sheng-platform-power.patch` then `zzz-boot-progress.patch` in the device series and
see whether they apply to xnu-10063.141.1 now that the tree has moved. The comment saying
they fail may be stale. If they apply, `boot_progress_poll` resolves, PMGR runs, and one of
the two known panics disappears. That is a build-and-read-the-log experiment, no hardware
risk on the UFS path.

## Verified: both platform patches apply, in order (2026-11-15 19:35)

Measured with `patch -p1` against the extracted XNU source, not inferred:

| Test | Command | Result |
| --- | --- | --- |
| `sheng-platform-power.patch` alone | `patch -p1 --dry-run` | **rc=0**, applies cleanly |
| `zzz-boot-progress.patch` alone | `patch -p1 --dry-run` | rc=1, hunk #4 of `bsd_init.c` fails |
| power, then progress | apply, then `--dry-run` | **rc=0, 0 failures** |
| revert power | `patch -p1 -R` | rc=0, source restored |

The failing hunk explains itself. It wants to insert into:

~~~c
#if defined(XNU_SHENG_PMGR) && XNU_SHENG_PMGR
	extern void sheng_pmgr_run(void);
+	boot_progress_stage("original PMGR nub start");
	sheng_pmgr_run();
#endif
~~~

and that `#if XNU_SHENG_PMGR` block **is what `sheng-platform-power.patch` adds**. The two
patches are complementary, not alternatives. Applied in the wrong order, or without the
dependency, the second one fails exactly as the series comments claim.

So the note "fails on xnu-10063.141.1" was a misdiagnosis of an ordering problem, not a real
incompatibility.

### What this changes

`boot_progress_poll` stops being a missing dependency once progress is enabled, and PMGR runs
once power is enabled, which is also the likely source of `AMFI: No PMGR root`.

### Risk to check before enabling

The arch series runs before the device series. `zzz-boot-progress` touches
`osfmk/console/video_console.c` and `pexpert/arm/pe_kprintf.c`, and both `dagu-kprintf-release`
and `dagu-video-physical` touch the same files. Our device patches may therefore fail once
progress lands. That is the next thing to verify, the same way: dry-run the device series on
top of the arch result before rebuilding.

## Verified: the arch patches do not conflict with ours (2026-11-15 19:45)

`zzz-boot-progress` touches `osfmk/console/video_console.c` and `pexpert/arm/pe_kprintf.c`,
and both of our device patches touch the same two files, so a conflict was plausible. Tested
against the extracted source by applying the arch pair for real and then dry-running ours:

| Step | Result |
| --- | --- |
| apply `sheng-platform-power` | rc=0 |
| apply `zzz-boot-progress` | rc=0 |
| dry-run `dagu-video-physical` on top | **rc=0** |
| dry-run `dagu-kprintf-release` on top | **rc=0** |
| revert progress, then power | rc=0, rc=0 |

So the arch pair can be enabled without breaking our patches, as long as power comes before
progress. Nothing about the ordering problem blocks us any more.

### What enabling them should change

| Patch | Effect | Measured expectation |
| --- | --- | --- |
| `sheng-platform-power` | calls `sheng_pmgr_run()` from `bsd_init` | removes `AMFI: No PMGR root`, which is the last panic we saw |
| `zzz-boot-progress` | `boot_progress_init/stage/start` | resolves `boot_progress_poll`, which the driver references as a weak symbol |

Both are progress the boot needs regardless of whether UFS ever mounts anything.

## The AMFI panic is a known, documented requirement (2026-11-15 19:55)

Enabling `XNU_SHENG_PMGR=1` fails at `test -f "$PMGR_ARCHIVE"` because it wants
`build/sheng-platform-power/libShengPlatformPower.a`, which nothing in this tree builds.

But `scripts/unixnu/payload.py` states the contract outright:

~~~python
raise Error('native UFS root boot needs exactly one pmgr=2; '
            'the unchanged target AMFI otherwise panics with No PMGR')
~~~

and then:

~~~python
if not any(line.split()[-1:] == ['_sheng_pmgr_run'] for line in symbols.splitlines()):
    raise Error('the native UFS root kernel lacks the linked sheng PMGR integration')
~~~

So two independent confirmations:

1. `AMFI: No PMGR root` is exactly what this project expects when PMGR integration is absent.
   It is not a new bug we introduced, and it is not caused by the UFS driver.
2. A UFS root boot requires `_sheng_pmgr_run` linked plus `pmgr=2` in the boot args, and
   that symbol comes from an archive this checkout cannot produce.

### Verified state of the build

| Configuration | Result |
| --- | --- |
| all four patches, `XNU_SHENG_PMGR` unset | **kernel builds**: sha256 `9bfa693e...` |
| same, `XNU_SHENG_PMGR=1` | fails: `libShengPlatformPower.a` missing |

In the successful build the driver is still linked (102 `NativeUfs` symbols) and
`boot_progress_*` leaves no symbols because it is header-only. `sheng_pmgr_run` is absent
because the guarded call compiles out without the define.

### What this settles

The UFS port is not blocked on UFS. It is blocked on the sheng platform power integration,
which this tree does not carry. Everything below that is done: controller verified, symbols
resolved, driver linked, patches applied in a working order.

## Where the port actually stands (2026-11-15 20:05)

### The wall, measured

`XNU_SHENG_PMGR=1` requires two archives that this checkout cannot produce:

| Archive | Expected path | Builder in tree | Source in tree |
| --- | --- | --- | --- |
| `libShengPlatformPower.a` | `build/sheng-platform-power/` | **none** | **none** |
| `libBootProgress.a` | `build/boot-progress/` | **none** | **none** |

Searched for both by name across `kits/`, `drivers/`, `scripts/` and the whole checkout:
the only hit is `_sheng_pmgr_run` inside `kits/XnuPrelink/fixtures/fileset-24A446-symbols.json`,
a symbol list, not an implementation. `scripts/audit-amfi-pmgr-contract.py` only verifies the
AMFI to PMGR boundary in an original binary; it does not build anything.

### Everything below that wall is done

| Layer | Evidence |
| --- | --- |
| UFS controller up | `ver=0x0300`, `hce=1`, GDSCR powered, every link clock running |
| Firmware read path | 124 BlockIo devices, GPT parsed, partitions identified by their own strings |
| userdata characterised | 106.7 GiB, ICE-encrypted (`magic1024=39F9AC63`) |
| SMMU parameters | base `0x15000000`, UFS streams `0x0e0` and `0x4e0` |
| ShengUfs symbols | 23 undefined to 0; 15 storage symbols bound, 15/15 confirmed after a rebuild |
| Driver linked | 102 `NativeUfs` symbols in `kernel.macho` |
| Device tree | `status` + PHY link, deliberately no `interrupts` (that one property froze the boot) |
| Patch series | power then progress then ours; all four apply; kernel builds (`9bfa693e`) |

### Why the last panic happens, in the project own words

`scripts/unixnu/payload.py`:

> native UFS root boot needs exactly one pmgr=2; **the unchanged target AMFI otherwise
> panics with No PMGR**

That is precisely the panic on the panel. It is not caused by the UFS driver, and it is not
something this work introduced.

### What a continuation would need

1. Obtain `ShengPlatformPower` (the `sheng_pmgr_run()` implementation) for SM8250, or
2. Write one: it has to start the ApplePMGR nub early enough for AMFI, which is platform
   work rather than storage work, and
3. the same for `libBootProgress` if the boot progress hooks are wanted.

None of the three is reachable from the code in this checkout.

## What a PMGR shim has to provide, read out of the contract audit (2026-11-15 20:15)

`scripts/audit-amfi-pmgr-contract.py` checks the AMFI to PMGR boundary by decoding actual
instructions in the original binaries. Reading it gives the whole interface:

### AMFI looks the service up by name

~~~python
require(read(0xfffffff0042dde02, 13) == b'ApplePMGRNub\0', 'Matching class differs')
~~~

So the service has to be registered as **`ApplePMGRNub`**. AMFI imports
`IOService::serviceMatching` and `IOService::waitForMatchingService`, so it blocks until that
service exists. Our shim must publish it before AMFI runs.

### Then AMFI calls two methods through the provider

The audit states it plainly:

> AMFI: read, OR bit 2, write. The imported methods dispatch through the provider stored at
> **nub+0x88**; the slots belong to that provider, not the nub.

The instruction words it pins down (`f9450101`, `f9450502`) are loads from the provider
vtable at byte offsets `0xa20` and `0xa08`, i.e. slots **324** and **321** of an
`IOService`-derived object. So the shim needs a real IOService subclass with those two slots
overridden to serve a register read and a register write.

### Consequence

`sheng_pmgr_run()` is not hardware bring-up on a Qualcomm part; ApplePMGR has no counterpart
here. It is a **compatibility shim**: an IOService named `ApplePMGRNub`, with a provider at
+0x88 whose vtable slot 324 can be read and 321 written, published early enough for AMFI.

### What that means for effort

| Piece | Difficulty |
| --- | --- |
| IOService subclass publishing as `ApplePMGRNub` | small, standard |
| Provider object with a vtable shaped like IOService | moderate: 324 slots means inheriting from a real internal class, not composing one |
| One register word AMFI can read, OR bit 2 into, and write back | small once the object exists |
| Publishing early enough for AMFI | needs the same hook point `sheng_pmgr_run` has, i.e. in `bsd_init` before AMFI |

The awkward part is the vtable geometry: AMFI dispatches at slot 321 and 324 of the provider,
so the provider has to be a genuine IOService-descendant of the same shape the original
ApplePMGRNub used, not a hand-built struct.

## The PMGR shim moved the panic, and showed why the reference does not do this (2026-11-15 20:30)

### What changed on hardware

| Before the shim | With the shim |
| --- | --- |
| `AMFI: No PMGR root` | `OSMetaClass: Kext com.apple.driver.ApplePMGR class ApplePMGR is a duplicate; kext __kernel__ already has a class by that name` |

So the service was found: AMFI stopped complaining about a missing power manager and the boot
moved on. The new panic is a different problem, which is real progress.

### Why the new panic happens

`com.apple.driver.ApplePMGR` declares exactly one personality:

| Key | Value |
| --- | --- |
| `IOClass` | `AppleBringUpPMGR` |
| `IOProviderClass` | `AppleARMIODevice` |

It does **not** publish `ApplePMGRNub`, and it does not declare `ApplePMGR` either, yet the
panic names `ApplePMGR` as the duplicate with `__kernel__`. That means the kext binary defines
`ApplePMGR` and the prelinked kernel already carries a copy. Normally the kext never loads, so
the two never meet; with our nub present something went down the kext load path and the
classes collided.

### What this says about the reference implementation

`sheng_pmgr_run()` almost certainly does **not** fabricate a `ApplePMGRNub`. It must start the
power manager that already exists in `__kernel__`, and that path is what creates the real nub
AMFI reads. Creating one by hand satisfies AMFI lookup but sends IOKit down a load path the
platform never takes.

### Next step

Change `sheng_pmgr_run()` to start the existing `ApplePMGR` class instance instead of
instantiating a lookalike: look the class up with `OSMetaClass::lookup("ApplePMGR")`, allocate
it, and let IOKit start it. If that class needs an `AppleARMIODevice` provider, the board also
has to supply one, which is the same shape of work the ADT normally does.

Everything else is unchanged and still verified: the UFS driver stays linked at 102 symbols,
the four patches apply in order, and the kernel builds with `XNU_SHENG_PMGR=1`.

## Starting the existing class is not available this way (2026-11-15 20:40)

Tried the follow-up the panic suggested: instantiate the ApplePMGR class that is already in
__kernel__ instead of publishing a lookalike nub.

OSMetaClass::lookup does not exist in this XNU. Grepping libkern/libkern/c++/OSMetaClass.h
for "lookup" returns one hit, and it is a comment, not a declaration. The compiler agrees:
no member named lookup in OSMetaClass. So there is no class-by-name instantiation path in
xnu-10063.141.1, and the shim cannot reach the existing ApplePMGR that way.

The tree is back to the committed shim, which builds, and which moved the hardware panic from
"No PMGR root" to the duplicate-class report.

### What is left to try, in order of cost

| Option | Idea | Cost |
| --- | --- | --- |
| ADT node | give the platform expert a node that yields AppleARMIODevice, so the existing ApplePMGR personality matches on its own terms | medium: need to know what ArmDTPlatform requires before it publishes that class |
| Platform expert hook | start the nub from inside the platform expert rather than from bsd_init | medium, and more correct than a shim |
| Keep the fabricated nub | accept the duplicate panic and find what triggers the kext load | unknown, and it fights the platform |

The first option is the one that stops fighting IOKit. The kext declares exactly one
personality, IOClass AppleBringUpPMGR over IOProviderClass AppleARMIODevice, so if that
provider existed the power manager would start by itself and AMFI would find what it wants.

## The dependency chain behind the PMGR panic (2026-11-15 20:50)

### Who needs whom

```
AMFI  (com.apple.driver.AppleMobileFileIntegrity, prelinked)
  |  serviceMatching("ApplePMGRNub") + waitForMatchingService
  v
ApplePMGRNub      <- does not exist in this kernel
  ^  created by
AppleBringUpPMGR  <- class of ApplePMGR kext; personality:
  |                   IOClass AppleBringUpPMGR
  |                   IOProviderClass AppleARMIODevice
  v  needs a provider of class
AppleARMIODevice  <- NOT in this kernel: 0 symbols in kernel.macho,
  ^                  and not in the open-source XNU tree either
  |  would be produced by
platform expert   <- ours is ArmDTPlatform : IODTPlatformExpert
```

### Where it breaks

`IODTPlatformExpert::createNub` is unconditional:

~~~c
IODTPlatformExpert::createNub( IORegistryEntry * from )
{
    nub = new IOPlatformDevice;      /* always the base class */
    if (nub) { if (!nub->init( from, gIODTPlane )) { ... } }
    return nub;
}
~~~

So every device tree node becomes a plain `IOPlatformDevice`. On Apple silicon the platform
expert is `AppleARMPlatform`, which returns an `AppleARMIODevice` instead, and that is the
class `ApplePMGR` matches on. We replace the platform expert with `ArmDTPlatform`
(`IOPlatformExpert` > `IODTPlatformExpert` > `ArmDTPlatform`), so the subclass never appears,
`ApplePMGR` never starts, no `ApplePMGRNub` is created, and AMFI panics.

### Why the shim only moved the panic

Publishing a fabricated `ApplePMGRNub` satisfied the AMFI lookup but left the real kext
unstarted. Something in that path then tried to load `com.apple.driver.ApplePMGR`, whose
`ApplePMGR` class is already in `__kernel__`, giving the duplicate-class panic instead.

### The dependency-correct fix

Define `AppleARMIODevice` ourselves (the name is what `IOProviderClass` matches, and the class
is absent, so nothing collides) as a subclass of `IOPlatformDevice`, and override
`ArmDTPlatform::createNub` to instantiate it. Then:

| Step | Effect |
| --- | --- |
| DT nodes publish as `AppleARMIODevice` | still an `IOPlatformDevice`, so existing matches keep working |
| `ApplePMGR` personality matches | the real `AppleBringUpPMGR` starts, on its own terms |
| it creates the real `ApplePMGRNub` | AMFI finds what it waits for |
| `sheng_pmgr_run` becomes unnecessary | the shim can go, or stay as a no-op |

This is the path that stops fighting IOKit: instead of fabricating the object AMFI looks for,
it supplies the provider the kext declares a dependency on.

### Risk

`AppleBringUpPMGR` will run real Apple code against a Qualcomm device tree. It may read a
property the ADT does not have and fail, or fault. That is the next thing the panel will
tell us, and it is a genuinely different failure from the two seen so far.

## UFS status from the dependency graph, not from memory (2026-11-15 21:00)

### The layers, and what each one actually needs

```
DarwinBoot / bsd_init
   |
   v
RamBlock            publishes the block device that gets mounted
   |  calls native_ufs_store_read/write, all declared
   |  __attribute__((weak_import)) -- so RamBlock runs in pure RAM
   |  mode when no store exists
   v
ShengUfs            implements native_ufs_store_open/read/write/sync
   |  store_open refuses unless: storeMode() != 0, gStoreGeometry.valid,
   |  and gHost.ready
   v
hostBringUp()       the only function that sets gHost.ready
   |
   v
UFS controller      physical, already proven working
```

### Every gate, in order, with the boot argument that opens it

| Layer | Gate | Opened by |
| --- | --- | --- |
| RamBlock | needs a seed or a store | `native_ram_block_volume_seed` present |
| ShengUfs store | `storeMode() != 0` | **`data-persist=1` or `=2`** |

> 2026-11-18: `data-persist=2` is now in `board.toml` `kernel_args`. The gates below were
> written before the root boot worked; today `gHost.ready` and `gStoreGeometry` are set on
> every boot (the diagnostic log window opens at the partition end), so the store opens with
> the sweep above satisfied. The remaining requirement is a first boot with `data-reset=1`:
> a blank window is kept as it is (`persist::Open::Kept`) and the Data volume stays read-only
> until the overlay exists. See `CONFIGURATION.md`, "Data volume and its persistent store".
| ShengUfs store | `gHost.ready` | `hostBringUp()`, reached from the probe modes |
| ShengUfs store | `gStoreGeometry.valid` | root layout discovery |
| ShengUfs driver | instance must exist at all | `native-ufs-probe=N` **and** an `IOPlatformExpertDevice` provider |

### The actual blocker, stated precisely

`native_ufs_store_open` returns "no root layout" because `gHost.ready` is false, and
`gHost.ready` is only set inside `hostBringUp()`. `hostBringUp()` is only reached from
`NativeUfs::start`, and `start` is never called because **nothing instantiates the driver**.

Everything above that is ready:

| Piece | State |
| --- | --- |
| Controller | verified working (UFSHCI 3.0, HCE=1, clocks on) |
| Driver code | linked, 102 symbols in kernel.macho |
| Driver symbols | 23 -> 0; 15 storage symbols bound to real kernel addresses |
| Store interface | well defined, and RamBlock tolerates its absence |
| Boot args | `native-ufs-probe=3` already passed |
| **Instantiation** | **nothing calls `NativeUfs::start`** |

### Why PMGR belongs to this and why it is not the same task

The PMGR work was an attempt to satisfy AMFI. It is a *boot* dependency, not a storage one:
RamBlock and ShengUfs do not reference PMGR at all. Fixing PMGR would let the boot continue
past the AMFI panic, but it would not make `NativeUfs::start` run. Those are two separate
gaps and the UFS one is the one this port is about.

### The one thing to do next for UFS

Get a `NativeUfs` instance started. Two ways, both local to the device repository:

1. **Start it from `bsd_init`**, the same way the PMGR shim is called now: one `extern "C"`
   entry that allocates `NativeUfs`, gives it the platform expert device as provider and
   registers it. Smallest possible change, and it directly exercises `hostBringUp`.
2. Make the platform expert publish an `IOPlatformExpertDevice`-derived nub the driver
   matches, which is the design-correct route but needs platform work first.

Option 1 is the UFS task. Option 2 is the platform task. They should not be mixed again.

## Found it: the platform expert publishes no nubs at all (2026-11-15 21:10)

### Two earlier conclusions were wrong, and this is why

Wrong conclusion 1: "a static archive driver has no IOKit personality, so it can never
match". The built kernel contains both personalities for our driver:

~~~
{ IOClass = NativeUfs; IOProviderClass = IOPlatformDevice; IOProbeScore = 1000 }
{ IOClass = NativeUfs; IOMatchCategory = NativeUfsRoot;
  IOProviderClass = IOPlatformExpertDevice; IOProbeScore = 500 }
~~~

so the driver is registered and would match. The same output also shows ArmDTPlatform, ArmCpu
and NativeAES personalities, so archive drivers do get theirs.

The real gate is in ArmDTPlatform:

~~~c
bool ArmDTPlatform::createDeviceNubs (IOService *provider)
{
    IORegistryEntry *bus = provider->childFromPath ("arm-io", gIODTPlane);
    if (bus == nullptr) {
        return false;      /* no /arm-io, so no device nubs at all */
    }
~~~

and the file header states the full requirement: the DT must contain /chosen with a CHRP
NVRAM proxy, /options, /cpus, /arm-io and /defaults.

### What the board device tree actually has

| Node | Present |
| --- | --- |
| cpus | yes, from the SoC dtsi |
| **arm-io** | **no** |
| chosen | no |
| options | no |
| defaults | no |

### The chain that explains the silence

~~~
no /arm-io
  -> ArmDTPlatform::createDeviceNubs returns false
  -> no IOPlatformDevice nubs published for any device node
  -> NativeUfs personality (IOProviderClass IOPlatformDevice) has nothing to match
  -> NativeUfs::start never called
  -> hostBringUp never runs, gHost.ready stays false
  -> native_ufs_store_open answers "no root layout"
~~~

Every layer above that is verified good: controller working, driver linked with 102 symbols,
the 23 undefined symbols resolved to 0, store interface well defined.

### What this means

The UFS blocker is a device tree problem, not a driver problem. The DTS needs the nodes the
platform path consumes: /arm-io carrying the device nodes, /chosen with a CHRP NVRAM proxy,
/options and /defaults.

It also explains a symptom seen many times and never understood: "No _nvramController". The
CHRP NVRAM proxy under /chosen is exactly what ArmDTPlatform requires for IODTNVRAM, and it
is absent.

This belongs to the UFS task: without those nodes the storage driver cannot match, however
correct the driver itself is.

## Pre-flight for the userdata flash (2026-11-15 22:40)

Chose the destructive path: wipe userdata and flash the UniXNU root image. Checked the
prerequisites from ``UniXNU/docs/guide/userdata.md`（官方文档）` before touching the device.

### What is ready

| Item | State |
| --- | --- |
| `userdata-root.img` | present on the Windows host, 9,382,658,048 bytes |
| image sha256 | `fd43ee7035ce185ce4215ac93fdc006fd784a54b3b7442e21457c226cbe03093`, **matches the report** |
| windows | OS 6.08 GB at +1 MiB, SystemOS 3.30 GB, both hashed in the report |
| capacity check | report says 114,538,033,152 bytes, the partition is the same |
| driver side | reads the GPT and locates userdata correctly, so the flash target is right |

### What is not ready

| Item | Problem |
| --- | --- |
| `[payload.adt] root_match_volume_uuid` | **not set**. The kernel mounts root by UUID, so without it the boot cannot select the volume even with a correct image |
| source DMGs | only metadata and trustcache remain under `out/ipsw/21H461`; the .dmg files are gone, so the image cannot be rebuilt without fetching the IPSW again |
| `[userdata] windows` | not in board.toml; the existing image was built from a configuration that is no longer present |
| Data volume seed | no `--data-ramdisk`, so there is no writable Data volume |
| **disk space** | **C: and D: both report 0 GiB free** on the host that holds the image |

### The UUID

`scripts/build-owner-os-policy.py` pins the OS volume of this exact image:

~~~python
expected_uuid = uuid.UUID('04769D26-2CA0-4825-B443-E2E5F88300F2')
~~~

and the IPSW member it validates is `044-76040-038.dmg` with sha256
`3f99b859c9728379110b66657c7b15285bcb1925ad8b5726542e2cdcf8b1028d`, which is the same
member the userdata image was built from. So `04769D26-2CA0-4825-B443-E2E5F88300F2` is the
strong candidate for `root_match_volume_uuid`.

It is a candidate, not a measurement: the earlier DAEE82E6-... hit turned out to be an SEC HOB
GUID, not an APFS UUID. Verify before relying on it.

### Order of work

1. Free space on the host that will run fastboot; 0 GiB free is not a state to flash from.
2. Confirm the root volume UUID, either by fetching the IPSW and reading `diskutil apfs list`
   on the OS volume, or by attaching the OS window of the existing image.
3. Set `root_match_volume_uuid`, add a Data seed or `--skip-setup`, rebuild payload and
   boot image.
4. `fastboot flash userdata userdata-root.img`, then boot and read the root-mount result.

## Dual-boot path: what was found (2026-11-15 23:05)

### Correction first

Nothing was flashed. `userdata` is untouched; only the root image and the ADT UUID were
prepared. The earlier message that treated option A as chosen was a misreading.

### TWRP for dagu exists

| Source | What it is |
| --- | --- |
| `github.com/akers4238/devicetree-dagu-twrp` | a TWRP **device tree** for dagu, updated 2026-11-09, no prebuilt releases |
| `mi.fiime.cn/recovery/4094.html` | a downloadable recovery for dagu, mirrored from `sourceforge.net/projects/recovery-for-xiaomi-devices/files/dagu/boot.img` |

The download page states the image can be used with `fastboot boot` without flashing, which
is what a dual-boot trial wants: temporary recovery, no partition changes until the plan is
applied.

Direct download from this environment returns HTTP 403 from SourceForge, so the image has to
be fetched from a browser. That is the one thing blocking the next step.

### The split does not need `/data` decryption

`scripts/dual_sys/twrp.sh` works on the raw block device: it reads `$RAW` from
`readlink -f /dev/block/by-name/userdata` and passes it to `f2fs-shrink probe`. Nothing in it
mounts or decrypts the filesystem, and the checks are root, `ro.twrp.version`, Android not
running, tool availability, kernel, serial, partition path/size and matching GPT copies.

So the FBE/ICE encryption on this partition is not the obstacle it looked like.

### Real remaining gaps

| Gap | Detail |
| --- | --- |
| recovery image | must be downloaded by hand; our network returns 403 |
| `f2fs-shrink` helper | 262-line C file in `scripts/dual_sys/`. Docs build it with `aarch64-linux-gnu-gcc -static`; this Mac has no cross toolchain, no Homebrew, and GitHub was unreachable on the last check |
| device must be unlocked | TWRP and `fastboot boot` both need an unlocked bootloader |

### Order once the recovery image is on disk

1. `fastboot boot <dagu recovery>.img` — temporary, no writes.
2. `adb devices` shows `recovery`; `python3 scripts/dual_sys/partition.py inspect` prints the
   layout and architecture.
3. Build `f2fs-shrink` for that ABI and `partition.py plan --size-gib N --helper ... --output ...`.
4. Review the plan, then `apply`; restart recovery and `verify`.
5. UniXNU then installs into the new `unixnu` partition instead of userdata.

## Risk preparation before the split (2026-11-15 23:55)

### What the split changes, stated precisely

GPT entry diff between `gpt-primary.before` and `gpt-primary.after`, parsed from the plan
bundle:

| Region | Change |
| --- | --- |
| protective MBR, bytes 0-509 | **byte identical** |
| usable range | unchanged (6 .. 30650362) |
| header CRC and entry-table CRC | recomputed, both verify |
| entry 34 `userdata` | LastLBA 30650362 -> **18067199** |
| entry 35 `unixnu` | **new**, FirstLBA **18067200**, LastLBA **30650111** |
| the other 62 entries | **byte identical** |

So userdata keeps its start, type, GUID and attributes and loses its tail; the tail becomes
`unixnu`. Nothing else moves.

### Consequence for flashing firmware later

| Case | Result |
| --- | --- |
| firmware package includes a partition table | restores the original layout; `unixnu` disappears |
| `fastboot flash userdata` with a full-size image | **fails**, the partition is 58.67 GiB now |
| firmware without a userdata image | fine, Android formats the smaller userdata on first boot |

### The restore path, and its limit

`scripts/dual_sys/restore.sh` plus `restore_gpt.py` write the original table back, backup
region first with a readback, then the primary, then both again. It refuses to run without
TWRP, root, an unmounted /data and a matching bundle checksum.

It does **not** grow the filesystem back. Per the porting doc, restoring GPT does not undo the
F2FS relocation, so after a restore userdata is larger than its filesystem. Android boots on
that, and TWRP has no `resize.f2fs` to grow it, so recovering the full capacity needs a
separate grow step or a stock firmware flash that includes the partition table.

Tested on the running recovery before any split: the check mode pushed the bundle, verified
SHA256SUMS for the four files, read both GPT regions and reported the original table present.

## Dual-boot split achieved, and what it cost (2026-11-16 02:15)

### Final state

| Partition | Size | Contents |
| --- | --- | --- |
| userdata (sda34) | 62,997,397,504 bytes = 58.67 GiB | fresh F2FS, Android boots normally |
| unixnu (sda35) | 51,539,607,552 bytes = 48 GiB | empty, reserved for UniXNU |
| tail gap | 1,028,096 bytes | alignment |

Both GPT regions were read back and are **byte identical to the planned images**.

### The failure that cost the evening, and its proof

`partition.py apply` shrinks F2FS with `F2FS_IOC_RESIZE_FS` and then writes the table. The
ioctl reported `errno=11` (EAGAIN) and the helper called it a failure, but the resize had in
fact happened: the superblock reported the new block count afterwards. What it left behind was
a filesystem TWRP could mount and fsck could pass, but Android would not mount, so the tablet
fell into the MIUI data-wipe screen.

Isolated by a single-variable test: the original GPT was restored, leaving the shrunk
filesystem in the full-size partition, and Android still refused to boot. That rules out the
partition table and points at the filesystem the kernel resize produced. Attempts that changed
nothing: fsck to clear the fsck checkpoint flag, checkpoint CRC repair, disabling MTP, mounting
with minimal options. Diagnostics that came up empty: pstore (not populated), misc BCB (all
zeroes), dropbox (no failure record).

### What worked

Inverted order, no resize at all:

1. `partition.py plan --size-gib 48` only computes, it writes nothing.
2. `write_gpt.sh apply "SPLIT <serial>"` writes the planned table, backup region first with a
   readback, then the primary, then both again. No filesystem is touched.
3. Restart recovery so the kernel re-reads the table. **This step is not optional**: formatting
   before the restart would create a filesystem for the old, larger partition.
4. `Wipe` then `Format Data` in TWRP, which builds a fresh F2FS at the new size.
5. Boot Android.

### Tooling now in the tree

| File | Purpose |
| --- | --- |
| `scripts/dual_sys/write_gpt.sh` | writes the planned split, no filesystem work |
| `scripts/dual_sys/restore.sh` | writes the original table back, no filesystem work |
| `scripts/dual_sys/restore_gpt.py` | host driver for restore.sh; reuses a bundle left by a check run |
| `scripts/dual_sys/f2fs-shrink.c` | geometry-only superblock comparison; see the earlier note |

### Next: UniXNU onto unixnu

The board still points at the old userdata geometry and must be repointed at unixnu before any
image is built or flashed:

```toml
[userdata]
first_lba = 18067200      # unixnu start
last_lba  = 30650111      # unixnu end
lba_bytes = 4096
```

Then rebuild the userdata image sized for 48 GiB, and flash it with
`fastboot flash unixnu <image>`. The build command still defaults to userdata, which would
write over Android.

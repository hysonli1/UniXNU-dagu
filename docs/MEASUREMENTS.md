# Measured facts: dagu (22081281AC)

> **文档定位**：设备实测值（身份、内存、UFS 分区几何、显示/输入）。**当前状态见 `_work/modules/dualsys/status.md`**；日期/环境以文中标注为准（旧文档可能来自旧机器环境）。

All values were read from the target tablet over adb (root) on 2026-11-14. Nothing was copied from other boards.

## Identity
- model 22081281AC, device dagu, HyperOS OS2.0.10.0.ULZCNXM, active slot _a
- bootloader unlocked: verifiedbootstate=orange, flash.locked=0
- soc_id 356, revision 2.1 (SM8250-AC), 8 CPUs

## Memory (/proc/meminfo, /proc/iomem)
- MemTotal 7791676 kB: the 8 GB model
- System RAM spans 0x80000000 to 0x27fffffff (8 GiB window) with holes for carveouts
- iomem ranges: 80894000-808fffff, 85e00000-861fffff, 8681c000-868fffff, 92700000-b03fffff, b1400000-bbafffff, c0000000-ffbfffff, ffc20000-27fffffff
- These are kernel-visible ranges only. The DTS memory node and reservations must be taken from the stock FDT (inputs/stock.fdt).

## Storage (UFS 1d84000.ufshc)

**Current layout after the dual-boot split (2026-11-16).** The values below the table are the
pre-split measurements, kept because they explain how the split was derived; do not use them
as the live geometry.

| Partition | GPT entry | First LBA | Last LBA | Bytes |
| --- | --- | --- | --- | --- |
| userdata | 34 | 2686976 | 18067199 | 62,997,397,504 |
| unixnu | 35 | 18067200 | 30650111 | 51,539,607,552 |

- sda is the main LUN, logical block 4096 bytes, 30650368 blocks
- GPT header at LBA 1: 64 entries of 128 bytes, first usable LBA 6, last usable LBA 30650362,
  backup header LBA 30650367. The usable range did not change in the split.
- super is sda29, boot/vendor_boot/dtbo/abl/vbmeta are on sde
- `board.toml` `[userdata]` now carries the unixnu range, not the old userdata one.

### Pre-split measurements (historical)

- userdata was sda34, GPT entry 34: first_lba 2686976, last_lba 30650362, lba_bytes 4096
  (27963387 blocks, 114538033152 bytes, about 106.7 GiB)
- Cross-check: sysfs start 21495808 and size 223707096 in 512-byte units divided by 8 give the
  same values. The split preserved this start; only the end moved.

## Display and input
- panel 1600x2560, density 320
- touch: himax-touchscreen and himax-stylus (not Novatek); also Xiaomi keyboard, pen and gpio-keys devices

## Files (kept out of git)
- inputs/stock.fdt sha256 11debe3bfdbd6b3fde6ada8a70099736fd3795621a94eafdd225e2479b929784 (939166 bytes, from /sys/firmware/fdt)
- boot_a.img sha256 114ef87eacea7589e06e7175497d3ea4e7c5b825b7bf3bbbc73e5a2698d0c292 (192 MiB)
- vendor_boot_a.img sha256 ba3436711a97dcf8eab60b1a5d300079e54dbb1a7b6a79a3445fe039d3dcc863 (96 MiB)
- dtbo_a.img sha256 184e68dfad422f9aec9b74c396ba7184f927b8547c6bf9e55e7f7069e6b90876 (32 MiB)
- Backups are on the Windows host under dagu-measured/meas. Hashes verified equal on device and host.

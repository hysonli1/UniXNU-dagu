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


# dagu porting log

Xiaomi Pad 5 Pro 12.4 (dagu), SM8250-AC, iPadOS 17.7.11 21H461.
Started from scratch from UniXNU/examples/device. The old unixnu-dagu project is not reused.

## Step 1: create device repo from template
- Copied examples/device to UniXNU-dagu, renamed configs/dagu_defconfig and dts/dagu.dts.
- Purpose: the device repo holds board-specific facts (RAM, panel, touch, firmware paths).
- Status: template placeholders still unfilled.

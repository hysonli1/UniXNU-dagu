# Stock FDT analysis

Source: inputs/stock.fdt (from /sys/firmware/fdt on the tablet), sha256 11debe3bfdbd6b3fde6ada8a70099736fd3795621a94eafdd225e2479b929784, FDT version 17, 4558 nodes. Parsed with tools/parse_fdt.py (stdlib only; the Mac has no dtc).

## Root
- model: Qualcomm Technologies, Inc. xiaomi dagu
- compatible: qcom,kona-mtp / qcom,kona / qcom,mtp
- qcom,msm-id: 356 0x20001 (kona v2.1, SM8250-AC); qcom,board-id: 0x33 = 51

## Memory
- /memory reg bank0: 0x80000000 size 0x3bb00000 (to 0xbbb00000)
- /memory reg bank1: 0xc0000000 size 0x1c0000000 (to 0x280000000)
- Total 0x1fbb00000 bytes, about 7.93 GiB; hole 0xbbb00000-0xc0000000
- OPEN: device-tree.md requires one contiguous DRAM range in the board DTS. Decide how to express two banks (contiguous window plus reservations, or a loader change) before filling dts/dagu.dts.

## Reserved memory (about 35 nodes, no-map unless noted)
- hyp 0x80000000+0x600000, xbl_aop 0x80600000+0x260000, cmd-db 0x80860000+0x20000, uefi log 0x80880000+0x14000, smem 0x80900000+0x200000, removed 0x80b00000+0x5300000
- PIL regions from 0x86200000 (camera, wlan fw, ipa, gpu, npu, video, cvp, cdsp, slpi, adsp, spss) up to 0x8e100000+0x4600000 (cdsp secure heap)
- cont_splash_region 0x9c000000+0x2300000 (original display takeover), dfps_data 0x9e300000+0x100000, disp_rdump 0xb0400000+0x1000000
- Note: node disp_rdump_region@9c000000 has reg 0xb0400000, so node name and reg disagree in the stock tree
- shared-dma-pool regions (adsp, sdsp, cdsp, mem_dump, sp, user_contig, qseecom, secure_display, cnss_wlan, cma) have size but no fixed address

## CPU
- 8 cpus, compatible qcom,kryo, reg 0x0,0x100,0x200,0x300,0x400,0x500,0x600,0x700
- capacity-dmips-mhz: cpu0-3 = 1024 (little), cpu4-7 = 0x766 = 1894 (big)

## Interrupts and power
- GICv3 /soc/interrupt-controller@17a00000: reg 0x17a00000+0x10000, 0x17a60000+0x100000, redistributor-stride 0x20000, 1 region
- /psci: arm,psci-1.0, method smc

## UFS
- ufshc@1d84000 reg 0x1d84000+0x3000, ICE 0x1d90000+0x8000, irq SPI 0x109, status ok
- ufsphy_mem@1d87000 qcom,ufs-phy-qmp-v4, reg 0x1d87000+0xe00, status ok
- ufshc_card and ufsphy_card are disabled

# dagu 硬件清单（stock FDT 实测）

> **文档定位**：dagu 硬件清单（从原厂 DTS/驱动/固件取的事实）。**当前状态见 `_work/modules/kernel/status.md`**；日期/环境以文中标注为准（旧文档可能来自旧机器环境）。

> 来源：`inputs/stock.fdt`（4559 个节点，`compatible = qcom,kona-mtp / qcom,kona`，`qcom,msm-id = 0x164/0x20001`）。
> 生成：`python3 scripts/fdt_inventory.py > docs/HW-INVENTORY.md`（本文件 = 精选参数在上，原始节点清单在下）。
> 本文只写**FDT 能回答**的东西；FDT 给不出的（运行时寄存器状态、vendor 固件、实际频率档）列在 §7。

## 1. SoC / 内存 / 保留区

| 项 | 值 |
|---|---|
| 平台 | `qcom,kona`（SM8250-AC，`qcom,msm-id = 0x00000164 0x00020001`） |
| DRAM bank0 | `0x80000000 + 0x3bb00000`（≈954 MiB；hyp/smem/PIL/splash 都在这里） |
| DRAM bank1 | `0xc0000000 + 0x1c0000000`（7 GiB，**XNU 目前只拥有这一块**） |
| splash / 帧缓冲 | `0x9C000000`（由 UEFI 交给内核，1600×2560、stride 6400 B） |

## 2. GPU（Adreno 650）

| 块 | 地址 | 备注 |
|---|---|---|
| `qcom,kgsl-3d0@3d00000` | `0x3d00000+0x40000`，另 `0x3d61000+0x800`(cx_dbgc)、`0x3de0000+0x10000`(rscc)、`0x3d8b000+0x2000`(isense)、`0x6900000+0x80000`(qdss) | IRQ SPI **300** `kgsl_3d0_irq`；时钟 `rbbmtimer_clk/mem_clk/mem_iface_clk/gmu_clk/gpu_cc_ahb/l3_vote` |
| `qcom,gmu@3d6a000` | `0x3d6a000+0x30000`，pdc_cfg `0xb290000+0x10000`，pdc_seq `0xb490000+0x10000` | IRQ **304** `kgsl_hfi_irq` / **305** `kgsl_gmu_irq` |
| `kgsl-smmu@3da0000` | `0x3da0000+0x10000` + TCU `0x3dc2000+0x20` | `qcom,qsmmu-v500`，10 个 IRQ（0x2a0–0x2ad） |
| GPU 上下文 | `gmu_kernel` / `gmu_user` 各有 `iommus` | 见原始清单 `iommus = <… 0x400>` |
| OPP 表 | `qcom,gpu-pwrlevels-0..N` 七档 305/400/441.6/490/525/587/670 MHz | **bin0 顶频 587 MHz**；`A650GmuBuildStartup` 的硬编码表与之一致 |

**固件（本轮已从公开源取到，供格式/装载验证用）**

| 文件 | 大小 | sha256 | 说明 |
|---|---|---|---|
| `a650_gmu.bin` | 41548 B | `df79fa8482fcc7587bb239b9c9e2b24bce4729893b990fe3f82b30da8175b01c` | GMU 镜像，与 `A650Gmu` kit 期望体积一致 |
| `a650_sqe.fw` | 31964 B | `c863ceac3a823af215205d7803776bfdc68098c2c2a5d2fd05b4aa77cd336b4b` | CP/SQE 固件；**装载时不跳过首 dword** |
| `a650_zap.mbn` | 13964 B | `0624d84e0ecc5e08dce55e33c4e0e34a4c1221bb8b9b2716c699a2cb79fe99de` | **仅格式参考**；本机 ZAP 由 TZ 验签，需从 vendor 分区取 |

来源：Debian `firmware-qcom-soc_20261019-1_all.deb` 的 `data.tar.xz`（`lib/firmware/qcom/…`）。实体已放在
`UniXNU/.cache/firmware/gpu/`，`proprietary-files.txt` 待登记。

## 3. 显示 / 背光

- 显示控制器：`qcom,mdss_mdp@ae00000`（SDE）、`qcom,mdss_rotator@aea8800`；SMMU 上下文 `qcom,smmu_sde_unsec_cb` / `smmu_sde_sec_cb` / `smmu_rot_unsec_cb`。
- DSI / 面板供电：pinctrl `pmx_sde/sde_dsi_active|suspend`、`dsi1_*`、`display_panel_enp_default`、`enn_default`、`avdd_default`、`vci_default`。
- **背光：KTZ8866 ×2** —— `i2c@a84000/ktz8866@11`（`ktz,ktz8866b`）与 `i2c@a8c000/ktz8866@11`（`ktz,ktz8866a`）。
- 面板：FDT 里只有通用 panel 模板集合（`sw43404*`、`sharp_4k_dsc*` 等），**没有** `mdss-dsi-panel-name` ⇒ 实际面板由 vendor/UEFI 选定。我们的显示路径用 UEFI 的 GOP 帧缓冲，**不需要面板驱动**，只需要背光。

## 4. 触控

- `/soc/spi@990000/himax_ts@0`，`compatible = himax,hxcommon` ⇒ **Himax 触控，挂在 QUP SPI `0x990000`**。
- 同控制器族：`spi@980000/984000/988000/98c000/994000/998000/99c000/a80000/a84000/a88000`。

## 5. 音频

- Codec：**WCD938x**（pinctrl `wcd938x_reset_active/sleep`）。
- Macro：`bolero-cdc/tx-macro@3220000` + `tx_swr_master`（`qcom,swr-mstr`），rx/va macro 同构。
- 功放通路：`qcom,msm-dai-cdc-dma` 下的 `wsa-cdc-dma-{0,1}-rx/tx`、`wsa-cdc-dma-2-tx` ⇒ WSA881x。
- 完整节点见下方原始清单「音频」一节。

## 6. 视频 / NPU

- 视频：`qcom,venus@aab0000`（legacy venus 节点）+ `qcom,vidc@aa00000`（新 vidc 节点）+ 互连 `slv-qhs-venus-cfg`。
- NPU：`qcom,glink/cdsp`（含 `cdsp_qrtr`、`msm_cdsprm_rpmsg`）、`thermal-zones/npu-step`、`qcom,cdsp-cdsp-l3-lat`。
- 注意：**FDT 里出现的固件文件名只有一个** `CAMERA_ICP.elf`（camera 的 ICP），GPU/视频/音频的固件名不在 FDT 里 —— 它们在 vendor 的 `/vendor/etc/` 或 vendor 内核里，所以要靠设备侧 dump（§7）。

## 7. 仍需设备侧确认（FDT 给不出）

1. `dmesg | grep -iE 'kgsl|adreno|gmu|zap|smmu|iommu'` —— ZAP 是否加载成功、GMU 固件版本、SMMU 实际 stream 用法。
2. kgsl sysfs：`gpu_model`、`gpu_speed_bin`、`devfreq/available_frequencies`、`power_levels`。
3. `cat /proc/iomem` —— `0x3d00000 / 0x3d6a000 / 0x3da0000 / 0x8681a000 / 0x80860000` 是否被保留/被谁占用。
4. vendor 分区里**本机签名**的 ZAP（`/vendor/firmware_mnt/image/a650_zap.{mdt,b02,mbn}`）+ 同目录的 `a650_gmu.bin`、`a650_sqe.fw`。
5. KTZ8866 的亮度编码与上限（FDT 只有节点，`max_level` 在 vendor dtsi）。
6. Himax 触控的 SPI 频率/`spi-cpha`、复位/中断引脚、是否需要固件（FDT 的 `himax_ts@0` 只有 compatible）。

---

# 原始节点清单（`scripts/fdt_inventory.py` 输出）

## 8. 设备侧实测（2026-11-18，Android 侧 `su` 直读）

平板 Android（HyperOS 2.0.10.0.ULZCNXM / Android 14）仍可启动，以下是在**运行中的系统**里读到的，
补上了 §7 的大部分未知项。

### 8.1 GPU 固件（真机版，已拉取）

| 文件 | 大小 | sha256 | 与公开版比较 |
|---|---|---|---|
| `a650_gmu.bin` | 41548 B | `df79fa84…8175b01c` | **与 Debian 版完全相同** ⇒ GMU 固件通用 |
| `a650_sqe.fw` | **31632 B** | `b4c27420…f4460487` | Debian 版 31964 B（另一版本）；**与预案 alioth 记录一致** |
| `a650_zap.mdt` | 6860 B | `cd18c396…5c5a3650` | ELF 头（`7f 45 4c 46`），PIL 分段装载用 |
| `a650_zap.b00` | 148 B | `ec9b9d5a…c95e0947` | 同上（ELF 片段） |
| `a650_zap.b01` | 6712 B | `89462c91…603a4c2d` | 同上 |
| `a650_zap.b02` | 1676 B | `a415e545…d5873113` | 同上 |
| `a650_zap.elf` | **13964 B** | `8c914261…4afa4112` | 合并后的本机签名镜像；与 Debian `.mbn` **同尺寸不同哈希** |

结论：SQE/ZAP 用真机版（设备签名），GMU 用哪个都一样。落点 `hw-dump/fw/`（本机），
`UniXNU/.cache/firmware/gpu/device/`（构建用）。

### 8.2 GPU 运行参数

| 项 | 值 | 来源 |
|---|---|---|
| `gpu_model` | **`Adreno650v3`** | `/sys/class/kgsl/kgsl-3d0/gpu_model` |
| 可用频率 | **670 / 587 / 525 / 490 / 441.6 / 400 / 305 MHz**（顶档 670 可用） | `devfreq/available_frequencies` |
| 当前/上限 | `cur_freq 305 MHz`、`max_freq 670 MHz`，governor `msm-adreno-tz` | 同上 |
| `gpu_speed_bin` | 空（sysfs 未暴露） | 需另查 dmesg 或 `/proc/device-tree` 的 `qcom,highest-bank-bit` 等 |
| iomem | `03d00000-03d3ffff : kgsl-3d0`、`03da0000-03daffff : base`（SMMU） | `/proc/iomem` |

- 注意：Android 实测能跑 **670 MHz**，说明 §2 里"bin0 顶频 587"只是 FDT 的 pwrlevels-0 表，
  本机实际 speed-bin 不是 0。移植时应按 devfreq 的实际表（670 顶档）配 OPP。

### 8.3 显示 / 背光

| 项 | 值 |
|---|---|
| `/sys/class/backlight` | **`KTZ8866A`、`KTZ8866B`、`panel0-backlight`** |
| `max_brightness` | 三者都是 **2047**（当前 8） |
| i2c 绑定 | `5-0011` = `ktz8866b`、`6-0011` = `ktz8866a`（对应 FDT 的 `i2c@a84000`/`a8c000`） |
| DSI 控制器 | `mdss_dsi_ctrl0@ae94000`、`ctrl1@ae96000`、`phy0@ae94400`、`phy1@ae96400`、`pll@ae94900`/`ae96900` |

### 8.4 触控

| 项 | 值 |
|---|---|
| 设备 | `spi0.0`，`modalias = spi:hxcommon` ⇒ **Himax（hxcommon 协议）** |
| 坐标 | `himax,display-coords = <0 1600 0 2560>`、`himax,panel-coords` 同 |
| GPIO | `himax,irq-gpio = <101 39 8200>`、`himax,rst-gpio = <101 100 0>`（待用 DTS 原文确认字段含义） |
| 游戏参数 | `himax,touch-game-param-config1..3` 各 5 个 cell |

### 8.5 运行中的设备树

`/sys/firmware/fdt` 拉下来 **939166 B，与 `inputs/stock.fdt` 字节数完全一致** ⇒ §1–6 的 FDT 清单
就是真机 DT，无需另找 DTS。

### 8.6 小米开源内核仓（`dagu-s-oss`）有什么

已稀疏 clone（`/tmp/dagu-oss`，17 MB）。`arch/arm64/boot/dts` 下**没有 dagu DTS**（只有通用
`kona-mtp.dtsi`）；dagu 专属内容是 `arch/arm64/configs/vendor/dagu_user_defconfig`（vendor 内核配置）
和 840 个 `*_dagu` 路径，主要是电源/USB：`bq27z561_fg_dagu.c`、`dual_fuel_gauge_class_dagu.c`、
`qpnp-smb5-dagu.c`、`smb5-lib-dagu.c`、`step-chg-jeita-dagu.c`、`bq2597x_charger_dagu.c`、
`cp_qc30_dagu.c`、`pd_policy_manager_dagu.c`、`drivers/usb_dagu/`。

→ DTS 真来源是 `dtbo.img` 或运行 DT（已确认一致），不在这份开源仓里。

### 8.7 仍然缺的一条

dmesg 环已滚过（21905 行，无 kgsl/zap/gmu/smmu 早期行）。要 ZAP 是否被 TZ 接受、GMU 固件版本、
SMMU 实际 stream 用法，需要**重启一次 Android 后立刻抓** `dmesg`。
### 8.8 开机 dmesg（重启后立即抓，`hw-dump/dmesg-boot.txt`，11838 行）

**GPU 固件的装载路径（关键）**

| 组件 | 谁装载 | 证据 |
|---|---|---|
| ZAP (`a650_zap.mdt` + `.b02`) | **`subsys-pil-tz soc:qcom,kgsl-hyp`**（TZ 介导的 PIL），ueventd 提供固件 | `a650_zap: loading from 0x00000000ea300000 to 0x00000000ea301000` |
| SQE (`a650_sqe.fw`) | **kgsl 自己**（`request_firmware`，走 sysfs fallback） | `kgsl kgsl-3d0: Falling back to syfs fallback for: a650_sqe.fw` |
| GMU (`a650_gmu.bin`) | 同上 | 同上行 + `ueventd: loading ... a650_gmu.bin` |

> ⇒ **ZAP 不是我们随便塞进 BO 就能用的**：vendor 内核通过 `subsys-pil-tz`（SCM/TZ）把它认证并映射到 `0xea300000`。
> 我们的 XNU 侧只有三条路：①实现等价的 SCM PIL 调用；②改用 BO + SCM 传物理地址（`unixnu-adreno6xx` 的做法）；
> ③先假设 TZ 已在上游（Android）装载过、我们复用其映射（不可靠）。这条要在 P0/P1 之前定方案。

**SMMU / IOMMU**

| 项 | 值 |
|---|---|
| GPU SMMU | `arm-smmu 3da0000.kgsl-smmu`：non-coherent table walk、`IDR0.CTTW overridden by FW`、**stream matching with 6 register groups** |
| GMU 上下文 | `gmu_user` → group 32，`gmu_kernel` → group 33（都挂在 `3da0000.kgsl-smmu`） |
| GFX 上下文 | `gfx3d_user` → group 34，`gfx3d_secure` → group 35 |
| 应用侧 SMMU | `15000000.apps-smmu`，87 register groups（与 GPU 无关，但同 SoC） |

**电源 / 时钟**

| 项 | 值 |
|---|---|
| GPUCC | `gpu_cc-kona 3d90000.qcom,gpucc: Registered GPU CC clocks` |
| GDSC | `gpu_cx_gdsc` 寄存器 **`0x3d9106c`**，供电 `pm8150_s3`；`gpu_gx_gdsc` 寄存器 **`0x3d9100c`**，供电 `pm8150a_s1` |
| kgsl 供电 | `kgsl-3d0` 消费 regulator.62 / .63（对应上面两路） |
| PIL 预留区 | `reserved-memory/pil_gpu_region@8681a000`（`removed-dma-pool`，即 no-map） |

**面板（终于确定型号）**

```
[drm:dsi_display_bind] [msm-dsi-info]: Successfully bind display panel
    'qcom,mdss_dsi_l81a_42_04_0a_dual_dphy_video'
```

- 面板 = **L81A，dual-DPHY、video 模式**（`qcom,mdss_dsi_l81a_42_04_0a_dual_dphy_video`）
- DSI PLL = 7nm 版本（`dsi_pll_clock_register_7nm`，`ssc disable due to qcom,dsi-pll-ssc-disable`）
- 显示 RSC：`sde_rsc af20000.qcom,sde_rscc`（RSC init OK）

**背光**

```
ktz8866 5-0011: KTZ8866B ...     ktz8866 6-0011: KTZ8866A ...
```

- i2c **5** = KTZ8866B，i2c **6** = KTZ8866A（对应 FDT 的 `i2c@a84000` / `i2c@a8c000`），两者都注册成 backlight 设备，max_brightness 2047。

**其它**

- `virt zone: sensor[gpuss-1-usr] read error:-22`（虚拟传感器缺项，无害）
- `minidump-id not found for a650_zap`（minidump 未配置，不影响 R/W）
- 早期 dmesg 里没有 kgsl 的 GMU/HFI 成功日志（MIUI 收敛了打印），所以"GMU 启动到哪一步"仍需我们在 XNU 侧自己打点。

# dagu 硬件清单（来源 `inputs/stock.fdt`，4559 个节点）

- `/`

## GPU（kgsl/adreno）（62）

- `/soc/qcom,gpucc@3d90000`
    - compatible: `qcom,gpucc-kona, syscon`
    - reg: `0x3d90000+0x9000`
- `/soc/kgsl-smmu@3da0000`
    - compatible: `qcom,qsmmu-v500`
    - reg: `0x3da0000+0x10000, 0x3dc2000+0x20`
    - interrupts: `0x0 0x2a0 0x4 0x0 0x2a1 0x4 0x0 0x2a6 0x4 0x0 0x2a7 0x4 0x0 0x2a8 0x4 0x0 0x2a9 0x4 0x0 0x2aa 0x4 0x0 0x2ab 0x4 0x0 0x2ac 0x4 0x0 0x2ad 0x4`
    - clock-names: `gcc_gpu_memnoc_gfx, gcc_gpu_snoc_dvm_gfx, gpu_cc_ahb`
- `/soc/kgsl_iommu_test_device`
    - compatible: `iommu-debug-test`
    - iommus: `0x182 0x7 0x0`
    - qcom,iommu-dma: `0x64697361 0x626c6564`
- `/soc/kgsl_iommu_coherent_test_device`
    - compatible: `iommu-debug-test`
    - iommus: `0x182 0x9 0x0`
    - qcom,iommu-dma: `0x64697361 0x626c6564`
- `/soc/qcom,kgsl-hyp`
    - compatible: `qcom,pil-tz-generic`
- `/soc/qcom,kgsl-busmon`
    - compatible: `qcom,kgsl-busmon`
    - label: `kgsl-busmon`
- `/soc/qcom,gpubw`
    - compatible: `qcom,devbw-ddr`
- `/soc/qcom,kgsl-3d0@3d00000`
    - compatible: `qcom,kgsl-3d0, qcom,kgsl-3d`
    - reg: `0x3d00000+0x40000, 0x3d61000+0x800, 0x3de0000+0x10000, 0x3d8b000+0x2000, 0x6900000+0x80000`
    - interrupts: `0x0 0x12c 0x4`
    - interrupt-names: `kgsl_3d0_irq`
    - clock-names: `rbbmtimer_clk, mem_clk, mem_iface_clk, gmu_clk, gpu_cc_ahb, l3_vote`
    - label: `kgsl-3d0`
- `/soc/qcom,kgsl-3d0@3d00000/qcom,gpu-bus-table-0`
    - compatible: `qcom,gpu-bus-table, qcom,gpu-bus-table-ddr7`
- `/soc/qcom,kgsl-3d0@3d00000/qcom,gpu-bus-table-1`
    - compatible: `qcom,gpu-bus-table, qcom,gpu-bus-table-ddr8`
- `/soc/qcom,kgsl-3d0@3d00000/qcom,gpu-mempools`
    - compatible: `qcom,gpu-mempools`
- `/soc/qcom,kgsl-3d0@3d00000/qcom,gpu-mempools/qcom,gpu-mempool@0`
    - reg: `0x0+0x0`
- `/soc/qcom,kgsl-3d0@3d00000/qcom,gpu-mempools/qcom,gpu-mempool@1`
    - reg: `0x1+0x0`
- `/soc/qcom,kgsl-3d0@3d00000/qcom,gpu-mempools/qcom,gpu-mempool@2`
    - reg: `0x2+0x0`
- `/soc/qcom,kgsl-3d0@3d00000/qcom,gpu-mempools/qcom,gpu-mempool@3`
    - reg: `0x3+0x0`
- `/soc/qcom,kgsl-3d0@3d00000/qcom,gpu-pwrlevel-bins`
    - compatible: `qcom,gpu-pwrlevel-bins`
- `/soc/qcom,kgsl-3d0@3d00000/qcom,gpu-pwrlevel-bins/qcom,gpu-pwrlevels-0`
- `/soc/qcom,kgsl-3d0@3d00000/qcom,gpu-pwrlevel-bins/qcom,gpu-pwrlevels-0/qcom,gpu-pwrlevel@0`
    - reg: `0x0+0x0`
- `/soc/qcom,kgsl-3d0@3d00000/qcom,gpu-pwrlevel-bins/qcom,gpu-pwrlevels-0/qcom,gpu-pwrlevel@1`
    - reg: `0x1+0x0`
- `/soc/qcom,kgsl-3d0@3d00000/qcom,gpu-pwrlevel-bins/qcom,gpu-pwrlevels-0/qcom,gpu-pwrlevel@2`
    - reg: `0x2+0x0`
- `/soc/qcom,kgsl-3d0@3d00000/qcom,gpu-pwrlevel-bins/qcom,gpu-pwrlevels-0/qcom,gpu-pwrlevel@3`
    - reg: `0x3+0x0`
- `/soc/qcom,kgsl-3d0@3d00000/qcom,gpu-pwrlevel-bins/qcom,gpu-pwrlevels-0/qcom,gpu-pwrlevel@4`
    - reg: `0x4+0x0`
- `/soc/qcom,kgsl-3d0@3d00000/qcom,gpu-pwrlevel-bins/qcom,gpu-pwrlevels-0/qcom,gpu-pwrlevel@5`
    - reg: `0x5+0x0`
- `/soc/qcom,kgsl-3d0@3d00000/qcom,gpu-pwrlevel-bins/qcom,gpu-pwrlevels-0/qcom,gpu-pwrlevel@6`
    - reg: `0x6+0x0`
- `/soc/qcom,kgsl-3d0@3d00000/qcom,gpu-pwrlevel-bins/qcom,gpu-pwrlevels-1`
- `/soc/qcom,kgsl-3d0@3d00000/qcom,gpu-pwrlevel-bins/qcom,gpu-pwrlevels-1/qcom,gpu-pwrlevel@0`
    - reg: `0x0+0x0`
- `/soc/qcom,kgsl-3d0@3d00000/qcom,gpu-pwrlevel-bins/qcom,gpu-pwrlevels-1/qcom,gpu-pwrlevel@1`
    - reg: `0x1+0x0`
- `/soc/qcom,kgsl-3d0@3d00000/qcom,gpu-pwrlevel-bins/qcom,gpu-pwrlevels-1/qcom,gpu-pwrlevel@2`
    - reg: `0x2+0x0`
- `/soc/qcom,kgsl-3d0@3d00000/qcom,gpu-pwrlevel-bins/qcom,gpu-pwrlevels-1/qcom,gpu-pwrlevel@3`
    - reg: `0x3+0x0`
- `/soc/qcom,kgsl-3d0@3d00000/qcom,gpu-pwrlevel-bins/qcom,gpu-pwrlevels-1/qcom,gpu-pwrlevel@4`
    - reg: `0x4+0x0`
- `/soc/qcom,kgsl-3d0@3d00000/qcom,gpu-pwrlevel-bins/qcom,gpu-pwrlevels-1/qcom,gpu-pwrlevel@5`
    - reg: `0x5+0x0`
- `/soc/qcom,kgsl-3d0@3d00000/qcom,gpu-pwrlevel-bins/qcom,gpu-pwrlevels-1/qcom,gpu-pwrlevel@6`
    - reg: `0x6+0x0`
- `/soc/qcom,kgsl-3d0@3d00000/qcom,gpu-pwrlevel-bins/qcom,gpu-pwrlevels-1/qcom,gpu-pwrlevel@7`
    - reg: `0x7+0x0`
- `/soc/qcom,kgsl-3d0@3d00000/qcom,gpu-pwrlevel-bins/qcom,gpu-pwrlevels-2`
- `/soc/qcom,kgsl-3d0@3d00000/qcom,gpu-pwrlevel-bins/qcom,gpu-pwrlevels-2/qcom,gpu-pwrlevel@0`
    - reg: `0x0+0x0`
- `/soc/qcom,kgsl-3d0@3d00000/qcom,gpu-pwrlevel-bins/qcom,gpu-pwrlevels-2/qcom,gpu-pwrlevel@1`
    - reg: `0x1+0x0`
- `/soc/qcom,kgsl-3d0@3d00000/qcom,gpu-pwrlevel-bins/qcom,gpu-pwrlevels-2/qcom,gpu-pwrlevel@2`
    - reg: `0x2+0x0`
- `/soc/qcom,kgsl-3d0@3d00000/qcom,gpu-pwrlevel-bins/qcom,gpu-pwrlevels-2/qcom,gpu-pwrlevel@3`
    - reg: `0x3+0x0`
- `/soc/qcom,kgsl-3d0@3d00000/qcom,gpu-pwrlevel-bins/qcom,gpu-pwrlevels-2/qcom,gpu-pwrlevel@4`
    - reg: `0x4+0x0`
- `/soc/qcom,kgsl-3d0@3d00000/qcom,gpu-pwrlevel-bins/qcom,gpu-pwrlevels-2/qcom,gpu-pwrlevel@5`
    - reg: `0x5+0x0`
- `/soc/qcom,kgsl-3d0@3d00000/qcom,gpu-pwrlevel-bins/qcom,gpu-pwrlevels-3`
- `/soc/qcom,kgsl-3d0@3d00000/qcom,gpu-pwrlevel-bins/qcom,gpu-pwrlevels-3/qcom,gpu-pwrlevel@0`
    - reg: `0x0+0x0`
- `/soc/qcom,kgsl-3d0@3d00000/qcom,gpu-pwrlevel-bins/qcom,gpu-pwrlevels-3/qcom,gpu-pwrlevel@1`
    - reg: `0x1+0x0`
- `/soc/qcom,kgsl-3d0@3d00000/qcom,gpu-pwrlevel-bins/qcom,gpu-pwrlevels-3/qcom,gpu-pwrlevel@2`
    - reg: `0x2+0x0`
- `/soc/qcom,kgsl-3d0@3d00000/qcom,gpu-pwrlevel-bins/qcom,gpu-pwrlevels-3/qcom,gpu-pwrlevel@3`
    - reg: `0x3+0x0`
- `/soc/qcom,kgsl-3d0@3d00000/qcom,gpu-pwrlevel-bins/qcom,gpu-pwrlevels-3/qcom,gpu-pwrlevel@4`
    - reg: `0x4+0x0`
- `/soc/qcom,kgsl-3d0@3d00000/qcom,gpu-pwrlevel-bins/qcom,gpu-pwrlevels-3/qcom,gpu-pwrlevel@5`
    - reg: `0x5+0x0`
- `/soc/qcom,kgsl-3d0@3d00000/qcom,gpu-pwrlevel-bins/qcom,gpu-pwrlevels-3/qcom,gpu-pwrlevel@6`
    - reg: `0x6+0x0`
- `/soc/qcom,kgsl-3d0@3d00000/qcom,gpu-pwrlevel-bins/qcom,gpu-pwrlevels-3/qcom,gpu-pwrlevel@7`
    - reg: `0x7+0x0`
- `/soc/qcom,kgsl-3d0@3d00000/qcom,gpu-pwrlevel-bins/qcom,gpu-pwrlevels-4`
- `/soc/qcom,kgsl-3d0@3d00000/qcom,gpu-pwrlevel-bins/qcom,gpu-pwrlevels-4/qcom,gpu-pwrlevel@0`
    - reg: `0x0+0x0`
- `/soc/qcom,kgsl-3d0@3d00000/qcom,gpu-pwrlevel-bins/qcom,gpu-pwrlevels-4/qcom,gpu-pwrlevel@1`
    - reg: `0x1+0x0`
- `/soc/qcom,kgsl-3d0@3d00000/qcom,gpu-pwrlevel-bins/qcom,gpu-pwrlevels-4/qcom,gpu-pwrlevel@2`
    - reg: `0x2+0x0`
- `/soc/qcom,kgsl-3d0@3d00000/qcom,gpu-pwrlevel-bins/qcom,gpu-pwrlevels-4/qcom,gpu-pwrlevel@3`
    - reg: `0x3+0x0`
- `/soc/qcom,kgsl-3d0@3d00000/qcom,gpu-pwrlevel-bins/qcom,gpu-pwrlevels-4/qcom,gpu-pwrlevel@4`
    - reg: `0x4+0x0`
- `/soc/qcom,kgsl-3d0@3d00000/qcom,gpu-pwrlevel-bins/qcom,gpu-pwrlevels-4/qcom,gpu-pwrlevel@5`
    - reg: `0x5+0x0`
- `/soc/qcom,kgsl-3d0@3d00000/qcom,gpu-pwrlevel-bins/qcom,gpu-pwrlevels-4/qcom,gpu-pwrlevel@6`
    - reg: `0x6+0x0`
- `/soc/qcom,kgsl-3d0@3d00000/qcom,gpu-pwrlevel-bins/qcom,gpu-pwrlevels-4/qcom,gpu-pwrlevel@7`
    - reg: `0x7+0x0`
- `/soc/qcom,kgsl-iommu@3da0000`
    - compatible: `qcom,kgsl-smmu-v2`
    - reg: `0x3da0000+0x10000`
    - clock-names: `gcc_gpu_memnoc_gfx, gcc_gpu_snoc_dvm_gfx, gpu_cc_ahb`
- `/soc/qcom,kgsl-iommu@3da0000/gfx3d_user`
    - compatible: `qcom,smmu-kgsl-cb`
    - label: `gfx3d_user`
    - iommus: `0x182 0x0 0x401`
    - qcom,iommu-dma: `0x64697361 0x626c6564`
- `/soc/qcom,kgsl-iommu@3da0000/gfx3d_secure`
    - compatible: `qcom,smmu-kgsl-cb`
    - label: `gfx3d_secure`
    - iommus: `0x182 0x2 0x400`
    - qcom,iommu-dma: `0x64697361 0x626c6564`
- `/soc/qcom,gmu@3d6a000`
    - compatible: `qcom,gpu-gmu`
    - reg: `0x3d6a000+0x30000, 0xb290000+0x10000, 0xb490000+0x10000`
    - interrupts: `0x0 0x130 0x4 0x0 0x131 0x4`
    - interrupt-names: `kgsl_hfi_irq, kgsl_gmu_irq`
    - clock-names: `gmu_clk, cxo_clk, axi_clk, memnoc_clk, gpu_cc_ahb, apb_pclk`
    - label: `kgsl-gmu`

## GPU SMMU / TBU（34）

- `/soc/qcom,ipa@1e00000/ipa_smmu_ap`
    - compatible: `qcom,ipa-smmu-ap-cb`
    - iommus: `0x47 0x5c0 0x0`
    - qcom,iommu-dma: `0x66617374 0x6d617000`
    - qcom,iommu-dma-addr-pool: `0x20000000 0x20000000`
- `/soc/qcom,ipa@1e00000/ipa_smmu_wlan`
    - compatible: `qcom,ipa-smmu-wlan-cb`
    - iommus: `0x47 0x5c1 0x0`
    - qcom,iommu-dma: `0x66617374 0x6d617000`
- `/soc/qcom,ipa@1e00000/ipa_smmu_uc`
    - compatible: `qcom,ipa-smmu-uc-cb`
    - iommus: `0x47 0x5c2 0x0`
    - qcom,iommu-dma: `0x66617374 0x6d617000`
    - qcom,iommu-dma-addr-pool: `0x20000000 0x20000000`
- `/soc/qcom,ipa@1e00000/ipa_smmu_11ad`
    - compatible: `qcom,ipa-smmu-11ad-cb`
    - iommus: `0x47 0x5c3 0x0`
- `/soc/kgsl-smmu@3da0000`
    - compatible: `qcom,qsmmu-v500`
    - reg: `0x3da0000+0x10000, 0x3dc2000+0x20`
    - interrupts: `0x0 0x2a0 0x4 0x0 0x2a1 0x4 0x0 0x2a6 0x4 0x0 0x2a7 0x4 0x0 0x2a8 0x4 0x0 0x2a9 0x4 0x0 0x2aa 0x4 0x0 0x2ab 0x4 0x0 0x2ac 0x4 0x0 0x2ad 0x4`
    - clock-names: `gcc_gpu_memnoc_gfx, gcc_gpu_snoc_dvm_gfx, gpu_cc_ahb`
- `/soc/kgsl-smmu@3da0000/gfx_0_tbu@3dc5000`
    - compatible: `qcom,qsmmuv500-tbu`
    - reg: `0x3dc5000+0x1000, 0x3dc2200+0x8`
- `/soc/kgsl-smmu@3da0000/gfx_1_tbu@3dc9000`
    - compatible: `qcom,qsmmuv500-tbu`
    - reg: `0x3dc9000+0x1000, 0x3dc2208+0x8`
- `/soc/apps-smmu@15000000`
    - compatible: `qcom,qsmmu-v500`
    - reg: `0x15000000+0x100000, 0x15182000+0x20`
    - interrupts: `0x0 0x40 0x4 0x0 0x41 0x4 0x0 0x61 0x4 0x0 0x62 0x4 0x0 0x63 0x4 0x0 0x64 0x4 0x0 0x65 0x4 0x0 0x66 0x4 0x0 0x67 0x4 0x0 0x68 0x4 0x0 0x69 0x4 0x0 0x6a 0x4 0x0 0x6b 0x4 0x0 0x6c 0x4 0x0 0x6d 0x4 0x0 0x6e 0x4 0x0 0x6f 0x4 0x0 0x70 0x4 0x0 0x71 0x4 0x0 0x72 0x4 0x0 0x73 0x4 0x0 0x74 0x4 0x0 0x75 0x4 0x0 0x76 0x4 0x0 0xb5 0x4 0x0 0xb6 0x4 0x0 0xb7 0x4 0x0 0xb8 0x4 0x0 0xb9 0x4 0x0 0xba 0x4 0x0 0xbb 0x4 0x0 0xbc 0x4 0x0 0xbd 0x4 0x0 0xbe 0x4 0x0 0xbf 0x4 0x0 0xc0 0x4 0x0 0x13b 0x4 0x0 0x13c 0x4 0x0 0x13d 0x4 0x0 0x13e 0x4 0x0 0x13f 0x4 0x0 0x140 0x4 0x0 0x141 0x4 0x0 0x142 0x4 0x0 0x143 0x4 0x0 0x144 0x4 0x0 0x145 0x4 0x0 0x146 0x4 0x0 0x147 0x4 0x0 0x148 0x4 0x0 0x149 0x4 0x0 0x14a 0x4 0x0 0x14b 0x4 0x0 0x14c 0x4 0x0 0x14d 0x4 0x0 0x14e 0x4 0x0 0x14f 0x4 0x0 0x150 0x4 0x0 0x151 0x4 0x0 0x152 0x4 0x0 0x153 0x4 0x0 0x154 0x4 0x0 0x155 0x4 0x0 0x156 0x4 0x0 0x157 0x4 0x0 0x158 0x4 0x0 0x159 0x4 0x0 0x18b 0x4 0x0 0x18c 0x4 0x0 0x18d 0x4 0x0 0x18e 0x4 0x0 0x18f 0x4 0x0 0x190 0x4 0x0 0x191 0x4 0x0 0x192 0x4 0x0 0x193 0x4 0x0 0x194 0x4 0x0 0x195 0x4 0x0 0x196 0x4 0x0 0x197 0x4 0x0 0x198 0x4 0x0 0x199 0x4 0x0 0x19c 0x4 0x0 0x1a2 0x4 0x0 0x1a3 0x4 0x0 0x1a5 0x4 0x0 0x1a7 0x4 0x0 0x1a8 0x4 0x0 0x1a9 0x4 0x0 0x2b2 0x4 0x0 0x2b3 0x4 0x0 0x2b4 0x4 0x0 0x2b5 0x4 0x0 0x2b6 0x4 0x0 0x2b7 0x4 0x0 0x2b8 0x4 0x0 0x2b9 0x4 0x0 0x2c3 0x4`
- `/soc/apps-smmu@15000000/anoc_1_tbu@15185000`
    - compatible: `qcom,qsmmuv500-tbu`
    - reg: `0x15185000+0x1000, 0x15182200+0x8`
- `/soc/apps-smmu@15000000/anoc_2_tbu@15189000`
    - compatible: `qcom,qsmmuv500-tbu`
    - reg: `0x15189000+0x1000, 0x15182208+0x8`
- `/soc/apps-smmu@15000000/mnoc_hf_0_tbu@1518d000`
    - compatible: `qcom,qsmmuv500-tbu`
    - reg: `0x1518d000+0x1000, 0x15182210+0x8`
- `/soc/apps-smmu@15000000/mnoc_hf_1_tbu@15191000`
    - compatible: `qcom,qsmmuv500-tbu`
    - reg: `0x15191000+0x1000, 0x15182218+0x8`
- `/soc/apps-smmu@15000000/compute_dsp_1_tbu@15195000`
    - compatible: `qcom,qsmmuv500-tbu`
    - reg: `0x15195000+0x1000, 0x15182220+0x8`
- `/soc/apps-smmu@15000000/compute_dsp_0_tbu@15199000`
    - compatible: `qcom,qsmmuv500-tbu`
    - reg: `0x15199000+0x1000, 0x15182228+0x8`
- `/soc/apps-smmu@15000000/adsp_tbu@1519d000`
    - compatible: `qcom,qsmmuv500-tbu`
    - reg: `0x1519d000+0x1000, 0x15182230+0x8`
- `/soc/apps-smmu@15000000/anoc_1_pcie_tbu@151a1000`
    - compatible: `qcom,qsmmuv500-tbu`
    - reg: `0x151a1000+0x1000, 0x15182238+0x8`
    - clock-names: `gcc_aggre_noc_pcie_tbu_clk`
- `/soc/apps-smmu@15000000/mnoc_sf_0_tbu@151a5000`
    - compatible: `qcom,qsmmuv500-tbu`
    - reg: `0x151a5000+0x1000, 0x15182240+0x8`
- `/soc/apps-smmu@15000000/mnoc_sf_1_tbu@151a9000`
    - compatible: `qcom,qsmmuv500-tbu`
    - reg: `0x151a9000+0x1000, 0x15182248+0x8`
- `/soc/qcom,mdss_mdp@ae00000/qcom,smmu_sde_unsec_cb`
    - compatible: `qcom,smmu_sde_unsec`
    - iommus: `0x47 0x820 0x402`
    - qcom,iommu-dma-addr-pool: `0x20000 0xfffe0000`
- `/soc/qcom,mdss_mdp@ae00000/qcom,smmu_sde_sec_cb`
    - compatible: `qcom,smmu_sde_sec`
    - iommus: `0x47 0x821 0x400`
    - qcom,iommu-dma-addr-pool: `0x20000 0xfffe0000`
- `/soc/qcom,mdss_rotator@aea8800/qcom,smmu_rot_unsec_cb`
    - compatible: `qcom,smmu_sde_rot_unsec`
    - iommus: `0x47 0x215c 0x400`
    - qcom,iommu-dma-addr-pool: `0x20000 0xfffe0000`
- `/soc/qcom,cam_smmu`
    - compatible: `qcom,msm-cam-smmu`
- `/soc/qcom,cam_smmu/msm_cam_smmu_ife`
    - compatible: `qcom,msm-cam-smmu-cb`
    - label: `ife`
    - iommus: `0x47 0x800 0x400 0x47 0x801 0x400 0x47 0x840 0x400 0x47 0x841 0x400 0x47 0xc00 0x400 0x47 0xc01 0x400 0x47 0xc40 0x400 0x47 0xc41 0x400`
    - qcom,iommu-dma-addr-pool: `0x7400000 0xd8c00000`
- `/soc/qcom,cam_smmu/msm_cam_smmu_jpeg`
    - compatible: `qcom,msm-cam-smmu-cb`
    - label: `jpeg`
    - iommus: `0x47 0x2040 0x400 0x47 0x2440 0x400`
    - qcom,iommu-dma-addr-pool: `0x7400000 0xd8c00000`
- `/soc/qcom,cam_smmu/msm_cam_icp_fw`
    - compatible: `qcom,msm-cam-smmu-fw-dev`
    - label: `icp`
    - memory-region: `0x25d`
- `/soc/qcom,cam_smmu/msm_cam_smmu_icp`
    - compatible: `qcom,msm-cam-smmu-cb`
    - label: `icp`
    - iommus: `0x47 0x20e2 0x400 0x47 0x24e2 0x400 0x47 0x2000 0x400 0x47 0x2001 0x400 0x47 0x2400 0x400 0x47 0x2401 0x400 0x47 0x2060 0x400 0x47 0x2061 0x400 0x47 0x2460 0x400 0x47 0x2461 0x400 0x47 0x2020 0x400 0x47 0x2021 0x400 0x47 0x2420 0x400 0x47 0x2421 0x400`
    - qcom,iommu-dma-addr-pool: `0x17600000 0xe7900000`
- `/soc/qcom,cam_smmu/msm_cam_smmu_cpas_cdm`
    - compatible: `qcom,msm-cam-smmu-cb`
    - label: `cpas-cdm0`
    - iommus: `0x47 0x20c0 0x400 0x47 0x24c0 0x400`
    - qcom,iommu-dma-addr-pool: `0x7400000 0xd8c00000`
- `/soc/qcom,cam_smmu/msm_cam_smmu_secure`
    - compatible: `qcom,msm-cam-smmu-cb`
    - label: `cam-secure`
- `/soc/qcom,cam_smmu/msm_cam_smmu_fd`
    - compatible: `qcom,msm-cam-smmu-cb`
    - label: `fd`
    - iommus: `0x47 0x2080 0x400 0x47 0x2480 0x400`
    - qcom,iommu-dma-addr-pool: `0x7400000 0xd8c00000`
- `/soc/qcom,kgsl-iommu@3da0000`
    - compatible: `qcom,kgsl-smmu-v2`
    - reg: `0x3da0000+0x10000`
    - clock-names: `gcc_gpu_memnoc_gfx, gcc_gpu_snoc_dvm_gfx, gpu_cc_ahb`
- `/soc/qcom,kgsl-iommu@3da0000/gfx3d_user`
    - compatible: `qcom,smmu-kgsl-cb`
    - label: `gfx3d_user`
    - iommus: `0x182 0x0 0x401`
    - qcom,iommu-dma: `0x64697361 0x626c6564`
- `/soc/qcom,kgsl-iommu@3da0000/gfx3d_secure`
    - compatible: `qcom,smmu-kgsl-cb`
    - label: `gfx3d_secure`
    - iommus: `0x182 0x2 0x400`
    - qcom,iommu-dma: `0x64697361 0x626c6564`
- `/soc/qcom,gmu@3d6a000/gmu_user`
    - compatible: `qcom,smmu-gmu-user-cb`
    - iommus: `0x182 0x4 0x400`
    - qcom,iommu-dma: `0x64697361 0x626c6564`
- `/soc/qcom,gmu@3d6a000/gmu_kernel`
    - compatible: `qcom,smmu-gmu-kernel-cb`
    - iommus: `0x182 0x5 0x400`
    - qcom,iommu-dma: `0x64697361 0x626c6564`

## 显示（mdss/dsi/panel）（225）

- `/soc/qcom,msm-imem@146bf000/display_config_offset@ba4`
    - compatible: `qcom,msm-imem-display_config_offset`
    - reg: `0xba4+0x10`
- `/soc/rsc@af20000/sde_rsc_rpmh`
    - compatible: `qcom,sde-rsc-rpmh`
- `/soc/ad-hoc-bus/bcm-acv_display`
    - label: `ACV_DISPLAY`
- `/soc/ad-hoc-bus/bcm-alc_display`
    - label: `ALC_DISPLAY`
- `/soc/ad-hoc-bus/bcm-mc0_display`
    - label: `MC0_DISPLAY`
- `/soc/ad-hoc-bus/bcm-sh0_display`
    - label: `SH0_DISPLAY`
- `/soc/ad-hoc-bus/bcm-mm0_display`
    - label: `MM0_DISPLAY`
- `/soc/ad-hoc-bus/bcm-mm1_display`
    - label: `MM1_DISPLAY`
- `/soc/ad-hoc-bus/bcm-mm2_display`
    - label: `MM2_DISPLAY`
- `/soc/ad-hoc-bus/fab-gem_noc_display`
    - label: `fab-gem_noc_display`
- `/soc/ad-hoc-bus/fab-mc_virt_display`
    - label: `fab-mc_virt_display`
- `/soc/ad-hoc-bus/fab-mmss_noc_display`
    - label: `fab-mmss_noc_display`
- `/soc/ad-hoc-bus/mas-qxm-mdp0`
    - label: `mas-qxm-mdp0`
- `/soc/ad-hoc-bus/mas-qxm-mdp1`
    - label: `mas-qxm-mdp1`
- `/soc/ad-hoc-bus/mas-qnm-mnoc-hf_display`
    - label: `mas-qnm-mnoc-hf_display`
- `/soc/ad-hoc-bus/mas-qnm-mnoc-sf_display`
    - label: `mas-qnm-mnoc-sf_display`
- `/soc/ad-hoc-bus/mas-llcc-mc_display`
    - label: `mas-llcc-mc_display`
- `/soc/ad-hoc-bus/mas-qxm-mdp0_display`
    - label: `mas-qxm-mdp0_display`
- `/soc/ad-hoc-bus/mas-qxm-mdp1_display`
    - label: `mas-qxm-mdp1_display`
- `/soc/ad-hoc-bus/mas-qxm-rot_display`
    - label: `mas-qxm-rot_display`
- `/soc/ad-hoc-bus/slv-qhs-display-cfg`
    - label: `slv-qhs-display-cfg`
- `/soc/ad-hoc-bus/slv-qns-llcc_display`
    - label: `slv-qns-llcc_display`
- `/soc/ad-hoc-bus/slv-ebi_display`
    - label: `slv-ebi_display`
- `/soc/ad-hoc-bus/slv-qns-mem-noc-hf_display`
    - label: `slv-qns-mem-noc-hf_display`
- `/soc/ad-hoc-bus/slv-qns-mem-noc-sf_display`
    - label: `slv-qns-mem-noc-sf_display`
- `/soc/pinctrl@f000000/sde_dp_usbplug_cc_active`
- `/soc/pinctrl@f000000/sde_dp_usbplug_cc_suspend`
- `/soc/pinctrl@f000000/pmx_sde`
- `/soc/pinctrl@f000000/pmx_sde/sde_dsi_active`
- `/soc/pinctrl@f000000/pmx_sde/sde_dsi_suspend`
- `/soc/pinctrl@f000000/pmx_sde/sde_dsi1_active`
- `/soc/pinctrl@f000000/pmx_sde/sde_dsi1_suspend`
- `/soc/pinctrl@f000000/pmx_sde_te`
- `/soc/pinctrl@f000000/pmx_sde_te/sde_te_active`
- `/soc/pinctrl@f000000/pmx_sde_te/sde_te_suspend`
- `/soc/pinctrl@f000000/pmx_sde_te/sde_te1_active`
- `/soc/pinctrl@f000000/pmx_sde_te/sde_te1_suspend`
- `/soc/pinctrl@f000000/sde_led_driver_en1_gpio`
- `/soc/pinctrl@f000000/sde_led_driver_en2_gpio`
- `/soc/pinctrl@f000000/sde_led_5v_en_gpio`
- `/soc/pinctrl@f000000/sde_display_1p8_en_gpio`
- `/soc/pinctrl@f000000/display_panel_enp_default`
- `/soc/pinctrl@f000000/display_panel_enn_default`
- `/soc/pinctrl@f000000/display_panel_avdd_default`
- `/soc/pinctrl@f000000/display_panel_vci_default`
- `/soc/qcom,mdss_mdp@ae00000`
    - compatible: `qcom,sde-kms`
    - reg: `0xae00000+0x84208, 0xaeb0000+0x2008, 0xaeac000+0x214, 0xae8f000+0x2c, 0xaf50000+0x38`
    - interrupts: `0x0 0x53 0x4`
    - clock-names: `gcc_iface, gcc_bus, gcc_nrt_bus, iface_clk, core_clk, vsync_clk, lut_clk, rot_clk`
- `/soc/qcom,mdss_mdp@ae00000/qcom,sde-sspp-vig-blocks`
- `/soc/qcom,mdss_mdp@ae00000/qcom,sde-sspp-dma-blocks`
- `/soc/qcom,mdss_mdp@ae00000/qcom,sde-dspp-blocks`
- `/soc/qcom,mdss_mdp@ae00000/qcom,smmu_sde_unsec_cb`
    - compatible: `qcom,smmu_sde_unsec`
    - iommus: `0x47 0x820 0x402`
    - qcom,iommu-dma-addr-pool: `0x20000 0xfffe0000`
- `/soc/qcom,mdss_mdp@ae00000/qcom,smmu_sde_sec_cb`
    - compatible: `qcom,smmu_sde_sec`
    - iommus: `0x47 0x821 0x400`
    - qcom,iommu-dma-addr-pool: `0x20000 0xfffe0000`
- `/soc/qcom,mdss_mdp@ae00000/qcom,sde-data-bus`
- `/soc/qcom,mdss_mdp@ae00000/qcom,sde-reg-bus`
- `/soc/qcom,mdss_mdp@ae00000/qcom,sde-limits`
- `/soc/qcom,mdss_mdp@ae00000/qcom,sde-limits/qcom,sde-linewidth-limits`
- `/soc/qcom,mdss_mdp@ae00000/qcom,sde-limits/qcom,sde-bw-limits`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_sw43404_amoled_wqhd_cmd`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_sw43404_amoled_wqhd_cmd/qcom,mdss-dsi-display-timings`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_sw43404_amoled_wqhd_video`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_sw43404_amoled_wqhd_video/qcom,mdss-dsi-display-timings`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_sw43404_fhd_plus_cmd`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_sw43404_fhd_plus_cmd/qcom,mdss-dsi-display-timings`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_sharp_4k_dsc_cmd`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_sharp_4k_dsc_cmd/qcom,mdss-dsi-display-timings`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_sharp_4k_dsc_video`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_sharp_4k_dsc_video/qcom,mdss-dsi-display-timings`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_sharp_qsync_wqhd_cmd`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_sharp_qsync_wqhd_cmd/qcom,mdss-dsi-display-timings`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_sharp_qsync_wqhd_video`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_sharp_qsync_wqhd_video/qcom,mdss-dsi-display-timings`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_sharp_1080p_cmd`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_sharp_1080p_cmd/qcom,mdss-dsi-display-timings`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_nt35597_truly_wqxga_cmd`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_nt35597_truly_wqxga_cmd/qcom,mdss-dsi-display-timings`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_nt35597_wqxga_video_truly`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_nt35597_wqxga_video_truly/qcom,mdss-dsi-display-timings`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_nt35695b_truly_fhd_cmd`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_nt35695b_truly_fhd_cmd/qcom,mdss-dsi-display-timings`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_nt35695b_truly_fhd_video`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_nt35695b_truly_fhd_video/qcom,mdss-dsi-display-timings`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_ext_bridge_1080p`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_ext_bridge_1080p/qcom,mdss-dsi-display-timings`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_ext_bridge_4k_video`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_ext_bridge_4k_video/qcom,mdss-dsi-display-timings`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_sim_cmd`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_sim_cmd/qcom,mdss-dsi-display-timings`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_sim_video`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_sim_video/qcom,mdss-dsi-display-timings`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_sim_dsc_375_cmd`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_sim_dsc_375_cmd/qcom,mdss-dsi-display-timings`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_sim_dsc_10b_cmd`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_sim_dsc_10b_cmd/qcom,mdss-dsi-display-timings`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_dual_sim_cmd`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_dual_sim_cmd/qcom,mdss-dsi-display-timings`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_dual_sim_video`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_dual_sim_video/qcom,mdss-dsi-display-timings`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_dual_sim_dsc_375_cmd`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_dual_sim_dsc_375_cmd/qcom,mdss-dsi-display-timings`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_sim_sec_hd_cmd`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_sim_sec_hd_cmd/qcom,mdss-dsi-display-timings`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_xrsmrtvwr_video_jdi`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_xrsmrtvwr_video_jdi/qcom,mdss-dsi-display-timings`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_j2_38_0c_0a_dsc_cmd`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_j2_38_0c_0a_dsc_cmd/qcom,mdss-dsi-display-timings`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_j2_p2_1_38_0c_0a_dsc_cmd`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_j2_p2_1_38_0c_0a_dsc_cmd/qcom,mdss-dsi-display-timings`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_j2_42_02_0b_dsc_cmd`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_j2_42_02_0b_dsc_cmd/qcom,mdss-dsi-display-timings`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_j2_p1_42_02_0b_dsc_cmd`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_j2_p1_42_02_0b_dsc_cmd/qcom,mdss-dsi-display-timings`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_j2_p2_1_42_02_0b_dsc_cmd`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_j2_p2_1_42_02_0b_dsc_cmd/qcom,mdss-dsi-display-timings`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_j2_mp_42_02_0b_dsc_cmd`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_j2_mp_42_02_0b_dsc_cmd/qcom,mdss-dsi-display-timings`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_j2_mp_42_02_0b_post_dsc_cmd`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_j2_mp_42_02_0b_post_dsc_cmd/qcom,mdss-dsi-display-timings`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_j1s_42_02_0a_dsc_cmd`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_j1s_42_02_0a_dsc_cmd/qcom,mdss-dsi-display-timings`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_j1s_42_02_0a_p1_1_dsc_cmd`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_j1s_42_02_0a_p1_1_dsc_cmd/qcom,mdss-dsi-display-timings`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_j1s_42_02_0a_mp_dsc_cmd`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_j1s_42_02_0a_mp_dsc_cmd/qcom,mdss-dsi-display-timings`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_k11a_38_08_0a_dsc_cmd`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_k11a_38_08_0a_dsc_cmd/qcom,mdss-dsi-display-timings`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_j1u_42_02_0b_dsc_cmd`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_j1u_42_02_0b_dsc_cmd/qcom,mdss-dsi-display-timings`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_j11_38_08_0a_fhd_cmd`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_j11_38_08_0a_fhd_cmd/qcom,mdss-dsi-display-timings`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_j1t_38_0c_0a_dsc_cmd`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_j1t_38_0c_0a_dsc_cmd/qcom,mdss-dsi-display-timings`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_j3s_37_02_0a_dsc_video`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_j3s_37_02_0a_dsc_video/qcom,mdss-dsi-display-timings`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_j2s_mp_42_02_0a_dsc_cmd`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_j2s_mp_42_02_0a_dsc_cmd/qcom,mdss-dsi-display-timings`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_j2s_mp_42_02_0b_dsc_cmd`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_j2s_mp_42_02_0b_dsc_cmd/qcom,mdss-dsi-display-timings`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_l3a_mp_42_02_0a_dsc_cmd`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_l3a_mp_42_02_0a_dsc_cmd/qcom,mdss-dsi-display-timings`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_l10a_42_02_0a_dsc_cmd`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_l10a_42_02_0a_dsc_cmd/qcom,mdss-dsi-display-timings`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_l10a_42_02_0b_dsc_cmd`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_l10a_42_02_0b_dsc_cmd/qcom,mdss-dsi-display-timings`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_l10a_36_02_0a_dsc_cmd`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_l10a_36_02_0a_dsc_cmd/qcom,mdss-dsi-display-timings`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_k81_42_02_0a_dual_cphy_video`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_k81_42_02_0a_dual_cphy_video/qcom,mdss-dsi-display-timings`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_k81_35_02_0b_dual_cphy_video`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_k81_35_02_0b_dual_cphy_video/qcom,mdss-dsi-display-timings`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_l11r_38_08_0a_dsc_cmd`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_l11r_38_08_0a_dsc_cmd/qcom,mdss-dsi-display-timings`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_l81a_42_04_0a_dual_dphy_video`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_l81a_42_04_0a_dual_dphy_video/qcom,mdss-dsi-display-timings`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_m82_36_02_0a_dual_dphy_video`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_m82_36_02_0a_dual_dphy_video/qcom,mdss-dsi-display-timings`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_m82_42_02_0b_dual_dphy_video`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_m82_42_02_0b_dual_dphy_video/qcom,mdss-dsi-display-timings`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_r66451_fhd_plus_144hz_cmd`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_r66451_fhd_plus_144hz_cmd/qcom,mdss-dsi-display-timings`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_arglass_seeya_video`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_arglass_seeya_video/qcom,mdss-dsi-display-timings`
- `/soc/qcom,dp_display@ae90000`
    - compatible: `qcom,dp-display`
    - reg: `0xae90000+0xdc, 0xae90200+0xc0, 0xae90400+0x508, 0xae91000+0x94, 0x88eaa00+0x200, 0x88ea200+0x200, 0x88ea600+0x200, 0xaf02000+0x1a0, 0x88ea040+0x10, 0x88e8000+0x20, 0xaee1000+0x34, 0xae91400+0x94`
    - interrupts: `0xc 0x0`
    - clock-names: `core_aux_clk, core_usb_ref_clk_src, core_usb_pipe_clk, link_clk, link_iface_clk, pixel_clk_rcg, pixel_parent, pixel1_clk_rcg, pixel1_parent, strm0_pixel_clk, strm1_pixel_clk`
- `/soc/qcom,sde_rscc@af20000`
    - compatible: `qcom,sde-rsc`
    - reg: `0xaf20000+0x3c50, 0xaf30000+0x3fd4`
    - clock-names: `vsync_clk, gdsc_clk, iface_clk`
- `/soc/qcom,sde_rscc@af20000/qcom,sde-data-bus`
- `/soc/qcom,sde_rscc@af20000/qcom,sde-ebi-bus`
- `/soc/qcom,sde_rscc@af20000/qcom,sde-reg-bus`
- `/soc/qcom,mdss_rotator@aea8800`
    - compatible: `qcom,sde_rotator`
    - reg: `0xae00000+0xac000, 0xaeb8000+0x3000`
    - interrupts: `0x2 0x0`
    - clock-names: `gcc_iface, gcc_bus, iface_clk, rot_clk`
- `/soc/qcom,mdss_rotator@aea8800/qcom,smmu_rot_unsec_cb`
    - compatible: `qcom,smmu_sde_rot_unsec`
    - iommus: `0x47 0x215c 0x400`
    - qcom,iommu-dma-addr-pool: `0x20000 0xfffe0000`
- `/soc/qcom,mdss_dsi_ctrl0@ae94000`
    - compatible: `qcom,dsi-ctrl-hw-v2.4`
    - reg: `0xae94000+0x400, 0xaf08000+0x4, 0xae6b800+0x300`
    - interrupts: `0x4 0x0`
    - clock-names: `byte_clk, byte_clk_rcg, byte_intf_clk, pixel_clk, pixel_clk_rcg, esc_clk`
    - label: `dsi-ctrl-0`
- `/soc/qcom,mdss_dsi_ctrl1@ae96000`
    - compatible: `qcom,dsi-ctrl-hw-v2.4`
    - reg: `0xae96000+0x400, 0xaf08000+0x4, 0xae6c000+0x300`
    - interrupts: `0x5 0x0`
    - clock-names: `byte_clk, byte_clk_rcg, byte_intf_clk, pixel_clk, pixel_clk_rcg, esc_clk`
    - label: `dsi-ctrl-1`
- `/soc/qcom,mdss_dsi_phy0@ae94400`
    - compatible: `qcom,dsi-phy-v4.1`
    - reg: `0xae94400+0x7c0, 0xae94200+0x100`
    - label: `dsi-phy-0`
- `/soc/qcom,mdss_dsi_phy1@ae96400`
    - compatible: `qcom,dsi-phy-v4.1`
    - reg: `0xae96400+0x7c0, 0xae96200+0x100`
    - label: `dsi-phy-1`
- `/soc/qcom,mdss_dsi_pll@ae94900`
    - compatible: `qcom,mdss_dsi_pll_7nm_v4_1`
    - reg: `0xae94900+0x260, 0xae94400+0x800, 0xaf03000+0x8, 0xae94200+0x100`
    - clock-names: `iface_clk`
    - label: `MDSS DSI 0 PLL`
    - memory-region: `0x24f`
- `/soc/qcom,mdss_dsi_pll@ae96900`
    - compatible: `qcom,mdss_dsi_pll_7nm_v4_1`
    - reg: `0xae96900+0x260, 0xae96400+0x800, 0xaf03000+0x8, 0xae96200+0x100`
    - clock-names: `iface_clk`
    - label: `MDSS DSI 1 PLL`
- `/soc/qcom,mdss_dp_pll@c011000`
    - compatible: `qcom,mdss_dp_pll_7nm`
    - reg: `0x88ea000+0x200, 0x88eaa00+0x200, 0x88ea200+0x200, 0x88ea2b8+0x8, 0x88ea2e8+0x4, 0x88ea600+0x200, 0x88ea6b8+0x8, 0x88ea6e8+0x4, 0xaf03000+0x8`
    - clock-names: `iface_clk, ref_clk_src, gcc_iface, pipe_clk`
    - label: `MDSS DP PLL`
- `/soc/dsi_panel_pwr_supply`
- `/soc/dsi_panel_pwr_supply/qcom,panel-supply-entry@0`
    - reg: `0x0+0x0`
- `/soc/dsi_panel_pwr_supply/qcom,panel-supply-entry@1`
    - reg: `0x1+0x0`
- `/soc/dsi_panel_pwr_supply/qcom,panel-supply-entry@2`
    - reg: `0x2+0x0`
- `/soc/dsi_panel_pwr_supply/qcom,panel-supply-entry@3`
    - reg: `0x3+0x0`
- `/soc/dsi_panel_pwr_supply_lab_ibb`
- `/soc/dsi_panel_pwr_supply_lab_ibb/qcom,panel-supply-entry@0`
    - reg: `0x0+0x0`
- `/soc/dsi_panel_pwr_supply_lab_ibb/qcom,panel-supply-entry@1`
    - reg: `0x1+0x0`
- `/soc/dsi_panel_pwr_supply_lab_ibb/qcom,panel-supply-entry@2`
    - reg: `0x2+0x0`
- `/soc/dsi_panel_pwr_supply_k81_vddio`
- `/soc/dsi_panel_pwr_supply_k81_vddio/qcom,panel-supply-entry@0`
    - reg: `0x0+0x0`
- `/soc/dsi_panel_pwr_supply_l81a`
- `/soc/dsi_panel_pwr_supply_l81a/qcom,panel-supply-entry@0`
    - reg: `0x0+0x0`
- `/soc/dsi_panel_pwr_supply_l81a/qcom,panel-supply-entry@1`
    - reg: `0x1+0x0`
- `/soc/dsi_panel_pwr_supply_l81a/qcom,panel-supply-entry@2`
    - reg: `0x2+0x0`
- `/soc/dsi_panel_pwr_supply_m82`
- `/soc/dsi_panel_pwr_supply_m82/qcom,panel-supply-entry@0`
    - reg: `0x0+0x0`
- `/soc/dsi_panel_pwr_supply_avdd`
- `/soc/dsi_panel_pwr_supply_avdd/qcom,panel-supply-entry@0`
    - reg: `0x0+0x0`
- `/soc/dsi_panel_pwr_supply_avdd/qcom,panel-supply-entry@1`
    - reg: `0x1+0x0`
- `/soc/dsi_panel_pwr_supply_vci`
- `/soc/dsi_panel_pwr_supply_vci/qcom,panel-supply-entry@0`
    - reg: `0x0+0x0`
- `/soc/dsi_panel_pwr_supply_vci/qcom,panel-supply-entry@1`
    - reg: `0x1+0x0`
- `/soc/dsi_panel_pwr_supply_vci_j2s_0b`
- `/soc/dsi_panel_pwr_supply_vci_j2s_0b/qcom,panel-supply-entry@0`
    - reg: `0x0+0x0`
- `/soc/dsi_panel_pwr_supply_vci_j2s_0b/qcom,panel-supply-entry@1`
    - reg: `0x1+0x0`
- `/soc/dsi_panel_pwr_supply_vci_l3a`
- `/soc/dsi_panel_pwr_supply_vci_l3a/qcom,panel-supply-entry@0`
    - reg: `0x0+0x0`
- `/soc/dsi_panel_pwr_supply_vci_l3a/qcom,panel-supply-entry@1`
    - reg: `0x1+0x0`
- `/soc/dsi_panel_pwr_supply_vci_l3a/qcom,panel-supply-entry@2`
    - reg: `0x2+0x0`
- `/soc/dsi_panel_pwr_supply_vci_l10a`
- `/soc/dsi_panel_pwr_supply_vci_l10a/qcom,panel-supply-entry@0`
    - reg: `0x0+0x0`
- `/soc/dsi_panel_pwr_supply_vci_l10a/qcom,panel-supply-entry@1`
    - reg: `0x1+0x0`
- `/soc/dsi_panel_pwr_supply_vci_l10a/qcom,panel-supply-entry@2`
    - reg: `0x2+0x0`
- `/soc/dsi_panel_j11_pwr_supply_vci`
- `/soc/dsi_panel_j11_pwr_supply_vci/qcom,panel-supply-entry@0`
    - reg: `0x0+0x0`
- `/soc/dsi_panel_j11_pwr_supply_vci/qcom,panel-supply-entry@1`
    - reg: `0x1+0x0`
- `/soc/dsi_panel_j1s_pwr_supply_vci`
- `/soc/dsi_panel_j1s_pwr_supply_vci/qcom,panel-supply-entry@0`
    - reg: `0x0+0x0`
- `/soc/dsi_panel_j1s_pwr_supply_vci/qcom,panel-supply-entry@1`
    - reg: `0x1+0x0`
- `/soc/dsi_panel_k11a_pwr_supply_vci`
- `/soc/dsi_panel_k11a_pwr_supply_vci/qcom,panel-supply-entry@0`
    - reg: `0x0+0x0`
- `/soc/dsi_panel_k11a_pwr_supply_vci/qcom,panel-supply-entry@1`
    - reg: `0x1+0x0`
- `/soc/display_gpio_regulator@1`
    - compatible: `regulator-fixed`
- `/soc/display_gpio_regulator_vci`
    - compatible: `regulator-fixed`
- `/soc/qcom,dsi-display-primary`
    - compatible: `qcom,dsi-display`
    - clock-names: `mux_byte_clk0, mux_pixel_clk0, src_byte_clk0, src_pixel_clk0, cphy_byte_clk0, cphy_pixel_clk0, shadow_byte_clk0, shadow_pixel_clk0, shadow_cphybyte_clk0, shadow_cphypixel_clk0, mux_byte_clk1, mux_pixel_clk1, src_byte_clk1, src_pixel_clk1, cphy_byte_clk1, cphy_pixel_clk1, shadow_byte_clk1, shadow_pixel_clk1, shadow_cphybyte_clk1, shadow_cphypixel_clk1`
    - label: `primary`
- `/soc/qcom,dsi-display-secondary`
    - compatible: `qcom,dsi-display`
    - clock-names: `mux_byte_clk0, mux_pixel_clk0, cphy_byte_clk0, cphy_pixel_clk0, mux_byte_clk1, mux_pixel_clk1, cphy_byte_clk1, cphy_pixel_clk1`
    - label: `secondary`
- `/soc/qcom,wb-display@0`
    - compatible: `qcom,wb-display`
    - label: `wb_display`
- `/soc/display_gpio_regulator_enp`
    - compatible: `regulator-fixed`
- `/soc/display_gpio_regulator_enn`
    - compatible: `regulator-fixed`
- `/reserved-memory/secure_display_region`
    - compatible: `shared-dma-pool`

## 背光 / I2C（97）

- `/soc/thermal-zones/backlight_therm`
- `/soc/qcom,spmi@c440000/qcom,pm8150b@3/qcom,pwms@b100`
    - compatible: `qcom,pwm-lpg`
    - reg: `0xb10000000200+0x0`
- `/soc/qcom,spmi@c440000/qcom,pm8150l@5/qcom,pwms@b100`
    - compatible: `qcom,pwm-lpg`
    - reg: `0xb10000000300+0x0, 0xb00000000100+0x0`
- `/soc/qcom,spmi@c440000/qcom,pm8150l@5/qcom,pwms@bc00`
    - compatible: `qcom,pwm-lpg`
    - reg: `0xbc0000000200+0x0`
- `/soc/pinctrl@f000000/qupv3_se0_i2c_pins`
- `/soc/pinctrl@f000000/qupv3_se0_i2c_pins/qupv3_se0_i2c_active`
- `/soc/pinctrl@f000000/qupv3_se0_i2c_pins/qupv3_se0_i2c_sleep`
- `/soc/pinctrl@f000000/qupv3_se1_i2c_pins`
- `/soc/pinctrl@f000000/qupv3_se1_i2c_pins/qupv3_se1_i2c_active`
- `/soc/pinctrl@f000000/qupv3_se1_i2c_pins/qupv3_se1_i2c_sleep`
- `/soc/pinctrl@f000000/qupv3_se2_i2c_pins`
- `/soc/pinctrl@f000000/qupv3_se2_i2c_pins/qupv3_se2_i2c_active`
- `/soc/pinctrl@f000000/qupv3_se2_i2c_pins/qupv3_se2_i2c_sleep`
- `/soc/pinctrl@f000000/qupv3_se3_i2c_pins`
- `/soc/pinctrl@f000000/qupv3_se3_i2c_pins/qupv3_se3_i2c_active`
- `/soc/pinctrl@f000000/qupv3_se3_i2c_pins/qupv3_se3_i2c_sleep`
- `/soc/pinctrl@f000000/qupv3_se4_i2c_pins`
- `/soc/pinctrl@f000000/qupv3_se4_i2c_pins/qupv3_se4_i2c_active`
- `/soc/pinctrl@f000000/qupv3_se4_i2c_pins/qupv3_se4_i2c_sleep`
- `/soc/pinctrl@f000000/qupv3_se5_i2c_pins`
- `/soc/pinctrl@f000000/qupv3_se5_i2c_pins/qupv3_se5_i2c_active`
- `/soc/pinctrl@f000000/qupv3_se5_i2c_pins/qupv3_se5_i2c_sleep`
- `/soc/pinctrl@f000000/qupv3_se6_i2c_pins`
- `/soc/pinctrl@f000000/qupv3_se6_i2c_pins/qupv3_se6_i2c_active`
- `/soc/pinctrl@f000000/qupv3_se6_i2c_pins/qupv3_se6_i2c_sleep`
- `/soc/pinctrl@f000000/qupv3_se7_i2c_pins`
- `/soc/pinctrl@f000000/qupv3_se7_i2c_pins/qupv3_se7_i2c_active`
- `/soc/pinctrl@f000000/qupv3_se7_i2c_pins/qupv3_se7_i2c_sleep`
- `/soc/pinctrl@f000000/qupv3_se8_i2c_pins`
- `/soc/pinctrl@f000000/qupv3_se8_i2c_pins/qupv3_se8_i2c_active`
- `/soc/pinctrl@f000000/qupv3_se8_i2c_pins/qupv3_se8_i2c_sleep`
- `/soc/pinctrl@f000000/qupv3_se9_i2c_pins`
- `/soc/pinctrl@f000000/qupv3_se9_i2c_pins/qupv3_se9_i2c_active`
- `/soc/pinctrl@f000000/qupv3_se9_i2c_pins/qupv3_se9_i2c_sleep`
- `/soc/pinctrl@f000000/qupv3_se10_i2c_pins`
- `/soc/pinctrl@f000000/qupv3_se10_i2c_pins/qupv3_se10_i2c_active`
- `/soc/pinctrl@f000000/qupv3_se10_i2c_pins/qupv3_se10_i2c_sleep`
- `/soc/pinctrl@f000000/qupv3_se11_i2c_pins`
- `/soc/pinctrl@f000000/qupv3_se11_i2c_pins/qupv3_se11_i2c_active`
- `/soc/pinctrl@f000000/qupv3_se11_i2c_pins/qupv3_se11_i2c_sleep`
- `/soc/pinctrl@f000000/qupv3_se12_i2c_pins`
- `/soc/pinctrl@f000000/qupv3_se12_i2c_pins/qupv3_se12_i2c_active`
- `/soc/pinctrl@f000000/qupv3_se12_i2c_pins/qupv3_se12_i2c_sleep`
- `/soc/pinctrl@f000000/qupv3_se13_i2c_pins`
- `/soc/pinctrl@f000000/qupv3_se13_i2c_pins/qupv3_se13_i2c_active`
- `/soc/pinctrl@f000000/qupv3_se13_i2c_pins/qupv3_se13_i2c_sleep`
- `/soc/pinctrl@f000000/qupv3_se14_i2c_pins`
- `/soc/pinctrl@f000000/qupv3_se14_i2c_pins/qupv3_se14_i2c_active`
- `/soc/pinctrl@f000000/qupv3_se14_i2c_pins/qupv3_se14_i2c_sleep`
- `/soc/pinctrl@f000000/qupv3_se15_i2c_pins`
- `/soc/pinctrl@f000000/qupv3_se15_i2c_pins/qupv3_se15_i2c_active`
- `/soc/pinctrl@f000000/qupv3_se15_i2c_pins/qupv3_se15_i2c_sleep`
- `/soc/pinctrl@f000000/qupv3_se16_i2c_pins`
- `/soc/pinctrl@f000000/qupv3_se16_i2c_pins/qupv3_se16_i2c_active`
- `/soc/pinctrl@f000000/qupv3_se16_i2c_pins/qupv3_se16_i2c_sleep`
- `/soc/pinctrl@f000000/qupv3_se17_i2c_pins`
- `/soc/pinctrl@f000000/qupv3_se17_i2c_pins/qupv3_se17_i2c_active`
- `/soc/pinctrl@f000000/qupv3_se17_i2c_pins/qupv3_se17_i2c_sleep`
- `/soc/pinctrl@f000000/qupv3_se18_i2c_pins`
- `/soc/pinctrl@f000000/qupv3_se18_i2c_pins/qupv3_se18_i2c_active`
- `/soc/pinctrl@f000000/qupv3_se18_i2c_pins/qupv3_se18_i2c_sleep`
- `/soc/pinctrl@f000000/qupv3_se19_i2c_pins`
- `/soc/pinctrl@f000000/qupv3_se19_i2c_pins/qupv3_se19_i2c_active`
- `/soc/pinctrl@f000000/qupv3_se19_i2c_pins/qupv3_se19_i2c_sleep`
- `/soc/qcom,cci@ac4f000/qcom,i2c_standard_mode`
- `/soc/qcom,cci@ac4f000/qcom,i2c_fast_mode`
- `/soc/qcom,cci@ac4f000/qcom,i2c_custom_mode`
- `/soc/qcom,cci@ac4f000/qcom,i2c_fast_plus_mode`
- `/soc/qcom,cci@ac50000/qcom,i2c_standard_mode`
- `/soc/qcom,cci@ac50000/qcom,i2c_fast_mode`
- `/soc/qcom,cci@ac50000/qcom,i2c_custom_mode`
- `/soc/qcom,cci@ac50000/qcom,i2c_fast_plus_mode`
- `/soc/i2c@980000`
    - compatible: `qcom,i2c-geni`
    - reg: `0x980000+0x4000`
    - interrupts: `0x0 0x259 0x4`
    - clock-names: `se-clk, m-ahb, s-ahb`
- `/soc/i2c@984000`
    - compatible: `qcom,i2c-geni`
    - reg: `0x984000+0x4000`
    - interrupts: `0x0 0x25a 0x4`
    - clock-names: `se-clk, m-ahb, s-ahb`
- `/soc/i2c@988000`
    - compatible: `qcom,i2c-geni`
    - reg: `0x988000+0x4000`
    - interrupts: `0x0 0x25b 0x4`
    - clock-names: `se-clk, m-ahb, s-ahb`
- `/soc/i2c@98c000`
    - compatible: `qcom,i2c-geni`
    - reg: `0x98c000+0x4000`
    - interrupts: `0x0 0x25c 0x4`
    - clock-names: `se-clk, m-ahb, s-ahb`
- `/soc/i2c@990000`
    - compatible: `qcom,i2c-geni`
    - reg: `0x990000+0x4000`
    - interrupts: `0x0 0x25d 0x4`
    - clock-names: `se-clk, m-ahb, s-ahb`
- `/soc/i2c@994000`
    - compatible: `qcom,i2c-geni`
    - reg: `0x994000+0x4000`
    - interrupts: `0x0 0x25e 0x4`
    - clock-names: `se-clk, m-ahb, s-ahb`
- `/soc/i2c@998000`
    - compatible: `qcom,i2c-geni`
    - reg: `0x998000+0x4000`
    - interrupts: `0x0 0x25f 0x4`
    - clock-names: `se-clk, m-ahb, s-ahb`
- `/soc/i2c@99c000`
    - compatible: `qcom,i2c-geni`
    - reg: `0x99c000+0x4000`
    - interrupts: `0x0 0x260 0x4`
    - clock-names: `se-clk, m-ahb, s-ahb`
- `/soc/i2c@a80000`
    - compatible: `qcom,i2c-geni`
    - reg: `0xa80000+0x4000`
    - interrupts: `0x0 0x161 0x4`
    - clock-names: `se-clk, m-ahb, s-ahb`
- `/soc/i2c@a84000`
    - compatible: `qcom,i2c-geni`
    - reg: `0xa84000+0x4000`
    - interrupts: `0x0 0x162 0x4`
    - clock-names: `se-clk, m-ahb, s-ahb`
- `/soc/i2c@a84000/ktz8866@11`
    - compatible: `ktz,ktz8866b`
    - reg: `0x11+0x0`
- `/soc/i2c@a88000`
    - compatible: `qcom,i2c-geni`
    - reg: `0xa88000+0x4000`
    - interrupts: `0x0 0x163 0x4`
    - clock-names: `se-clk, m-ahb, s-ahb`
- `/soc/i2c@a8c000`
    - compatible: `qcom,i2c-geni`
    - reg: `0xa8c000+0x4000`
    - interrupts: `0x0 0x164 0x4`
    - clock-names: `se-clk, m-ahb, s-ahb`
- `/soc/i2c@a8c000/ktz8866@11`
    - compatible: `ktz,ktz8866a`
    - reg: `0x11+0x0`
- `/soc/i2c@a90000`
    - compatible: `qcom,i2c-geni`
    - reg: `0xa90000+0x4000`
    - interrupts: `0x0 0x165 0x4`
    - clock-names: `se-clk, m-ahb, s-ahb`
- `/soc/i2c@a94000`
    - compatible: `qcom,i2c-geni`
    - reg: `0xa94000+0x4000`
    - interrupts: `0x0 0x166 0x4`
    - clock-names: `se-clk, m-ahb, s-ahb`
- `/soc/i2c@880000`
    - compatible: `qcom,i2c-geni`
    - reg: `0x880000+0x4000`
    - interrupts: `0x0 0x175 0x4`
    - clock-names: `se-clk, m-ahb, s-ahb`
- `/soc/i2c@884000`
    - compatible: `qcom,i2c-geni`
    - reg: `0x884000+0x4000`
    - interrupts: `0x0 0x247 0x4`
    - clock-names: `se-clk, m-ahb, s-ahb`
- `/soc/i2c@884000/fsa4480@42`
    - compatible: `qcom,fsa4480-i2c`
    - reg: `0x42+0x0`
- `/soc/i2c@884000/qcom,smb1390@10`
    - compatible: `qcom,i2c-pmic`
    - reg: `0x10+0x0`
    - interrupts: `0x2 0xc5 0x0 0x8`
- `/soc/i2c@884000/qcom,smb1390_slave@18`
    - compatible: `qcom,i2c-pmic`
    - reg: `0x18+0x0`
- `/soc/i2c@888000`
    - compatible: `qcom,i2c-geni`
    - reg: `0x888000+0x4000`
    - interrupts: `0x0 0x248 0x4`
    - clock-names: `se-clk, m-ahb, s-ahb`
- `/soc/i2c@88c000`
    - compatible: `qcom,i2c-geni`
    - reg: `0x88c000+0x4000`
    - interrupts: `0x0 0x249 0x4`
    - clock-names: `se-clk, m-ahb, s-ahb`
- `/soc/i2c@890000`
    - compatible: `qcom,i2c-geni`
    - reg: `0x890000+0x4000`
    - interrupts: `0x0 0x24a 0x4`
    - clock-names: `se-clk, m-ahb, s-ahb`
- `/soc/i2c@894000`
    - compatible: `qcom,i2c-geni`
    - reg: `0x894000+0x4000`
    - interrupts: `0x0 0x24b 0x4`
    - clock-names: `se-clk, m-ahb, s-ahb`

## 触控 / SPI-QUP（86）

- `/soc/ad-hoc-bus/mas-qhm-qspi`
    - label: `mas-qhm-qspi`
- `/soc/ad-hoc-bus/slv-qhs-qspi`
    - label: `slv-qhs-qspi`
- `/soc/pinctrl@f000000/qupv3_se0_spi_pins`
- `/soc/pinctrl@f000000/qupv3_se0_spi_pins/qupv3_se0_spi_active`
- `/soc/pinctrl@f000000/qupv3_se0_spi_pins/qupv3_se0_spi_sleep`
- `/soc/pinctrl@f000000/qupv3_se1_spi_pins`
- `/soc/pinctrl@f000000/qupv3_se1_spi_pins/qupv3_se1_spi_active`
- `/soc/pinctrl@f000000/qupv3_se1_spi_pins/qupv3_se1_spi_sleep`
- `/soc/pinctrl@f000000/qupv3_se2_spi_pins`
- `/soc/pinctrl@f000000/qupv3_se2_spi_pins/qupv3_se2_spi_active`
- `/soc/pinctrl@f000000/qupv3_se2_spi_pins/qupv3_se2_spi_sleep`
- `/soc/pinctrl@f000000/qupv3_se3_spi_pins`
- `/soc/pinctrl@f000000/qupv3_se3_spi_pins/qupv3_se3_spi_active`
- `/soc/pinctrl@f000000/qupv3_se3_spi_pins/qupv3_se3_spi_sleep`
- `/soc/pinctrl@f000000/qupv3_se4_spi_pins`
- `/soc/pinctrl@f000000/qupv3_se4_spi_pins/qupv3_se4_spi_active`
- `/soc/pinctrl@f000000/qupv3_se4_spi_pins/qupv3_se4_spi_sleep`
- `/soc/pinctrl@f000000/qupv3_se5_spi_pins`
- `/soc/pinctrl@f000000/qupv3_se5_spi_pins/qupv3_se5_spi_active`
- `/soc/pinctrl@f000000/qupv3_se5_spi_pins/qupv3_se5_spi_sleep`
- `/soc/pinctrl@f000000/qupv3_se6_spi_pins`
- `/soc/pinctrl@f000000/qupv3_se6_spi_pins/qupv3_se6_spi_active`
- `/soc/pinctrl@f000000/qupv3_se6_spi_pins/qupv3_se6_spi_sleep`
- `/soc/pinctrl@f000000/qupv3_se7_spi_pins`
- `/soc/pinctrl@f000000/qupv3_se7_spi_pins/qupv3_se7_spi_active`
- `/soc/pinctrl@f000000/qupv3_se7_spi_pins/qupv3_se7_spi_sleep`
- `/soc/pinctrl@f000000/qupv3_se8_spi_pins`
- `/soc/pinctrl@f000000/qupv3_se8_spi_pins/qupv3_se8_spi_active`
- `/soc/pinctrl@f000000/qupv3_se8_spi_pins/qupv3_se8_spi_sleep`
- `/soc/pinctrl@f000000/qupv3_se9_spi_pins`
- `/soc/pinctrl@f000000/qupv3_se9_spi_pins/qupv3_se9_spi_active`
- `/soc/pinctrl@f000000/qupv3_se9_spi_pins/qupv3_se9_spi_sleep`
- `/soc/pinctrl@f000000/qupv3_se10_spi_pins`
- `/soc/pinctrl@f000000/qupv3_se10_spi_pins/qupv3_se10_spi_active`
- `/soc/pinctrl@f000000/qupv3_se10_spi_pins/qupv3_se10_spi_sleep`
- `/soc/pinctrl@f000000/qupv3_se11_spi_pins`
- `/soc/pinctrl@f000000/qupv3_se11_spi_pins/qupv3_se11_spi_active`
- `/soc/pinctrl@f000000/qupv3_se11_spi_pins/qupv3_se11_spi_sleep`
- `/soc/pinctrl@f000000/qupv3_se12_spi_pins`
- `/soc/pinctrl@f000000/qupv3_se12_spi_pins/qupv3_se12_spi_active`
- `/soc/pinctrl@f000000/qupv3_se12_spi_pins/qupv3_se12_spi_sleep`
- `/soc/pinctrl@f000000/qupv3_se13_spi_pins`
- `/soc/pinctrl@f000000/qupv3_se13_spi_pins/qupv3_se13_spi_active`
- `/soc/pinctrl@f000000/qupv3_se13_spi_pins/qupv3_se13_spi_sleep`
- `/soc/pinctrl@f000000/qupv3_se14_spi_pins`
- `/soc/pinctrl@f000000/qupv3_se14_spi_pins/qupv3_se14_spi_active`
- `/soc/pinctrl@f000000/qupv3_se14_spi_pins/qupv3_se14_spi_sleep`
- `/soc/pinctrl@f000000/qupv3_se15_spi_pins`
- `/soc/pinctrl@f000000/qupv3_se15_spi_pins/qupv3_se15_spi_active`
- `/soc/pinctrl@f000000/qupv3_se15_spi_pins/qupv3_se15_spi_sleep`
- `/soc/pinctrl@f000000/qupv3_se16_spi_pins`
- `/soc/pinctrl@f000000/qupv3_se16_spi_pins/qupv3_se16_spi_active`
- `/soc/pinctrl@f000000/qupv3_se16_spi_pins/qupv3_se16_spi_sleep`
- `/soc/pinctrl@f000000/qupv3_se17_spi_pins`
- `/soc/pinctrl@f000000/qupv3_se17_spi_pins/qupv3_se17_spi_active`
- `/soc/pinctrl@f000000/qupv3_se17_spi_pins/qupv3_se17_spi_sleep`
- `/soc/pinctrl@f000000/qupv3_se18_spi_pins`
- `/soc/pinctrl@f000000/qupv3_se18_spi_pins/qupv3_se18_spi_active`
- `/soc/pinctrl@f000000/qupv3_se18_spi_pins/qupv3_se18_spi_sleep`
- `/soc/pinctrl@f000000/qupv3_se19_spi_pins`
- `/soc/pinctrl@f000000/qupv3_se19_spi_pins/qupv3_se19_spi_active`
- `/soc/pinctrl@f000000/qupv3_se19_spi_pins/qupv3_se19_spi_sleep`
- `/soc/spi@980000`
    - compatible: `qcom,spi-geni`
    - reg: `0x980000+0x4000`
    - interrupts: `0x0 0x259 0x4`
    - clock-names: `se-clk, m-ahb, s-ahb`
- `/soc/spi@984000`
    - compatible: `qcom,spi-geni`
    - reg: `0x984000+0x4000`
    - interrupts: `0x0 0x25a 0x4`
    - clock-names: `se-clk, m-ahb, s-ahb`
- `/soc/spi@988000`
    - compatible: `qcom,spi-geni`
    - reg: `0x988000+0x4000`
    - interrupts: `0x0 0x25b 0x4`
    - clock-names: `se-clk, m-ahb, s-ahb`
- `/soc/spi@988000/ir-spi@0`
    - compatible: `ir-spi`
    - reg: `0x0+0x0`
- `/soc/spi@98c000`
    - compatible: `qcom,spi-geni`
    - reg: `0x98c000+0x4000`
    - interrupts: `0x0 0x25c 0x4`
    - clock-names: `se-clk, m-ahb, s-ahb`
- `/soc/spi@990000`
    - compatible: `qcom,spi-geni`
    - reg: `0x990000+0x4000`
    - interrupts: `0x0 0x25d 0x4`
    - clock-names: `se-clk, m-ahb, s-ahb`
- `/soc/spi@990000/himax_ts@0`
    - compatible: `himax,hxcommon`
    - reg: `0x0+0x0`
- `/soc/spi@994000`
    - compatible: `qcom,spi-geni`
    - reg: `0x994000+0x4000`
    - interrupts: `0x0 0x25e 0x4`
    - clock-names: `se-clk, m-ahb, s-ahb`
- `/soc/spi@998000`
    - compatible: `qcom,spi-geni`
    - reg: `0x998000+0x4000`
    - interrupts: `0x0 0x25f 0x4`
    - clock-names: `se-clk, m-ahb, s-ahb`
- `/soc/spi@99c000`
    - compatible: `qcom,spi-geni`
    - reg: `0x99c000+0x4000`
    - interrupts: `0x0 0x260 0x4`
    - clock-names: `se-clk, m-ahb, s-ahb`
- `/soc/spi@a80000`
    - compatible: `qcom,spi-geni`
    - reg: `0xa80000+0x4000`
    - interrupts: `0x0 0x161 0x4`
    - clock-names: `se-clk, m-ahb, s-ahb`
- `/soc/spi@a84000`
    - compatible: `qcom,spi-geni`
    - reg: `0xa84000+0x4000`
    - interrupts: `0x0 0x162 0x4`
    - clock-names: `se-clk, m-ahb, s-ahb`
- `/soc/spi@a88000`
    - compatible: `qcom,spi-geni`
    - reg: `0xa88000+0x4000`
    - interrupts: `0x0 0x163 0x4`
    - clock-names: `se-clk, m-ahb, s-ahb`
- `/soc/spi@a8c000`
    - compatible: `qcom,spi-geni`
    - reg: `0xa8c000+0x4000`
    - interrupts: `0x0 0x164 0x4`
    - clock-names: `se-clk, m-ahb, s-ahb`
- `/soc/spi@a90000`
    - compatible: `qcom,spi-geni`
    - reg: `0xa90000+0x4000`
    - interrupts: `0x0 0x165 0x4`
    - clock-names: `se-clk, m-ahb, s-ahb`
- `/soc/spi@a94000`
    - compatible: `qcom,spi-geni`
    - reg: `0xa94000+0x4000`
    - interrupts: `0x0 0x166 0x4`
    - clock-names: `se-clk, m-ahb, s-ahb`
- `/soc/spi@880000`
    - compatible: `qcom,spi-geni`
    - reg: `0x880000+0x4000`
    - interrupts: `0x0 0x175 0x4`
    - clock-names: `se-clk, m-ahb, s-ahb`
- `/soc/spi@884000`
    - compatible: `qcom,spi-geni`
    - reg: `0x884000+0x4000`
    - interrupts: `0x0 0x247 0x4`
    - clock-names: `se-clk, m-ahb, s-ahb`
- `/soc/spi@888000`
    - compatible: `qcom,spi-geni`
    - reg: `0x888000+0x4000`
    - interrupts: `0x0 0x248 0x4`
    - clock-names: `se-clk, m-ahb, s-ahb`
- `/soc/spi@88c000`
    - compatible: `qcom,spi-geni`
    - reg: `0x88c000+0x4000`
    - interrupts: `0x0 0x249 0x4`
    - clock-names: `se-clk, m-ahb, s-ahb`
- `/soc/spi@890000`
    - compatible: `qcom,spi-geni`
    - reg: `0x890000+0x4000`
    - interrupts: `0x0 0x24a 0x4`
    - clock-names: `se-clk, m-ahb, s-ahb`
- `/soc/spi@894000`
    - compatible: `qcom,spi-geni`
    - reg: `0x894000+0x4000`
    - interrupts: `0x0 0x24b 0x4`
    - clock-names: `se-clk, m-ahb, s-ahb`
- `/soc/touch_vddio_vreg`
    - compatible: `regulator-fixed`
- `/soc/xiaomi_touch`
    - compatible: `xiaomi-touch`

## 音频（codec/macro/soundwire）（156）

- `/soc/pinctrl@f000000/pri_mi2s_mclk`
- `/soc/pinctrl@f000000/pri_mi2s_mclk/pri_mi2s_mclk_sleep`
- `/soc/pinctrl@f000000/pri_mi2s_mclk/pri_mi2s_mclk_active`
- `/soc/pinctrl@f000000/pri_mi2s_sck`
- `/soc/pinctrl@f000000/pri_mi2s_sck/pri_mi2s_sck_sleep`
- `/soc/pinctrl@f000000/pri_mi2s_sck/pri_mi2s_sck_active`
- `/soc/pinctrl@f000000/pri_mi2s_ws`
- `/soc/pinctrl@f000000/pri_mi2s_ws/pri_mi2s_ws_sleep`
- `/soc/pinctrl@f000000/pri_mi2s_ws/pri_mi2s_ws_active`
- `/soc/pinctrl@f000000/pri_mi2s_sd0`
- `/soc/pinctrl@f000000/pri_mi2s_sd0/pri_mi2s_sd0_sleep`
- `/soc/pinctrl@f000000/pri_mi2s_sd0/pri_mi2s_sd0_active`
- `/soc/pinctrl@f000000/pri_mi2s_sd1`
- `/soc/pinctrl@f000000/pri_mi2s_sd1/pri_mi2s_sd1_sleep`
- `/soc/pinctrl@f000000/pri_mi2s_sd1/pri_mi2s_sd1_active`
- `/soc/pinctrl@f000000/sec_mi2s_mclk`
- `/soc/pinctrl@f000000/sec_mi2s_mclk/sec_mi2s_mclk_sleep`
- `/soc/pinctrl@f000000/sec_mi2s_mclk/sec_mi2s_mclk_active`
- `/soc/pinctrl@f000000/sec_mi2s_sck`
- `/soc/pinctrl@f000000/sec_mi2s_sck/sec_mi2s_sck_sleep`
- `/soc/pinctrl@f000000/sec_mi2s_sck/sec_mi2s_sck_active`
- `/soc/pinctrl@f000000/sec_mi2s_ws`
- `/soc/pinctrl@f000000/sec_mi2s_ws/sec_mi2s_ws_sleep`
- `/soc/pinctrl@f000000/sec_mi2s_ws/sec_mi2s_ws_active`
- `/soc/pinctrl@f000000/sec_mi2s_sd0`
- `/soc/pinctrl@f000000/sec_mi2s_sd0/sec_mi2s_sd0_sleep`
- `/soc/pinctrl@f000000/sec_mi2s_sd0/sec_mi2s_sd0_active`
- `/soc/pinctrl@f000000/sec_mi2s_sd1`
- `/soc/pinctrl@f000000/sec_mi2s_sd1/sec_mi2s_sd1_sleep`
- `/soc/pinctrl@f000000/sec_mi2s_sd1/sec_mi2s_sd1_active`
- `/soc/pinctrl@f000000/tert_mi2s_sck`
- `/soc/pinctrl@f000000/tert_mi2s_sck/tert_mi2s_sck_sleep`
- `/soc/pinctrl@f000000/tert_mi2s_sck/tert_mi2s_sck_active`
- `/soc/pinctrl@f000000/tert_mi2s_ws`
- `/soc/pinctrl@f000000/tert_mi2s_ws/tert_mi2s_ws_sleep`
- `/soc/pinctrl@f000000/tert_mi2s_ws/tert_mi2s_ws_active`
- `/soc/pinctrl@f000000/tert_mi2s_sd0`
- `/soc/pinctrl@f000000/tert_mi2s_sd0/tert_mi2s_sd0_sleep`
- `/soc/pinctrl@f000000/tert_mi2s_sd0/tert_mi2s_sd0_active`
- `/soc/pinctrl@f000000/tert_mi2s_sd1`
- `/soc/pinctrl@f000000/tert_mi2s_sd1/tert_mi2s_sd1_sleep`
- `/soc/pinctrl@f000000/tert_mi2s_sd1/tert_mi2s_sd1_active`
- `/soc/pinctrl@f000000/wcd938x_reset_active`
- `/soc/pinctrl@f000000/wcd938x_reset_sleep`
- `/soc/pinctrl@f000000/sbu_uart_en_ctrl/uart_audio_en_idle`
- `/soc/pinctrl@f000000/sbu_uart_en_ctrl/uart_audio_en_active`
- `/soc/usb_audio_qmi_dev`
    - compatible: `qcom,usb-audio-qmi-dev`
    - iommus: `0x47 0x180f 0x0`
    - qcom,iommu-dma: `0x64697361 0x626c6564`
- `/soc/audio_etm0`
    - compatible: `qcom,coresight-remote-etm`
- `/soc/qcom,msm-dai-mi2s`
    - compatible: `qcom,msm-dai-mi2s`
- `/soc/qcom,msm-dai-mi2s/qcom,msm-dai-q6-mi2s-prim`
    - compatible: `qcom,msm-dai-q6-mi2s`
- `/soc/qcom,msm-dai-mi2s/qcom,msm-dai-q6-mi2s-sec`
    - compatible: `qcom,msm-dai-q6-mi2s`
- `/soc/qcom,msm-dai-mi2s/qcom,msm-dai-q6-mi2s-tert`
    - compatible: `qcom,msm-dai-q6-mi2s`
- `/soc/qcom,msm-dai-mi2s/qcom,msm-dai-q6-mi2s-quat`
    - compatible: `qcom,msm-dai-q6-mi2s`
- `/soc/qcom,msm-dai-mi2s/qcom,msm-dai-q6-mi2s-quin`
    - compatible: `qcom,msm-dai-q6-mi2s`
- `/soc/qcom,msm-dai-mi2s/qcom,msm-dai-q6-mi2s-senary`
    - compatible: `qcom,msm-dai-q6-mi2s`
- `/soc/qcom,msm-dai-cdc-dma/qcom,msm-dai-wsa-cdc-dma-0-rx`
    - compatible: `qcom,msm-dai-cdc-dma-dev`
- `/soc/qcom,msm-dai-cdc-dma/qcom,msm-dai-wsa-cdc-dma-0-tx`
    - compatible: `qcom,msm-dai-cdc-dma-dev`
- `/soc/qcom,msm-dai-cdc-dma/qcom,msm-dai-wsa-cdc-dma-1-rx`
    - compatible: `qcom,msm-dai-cdc-dma-dev`
- `/soc/qcom,msm-dai-cdc-dma/qcom,msm-dai-wsa-cdc-dma-1-tx`
    - compatible: `qcom,msm-dai-cdc-dma-dev`
- `/soc/qcom,msm-dai-cdc-dma/qcom,msm-dai-wsa-cdc-dma-2-tx`
    - compatible: `qcom,msm-dai-cdc-dma-dev`
- `/soc/qcom,msm-dai-q6/qcom,msm-dai-q6-usb-audio-rx`
    - compatible: `qcom,msm-dai-q6-dev`
- `/soc/qcom,msm-dai-q6/qcom,msm-dai-q6-usb-audio-tx`
    - compatible: `qcom,msm-dai-q6-dev`
- `/soc/qcom,msm-audio-apr`
    - compatible: `qcom,msm-audio-apr`
- `/soc/qcom,msm-audio-apr/qcom,msm-audio-ion`
    - compatible: `qcom,msm-audio-ion`
    - iommus: `0x47 0x1801 0x0`
    - qcom,iommu-dma-addr-pool: `0x10000000 0x10000000`
- `/soc/qcom,msm-audio-apr/qcom,q6core-audio`
    - compatible: `qcom,q6core-audio`
- `/soc/qcom,msm-audio-apr/qcom,q6core-audio/vote_lpass_core_hw`
    - compatible: `qcom,audio-ref-clk`
- `/soc/qcom,msm-audio-apr/qcom,q6core-audio/vote_lpass_audio_hw`
    - compatible: `qcom,audio-ref-clk`
- `/soc/qcom,msm-audio-apr/qcom,q6core-audio/bolero-cdc/tx-macro@3220000`
    - compatible: `qcom,tx-macro`
    - reg: ``
    - clock-names: `tx_core_clk, tx_npl_clk`
- `/soc/qcom,msm-audio-apr/qcom,q6core-audio/bolero-cdc/tx-macro@3220000/tx_swr_master`
    - compatible: `qcom,swr-mstr`
    - interrupt-names: `swr_master_irq, swr_wake_irq`
    - clock-names: `lpass_core_hw_vote, lpass_audio_hw_vote`
- `/soc/qcom,msm-audio-apr/qcom,q6core-audio/bolero-cdc/tx-macro@3220000/tx_swr_master/wcd938x-tx-slave`
    - compatible: `qcom,wcd938x-slave`
    - reg: `0xd01170223+0x0`
- `/soc/qcom,msm-audio-apr/qcom,q6core-audio/bolero-cdc/rx-macro@3200000`
    - compatible: `qcom,rx-macro`
    - reg: ``
    - clock-names: `rx_core_clk, rx_npl_clk`
- `/soc/qcom,msm-audio-apr/qcom,q6core-audio/bolero-cdc/rx-macro@3200000/rx_swr_master`
    - compatible: `qcom,swr-mstr`
    - interrupts: `0x0 0x12a 0x4`
    - interrupt-names: `swr_master_irq`
    - clock-names: `lpass_core_hw_vote, lpass_audio_hw_vote`
- `/soc/qcom,msm-audio-apr/qcom,q6core-audio/bolero-cdc/rx-macro@3200000/rx_swr_master/wcd938x-rx-slave`
    - compatible: `qcom,wcd938x-slave`
    - reg: `0xd01170224+0x0`
- `/soc/qcom,msm-audio-apr/qcom,q6core-audio/bolero-cdc/wsa-macro@3240000`
    - compatible: `qcom,wsa-macro`
    - reg: ``
    - clock-names: `wsa_core_clk, wsa_npl_clk`
- `/soc/qcom,msm-audio-apr/qcom,q6core-audio/bolero-cdc/wsa-macro@3240000/wsa_swr_master`
    - compatible: `qcom,swr-mstr`
    - interrupts: `0x0 0xca 0x4`
    - interrupt-names: `swr_master_irq`
    - clock-names: `lpass_core_hw_vote, lpass_audio_hw_vote`
- `/soc/qcom,msm-audio-apr/qcom,q6core-audio/bolero-cdc/wsa-macro@3240000/wsa_swr_master/wsa881x@20170211`
    - compatible: `qcom,wsa881x`
    - reg: `0x1020170211+0x0`
- `/soc/qcom,msm-audio-apr/qcom,q6core-audio/bolero-cdc/wsa-macro@3240000/wsa_swr_master/wsa881x@20170212`
    - compatible: `qcom,wsa881x`
    - reg: `0x1020170212+0x0`
- `/soc/qcom,msm-audio-apr/qcom,q6core-audio/bolero-cdc/wsa-macro@3240000/wsa_swr_master/wsa881x@21170213`
    - compatible: `qcom,wsa881x`
    - reg: `0x1021170213+0x0`
- `/soc/qcom,msm-audio-apr/qcom,q6core-audio/bolero-cdc/wsa-macro@3240000/wsa_swr_master/wsa881x@21170214`
    - compatible: `qcom,wsa881x`
    - reg: `0x1021170214+0x0`
- `/soc/qcom,msm-audio-apr/qcom,q6core-audio/bolero-cdc/va-macro@3370000`
    - compatible: `qcom,va-macro`
    - reg: ``
    - clock-names: `lpass_audio_hw_vote`
- `/soc/qcom,msm-audio-apr/qcom,q6core-audio/bolero-cdc/wcd938x-codec`
    - compatible: `qcom,wcd938x-codec`
- `/soc/qcom,msm-audio-apr/qcom,q6core-audio/lpi_pinctrl@33c0000/quat_mi2s_sck`
- `/soc/qcom,msm-audio-apr/qcom,q6core-audio/lpi_pinctrl@33c0000/quat_mi2s_sck/quat_mi2s_sck_sleep`
- `/soc/qcom,msm-audio-apr/qcom,q6core-audio/lpi_pinctrl@33c0000/quat_mi2s_sck/quat_mi2s_sck_active`
- `/soc/qcom,msm-audio-apr/qcom,q6core-audio/lpi_pinctrl@33c0000/quat_mi2s_ws`
- `/soc/qcom,msm-audio-apr/qcom,q6core-audio/lpi_pinctrl@33c0000/quat_mi2s_ws/quat_mi2s_ws_sleep`
- `/soc/qcom,msm-audio-apr/qcom,q6core-audio/lpi_pinctrl@33c0000/quat_mi2s_ws/quat_mi2s_ws_active`
- `/soc/qcom,msm-audio-apr/qcom,q6core-audio/lpi_pinctrl@33c0000/quat_mi2s_sd0`
- `/soc/qcom,msm-audio-apr/qcom,q6core-audio/lpi_pinctrl@33c0000/quat_mi2s_sd0/quat_mi2s_sd0_sleep`
- `/soc/qcom,msm-audio-apr/qcom,q6core-audio/lpi_pinctrl@33c0000/quat_mi2s_sd0/quat_mi2s_sd0_active`
- `/soc/qcom,msm-audio-apr/qcom,q6core-audio/lpi_pinctrl@33c0000/quat_mi2s_sd1`
- `/soc/qcom,msm-audio-apr/qcom,q6core-audio/lpi_pinctrl@33c0000/quat_mi2s_sd1/quat_mi2s_sd1_sleep`
- `/soc/qcom,msm-audio-apr/qcom,q6core-audio/lpi_pinctrl@33c0000/quat_mi2s_sd1/quat_mi2s_sd1_active`
- `/soc/qcom,msm-audio-apr/qcom,q6core-audio/lpi_pinctrl@33c0000/quat_mi2s_sd2`
- `/soc/qcom,msm-audio-apr/qcom,q6core-audio/lpi_pinctrl@33c0000/quat_mi2s_sd2/quat_mi2s_sd2_sleep`
- `/soc/qcom,msm-audio-apr/qcom,q6core-audio/lpi_pinctrl@33c0000/quat_mi2s_sd2/quat_mi2s_sd2_active`
- `/soc/qcom,msm-audio-apr/qcom,q6core-audio/lpi_pinctrl@33c0000/quat_mi2s_sd3`
- `/soc/qcom,msm-audio-apr/qcom,q6core-audio/lpi_pinctrl@33c0000/quat_mi2s_sd3/quat_mi2s_sd3_sleep`
- `/soc/qcom,msm-audio-apr/qcom,q6core-audio/lpi_pinctrl@33c0000/quat_mi2s_sd3/quat_mi2s_sd3_active`
- `/soc/qcom,msm-audio-apr/qcom,q6core-audio/lpi_pinctrl@33c0000/lpi_i2s1_sck`
- `/soc/qcom,msm-audio-apr/qcom,q6core-audio/lpi_pinctrl@33c0000/lpi_i2s1_sck/lpi_i2s1_sck_sleep`
- `/soc/qcom,msm-audio-apr/qcom,q6core-audio/lpi_pinctrl@33c0000/lpi_i2s1_sck/lpi_i2s1_sck_active`
- `/soc/qcom,msm-audio-apr/qcom,q6core-audio/lpi_pinctrl@33c0000/lpi_i2s1_ws`
- `/soc/qcom,msm-audio-apr/qcom,q6core-audio/lpi_pinctrl@33c0000/lpi_i2s1_ws/lpi_i2s1_ws_sleep`
- `/soc/qcom,msm-audio-apr/qcom,q6core-audio/lpi_pinctrl@33c0000/lpi_i2s1_ws/lpi_i2s1_ws_active`
- `/soc/qcom,msm-audio-apr/qcom,q6core-audio/lpi_pinctrl@33c0000/lpi_i2s1_sd0`
- `/soc/qcom,msm-audio-apr/qcom,q6core-audio/lpi_pinctrl@33c0000/lpi_i2s1_sd0/lpi_i2s1_sd0_sleep`
- `/soc/qcom,msm-audio-apr/qcom,q6core-audio/lpi_pinctrl@33c0000/lpi_i2s1_sd0/lpi_i2s1_sd0_active`
- `/soc/qcom,msm-audio-apr/qcom,q6core-audio/lpi_pinctrl@33c0000/lpi_i2s1_sd1`
- `/soc/qcom,msm-audio-apr/qcom,q6core-audio/lpi_pinctrl@33c0000/lpi_i2s1_sd1/lpi_i2s1_sd1_sleep`
- `/soc/qcom,msm-audio-apr/qcom,q6core-audio/lpi_pinctrl@33c0000/lpi_i2s1_sd1/lpi_i2s1_sd1_active`
- `/soc/qcom,msm-audio-apr/qcom,q6core-audio/lpi_pinctrl@33c0000/lpi_i2s2_sck`
- `/soc/qcom,msm-audio-apr/qcom,q6core-audio/lpi_pinctrl@33c0000/lpi_i2s2_sck/lpi_i2s2_sck_sleep`
- `/soc/qcom,msm-audio-apr/qcom,q6core-audio/lpi_pinctrl@33c0000/lpi_i2s2_sck/lpi_i2s2_sck_active`
- `/soc/qcom,msm-audio-apr/qcom,q6core-audio/lpi_pinctrl@33c0000/lpi_i2s2_ws`
- `/soc/qcom,msm-audio-apr/qcom,q6core-audio/lpi_pinctrl@33c0000/lpi_i2s2_ws/lpi_i2s2_ws_sleep`
- `/soc/qcom,msm-audio-apr/qcom,q6core-audio/lpi_pinctrl@33c0000/lpi_i2s2_ws/lpi_i2s2_ws_active`
- `/soc/qcom,msm-audio-apr/qcom,q6core-audio/lpi_pinctrl@33c0000/lpi_i2s2_sd0`
- `/soc/qcom,msm-audio-apr/qcom,q6core-audio/lpi_pinctrl@33c0000/lpi_i2s2_sd0/lpi_i2s2_sd0_sleep`
- `/soc/qcom,msm-audio-apr/qcom,q6core-audio/lpi_pinctrl@33c0000/lpi_i2s2_sd0/lpi_i2s2_sd0_active`
- `/soc/qcom,msm-audio-apr/qcom,q6core-audio/lpi_pinctrl@33c0000/lpi_i2s2_sd1`
- `/soc/qcom,msm-audio-apr/qcom,q6core-audio/lpi_pinctrl@33c0000/lpi_i2s2_sd1/lpi_i2s2_sd1_sleep`
- `/soc/qcom,msm-audio-apr/qcom,q6core-audio/lpi_pinctrl@33c0000/lpi_i2s2_sd1/lpi_i2s2_sd1_active`
- `/soc/qcom,msm-audio-apr/qcom,q6core-audio/lpi_pinctrl@33c0000/wsa_swr_clk_pin`
- `/soc/qcom,msm-audio-apr/qcom,q6core-audio/lpi_pinctrl@33c0000/wsa_swr_clk_pin/wsa_swr_clk_sleep`
- `/soc/qcom,msm-audio-apr/qcom,q6core-audio/lpi_pinctrl@33c0000/wsa_swr_clk_pin/wsa_swr_clk_active`
- `/soc/qcom,msm-audio-apr/qcom,q6core-audio/lpi_pinctrl@33c0000/wsa_swr_data_pin`
- `/soc/qcom,msm-audio-apr/qcom,q6core-audio/lpi_pinctrl@33c0000/wsa_swr_data_pin/wsa_swr_data_sleep`
- `/soc/qcom,msm-audio-apr/qcom,q6core-audio/lpi_pinctrl@33c0000/wsa_swr_data_pin/wsa_swr_data_active`
- `/soc/qcom,msm-audio-apr/qcom,q6core-audio/lpi_pinctrl@33c0000/tx_swr_clk_sleep`
- `/soc/qcom,msm-audio-apr/qcom,q6core-audio/lpi_pinctrl@33c0000/tx_swr_clk_active`
- `/soc/qcom,msm-audio-apr/qcom,q6core-audio/lpi_pinctrl@33c0000/tx_swr_data1_sleep`
- `/soc/qcom,msm-audio-apr/qcom,q6core-audio/lpi_pinctrl@33c0000/tx_swr_data1_active`
- `/soc/qcom,msm-audio-apr/qcom,q6core-audio/lpi_pinctrl@33c0000/tx_swr_data2_sleep`
- `/soc/qcom,msm-audio-apr/qcom,q6core-audio/lpi_pinctrl@33c0000/tx_swr_data2_active`
- `/soc/qcom,msm-audio-apr/qcom,q6core-audio/lpi_pinctrl@33c0000/rx_swr_clk_sleep`
- `/soc/qcom,msm-audio-apr/qcom,q6core-audio/lpi_pinctrl@33c0000/rx_swr_clk_active`
- `/soc/qcom,msm-audio-apr/qcom,q6core-audio/lpi_pinctrl@33c0000/rx_swr_data_sleep`
- `/soc/qcom,msm-audio-apr/qcom,q6core-audio/lpi_pinctrl@33c0000/rx_swr_data_active`
- `/soc/qcom,msm-audio-apr/qcom,q6core-audio/lpi_pinctrl@33c0000/rx_swr_data1_sleep`
- `/soc/qcom,msm-audio-apr/qcom,q6core-audio/lpi_pinctrl@33c0000/rx_swr_data1_active`
- `/soc/qcom,msm-audio-apr/qcom,q6core-audio/wsa_swr_clk_data_pinctrl`
    - compatible: `qcom,msm-cdc-pinctrl`
- `/soc/qcom,msm-audio-apr/qcom,q6core-audio/rx_swr_clk_data_pinctrl`
    - compatible: `qcom,msm-cdc-pinctrl`
- `/soc/qcom,msm-audio-apr/qcom,q6core-audio/tx_swr_clk_data_pinctrl`
    - compatible: `qcom,msm-cdc-pinctrl`
- `/soc/qcom,msm-audio-apr/qcom,voice-mhi-audio`
    - compatible: `qcom,voice-mhi-audio`
    - memory-region: `0x33b`
- `/soc/qcom,msm-ext-disp/qcom,msm-ext-disp-audio-codec-rx`
    - compatible: `qcom,msm-ext-disp-audio-codec-rx`
- `/soc/wsa_spkr_en1_pinctrl`
    - compatible: `qcom,msm-cdc-pinctrl`
- `/soc/wsa_spkr_en2_pinctrl`
    - compatible: `qcom,msm-cdc-pinctrl`
- `/soc/wsa_core_clk`
    - compatible: `qcom,audio-ref-clk`
- `/soc/wsa_npl_clk`
    - compatible: `qcom,audio-ref-clk`
- `/soc/rx_core_clk`
    - compatible: `qcom,audio-ref-clk`
- `/soc/rx_npl_clk`
    - compatible: `qcom,audio-ref-clk`
- `/soc/tx_core_clk`
    - compatible: `qcom,audio-ref-clk`
- `/soc/tx_npl_clk`
    - compatible: `qcom,audio-ref-clk`
- `/soc/va_core_clk`
    - compatible: `qcom,audio-ref-clk`
- `/soc/va_npl_clk`
    - compatible: `qcom,audio-ref-clk`

## DSP / 固件加载（PIL/remoteproc）（63）

- `/soc/thermal-zones/cmpss-usr`
- `/soc/thermal-zones/cwlan-step/cooling-maps/cdsp-cdev`
- `/soc/thermal-zones/video-step/cooling-maps/cdsp-cdev`
- `/soc/thermal-zones/ddr-step/cooling-maps/cdsp-cdev`
- `/soc/thermal-zones/q6-hvx-step/cooling-maps/cdsp-cdev`
- `/soc/thermal-zones/camera-step/cooling-maps/cdsp-cdev`
- `/soc/thermal-zones/cmpss-step`
- `/soc/thermal-zones/cmpss-step/trips/cmpss-trip0`
- `/soc/thermal-zones/cmpss-step/cooling-maps/cdsp-cdev`
- `/soc/thermal-zones/npu-step/cooling-maps/cdsp-cdev`
- `/soc/qcom,devfreq-l3/qcom,cdsp-cdsp-l3-lat`
    - compatible: `qcom,devfreq-fw-voter`
- `/soc/qcom,msm-imem@146bf000/pil@94c`
    - compatible: `qcom,msm-imem-pil`
    - reg: `0x94c+0xc8`
- `/soc/qcom,ipa_fws`
    - compatible: `qcom,pil-tz-generic`
    - memory-region: `0x89`
- `/soc/qcom,ipa_uc`
    - compatible: `qcom,pil-tz-generic`
    - memory-region: `0x8a`
- `/soc/qcom,glink/adsp`
    - interrupts: `0x3 0x0 0x1`
    - label: `adsp`
- `/soc/qcom,glink/adsp/qcom,adsp_qrtr`
- `/soc/qcom,glink/adsp/qcom,adsp_glink_ssr`
- `/soc/qcom,glink/dsps/qcom,slpi_qrtr`
- `/soc/qcom,glink/dsps/qcom,slpi_glink_ssr`
- `/soc/qcom,glink/cdsp`
    - interrupts: `0x6 0x0 0x1`
    - label: `cdsp`
- `/soc/qcom,glink/cdsp/qcom,cdsp_qrtr`
- `/soc/qcom,glink/cdsp/qcom,msm_cdsprm_rpmsg`
    - compatible: `qcom,msm-cdsprm-rpmsg`
- `/soc/qcom,glink/cdsp/qcom,msm_cdsprm_rpmsg/qcom,cdsp-cdsp-l3-gov`
    - compatible: `qcom,cdsp-l3`
- `/soc/qcom,glink/cdsp/qcom,msm_cdsprm_rpmsg/qcom,msm_cdsp_rm`
    - compatible: `qcom,msm-cdsp-rm`
- `/soc/qcom,glink/cdsp/qcom,cdsp_glink_ssr`
- `/soc/qcom,lpass@17300000`
    - compatible: `qcom,pil-tz-generic`
    - reg: `0x17300000+0x100`
    - interrupt-names: `qcom,wdog, qcom,err-fatal, qcom,proxy-unvote, qcom,err-ready, qcom,stop-ack`
    - clock-names: `xo`
    - memory-region: `0x95`
- `/soc/qcom,turing@8300000`
    - compatible: `qcom,pil-tz-generic`
    - reg: `0x8300000+0x100000`
    - interrupt-names: `qcom,wdog, qcom,err-fatal, qcom,proxy-unvote, qcom,err-ready, qcom,stop-ack`
    - clock-names: `xo`
    - memory-region: `0x98`
- `/soc/qcom,venus@aab0000`
    - compatible: `qcom,pil-tz-generic`
    - reg: `0xaab0000+0x2000`
    - clock-names: `xo, core, ahb`
    - memory-region: `0x9c`
- `/soc/qcom,spss@1880000`
    - compatible: `qcom,pil-tz-generic`
    - reg: `0x188101c+0x4, 0x1881024+0x4, 0x1881028+0x4, 0x188103c+0x4, 0x1882014+0x4`
    - interrupts: `0x0 0x160 0x1`
    - clock-names: `xo`
    - memory-region: `0x88`
- `/soc/qcom,cvpss@abb0000`
    - compatible: `qcom,pil-tz-generic`
    - reg: `0xabb0000+0x2000`
    - memory-region: `0x9d`
- `/soc/qcom,npu@9800000`
    - compatible: `qcom,pil-tz-generic`
    - reg: `0x9800000+0x800000`
    - memory-region: `0x9e`
- `/soc/qcom,msm-cdsp-loader`
    - compatible: `qcom,cdsp-loader`
- `/soc/qcom,msm-adsprpc-mem`
    - compatible: `qcom,msm-adsprpc-mem-region`
    - memory-region: `0xa2`
- `/soc/mem_dump/etf_slpi`
- `/soc/mem_dump/etfslpi_reg`
- `/soc/qcom,ssc@5c00000`
    - compatible: `qcom,pil-tz-generic`
    - reg: `0x5c00000+0x4000`
    - interrupt-names: `qcom,wdog, qcom,err-fatal, qcom,proxy-unvote, qcom,err-ready, qcom,stop-ack`
    - clock-names: `xo`
    - memory-region: `0xa4`
- `/soc/ad-hoc-bus/slv-qns-cdsp-mem-noc`
    - label: `slv-qns-cdsp-mem-noc`
- `/soc/qcom,ion/qcom,ion-heap@14/cdsp`
    - memory-region: `0x165`
- `/soc/apps-smmu@15000000/adsp_tbu@1519d000`
    - compatible: `qcom,qsmmuv500-tbu`
    - reg: `0x1519d000+0x1000, 0x15182230+0x8`
- `/soc/qcom,smp2p-adsp`
    - compatible: `qcom,smp2p`
    - interrupts: `0x3 0x2 0x1`
- `/soc/qcom,smp2p-cdsp`
    - compatible: `qcom,smp2p`
    - interrupts: `0x6 0x2 0x1`
- `/soc/qcom,msm-adsp-loader`
    - compatible: `qcom,adsp-loader`
- `/soc/lmh_isense_cdsp`
    - compatible: `qcom,msm-limits-cdsp`
- `/soc/qcom,cvp@ab00000/qcom,msm-cvp,mem_cdsp`
    - compatible: `qcom,msm-cvp,mem-cdsp`
    - memory-region: `0x33f`
- `/soc/qcom,kgsl-hyp`
    - compatible: `qcom,pil-tz-generic`
- `/soc/ipcc-self-ping-cdsp`
    - compatible: `qcom,ipcc-self-ping`
- `/soc/ipcc-self-ping-adsp`
    - compatible: `qcom,ipcc-self-ping`
- `/soc/ipcc-self-ping-slpi`
    - compatible: `qcom,ipcc-self-ping`
- `/reserved-memory/pil_camera_region@86200000`
    - compatible: `removed-dma-pool`
    - reg: `0x86200000+0x500000`
- `/reserved-memory/pil_wlan_fw_region@86700000`
    - compatible: `removed-dma-pool`
    - reg: `0x86700000+0x100000`
- `/reserved-memory/pil_ipa_fw_region@86800000`
    - compatible: `removed-dma-pool`
    - reg: `0x86800000+0x10000`
- `/reserved-memory/pil_ipa_gsi_region@86810000`
    - compatible: `removed-dma-pool`
    - reg: `0x86810000+0xa000`
- `/reserved-memory/pil_gpu_region@8681a000`
    - compatible: `removed-dma-pool`
    - reg: `0x8681a000+0x2000`
- `/reserved-memory/pil_npu_region@86900000`
    - compatible: `removed-dma-pool`
    - reg: `0x86900000+0x500000`
- `/reserved-memory/pil_video_region@86e00000`
    - compatible: `removed-dma-pool`
    - reg: `0x86e00000+0x500000`
- `/reserved-memory/pil_cvp_region@87300000`
    - compatible: `removed-dma-pool`
    - reg: `0x87300000+0x500000`
- `/reserved-memory/pil_cdsp_region@87800000`
    - compatible: `removed-dma-pool`
    - reg: `0x87800000+0x1400000`
- `/reserved-memory/pil_slpi_region@88c00000`
    - compatible: `removed-dma-pool`
    - reg: `0x88c00000+0x2f00000`
- `/reserved-memory/pil_adsp_region@8bb00000`
    - compatible: `removed-dma-pool`
    - reg: `0x8bb00000+0x2500000`
- `/reserved-memory/pil_spss_region@8e000000`
    - compatible: `removed-dma-pool`
    - reg: `0x8e000000+0x100000`
- `/reserved-memory/cdsp_secure_heap@8e100000`
    - compatible: `removed-dma-pool`
    - reg: `0x8e100000+0x4600000`
- `/reserved-memory/adsp_region`
    - compatible: `shared-dma-pool`
- `/reserved-memory/cdsp_region`
    - compatible: `shared-dma-pool`

## 视频编解码（34）

- `/soc/thermal-zones/video-usr`
- `/soc/thermal-zones/video-step`
- `/soc/thermal-zones/video-step/trips/video-trip0`
- `/soc/qcom,videocc@abf0000`
    - compatible: `qcom,videocc-kona-v2, syscon`
    - reg: `0xabf0000+0x10000`
    - clock-names: `cfg_ahb_clk`
- `/soc/qcom,venus@aab0000`
    - compatible: `qcom,pil-tz-generic`
    - reg: `0xaab0000+0x2000`
    - clock-names: `xo, core, ahb`
    - memory-region: `0x9c`
- `/soc/ad-hoc-bus/mas-qnm-video0`
    - label: `mas-qnm-video0`
- `/soc/ad-hoc-bus/mas-qnm-video1`
    - label: `mas-qnm-video1`
- `/soc/ad-hoc-bus/mas-qnm-video-cvp`
    - label: `mas-qnm-video-cvp`
- `/soc/ad-hoc-bus/slv-qhs-venus-cfg`
    - label: `slv-qhs-venus-cfg`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_sw43404_amoled_wqhd_video`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_sharp_4k_dsc_video`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_sharp_qsync_wqhd_video`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_nt35597_wqxga_video_truly`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_nt35695b_truly_fhd_video`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_ext_bridge_4k_video`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_sim_video`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_dual_sim_video`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_xrsmrtvwr_video_jdi`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_j3s_37_02_0a_dsc_video`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_k81_42_02_0a_dual_cphy_video`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_k81_35_02_0b_dual_cphy_video`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_l81a_42_04_0a_dual_dphy_video`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_m82_36_02_0a_dual_dphy_video`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_m82_42_02_0b_dual_dphy_video`
- `/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_arglass_seeya_video`
- `/soc/qcom,vidc@aa00000`
    - compatible: `qcom,msm-vidc, qcom,kona-vidc`
    - reg: `0xaa00000+0x100000`
    - interrupts: `0x0 0xae 0x4`
    - clock-names: `gcc_video_axi0, core_clk, vcodec_clk`
- `/soc/qcom,vidc@aa00000/bus_cnoc`
    - compatible: `qcom,msm-vidc,bus`
    - label: `cnoc`
- `/soc/qcom,vidc@aa00000/venus_bus_ddr`
    - compatible: `qcom,msm-vidc,bus`
    - label: `venus-ddr`
- `/soc/qcom,vidc@aa00000/venus_bus_llcc`
    - compatible: `qcom,msm-vidc,bus`
    - label: `venus-llcc`
- `/soc/qcom,vidc@aa00000/non_secure_cb`
    - compatible: `qcom,msm-vidc,context-bank`
    - label: `venus_ns`
    - iommus: `0x47 0x2100 0x400`
    - qcom,iommu-dma-addr-pool: `0x25800000 0xba800000`
- `/soc/qcom,vidc@aa00000/secure_non_pixel_cb`
    - compatible: `qcom,msm-vidc,context-bank`
    - label: `venus_sec_non_pixel`
    - iommus: `0x47 0x2104 0x400`
    - qcom,iommu-dma-addr-pool: `0x1000000 0x24800000`
- `/soc/qcom,vidc@aa00000/secure_bitstream_cb`
    - compatible: `qcom,msm-vidc,context-bank`
    - label: `venus_sec_bitstream`
    - iommus: `0x47 0x2101 0x404`
    - qcom,iommu-dma-addr-pool: `0x500000 0xdfb00000`
- `/soc/qcom,vidc@aa00000/secure_pixel_cb`
    - compatible: `qcom,msm-vidc,context-bank`
    - label: `venus_sec_pixel`
    - iommus: `0x47 0x2103 0x400`
    - qcom,iommu-dma-addr-pool: `0x500000 0xdfb00000`
- `/reserved-memory/pil_video_region@86e00000`
    - compatible: `removed-dma-pool`
    - reg: `0x86e00000+0x500000`

## NPU / Hexagon（65）

- `/soc/thermal-zones/npu-usr`
- `/soc/thermal-zones/cwlan-step/cooling-maps/cdsp-cdev`
- `/soc/thermal-zones/cwlan-step/cooling-maps/npu_cdev`
- `/soc/thermal-zones/video-step/cooling-maps/cdsp-cdev`
- `/soc/thermal-zones/video-step/cooling-maps/npu_cdev`
- `/soc/thermal-zones/ddr-step/cooling-maps/cdsp-cdev`
- `/soc/thermal-zones/ddr-step/cooling-maps/npu_cdev`
- `/soc/thermal-zones/q6-hvx-step/cooling-maps/cdsp-cdev`
- `/soc/thermal-zones/q6-hvx-step/cooling-maps/npu_cdev`
- `/soc/thermal-zones/camera-step/cooling-maps/cdsp-cdev`
- `/soc/thermal-zones/camera-step/cooling-maps/npu_cdev`
- `/soc/thermal-zones/cmpss-step/cooling-maps/cdsp-cdev`
- `/soc/thermal-zones/cmpss-step/cooling-maps/npu_cdev`
- `/soc/thermal-zones/npu-step`
- `/soc/thermal-zones/npu-step/trips/npu-trip0`
- `/soc/thermal-zones/npu-step/cooling-maps/cdsp-cdev`
- `/soc/thermal-zones/npu-step/cooling-maps/npu_cdev`
- `/soc/qcom,devfreq-l3/qcom,cdsp-cdsp-l3-lat`
    - compatible: `qcom,devfreq-fw-voter`
- `/soc/qcom,npu-npu-llcc-bw`
    - compatible: `qcom,devbw`
- `/soc/qcom,npu-npu-llcc-bwmon@60300`
    - compatible: `qcom,bimc-bwmon4`
    - reg: `0x60400+0x300, 0x60300+0x200`
    - interrupts: `0x0 0x1dc 0x4`
    - clock-names: `npu_bwmon_ahb, npu_bwmon_axi`
- `/soc/qcom,npu-llcc-ddr-bw`
    - compatible: `qcom,devbw-ddr`
- `/soc/qcom,npu-llcc-ddr-bwmon@0x9093000`
    - compatible: `qcom,bimc-bwmon5`
    - reg: `0x9093000+0x1000`
    - interrupts: `0x0 0x51 0x4`
- `/soc/qcom,npudsp-npu-ddr-bw`
    - compatible: `qcom,devbw-ddr`
- `/soc/qcom,npudsp-npu-ddr-bwmon@70200`
    - compatible: `qcom,bimc-bwmon4`
    - reg: `0x70300+0x300, 0x70200+0x200`
    - interrupts: `0x0 0x9b 0x4`
    - clock-names: `npu_bwmon_ahb, npu_bwmon_axi`
- `/soc/qcom,npu-npu-ddr-latfloor`
    - compatible: `qcom,devbw-ddr`
- `/soc/qcom,npu-staticmap-mon`
    - compatible: `qcom,static-map`
    - clock-names: `cal_hm0_clk`
- `/soc/qcom,npucc@9980000`
    - compatible: `qcom,npucc-kona-v2, syscon`
    - reg: `0x9980000+0x10000, 0x9800000+0x10000, 0x9810000+0x10000`
- `/soc/qcom,glink/npu`
    - interrupts: `0x7 0x0 0x1`
    - label: `npu`
- `/soc/qcom,glink/npu/qcom,npu_qrtr`
- `/soc/qcom,glink/npu/qcom,npu_glink_ssr`
- `/soc/qcom,glink/cdsp`
    - interrupts: `0x6 0x0 0x1`
    - label: `cdsp`
- `/soc/qcom,glink/cdsp/qcom,cdsp_qrtr`
- `/soc/qcom,glink/cdsp/qcom,msm_cdsprm_rpmsg`
    - compatible: `qcom,msm-cdsprm-rpmsg`
- `/soc/qcom,glink/cdsp/qcom,msm_cdsprm_rpmsg/qcom,cdsp-cdsp-l3-gov`
    - compatible: `qcom,cdsp-l3`
- `/soc/qcom,glink/cdsp/qcom,msm_cdsprm_rpmsg/qcom,msm_cdsp_rm`
    - compatible: `qcom,msm-cdsp-rm`
- `/soc/qcom,glink/cdsp/qcom,cdsp_glink_ssr`
- `/soc/qcom,npu@9800000`
    - compatible: `qcom,pil-tz-generic`
    - reg: `0x9800000+0x800000`
    - memory-region: `0x9e`
- `/soc/qcom,msm-cdsp-loader`
    - compatible: `qcom,cdsp-loader`
- `/soc/ad-hoc-bus/fab-npu_noc`
    - label: `fab-npu_noc`
- `/soc/ad-hoc-bus/mas-qnm-npu`
    - label: `mas-qnm-npu`
- `/soc/ad-hoc-bus/mas-amm-npu-sys`
    - label: `mas-amm-npu-sys`
- `/soc/ad-hoc-bus/mas-amm-npu-sys-cdp-w`
    - label: `mas-amm-npu-sys-cdp-w`
- `/soc/ad-hoc-bus/slv-qns-cdsp-mem-noc`
    - label: `slv-qns-cdsp-mem-noc`
- `/soc/ad-hoc-bus/slv-qhs-npu-cfg`
    - label: `slv-qhs-npu-cfg`
- `/soc/ad-hoc-bus/slv-qns-npu-sys`
    - label: `slv-qns-npu-sys`
- `/soc/qcom,ion/qcom,ion-heap@14/cdsp`
    - memory-region: `0x165`
- `/soc/qcom,smp2p-cdsp`
    - compatible: `qcom,smp2p`
    - interrupts: `0x6 0x2 0x1`
- `/soc/qcom,smp2p-npu`
    - compatible: `qcom,smp2p`
    - interrupts: `0x7 0x2 0x1`
- `/soc/npu_etm0`
    - compatible: `qcom,coresight-remote-etm`
- `/soc/lmh_isense_cdsp`
    - compatible: `qcom,msm-limits-cdsp`
- `/soc/qcom,cvp@ab00000/qcom,msm-cvp,mem_cdsp`
    - compatible: `qcom,msm-cvp,mem-cdsp`
    - memory-region: `0x33f`
- `/soc/qcom,msm_npu@9800000`
    - compatible: `qcom,msm-npu`
    - reg: `0x9900000+0x20000, 0x99f0000+0x10000, 0x9980000+0x10000, 0x17c00000+0x10000, 0x1f40000+0x40000`
    - interrupts: `0x0 0x16c 0x4 0x0 0x16e 0x1 0x0 0x170 0x1 0x0 0x16d 0x4`
    - interrupt-names: `error_irq, wdg_bite_irq, ipc_irq, general_irq`
    - clock-names: `xo_clk, npu_core_clk, cal_hm0_clk, cal_hm1_clk, cal_hm0_cdc_clk, cal_hm1_cdc_clk, axi_clk, ahb_clk, dma_clk, llm_clk, llm_xo_clk, llm_temp_clk, llm_curr_clk, dl_llm_clk, isense_clk, dpm_clk, dpm_xo_clk, dl_dpm_clk, rsc_xo_clk, dpm_temp_clk, cal_hm0_dpm_ip_clk, cal_hm1_dpm_ip_clk, s2p_clk, bwmon_clk, cal_hm0_perf_cnt_clk, cal_hm1_perf_cnt_clk, bto_core_clk, dsp_core_clk_src`
    - iommus: `0x47 0x1081 0x400 0x47 0x1082 0x400 0x47 0x10a1 0x400 0x47 0x10a2 0x400 0x47 0x10c1 0x400 0x47 0x10c2 0x400`
- `/soc/qcom,msm_npu@9800000/qcom,npu-pwrlevels`
    - compatible: `qcom,npu-pwrlevels`
- `/soc/qcom,msm_npu@9800000/qcom,npu-pwrlevels/qcom,npu-pwrlevel@0`
    - reg: `0x0+0x0`
- `/soc/qcom,msm_npu@9800000/qcom,npu-pwrlevels/qcom,npu-pwrlevel@1`
    - reg: `0x1+0x0`
- `/soc/qcom,msm_npu@9800000/qcom,npu-pwrlevels/qcom,npu-pwrlevel@2`
    - reg: `0x2+0x0`
- `/soc/qcom,msm_npu@9800000/qcom,npu-pwrlevels/qcom,npu-pwrlevel@3`
    - reg: `0x3+0x0`
- `/soc/qcom,msm_npu@9800000/qcom,npu-pwrlevels/qcom,npu-pwrlevel@4`
    - reg: `0x4+0x0`
- `/soc/qcom,msm_npu@9800000/qcom,npu-pwrlevels/qcom,npu-pwrlevel@5`
    - reg: `0x5+0x0`
- `/soc/ipcc-self-ping-cdsp`
    - compatible: `qcom,ipcc-self-ping`
- `/soc/ipcc-self-ping-npu`
    - compatible: `qcom,ipcc-self-ping`
- `/reserved-memory/pil_npu_region@86900000`
    - compatible: `removed-dma-pool`
    - reg: `0x86900000+0x500000`
- `/reserved-memory/pil_cdsp_region@87800000`
    - compatible: `removed-dma-pool`
    - reg: `0x87800000+0x1400000`
- `/reserved-memory/cdsp_secure_heap@8e100000`
    - compatible: `removed-dma-pool`
    - reg: `0x8e100000+0x4600000`
- `/reserved-memory/cdsp_region`
    - compatible: `shared-dma-pool`

## 时钟/互连/电源（58）

- `/soc/interrupt-controller@b220000`
    - compatible: `qcom,kona-pdc`
    - reg: `0xb220000+0x30000, 0x17c000f0+0x60`
- `/soc/qcom,spmi@c440000/qcom,pm8150@0/clock-controller@5b00`
    - compatible: `qcom,spmi-clkdiv`
    - reg: `0x5b0000000200+0x0`
    - clock-names: `xo`
- `/soc/qcom,spmi@c440000/qcom,pm8150b@2/clock-controller@6000`
    - compatible: `qcom,spmi-clkdiv`
    - reg: `0x600000000100+0x0`
    - clock-names: `xo`
- `/soc/qcom,spmi@c440000/qcom,pm8150l@4/clock-controller@5b00`
    - compatible: `qcom,spmi-clkdiv`
    - reg: `0x5b0000000100+0x0`
    - clock-names: `xo`
- `/soc/rsc@18200000`
    - compatible: `qcom,rpmh-rsc`
    - reg: `0x18200000+0x10000, 0x18210000+0x10000, 0x18220000+0x10000`
    - interrupts: `0x0 0x3 0x4 0x0 0x4 0x4 0x0 0x5 0x4`
    - label: `apps_rsc`
- `/soc/rsc@18200000/qcom,rpmhclk`
    - compatible: `qcom,kona-rpmh-clk`
- `/soc/rsc@18200000/rpmh-regulator-mxlvl`
    - compatible: `qcom,rpmh-arc-regulator`
- `/soc/rsc@18200000/rpmh-regulator-cxlvl`
    - compatible: `qcom,rpmh-arc-regulator`
- `/soc/rsc@18200000/rpmh-regulator-smpa4`
    - compatible: `qcom,rpmh-vrm-regulator`
- `/soc/rsc@18200000/rpmh-regulator-smpa5`
    - compatible: `qcom,rpmh-vrm-regulator`
- `/soc/rsc@18200000/rpmh-regulator-smpa6`
    - compatible: `qcom,rpmh-vrm-regulator`
- `/soc/rsc@18200000/rpmh-regulator-ldoa2`
    - compatible: `qcom,rpmh-vrm-regulator`
- `/soc/rsc@18200000/rpmh-regulator-ldoa3`
    - compatible: `qcom,rpmh-vrm-regulator`
- `/soc/rsc@18200000/rpmh-regulator-lmxlvl`
    - compatible: `qcom,rpmh-arc-regulator`
- `/soc/rsc@18200000/rpmh-regulator-ldoa5`
    - compatible: `qcom,rpmh-vrm-regulator`
- `/soc/rsc@18200000/rpmh-regulator-ldoa6`
    - compatible: `qcom,rpmh-vrm-regulator`
- `/soc/rsc@18200000/rpmh-regulator-ldoa7`
    - compatible: `qcom,rpmh-vrm-regulator`
- `/soc/rsc@18200000/rpmh-regulator-ldoa9`
    - compatible: `qcom,rpmh-vrm-regulator`
- `/soc/rsc@18200000/rpmh-regulator-ldoa10`
    - compatible: `qcom,rpmh-vrm-regulator`
- `/soc/rsc@18200000/rpmh-regulator-lcxlvl`
    - compatible: `qcom,rpmh-arc-regulator`
- `/soc/rsc@18200000/rpmh-regulator-ldoa12`
    - compatible: `qcom,rpmh-vrm-regulator`
- `/soc/rsc@18200000/rpmh-regulator-ldoa13`
    - compatible: `qcom,rpmh-vrm-regulator`
- `/soc/rsc@18200000/rpmh-regulator-ldoa14`
    - compatible: `qcom,rpmh-vrm-regulator`
- `/soc/rsc@18200000/rpmh-regulator-ldoa15`
    - compatible: `qcom,rpmh-vrm-regulator`
- `/soc/rsc@18200000/rpmh-regulator-ldoa16`
    - compatible: `qcom,rpmh-vrm-regulator`
- `/soc/rsc@18200000/rpmh-regulator-ldoa17`
    - compatible: `qcom,rpmh-vrm-regulator`
- `/soc/rsc@18200000/rpmh-regulator-ldoa18`
    - compatible: `qcom,rpmh-vrm-regulator`
- `/soc/rsc@18200000/rpmh-regulator-gfxlvl`
    - compatible: `qcom,rpmh-arc-regulator`
- `/soc/rsc@18200000/rpmh-regulator-mmcxlvl`
    - compatible: `qcom,rpmh-arc-regulator`
- `/soc/rsc@18200000/rpmh-regulator-ebilvl`
    - compatible: `qcom,rpmh-arc-regulator`
- `/soc/rsc@18200000/rpmh-regulator-smpc7`
    - compatible: `qcom,rpmh-vrm-regulator`
- `/soc/rsc@18200000/rpmh-regulator-smpc8`
    - compatible: `qcom,rpmh-vrm-regulator`
- `/soc/rsc@18200000/rpmh-regulator-ldoc1`
    - compatible: `qcom,rpmh-vrm-regulator`
- `/soc/rsc@18200000/rpmh-regulator-ldoc2`
    - compatible: `qcom,rpmh-vrm-regulator`
- `/soc/rsc@18200000/rpmh-regulator-ldoc3`
    - compatible: `qcom,rpmh-vrm-regulator`
- `/soc/rsc@18200000/rpmh-regulator-ldoc4`
    - compatible: `qcom,rpmh-vrm-regulator`
- `/soc/rsc@18200000/rpmh-regulator-ldoc5`
    - compatible: `qcom,rpmh-vrm-regulator`
- `/soc/rsc@18200000/rpmh-regulator-ldoc6`
    - compatible: `qcom,rpmh-vrm-regulator`
- `/soc/rsc@18200000/rpmh-regulator-ldoc7`
    - compatible: `qcom,rpmh-vrm-regulator`
- `/soc/rsc@18200000/rpmh-regulator-ldoc8`
    - compatible: `qcom,rpmh-vrm-regulator`
- `/soc/rsc@18200000/rpmh-regulator-ldoc9`
    - compatible: `qcom,rpmh-vrm-regulator`
- `/soc/rsc@18200000/rpmh-regulator-ldoc10`
    - compatible: `qcom,rpmh-vrm-regulator`
- `/soc/rsc@18200000/rpmh-regulator-ldoc11`
    - compatible: `qcom,rpmh-vrm-regulator`
- `/soc/rsc@18200000/rpmh-regulator-bobc1`
    - compatible: `qcom,rpmh-vrm-regulator`
- `/soc/rsc@18200000/rpmh-regulator-smpf1`
    - compatible: `qcom,rpmh-vrm-regulator`
- `/soc/rsc@18200000/rpmh-regulator-smpf2`
    - compatible: `qcom,rpmh-vrm-regulator`
- `/soc/rsc@18200000/rpmh-regulator-ldof1`
    - compatible: `qcom,rpmh-vrm-regulator`
- `/soc/rsc@18200000/rpmh-regulator-ldof2`
    - compatible: `qcom,rpmh-vrm-regulator`
- `/soc/rsc@18200000/rpmh-regulator-ldof3`
    - compatible: `qcom,rpmh-vrm-regulator`
- `/soc/rsc@18200000/rpmh-regulator-ldof4`
    - compatible: `qcom,rpmh-vrm-regulator`
- `/soc/rsc@18200000/rpmh-regulator-ldof5`
    - compatible: `qcom,rpmh-vrm-regulator`
- `/soc/rsc@18200000/rpmh-regulator-ldof6`
    - compatible: `qcom,rpmh-vrm-regulator`
- `/soc/rsc@18200000/rpmh-regulator-ldof7`
    - compatible: `qcom,rpmh-vrm-regulator`
- `/soc/rsc@af20000`
    - compatible: `qcom,rpmh-rsc`
    - reg: `0xaf20000+0x10000`
    - interrupts: `0x0 0x81 0x4`
    - label: `disp_rsc`
- `/soc/rsc@af20000/sde_rsc_rpmh`
    - compatible: `qcom,sde-rsc-rpmh`
- `/soc/mem_dump/rpmh`
- `/soc/qcom,rpmh-master-stats@b221200`
    - compatible: `qcom,rpmh-master-stats-v1`
    - reg: `0xb221200+0x60`
- `/reserved-memory/reserved-memory@80860000`
    - compatible: `qcom,cmd-db`
    - reg: `0x80860000+0x20000`

## FDT 里出现的固件文件名

- `CAMERA_ICP.elf`  ← `/soc/qcom,a5@ac00000` (`fw_name`)

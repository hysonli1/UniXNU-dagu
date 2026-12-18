# UniXNU-dagu

[UniXNU](https://github.com/UniXNU/UniXNU)（将 XNU 内核移植到非 Apple ARM64 硬件）在 **小米平板 5 Pro 12.4**（`dagu`，22081281AC，Qualcomm SM8250-AC / Adreno 650 / QCA6390，8+128，6 GiB XNU）上的设备仓库：在裸机上运行原生 **iPadOS 17.7.11（21H461，`iPad7,1`）**，并与 Android 双系统共存（`boot_a`/`boot_b`，`userdata` 缩容切出 48 GiB 作为 `unixnu` 系统分区）。

> 最新状态：**2026-12-18** — 全机核心硬件外设、音视频硬件编解码、无线网络、**Sensors 全栈 S1–S3-2（SM8250 SLPI PAS-12 / FastRPC 反向 `apps_std` / Qualcomm SEE 持续流开机自启，5 颗物理传感器 + AP 温感/霍尔直喂 HID/`CoreBrightness`/`HWMonitor` 22 节点）**、**Wave 2 单 47 GiB 动态 APFS 整盘容器（`UfsDisk` + 原生 `SystemAppMigrator` + 19.2 MHz `rtclock` 修复）**、**`package/` 四层目录重组（`core / soc / drivers / _NO_USE`）**、`HWMonitor` v3、`SysHook` Phase 1–3、`DaguBoardInit` 统一早启与 GNU Make（`dagu.mk` / 19 模块 = 19 `.a`）构建体系均已实机验收通过；官方框架仓 `../UniXNU/` 保持**零修改**。

## 硬件与功能支持现状

| 类别 | 状态 | 说明 |
|---|---|---|
| **启动 / 存储 / 双系统** | ✅ | Mu-Silicium UEFI + DarwinBoot + 自研 `UfsDisk`（`libUfsDisk.a`）+ 单 47 GiB 动态 APFS 容器（OS+Data 共享空间，无 Data seed `boot.img`，原生 `SystemAppMigrator` 预装系统应用 + 19.2 MHz `rtclock` 修复），与 Android 共存 |
| **显示 & 背光** | ✅ | DPU 零拷贝直扫（60 / 120 Hz，`dpu-scanout=2`）+ 双 KTZ8866 I2C 背光（`0..2047`） |
| **GPU（Adreno 650）** | ✅ | 全彩 Metal 桌面、SPI 300 真中断、异步 Submit、每进程 SMMU 页表、`CP_SMMU_TABLE_UPDATE(0x53)` 硬件切表、CacheMaint 收底 |
| **CPU 调频（EPSS）** | ✅ | SM8250-AC 8 核三簇厂家 LUT 真调频（`1517 / 1766 / 1978 MHz` 等多档可热调） |
| **触摸 / 按键 / 传感器** | ✅ | HX83121A SPI 触控（~110 Hz + 边缘手势）、PM8150 实体按键；TSENS0/1 + PM8150x ADC5 温感、4 路霍尔；SLPI FastRPC+SEE 开机自启（LSM6DSO 加速度/陀螺仪 25 Hz + 硬件自动旋转迟滞、AK0991x 磁力计 10 Hz、TCS3701 前置光感直通 CoreBrightness、BU27030 后置光感，22 个 `HWMonitor` 节点） |
| **电源 / 充电 / RTC** | ✅ | 双 BQ27Z561 1S2P 电量计、PM8150B SMB5 2.5A 提流 + SW JEITA 温控、PM8150 硬件只读 RTC、PSCI 关机/重启 |
| **音频（Audio）** | ✅ | ADSP PAS 1 + 4×CS35L41 功放 + 4×WCD938x 模拟麦全双工 + CoreAudio HAL 插件（`Audio/userland/`） |
| **视频（Video IRIS2）** | ✅ | `AppleD5500` H.264/HEVC 4K60 零拷贝硬解 + 动态 4 档 OPP；`VtParavirt`（`,ver=3`）H.264/HEVC 硬件编码（WebCodecs / MediaRecorder） |
| **Wi-Fi / 蓝牙（QCA6390）** | ✅ | `ath11k` PCIe/MSI `en0` 5 GHz 联网（`unixnu-wpa_supplicant`）；SE6 UART + Skywalk 蓝牙全栈（真实设备配对连接） |
| **USB / 调试 / 观测** | ✅ | Apple 复合身份（CDC 控制台 + 原生 `usbmux` + `lockdownd` 自动配对信任、`pymobiledevice3` 全通）、`HWMonitor` v3 + `dagu-diagd` + `DebugTrace v2` |
| **未点亮外围器件** | ⬜ | 磁吸键盘（`nanosic,803`）、主动触控笔 + 侧边无线充笔（`HX83121A` 笔模式 / `idt,p9418`）、线性马达（`aw8697`）、双电荷泵 67W 快充 & USB-PD（`bq2597x` / `usbpd-pm`）、USB Host (OTG) & DP 输出（`ps5169` / `sde-dp`）、前后摄与闪光灯（Spectra 480，未立项）、GNSS（`bcm4775`，未立项）、SLPI SAR 人体电容感应（`SX932x ×2`，暂不做） |
| **已知尾项 / 顺延** | ⏳ | 90°/270° 横屏 `AdrenoMetal` 旋转渲染（传感器方向已正常，卡 GPU 旋转纹理）、电源键长按/设置滑动关机与深睡（S2R）、CoreBrightness 自动亮度下限微调 |

## 仓库架构与目录布局

`package/` 严格遵循 **四层目录分层** 与 **「1 个模块目录 = 1 个 `.a`」**（共 19 个现役模块，各配几行 `build.mk` 接入 `scripts/dagu/dagu.mk`）：

- **`package/core/`（核心公共底座、板级编排与系统 Hook，3 个模块）**：
  - `Common/`（`types.h`、`debug/` v2 + `DaguCmdRegistry`、`hwmonitor/` v3、`mmio/`、`fs/`、`init/DaguInitTable`、`bootlog/`）
  - `Board/`（5 张板级真源表 + `DaguBoardInit` L0–L6 含 `dagu_board_init_run_bsd()` + `DaguBoardCmds`）
  - `SysHook/`（内核声明式联合挂载/沙箱白名单驱动 + `hooks/<os-profile>/*.toml` + `scripts/dagu/compose-hooks.py` 单趟编排）
- **`package/soc/`（SM8250 SoC 单一主权层，1 个模块）**：
  - `Qcom/`（`clk/`、`pinctrl/`、`geni/`、`spmi/`、`rpmh/`、`scm/`、`ipc/`、`smmu/`）
- **`package/drivers/`（功能与外设驱动，15 个模块）**：
  - `Adreno650/`、`Audio/`（内核 `kernel/` + 纯用户态 `userland/`）、`Backlight/`、`Bluetooth/`、`Buttons/`、`Display/`、`KeyStore/`、`Performance/`（`epss/`）、`Power/`（`platform/battery/charging/rtc`）、`Sensors/`（`qcom/{hall,tsens,adc,slpi/fastrpc}` + `sink/` + `simulated/` + `hub/`）、`Touch/`、`UfsDisk/`、`Usb/`（`libUsb.a`）、`Video/`、`Wifi/`
- **`package/_NO_USE/`（归档区，不参与构建与门禁）**：存放已退役的旧三容器 `NativeUfs` 与旧脚本。
- **配置 / 补丁 / 构建**：
  - `board.toml`、`configs/dagu_defconfig`、`dts/dagu.dts`（仅内存节点）
  - `patches/`（共 18 个补丁：`patches/xnu/` 含 `usb-console/` 共 10 个本地 XNU 补丁、`patches/dagu-display-*.patch` 5 个、`patches/dagu-gpu-metal-*.patch` 2 个、`patches/scripts/dagu-ufs-archive-path.patch` 1 个；详见 [`patches/README.md`](patches/README.md)）
  - `scripts/check-device.sh`（一键离线全仓门禁）、`scripts/dagu/`（`dagu.mk` / `module.mk` / `dagu-cc.py` / `dagu-make.py` / `macho_gate.py` + 4 个特异内核脚本 + `build-single-apfs-image.py` + `compose-hooks.py` + `check-modules.py`）与 `scripts/dagu/userland/`（7 个手工用户态/GPU 构建脚本）
- **`_work/`**（独立文档仓 [UniXNU-dagu-docs](https://github.com/lihaisong1/UniXNU-dagu-docs)，本地位于 `_work/`）：全局状态看板、决策日志、架构规范、模块规格与构建/取证/Web 诊断工具。

## 常用构建与门禁命令

```bash
# 1. 提交前离线全仓门禁（macho_gate + dagu-cc + check-modules + 31/31 host 测试套件）
bash scripts/check-device.sh

# 2. 改 defconfig 后刷新 .config，并编译内核（GNU Make dagu.mk 编 19 个 .a）
bash _work/tools/build/defconfig-dagu.sh
bash _work/tools/build/build-all.sh kernel-boot

# 3. 改了 SysHook/用户态后重编 hooks + 打包 boot.img（build-boot.sh 自动加载 build/hooks/hooks-build.env）
bash _work/tools/build/build-all.sh hooks-boot

# 4. 生成单 47 GiB APFS 整盘镜像（含 raw + Android sparse v2 + 校验）
sudo python3 scripts/dagu/build-single-apfs-image.py --skip-setup
```

## 文档入口

| 想知道 | 去哪 |
|---|---|
| **现在做到哪、最新黄金镜像、子系统总览** | [`_work/index.md`](_work/index.md) |
| 全机模块点亮路线图（M0→M5） | [`_work/knowledge/dagu-roadmap.md`](_work/knowledge/dagu-roadmap.md) |
| 四层 SoC 架构规范 / SysHook 契约 | [`_work/knowledge/soc-architecture-refactor.md`](_work/knowledge/soc-architecture-refactor.md)、[`_work/knowledge/syshook-architecture.md`](_work/knowledge/syshook-architecture.md) |
| UFS / GPU / Video 架构与计划权威 | [`package/drivers/UfsDisk/ARCHITECTURE.md`](package/drivers/UfsDisk/ARCHITECTURE.md)；[`package/drivers/Adreno650/PLAN.md`](package/drivers/Adreno650/PLAN.md) / [`ARCHITECTURE.md`](package/drivers/Adreno650/ARCHITECTURE.md)；[`package/drivers/Video/PLAN.md`](package/drivers/Video/PLAN.md) / [`ARCHITECTURE.md`](package/drivers/Video/ARCHITECTURE.md) |
| 补丁目录与脚本目录手册 | [`patches/README.md`](patches/README.md)、[`_work/knowledge/scripts-catalog.md`](_work/knowledge/scripts-catalog.md) |
| AI/开发者规则（四条铁律、落点、提交） | [`AGENTS.md`](AGENTS.md)、[`work-rules.md`](work-rules.md) |
| 工具用途与用法（构建/取证/监控/Web 诊断） | [`_work/tools/README.md`](_work/tools/README.md) |

## 相关仓库

- 官方框架：[UniXNU/UniXNU](https://github.com/UniXNU/UniXNU) ｜ 文档 <https://unixnu.com>
- 固件仓（Mu-Silicium UEFI）：[lihaisong1/UniXNU-uefi-dagu](https://github.com/lihaisong1/UniXNU-uefi-dagu)
- 工作记录与文档仓（`_work/`）：[lihaisong1/UniXNU-dagu-docs](https://github.com/lihaisong1/UniXNU-dagu-docs)

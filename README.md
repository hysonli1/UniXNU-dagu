# UniXNU-dagu

[UniXNU](https://github.com/UniXNU/UniXNU)（将 XNU 内核移植到非 Apple ARM64 硬件）在 **小米平板 5 Pro 12.4**（`dagu`，22081281AC，Qualcomm SM8250-AC / Adreno 650 / QCA6390，8+128，6 GiB XNU）上的设备仓库：在裸机上运行原生 **iPadOS 17.7.11（21H461，`iPad7,1`）**，并与 Android 双系统共存（`boot_a`/`boot_b`，`userdata` 缩容切出 48 GiB 作为 `unixnu` 系统分区）。

> 最新状态：**2026-12-16** — 全机核心硬件外设、音视频硬件编解码、无线网络、整仓四层 SoC 解耦、`HWMonitor` v3、`SysHook` 声明式挂载编排与 **GNU Make（`dagu.mk` / 19 目录 = 19 `.a`）** 内核构建体系均已实机验收通过；官方框架仓 `../UniXNU/` 保持**零修改**。

## 硬件与功能支持现状

| 类别 | 状态 | 说明 |
|---|---|---|
| **启动 / 存储 / 双系统** | ✅ | Mu-Silicium UEFI + DarwinBoot + `NativeUfs` 异步 I/O + 37 GiB Data seed，与 Android 共存 |
| **显示 & 背光** | ✅ | DPU 零拷贝直扫（60 / 120 Hz，`dpu-scanout=2`）+ 双 KTZ8866 I2C 背光（`0..2047`） |
| **GPU（Adreno 650）** | ✅ | 全彩 Metal 桌面、SPI 300 真中断、异步 Submit、每进程 SMMU 页表、`CP_SMMU_TABLE_UPDATE(0x53)` 硬件切表、CacheMaint 收底 |
| **CPU 调频（EPSS）** | ✅ | SM8250-AC 8 核三簇厂家 LUT 真调频（`1517 / 1766 / 1978 MHz` 等多档可热调） |
| **触摸 / 按键 / 传感器** | ✅ | HX83121A SPI 触控（~110 Hz + 全面屏边缘手势）、PM8150 SPMI 实体按键、翻盖霍尔 + 姿态拟合 |
| **电源 / 充电 / RTC** | ✅ | 双 BQ27Z561 1S2P 电量计、PM8150B SMB5 2.5A 提流 + SW JEITA 温控、PM8150 硬件只读 RTC、PSCI 关机/重启 |
| **音频（Audio）** | ✅ | ADSP PAS 1 + 4×CS35L41 功放 + 4×WCD938x 模拟麦全双工 + CoreAudio HAL 插件 |
| **视频（Video IRIS2）** | ✅ | `AppleD5500` H.264/HEVC 4K60 零拷贝硬解 + 动态 4 档 OPP；`VtParavirt`（`,ver=3`）H.264/HEVC 硬件编码（WebCodecs / MediaRecorder） |
| **Wi-Fi / 蓝牙（QCA6390）** | ✅ | `ath11k` PCIe/MSI `en0` 5 GHz 联网（`unixnu-wpa_supplicant`）；SE6 UART + Skywalk 蓝牙全栈（真实设备配对连接） |
| **USB / 调试 / 观测** | ✅ | Apple 复合身份（CDC 控制台 + 原生 `usbmux` + `lockdownd` 自动配对信任、`pymobiledevice3` 全通）、`HWMonitor` v3 + `dagu-diagd` + `DebugTrace v2` |
| **顺延 / 未立项** | ⏳ | 90°/270° 横屏 `AdrenoMetal` 旋转渲染、SysHook Phase 3 预算回收、Camera（暂未立项） |

## 仓库架构与目录布局

`package/` 严格遵循 **四层 SoC 解耦** 与 **「1 个一级目录 = 1 个 `.a`」**（共 19 个一级目录，均配几行 `build.mk` 接入 `scripts/dagu/dagu.mk`）：

- **Layer 0 通用底座**：`package/Common/`（`types.h`、`DebugUtil` v2 + `DaguCmdRegistry`、`hwmonitor/` v3、`mmio/`、`fs/`、`init/DaguInitTable`、`bootlog/`、`gate/macho_gate.py`）
- **Layer 1 SM8250 SoC 单一主权层**：`package/_Qcom/`（`clk/`、`pinctrl/`、`geni/`、`spmi/`、`rpmh/`、`scm/`、`ipc/`、`smmu/`）
- **Layer 1.5 系统 Hook 层**：`package/_SysHook/`（内核声明式联合挂载/沙箱白名单驱动 + `hooks/<os-profile>/*.toml` + `scripts/dagu/compose-hooks.py` 单趟编排）
- **Layer 2 板级真源与编排**：`package/Board/`（5 张硬件真源表 + `DaguBoardInit` L0–L6 + `DaguBoardCmds`）
- **Layer 3 功能与外设驱动**：`package/Adreno650/`、`Audio/`（含用户态 `hal/`）、`Video/`、`Display/`、`Touch/`、`Backlight/`、`Buttons/`、`KeyStore/`、`Performance/`（`epss/`）、`Power/`（`platform/battery/charging/rtc`）、`Sensors/`（`qcom/dagu/simulated/hub`）、`Bluetooth/`、`Wifi/`、`UsbDagu/`、`NativeUfs/`
- **配置 / 补丁 / 构建**：
  - `board.toml`、`configs/dagu_defconfig`、`dts/dagu.dts`（仅内存节点）
  - `patches/xnu/`（板级 XNU 补丁）、`patches/scripts/`（如 `dagu-ufs-archive-path.patch`）、`patches/dagu-*.patch`（显示/Metal 前端补丁）
  - `scripts/check-device.sh`（一键离线全仓门禁）、`scripts/dagu/`（`dagu.mk` / `module.mk` / `dagu-cc.py` / `dagu-make.py` + 4 个特异内核脚本 + 用户态/打包脚本 + `check-modules.py`）
- **`_work/`**（独立文档仓 [UniXNU-dagu-docs](https://github.com/lihaisong1/UniXNU-dagu-docs)，本地位于 `_work/`）：全局状态看板、决策日志、架构蓝图、模块规格与构建/取证/Web 诊断工具。

## 常用构建与门禁命令

```bash
# 1. 提交前离线全仓门禁（macho_gate + dagu-cc + check-modules + 31/31 host 测试套件）
bash scripts/check-device.sh

# 2. 改 defconfig 后刷新 .config，并编译内核（GNU Make dagu.mk 编 19 个 .a）
bash _work/tools/build/defconfig-dagu.sh
MAKEFLAGS='BUILD_DSYM=0' bash _work/tools/build/build-all.sh kernel

# 3. 校验/编排 SysHook，并打包 payload + boot.img（自动生成 build/hooks/owner-trust.bundle）
python3 scripts/dagu/compose-hooks.py --check
HOOKS_ENV=build/hooks/hooks-build.env bash _work/tools/build/build-boot.sh
```

## 文档入口

| 想知道 | 去哪 |
|---|---|
| **现在做到哪、最新黄金镜像、子系统总览** | [`_work/index.md`](_work/index.md) |
| 全机模块点亮路线图（M0→M5） | [`_work/knowledge/dagu-roadmap.md`](_work/knowledge/dagu-roadmap.md) |
| 四层 SoC 架构解耦蓝图 / SysHook 规格 | [`_work/knowledge/soc-architecture-refactor.md`](_work/knowledge/soc-architecture-refactor.md)、[`_work/knowledge/syshook-architecture.md`](_work/knowledge/syshook-architecture.md) |
| GPU / Video 计划与架构权威 | [`package/Adreno650/PLAN.md`](package/Adreno650/PLAN.md) / [`ARCHITECTURE.md`](package/Adreno650/ARCHITECTURE.md)；[`package/Video/PLAN.md`](package/Video/PLAN.md) / [`ARCHITECTURE.md`](package/Video/ARCHITECTURE.md) |
| 脚本目录手册（`dagu.mk` 与 21 个脚本） | [`_work/knowledge/scripts-catalog.md`](_work/knowledge/scripts-catalog.md) |
| AI/开发者规则（四条铁律、落点、提交） | [`AGENTS.md`](AGENTS.md)、[`work-rules.md`](work-rules.md) |
| 工具用途与用法（构建/取证/监控/Web 诊断） | [`_work/tools/README.md`](_work/tools/README.md) |

## 相关仓库

- 官方框架：[UniXNU/UniXNU](https://github.com/UniXNU/UniXNU) ｜ 文档 <https://unixnu.com>
- 固件仓（Mu-Silicium UEFI）：[lihaisong1/UniXNU-uefi-dagu](https://github.com/lihaisong1/UniXNU-uefi-dagu)
- 工作记录与文档仓（`_work/`）：[lihaisong1/UniXNU-dagu-docs](https://github.com/lihaisong1/UniXNU-dagu-docs)

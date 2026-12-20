<div align="center">

# UniXNU-dagu

**在小米平板 5 Pro 12.4（`dagu` / Qualcomm SM8250-AC）裸机上运行原生 iPadOS 17.7.11**

![Device](https://img.shields.io/badge/Device-Xiaomi%20Pad%205%20Pro%2012.4%20(dagu)-orange?style=flat-square)
![SoC](https://img.shields.io/badge/SoC-SM8250--AC%20%7C%20Adreno%20650-blue?style=flat-square)
![OS](https://img.shields.io/badge/iPadOS-17.7.11%20(21H461%20%7C%20iPad7%2C1)-black?style=flat-square)
![Upstream](https://img.shields.io/badge/UniXNU%20Upstream-Zero%20Modifications-brightgreen?style=flat-square)
![Updated](https://img.shields.io/badge/Updated-2026--12--20-lightgrey?style=flat-square)

基于 [UniXNU](https://github.com/UniXNU/UniXNU) 的设备仓库，与原厂 Android 双系统共存（`boot_a` / `boot_b`，独立 48 GiB `unixnu` 分区），官方框架仓 `../UniXNU/` 严格保持**零修改**。

</div>

---

## 📱 目标硬件概览

| 项目 | 规格 |
|---|---|
| **设备型号** | 小米平板 5 Pro 12.4（`dagu`，`22081281AC`） |
| **SoC / GPU** | Qualcomm SM8250-AC（8 核三簇 EPSS） / Adreno 650 |
| **内存 / 存储** | 8 GiB LPDDR5（XNU 可用 6 GiB） / 128 GiB UFS（单 47 GiB 动态 APFS 整盘容器） |
| **屏幕 / 背光** | 12.4" `2560×1600` 60/120 Hz LCD（DPU 直扫） / 双 KTZ8866 I2C 背光 |
| **音频 / 无线** | ADSP PAS 1 · 4×CS35L41 · WCD938x 模拟麦 / QCA6390（Wi-Fi 5 GHz + 蓝牙） |
| **目标系统** | 原生 iPadOS 17.7.11（`21H461`，`iPad7,1`），与 Android 双系统共存 |

---

## ✅ 硬件与功能支持矩阵

> 状态说明：`✅` 已点亮可用 ｜ `🟡` 已点亮但存在已知限制 ｜ `⬜` 暂未适配 ｜ `🗓️` 待计划

| 模块 | 状态 | 当前实现 |
|---|:---:|---|
| **启动 / 存储 / 双系统** | 🟡 | Mu-Silicium UEFI + DarwinBoot + 自研 `UfsDisk` + 单 47 GiB 动态 APFS 整盘容器（原生 `SystemAppMigrator` 预装应用），与 Android 共存 |
| **显示与背光** | 🟡 | DPU 零拷贝直扫（60 / 120 Hz，`dpu-scanout=2`）+ 双 KTZ8866 I2C 背光（`0..2047`） |
| **GPU（Adreno 650）** | 🟡 | 全彩 Metal 桌面、SPI 300 真中断、异步 Submit、每进程 SMMU 页表、`CP_SMMU_TABLE_UPDATE` 硬件切表、CacheMaint 收底 |
| **CPU 调频（EPSS）** | ✅ | SM8250-AC 8 核三簇厂家 LUT 真调频，支持运行时热调与温控联动 |
| **触控 / 按键** | 🟡 | HX83121A SPI 触控（~110 Hz + 边缘手势）、PM8150 实体按键 |
| **传感器（SLPI + AP）** | ✅ | SLPI PAS-12 / FastRPC + Qualcomm SEE 开机自启（LSM6DSO 25 Hz、AK0991x 10 Hz、TCS3701 前光感直通 `CoreBrightness`、BU27030 后光感）+ TSENS / ADC5 温感与 4 路霍尔 |
| **电源 / 充电 / RTC** | 🟡 | 双 BQ27Z561 电量计、PM8150B SMB5 充电与 SW JEITA 温控、PM8150 硬件只读 RTC、PSCI 关机/重启 |
| **音频（Audio）** | ✅ | ADSP PAS 1 + 4×CS35L41 四声道功放 + WCD938x 模拟麦全双工录音 + 原生 J120 CoreAudio HAL 插件 |
| **视频（Video IRIS2）** | 🟡 | `AppleD5500` H.264/HEVC 零拷贝硬解 + 动态 4 档 OPP；`VtParavirt`（`,ver=3`）H.264/HEVC 硬件编码 |
| **Wi-Fi / 蓝牙** | ✅ | QCA6390 `ath11k` PCIe/MSI `en0` 5 GHz 联网（`unixnu-wpa_supplicant`）；SE6 UART + Skywalk 蓝牙全栈配对连接 |
| **USB / 调试 / 诊断** | ✅ | Apple 复合身份（CDC 控制台 + 原生 `usbmux` + `lockdownd` 自动配对信任、`pymobiledevice3` 全通）、零 XNU 补丁动态 TrustCache + USB 装 App、`HWMonitor` v3 + `dagu-diagd` / `dagu-osd` 全局悬浮窗 |
| **外围扩展器件** | ⬜ | 磁吸键盘、主动触控笔/无线充笔、线性马达、67W 双电荷泵快充、USB Host (OTG) & DP 输出、GNSS、SLPI SAR |
| **Camera / Flash LED** | 🗓️ | 前后摄像头与闪光灯（Spectra 480），待计划 |

---

## ⚠️ 已知问题与待完善项

| 模块 | 状态 | 已知问题 / 后续方向 |
|---|:---:|---|
| **Backlight** | 🟡 | 无自动亮/熄屏（自动息屏、电源键亮熄屏与深睡 S2R 尚未闭环）。 |
| **Input** | 🟡 | 系统手势存在问题，底部上滑调出后台应用（App Switcher）手感奇怪。 |
| **GPU** | 🟡 | 当前 Metal 转译路径性能损耗较大，实测帧率约 `100–110 FPS`；后续考虑评估 **`airnir`** 方案以降低转译开销。 |
| **DPU** | 🟡 | 横屏纹理不支持 DPU Inline Rotate（硬件内联旋转）；SM8250 是否具备可用的硬件 `mdss_rotator` 模块仍有待进一步确认与评估。 |
| **Display** | 🟡 | 系统对 `2560×1600` 分辨率似乎未完全自适配：输入法 UI 存在一小部分被截断；自构建 IPA 应用显示时存在两个大黑边。 |
| **电池与充电** | 🟡 | 未适配 67W 快充，目前仅支持约 `10W` 左右 USB-PD 充电；充电过程中电量上升时不会实时更新状态栏电量百分比。 |
| **VPU（视频硬解）** | 🟡 | 视频硬解前几帧存在 stride 绿边问题，导致预览行错位花图，尾帧偶尔也存在同样问题；硬件解码能力（尤其是 **4K** 场景）尚未完全适配好。 |
| **UFS 与引导** | 🟡 | 重写整块 APFS 分区（单 47 GiB 整盘镜像方案）的长期完备性仍有待验证；UniXNU 引导侧需要新增一个 **Reset 系统**功能。 |
| **Audio（外放功放）** | 🟡 | 4×CS35L41 当前走 ASP 直通 DAC（旁路 Halo DSP），暂未加载 `.wmfw` 固件与出厂 `spk-prot` / `R0` 校准文件；后续计划对照 Linux 主线 `cs35l41` / `wm_adsp` 补齐 SmartPA 喇叭保护与原厂 EQ 调音。 |
| **未适配外围器件** | ⬜ | 磁吸键盘（`nanosic,803`）、主动触控笔与侧边无线充笔（`HX83121A` 笔模式 / `idt,p9418`）、线性马达（`aw8697`）、双电荷泵 67W 快充（`bq2597x` / `usbpd-pm`）、USB Host (OTG) & DP 输出（`ps5169` / `sde-dp`）、GNSS（`bcm4775`）、SLPI SAR 人体电容感应（`SX932x ×2`）。 |
| **Camera / Flash LED** | 🗓️ | 前后摄像头与闪光灯（Spectra 480）待计划。 |

---

## 🗂️ 仓库架构与目录布局

`package/` 严格遵循 **四层分层架构** 与 **「1 个模块目录 = 1 个 `.a`」**（19 个现役模块通过各自 `build.mk` 接入 `scripts/dagu/dagu.mk`）：

```text
UniXNU-dagu/
├── board.toml                # 板级主配置（ADT / kernel_args / payload）
├── configs/dagu_defconfig    # XNU 内核配置
├── dts/dagu.dts              # 设备树（仅内存节点）
├── package/
│   ├── core/                 # 核心公共底座与编排（3 模块）
│   │   ├── Common/           #   types / debug v2 / hwmonitor v3 + diagd & osd / mmio / fs / init / bootlog
│   │   ├── Board/            #   5 张板级真源表 + DaguBoardInit L0–L6 + DaguBoardCmds
│   │   └── SysHook/          #   声明式联合挂载 / 沙箱白名单 / 动态 TrustCache / hooks/<profile>/*.toml
│   ├── soc/
│   │   └── Qcom/             # SM8250 SoC 单一主权层（clk/pinctrl/geni/spmi/rpmh/scm/ipc/smmu）
│   ├── drivers/              # 15 个外设驱动模块
│   │   └── Adreno650 · Audio · Backlight · Bluetooth · Buttons · Display · KeyStore
│   │       Performance · Power · Sensors · Touch · UfsDisk · Usb · Video · Wifi
│   └── _NO_USE/              # 已退役代码归档区（不参与构建与门禁）
├── patches/                  # 本地补丁集（XNU / Display / AdrenoMetal / Scripts，见 patches/README.md）
├── scripts/
│   ├── check-device.sh       # 一键离线全仓门禁（macho_gate + check-modules + 34 套 host 单测）
│   └── dagu/                 # GNU Make 编排、APFS 整盘构建、compose-hooks、userland 构建脚本
└── _work/                    # 独立文档与工具仓（UniXNU-dagu-docs）：状态看板、架构规范、诊断 App 与脚本
```

---

## 🛠️ 常用构建与门禁命令

```bash
# 1. 提交前离线全仓门禁（macho_gate + dagu-cc + check-modules + 34/34 host 测试套件）
bash scripts/check-device.sh

# 2. 改 defconfig 后刷新 .config，并编译内核与 boot.img（GNU Make dagu.mk 编 19 个 .a）
bash _work/tools/build/defconfig-dagu.sh
bash _work/tools/build/build-all.sh kernel-boot

# 3. 改了 SysHook / 用户态后重编 hooks + 打包 boot.img（自动加载 build/hooks/hooks-build.env）
bash _work/tools/build/build-all.sh hooks-boot

# 4. 生成单 47 GiB APFS 整盘镜像（含 raw + Android sparse v2 + 校验）
sudo python3 scripts/dagu/build-single-apfs-image.py --skip-setup
```

---

## 📚 文档导航

| 想了解 | 入口 |
|---|---|
| **当前进度、最新黄金镜像、子系统总览** | [`_work/index.md`](_work/index.md) |
| 全机模块点亮路线图（M0 → M5） | [`_work/knowledge/dagu-roadmap.md`](_work/knowledge/dagu-roadmap.md) |
| 四层 SoC 架构规范 / SysHook 契约 | [`_work/knowledge/soc-architecture-refactor.md`](_work/knowledge/soc-architecture-refactor.md) · [`_work/knowledge/syshook-architecture.md`](_work/knowledge/syshook-architecture.md) |
| UFS / GPU / Video 架构与计划 | [`UfsDisk/ARCHITECTURE.md`](package/drivers/UfsDisk/ARCHITECTURE.md) · [`Adreno650/ARCHITECTURE.md`](package/drivers/Adreno650/ARCHITECTURE.md) · [`Video/ARCHITECTURE.md`](package/drivers/Video/ARCHITECTURE.md) |
| 补丁目录与脚本手册 | [`patches/README.md`](patches/README.md) · [`_work/knowledge/scripts-catalog.md`](_work/knowledge/scripts-catalog.md) |
| 开发与提交规范（四条铁律） | [`AGENTS.md`](AGENTS.md) · [`work-rules.md`](work-rules.md) |
| 工具用途与用法（构建 / 取证 / 诊断 App） | [`_work/tools/README.md`](_work/tools/README.md) |

---

## 🔗 相关仓库

- **官方框架**：[UniXNU/UniXNU](https://github.com/UniXNU/UniXNU) ｜ 官方文档：<https://unixnu.com>
- **固件仓（Mu-Silicium UEFI）**：[lihaisong1/UniXNU-uefi-dagu](https://github.com/lihaisong1/UniXNU-uefi-dagu)
- **工作记录与文档仓（`_work/`）**：[lihaisong1/UniXNU-dagu-docs](https://github.com/lihaisong1/UniXNU-dagu-docs)

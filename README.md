# UniXNU-dagu

UniXNU（把 XNU 内核移植到非 Apple ARM64 硬件）在 **小米平板 5 Pro 12.4**（dagu，22081281AC，SM8250-AC，8+128）上的设备仓库：目标是在裸机上启动 **iPadOS 17.7.11（21H461）**，并与 Android 双系统共存（`userdata` 缩容，切 48 GiB 作 `unixnu` 系统分区）。

当前进度（2026-12-07）：启动链、内核到 `bsd_init`/launchd、UFS→GPT→APFS 根卷与双系统均已打通；**Adreno 650 GPU/Metal 已出全彩 iPadOS 17.7.11 桌面**（[`package/Adreno650/PLAN.md`](package/Adreno650/PLAN.md)）；**HX83121A 触控（含全面屏边缘手势）、双 KTZ8866 I2C 背光、PM8150 SPMI 实体按键、KeyStore、USB Phase 1 CDC-ACM（实时日志 / GSC1 截图 / fastboot 重启）均已实机点亮**。当前处于 **M0 基础设施与可观测性** 阶段（`DebugUtil v2` + `pe_kprintf` 联动、监控 Step 1、全仓 `types.h` 规范化），全机路线图见 [`_work/knowledge/dagu-roadmap.md`](_work/knowledge/dagu-roadmap.md)。

## 文档入口

| 想知道 | 去哪 |
|---|---|
| **现在做到哪、下一步做什么** | [`_work/index.md`](_work/index.md)（状态唯一来源） |
| 全机模块点亮路线图（M0→M5） | [`_work/knowledge/dagu-roadmap.md`](_work/knowledge/dagu-roadmap.md) |
| 新模块移植流程与编码/日志硬门禁 | [`_work/knowledge/bringup-playbook.md`](_work/knowledge/bringup-playbook.md) |
| GPU 计划与进度 / 架构判据 | [`package/Adreno650/PLAN.md`](package/Adreno650/PLAN.md)、[`package/Adreno650/ARCHITECTURE.md`](package/Adreno650/ARCHITECTURE.md) |
| AI/开发者规则（铁律、落点、提交） | [`AGENTS.md`](AGENTS.md) |
| 工作流程、证据纪律、`_work/` 目录规则 | [`work-rules.md`](work-rules.md) |
| 工具用途与用法（构建/取证/双系统/监控） | [`_work/tools/README.md`](_work/tools/README.md) |

## 目录

- `board.toml`、`configs/`、`dts/`、`patches/`、`scripts/`、`package/` —— 设备仓主体：板级配置、内核补丁、构建脚本，以及板级驱动包 `Adreno650` / `Display` / `Touch` / `Backlight` / `Buttons` / `UsbDagu` / `Monitor` / `KeyStore` / `Power` / `NativeUfs-dagu` / `common`（`types.h`、`DebugUtil`、`bootlog`、`qcom`；板级 UEFI 驱动在 `../uefi-dagu/`）。
- `_work/` —— **唯一知识入口**（独立 git 仓库）：`index.md` 焦点与路由、`decisions.md` 决策、`knowledge/` 现行知识、`modules/` 模块文档、`tools/` 工具。

## 相关仓库与资料

- 官方：[UniXNU/UniXNU](https://github.com/UniXNU/UniXNU) ｜ 文档 <https://unixnu.com>
- 固件仓：[lihaisong1/UniXNU-uefi-dagu](https://github.com/lihaisong1/UniXNU-uefi-dagu)
- 参考实现（只读，仓库外）：SM8250 公共层、小米内核源码、其他机型移植

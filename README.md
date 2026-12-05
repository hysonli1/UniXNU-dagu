# UniXNU-dagu

UniXNU（把 XNU 内核移植到非 Apple ARM64 硬件）在 **小米平板 5 Pro 12.4**（dagu，22081281AC，SM8250-AC，8+128）上的设备仓库：目标是在裸机上启动 **iPadOS 17.7.11（21H461）**，并与 Android 双系统共存（`userdata` 缩容，切 48 GiB 作 `unixnu` 系统分区）。

当前进度：启动链、内核到 `bsd_init`/launchd、UFS→GPT→APFS 根卷、双系统分区与根镜像刷入均已打通；**GPU（Adreno 650）已打通上电→CP 自检→SMMU→ZAP 退出安全模式→Metal 提交→合成，`fl55` 出全彩 iPadOS 17.7.11 桌面**（详见 [`package/Adreno650/PLAN.md`](package/Adreno650/PLAN.md)）；触控/背光未开始。

## 文档入口

| 想知道 | 去哪 |
|---|---|
| **现在做到哪、下一步做什么** | [`_work/index.md`](_work/index.md)（状态唯一来源） |
| GPU 计划与进度 / 架构判据 | [`package/Adreno650/PLAN.md`](package/Adreno650/PLAN.md)、[`package/Adreno650/ARCHITECTURE.md`](package/Adreno650/ARCHITECTURE.md) |
| AI/开发者规则（铁律、落点、提交） | [`AGENTS.md`](AGENTS.md) |
| 工作流程、证据纪律、`_work/` 目录规则 | [`work-rules.md`](work-rules.md) |
| 工具用途与用法（构建/取证/双系统） | [`_work/tools/README.md`](_work/tools/README.md) |

## 目录

- `board.toml`、`configs/`、`dts/`、`patches/`、`scripts/`、`package/` —— 设备仓主体：板级配置、内核补丁、构建脚本、`Power` / `NativeUfs-dagu` / `Gpu`（板级 UEFI 驱动在 `../uefi-dagu/`）。
- `_work/` —— **唯一知识入口**（独立 git 仓库）：`index.md` 焦点与路由、`decisions.md` 决策、`knowledge/` 现行知识、`modules/` 模块文档、`tools/` 工具。

## 相关仓库与资料

- 官方：[UniXNU/UniXNU](https://github.com/UniXNU/UniXNU) ｜ 文档 <https://unixnu.com>
- 固件仓：[lihaisong1/UniXNU-uefi-dagu](https://github.com/lihaisong1/UniXNU-uefi-dagu)
- 参考实现（只读，仓库外）：SM8250 公共层、小米内核源码、其他机型移植

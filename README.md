# UniXNU-dagu

UniXNU（把 XNU 内核移植到非 Apple ARM64 硬件）在 **小米平板 5 Pro 12.4**（dagu，22081281AC，SM8250-AC，8+128）上的设备仓库：目标是在裸机上启动 **iPadOS 17.7.11（21H461）**，并与 Android 双系统共存（`userdata` 缩容，切 48 GiB 作 `unixnu` 系统分区）。

当前进度：启动链、内核到 `bsd_init`/launchd、UFS→GPT→APFS 根卷、双系统分区与根镜像刷入均已打通；显示能出苹果 logo，**卡在进 SpringBoard**；触控/背光未开始；GPU 冻结在 GPU SMMU 安全侧。本机（macOS 15.8.3 x86_64）尚未重建构建链。

## 从哪里开始

| 想知道 | 去哪 |
|---|---|
| **现在做到哪、下一步做什么** | [`_work/index.md`](_work/index.md)（状态唯一来源） |
| 入门：目标、现状、代码在哪、怎么构建 | [`_work/archive/PROJECT-GUIDE-20261130.md`](_work/archive/PROJECT-GUIDE-20261130.md) |
| 完整构建/刷机流程 | [`_work/archive/BUILD-GUIDE-20261121.md`](_work/archive/BUILD-GUIDE-20261121.md) |
| 改代码的落点与铁律 | [`AGENTS.md`](AGENTS.md) |
| 怎么开工/收工/留证据 | [`work-rules.md`](work-rules.md) |
| 历史过程（只查证） | [`_work/archive/`](_work/archive/) |

## 目录

- `board.toml`、`configs/`、`dts/`、`patches/`、`scripts/`、`package/` —— 设备仓主体（板级配置、补丁、脚本、DaguPkg / NativeUfs-dagu / A650）
- `_work/` —— **唯一知识入口**（独立 git 仓库）：`knowledge/` 现行知识、`modules/` 各模块状态、`archive/` 历史原文与证据链

## 相关仓库与资料

- 官方：<https://github.com/UniXNU/UniXNU> ｜ 文档 <https://unixnu.com>
- 固件仓：[lihaisong1/UniXNU-uefi-dagu](https://github.com/lihaisong1/UniXNU-uefi-dagu)
- 参考实现（只读，仓库外 `refs/`）：SM8250 公共层、小米内核源码、其他机型移植

## 纪律

- `UniXNU/` **零修改**；设备专属改动只落本仓（UEFI 板级进 `uefi-dagu/`）。
- 未经明确许可 **不 push**（本地 commit 可以）。
- 专有二进制（IPSW、kernelcache、镜像、trust cache、厂商固件）**不入库**。
- 改完代码按 `work-rules.md` §9 过收工门；新知识/状态只写 `_work/`（`archive/` 只读）。

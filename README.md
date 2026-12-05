# UniXNU-dagu

UniXNU（把 XNU 内核移植到非 Apple ARM64 硬件）在 **小米平板 5 Pro 12.4**（dagu，22081281AC，SM8250-AC，8+128）上的设备仓库：目标是在裸机上启动 **iPadOS 17.7.11（21H461）**，并与 Android 双系统共存（`userdata` 缩容，切 48 GiB 作 `unixnu` 系统分区）。

当前进度：启动链、内核到 `bsd_init`/launchd、UFS→GPT→APFS 根卷、双系统分区与根镜像刷入均已打通；**GPU（Adreno 650）已打通上电→CP 自检→SMMU→ZAP 退出安全模式→Metal 提交→合成，`fl55` 出全彩 iPadOS 17.7.11 桌面**（详见 [`package/Gpu/PLAN.md`](package/Gpu/PLAN.md)）；触控/背光未开始。本机（macOS 15.8.3 x86_64）尚未重建构建链。

## 从哪里开始

| 想知道 | 去哪 |
|---|---|
| **现在做到哪、下一步做什么** | [`_work/index.md`](_work/index.md)（状态唯一来源） |
| 构建链实测与命令 | [`_work/knowledge/build-chain-2026-11-30.md`](_work/knowledge/build-chain-2026-11-30.md) |
| 按改动选择编译/打包组合 | [`_work/tools/README.md`](_work/tools/README.md) |
| 改代码的落点与铁律 | [`AGENTS.md`](AGENTS.md) |
| 怎么开工/收工/留证据 | [`work-rules.md`](work-rules.md) |
| 工具用途与用法 | [`_work/tools/README.md`](_work/tools/README.md) |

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

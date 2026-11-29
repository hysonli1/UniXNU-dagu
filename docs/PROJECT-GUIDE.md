# UniXNU-dagu 项目指南（2026-11-30 重写）

> 这是**当前**入门页：目标、现状、代码在哪、下一步。历史过程一律在 `docs/archive/`，工作状态以 `_work/` 为准。
> 配套：`..`→仓库根 `work-rules.md`（怎么干活）、`AGENTS.md`（改代码铁律）、`_work/index.md`（状态入口）。

## 一、目标与现状

把 UniXNU（XNU 内核移植）跑到小米平板 5 Pro 12.4（dagu，22081281AC，SM8250-AC，8+128）裸机上，启动 iPadOS 17.7.11（21H461），并与 Android 双系统共存。

| 面 | 现状（最后实测 2026-11-20 ~ 11-25，**旧机器环境**） | 详情 |
|---|---|---|
| 启动链 | PBL→XBL→ABL→BootShim→Mu-Silicium UEFI→UniXNU 菜单→DarwinBoot→XNU 已通 | `docs/archive/MILESTONE-2026-11-14-MENU.md` |
| 内核 | 到 `bsd_init: done` → 起 `/sbin/launchd`；AMFI 靠 **owner trust cache** 过（payload 必须带 `--owner-trust-cache`） | `_work/modules/kernel/` |
| 存储 | UFS 控制器→SCSI→GPT→IOMedia→APFS 根卷→`bsd_init` 全通 | `UFS-INVENTORY.md`、`_work/modules/storage/` |
| 双系统 | `userdata` 58.67 GiB + `unixnu`(sda35) 48 GiB 已落地、根镜像已刷并校验 | `_work/modules/dualsys/`、`MEASUREMENTS.md` |
| 槽位 | **boot_a/boot_b 切换无任何实测记录**（目标形态，未验证） | `_work/modules/dualsys/status.md` |
| 显示 | 苹果 logo 上屏、文字控制台已释放；**卡在进 SpringBoard**（`accepted=4` 次 copy） | `DISPLAY-STATUS.md`、`_work/modules/display/` |
| 触控/背光 | 未开始（Himax SPI / KTZ8866） | `_work/modules/display/status.md` |
| GPU | A650 硬件正常，卡在 GPU SMMU 安全侧（TZ/PIL），2026-11-25 冻结 | `gpu-re/00-STATUS.md`、`_work/modules/gpu/` |
| 本机 | 工具链齐，但 `out/`、`inputs/`、`uefi-dagu/Build/` 未重建 ⇒ **构建链未验证** | `_work/modules/env/` |

## 二、代码在哪

| 路径 | 内容 |
|---|---|
| `UniXNU/` | 官方框架（**零修改**）：构建系统、组件目录、OS profile |
| `UniXNU-dagu/`（本仓） | 设备仓：`board.toml`、`configs/dagu_defconfig`、`dts/dagu.dts`、`patches/`、`scripts/`、`package/{DaguPkg,NativeUfs-dagu,A650,...}`、`docs/`、`_work/` |
| `../uefi-dagu/` | Mu-Silicium 固件：`Platforms/Xiaomi/daguPkg/`、BootShim、DTB |
| `../refs/`（仓库外） | 参考实现：SM8250 公共层、小米内核源码、其他机型移植 |

落点与禁止清单见 `_work/knowledge/repo-placement.md`；构建机制（三棵树、同名覆盖、补丁分层）见 `_work/knowledge/project-mechanics.md`。

## 三、本机环境（单机）

- 主机：MacBookPro x86_64 / macOS 15.8.3 / 用户 `lihaisong`；工作根 `/Users/lihaisong/Desktop/work/unixnu/unixnu-dagu`。
- 已装：python3 3.12、git 2.39、clang 17、dtc、llvm-nm、cmake、qemu-system-aarch64、adb、fastboot、hdiutil、MacPorts OpenSSL3。
- 缺/未验证：`$HOME/llvm-env`、`$HOME/env-llvm15`（固件要求 clang/lld 同版本）、`out/`、`inputs/`、`uefi-dagu/Build/`、`~/.zshrc` 里的 `UNIXNU_PROBE_CAVE_BASE`。
- IPSW 在 `/Users/lihaisong/Desktop/data/ipsw/`，线刷固件包在 `/Users/lihaisong/Desktop/data/miui/`（都不入 git）。

## 四、怎么构建

完整流程见 **`BUILD-GUIDE.md`**（含一次性 bootstrap、owner 密钥、分区镜像、刷写）。最小命令序列（都在官方 `UniXNU/` 根跑）：

```bash
cd /Users/lihaisong/Desktop/work/unixnu/unixnu-dagu/UniXNU
OUT=../UniXNU-dagu/out
python3 ./unixnu defconfig dagu_defconfig -D ../UniXNU-dagu --out $OUT
python3 ./unixnu fetch -D ../UniXNU-dagu --out $OUT
python3 ./unixnu build kernel -D ../UniXNU-dagu --out $OUT
python3 ./unixnu build firmware -D ../UniXNU-dagu --out $OUT --uefi ../uefi-dagu --target RELEASE
python3 ./unixnu build payload -D ../UniXNU-dagu --out $OUT --unique-chip-id ac6ddcb54ddd360b --owner-trust-cache ...
python3 ./unixnu bootimg -D ../UniXNU-dagu --out $OUT --uefi ../uefi-dagu --dtb ../uefi-dagu/Resources/DTBs/dagu.dtb --target RELEASE
```

## 五、文档地图

| 想知道 | 去哪 |
|---|---|
| 现在做到哪、下一步 | `_work/index.md` + 各 `_work/modules/<x>/status.md` |
| 改代码放哪、什么不能改 | `../AGENTS.md`、`_work/knowledge/repo-placement.md` |
| 怎么开工/收工/记录 | `../work-rules.md` |
| 完整构建/刷机 | `BUILD-GUIDE.md` |
| 硬件事实 | `HW-INVENTORY.md`、`MEASUREMENTS.md`、`UFS-INVENTORY.md` |
| 显示细节 | `DISPLAY-STATUS.md`、`MENU-LAYOUT.md` |
| ABI/日志机制 | `ABI-DISCOVERY.md`、`BOOTLOG-SUMMARY.md` |
| GPU 证据链 | `gpu-re/00-STATUS.md`（入口） |
| 驱动路线图 | `PLAN-BASE-DRIVERS.md` |
| 历史过程 | `archive/`（只查证，不更新） |

## 六、最容易踩的坑

1. 改 `board.toml` 的 ADT/内核参数后没重建 payload+bootimg → 镜像里还是旧配置。
2. 改 defconfig 后没重跑 `unixnu defconfig` → 旧 `.config` 继续生效。
3. `tree/scripts/` 只叠加不清理 → 移动/删除脚本后必须清 tree（但 `tree/build/` 有不可重建的 owner 密钥，别整树删）。
4. payload 不带 `--owner-trust-cache` → AMFI 杀 launchd（`unsuitable CT policy 0`）。
5. 在 `dts/dagu.dts` 加 `&ufs` 节点 → 启动冻在 DarwinBoot 绿条。
6. 日志缓冲别加到 8 MiB（内核起不来），保持 1 MiB。

## 七、下一步（新的起点）

1. 本机跑通 §四 的 bootstrap + 构建链，产物 sha256 与旧记录比对（`_work/modules/env/status.md` 的第 1~4 步）。
2. 设备只读复核：GPT 几何、`fastboot getvar current-slot`、两槽 boot 哈希 → 补 `dualsys` 的槽位空白。
3. 显示→SpringBoard：按 `_work/modules/display/status.md` 的下一步，先确认 `--skip-setup`/`--no-auto-dim`/`lite=2` 与 `display-scale=2` 是否都在当前 payload 里。
4. 判定「桌面是否需要 GPU」：读 e5 的 `gpu-r390-evidence.json`（`_work/knowledge.md` 已记冲突两侧）。

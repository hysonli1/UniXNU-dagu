# UniXNU on Xiaomi Pad 5 Pro 12.4 — 项目工作指南

给接手的人看的入门文档。目标是让你在半小时内知道：这个项目要干什么、代码在哪、怎么编译、怎么测试、坑在哪。

---

## 一、项目目标与环境

### 目标

**把 UniXNU 移植到小米平板 5 Pro 12.4（代号 `dagu`，型号 22081281AC，SoC SM8250-AC，8 GB），最终在裸机上运行 iPadOS 17.7.11 (21H461)。**

UniXNU 是一个把 Apple 的 XNU 内核（macOS/iOS 的内核）移植到非 Apple ARM 硬件上的项目。它不需要模拟器，直接跑在真机上。

启动链条：

```
PBL → XBL → ABL → BootShim → Mu-Silicium UEFI → UniXNU 菜单 → DarwinBoot → XNU → userland
```

我们这一阶段的目标原本是 **UFS 存储驱动**：让 XNU 能挂载根卷，进而启动 userland——**这一层已经打通**（控制器 → SCSI → GPT → IOMedia → APFS → 根卷 → `bsd_init: done`）。现在往上走一层：**启动用户态 init（`/sbin/launchd`），当前卡在 AMFI 的代码签名/信任策略（CT policy）**，见 §六。

---


### 主机

| 项目 | 值 |
| --- | --- |
| 系统 | macOS 14.5 (23F79)，运行在 VMware 虚拟机里 |
| 架构 | **x86_64**（Intel i7-12700H）—— 注意不是 Apple Silicon |
| 用户名 | `mymac` |
| SSH | `ssh mymac@192.168.8.34`，密码 `123456`（本地 VM，从 Windows 主机连过去） |

### 工作方式

**所有编译都在 Mac 上做，所有设备操作都在 Windows 上做。**

| 角色 | 位置 | 工作区绝对路径 | 干什么 |
| --- | --- | --- | --- |
| **Mac**（192.168.8.34） | **权威代码工作区** + 编译主机 | `/Users/mymac/Desktop/work/unixnu-dagu-3` | 三仓库（`UniXNU/`、`UniXNU-dagu/`、`uefi-dagu/`）都在这里；跑 `unixnu` 构建、改代码、git 提交 |
| **Windows** | 设备主机 + **中转/参考区** | `D:\Users\12189\Desktop\work\deepseek\work-place\work\uinxnu-dagu-3` | 跑 `adb` / `fastboot` 连平板、传镜像、取日志；`mirror/` 放 Mac 仓库的只读快照 |
| **共享目录** | Windows ⇄ Mac | Windows: `...\uinxnu-dagu-3\shared-folder`<br>Mac: `/Volumes/VMware Shared Folders/shared-folder` | 大文件交换（IPSW、镜像、工具） |

连接方式：从 Windows 用 SSH 连 Mac；从 Mac 用 `scp` 把产物推回 Windows。

> **文档权威性**：Mac 侧文档是唯一权威。本文件在两侧各存一份，内容必须一致，**统一用 LF 换行**（不要 CRLF，否则 git 上会出现整文件 diff）。
> 改完先用 `scp` 推回 Mac，再 `git -C UniXNU-dagu status` 确认 diff 只含本次改动。
>
> **仓库只在 Mac 上是 git 仓库**：Windows 侧 `mirror/` 是 2026-11-16 的静态快照，没有 `.git`，只能读，不能当成可提交的工作区——`git status` 在那边会报 `not a git repository`。

---

## 二、工具链与版本

### Mac 上已装好的

| 工具 | 版本 | 用途 |
| --- | --- | --- |
| `git` | 2.39.3 (Apple Git-146) | 版本控制 |
| `python3` | 3.12.7（`/Library/Frameworks/Python.framework/Versions/3.12/bin/python3`） | 跑构建脚本 |
| `clang` | Apple clang 15.0.0 (clang-1500.3.9.4) | 编译内核和驱动 |
| `dtc` | 1.6.1（`/Users/mymac/bin/dtc`） | 编译设备树 |
| `llvm-nm` / `llvm-objdump` | 在 `~/llvm-env/bin/` | 符号分析、反汇编 |
| **`codegraph`** | v1.6.2（`/Users/mymac/.codegraph/versions/v1.6.2/bin/codegraph`） | 代码结构索引，分析模块依赖 |
| **`radare2`** | `/opt/local/bin/r2`（MacPorts 装） | 反汇编 kernelcache，静态提取 vtable 槽位（见 `docs/ABI-DISCOVERY.md`） |

### 交叉编译工具链（编 f2fs-shrink 用）

```
/Users/mymac/Desktop/work/unixnu-dagu-3/inputs/toolchain/aarch64-unknown-linux-musl/bin/aarch64-linux-musl-gcc
```

GCC 15.2.0，产出静态 AArch64 ELF。来源：`messense/homebrew-macos-cross-toolchains`。

### 每次开新 shell 必设（仅 macOS 侧）

macOS 默认的 shell 环境缺三样东西，**不设就跑不了构建**。Windows 侧不需要这些。

```bash
export PATH="$HOME/llvm-env/bin:$HOME/.local/bin:$HOME/bin:$HOME/Library/Python/3.12/bin:$PATH"
export UNIXNU_PROBE_CAVE_BASE=0xFFFFFFF0073F92D8
```

四段 PATH 各自的作用：

| 路径 | 里面有什么 | 不设会怎样 |
| --- | --- | --- |
| `$HOME/llvm-env/bin` | `llvm-nm`、`llvm-objdump` | 绑定脚本找不到符号分析工具 |
| `$HOME/.local/bin` | 用户级 pip 装的可执行文件 | 部分辅助脚本缺失 |
| `$HOME/bin` | `dtc`（1.6.1） | 设备树编译失败 |
| `$HOME/Library/Python/3.12/bin` | pip 装的模块入口 | 部分 Python 工具找不到 |

`UNIXNU_PROBE_CAVE_BASE=0xFFFFFFF0073F92D8` 是内核探针代码的植入地址，**不设内核构建会失败**。

#### 让新 shell 自动生效

每次手输容易漏，写进 `~/.zshrc`（macOS 默认 shell 是 zsh）：

```bash
cat >> ~/.zshrc <<'EOF'
export PATH="$HOME/llvm-env/bin:$HOME/.local/bin:$HOME/bin:$HOME/Library/Python/3.12/bin:$PATH"
export UNIXNU_PROBE_CAVE_BASE=0xFFFFFFF0073F92D8
EOF
source ~/.zshrc
```

验证：

```bash
echo $UNIXNU_PROBE_CAVE_BASE    # 应输出 0xFFFFFFF0073F92D8
which llvm-nm dtc               # 两个都应找到
```

#### 注意：脚本里调用时

`unixnu` 的构建脚本会启动子进程，**继承当前 shell 的环境**。所以：

- 在已设好变量的终端里跑 `python3 ./unixnu build kernel` → 正常
- 从 cron、systemd 或某些 IDE 任务里跑 → 可能没有这些变量，需要显式设置

### Windows 侧

| 工具 | 路径 |
| --- | --- |
| adb / fastboot | `C:\env\platform-tools_r37.0.1-win\platform-tools\` |
| Python 3.10 | `C:\Users\12189\AppData\Local\Programs\Python\Python310\python.exe` |

---

## 三、目录结构与重要资源

**两套布局**：Mac 是真实仓库，Windows 只是中转/参考区。**不要用 Windows 的 `mirror/` 当工作区改代码。**

**Mac（权威代码工作区）**：

```
/Users/mymac/Desktop/work/unixnu-dagu-3/
├── UniXNU/                     官方仓库（构建系统、通用驱动、OS profile、官方文档）
├── UniXNU-dagu/                设备仓库（dagu 专属的一切：board.toml、DTS、补丁、脚本、文档）
│   └── out/dagu/               **构建产物实际在这里**（内核、payload、boot 镜像、logs、tree，约 27 GB）
├── uefi-dagu/                  UEFI 固件仓库（Mu-Silicium + daguPkg）
├── inputs/                     本地输入：IPSW、原厂 FDT、交叉工具链（只读）
└── refs/                       参考实现（只读）
```

**Windows（设备 + 中转区）**：

```
D:\Users\12189\Desktop\work\deepseek\work-place\work\uinxnu-dagu-3\
├── mirror/                     Mac 三仓库的静态快照（无 .git，只读参考）
│   ├── UniXNU/
│   ├── UniXNU-dagu/
│   └── refs/
├── bootlog/、bootlog.bin       从 UFS 日志窗取回的解码后内核日志
├── dagu-measured/images/       历次刷机用的镜像（boot / userdata，几十 GB）
├── tools/twrp/                 TWRP recovery 镜像
├── shared-folder/              与 Mac 共享的交换目录
├── AGENTS.md、PROJECT-GUIDE.md 与 Mac 同步的文档副本（LF 换行）
└── out/、UniXNU/、UniXNU-dagu/、inputs/、uefi-dagu/ 都不在这里——去 Mac 上找
```

### 主仓库 `UniXNU/` 关键目录

| 目录 | 作用 |
| --- | --- |
| `scripts/unixnu/` | **构建系统本体**（Python），`unixnu` 命令的实现 |
| `scripts/build-*.py` | 官方共享构建脚本（**只放通用脚本；dagu 专属脚本一律进设备仓库**） |
| `drivers/` | 官方通用驱动（`RamBlock`、`ArmDTPlatform` 等，fetch 来的，不要直接改）。**`ShengUfs` 已迁走**，现在是设备仓库的 git 子模块 |
| `patches/xnu/` | 平台级内核补丁（sheng-platform-power、zzz-boot-progress） |
| `profiles/os/` | OS profile（`ipados-17.7.11-21H461` 是目标，另有 26.5.2 / 27.0.1 / macos-27.3） |
| `kits/` | 各种 kit（`VerifiedRoot`、`XnuPrelink` 等） |
| `UniXNU/docs/porting/` | **官方移植文档**：`driver-development.md`、`ufs.md`、`dual-system-partition.md`、`bring-up.md` 等 |

### 设备仓库 `UniXNU-dagu/` 关键文件

> 2026-11 做过「规范化迁移」：所有 dagu 专属的脚本 / 补丁 / 驱动 / UEFI 板级代码都从官方仓库搬到这里。**在官方仓库里找不到它们，别去搜。**

| 文件/目录 | 作用 |
| --- | --- |
| **`board.toml`** | **核心配置文件**：组件、archives、内核参数、ADT、存储几何、`os_overrides` |
| `configs/dagu_defconfig` | 内核编译开关（`CONFIG_XNU_*`） |
| `dts/dagu.dts` | 板级设备树（只放内存节点——UFS 节点一加就冻死，见 §七） |
| `drivers/ShengUfs/` | UFS 驱动（**git 子模块**，不要直接改，改完导出成 patch） |
| `patches/shengufs-dagu.patch` | UFS 驱动板级改动（构建时自动应用） |
| `patches/xnu/` + `series` | 本板内核补丁与顺序（`dagu-bootlog-panic-flush.patch` 等） |
| `package/DaguPkg/` | 板级 UEFI 驱动（DaguLogDxe 等） |
| `package/BootLog.cpp` | 持久化日志写入器（UFS 日志窗 + panic flush） |
| `package/native_source_storage_parent.cpp` | 存储父类注册（含 `boot_progress_poll` weak no-op） |
| `scripts/dual_sys/` | **双系统分区工具**（`gpt.py`、`partition.py`、`restore.sh`、`write_gpt.sh`、`f2fs-shrink.c`…） |
| `scripts/build-sheng-ufs-dagu.py` | UFS 驱动构建（prepend iOS `TargetConditionals.h`，190 槽 ABI） |
| `scripts/build-sheng-platform-power-dagu.py` | PMGR shim |
| `scripts/build-owner-systemos-policy.py` | SystemOS 签名策略 |
| `scripts/audit-storage-interface.py` | 存储 ABI 审计 |
| `scripts/build-arm-driver.py` | 共享驱动构建（**同名覆盖**官方版，加 iOS TargetConditionals） |
| `scripts/prepare-dagu-firmware.py`、`patch-xnu-entry-probe.py`、`parse_fdt.py`、`build-all.sh`、`package.sh` | 固件准备、入口探针、FDT 解析、一键编译、打包 |
| `feeds.toml` + `unixnu.lock` | 组件版本覆盖与解析锁定 |
| `docs/` | **全部技术文档**（见下节） |

### 设备仓库 `docs/` 文档索引

| 文档 | 内容 |
| --- | --- |
| **`CONFIGURATION.md`** | ⭐ **当前配置权威快照** —— 先看这个 |
| **`BUILD-GUIDE.md`** | 完整编译指南（环境、六步依赖链、一键 `build-all.sh`、产物与 sha256） |
| **`UFS-DEBUG-SUMMARY.md`** | UFS 存储链六个调试阶段的完整复盘（含 ABI 坑与修法） |
| **`ABI-DISCOVERY.md`** | `IOBlockStorageDevice` 190 槽 ABI 的静态定位方法（radare2 + kernelcache） |
| **`BOOTLOG-SUMMARY.md`** | BootLog 持久化日志系统的架构与取日志流程 |
| `UFS-INVENTORY.md` | UFS 硬件清单与全部实测数据（最大的一篇） |
| `MILESTONE-2026-11-16-UFS-DUALBOOT.md` | UFS 打通 + 双系统落地的阶段总结 |
| `MILESTONE-2026-11-14-MENU.md` | UEFI 菜单阶段总结 |
| `MIGRATION.md` | 官方仓库 → 私有设备仓库的迁移记录（14 个文件） |
| `PORTING-LOG.md` | 移植过程日志（含决策与弯路） |
| `STATUS.md` | 状态（前半是历史，末尾是当时快照） |
| `MEASUREMENTS.md`、`STOCK-FDT-ANALYSIS.md` | 实测数据、原厂设备树分析 |
| `MENU-LAYOUT.md`、`QR-LOG.md`、`SOC-REVIEW.md` | 菜单布局、QR 导出、SoC 复核 |
| `abi-scripts/` | ABI 提取/校验脚本（`verify-abi.py` 等） |
| `bootlog-tools/` | 一键取日志并解码（`pull-bootlog.py`、`read-sheng-log.py`） |

---

### 重要资源

| 资源 | 在哪个主机 | 位置 | 大小 |
| --- | --- | --- | --- |
| **目标 IPSW** | Mac | `inputs/iPad_Pro_HFR_17.7.11_21H461_Restore.ipsw` | 2.4 GB |
| 原厂设备树 | Mac | `inputs/stock.fdt` | 917 KB |
| 交叉工具链 | Mac | `inputs/toolchain/` | 546 MB |
| TWRP recovery | Windows | `tools/twrp/RE0479boot/boot.img` | 128 MB |
| 根镜像 | Windows | `dagu-measured/images/userdata-unixnu.img`（另有 `-sparse` 版） | 9.38 GB |
| 最新 boot 镜像 | Windows | `dagu-measured/images/boot-unixnu2.img` | 132 MB |

**磁盘占用大**：Mac 的 `UniXNU-dagu/out/` 与 Windows 的 `dagu-measured/images/` 加起来 40+ GB，清理时注意别删需要的镜像。

---

## 四、编译流程

### 基本命令

所有构建命令在 Mac 上、`UniXNU/` 目录下执行：

```bash
cd /Users/mymac/Desktop/work/unixnu-dagu-3/UniXNU
python3 ./unixnu <命令> -D ../UniXNU-dagu
```

`-D ../UniXNU-dagu` 指定设备仓库（只需第一次，之后会记住）。

> **六步完整依赖链**（含 `unixnu build package` 出 `UniXNU.efi`）以 [`docs/BUILD-GUIDE.md`](BUILD-GUIDE.md) 为准；`UniXNU-dagu/scripts/build-all.sh` 能一键跑完并做 sha256 校验。本节的命令表只是常用子集。

### 命令一览

| 命令 | 作用 | 什么时候用 |
| --- | --- | --- |
| `unixnu defconfig dagu_defconfig` | 选择配置 | 初始化 |
| `unixnu fetch` | 拉取依赖源码（驱动、kits） | 首次 / 更新依赖 |
| `unixnu status` | 显示当前配置和模块来源 | 排查问题 |
| **`unixnu build kernel`** | 编译内核 | 改内核补丁、改驱动 |
| `unixnu build prelink` | 生成 prelink 后的内核 | 内核变更后 |
| `unixnu build payload` | 打包 payload（含 ADT） | 改 board.toml 后 |
| `unixnu build firmware` | 编译 UEFI 固件 | 改 DaguPkg 后 |
| **`unixnu bootimg`** | 生成最终 boot 镜像 | 最后一步 |
| `unixnu build userdata` | 生成根镜像 | 需要重做根卷时 |

### 构建步骤的依赖关系

```
改驱动/内核补丁  →  build kernel  →  build prelink  →  build payload  →  bootimg
改 board.toml   →                                    build payload  →  bootimg
改 UEFI 驱动    →  build firmware →                                   bootimg
```

**注意**：改了 `board.toml` 的 ADT 部分必须重新 `build payload`，否则镜像里还是旧配置。

### 完整构建示例（我们常用的）

```bash
cd /Users/mymac/Desktop/work/unixnu-dagu-3/UniXNU
export PATH="$HOME/llvm-env/bin:$HOME/.local/bin:$HOME/bin:$HOME/Library/Python/3.12/bin:$PATH"
export UNIXNU_PROBE_CAVE_BASE=0xFFFFFFF0073F92D8

OUT=../UniXNU-dagu/out/dagu/ipados-17.7.11-21H461/dagu

python3 ./unixnu build kernel -D ../UniXNU-dagu
python3 ./unixnu build prelink -D ../UniXNU-dagu
python3 ./unixnu build payload -D ../UniXNU-dagu --uefi ../uefi-dagu \
  --unique-chip-id ac6ddcb54ddd360b --trust-cache $OUT/trust.bundle
python3 ./unixnu bootimg -D ../UniXNU-dagu --uefi ../uefi-dagu \
  --dtb ../uefi-dagu/Resources/DTBs/dagu.dtb --target RELEASE -o $OUT/boot/my.img
```

### 产物位置

以下路径都相对 Mac 上**设备仓库**的 `out/`（绝对路径 `/Users/mymac/Desktop/work/unixnu-dagu-3/UniXNU-dagu/out/...`；`UniXNU/out/` 里只有 feeds 缓存），§五 同理：

| 产物 | 路径 |
| --- | --- |
| 内核 | `out/dagu/ipados-17.7.11-21H461/dagu/kernel/kernel.macho` |
| payload | `.../payload/payload.img` |
| boot 镜像 | `.../boot/*.img`（自己指定的名字） |
| 构建日志 | `.../logs/` |

**每次构建后核对 `kernel.macho` 的 sha256**，确认产物真的更新了。

---

## 五、根镜像（userdata）构建与格式转换

根镜像就是 iPadOS 的系统盘内容，最终写入平板的 `unixnu` 分区。

### 先预览容量

```bash
cd /Users/mymac/Desktop/work/unixnu-dagu-3/UniXNU

python3 ./unixnu build userdata -D ../UniXNU-dagu \
  --ipsw "/Volumes/VMware Shared Folders/shared-folder/iPad_Pro_HFR_17.7.11_21H461_Restore.ipsw" \
  --dry-run
```

输出会显示要提取哪些 dmg、各多大：

```
== userdata: OS would be extracted from 044-76040-038.dmg (4918 MiB)
== userdata: SystemOS would be extracted from 044-76034-038.dmg (3150 MiB)
== userdata: dry run, nothing extracted or written
```

### 正式构建

```bash
python3 ./unixnu build userdata -D ../UniXNU-dagu \
  --ipsw "/Volumes/VMware Shared Folders/shared-folder/iPad_Pro_HFR_17.7.11_21H461_Restore.ipsw"
```

耗时约 5-10 分钟（解压 8 GB 的 dmg 并重组）。产物：

```
../UniXNU-dagu/out/dagu/ipados-17.7.11-21H461/dagu/userdata/userdata-root.img    9,382,658,048 字节 (8.74 GiB)
../UniXNU-dagu/out/dagu/ipados-17.7.11-21H461/dagu/userdata/userdata-root.json   报告：窗口偏移、大小、哈希
```

镜像必须小于 `board.toml` 里 `[userdata]` 声明的分区大小（当前 unixnu = 48 GiB，绰绰有余）。

### 格式转换（关键，别跳过）

**9.38 GB 原始镜像直接用 `fastboot flash` 会失败**：

```
libc++abi: terminating due to uncaught exception of type std::bad_alloc
```

原因：fastboot 试图把整个镜像读进内存。

**转成 Android 稀疏镜像（sparse image）**，fastboot 就能按块流式处理：

```bash
# 工具在 shared-folder 里，macOS x86_64 原生可执行
cd /tmp && rm -rf img2simg && mkdir img2simg && cd img2simg
unzip -o "/Volumes/VMware Shared Folders/shared-folder/img2simg_mac.zip"
chmod +x img2simg_mac

# raw -> sparse，块大小 4096
./img2simg_mac \
  /Users/mymac/Desktop/work/unixnu-dagu-3/UniXNU-dagu/out/dagu/ipados-17.7.11-21H461/dagu/userdata/userdata-root.img \
  /Users/mymac/Desktop/work/unixnu-dagu-3/UniXNU-dagu/out/dagu/ipados-17.7.11-21H461/dagu/userdata/userdata-root-sparse.img \
  4096
```

结果：9,382,658,048 → 8,811,031,268 字节。体积只小 6%（镜像几乎没有零区），但**关键是 fastboot 能处理了**。

### 刷入

两种方式都验证过，写入结果等价：

**方式 A：fastboot 刷稀疏镜像**

```powershell
& $fb flash unixnu "D:\...\dagu-measured\images\userdata-unixnu-sparse.img"
```

**方式 B：TWRP 里 dd（不依赖 fastboot 内存，更可靠）**

```powershell
$adb = 'C:\env\platform-tools_r37.0.1-win\platform-tools\adb.exe'

# 推送到设备（用 /data/local/tmp，不是 /data）
& $adb push "D:\...\images\userdata-unixnu.img" /data/local/tmp/root.img

# 写入 unixnu 分区（48 GiB，放得下）
& $adb shell "dd if=/data/local/tmp/root.img of=/dev/block/by-name/unixnu bs=4M"

# 验证：源和分区的前 64 MB 哈希应一致
& $adb shell "dd if=/data/local/tmp/root.img bs=1M count=64 2>/dev/null | sha256sum"
& $adb shell "dd if=/dev/block/by-name/unixnu bs=1M count=64 2>/dev/null | sha256sum"

& $adb shell "rm -f /data/local/tmp/root.img"
```

⚠️ **目标是 `unixnu` 不是 `userdata`** —— 刷错会覆盖 Android。

---

## 六、设备测试与当前状态

**所有设备操作在 Windows 上做。**

```powershell
$adb = 'C:\env\platform-tools_r37.0.1-win\platform-tools\adb.exe'
$fb  = 'C:\env\platform-tools_r37.0.1-win\platform-tools\fastboot.exe'

# 进 fastboot（长按 电源+音量减）
& $fb devices
& $fb boot <镜像路径>          # 临时启动，不刷入
```

从 Mac 传镜像到 Windows：

```powershell
scp -i C:\Users\12189\.ssh\id_ed25519_dsh mymac@192.168.8.34:<Mac路径> "<Windows路径>"
```

### 日志获取

**XNU 阶段没有 adb**，但日志已经不用翻拍屏幕了 —— 内核日志会写进 UFS 日志窗，panic 时也会落盘（`state=5`）：

```powershell
# 在 Windows 上跑（因为要用 adb/fastboot）
# 脚本在设备仓库 UniXNU-dagu/docs/bootlog-tools/（Mac 权威；Windows 侧从 Mac 复制或经 shared-folder 取）
python pull-bootlog.py
# 自动：fastboot boot TWRP → adb dd 出日志窗 → adb pull → read-sheng-log.py --decode
# 产物：bootlog/untagged-XXXXXX/{header.txt, msgbuf.txt, latest.txt}
```

日志窗在 `unixnu` 分区尾部 32 MiB（`adb shell dd if=/dev/block/by-name/unixnu bs=4096 skip=12574720 count=8192`）；架构、字段与手动步骤见 [`docs/BOOTLOG-SUMMARY.md`](BOOTLOG-SUMMARY.md)。

关键参数 `native-ufs-diagnostics=1` 让驱动失败时 panic 并打印具体原因，而不是静默返回——**调试期间务必保留**。

### 进 TWRP

```powershell
& $fb boot 'D:\...\tools\twrp\RE0479boot\boot.img'
```

TWRP 里可以：读分区、dd 写入、格式化、跑 fsck、访问 `/data`。

---

### 当前状态（2026-11-17）

#### 已达成

| 里程碑 | 证据 |
| --- | --- |
| UFS 控制器工作 | `ver=00000300`、`hce=1`、所有时钟运行 |
| SMMU 打通 | `smr=800000e0`、`s2cr=00000049`、`sctlr=0` |
| SCSI 命令完成 | `ocs=0000`、`scsi=000000` |
| GPT 读取 | 正确读出分区表 |
| **双系统分区** | userdata 58.67 GiB（Android 正常）+ unixnu 48 GiB（UniXNU） |
| 根镜像刷入 | unixnu 分区，哈希校验通过 |
| **`IOBlockStorageDevice` 190 槽 ABI** | radare2 静态定位，`docs/abi-scripts/verify-abi.py` 190/190 PASS |
| **IOMedia + APFS 根卷** | IOMedia 创建、APFS 挂载、根卷认证通过 |
| **VerifiedRoot / Owner Root Trust** | 签名链三件套就位（密钥 + 策略 + probe） |
| **`bsd_init: done`** | 内核已起完用户态之前的最后一步，开始加载 `/sbin/launchd` |

#### 当前阻塞：AMFI 拒绝 launchd 的 dyld 签名

存储链已经全程贯通，内核走到加载用户态 init 这一步：

```
attempting to load /sbin/launchd                     ← 已经到这里
AMFI: '/sbin/launchd': unsuitable CT policy 0        ← CT(代码信任)策略不被接受
AMFI: hook..execve() killing pid 1: dyld signature   ← panic
[boot_log] panic flush: round 0, uptime 0s           ← 日志已落盘（state=5）
```

**根因方向**：不是存储问题、也不是 vtable 问题，而是启动期的代码签名/信任策略——AMFI 判 `/sbin/launchd` 的 CT policy 为 0（不可接受），进而以 dyld 签名不合法为由杀掉 pid 1。

**下一步**：查 AMFI 的 CT policy 判定路径（`CONFIG_*AMFI*` 相关开关、trust cache 是否覆盖 `/sbin/launchd`、dyld 签名来源与 boot-args），并用 BootLog 取回完整 kmsg 定位拒绝点。

#### 已解决的历史阻塞（别再按旧文档排查）

| 旧结论 | 现状 |
| --- | --- |
| 崩在 `NativeUfsBlock::doSynchronize` / vtable 槽 172 | **已解决**。根因是驱动用 **macOS SDK** 编译：`TARGET_OS_OSX=1` 多插 4 个 OSX-only 方法，vtable 变成 **194 槽**，而真机 iOS 17.7.11 是 **190 槽**，`reportMediaState` 从 179 被挤到 181，调用落到错误方法 |
| 必须用 QEMU 产出 `build/darwinboot-storage-native-metadata/gdb-stop.json` 再跑 `scripts/audit-storage-interface.py` | **已废弃**。改用 `radare2 + kernelcache` 纯静态定位（`docs/ABI-DISCOVERY.md`），不需要虚拟机、不需要运行时观测 |
| 修复手段是「补齐 194 槽符号绑定」 | 实际是两条一起动：`UniXNU-dagu/scripts/build-arm-driver.py` 同名覆盖并把 iOS `TargetConditionals.h` prepend 到 include 路径 + 类布局按 190 槽绑定，最后由 `docs/abi-scripts/verify-abi.py` 验证 190/190 PASS |

`UniXNU/docs/porting/driver-development.md` §4 的「class layout + virtual method slots + symbol bindings」三者齐备，依然是排查同类问题的必读依据。

---

## 七、踩过的坑（别再踩）

| 坑 | 表现 | 正确做法 |
| --- | --- | --- |
| **改 fetch/子模块来的驱动** | 直接改 `UniXNU-dagu/drivers/ShengUfs/`，重新 fetch 后全丢 | 改完生成 patch 放 `UniXNU-dagu/patches/`，构建脚本自动应用 |
| **内核 F2FS 缩容** | `F2FS_IOC_RESIZE_FS` 报 EAGAIN 但实际改了，留下 Android 拒绝挂载的文件系统 | 先改分区表，再 `Format Data` 新建文件系统 |
| **改审计脚本让它通过** | 不断放宽检查条件 | 脚本报错说明**前置条件缺失**，不是脚本有 bug |
| **UFS DTS 加 `interrupts`** | 启动在 DarwinBoot 绿条后冻死 | 不加，驱动用轮询 |
| **日志缓冲区加大** | 8 MiB 导致内核起不来 | 保持 1 MiB |
| **`fastboot flash` 大镜像** | 9.38 GB 镜像 → `std::bad_alloc` | 用稀疏镜像（`img2simg`），或 TWRP 里 `dd` |
| **改完 `board.toml` 不重建 payload** | 镜像里还是旧配置 | 必须 `build payload` + `bootimg` |
| **用 macOS SDK 编驱动** | vtable 多插 4 个 OSX-only 方法（194 槽 vs 真机 190 槽），`reportMediaState` 错位，IOMedia 建不出来 | 编译时 prepend iOS `TargetConditionals.h`，用 `verify-abi.py` 验 190/190 |
| **panic 后靠翻拍屏幕看日志** | 屏幕只有最后几行，容易误判 | 用 BootLog 落盘 + `pull-bootlog.py` 取全量 kmsg |
| **在 Windows `mirror/` 里改代码** | 那不是 git 仓库，改动永远回不到 Mac，白干 | 改代码只在 Mac 做；Windows 只做设备操作与中转 |
| 文档存成 CRLF | 一回 Mac 就是整文件 diff，没法 review | 统一 LF |

---

## 八、给接手者的建议

1. **先读 `docs/CONFIGURATION.md`** —— 那是当前配置的唯一权威，其他文档可能有历史遗留。
2. **改任何东西前先 `git status`** —— 两个仓库都要干净。
3. **单变量原则** —— 一次只改一个东西，改了必须能解释为什么。
4. **构建后核对 sha256** —— 别假设产物更新了。
5. **设备操作前确认当前状态** —— 尤其涉及分区表的操作。
6. **大文件别提交** —— `out/`、`inputs/*.ipsw`、镜像都不进 git。
7. **遇到问题先查文档** —— `docs/` 里有大量实测记录，很多坑已经踩过。
8. **本文件是导航，不是最新进展** —— 具体阶段性结论以 `docs/` 里最新那篇为准（`UFS-DEBUG-SUMMARY.md`、`ABI-DISCOVERY.md`、`BOOTLOG-SUMMARY.md`）。
9. **文档两侧同步、统一 LF** —— Mac 侧是权威，改完 `scp` 一份到 Windows 根目录（`AGENTS.md`、`PROJECT-GUIDE.md` 各一份），不要用 CRLF，也不要只在一边改。

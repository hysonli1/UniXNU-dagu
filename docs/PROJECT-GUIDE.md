# UniXNU on Xiaomi Pad 5 Pro 12.4 — 项目工作指南

给接手的人看的入门文档。半小时内让你知道：项目要干什么、代码在哪、怎么编译测试、坑在哪。

---

## 一、项目目标与环境

### 目标

**把 UniXNU 移植到小米平板 5 Pro 12.4（代号 `dagu`，型号 22081281AC，SoC SM8250-AC，8 GB），最终在裸机上运行 iPadOS 17.7.11 (21H461)。**

UniXNU 把 Apple 的 XNU 内核移植到非 Apple ARM 硬件，不经过模拟器，直接跑在真机上。

```
PBL → XBL → ABL → BootShim → Mu-Silicium UEFI → UniXNU 菜单 → DarwinBoot → XNU → userland
```

当前阶段目标是 **UFS 存储驱动**：让 XNU 能挂载根卷，进而启动 userland。

### 双机分工

**编译在 Mac，设备操作在 Windows，大文件走共享目录。**

| 角色 | 地址 | 职责 |
| --- | --- | --- |
| **Mac**（编译主机） | `ssh mymac@192.168.8.34`，**密码 `123456`** | 跑 `unixnu` 构建、改代码、git 提交 |
| **Windows**（设备主机） | 本地 | 跑 `adb`/`fastboot`、传镜像、看日志 |
| **共享目录** | Windows `shared-folder\` ⇄ Mac `/Volumes/VMware Shared Folders/shared-folder/` | 大文件交换 |

Mac 是 **macOS 14.5 (23F79)，x86_64**（VMware 里的 Intel 虚拟机，不是 Apple Silicon）。

### 每次开新 shell 必设

```bash
export PATH="$HOME/llvm-env/bin:$HOME/.local/bin:$HOME/bin:$HOME/Library/Python/3.12/bin:$PATH"
export UNIXNU_PROBE_CAVE_BASE=0xFFFFFFF0073F92D8
```

`UNIXNU_PROBE_CAVE_BASE` 是内核探针的植入地址，不设会导致内核构建失败。

### 工具版本

| 工具 | 版本 | 用途 |
| --- | --- | --- |
| git | 2.39.3 (Apple Git-146) | 版本控制 |
| python3 | 3.12.7 | 构建脚本（`/Library/Frameworks/Python.framework/Versions/3.12/bin/python3`） |
| clang | Apple clang 15.0.0 | 编译内核与驱动 |
| dtc | 1.6.1 | 编译设备树（`/Users/mymac/bin/dtc`） |
| llvm-nm / llvm-objdump | 在 `~/llvm-env/bin/` | 符号分析与反汇编 |
| **codegraph** | **v1.6.2** | 代码结构索引（`/Users/mymac/.codegraph/versions/v1.6.2/bin/codegraph`） |
| aarch64-linux-musl-gcc | 15.2.0 | 交叉编译静态 AArch64 程序（`inputs/toolchain/`） |

Windows 侧：adb/fastboot 在 `C:\env\platform-tools_r37.0.1-win\platform-tools\`，Python 3.10 在 `C:\Users\12189\AppData\Local\Programs\Python\Python310\`。

---

## 二、目录结构与重要资源

```
uinxnu-dagu-3\
├── UniXNU/                主仓库：构建系统、内核补丁、驱动源码（17 GB，含 out/ 产物）
├── UniXNU-dagu/           设备仓库：这块板子的全部配置（2.9 MB）
├── inputs/                IPSW、原厂 FDT、交叉工具链
├── uefi-dagu/             UEFI 固件源码（Mu-Silicium）
├── tools/twrp/            TWRP recovery 镜像
├── dagu-measured/images/  历次测试的 boot 镜像（24 GB）
└── shared-folder/         与 Mac 的交换目录
```

### 主仓库 `UniXNU/` 关键目录

| 目录 | 作用 |
| --- | --- |
| `scripts/unixnu/` | **构建系统本体**，`unixnu` 命令的实现 |
| `scripts/dual_sys/` | **双系统分区工具**（inspect / plan / apply / verify / restore） |
| `scripts/build-*.py` | 各驱动的构建脚本 |
| `drivers/ShengUfs/` | UFS 驱动（**fetch 来的，不要直接改**） |
| `patches/xnu/` | 平台级内核补丁 |
| `kits/` | XnuPrelink、VerifiedRoot 等 |
| `out/dagu/` | **构建产物**（内核、payload、boot 镜像、日志） |

### 设备仓库 `UniXNU-dagu/` 关键文件

| 文件 | 作用 |
| --- | --- |
| **`board.toml`** | **核心配置**：组件、内核参数、ADT、存储几何 |
| `configs/dagu_defconfig` | 内核编译开关（`CONFIG_XNU_*`） |
| `dts/dagu.dts` | 板级设备树 |
| `patches/xnu/series` | 本板内核补丁列表 |
| **`patches/shengufs-dagu.patch`** | **UFS 驱动的板级改动**（构建时自动应用） |
| `package/DaguPkg/` | UEFI 驱动 |
| `docs/` | 全部技术文档 |

### 文档索引

| 文档 | 内容 |
| --- | --- |
| **`CONFIGURATION.md`** | ⭐ **当前配置唯一权威** —— 先看这个 |
| `PROJECT-GUIDE.md` | 本文档 |
| `UFS-INVENTORY.md` | UFS 硬件清单与全部实测数据（62 KB，最详细） |
| `MILESTONE-2026-11-16-UFS-DUALBOOT.md` | 本阶段里程碑总结 |
| `PORTING-LOG.md` | 移植过程日志（含决策记录） |
| `STATUS.md` | 状态（前半历史，末尾当前） |
| `MEASUREMENTS.md` | 实测数据 |
| `STOCK-FDT-ANALYSIS.md` | 平板原厂设备树分析 |

### 重要资源

| 资源 | 位置 | 大小 |
| --- | --- | --- |
| **目标 IPSW** | `inputs/iPad_Pro_HFR_17.7.11_21H461_Restore.ipsw` | 2.4 GB |
| 原厂设备树 | `inputs/stock.fdt` | 917 KB |
| TWRP recovery | `tools/twrp/RE0479boot/boot.img` | 128 MB |
| 交叉工具链 | `inputs/toolchain/` | 546 MB |
| 根镜像 | `dagu-measured/images/userdata-unixnu.img` | 9.38 GB |
| 最新 boot 镜像 | `dagu-measured/images/boot-unixnu2.img` | 132 MB |
| `img2simg` | `shared-folder/img2simg_mac.zip`（解压到 `/tmp/img2simg/`） | 14 KB |

---

## 三、编译流程

### 基本命令

在 Mac 上、`UniXNU/` 目录下执行：

```bash
cd /Users/mymac/Desktop/work/unixnu-dagu-3/UniXNU
python3 ./unixnu <命令> -D ../UniXNU-dagu
```

`-D ../UniXNU-dagu` 指定设备仓库（第一次指定后会被记住）。

### 命令一览

| 命令 | 作用 | 何时用 |
| --- | --- | --- |
| `unixnu defconfig dagu_defconfig` | 选择配置 | 初始化 |
| `unixnu fetch` | 拉取依赖源码 | 首次 / 更新依赖 |
| `unixnu status` | 显示配置和模块来源 | 排查问题 |
| **`unixnu build kernel`** | 编译内核 | 改内核补丁、改驱动 |
| `unixnu build prelink` | 生成 prelink 后的内核 | 内核变更后 |
| `unixnu build payload` | 打包 payload（含 ADT） | 改 `board.toml` 后 |
| `unixnu build firmware` | 编译 UEFI 固件 | 改 `DaguPkg` 后 |
| **`unixnu bootimg`** | 生成最终 boot 镜像 | 最后一步 |
| **`unixnu build userdata`** | 生成根镜像 | 需要重做根卷时 |

### 依赖关系

```
改驱动/内核补丁  →  build kernel  →  build prelink  →  build payload  →  bootimg
改 board.toml   →                                    build payload  →  bootimg
改 UEFI 驱动    →  build firmware →                                   bootimg
```

**改了 `board.toml` 的 ADT 部分必须重新 `build payload`**，否则镜像里还是旧配置。

### 完整构建示例

```bash
cd /Users/mymac/Desktop/work/unixnu-dagu-3/UniXNU
export PATH="$HOME/llvm-env/bin:$HOME/.local/bin:$HOME/bin:$HOME/Library/Python/3.12/bin:$PATH"
export UNIXNU_PROBE_CAVE_BASE=0xFFFFFFF0073F92D8

OUT=out/dagu/ipados-17.7.11-21H461/dagu

python3 ./unixnu build kernel -D ../UniXNU-dagu
python3 ./unixnu build prelink -D ../UniXNU-dagu
python3 ./unixnu build payload -D ../UniXNU-dagu --uefi ../uefi-dagu \
  --unique-chip-id ac6ddcb54ddd360b --trust-cache $OUT/trust.bundle
python3 ./unixnu bootimg -D ../UniXNU-dagu --uefi ../uefi-dagu \
  --dtb ../uefi-dagu/Resources/DTBs/dagu.dtb --target RELEASE -o $OUT/boot/my.img
```

### 产物位置

| 产物 | 路径 |
| --- | --- |
| 内核 | `out/dagu/ipados-17.7.11-21H461/dagu/kernel/kernel.macho` |
| payload | `.../payload/payload.img` |
| boot 镜像 | `.../boot/*.img`（自己命名） |
| 构建日志 | `.../logs/` |

**每次构建后核对 `kernel.macho` 的 sha256**，确认产物真的更新了。

---

## 四、根镜像（userdata）构建与格式转换

根镜像就是 iPadOS 的系统盘内容，最终写入平板的 `unixnu` 分区。

### 1. 先预览容量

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

### 2. 正式构建

```bash
python3 ./unixnu build userdata -D ../UniXNU-dagu \
  --ipsw "/Volumes/VMware Shared Folders/shared-folder/iPad_Pro_HFR_17.7.11_21H461_Restore.ipsw"
```

耗时约 5-10 分钟（要解压 8 GB 的 dmg 并重组）。产物：

```
out/dagu/ipados-17.7.11-21H461/dagu/userdata/userdata-root.img    (9,382,658,048 字节 = 8.74 GiB)
out/dagu/ipados-17.7.11-21H461/dagu/userdata/userdata-root.json   (报告：各窗口偏移、大小、哈希)
```

容量检查：镜像必须小于 `board.toml` 里 `[userdata]` 声明的分区大小（当前 unixnu = 48 GiB，绰绰有余）。

### 3. 格式转换（重要）

**原始镜像 9.38 GB，直接用 `fastboot flash` 会失败**：

```
libc++abi: terminating due to uncaught exception of type std::bad_alloc
```

原因：fastboot 会尝试把整个镜像读进内存。

**解决：转成 Android 稀疏镜像（sparse image）**，fastboot 按块流式处理，内存占用有界。

```bash
# 工具：从 shared-folder 解压（macOS x86_64 原生可执行）
cd /tmp && rm -rf img2simg && mkdir img2simg && cd img2simg
unzip -o "/Volumes/VMware Shared Folders/shared-folder/img2simg_mac.zip"
chmod +x img2simg_mac

# 转换：raw → sparse，块大小 4096
./img2simg_mac \
  /Users/mymac/Desktop/work/unixnu-dagu-3/UniXNU/out/dagu/ipados-17.7.11-21H461/dagu/userdata/userdata-root.img \
  /Users/mymac/Desktop/work/unixnu-dagu-3/UniXNU/out/dagu/ipados-17.7.11-21H461/dagu/userdata/userdata-root-sparse.img \
  4096
```

结果：9,382,658,048 → 8,811,031,268 字节（只小 6%，因为镜像本身几乎没有零区，但**关键是 fastboot 能处理了**）。

### 4. 刷入

两种方式都验证过，结果等价：

**方式 A：fastboot 刷稀疏镜像**

```powershell
& $fb flash unixnu "D:\...\dagu-measured\images\userdata-unixnu-sparse.img"
```

**方式 B：TWRP 里 dd（不依赖 fastboot 内存，更可靠）**

```powershell
$adb = 'C:\env\platform-tools_r37.0.1-win\platform-tools\adb.exe'

# 推送到设备（9.38 GB，约 1 分钟，注意用 /data/local/tmp 不是 /data）
& $adb push "D:\...\images\userdata-unixnu.img" /data/local/tmp/root.img

# 写入 unixnu 分区（48 GiB，完全放得下）
& $adb shell "dd if=/data/local/tmp/root.img of=/dev/block/by-name/unixnu bs=4M"

# 验证：源和分区的前缀哈希应一致
& $adb shell "dd if=/data/local/tmp/root.img bs=1M count=64 2>/dev/null | sha256sum"
& $adb shell "dd if=/dev/block/by-name/unixnu bs=1M count=64 2>/dev/null | sha256sum"

# 清理
& $adb shell "rm -f /data/local/tmp/root.img"
```

⚠️ **目标是 `unixnu` 不是 `userdata`** —— 刷错会覆盖 Android。

---

## 五、设备测试与当前状态

### 测试流程

**所有设备操作在 Windows 上做。**

```powershell
$adb = 'C:\env\platform-tools_r37.0.1-win\platform-tools\adb.exe'
$fb  = 'C:\env\platform-tools_r37.0.1-win\platform-tools\fastboot.exe'

# 长按 电源+音量减 进 fastboot
& $fb devices
& $fb boot <镜像路径>          # 临时启动，不刷入
```

从 Mac 传文件到 Windows：

```powershell
scp -i C:\Users\12189\.ssh\id_ed25519_dsh mymac@192.168.8.34:<Mac路径> "<Windows路径>"
```

### 日志获取

**XNU 阶段没有 adb**，只能看屏幕。内核 panic 会打印阶段名和寄存器表，**拍照记录最后几行**。

关键参数 `native-ufs-diagnostics=1` 让驱动失败时 panic 并打印具体原因，而不是静默返回——**调试期间务必保留**。

### 进 TWRP

```powershell
& $fb boot 'D:\...\tools\twrp\RE0479boot\boot.img'
```

TWRP 里可以读分区、`dd` 写入、格式化、跑 fsck、访问 `/data`。

### 当前状态（2026-11-16）

| 已达成 | 证据 |
| --- | --- |
| UFS 控制器工作 | `ver=00000300`、`hce=1`、所有时钟运行 |
| SMMU 打通 | `smr=800000e0`、`s2cr=00000049`、`sctlr=0` |
| SCSI 命令完成 | `ocs=0000`、`scsi=000000` |
| GPT 读取 | 正确读出分区表 |
| **双系统分区** | userdata 58.67 GiB（Android 正常）+ unixnu 48 GiB（UniXNU） |
| 根镜像刷入 | unixnu 分区，哈希校验通过 |

**当前阻塞**：内核启动到「发布块设备」后崩溃，`Kernel instruction fetch abort`，`pc == lr`。

**根因**：驱动通过 vtable 槽 172 调用虚函数，但 vtable 绑定不完整。`docs/porting/driver-development.md` §4 要求「class layout + virtual method slots + symbol bindings」三者齐备，目前只做了第三项（15 个符号）。

**修复方向**：用 `scripts/audit-storage-interface.py` 生成完整的 194 槽绑定表。但它需要 `build/darwinboot-storage-native-metadata/gdb-stop.json`（QEMU 运行时观测），而当前 Mac **没有 `qemu-system-aarch64`、没有 brew、没有外网**。

**下一步**：解决 QEMU → 生成观测 → 生成绑定表。

---

## 六、踩过的坑与建议

### 踩过的坑

| 坑 | 表现 | 正确做法 |
| --- | --- | --- |
| **改 fetch 来的驱动** | 直接改 `drivers/ShengUfs/`，refetch 后全丢 | 改完生成 patch 放 `patches/`，构建脚本自动应用 |
| **内核 F2FS 缩容** | `F2FS_IOC_RESIZE_FS` 报 EAGAIN 但实际改了，留下 Android 拒绝挂载的文件系统 | 先改分区表，再 `Format Data` 新建文件系统 |
| **改审计脚本让它通过** | 不断放宽检查条件 | 报错说明**前置条件缺失**，不是脚本 bug |
| **UFS DTS 加 `interrupts`** | 启动在 DarwinBoot 绿条后冻死 | 不加，驱动用轮询 |
| **日志缓冲区加大** | 8 MiB 导致内核起不来 | 保持 1 MiB |
| **`fastboot flash` 大镜像** | `std::bad_alloc` | 用稀疏镜像，或 TWRP 里 `dd` |
| **改完 `board.toml` 不重建 payload** | 镜像里还是旧配置 | 必须 `build payload` + `bootimg` |
| **`fastboot` 崩溃后误判** | 以为镜像有问题 | dd 和 fastboot 写入的数据等价，用前缀哈希验证 |

### 工作习惯建议

1. **先读 `docs/CONFIGURATION.md`** —— 当前配置的唯一权威，其他文档可能含历史遗留。
2. **改任何东西前先 `git status`** —— 两个仓库都要干净。
3. **单变量原则** —— 一次只改一个东西，改了必须能解释为什么。
4. **构建后核对 sha256** —— 别假设产物更新了。
5. **设备操作前确认当前状态** —— 尤其涉及分区表的操作。
6. **大文件别提交** —— `out/`、`*.ipsw`、镜像都不进 git。
7. **遇到问题先查 `docs/`** —— 大量实测记录，很多坑已经踩过。

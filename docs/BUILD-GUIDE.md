# dagu 编译指南

**设备**: Xiaomi Pad 5 Pro 12.4 (dagu, 22081281AC, SM8250-AC, 8 GB)
**系统**: iPadOS 17.7.11 (21H461)
**更新**: 2026-11-17

> **零修改原则**: `UniXNU/`（官方仓库）不修改任何文件。所有配置和脚本在 `UniXNU-dagu/`（私有仓库）。

---

## 一、环境准备

### 1.1 主机工具（macOS）

| 工具 | 安装 | 用途 |
|---|---|---|
| Xcode | App Store | 编译工具链（含 iphoneos SDK） |
| Python ≥3.11 | 系统自带 | 构建脚本 |
| git | 系统自带 | 源码管理 |
| cmake, ninja | `brew install cmake ninja` | 构建系统 |
| llvm | `brew install llvm` | 编译器 |
| dtc | `brew install dtc` | 设备树编译 |
| mtools | `brew install mtools` | FAT 镜像创建 |
| fastboot | Android platform-tools | 刷机 |

### 1.2 环境变量

```bash
# 加入 ~/.zshenv（每个新 shell 自动生效）
export PATH="$HOME/llvm-env/bin:$HOME/.local/bin:$HOME/bin:$HOME/Library/Python/3.12/bin:$PATH"
export UNIXNU_PROBE_CAVE_BASE=0xFFFFFFF0073F92D8   # 必需！不设内核构建失败
```

### 1.3 首次初始化

```bash
# 1. clone 官方仓库
cd /Users/mymac/Desktop/work/unixnu-dagu-3
git clone git@github.com:UniXNU/UniXNU.git
git clone git@github.com:lihaisong1/UniXNU-dagu.git
git clone git@github.com:lihaisong1/UniXNU-uefi-dagu.git uefi-dagu

# 2. 复制构建配置（可选，build-all.sh 会自动设置环境变量）
cp UniXNU-dagu/unixnu.local.toml UniXNU/unixnu.local.toml

# 3. 拉取依赖源码
cd UniXNU
python3 ./unixnu fetch -D ../UniXNU-dagu

# 4. 解析 IPSW 输入
python3 ./unixnu ipsw fetch -D ../UniXNU-dagu
```

---

## 二、编译配置

### 2.1 配置文件

| 文件 | 位置 | 说明 |
|---|---|---|
| `unixnu.local.toml` | `UniXNU-dagu/`（模板） | 构建输出路径等 |
| `board.toml` | `UniXNU-dagu/` | 板级配置（组件、补丁、ADT） |
| `dagu_defconfig` | `UniXNU-dagu/configs/` | 内核编译开关 |
| `feeds.toml` | `UniXNU-dagu/` | 组件版本覆盖 |

### 2.2 关键配置项

```toml
# unixnu.local.toml
[build]
out = "../UniXNU-dagu/out"        # 产物输出到私有仓库
```

```toml
# board.toml 关键值
[board]
os_profile = "ipados-17.7.11-21H461"

[payload]
size_mib = 160
title = "UniXNU - iPadOS 17.7.11"

[payload.adt]
chip_id = "0x164"
unique_chip_id = "required"        # 必须传 --unique-chip-id
```

### 2.3 零修改原则

**禁止修改 `UniXNU/` 任何文件**。所有配置通过：
- 环境变量（`UNIXNU_OUT`、`UNIXNU_PROBE_CAVE_BASE`）
- `--config` 参数
- `UniXNU-dagu/` 的配置文件

---

## 三、编译流程（按依赖顺序）

### ① 内核镜像 kernel.macho

```bash
cd UniXNU
python3 ./unixnu build kernel -D ../UniXNU-dagu
```

| 项 | 说明 |
|---|---|
| 前置条件 | `defconfig` + `fetch` + `ipsw fetch` |
| 产物 | `<OUT>/kernel/kernel.macho`（127 MB） |
| 验证 | `shasum -a 256 <OUT>/kernel/kernel.macho` |
| 日志 | `<OUT>/logs/kernel.log`、`archive-NN-*.log` |

**注意**: 改过 `dagu_defconfig` 后必须重跑 `defconfig` 再构建。

### ② UEFI 包 UniXNU.efi

```bash
python3 ./unixnu build package -D ../UniXNU-dagu
```

| 项 | 说明 |
|---|---|
| 前置条件 | `fetch` 提供 Mu_Basecore |
| 产物 | `<OUT>/package/Build/Out/AARCH64-RELEASE/` |
| 内容 | `UniXNU.efi`、`UniXNUDxe.efi`、`UniXNURamDiskDxe.efi` |

### ③ UEFI 固件 SILICIUM_UEFI.fd

```bash
python3 ./unixnu build firmware -D ../UniXNU-dagu --uefi ../uefi-dagu --target RELEASE
```

| 项 | 说明 |
|---|---|
| 前置条件 | uefi-dagu 子模块、preflight `prepare-dagu-firmware.py` |
| 产物 | `uefi-dagu/Build/daguPkg/RELEASE_CLANGPDB/FV/SILICIUM_UEFI.fd`（3 MB） |
| 注意 | EDK II 原地构建，不在 `<OUT>/`（机制如此） |

### ④ Payload payload.img

```bash
python3 ./unixnu build payload -D ../UniXNU-dagu --out ../UniXNU-dagu/out \
    --unique-chip-id ac6ddcb54ddd360b \
    --owner-trust-cache ../UniXNU/build/ipsw-21H461-trust.bundle
```

| 项 | 说明 |
|---|---|
| 前置条件 | 内核已构建、`--unique-chip-id` **必须**、`--out` 与既有产物目录一致（缺省会落到 `UniXNU/out`） |
| owner trust cache | **必须**：dagu 的系统二进制是 adhoc 签名，不带外挂信任缓存时 AMFI 直接判 `unsuitable CT policy 0` 并杀掉 launchd/dyld（pid 1 退出）。bundle 的 sha256 会写进 `payload.json`（当前 `aaf8776b…`） |
| 防漏 | `scripts/build-boot.sh` 与 `build-all.sh` 的末尾都会跑 `scripts/verify-boot-artifacts.py`：`payload.json` 的 `trust_cache_sha256` 为 `null`、FAT 里没有 `kernel.macho.trustcache`、或 `[ui] scale` 不是 4，**构建直接失败**并告诉你该跑哪条命令。不要直接 `unixnu build payload` |
| 产物 | `<OUT>/payload/payload.img`（160 MB） |
| 注意 | 含随机种子，两次构建不 bit-identical；**payload 不写 `[ui]`**，菜单缩放见 ⑥ |

### ⑤ Userdata userdata-root.img + 稀疏镜像

```bash
bash scripts/build-userdata.sh --dry-run   # 先校验（尺寸/引脚，不写盘）
bash scripts/build-userdata.sh             # 构建 userdata 并生成 sparse
```

| 项 | 说明 |
|---|---|
| 前置条件 | 目标 IPSW（默认 `../inputs/iPad_Pro_HFR_17.7.11_21H461_Restore.ipsw`，可用 `IPSW=` 覆盖） |
| 产物 | `<OUT>/userdata/userdata-root.img`（9.4 GB）+ `userdata-root.sparse.img`（fastboot 可直接流式刷入） |
| 格式 | SHNGROOT manifest + 原始磁盘（见第四节）；sparse 由 `scripts/make-sparse.py` 生成（纯 Python，Android sparse v2，RAW/FILL/DONTCARE 分块，往返校验一致） |
| 校验 | 脚本打印两张镜像的 sha256；构建日志里的 `OS ... sha256` 必须等于 OS 策略的 `image_sha256`，`SystemOS ... sha256` 必须等于 `b4908cde…` |
| ⚠️ 这两个 DMG 绝不能可写挂载 | `044-76040-038.dmg` / `044-76034-038.dmg` **只能** `hdiutil attach -readonly`；Finder 双击或默认可写挂载会改写镜像内容，使 VerifiedRoot 签名表与镜像失配，整段启动会以 `UFS ROOT FAILURE: root window read failed`（`verify=VR_BLOCK`）panic。2026-11-18 就是这样踩了一次，必须从 IPSW 重新提取才能恢复 |

### ⑥ Boot 镜像 boot.img

```bash
python3 ./unixnu bootimg -D ../UniXNU-dagu --out ../UniXNU-dagu/out --uefi ../uefi-dagu \
    --dtb ../uefi-dagu/Resources/DTBs/dagu.dtb --target RELEASE
```

| 项 | 说明 |
|---|---|
| 前置条件 | 固件 FD + payload，**且 payload 已注入 `[ui]`** |
| `[ui]` 注入 | 自动 `scale = 5` 时竖屏 `MaxRows = 3`，第 4 项 Tools 根本不画。payload 生成后必须跑：`scripts/inject-menu-ui.py --payload <OUT>/dagu/ipados-17.7.11-21H461/dagu/payload/payload.img --scale 4`（幂等，自带 FAT 回读校验；原理见 `docs/MENU-LAYOUT.md`） |
| 产物 | `<OUT>/boot/boot.img`（162 MB） |
| 验证 | 自动拆包逐段比对输入自校验 |

**一条命令（推荐）**：`scripts/build-boot.sh` = payload（带 trust bundle）→ `[ui]` 注入 →
bootimg → 打印 kernel/payload/boot 三方 sha256；`--skip-payload` 可只重打 boot。
两个实测坑：① `PATH` 里的 `llvm-objcopy` 必须来自 LLVM 23（MachO `--globalize-symbol`，
LLVM 15 会报 `option is not supported for MachO`），内核编译器仍用 `CLANG_BIN=~/env-llvm15/bin`；
② `mtools` 在 `LC_CTYPE=UTF-8` 的 SSH 环境里会按大小写敏感查找、报 `File ... not found`，
`inject-menu-ui.py` 已强制 `LC_ALL=C`。

---

## 四、Userdata 格式转换

### 4.1 SHNGROOT 格式

```
userdata-root.img 布局:
0x000000  SHNGROOT manifest（4096 字节）
          magic "SHNGROOT", version, count, image_bytes
          每个卷 128 字节条目（UUID、偏移、大小、SHA-256）
0x001000  零填充到 1 MiB 对齐
0x100000  OS 卷（原始磁盘，字节精确）
...       SystemOS 卷
```

### 4.2 转换流程

```
IPSW DMG 文件（OS + SystemOS）
    ↓ hdiutil attach -nomount -readonly
    ↓ 逐块读取（4096 字节）
    ↓ 前置 SHNGROOT manifest
    ↓ fastboot flash userdata
设备 userdata 分区
```

### 4.3 双系统 GPT 切分

```
原厂 userdata（Android F2FS）
    ↓ partition.py plan（TWRP ADB）
    ↓ write_gpt.sh（TWRP 写入新 GPT）
    ↓ TWRP format userdata
双系统（Android + unixnu 48 GiB）
```

| 工具 | 用途 |
|---|---|
| `scripts/dual_sys/partition.py plan` | 计算切分方案 |
| `scripts/dual_sys/write_gpt.sh` | TWRP 写入新 GPT |
| `scripts/dual_sys/restore_gpt.py` | 恢复原厂 GPT |

---

## 五、一键编译

### 5.1 使用 build-all.sh

```bash
# 全量编译（kernel + package + firmware + payload + bootimg）
./scripts/build-all.sh

# 只编译内核
./scripts/build-all.sh kernel

# 编译 userdata（体积大）
./scripts/build-all.sh userdata

# 全量 + userdata
./scripts/build-all.sh full

# 只校验哈希
./scripts/build-all.sh verify
```

### 5.2 产物清单

| 产物 | 位置 | 大小 |
|---|---|---|
| `kernel.macho` | `<OUT>/kernel/` | 127 MB |
| `payload.img` | `<OUT>/payload/` | 160 MB |
| `boot.img` | `<OUT>/boot/` | 162 MB |
| `SILICIUM_UEFI.fd` | `uefi-dagu/Build/` | 3 MB |
| `userdata-root.img` | `<OUT>/userdata/` | 9.4 GB |

### 5.3 SHA-256 校验

```bash
shasum -a 256 <OUT>/kernel/kernel.macho <OUT>/payload/payload.img <OUT>/boot/boot.img
```

---

## 六、常见问题

| 问题 | 原因/解决 |
|---|---|
| 内核构建失败、找不到 probe cave | `UNIXNU_PROBE_CAVE_BASE` 未设置 |
| 改了 defconfig 不生效 | 重跑 `unixnu defconfig dagu_defconfig -D ../UniXNU-dagu` |
| 补丁 "patch appears twice" | 用 `os_overrides` 去重（已在 board.toml） |
| 构建树缓存陈旧 | `rm -rf <OUT>/tree/scripts/` 重建 |
| payload 缺少平台种子 | 必须 `--unique-chip-id ac6ddcb54ddd360b` |
| bootimg 找不到 FD | 先构建固件且 `--target` 一致 |
| 产物疑似陈旧 | 核对 sha256 与 `boot.json`/`payload.json` |

---

## 七、GitHub Release 发布

### 7.1 发布流程

```bash
# 1. 构建并校验
./scripts/build-all.sh
./scripts/build-all.sh verify

# 2. 打 tag
cd UniXNU-dagu
git tag fw-$(date +%Y%m%d)
git push origin fw-$(date +%Y%m%d)

# 3. 创建 Release（私有仓库，仅协作者可见）
gh release create fw-$(date +%Y%m%d) \
  --repo lihaisong1/UniXNU-dagu \
  --title "dagu firmware $(date +%Y-%m-%d)" \
  ../UniXNU-dagu/out/dagu/ipados-17.7.11-21H461/dagu/boot/boot.img
```

### 7.2 产物清单

| 文件 | 说明 |
|---|---|
| `boot.img` | 刷机镜像 |
| `build-manifest.txt` | SHA-256 清单 + 版本信息 |

---

## 八、编译命令速查

```bash
# 环境（每个新 shell）
export PATH="$HOME/llvm-env/bin:$HOME/.local/bin:$HOME/bin:$HOME/Library/Python/3.12/bin:$PATH"
export UNIXNU_PROBE_CAVE_BASE=0xFFFFFFF0073F92D8

# 全量编译
cd /Users/mymac/Desktop/work/unixnu-dagu-3/UniXNU-dagu
./scripts/build-all.sh

# 刷机
fastboot boot <OUT>/boot/boot.img
```

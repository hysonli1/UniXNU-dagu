# dagu 完整构建指南（UniXNU × iPadOS 17.7.11 21H461）

> 本文是 **实测跑通**后整理的权威流程，涵盖环境依赖、一次性 bootstrap、构建链、分区镜像与刷写、脚本参考与排错。
> 适用主机：**本机单机**（MacBookPro x86_64 / macOS 15.8.3，`/Users/lihaisong/Desktop/work/unixnu/unixnu-dagu`）：改代码、构建、adb/fastboot 都在这台机器上做。旧「Mac VM(mymac)+Windows 双机」流程已作废（见 `../../_work/decisions.md` D-002）。
>
> **本机现状（2026-11-30）**：工具链基本齐（python3 3.12 / clang 17 / dtc / llvm-nm / cmake / qemu-system-aarch64 / adb / fastboot / hdiutil），但 `out/`、`inputs/`、`uefi-dagu/Build/` 尚未重建，`$HOME/env-llvm15`、`$HOME/llvm-env` 也不存在 ⇒ **下面的流程尚未在本机跑通**；§2 的一次性 bootstrap 是第一步（状态见 `../../_work/modules/env/status.md`）。

---

## 0. 铁律（先读）

1. **`UniXNU/` 零修改**（官方仓库）；设备专属改动只进 `UniXNU-dagu/`（UEFI 板级进 `uefi-dagu/`）。
2. **未经允许禁止 `git push`**（commit 可以）。
3. **不要 `rm -rf out/dagu`**。`out/<os>/<cfg>/tree/build/` 里有 **owner 密钥**、`verified-root.dylib`、两份 policy 的 `verification.json`，它们**从不入库、无法从源重建**（密钥"只生成一次"）。需要刷新时只删具体陈旧文件。
4. 所有 `unixnu` 命令都必须显式带 `--out ../UniXNU-dagu/out`（仓库无 `unixnu.local.toml`，否则产物落到 `UniXNU/out`）。
5. 构建出的 **boot.img 与 userdata 必须成对使用**（owner 密钥变了要一起换）。

---

## 1. 环境依赖

### 1.1 主机

- macOS 15.8.3 x86_64（本机），Xcode Command Line Tools（`xcrun clang` 可用）。旧文档写的 `/Users/mymac/tools/Xcode.app`（VM 内 14.5）属历史环境。
- **LLVM/LLD 15**：旧环境在 `$HOME/env-llvm15/bin`（**本机不存在，需重建**）。固件编译要求 clang/lld **同版本**，否则报 `CLANGPDB requires matching LLVM and LLD releases`。本机 `/usr/bin/clang` 是 17.0.0，与固件链路是否兼容**待验证**。
- **OpenSSL 3**：本机在 **MacPorts** 路径 `/opt/local/libexec/openssl3`（**不是** `/usr/local/opt/openssl@3`），用于编译 `verified-root.dylib`。
- Python 3.12。

### 1.2 每个新 shell 必须 export

```bash
cd /Users/lihaisong/Desktop/work/unixnu/unixnu-dagu/UniXNU
export PATH="$HOME/llvm-env/bin:$HOME/.local/bin:$HOME/bin:$PATH"
export CLANG_BIN=$HOME/env-llvm15/bin
export UNIXNU_PROBE_CAVE_BASE=0xFFFFFFF0073F92D8
export XNU_VERIFIED_ROOT_ARCHIVE=$PWD/../UniXNU-dagu/out/dagu/ipados-17.7.11-21H461/dagu/tree/build/verified-root-os-xnu-bundle/libVerifiedRootProbe.a
```

### 1.3 输入物料

| 物料 | 位置 | 说明 |
|---|---|---|
| OS DMG（OS 卷）| `UniXNU/.cache/firmware/target-volumes/044-76040-038.dmg` | sha256 必须匹配 `build-owner-os-policy.py:28` 里的常量 |
| SystemOS DMG | `UniXNU-dagu/.cache/firmware/target-volumes/044-76034-038.dmg`（符号链接到 `out/ipsw/21H461/`）| 由 `unixnu ipsw fetch` 准备 |
| Data 种子 | `UniXNU/.cache/firmware/data-21H461.dbr` | 传给 `build payload --data-ramdisk` |
| IPSW | **本机在** `/Users/lihaisong/Desktop/data/ipsw/iPad_Pro_HFR_17.7.11_21H461_Restore.ipsw`（旧环境的 `inputs/` 不存在）| 需从其中解出 `044-76040-038.dmg` |

---

## 2. 一次性 bootstrap（**最容易漏，漏了必然卡死**）

> 这一步在官方文档里**没有**章节，是 archive-18 失败的根因。

```bash
R=/Users/lihaisong/Desktop/work/unixnu/unixnu-dagu
TV=$R/UniXNU-dagu/.cache/firmware/target-volumes
mkdir -p $TV

# ① 若 OS DMG 尚未放进设备仓库 cache
cp -n $R/UniXNU/.cache/firmware/target-volumes/044-76040-038.dmg $TV/

# ② 只读挂载到两个固定挂载点（脚本用 diskutil 校验，必须 -readonly + 固定 mountpoint）
hdiutil attach -readonly -noverify $TV/044-76040-038.dmg -mountpoint $TV/os-mount
hdiutil attach -readonly -noverify $TV/044-76034-038.dmg -mountpoint $TV/systemos-mount

# ③ 建 tree
python3 ./unixnu tree -D ../UniXNU-dagu --out ../UniXNU-dagu/out
T=../UniXNU-dagu/out/dagu/ipados-17.7.11-21H461/dagu/tree

# ④ owner 密钥 + verified-root.dylib（一次性；幂等，已有私钥不会重生成）
python3 $T/kits/VerifiedRoot/tests/check.py \
        --output $T/build/verified-root-host \
        --openssl-prefix /opt/local/libexec/openssl3

# ⑤ 两份 root policy
python3 $T/scripts/build-owner-os-policy.py        # -> $T/build/verified-root-os/verification.json
python3 $T/scripts/build-owner-systemos-policy.py  # -> $T/build/verified-root-systemos/verification.json
```

产物：

```
$T/build/verified-root-host/keys/{owner.pem,owner-public.pem}
$T/build/verified-root-host/verified-root.dylib
$T/build/verified-root-os/verification.json
$T/build/verified-root-systemos/verification.json
```

**备份提示**：把 `$T/build/verified-root-host/keys/` 单独备份一次，可避免"密钥丢失导致旧镜像全部不兼容"。

---

## 3. 依赖与配置

```bash
cd /Users/lihaisong/Desktop/work/unixnu/unixnu-dagu/UniXNU
OUT=../UniXNU-dagu/out

python3 ./unixnu fetch     -D ../UniXNU-dagu --out $OUT
python3 ./unixnu ipsw fetch -D ../UniXNU-dagu --out $OUT   # 需要时（准备 044-76034 等）
python3 ./unixnu defconfig dagu_defconfig -D ../UniXNU-dagu --out $OUT
```

> `defconfig` 必须带 `--out`，否则下次构建报 `no configuration: run "unixnu defconfig" first`。
> 改了 `configs/dagu_defconfig` 或 `board.toml` 的 `config_fragments` 后必须重跑 `defconfig`。

---

## 4. 构建链

```bash
cd /Users/lihaisong/Desktop/work/unixnu/unixnu-dagu/UniXNU
OUT=../UniXNU-dagu/out
CHIP=ac6ddcb54ddd360b

# ① kernel（必须已 export XNU_VERIFIED_ROOT_ARCHIVE，见 §1.2）
python3 ./unixnu build kernel -D ../UniXNU-dagu --out $OUT
#   -> $OUT/dagu/<os>/<cfg>/kernel/kernel.macho        (约 127 MB)

# ② UEFI 包
python3 ./unixnu build package -D ../UniXNU-dagu --out $OUT

# ③ 固件（要 CLANG_BIN）
python3 ./unixnu build firmware -D ../UniXNU-dagu --out $OUT --uefi ../uefi-dagu --target RELEASE

# ④ payload（用 Data 种子）
python3 ./unixnu build payload -D ../UniXNU-dagu --out $OUT \
        --unique-chip-id $CHIP \
        --data-ramdisk ../UniXNU/.cache/firmware/data-21H461.dbr
#   -> $OUT/.../payload/payload.img                   (160 MiB)

# ⑤ boot 镜像
python3 ./unixnu bootimg -D ../UniXNU-dagu --out $OUT \
        --uefi ../uefi-dagu \
        --dtb ../uefi-dagu/Resources/DTBs/dagu.dtb \
        --target RELEASE
#   -> $OUT/.../boot/boot.img                         (约 162 MB)
```

### 4.1 kernel 链里的两个隐藏依赖

| archive / 脚本 | 依赖 | 失败表现 |
|---|---|---|
| `archive-18-build-verified-root-probe` | `tree/build/verified-root-os/verification.json`（§2 ⑤）| `FileNotFoundError: .../verified-root-os/verification.json` |
| `build-xnu-4k-baseline.sh:770-772` | `$XNU_VERIFIED_ROOT_ARCHIVE` 指向 `.../verified-root-os-xnu-bundle/libVerifiedRootProbe.a` | `test -f "$VERIFIED_ROOT_ARCHIVE" failed` |

---

## 5. 分区镜像（userdata / unixnu 分区）

```bash
cd /Users/lihaisong/Desktop/work/unixnu/unixnu-dagu/UniXNU-dagu
bash scripts/build-userdata.sh
```

产物（`out/dagu/<os>/<cfg>/userdata/`）：

| 文件 | 大小 | 用途 |
|---|---|---|
| `userdata-root.img` | ~8.7 GB | 原始镜像 |
| `userdata-root.sparse.img` | ~8.2 GB | **刷机用**（sparse）|
| `userdata-root.json` | 829 B | 元数据 |

脚本内部会打印输入来源与哈希，例如：

```
== userdata: image 9382658048 bytes (8.74 GiB) in a partition of 51539607552 bytes
== userdata: OS from 044-76040-038.dmg
== userdata: SystemOS from 044-76034-038.dmg
== next: fastboot flash unixnu userdata-root.sparse.img
```

---

## 6. 刷写（双系统）

本机为**双系统**（Android + UniXNU），UniXNU 的分区名是 **`unixnu`**。

```powershell
# boot：只 boot 不 flash（临时试机）
& $fb boot dagu-measured\images\boot-rebuilt-20261120.img

# 分区镜像：刷到 unixnu 分区
fastboot flash unixnu userdata-root.sparse.img

# 固件（需要时）
fastboot flash boot <boot.img>   # 仅在确认后使用
```

> ⚠️ `boot.img` 与 `userdata-root.sparse.img` 必须来自**同一次构建**（owner 密钥一致）。

---

## 7. 脚本参考

| 脚本 | 作用 |
|---|---|
| `UniXNU-dagu/scripts/build-all.sh` | 规范入口（kernel/package/firmware/payload/bootimg 顺序执行），**但不会做 §2 的 bootstrap**，需先手工完成 |
| `UniXNU-dagu/scripts/build-userdata.sh` | 生成 `userdata-root.img` + sparse |
| `UniXNU-dagu/scripts/build-dagu-gmu-probe.py` | 编 GMU/GPU 探针（嵌入 `a650_gmu.bin`、`a650_sqe.fw`）|
| `UniXNU-dagu/scripts/build-dagu-gpu-probe.py` / `-power-probe.py` / `-smmu-probe.py` | P1/P2 阶段探针 |
| `UniXNU-dagu/scripts/build-sheng-ufs-dagu.py`、`build-platform-power-dagu.py` | UFS 驱动 / PMGR shim（板级 archive）|
| `UniXNU-dagu/scripts/inject-menu-ui.py` | 给 payload 注入菜单 UI |
| `kits/VerifiedRoot/tests/check.py` | 生成 owner 密钥 + `verified-root.dylib`（**一次性**）|

---

## 8. 排错速查

| 现象 | 原因 | 处理 |
|---|---|---|
| `no configuration: run "unixnu defconfig"` | `defconfig` 未带 `--out`，或清了 `out/` | 带 `--out` 重跑 `defconfig` |
| `FileNotFoundError: .../verified-root-os/verification.json` | 未做 §2 ⑤ | 执行 bootstrap |
| `test -f "$VERIFIED_ROOT_ARCHIVE" failed` | 未 export `XNU_VERIFIED_ROOT_ARCHIVE` | 见 §1.2 |
| `verified-root.dylib` 缺失 / `openssl/evp.h not found` | `--openssl-prefix` 指错 | 用 `/opt/local/libexec/openssl3` |
| `Require the existing exact original OS input` | DMG 未放到 `.cache/firmware/target-volumes/` 或未挂载 | 见 §2 ①② |
| `Require one existing exact read-only image attachment` | 目标 DMG 未以 `-readonly` 挂到固定 mountpoint | 见 §2 ② |
| `CLANGPDB requires matching LLVM and LLD releases` | 未设 `CLANG_BIN` | 见 §1.2 |
| `hdiutil: attach failed - 资源忙` | 同一 DMG 已挂在别处 | `hdiutil detach /dev/diskN` 后按固定 mountpoint 重挂 |
| 构建后探针无输出（`dagu-*` 行缺失）| 入口 patch/时序问题，与构建产物无关 | 见 `docs/` 中探针注入说明；先确认 `strings kernel.macho | grep dagu` |

---

## 9. 本次构建产物（2026-11-20）

| 文件 | 大小 | sha256 |
|---|---|---|
| `boot/boot.img` | 169,930,752 | `f492f5fed545d56a4d704e0894dc4158fc538188a3a7defcbc38ff57a47fc8a9` |
| `payload/payload.img` | 167,772,160 | — |
| `kernel/kernel.macho` | 127,651,840 | — |
| `userdata/userdata-root.img` | 8,743,148,032 | `fd43ee7035ce185ce4215ac93fdc006fd784a54b3b7442e21457c226cbe03093` |
| `userdata/userdata-root.sparse.img` | 8,811,400,488 | `80e4010399bce698db9c8c8a95d1e50dc2fd4a23e751638001f485400bf30bce` |

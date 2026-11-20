# DaguUfs — 本仓库自有的 UFS 驱动

本目录是 `UniXNU/ShengUfs` 的**收纳副本**（vendored），不再是 git 子模块，也不再在构建时打补丁。

## 命名分层

- **DaguUfs** = 我们这份代码的名字：目录 `package/DaguUfs/`、构建脚本
  `scripts/build-dagu-ufs.py`、本文档。
- **ShengUfs** = 上游组件标识符，仍然出现在 `component:ShengUfs`、`drivers/ShengUfs`、
  `build/sheng-ufs/libShengUfs.a` 里。
- 原因：官方 `UniXNU/scripts/build-sheng-source-storage.py` 硬编码
  `drivers/ShengUfs/NativeUfs.cpp`，`build-arm-driver.py` 也按 `identifier == 'ShengUfs'`
  分支；零修改原则下这两处不能动，所以下游标识沿用上游名。
- 结论：改名只发生在我们自己的那一层。

## 出处

| 项 | 值 |
|---|---|
| 上游仓库 | https://github.com/UniXNU/ShengUfs.git |
| 上游 commit | `dc3a1d674c679edd532b05bc2e3863b2777d991f`（"chore: ignore .codegraph/"） |
| 收纳日期 | 2026-11-21 |
| 收纳方式 | `tar` 复制已打补丁的工作树，**排除 `.git` 与 `.codegraph`**；共 36 个文件（含 `tests/`、`LICENSE`、`README.md`、`AGENTS.md`、`Info.plist`） |
| 改动记录 | `UniXNU-dagu/patches/shengufs-dagu.patch`（保留为记录，**构建时不再应用**） |

## 相对上游改了什么

**只有一个文件：`NativeUfs.cpp`，+66 行。** 这是 `git diff` 对 `dc3a1d6` 的全部差异
（`git diff --stat` 输出 `1 file changed, 66 insertions(+)`）。四处：

1. **根诊断字段（`NativeUfsBlock::doAsyncReadWrite`，约 2485 行）**
   完整性校验失败时填充 `gRootDiagnostic` 的 `lba` / `first` / `last` / `magic0` / `magic1` /
   `smmuId2` / `cba2r` / `far`。
   用意：`lba` 越过 `view->block_count` 说明读出了签名信封；落在范围内说明介质回了不同字节。
   头尾各 8 字节留作离线比对，`far` 是签名表里该块的期望值前 8 字节。

2. **声明 `native_storage_ram_init`（约 3037 行）**
   以 `__attribute__((weak_import))` 声明 `__GLOBAL__sub_I_NativeRamBlock.cpp`。

3. **调用它（约 3060 行）**
   在 `native_source_storage_start()` 里与 `native_storage_base_init` /
   `native_storage_ufs_init` 并列调用，让合档里的 `NativeRamBlock` 类初始化真正执行。

4. **启动 `NativeRamBlock` 并挂 GPU 探针（约 3073 行起）**
   - 手工 `allocClassWithName("NativeRamBlock")` → `init` / `attach(IOResources)` / `start`，
     并把结果打进日志。
     背景：`build-xnu-4k-baseline.sh` 只在 **source storage 关闭**时才把 `-DXNU_NATIVE_RAM_BLOCK=1`
     加到 personality 表；source-storage 板子要自己拉起 RAM 盘，否则 Data seed 不发布、
     owner Data 挂载报 ENOENT（err=2, stage=0）。
   - 四个 `dagu_*_probe_run()` 的 weak 调用（日志写入之后再调，总线挂死时仍有痕迹）。

> **一处必须说清的事实**：本文件早先的注释（`scripts/build-sheng-ufs-dagu.py` 旧版）曾把
> "SM8250 时钟偏移、SMMU stream 号、stale stream-match 释放、更宽的 context-bank 搜索"
> 列为**我们的板级改动**。以 `dc3a1d6` 为准核对，**这四项不在差异里** —— 它们是上游
> 自带的代码（`GccUfs.h` / `SmmuTakeover.h` 等），不是我们加的。我们的改动只有上面四处。

## 为什么收归本仓库

`sheng` 是小米平板 6S Pro 的项目代号，这个驱动从一开始就是**按板子客制化**的：
根诊断字段、RAM 盘发布顺序、探针挂点，都只对这块板成立。以"子模块 + 构建时打补丁"的形式
挂在别人的树上，代价是每次重新 fetch 都可能把板级改动冲掉（构建脚本里那段
`--reverse --check` 的三分支判断就是为此存在的补丁补丁），而且改动不可见 —— 要读源码得先
知道它被 patch 过。

收纳为本仓库的普通文件后：改动直接可读可 diff，重新 fetch 不可能冲掉任何东西，
构建脚本也不需要再判断"补丁打了没有"。

## 上游更新时怎么同步

**不要再引入 `git submodule`。** 手工合入：

```bash
git clone https://github.com/UniXNU/ShengUfs.git /tmp/ShengUfs-upstream
git -C /tmp/ShengUfs-upstream log --oneline dc3a1d6..origin/main     # 看上游新增了什么
diff -ru /tmp/ShengUfs-upstream UniXNU-dagu/package/ShengUfs \
  -x .git -x .codegraph -x SHENGUFS.md
```

逐条判断：

- 上游的新提交 → 手工合入到本目录
- 本目录的四项板级改动 → 必须保留，合入时逐条对照本文件
- 合完更新本文件顶部的 `上游 commit` 与收纳日期

`patches/shengufs-dagu.patch` 只作历史记录；它与本目录内容的对应关系应始终是
"本目录 = 上游 + 该补丁"。若两者不再一致，以本目录为准并重生成补丁。

## 遗留项：`board.toml` 里仍有一个 `component:ShengUfs`

构建日志里还会看到 `fetch .../ShengUfs.git`。**它不参与编译**——recipe 读的是
`package/ShengUfs`，走的是 `build-sheng-ufs-dagu.py` 的裸文件名条目。但严格说
"不再从上游拉取"这一点还没做到。

试着删过，删不掉，原因是组件之间绑着：

- `[components] include` 里的 `ShengUfs` 会把依赖 `VirtioMmioBlock` 一并拉进
  `tree/drivers/`（`UniXNU/components.toml:135` 的 `dependencies` 字段）。
- 把 `ShengUfs` 从 include 去掉 ⇒ `tree/drivers/VirtioMmioBlock/` 消失 ⇒
  构建在 `archive-08-build-arm-driver` 报
  `no such file or directory: .../VirtioMmioBlock/NativeVirtioBlock.cpp`。
- 改成把 `VirtioMmioBlock` 显式列进 include ⇒ 构建又报
  `[kernel] archives needs component entries for: VirtioMmioBlock`
  （`include` 里有的组件，archives 必须有对应条目）。

所以要真正去掉，得同时调整三处：`include`（加 `VirtioMmioBlock`、去 `ShengUfs`）、
archives（加 `component:VirtioMmioBlock`、去 `component:ShengUfs`），然后重建整棵树验证。
不是删一行的事，单独一轮再做。

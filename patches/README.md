# XNU / 组件补丁索引

> 最后更新：2026-11-21。共 **8 个补丁文件**：5 个走 device series 生效、2 个由显示组件脚本内应用、
> 1 个停用保存。另有 4 条外部补丁经 series 的 `component:` / `arch:` 前缀引用，不在本目录。

## 一、总览

| 分组 | 文件 | 行数 | 应用方式 | 状态 |
|---|---|---|---|---|
**XNU 设备层** | `xnu/dagu-driverkit-headers.patch` | 6200 | `xnu/series` | 生效 |
| | `xnu/dagu-kprintf-release.patch` | 64 | `xnu/series` | 生效 |
| | `xnu/dagu-panic-logging.patch` | 157 | `xnu/series` | 生效 |
| | `xnu/dagu-source-storage-runtime.patch` | 14 | `xnu/series` | 生效 |
| | `xnu/dagu-video-physical.patch` | 56 | `xnu/series` | 生效 |
**显示组件** | `dagu-display-frameinfo.patch` | 28 | `build-gop-display-dagu.py` 的 `BOARD_PATCHES` | 生效 |
| | `dagu-display-softguard.patch` | 40 | 同上 | 生效 |
**停用** | `xnu/experimental/dagu-process-diagnostics.patch` | 848 | 注释在 `xnu/series` 末尾 | 未应用 |

`xnu/series` 里另有 4 条外部条目：`component:XnuPrelink/patches/*.patch` 两条（预链接组件自带）、
`arch:../../../patches/xnu/sheng-platform-power.patch`、`arch:.../zzz-boot-progress.patch`（官方 arch 层）。

**soc 层补丁不在本目录也不在 series 里**：`UniXNU-sm8250-common` 的
`patches/xnu/series`（`native-smp-secondary.patch`、`native-smp-type-clusters.patch`）由 feed
自动应用，无需登记。

## 二、应用方式

### 1. 走 `xnu/series`（device 层，主要方式）

分层拼接顺序 **arch → soc → os → device**（`scripts/unixnu/patches.py:10-30`），本板在
`board.toml [os_overrides]` 里用 `remove = ["kernel.patch_series"]` 停掉了官方 os 层序列，
所以 arch 层两条必须在这里显式重列。series 行写法：

```
dagu-xxx.patch                       相对 patches/xnu/
experimental/dagu-yyy.patch          子目录
arch:../../../patches/xnu/zzz.patch  跳到 arch 层
component:XnuPrelink/patches/*.patch 跳到组件目录
# 开头                               注释，跳过
```

### 2. 由组件脚本内应用

`build-gop-display-dagu.py:70` 的 `BOARD_PATCHES` 把两个显示补丁打到**组件副本**上，
不碰官方 `tree/drivers/GopFramebuffer`。这类补丁**不进 series**。

### 3. 停用

`experimental/dagu-process-diagnostics.patch` 是 9 个诊断补丁的合并版，
在 `xnu/series` 末尾以注释形式登记。取消该行注释即可重新启用。

## 三、每个补丁做什么

| 补丁 | 作用 |
|---|---|
`dagu-driverkit-headers.patch` | 生成新版 xnu 缺的 DriverKit / TrustCache 头文件。`prepare-xnu-source.py` 原本从 `raw.githubusercontent.com` 取，本机不可达；它的 restore 会跳过已存在文件，所以本补丁让每次内核构建离线可复现 |
`dagu-kprintf-release.patch` | RELEASE 内核打开 kprintf 与 panic 输出 |
`dagu-panic-logging.patch` | capture 把 panic 文本 + 栈回溯写进 `debug_buf`（不碰控制台，init 交接后往控制台写会挂总线），flush 再把缓冲交到 UFS 日志窗。两补丁合并，内部顺序不可换 |
`dagu-source-storage-runtime.patch` | `vfsinit` 后调用 `native_source_storage_start()`，让手工注册的存储类在 root wait 之前就位 |
`dagu-video-physical.patch` | 映射固件交出的帧缓冲，而不是把物理地址当指针解引用 |
`dagu-display-frameinfo.patch` | selector 74 的答案从 `count=0 + Unsupported` 改为 `count=1 + Success`。`e5.toml` findings R388-R390 证明后者才是桌面合成需要的，前者会让 UI 会话几帧后卡住 |
`dagu-display-softguard.patch` | slot 211 / 306 两个软保护桩。调用方都丢弃返回值（反汇编确认），不填结构、不造 surface，只为让虚表遍历通过；同版本参考机 `e5` 也是这么做的（`e5.toml:592,596`） |
`experimental/dagu-process-diagnostics.patch` | **停用**。9 个诊断补丁的合并：sig-trace 提供 ring 骨架、ips-read/brk-regs 往里填、trap 链逐条替换、death-report 提供 exit_lines。SpringBoard 结案后证明无用（trap 环零记录） |

## 四、顺序约束（改 series 前必读）

1. **`zzz-boot-progress` 必须在 `sheng-platform-power` 之后**：它插入后者新增的
   `#if XNU_SHENG_PMGR` 块，反过来应用会失败在 `bsd/kern/bsd_init.c` hunk 4（2026-11-15 实测）。
2. **同一个补丁不能出现在两层**，否则硬报错 `patch appears twice`。
3. 合并过的补丁内部顺序已固定，不要再拆开：`dagu-panic-logging` 内部必须 flush 在前、
   capture 扩展同一处。
4. 停用的 `dagu-process-diagnostics` 若要重新启用，先确认它能干净打在当前树上
   （它涉及 `kern_exit.c` / `kern_sig.c` / `sleh.c` / `ux_exception.c` / `exception.c` / `mach_process.c`）。

## 五、常见操作

**新增一个设备补丁**
```bash
# 1. 在 XNU 工作副本里改（tree/.cache/xnu-work），导出
cd out/dagu/<os>/<config>/tree/.cache/xnu-work
git diff -- <改过的文件> > ../../../../../../patches/xnu/dagu-xxx.patch
# 2. 登记进 series（顺序按上面第四节的约束）
# 3. 重建，核对 kernel.macho 哈希变化符合预期
```

**停用**：在 series 里给该行加 `#`，文件保留。

**合并多个补丁**：
1. 复制已打全的 `tree/.cache/xnu-work`
2. 逆序反向应用要合并的那几个 → commit 成基线
3. 正序重新应用 → `git diff` 就是合并结果
4. **验证**：把合并补丁单独打在基线上，`diff -rq` 与原来的树比对，必须完全一致
5. 替换 series 条目，删除原文件

> 2026-11-21 用这个方法做过三次：9 个诊断合一（848 行）、
> panic capture + flush 合一（157 行），每次都通过了逐字节等价验证。

## 六、历史

2026-11-21 整理：21 个文件 → 8 个。删除的是已结案的诊断补丁
（`sig-trace` / `ips-read` / `brk-regs` / `death-report` / `trap-*` 五连）、
纯打印补丁（`init-watch` / `owner-cache-report`）和不再应用的 `shengufs-dagu.patch`
（UFS 已收归 `package/NativeUfs-dagu`）。所有删除都能从 git 历史与
`dagu-measured/backup/*.tar.gz` 取回。

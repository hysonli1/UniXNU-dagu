# 补丁索引（`patches/`）

> 最后更新：2026-12-06。共 **9 个补丁文件**：5 个走 `xnu/series`（device 层）生效、
> 2 个由显示组件脚本内应用、2 个由 GPU 插件/转换器构建脚本应用。
> 另有 4 条外部补丁经 series 的 `component:` / `arch:` 前缀引用，文件不在本目录。
>
> 命名统一为 `dagu-<模块>-<作用>.patch`：`build-`（构建输入）、`display-`、`ufs-`、`gpu-`、`log-`。

## 一、总览

| 分组 | 文件 | 行数 | 应用方式 | 状态 |
|---|---|---|---|---|
| **XNU 设备层** | `xnu/dagu-build-driverkit-headers.patch` | 6200 | `xnu/series` | 生效 |
| | `xnu/dagu-display-video-physical.patch` | 56 | `xnu/series` | 生效 |
| | `xnu/dagu-log-kprintf-panic.patch` | 387 | `xnu/series` | 生效 |
| | `xnu/dagu-ufs-storage-runtime.patch` | 14 | `xnu/series` | 生效 |
| | `xnu/dagu-gpu-bringup-register.patch` | 17 | `xnu/series` | 生效 |
| **显示组件** | `dagu-display-frameinfo.patch` | 19 | `scripts/dagu/dagu-gop-display.py:81` 的 `BOARD_PATCHES` | 生效 |
| | `dagu-display-softguard.patch` | 40 | 同上 | 生效 |
| **GPU（Metal 前端/转换器）** | `dagu-gpu-metal-frontend-ios17-xr10.patch` | 68 | `scripts/dagu/dagu-gpu-metal-plugin-variant.py:55`，打到 staging 的 `NativeBridgeMetalFrontend.mm` | 生效 |
| | `dagu-gpu-metal2vulkan-floor-a6xx.patch` | 38 | `scripts/dagu/dagu-gpu-metal-bridge-variant.py:36`，打到 staging 的 translator 树 | 生效 |

`xnu/series` 里另有 4 条外部条目：`component:XnuPrelink/patches/*.patch` 两条
（`UniXNU/kits/XnuPrelink/patches/`，预链接组件自带）、
`arch:../../../patches/xnu/sheng-platform-power.patch`、`arch:.../zzz-boot-progress.patch`（官方 arch 层）。

**soc 层补丁不在本目录也不在 series 里**：`UniXNU-sm8250-common` 的
`patches/xnu/series`（`native-smp-secondary.patch`、`native-smp-type-clusters.patch`）由 feed
自动应用，无需登记。

## 二、应用方式

### 1. 走 `xnu/series`（device 层，主要方式）

分层顺序由 `board.toml` 的 `kernel.patch_series` 决定，固定 **arch → soc → os → device**
（解析代码 `UniXNU/scripts/unixnu/patches.py:14-33`）。本板在
`board.toml:312-313` 用 profile 级 `patch_series` 覆盖去掉了 os 层
（官方 os series 带 `zzz-boot-progress`，会与 device 层重复，且应用次序错会失败在
`bsd/kern/bsd_init.c` hunk 4），所以 arch 层两条必须在这里显式重列。series 行写法：

```
dagu-xxx.patch                       相对 patches/xnu/
xnu/子目录/xxx.patch                子目录（当前无）
arch:../../../patches/xnu/zzz.patch  跳到 arch 层
component:XnuPrelink/patches/*.patch 跳到组件目录
# 开头                               注释，跳过
```

### 2. 由显示组件脚本内应用

`scripts/dagu/dagu-gop-display.py:81` 的 `BOARD_PATCHES` 把两个显示补丁打到**组件副本**
（`apply_board_patches()`，`scripts/dagu/dagu-gop-display.py:433`）上，不碰官方
`tree/drivers/GopFramebuffer`。这类补丁**不进 series**。

### 3. 由 GPU 构建脚本内应用

两个 Metal 补丁都不进 series，也不碰 `UniXNU/` 源码，只打到本仓 `build/` 下的 staging 副本：

- `scripts/dagu/dagu-gpu-metal-plugin-variant.py:55` 取 `patches/dagu-gpu-metal-frontend-ios17-xr10.patch`，
  用 `git apply -p<strip>` 打到 `build/dagu-plugin/NativeBridgeMetalFrontend.mm`
  （`…:158-161`，打前先 `--reverse --check` 判是否已打）；
- `scripts/dagu/dagu-gpu-metal-bridge-variant.py:36` 取 `patches/dagu-gpu-metal2vulkan-floor-a6xx.patch`，
  打到 `build/dagu-bridge/src`（`…:56-59`，同样先反向 check 再 apply）。


## 三、每个补丁做什么

| 补丁 | 作用 |
|---|---|
| `dagu-build-driverkit-headers.patch` | 生成新版 xnu 缺的 DriverKit / TrustCache 头文件。`prepare-xnu-source.py` 原本从 `raw.githubusercontent.com` 取，本机不可达；它的 restore 会跳过已存在文件，所以本补丁让每次内核构建离线可复现 |
| `dagu-gpu-bringup-register.patch` | `bsd_init.c` 在 `native_source_storage_start()` 之后以弱符号调用 `dagu_platform_late_init()`，把 GPU bring-up 服务注册进 IOKit（`IOResources` 匹配后由自己的 `start()` 跑，不依赖 UFS 启动次序；无 GPU 驱动时内核照常启动）。对应 `package/Adreno650/ARCHITECTURE.md` §11.1 |
| `dagu-log-kprintf-panic.patch` | **两部分合并**（2026-12-06，原 `dagu-kprintf-release.patch` 64 行 + `dagu-panic-logging.patch` 315 行；文件集合零重叠，合并后与先后各打一次逐字节等价，已实测 `diff -r`）。**Part 1 打开输出**：四处静音——`pe_kprintf.c` 只在 DEBUG 清 `disable_kprintf_output`；`vc_initialize()` 的 `gc_enable(FALSE)` 置回 `disableConsoleOutput` 并清 `gc_enabled`；`vcputc_options()` 需 `gc_initialized && gc_enabled`；`bsd_init.c` 硬编码 `DEBUG_BSDINIT 0`。**Part 2 panic 落盘**：`debug_log_init()` 在无 DT pram 区时用 64 KiB 内核缓冲接管 panic 文本；`dagu_logf` + 有界栈回溯写进 `debug_buf`（不碰控制台，init 交接后写控制台会挂总线）；`panic_trap_to_debugger`(phase 2)、`DebuggerWithContext`(2)、`SavePanicInfo`(3)、`halt_all_cpus`→`dagu_halt_flush`(4) 交到 UFS 日志窗；另修 `ext_paniclog` 里 `panic_info`/`gPanicBase` 为 NULL 的 Data Abort。Part 1 涉及 `pexpert/arm/pe_kprintf.c`、`osfmk/console/video_console.c`、`bsd/kern/bsd_init.c`；Part 2 涉及 `osfmk/arm/model_dep.c`、`osfmk/arm64/machine_routines.c`、`osfmk/kern/debug.c`、`osfmk/kern/ext_paniclog.c` |
| `dagu-ufs-storage-runtime.patch` | `vfsinit()` 之后调用 `native_source_storage_start()`，让手工注册的存储类在 root wait 需要它们之前就位 |
| `dagu-display-video-physical.patch` | 映射固件交出的帧缓冲，而不是把物理地址当指针解引用 |
| `dagu-display-frameinfo.patch` | selector 74 的答案从 `count=0 + Unsupported` 改为 `count=1 + Success`（`e5.toml` findings R388-R390 证明后者才是桌面合成需要的；前者会让 UI 会话几帧后卡住）。附带前 8 次的 `DAGU-FRAMEINFO` 诊断打印 |
| `dagu-display-softguard.patch` | slot 211 / 306 两个软保护桩。调用方都丢弃返回值（反汇编确认），不填结构、不造 surface，只为让虚表遍历通过；同版本参考机 `e5` 也是这么做的（`e5.toml:592,596`） |
| `dagu-gpu-metal-frontend-ios17-xr10.patch` | iPadOS 17 的 Adreno 650 Metal 前端：XR10 550..555 颜色附件在 render pipeline descriptor 里映射成 `MTLPixelFormatRGBA16Float`（metal2vulkan 拒 framebuffer-fetch 与 550..555 混合，也分配不了这类 target）；补 `newFunctionWithName:constantValues:pipelineLibrary:error:` SPI（忽略 pipeline library）；render server（`backboardd`）保持 `renderStderr=false`，否则重开 fd 2 触发 EXC_GUARD ns=25 code=0xdd；`gFirstProblem` 200→720 B、`GpuTraceProblem` 2→6 段，让完整拒绝文本进内核 GPU ring |
| `dagu-gpu-metal2vulkan-floor-a6xx.patch` | `storageBuffer8BitAccess` 从 REQUIRED 移到 OPTIONAL（Adreno 6xx 无 8-bit storage buffer，Turnip 在 a6xx 报 false；Metal 也没有。缺它时 runtime 用 word 组合取值，所有 profile 都允许），并删掉 `tests/floor.rs` 里对应的 REQUIRED 用例 |

## 四、顺序约束（改 series 前必读）

1. **`zzz-boot-progress` 必须在 `sheng-platform-power` 之后**：它插入后者新增的
   `#if XNU_SHENG_PMGR` 块，反过来应用会失败在 `bsd/kern/bsd_init.c` hunk 4（2026-11-15 实测）。
2. **同一个补丁不能出现在两层**，否则 `patches.py:32` 硬报错 `patch appears twice`。
3. `dagu-ufs-storage-runtime` 与 `dagu-gpu-bringup-register` 同改 `bsd_init.c` 的
   `vfsinit()` 邻域，前者在前、后者紧随其后；调换会让后者 hunk 对不上。
4. 合并过的补丁内部结构已固定，不要再拆：`dagu-log-kprintf-panic` 的 `debug_buf` 初建（`debug_log_init`）
   先于所有写者，否则 `dagu_putc` 无处可写。
5. 已删除的 `experimental/dagu-process-diagnostics.patch`（进程死亡/信号/trap 诊断）如需重查，
   从 git 历史取回；重启用前先确认它能干净打在当前树上

## 五、常见操作

**新增一个设备补丁**
```bash
# 1. 在 XNU 工作副本里改（tree/.cache/xnu-work），导出
cd out/dagu/<os>/<config>/tree/.cache/xnu-work
git diff -- <改过的文件> > ../../../../../../patches/xnu/dagu-xxx.patch
# 2. 登记进 series（顺序按第四节约束）
# 3. 重建，核对 kernel.macho 哈希变化符合预期
```

**停用**：在 series 里给该行加 `#`，文件保留。

**合并多个补丁**：
1. 复制已打全的 `tree/.cache/xnu-work`；
2. 逆序反向应用要合并的那几个 → commit 成基线；
3. 正序重新应用 → `git diff` 就是合并结果；
4. **验证**：把合并补丁单独打在基线上，`diff -rq` 与原来的树比对，必须完全一致；
5. 替换 series 条目，删除原文件。

> 2026-11-21 用这个方法做过三次：9 个诊断合一（848 行）、
> panic capture + flush 合一（当时 157 行，现已扩到 315 行），每次都通过了逐字节等价验证。

## 六、历史

2026-11-21 整理：21 个文件 → 8 个。删除的是已结案的诊断补丁
（`sig-trace` / `ips-read` / `brk-regs` / `death-report` / `trap-*` 五连）、
纯打印补丁（`init-watch` / `owner-cache-report`）和不再应用的 `shengufs-dagu.patch`
（UFS 已收归 `package/NativeUfs-dagu`）。

2026-12-06 复点：新增 `xnu/dagu-gpu-bringup-register.patch`（GPU 服务注册）、
`dagu-gpu-metal-frontend-ios17-xr10.patch`、`dagu-gpu-metal2vulkan-floor-a6xx.patch`（GPU A6 冲刺），
`dagu-panic-logging.patch` 从 157 行增至 315 行、`dagu-display-frameinfo.patch` 从 28 行变为 19 行。
同日清理①：删除停用的 `xnu/experimental/dagu-process-diagnostics.patch`（848 行，SpringBoard 结案后
零记录），`xnu/experimental/` 目录一并移除。所有删除都能从 git 历史取回。
同日清理②（命名统一 + 合并，11 → 9 个）：
- 统一为 `dagu-<模块>-<作用>.patch`：`dagu-metal-frontend-*` / `dagu-metal2vulkan-*` → `dagu-gpu-metal-*`；
  `dagu-driverkit-headers` → `dagu-build-driverkit-headers`；`dagu-video-physical` → `dagu-display-video-physical`；
  `dagu-source-storage-runtime` → `dagu-ufs-storage-runtime`。
- `dagu-kprintf-release.patch`（64）+ `dagu-panic-logging.patch`（315）合并为
  `dagu-log-kprintf-panic.patch`（387）。两者文件集合零重叠，合并后与「先后各打一次」逐字节等价：
  在 pristine `xnu-10063.141.1` 上分别顺序应用与直接应用合并补丁，`diff -r` 两棵树完全一致；
  且合并结果与现役 `tree/.cache/xnu-work` 的 7 个受影响文件逐一相同。

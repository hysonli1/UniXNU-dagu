# XNU 补丁索引

> 最后更新：2026-11-21。回答"这些补丁各是干嘛的、能不能关掉"。当前 12 个文件：
> 9 个生效（含 2 个 panic 诊断、2 个显示组件补丁），1 个合并版停用，2 个作记录。
> 构建时按 `patches/xnu/series` 的顺序应用（`arch → soc → os → device` 分层拼接）。

## 速览

| 类别 | 数量 | 说明 |
|---|---|---|
| **必需**（关掉就启动不了 / 出不了镜像） | 5 | 平台、存储、视频、ADT 前置 |
| **功能**（关掉能启动，但少一项能力） | 3 | 日志、panic 持久化、诊断输出 |
| **诊断**（排查用，正常镜像可以关） | 3 | 今天为查 SpringBoard 崩溃加的 |
| **归档**（已停在 `experimental/`，未启用） | 6 | 早期的死亡/trap 探针 |

---

## 一、启用中：必需（5）

| 补丁 | 做什么 | 关掉的后果 |
|---|---|---|
| `dagu-driverkit-headers.patch`（6200 行） | 创建新版 XNU 缺的 DriverKit 与 TrustCache 头文件。`scripts/prepare-xnu-source.py` 本来会从 `raw.githubusercontent.com` 拉，**这台机器网络到不了** | 内核构建失败（缺头文件） |
| `arch:patches/xnu/sheng-platform-power.patch` | 在 `bsd_init` 里调 `sheng_pmgr_run()` | 启动卡在 `AMFI: No PMGR root` |
| `arch:patches/xnu/zzz-boot-progress.patch` | `boot_progress_init/stage/start`，以及 UFS 驱动引用的弱符号 | UFS 驱动链接失败 |
| `dagu-source-storage-runtime.patch` | `vfsinit` 之后调 `native_source_storage_start()`，让手工注册的存储类在 root wait 需要它们之前就位 | 找不到根设备 |
| `dagu-video-physical.patch` | 把固件交接的帧缓冲**映射**进来，而不是直接解引用它的物理地址。**2026-11-20 起新增开关 `dagu_video_console_active`**，显示发布后置 0 释放控制台；`dagu-video-console=0` 可永久关闭 | 屏幕无输出 / 或文字日志盖住画面 |

## 二、启用中：功能（3）

| 补丁 | 做什么 | 关掉的后果 |
|---|---|---|
| `dagu-kprintf-release.patch` | 让 RELEASE 内核也有 `kprintf` 和 panic 输出 | 真机上看不到任何内核日志 |
| `dagu-bootlog-panic-flush.patch` | 在 `panic_trap_to_debugger` 开头装第一次 flush，把日志落进 BootLog 窗 | panic 前的日志丢失 |
| `dagu-panic-capture.patch` | 没有 DT pram 区时保持 panic 文本通道（64 KiB `debug_buf`）、记录 debugger 入口、打印帧指针回溯并持久化 | panic 现场丢失 |

> 顺序固定：`bootlog-panic-flush` 必须在 `panic-capture` **之前**，后者扩展的是前者装钩子的同一处。

## 三、启用中：诊断（3 —— 正常镜像可以关）

这三个是 2026-11-20 为查 SpringBoard 崩溃现加的。**它们不是功能，是探针**，全都只写内存/只打印，不影响控制流。

| 补丁 | 做什么 | 产出日志 | 建议 |
|---|---|---|---|
| `dagu-init-watch.patch` | 打印"谁成为 pid 1"以及 pid 1 怎么退出 | `[dagu] init exec ok` | 留着，代价极小 |
| `dagu-sig-trace.patch`（431 行） | 在 `psignal_internal`/`threadsignal`/`kill`/`postsig_locked`/`ptrace` 记录信号来源；`exit_with_reason` 打印调用者地址；`bsd_exception` 记录异常类型；`handle_ux_exception` 记录 `exc/code0/pc/lr/srbase` | `DAGU-SIG` `DAGU-EXC` `DAGU-EXIT` `DAGU-BRK` `DAGU-SIG2` | **SpringBoard 问题已结案，可关** |
| `dagu-ips-read.patch`（220 行） | 内核读 `/private/var/.../CrashReporter/*.ips`（取上一次引导的崩溃报告），打印前 8 KiB | `DAGU-IPS` | 可关；留着对以后查用户态崩溃很有用 |
| `dagu-brk-regs.patch`（157 行） | 在 BRK 时记录 `x0-x8/sp/fp`，`exit_with_reason` 里 `copyin` 用户栈并打印可打印串 | `DAGU-STK` | **就是它捞出了 `FBSDisplayMode cannot be configured as requested`**，建议留着 |

> 三者都是"记录进环形缓冲、在进程退出时打印"，**不在关中断路径里 printf**。trap 路径曾经因为 printf 触发
> `Console I/O from interrupt-disabled context` panic，这一教训写在 §5。

## 四、归档：`xnu/experimental/`（6，未启用）

早期查"进程为什么死"的探针，已被上面第三节取代。**文件保留、series 里未启用**。

| 补丁 | 做什么 | 为什么被取代 |
|---|---|---|
| `dagu-death-report.patch` | 打印致命信号（psignal）与 launcher 子进程的 wait status | 被 `dagu-sig-trace` 取代 |
| `dagu-trap-report.patch` | 打印用户态同步异常的 pid/comm/pc/lr/far/esr | 在关中断路径 printf，会 panic |
| `dagu-trap-record.patch` | 把 trap 记录进 64 槽环（替换上面的 printf 版） | 单独启用打不上，依赖前两条 |
| `dagu-trap-commit.patch` | 记录加序号（最后写）+ 从 pc `copyin` 指令字 | `copyin` 在 trap 路径会分配，触发 `zalloc.c:6932` 断言 |
| `dagu-trap-nocopyin.patch` | 去掉指令字，只留序号提交 | — |
| `dagu-trap-traponly.patch` | 把过滤收窄到 `UNCATEGORIZED`/`BRK`/`PTRAUTH` | — |

**这五条 `dagu-trap-*` 是一条链，必须按序全开**：`record` 是**替换** `report` 的 printf 版本，只开 record 会在 `sleh.c` 上打不上。

**结论（重要）**：这套 trap 环最终**一条记录都没收到**——SpringBoard 的 SIGTRAP 不走
`sleh_synchronous`，而是用户态 `BRK` → 无异常端口 → ux_handler 的 MIG 路径。真正的答案靠
`dagu-brk-regs.patch`（第三节）才拿到。这也是它们停在 `experimental/` 的原因。

---

## 五、两条硬教训（写补丁时必读）

1. **关中断路径里不能 printf**。`sleh_synchronous` 走这条路，printf 会触发
   `Console I/O from interrupt-disabled context` panic。所以诊断一律"写环形缓冲 + 事后打印"。
2. **关中断路径里也不能 `copyin`/分配**。`dagu-trap-commit` 就是因为这个踩了 `zalloc.c:6932` 断言。
3. **改了记录结构体必须同步改 printf 格式串**，否则实参错位会打出垃圾值
   （实测 `seq=2182742016` 就是这么来的）。改完先 `strings kernel.macho | grep <前缀>` 自检再构建。
4. **导出补丁从原始树开始**（`out/feeds/xnu-*`），不要对着已打补丁的工作副本 `git diff`——
   那样导出的补丁只能叠在同一条链上，换个位置就 `patch does not apply`，
   而且**容易把已有的调用点一起删掉**（实战：`dagu-ips-read` 曾因此变成"函数在、无人调用"）。

---

## 六、清理建议（未执行）

- `dagu-sig-trace.patch`：SpringBoard 已结案，可移到 `experimental/`，让正常镜像少 431 行。
- 若保留，建议把它的输出改成一个 boot-arg 门控（如 `dagu-sig-trace=1` 才打印），
  参考 `dagu-video-physical.patch` 里 `dagu_video_console_active` 的写法。
- `dagu-driverkit-headers.patch`（6200 行）只是"离线头文件"，若能恢复网络访问
  `raw.githubusercontent.com` 就可以删掉，让 `prepare-xnu-source.py` 自己拉。

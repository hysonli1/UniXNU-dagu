# SpringBoard / mediaserverd 的 SIGTRAP：调查结论

> 结论时间：2026-11-20。归档原因：机制与位置均已查明，剩下的是"解符号"的工程量，暂缓。
> 相关提交：`9e8de5f`（诊断补丁与笔记）、`f0e1091`（信号投递埋点）、`a21ba57`（显示）。
> 完整调查过程（含每轮反汇编）在 `docs/DISPLAY-PORT-NOTES.md` §20–26。

---

## 一句话

`SpringBoard` 和 `mediaserverd` 不是被谁杀的，是**自己执行了一条 `brk` 指令**——位置在
**`/System/Library/PrivateFrameworks/FrontBoardServices.framework/FrontBoardServices + 0xf744`**，
属于"一次 Objective-C 消息发送 + 两个跨库调用之后，编译器插入 trap"的形态，即**某个服务对象懒初始化失败**。

---

## 1. 崩溃机制（完整链路，已逐段验证）

```
SpringBoard 执行 BRK 指令                        ← EXC_ARM_BREAKPOINT，code0=0x1
  ↓ 没有 task/thread 异常端口接管
exception_triage → 默认 ux_handler 端口
  ↓
osfmk/kern/ux_handler.c:150   catch_mach_exception_raise
  ↓
bsd/uxkern/ux_exception.c:114  handle_ux_exception
  ↓ :103-104  case EXC_BREAKPOINT → SIGTRAP
  ↓ :180       threadsignal(thread, SIGTRAP, code, TRUE)
  ↓
bsd/kern/kern_sig.c  postsig_locked            ← 取走致命待决信号
  ↓
bsd/kern/kern_exit.c  exit_with_reason         ← WTERMSIG=5，进程死亡
```

**为什么前几轮埋点全是 0**（这一点最容易走错）：

| 埋在哪 | 为什么 0 命中 |
|---|---|
| `sleh_synchronous` 的 trap 环 | 这条走的是 MIG 消息转换，不经过该记录点 |
| `psignal_internal` | `threadsignal` 是**另一个**投递接口，不经 `psignal_internal` |
| `bsd_exception` | ux_handler 走 MIG 消息，不经 `bsd_exception` |

---

## 2. 崩溃点（离线符号化结果）

用同一引导内的 `srbase` 换算：

```
slide    = srbase − 0x180000000
cache_va = pc − slide
```

真机一次实测：`pc=0x1afe74744`、`srbase=0x190aa4000` ⇒ `cache_va=0x19f3d0744`
→ `dyld_shared_cache_arm64.09`，文件偏移 `0x62a0744`
→ **`FrontBoardServices + 0xf744`**

附近指令：

```asm
0x19f3d0714: ldr  x0,[x0,#768]       ; 取全局对象
0x19f3d071c: bl   <stub island>
0x19f3d0720: cbz  w0,#20             ; 返回值检查
0x19f3d0730: bl   FrontBoardServices + 0x7c07c
0x19f3d0738: bl   <stub>
0x19f3d073c: bl   FBS + 0xad740      ; objc_msgSend thunk（selector 从 selref 槽加载）
0x19f3d0740: bl   <stub>
0x19f3d0744: brk  #0                 ; ← 崩在这里
0x19f3d0748: brk  #1
0x19f3d074c: cmp  x0,#3 / cset / ret
```

所在函数入口 `0x19f3cf710`（大栈帧 `sub sp,sp,#448`）。它前面 `0x19f3cf6d0` 是
**dispatch_once 风格的全局初始化**：

```asm
ldr x8,[global+3512] ; cmn x8,#1 ; b.ne <已初始化>
ldr x0,[global+3504] ; b <stub>  ; 未初始化 → 尾调用初始化例程
```

窗口内**没有 `adr`/`adrp` 指向 C 字符串** ⇒ 不是 `__assert_rtn`，是编译器生成的 trap 兜底。

---

## 3. 已排除的假设（每一条都有真机证据）

| 假设 | 排除依据 |
|---|---|
| 用户态同步异常被记录点漏掉 | 收窄过滤后 32 次 signal 退出仍 0 条 `trap=` |
| 显示缺失导致 | 显示已 `stage=10` 发布、5 个用户客户端 `kIOReturnSuccess`，照崩 |
| `psignal` 投递 | `DAGU-SIG` 0 命中 |
| Mach 异常层 `bsd_exception` | `DAGU-EXC` 0 命中 |
| jetsam 内存压力 | `caller` 是 `postsig_locked`，不是 `memorystatus_do_kill` |
| jetsam CPU 配额 | 同上，不是 `jetsam_on_ledger_cpulimit_exceeded` |
| 硬件断点 | `code0=0x1` = `EXC_ARM_BREAKPOINT`，是用户态 `brk` 指令 |
| 跨引导复用地址 | pc 三次引导三个不同值 ⇒ **ASLR，地址不可跨引导使用** |

---

## 4. 未完成的部分（继续时的入口）

**目标**：把 `+0x73c` 那个 `objc_msgSend` 的 **selector 名**解出来——名字一出来，"缺哪个服务"基本就定了。

**卡在哪**：`__objc_selrefs` / `__got` / stub 槽里是 **chained fixup 编码值**（带 next/target 位域），
不是明文指针，直接读得到整数而不是字符串。

**两条路**：

| 路 | 工作量 | 说明 |
|---|---|---|
| A. 解 `LC_DYLD_CHAINED_FIXUPS` | 数小时 | `dyld_chained_fixups_header` → `imports`/`symbols` 池 → 每子缓存 `seg_info` → `DYLD_CHAINED_PTR_ARM64E` 的 bind 项；只需解**那几个槽**，不必全解 |
| B. 取真实 `.ips` | 低（若拿得到） | 自带 backtrace + 符号化帧；但数据保护未开时可能不落盘 |

**离线复现用的数据**（一次真机即可）：`DAGU-BRK` 一行里的 `pc` + `srbase`。

---

## 5. 诊断工具（已入库，以后查别的崩溃也能用）

| 补丁 | 作用 |
|---|---|
| `patches/xnu/dagu-sig-trace.patch` | `kern_sig.c` 的 `psignal_internal` 环形记录；`kern_exit.c` 的 `exit_with_reason` 打印 caller；`osfmk/kern/exception.c` 的 `bsd_exception` 记录；并埋 `threadsignal`/`kill`/`postsig_locked`/`ptrace`；`handle_ux_exception` 记 `EXC_*`/`code`/`pc`/`lr`/`srbase` |

日志前缀：`DAGU-SIG`（psignal 侧）、`DAGU-EXC`（异常层）、`DAGU-EXIT`（终止调用者地址）、
`DAGU-BRK`（ux_handler 侧：`exc/code0/pc/lr/srbase/seq`）、`DAGU-SIG2`（其余四个投递接口）。

**使用要点**：
- 这些补丁在关中断路径里**只写环形缓冲、不 printf**（printf 会触发 `Console I/O from
  interrupt-disabled context` panic，trap-report 版本就这样挂过一次）。
- **改了结构体必须同步改 printf 格式串**，否则实参错位会打出垃圾（`seq=2182742016` 就是这症状）。
  改完先 `strings kernel.macho | grep DAGU-BRK` 自检再构建镜像。

---

## 6. 本轮调查顺带解决/确认的事

| 事 | 结论 |
|---|---|
| 构建链自举 | 清 staged tree 会丢 `link.filelist`；更要紧的是**会丢 owner 密钥**（见 §7） |
| owner 密钥 | **重新生成过**（原密钥被误删），已备份到 `dagu-measured/backup/verified-root-host-*.tar.gz` |
| userdata 与密钥的关系 | **无关**——重建后 userdata 哈希逐字节不变（`80e40103…`），因为根镜像签名是原始 Apple 的 |
| 显示栈 | 完整可用（`stage=10` 发布 + presenter attached/started + 客户端连通），**只等一个会画画的进程** |
| `brk #0` / `brk #1` | `__builtin_trap()` / `os_crash()` 的落点形态 |

---

## 7. 红线（这次踩了两次）

**绝对不要 `rm -rf out/dagu`，也不要删 `tree/build/verified-root-host/`。**
里面有 **owner 密钥对**（`owner.pem` / `owner-public.pem`，只生成一次、从不入库）、
`verified-root.dylib`、两份 policy 的 `verification.json`。删掉就必须重建整套，
而且**旧镜像全部不兼容**。需要刷缓存时只删具体的陈旧文件（如 `tree/.cache/xnu-work`）。

---

## 27. FBS +0xf744 之后：内核侧无法记录 XPC 服务名（本轮结论）

### 27.1 结论先说：内核里没有 `bootstrap_look_up`

在本版 XNU（`out/feeds/xnu-b7545ced`）里检索：

```
find . -name "*bootstrap*" -not -path "./tests/*" -not -path "./tools/*"
→ ./libsa/bootstrap.cpp        (引导器，非内核)
  ./osfmk/mach/bootstrap.h     (只有 bootstrap_port 的声明/文档)
  ./osfmk/man/bootstrap_*.html (文档)
```

`bootstrap_look_up`/`bootstrap_register` **只出现在 `tests/` 与 `tools/tests/` 的客户端代码里**，
没有内核实现：bootstrap 服务本身是 **launchd** 提供的用户态 MIG 服务，内核只持有那个
bootstrap port，**看不到服务名字符串**（名字在 MIG 消息体里，内核不解析）。

⇒ "在 `bsd/kern/bootstrap.c` 里埋点记录服务名"这条**不可行**（该文件在本版不存在）。
本轮**没有出镜像**，也不建议为它再造内核补丁。

### 27.2 可行的替代（按成本排序）

1. **launchd 侧**：`/var/log/com.apple.xpc.launchd/` 或 `launchctl print` 不可用时的
   `libxpc` 详细日志（`XPC_DEBUG`/`LIBXPC_DEBUG` 环境或 `xpc-log` 配置）。
2. **崩溃现场 `.ips`**：带 backtrace 与符号化帧，直接给出 FBS 调用栈与失败的服务名。
3. **在我们的离线集里用 selector 名反推**：需要解 chained fixup（数小时），上一轮已评估。

### 27.3 sheng 与 dagu 的配置差集（离线，`refs/UniXNU-sheng/board.toml`）

sheng 有而 dagu **没有**、且与"用户态服务/launchd 生态"直接相关的 boot-arg：

| 参数 | 作用（按名字判断） |
|---|---|
| `-apfs_shared_datavolume` | 以共享 Data 卷方式挂载，服务看到的数据卷与真机一致 |
| `disable-watchdogd=1` | 关掉 watchdog 触发链路 |
| `lite=1` | 精简服务集（少起后台服务） |
| `appsync=1` | AppSync 安装/校验路径 |
| `staged-apps=1` | 允许"分阶段安装"的应用可见 |
| `boot-ui-focus4=SpringBoard` | 让 SpringBoard 作为前置 UI 进程启动 |
| `exec-log=1` | 记录 exec 失败（能直接看到哪个二进制没起来） |
| `no-lc=1` | 关闭某类 launch constraint 检查 |
| `offline-apfs-load=1` | 离线加载 APFS 组件 |
| `pmgr=2` | PMGR 探测等级（sheng 的 PMGR shim 依赖） |

dagu 目前只有存储/显示相关的一小组（`native-ufs-root`、`offline-legacy-*`、`vsync` 等）。

**判断**：FBS 的 trap 是"服务拿不到"，而 dagu **既没有 `-apfs_shared_datavolume`，也没有
`lite/appsync/staged-apps/no-lc` 这一组"用户态生态"开关**；这是与 sheng 最可疑的差集，
优先按 sheng 的组合逐项加回（先 `-apfs_shared_datavolume` + `exec-log=1`，用后者确认某个二进制是否 exec 失败）。

### 27.4 逐个核对 sheng 的用户态开关（是否加进 dagu）

在 `out/feeds/xnu-b7545ced`（内核源码）里**一个都搜不到**——它们要么是用户态读的，
要么由 sheng 自己的探针/patch 消费：

| 参数 | 谁消费（实际检索结果） | 我们是否有配套 | 本轮决定 |
|---|---|---|---|
| `-apfs_shared_datavolume` | 内核里的 APFS kext（不在 XNU 源码树） | 不需要额外代码 | **加** |
| `disable-watchdogd=1` | sheng `package/BootWatchdogPolicy.c` + `check-boot-watchdog-policy.py` | 无（我们没有该探针） | 不加 |
| `lite=1` | 同上（`BootWatchdogPolicy.c`/`check-boot-monitor-isolation.py`） | 无 | 不加 |
| `appsync=1` | sheng `patches/xnu/sheng-appsync-runtime.patch` | 无（该内核补丁未移植） | 不加 |
| `staged-apps=1` | sheng `zzzz-sheng-ipados27-bringup.patch` + `BootLog.c` | 无 | 不加 |
| `boot-ui-focus4=SpringBoard` | sheng `BootProcessProbe.c` | 无 | 不加 |
| `exec-log=1` | sheng 侧无命中；XNU 源码无命中 | 无（用户态，不确定谁读） | 不加 |
| `no-lc=1` | sheng 侧无命中；XNU 源码无命中 | 无 | 不加 |
| `offline-apfs-load=1` | sheng 侧无命中；XNU 源码无命中 | 无 | 不加 |
| `pmgr=2` | sheng `build-sheng-payload.py` / `build-sheng-platform-power.py` | 无（dagu 用 `build-sheng-platform-power-dagu.py` 的路径，参数名不同） | 不加 |

只把 `-apfs_shared_datavolume` 加进 kernel_args（其余缺配套，按"要么一起补要么不加"的原则跳过）。
纯 boot-arg 变更，**内核未重编**（kernel sha 不变）。
## 8. 2026-11-20 追加：`-apfs_shared_datavolume` 实测无效

按"sheng 的配置差集"补了 `-apfs_shared_datavolume`（18 个 kernel_args），真机结果**无变化**：

```
进程 99   SpringBoard 崩 4 次   mediaserverd 崩 1 次
DAGU-BRK: pc=0x1b47cc744 srbase=0x1953fc000   ← 仍崩在同一处
```

日志里也没有任何 `shared data volume` 相关新行。

**同时确认了一条重要事实**：sheng 那批用户态参数（`disable-watchdogd` / `lite` / `appsync` /
`staged-apps` / `boot-ui-focus4` / `pmgr` 等）**在内核源码里一个都搜不到** —— 消费它们的全是
sheng 自己的板级探针与内核补丁。**离开 sheng 的补丁，这些参数就是死字符串**，不能靠"抄参数"
复现它的行为。

**另一条被证伪的路**：`bsd/kern/bootstrap.c` **不存在**。bootstrap 是 launchd 的**用户态 MIG
服务**，内核只持端口、**看不到服务名**（名字在 MIG 消息体里，内核不解析）。所以"在内核里打服务名"
不可行。

至此低成本手段已穷尽，只剩两条：取 `.ips`，或解 `LC_DYLD_CHAINED_FIXUPS`。

### 28. 取 `.ips` 与解 fixups 的进展（本轮）

**A. 崩溃报告落盘路径（已确认）**

`/System/Library/CoreServices/ReportCrash`（OS 卷）里的字符串：

```
/var/mobile/Library/Logs/CrashReporter/MemoryGraph_%@_%@-%s
/var/root/Library/Logs/tailspin
```

⇒ 崩溃报告目录是 **`/private/var/mobile/Library/Logs/CrashReporter/`**（`/var` → `/private/var`）。
我们的 Data 卷可写、ReportCrash 在跑，所以**理论上会落盘**；`.ips` 的写入还受
`OSAnalytics` 的 `skipReports`/数据保护判断影响，但普通进程崩溃默认写盘。

取出方案（按成本）：

1. **TWRP `dd` `unixnu` 分区 → 传到 Mac → macOS 挂 APFS**：可行（`unixnu` 是裸 APFS 分区；
   `hdiutil attach -imagekey diskimage-class=CRawDiskImage <img>` 或用 `diskutil` 逐分区挂），
   代价是 8 GB 传输。
2. **内核侧复制**（最优雅）：我们已经能读 UFS（`ShengUfs`）并写 BootLog 槽；
   在 late probe 之后加一步 `vn_open`/`read` 把 `*.ips` 读进内存再写进日志窗，
   代价是一条新补丁 + 一次内核构建。

**B. chained fixups：找到数据位置，尚未解码**

主缓存头里**没有** `LC_DYLD_CHAINED_FIXUPS`（split cache 常态）。真正的 fixups 在：

```
dyld_shared_cache_arm64.33.dylddata  (226 MB)
dyld_shared_cache_arm64.51.dylddata  (118 MB)
dyld_shared_cache_arm64.34.dyldlinkedit
dyld_shared_cache_arm64.52.dyldlinkedit
```

下一步：在 `.dylddata` 里按 `dyld_chained_fixups_header`（`fixups_version` 起始）定位 imports/symbols，
再沿 `.09` 子缓存的 chain 走到 `0x19fcd82e8` / `0x19fcd7f04` 两个槽，取 bind ordinal → 符号名。

### 29. DAGU-IPS 编译通过（可刷）

按 lead 的指引，把调用改成 vfs 层的真实形态（源码核对：`bsd/vfs/vfs_vnops.c:1137` 用
`VNOP_READ(vp, uio, ioflag, ctx)`，`bsd/vfs/vfs_syscalls.c:10303` 用
`VNOP_READDIR(vp, uio, 0, eofflag, numdirent, ctxp)`），include 用 `<sys/vnode_if.h>`。
静态缓冲（8 KB 目录 + 16 KB 文件头）替代 kalloc；`exit_with_reason` 的 `WIFSIGNALED` 分支一次性调用。

```
KERNEL_RC=0  BOOT_RC=0
kernel/kernel.macho  c01eb1e98995b6f85d92e457b953ee1b6b602e253a5d6d714f7a0acfdcc89597
boot/boot.img        3f37d91a72c43fc17ae154dcc196f3718e7f04951f2400c57fa607bbfbb469f1
strings kernel.macho | grep -c DAGU-IPS = 7
```
## 9. 2026-11-20 结案：根因是设备树缺 `display-scale`

**结论**：SpringBoard 与 mediaserverd 的 `sig=5` 全部来自一件事——
`FBSDisplayMode.preferredScale` 来自 MobileGestalt 的 main-screen-scale，
而 MobileGestalt 读 **`/chosen/display-scale`**。我们从没写过这个属性，
于是 scale=0，点尺寸算成 `inf`，FBS 判定模式非法并断言。

**修法只有一个属变**：

```toml
[adt.chosen.u32]
"display-scale" = 2        # 1600×2560 像素 → 800×1280 点
```

**真机结果**（同一张镜像）：

| 指标 | 修之前 | 修之后 |
|---|---|---|
| SpringBoard 崩溃 | 14 次 | **0** |
| mediaserverd 崩溃 | 8 次 | **0** |
| `DAGU-BRK` / `DAGU-STK` | 6 / 1 | **0 / 0** |
| 进程数 | 99~107 | **133** |

旁证：同项目的 **nx769j / dby-w09 / e5** 三块板是同一结论，说明这是这类移植的通用坑。

### 断言原文怎么拿到的

靠 `DAGU-STK`（在 `exit_with_reason` 里 `copyin` 用户栈、只打印 ≥8 字符的可打印串）：

```
DAGU-STK: 0x141d33891+0  FBSDisplayMode cannot be configured as requested :
        <FBSDisplayMode: 0x141d2d5f0; infxinf@0x (1600x2560/0) 60Hz sRGB SDR>
```

`infxinf@0x (1600x2560/0)` 直接指出 scale=0。**没有这一步，只会知道"FBS 里某处 brk"。**

### 后续：swap 通了，但屏幕仍是文字控制台

| 阶段 | 结果 |
|---|---|
| `verify_swap failed` | 506 次 → **0** |
| `DAGU-SWAP` | `validate=N accepted=1 reason=0` |
| surface 7 个访问器 | w=1600 h=2560 fmt=`0x42475241`(BGRA) stride=6400 alloc=16384000 |
| `_descriptor` | 从 0 修成 `IODeviceMemory::withRange(phys,16384000)`，才让 `memlen` 非 0 |
| **屏幕** | ❌ **仍是内核文字控制台** |

原因：surface 描述的是**扫描输出缓冲本身**，所以 transfer 是 framebuffer→framebuffer
（自己传给自己）。官方文档的正解是 **`IOSurfaceRoot` 工厂创建默认 surface**，
并校验其 backing memory 与 geometry。

**21H461 的硬约束**：kernelcache 里 C++ 修饰名全为 0
（`__ZN25IOMobileFramebufferLegacy`、`__ZN9IOSurface`、`__ZNK9IOSurface`、`__ZN13IOSurfaceRoot` 计数皆 0），
参考板靠 24A446 集合的 per-kext symtab 取地址，我们没有这份表 ⇒ **IOSurface 方法只能靠内容定位重建**
（和 `IOMobileFramebufferLegacy` 的 180 方法同一套办法）。

**下一步顺序**（官方 `porting/display.md` Step 2.3 要求）：

1. **先做"已知帧到屏"**：往 `bootMapping` 写一个已知图案，屏幕变了 ⇒ 写通路正常，只差源；
   没变 ⇒ 写通路本身有问题，优先查它（比 IOSurface 内省便宜一个数量级）。
2. 再做 IOSurface 内省（定位 getters + 工厂），让 7 个访问器描述**合成器的真实 surface**。

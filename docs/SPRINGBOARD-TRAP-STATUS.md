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

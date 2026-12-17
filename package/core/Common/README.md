# package/core/Common — Layer 0 公共底座（类型 / 调试 / MMIO / 初始化 / HWMonitor / FAT32）

`package/` 是四层目录 `package/{core,soc,drivers,_NO_USE}`。本目录是 **Layer 0**：全仓唯一的
公共规范件与基础设施，只依赖内核，不依赖任何其它包；上层（`soc/Qcom` = L1 → `core/Board` = L2、
`core/SysHook` = L0.5、`drivers/*` = L3）只读这里的公共 API。

产出归档 `{tree}/build/dagu/libCommon.a`（14 个对象），构建描述在
`package/core/Common/build.mk`，由 `scripts/dagu/dagu.mk` 经 `scripts/dagu/module.mk`
生成规则。

## 目录

| 路径 | 内容 | 归档内对象 |
|---|---|---|
| `types.h` | 宽度类型真源（全仓唯一一份） | —（头文件） |
| `debug/` | DebugUtil v2、Trace Ring v2、`log.*`/`trace.*` 控制台、`DaguCmdRegistry` | `DebugUtil.o` `DebugTrace.o` `DebugConsole.o` `DaguCmdRegistry.o` |
| `mmio/` | 物理寄存器窗口 → 类型化访问的唯一入口 | `DaguMmio.o` |
| `init/` | 7 级显式启动表 `DaguInitTable` | `DaguInitTable.o` |
| `hwmonitor/` | HWMonitor v3 节点中心（`core/` `export/` `providers/` `hud/` + host 侧 `diagd/`） | 7 个（见下） |
| `fs/` | 只读 FAT32 与固件文件查找 | `DaguFatFs.o` |
| `bootlog/` | 持久化内核日志 writer | **不在本归档**：随 UFS 驱动编进 `libUfsDisk.a`，见 [`bootlog/README.md`](bootlog/README.md) |
| `build.mk` | 本模块构建描述 + 归档门禁参数 | — |

`gate/macho_gate.py` 已不在本目录：Mach-O 门禁统一到 `scripts/dagu/macho_gate.py`，由
`scripts/dagu/dagu-cc.py` 加载，对每个对象做 `__mod_init_func` 槽位/静态构造器检查，对归档做
导出清单、符号冲突与禁用导入检查。

## types.h

`types.h`（即 `package/core/Common/types.h`）是项目公共基础类型：

- `UINT8/UINT16/UINT32/UINT64`、`INT8..INT64`、`UINTN/INTN`
- `BOOL`、`VOID`、`CHAR8`
- `BYTES`、`OFFSET`、`ADDRESS`、`UINTPTR`
- `NANOS/MICROS/MILLIS/FREQ_HZ`
- `BIT()/BIT64()`、`MASK()/MASK64()`、`ARRAY_SIZE()`、`AlignUp/Down`、`KiB/MiB/GiB`
- 可选开关：`SYS_NO_BOOL`（跳过 BOOL）、`SYS_NO_TIME_TYPES`（跳过 NANOS 等）、
  `SYS_NO_FLOAT`、`SYS_HAVE_EFI_BASE_TYPES`（与 EDK2 共存）
- 不提供通用名 `SIZE_4KB/SIZE_16KB/...`，需要时在各自模块里用带前缀的常量，避免和内核/IOKit 冲突

**新写的驱动模块一律使用这些类型名**；内核 glue 若与 IOKit/XNU 头冲突，可局部保留 `uint*_t` 并注明原因。
`build.mk` 里的 `PROBE_TYPES := cxx,c` 会让构建先跑一次 `dagu-cc.py probe-types`，确认 C 与 C++
两种包含顺序都能解析到这一份 `types.h`。

## debug/ — DebugUtil v2 + Trace Ring v2 + 命令族注册表

`package/core/Common/debug/` 的文件职责分开：

| 文件 | 作用 |
|---|---|
| `DebugTags.def` | **模块与子模块的唯一真源**（X-Macro 清单） |
| `TraceEvents.def` | **Trace 事件编号的唯一真源**（X-Macro 清单，内核与 host 解码器共用） |
| `DebugUtil.h` | 类型、枚举、`eff` 表、`LOG_*` 宏、`DebugUtil` 类声明 |
| `DebugUtil.cpp` | 掩码表、boot-arg、格式化输出、元数据表 |
| `DebugConsole.cpp` | 运行期热控命令解析器（`log.*` + `trace.*`），与 USB 完全解耦 |
| `DebugTrace.h/.cpp` | 轻量无锁 Trace Ring v2（4096 槽 × 40 B = 160 KiB 静态 BSS，见下节） |
| `DaguCmdRegistry.h/.cpp` | 控制台**命令族**注册表：`dagu_cmd_register()` / `dagu_cmd_dispatch()` |

`DaguCmdRegistry` 取代了 `package/drivers/Usb/DaguUsbCdc.cpp` 里原先硬编码的 weak-import 派发链：
`core/Board/DaguBoardCmds.cpp` 把每个子系统的命令族（`log.` `trace.` `sensor.` `hwmon.` `cpu.`
`battery.` …）注册进来，`DaguUsbCdc.cpp` 只调一次 `dagu_cmd_dispatch()`。前缀匹配规则（最长前缀
优先、逗号分隔多 token、`.` 结尾为前缀匹配否则整词匹配、匹配到但返回 FALSE 继续下钻、最后走
fallback 匹配器）、固定 `DAGU_CMD_MAX_FAMILIES = 32` 容量、0 堆分配、0 静态构造器，全部写在
`DaguCmdRegistry.h` 头注释里。

### 模块与子模块：只改 `DebugTags.def`

```c
MODULE_TAG(TAG_GPU, "GPU", "gpu")          /* 枚举名, 日志打印名, boot-arg/USB 短名 */
    MODULE_SUB(GPU_INIT,  "init",  0)      /* 子模块枚举, 子模块打印名, 位号 0..63 */
    MODULE_SUB(GPU_SMMU,  "smmu",  9)
MODULE_TAG_END()
```

每个模块的子模块位号**独立从 0 起编**，最多 64 个（bit 0..63）。改这一个文件，
模块枚举、名称表、boot-arg 拼接、USB 串口 `log.list/log.status/log.level` 全部自动同步。
模块与子模块在编译期强绑定：`LOG_INFO(TAG_GPU, DISP_GOP, ...)` 直接编译报错。

### 默认全静默：`eff[MODULE_MAX][LVL_COUNT]` 5 行全 0

热路径只读一张二维生效掩码表 `DebugUtil::eff[mod][lvl]`，**默认全 0**（全静默）。
`eff[mod][lvl]` 的 bit *k* == 1 表示该模块第 *k* 号子模块在该级别允许打印。
要看到日志必须由模块自己打开——不存在"全局默认级别"这种东西。

两个概念不要混：

- `LevelIdx`（`LVL_V/D/I/W/E`，0..4）是数组**行号**，一次定位一个级别；
- `LevelMask`（`MASK_V/D/I/W/E`，`1<<0..1<<4`）是**位掩码**，用来按位或组合多个级别，
  传给 `SetMasks` / `ApplyBootArgs`。

### 模块自配置 + `ApplyBootArgs`

每个模块在自己的初始化里设默认值，再让 boot-arg 逐个级别覆盖：

```cpp
DebugUtil::SetMasks(TAG_USB, MASK_I | MASK_W | MASK_E, MASK_SUB_ALL);  // 默认 I|W|E
DebugUtil::ApplyBootArgs(TAG_USB, MASK_ALL);   // 检测 dagu-log-usb-{v,d,i,w,e}
```

boot-arg 名一律**小写**：`dagu-log-<模块短名>-<v|d|i|w|e>`，值是该级别下的
64-bit 子模块掩码，缺省（不存在该参数）就不覆写。值走 `PE_parse_boot_argn()` 的
**数字**分支，只认十进制与 `0x` 十六进制；全部子模块写 `0xffffffffffffffff`
（`=all` 只存在于串口 `log.level` 命令，boot-arg 不认）。例如
`dagu-log-gpu-d=0x3` 让 GPU 的 bit0/bit1 在 DEBUG 级别打印；
`dagu-log-usb-e=0xffffffffffffffff` 打开 USB 全部子模块的 ERROR。

级别单设 / 读回：

```cpp
DebugUtil::SetMask(TAG_GPU, LVL_D, DEBUGUTIL_SUB_BIT(GPU_SMMU) | DEBUGUTIL_SUB_BIT(GPU_IO));
UINT64 m = DebugUtil::GetMask(TAG_GPU, LVL_D);
```

### 日常打印

```cpp
#include "debug/DebugUtil.h"

LOG_INFO(TAG_GPU, GPU_SMMU, "map iova=0x%llx\n", iova);
LOG_DEBUG(TAG_DISPLAY, DISP_SWAP, "swap seq=%u\n", seq);
LOG_WARN(TAG_USB, USB_CDC, "ack timeout\n");

// 必打日志：不受 mask / enable 控制，始终输出
LOG_ALWAYS(TAG_CORE, CORE_INIT, "enter desktop\n");
```

- 宏**强制携带模块与子模块**（无旧版 `LOG_S_*`，也没有只带模块的两参形式）；
- 输出格式：`[I GPU::smmu] file:line func() ...`（`LOG_ALWAYS` 的级别位是 `A`）；
- 热路径门控在 `-O2` 下折成「取 `eff` 地址（`adrp`+`ldr`）+ 一条 `tbnz`」，
  模块与级别都是编译期常量，运行期没有比较和分支树。

### 全局开关与两块输出通道

- `DebugUtil::Enable(false)` 把 `eff` 整体清零（`LOG_ALWAYS` 不受影响），
  `Enable(true)` 从内部 `saved_` 完整恢复；
- 受控日志走 `DebugUtil::LogPrint()`，`LOG_ALWAYS` 也走它。通道由
  `dagu-video-console` 决定：屏幕控制台开启时 `kprintf()`（屏幕 + msgbuf），
  关闭或进桌面后加 `bsd_log_lock(oslog_is_safe())` 直接写 msgbuf，**不关中断**。

### `DebugConsole` 串口命令

`DebugUtil::HandleCommand(line, out, ctx)` 用 `OutFn` 回调写回文本，不依赖任何 USB 头文件；
接管 `log.*` 与 `trace.*`，其它命令返回 `false` 交回调用方。零 libc 字符串依赖，host 侧也能直接编译。

```text
log.level <module> <v|d|i|w|e> <hex64|all|none>
log.status [module]        # enabled/screen + 每个模块 v/d/i/w/e 五行掩码
log.list <module>          # 该模块的子模块位号与名字
log.enable <0|1>           # 全局总开关
log.screen <0|1>           # 内核屏幕控制台（联动 dagu_video_console_active）
log.help
```

另有 `trace.on/off/clear/status/dump/help`（见下节 Trace Ring），与 `log.*` 共用同一入口；
不认识的前缀仍返回 `false` 交回调用方，`log` / `log.on` / `log.off` 原样交给 USB。

模块名接受短名或打印名，都不区分大小写（`gpu` / `GPU`）。

### `DebugTrace` Trace Ring v2（机读事件流）

`LOG_*` 是"人读的文本日志"，`DebugTrace` 是"机读的固定宽度事件流"——同样是默认关闭、
零堆分配、零锁，但它记录的是**带时间戳的结构化事件**，适合事后数时序（谁先谁后、耗时多少）。

- 容量固定 `kTraceCapacity = 4096` 槽，每槽 `TraceEvent` **40 B**（`sizeof` 与 `seq`/`phase`/`cpu`
  等字段偏移都由 `static_assert` 锁死，是 host 解码器的硬契约），`alignas(64)` 隔开多核写者，
  合计 **160 KiB BSS**，零堆分配；
- 记录：`__atomic_add_fetch` 分配 `seq` → 槽 `seq` 置 0 作废旧内容 → 写字段 → `RELEASE` 发布
  （`seq` 是结构最后一个字，偏移 +36）。读侧 `seq` 双校验，宁可丢条目也**不会输出半个事件**；
- 关闭时热路径只有一次 relaxed 读（`IsEnabled()`），打开时多一次原子自增；
- 计数器：`GetTotalCount()`（环内保留）、`GetTotalRecorded()`（累计）、`GetLostCount()`（被覆盖）、
  `GetDroppedCount()`（序号回绕丢弃，正常恒 0）；
- 时钟：aarch64 读 `cntvct_el0`（`cntfrq_el0` 换算微秒，EL1 始终可读，不需要 boot-arg）；
  `DEBUGUTIL_HOSTED` 用 `std::chrono::steady_clock` 纳秒。

打点（强类型：`Sub` 必须属于 `Mod`，`Event` 必须来自 `TraceEvents.def`，写错直接编译报错）：

```cpp
#include "debug/DebugTrace.h"

TRACE_MARK(TAG_GPU, GPU_IRQ, TraceEv_GPU_IRQ_FenceRetire, seq);     // 瞬时点，dur=0
TRACE_MARK_PID(TAG_GPU, GPU_CLIENT, ev, pid, arg);                 // 带显式 pid
TRACE_SPAN_BEGIN(t0);                                              // 计时开始（关闭时 t0 == 0）
... 被测代码 ...
TRACE_SPAN_END(t0, TAG_GPU, GPU_BO, TraceEv_GPU_BO_WalkPages, pages); // 带耗时打点，dur=微秒
TRACE_COUNTER(TAG_GPU, GPU_CP, ev, count);                         // 计数值
```

事件编号只在**子模块内**唯一，跨模块唯一的是 `(module, sub, eventId)` 三元组；号段划分
（`0x00` 客户端/入口、`0x10` 资源与映射、`0x20` 地址空间/TLB、`0x30` 提交与队列、`0x40` 中断与错误）
和"已发布编号永不复用"的规则写在 `TraceEvents.def` 头注释里。`arg0` 放地址/计数/返回值。
没有 `TRACE_SPAN_BEGIN` 时 `TRACE_SPAN_END` 不会产生虚假耗时（关闭时 `t0 == 0` 直接跳过）。

串口热控（`DebugUtil::HandleCommand` 与 `log.*` 并列，同一个 `OutFn`）：

```text
trace.on                   # 打开打点
trace.off                  # 关闭（保留已记录内容，便于 panic 后先 off 再 dump）
trace.clear                # 清空环与全部计数（请在 off 之后调用）
trace.status               # v / enabled / cap / count / total / lost / dropped / freq
trace.dump [N]             # v1 人读格式，最近 N 条（默认 64，上限 4096）
trace.dump <firstSeq> <count>   # v2 定宽分页，供 host 侧 _work/tools/forensics/dagu-trace.py 解码
trace.help
```

`trace.dump` 输出：

```text
[trace] enabled=1 cap=4096 count=512 shown=64
#448 +0us GPU::trace ev=17 dur=0us arg=0xfffffff0
#449 +3us GPU::trace ev=18 dur=812us arg=0x1
```

头里 `count` 是环内保留条数（封顶 4096），每条 `+<us>` 是相对本次 dump 第一条的偏移；
`<MOD>::<sub>` 经 `DebugUtil::GetModuleMeta` 解析，越界显示 `?`。

`trace.dump <firstSeq> <count>` 走定宽分页：头行
`[trace] page v=2 cap=4096 freq=<hz> first=<seq> n=<计划条数> total=… lost=… dropped=…`，
每条 `E <seq> <ticks> <dur> <mod> <sub> <ev> <phase> <pid> <tid> <cpu> <flags> <arg0>`
（86 B/行，上限 `kTracePageMax = 160` 条/页），尾行 `[trace] end n=<实打条数> crc=0x…`
（CRC16-CCITT 覆盖全部 `E` 行）。分页脚本按 `next = first + n` 往后走，`n = 0` 即到环尾。

标准取证流程：`trace.on` → 复现问题 → `trace.dump 256`（或分页 dump）→ host 侧解码。
因为是环形覆盖，崩溃前最后 4096 个事件一定还在，不需要事先知道要看什么。

### Release `#if` 裁剪

`DEBUGUTIL_RELEASE`，或"既非 `DEBUG` 也非 `DEVELOPMENT` 也非 `DEBUGUTIL_HOSTED`"时，
`DAGU_COMPILE_LOG_V` / `DAGU_COMPILE_LOG_D` 自动为 0，
`LOG_VERBOSE` / `LOG_DEBUG` 变成空语句——**连同格式串一起消失**，不只是运行期跳过。
需要时可用 `-DDAGU_COMPILE_LOG_V=1` 单独打开。

断点用 `DebugUtil::spin(enable, "tag")`，不要各写 `while(1)`；
取证用 `DebugUtil::panic_now("tag")`（裸 panic，不做预 flush）。
`#if defined(DEBUGUTIL_HOSTED)` 时输出走 `vfprintf(stderr, ...)`，可以在 Mac 上直接跑。

## mmio/ — 寄存器窗口的唯一入口

`mmio/DaguMmio.{h,cpp}` 把"物理窗口 → 类型化 32/64 位访问"收敛成一处：`DaguMmioWindow` 带
`va/bytes/flags`，默认缓存模式是 **cache-inhibit**（`DAGU_MMIO_CACHE_INHIBIT == 0`，所以忘了设
`flags` 的调用者拿到的是安全的那一档），每次访问都做窗口内边界与对齐检查（越界读返回 0、越界写
被丢弃，绝不落到隔壁驱动的寄存器块），写后默认整屏障。批量访问用 `daguMmioWr32Raw` 等 Raw 变体，
只在整批末尾补一次 `daguMmioBarrierFull()`。`daguMmioMapOnce()` 是三态幂等映射
（UNMAPPED/MAPPING/READY），`daguMmioAccessOk()` 用来区分"寄存器就是 0"与"这次访问被拒"。

共享寄存器的"唯一写者"约束不在这里实现，而是各 SoC 权威模块（`package/soc/Qcom/`）自己保证；
本单元只保证访问本身不会越界、不会读到 stale 数据。

## init/ — 7 级显式启动表

`init/DaguInitTable.{h,cpp}` 是 Layer 0 的确定性启动清单，取代原先散落在无关驱动里的 probe 链
（例如 `package/drivers/Display/DaguDisplayGlue.cpp`）。级别固定 7 档：

```text
L0_CORE  DebugUtil / hw_mon_init            L4_PERIPHERALS  Backlight USB Touch Buttons Sensors Audio Charging BT Wi-Fi Power
L1_SOC   RPMh/SPMI/Clk/TLMM/SMMU Adopt/SCM  L5_POST_PERIPH  display preModLoad/postModLoad
L2_STORAGE 存储先于 GPU 与一切吃盘的消费者   L6_LATE_GPU     dagu_gpu_late_start（在所有 preModLoad 之后）
L3_EARLY_SERVICES  Video / KeyStore
```

固定 `.bss` 表（`DAGU_INIT_MAX_ENTRIES = 64`）+ 1 字节 TAS 自旋锁（`IOWorkLoop` 还不存在时也能用），
0 IOKit、0 堆分配、0 静态构造器；锁在调用任何 hook 之前释放，所以 hook 里可以再注册或查询；
条目按 `(level, priority, reg_order)` 严格排序，每条最多执行一次。对外是 `dagu_init_register()`
（单条）与 `dagu_init_register_table()`（表），`package/core/Board/DaguBoardInit.cpp` 是主要使用者。

## fs/ — 只读 FAT32

`fs/DaguFatFs.c`（plain C）提供只读 FAT32 挂载与按路径取块：`dagu_fat_mount(&vol, read_blocks, ctx)`
+ 遍历/查找 API，块大小固定 `DAGU_FAT_BLOCK_BYTES = 4096`，读取回调由调用方注入（固件分区、
RAM disk 都能喂）。`fs/DaguFirmware.h` 是固件文件查找的窄接口。对内核只导出一个
`dagu_fat_mount`。

## hwmonitor/ — HWMonitor v3 节点中心

跨模块**状态观测与数据交换**的唯一通道（驱动自治 + 值槽 SeqLock，禁止跨包 `weak_import` 偷读）。
`HWMonitor.h` 的三层与三条硬约束写在头注释里，摘要：

| 子目录 | 内容 |
|---|---|
| `core/` | `HwMonRegistry`（定长无堆槽表 + 句柄 + 每槽 SeqLock/generation）、`KlogRing`（多实例日志游标）、`HwMonLogHub`（可插拔日志源）、`HwMonText.h` |
| `export/` | `HwMonSysctl`（`kern.hw_mon_{list,read,write,mask,log}`）+ `HwMonConsole`（`hwmon.list/read/logs/log/mask/write/help`） |
| `providers/` | 内建 `sys.*` / `cpu.*` / `mem.*` 节点 |
| `hud/` | `DaguHud` —— 消费者（屏幕 HUD），不是核心 |
| `diagd/` | **host 侧**取证守护进程（`dagu_diagd.mm` + 纯 C 核 `diagd_core.c` + host 单测），不进内核归档 |

用法两步：注册一次拿句柄，之后只发值。

```cpp
HwMonHandle h = hw_mon_register_value(&desc);   /* desc 里带 path/group/unit/level */
hw_mon_publish_u64(h, value);                  /* 每帧；无锁，读者零阻塞 */
```

节点级别 `HW_MON_LVL_BASIC`（默认 ON，0 也视为 BASIC）/ `DETAIL`（默认 OFF，靠 group 掩码打开）/
`DEBUG`；句柄 = 低 12 位槽号+1 | 高 20 位 generation，槽位复用后旧句柄永不误读。结构变更走
极低频表锁，发布与读取完全无锁，回调节点用 per-slot `inflight` 计数保证 unregister 不会在回调中途换人。
导出符号：`hw_mon_init`、`hw_mon_register_value`。

## bootlog/ — 持久化内核日志

`bootlog/BootLog.cpp` 把内核 `msgbuf` 持续写到 `unixnu` 分区最后 32 MiB 的保留窗口里，
使死机/panic/断电之后回 TWRP 仍能取出最后一段内核日志（本板无串口、无 panic pram 区，
这是唯一的持久化内核日志来源）。

- 窗口布局、写入/panic 两阶段逻辑、boot args、解码方式、`state` 取值与已知限制：
  见 [`bootlog/README.md`](bootlog/README.md)
- 构建：由 `scripts/dagu/dagu-ufs-disk.py` 作为**外部对象**编进 `libUfsDisk.a`
  （与 `package/drivers/UfsDisk/` 同归档，同一个 kext），**不是**本归档的成员
- 对 UFS 的依赖是 `package/drivers/UfsDisk/compat/UfsLogWindowBridge.cpp` 提供的
  `native_ufs_log_*` weak 符号
- XNU 侧钩子：`patches/xnu/dagu-log-kprintf-panic.patch`
- 取数与解码工具：`/Users/lihaisong/Desktop/work/unixnu/tools/pull-bootlog_v1.py`、`read-dagu-log.py`

## 约定

- 新文件头用 `#include "types.h"`，不要直接 `#include <cstdint>`；
- 日志一律走 `LOG_*`，不要再手写 `kprintf`（除极早期、DebugUtil 尚未可用时）；
- 新增日志先改 `DebugTags.def`，新增 Trace 事件先改 `TraceEvents.def`，不要在别处硬编码
  模块名、位号或事件号；
- 模块默认静默，自己 `SetMasks()` + `ApplyBootArgs()` 打开；
- 断点用 `DebugUtil::spin()`，不要各写 `while(1)`；
- 新文件只在 `build.mk` 的 `SRCS` 里加一行，**不要**为新增 TU 去改任何 Python 构建脚本；
- 本目录只放"所有模块都用得上"的东西；只有一两个模块用的工具放到那个模块自己的目录。

## 构建

```bash
# 单模块（默认 TREE 从 out/dagu/*/dagu/tree 自动探测；也可显式 TREE=<tree>）
make -f scripts/dagu/dagu.mk Common
make -f scripts/dagu/dagu.mk clean-Common
make -f scripts/dagu/dagu.mk list          # 看全仓模块 → 归档映射

# 产物
#   {tree}/build/dagu/libCommon.a          （14 个对象）
#   {tree}/build/dagu/obj/Common/*.o|*.d   （逐 TU 阶段目录，-MMD 头依赖也在那）
```

`package/core/Common/build.mk` 的关键字段：

| 字段 | 值 | 说明 |
|---|---|---|
| `PROBE_TYPES` | `cxx,c` | 先跑 `probe-types` 确认 `types.h` 在 C/C++ 两种顺序下都命中本目录 |
| `IQUOTES` | `. debug fs mmio` | `#include "debug/DebugUtil.h"` 与 `#include "types.h"` 都能直接写 |
| `INCS` | `debug fs hwmonitor init mmio` | 各子目录互为 include 根，不写 `../` |
| `SRCS` | 14 个 `.cpp/.c` | `debug/`×4、`mmio/`×1、`init/`×1、`hwmonitor/`×7、`fs/`×1 |
| `HWMON_FLAGS` | `-Wno-c99-designator` 等 | 只挂在 7 个 hwmonitor TU 上，其它 TU 保持内核严格告警集 |
| `EXPORTS` | `dagu_fat_mount dagu_init_register dagu_cmd_register hw_mon_init hw_mon_register_value` | 归档门禁校验的导出清单 |

每个 TU 用内核同一条 compile record 编译（`dagu-cc.py` 从
`build/xnu/ios-obj/.../*.o.json` 取命令），默认 `-Wall -Wextra -Werror -fno-exceptions -fno-rtti`，
并带 `--allow-slots 0`：**任何对象出现 `__mod_init_func` 槽或静态构造器都在归档门前失败**。
所以新增文件不需要改任何门禁脚本，改 `build.mk` 即可。

链接侧：`configs/dagu_defconfig` 的 `CONFIG_XNU_EXTRA_LD_ARCHIVES` 把它作为**第一个**
`-Wl,-force_load` 归档装进内核；它不再被任何组件归档 `ar x` 展开（`package/drivers/Adreno650/`
等只通过 `DEPS := Common` 表达构建顺序依赖）。同一静态库被两个归档同时吸收会立刻在链接期
以重复符号暴露——这是 `libCommon.a` / `libQcom.a` 的"唯一真源"绊线。

host 单测（不需要设备）：`debug/tests/`、`mmio/tests/`、`init/tests/`、`hwmonitor/tests/`、
`fs/tests/`、`hwmonitor/diagd/`，各自 `run-host-tests.sh`；`scripts/check-device.sh` 会自动发现
`package/**/run-host-tests.sh`（跳过 `package/_NO_USE/`）。

# package/core/Common — 公共规范件（类型 + 调试日志）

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

## DebugUtil（v2）

`package/core/Common/debug/` 是四个文件，职责分开：

| 文件 | 作用 |
|---|---|
| `DebugTags.def` | **模块与子模块的唯一真源**（X-Macro 清单） |
| `DebugUtil.h` | 类型、枚举、`eff` 表、`LOG_*` 宏、`DebugUtil` 类声明 |
| `DebugUtil.cpp` | 掩码表、boot-arg、格式化输出、元数据表 |
| `DebugConsole.cpp` | 运行期热控命令解析器（`log.*` + `trace.*`），与 USB 完全解耦 |
| `DebugTrace.h/.cpp` | 轻量无锁 Trace Ring（16 KiB 静态环形事件流，见下节） |

`scripts/dagu/dagu-common.py` 把三个 `.cpp` 分别编成 `DebugUtil.o`、`DebugConsole.o`
与 `DebugTrace.o`，再用 `xcrun ar rcs` 打成一个 `build/dagu-common/libDaguCommon.a`。
A650 组件展开该归档的**全部成员**并入 `libDaguA650Gmu.a`，再由 `libShengUfs.a`
载体进入内核——`package/core/Common` 以后新增文件不需要改 A650 脚本。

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

### `DebugTrace` Trace Ring（机读事件流）

`LOG_*` 是"人读的文本日志"，`DebugTrace` 是"机读的固定宽度事件流"——同样是默认关闭、
零堆分配、零锁，但它记录的是**带时间戳的结构化事件**，适合事后数时序（谁先谁后、耗时多少）。

- 容量固定 `kTraceCapacity = 512` 槽，每槽 `TraceEvent` **32 B**（`static_assert` 锁死），
  合计 **16 KiB BSS**，零堆分配；
- 关闭时热路径只有一次 relaxed 读（`IsEnabled()`），打开时多一次原子自增；
- 环形覆盖写：满了就盖最旧的，最近的事件永远在；读侧 `seq` 双校验，
  宁可丢条目也**不会输出半个事件**；
- 时间戳：aarch64 读 `cntvct_el0`（`cntfrq_el0` 换算微秒，EL1 始终可读，不需要 boot-arg）；
  `DEBUGUTIL_HOSTED` 用 `std::chrono::steady_clock` 纳秒。

打点（强类型：`Sub` 必须属于 `Mod`，写错子模块直接编译报错）：

```cpp
#include "debug/DebugTrace.h"

TRACE_MARK(TAG_GPU, GPU_TRACE, 0x11, fence);          // 纯打点，dur=0
TRACE_SPAN_BEGIN(t0);                                 // 计时开始（关闭时 t0 == 0）
... 被测代码 ...
TRACE_SPAN_END(t0, TAG_GPU, GPU_TRACE, 0x12, status); // 带耗时打点，dur=微秒
```

`eventId` 是调用点自定义编号（建议 0x10 起按子模块分段），`arg0` 放地址/计数/返回值。
没有 `TRACE_SPAN_BEGIN` 时 `TRACE_SPAN_END` 不会产生虚假耗时（关闭时 `t0 == 0` 直接跳过）。

串口热控（`DebugUtil::HandleCommand` 与 `log.*` 并列，同一个 `OutFn`）：

```text
trace.on                   # 打开打点
trace.off                  # 关闭（保留已记录内容，便于 panic 后先 off 再 dump）
trace.clear                # 清空环
trace.status               # enabled / cap / count
trace.dump [N]             # 打印最近 N 条（默认 64，上限 512）
trace.help
```

`trace.dump` 输出：

```text
[trace] enabled=1 cap=512 count=128 shown=64
#121 +0us GPU::trace ev=17 dur=0us arg=0xfffffff0
#122 +3us GPU::trace ev=18 dur=812us arg=0x1
```

头里 `count` 是环内保留条数（封顶 512），每条 `+<us>` 是相对本次 dump 第一条的偏移；
`<MOD>::<sub>` 经 `DebugUtil::GetModuleMeta` 解析，越界显示 `?`。

标准取证流程：`trace.on` → 复现问题 → `trace.dump 128`。因为是环形覆盖，
崩溃前最后 512 个事件一定还在，不需要事先知道要看什么。

### Release `#if` 裁剪

`DEBUGUTIL_RELEASE`，或"既非 `DEBUG` 也非 `DEVELOPMENT` 也非 `DEBUGUTIL_HOSTED`"时，
`DAGU_COMPILE_LOG_V` / `DAGU_COMPILE_LOG_D` 自动为 0，
`LOG_VERBOSE` / `LOG_DEBUG` 变成空语句——**连同格式串一起消失**，不只是运行期跳过。
需要时可用 `-DDAGU_COMPILE_LOG_V=1` 单独打开。

断点用 `DebugUtil::spin(enable, "tag")`，不要各写 `while(1)`；
取证用 `DebugUtil::panic_now("tag")`（裸 panic，不做预 flush）。
`#if defined(DEBUGUTIL_HOSTED)` 时输出走 `vfprintf(stderr, ...)`，可以在 Mac 上直接跑。

## 约定

- 新文件头用 `#include "types.h"`，不要直接 `#include <cstdint>`；
- 日志一律走 `LOG_*`，不要再手写 `kprintf`（除极早期、DebugUtil 尚未可用时）；
- 新增日志先改 `DebugTags.def`，不要在别处硬编码模块名或位号；
- 模块默认静默，自己 `SetMasks()` + `ApplyBootArgs()` 打开；
- 断点用 `DebugUtil::spin()`，不要各写 `while(1)`。


## 构建

```bash
# 由 board.toml 的 [kernel].archives 在 A650 之前调用
python3 scripts/dagu/dagu-common.py
# 产物：build/dagu-common/DebugUtil.o
#       build/dagu-common/DebugConsole.o
#       build/dagu-common/DebugTrace.o
#       build/dagu-common/libDaguCommon.a        （三个 .o 一起 ar rcs）
# 编译日志：build/dagu-common/{DebugUtil,DebugConsole,DebugTrace}-compile.log
```

三个 TU 用内核同一条 compile record 编译，所以 `-Wall -Wextra -Werror` 与
include 路径跟内核构建完全一致。

当前只有 A650 组件消费 `libDaguCommon.a`：A650 脚本会把归档**全部成员展开**
（`ar x`）并入 `libDaguA650Gmu.a`，再进 `libShengUfs.a` 载体；`package/core/Common`
以后新增文件不需要改 A650 脚本。其它模块需要时再显式链接。

## bootlog/ — 持久化内核日志

`bootlog/BootLog.cpp` 把内核 `msgbuf` 持续写到 `unixnu` 分区最后 32 MiB 的保留窗口里，
使死机/panic/断电之后回 TWRP 仍能取出最后一段内核日志（本板无串口、无 panic pram 区，
这是唯一的持久化内核日志来源）。

- 窗口布局、写入/panic 两阶段逻辑、boot args、解码方式、`state` 取值与已知限制：
  见 [`bootlog/README.md`](bootlog/README.md)
- 构建：由 `scripts/dagu/dagu-ufs-native.py` 编进 `libShengUfs.a`
- XNU 侧钩子：`patches/xnu/dagu-log-kprintf-panic.patch`
- 取数与解码工具：`/Users/lihaisong/Desktop/work/unixnu/tools/pull-bootlog_v1.py`、`read-dagu-log.py`

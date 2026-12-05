# package/common — 公共规范件（类型 + 调试日志）

## types.h

`types.h`（即 `package/common/types.h`）是项目公共基础类型：

- `UINT8/UINT16/UINT32/UINT64`、`INT8..INT64`、`UINTN/INTN`
- `BOOL`、`VOID`、`CHAR8`
- `BYTES`、`OFFSET`、`ADDRESS`、`UINTPTR`
- `NANOS/MICROS/MILLIS/FREQ_HZ`
- `BIT()/BIT64()`、`MASK()/MASK64()`、`ARRAY_SIZE()`、`AlignUp/Down`、`KiB/MiB/GiB`
- 可选开关：`SYS_NO_BOOL`（跳过 BOOL）、`SYS_NO_TIME_TYPES`（跳过 NANOS 等）、
  `SYS_NO_FLOAT`、`SYS_HAVE_EFI_BASE_TYPES`（与 EDK2 共存）
- 不提供通用名 `SIZE_4KB/SIZE_16KB/...`，需要时在各自模块里用带前缀的常量，避免和内核/IOKit 冲突

**新写的驱动模块一律使用这些类型名**；内核 glue 若与 IOKit/XNU 头冲突，可局部保留 `uint*_t` 并注明原因。

## DebugUtil

`DebugUtil.h/.cpp` 由独立脚本 `scripts/dagu/dagu-common.py` 编成
`build/dagu-common/libDaguCommon.a`；A650 组件展开该归档的全部成员并入
`libDaguA650Gmu.a`，再由 `libShengUfs.a` 载体进入内核。

用法：

```cpp
#include "DebugUtil/DebugUtil.h"

LOG_INFO(TAG_GPU, "gmu start, chip=0x%x\n", chip);
LOG_S_WARN(TAG_GPU, "hfi", "ack timeout\n");
DebugUtil::spin(1, "gmu-cold-start");   // 自旋断点（产品路径不要开）
```

- 日志掩码：`DebugUtil::SetLevel(TAG_GPU, MASK_ALL)` / `SetAll()`；
- 输出格式：`[I GPU::hfi] file:line func() ...`；
- `MASK_DEFAULT = I|W|E`。

## 约定

- 新文件头用 `#include "types.h"`，不要直接 `#include <cstdint>`；
- 日志一律走 `LOG_*`，不要再手写 `kprintf`（除极早期、DebugUtil 尚未可用时）；
- 断点用 `DebugUtil::spin()`，不要各写 `while(1)`。


## 构建

```bash
# 由 board.toml 的 [kernel].archives 在 A650 之前调用
python3 scripts/dagu/dagu-common.py
# 产物：build/dagu-common/DebugUtil.o、libDaguCommon.a
```

当前只有 A650 组件消费 `libDaguCommon.a`：A650 脚本会把归档**全部成员展开**
（`ar x`）并入 `libDaguA650Gmu.a`，再进 `libShengUfs.a` 载体；`package/common`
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

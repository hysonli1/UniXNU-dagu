# package/Gpu — GPU 设备集成层（重写版）

> 公共规范件在 `package/common/`（DebugUtil、README）与 `package/types.h`，与本目录无关。

类关系、目录与模块状态见 [`ARCHITECTURE.md`](ARCHITECTURE.md)。
设计文档在 `UniXNU-dagu/_work/modules/gpu/architecture.md`。

## 快速入口

| 目录 | 内容 |
|---|---|
| `include/` | 纯接口/结构体（`GpuIo/Power/Smmu/Memory/Gmu/Board/Service/Context/Device`） |
| `core/` | `GpuContext`（阶段机）、`GpuDevice`（组合根） |
| `board/a650/` | `A650Board`、`A650PlatformData` |
| `power/` | `A650Power`（接 kit `A650GmuPower`） |
| `smmu/ memory/ gmu/` | 待实现（M3/M4） |
| `service/ diag/` | IOKit 外壳、真机 trace |
| `tests/` | host 测试与 Mock |

## 规则

1. kit 不在本仓库，只读不复制：A650 是 soc feed 的 `kits/Sm8250Platform`（`out/feeds/*/kits/Sm8250Platform`，回退 `../../refs/dagu/UniXNU-sm8250-common/kits/Sm8250Platform`），`AdrenoFirmware`/`ArmSmmu4K` 在 UniXNU 的 `kits/`；
2. 不引入全局单例，所有 layer 通过 `GpuBoard`/`GpuContext` 注入；
3. `include/` 只放抽象；实现按模块目录；
4. 新代码在 M4 对等前不接入产品构建；
5. 诊断开关只经 `GpuTrace`，产品路径不 spin；
6. 每个里程碑先过 `tests/run-host-tests.sh` 再上真机。


## 类型约定（强制）

所有 `.h/.cpp`（含后续新增文件）统一使用 `package/common/types.h` 的别名：

| 用途 | 类型 |
|---|---|
| 定宽整数 | `UINT8/UINT16/UINT32/UINT64`、`INT8..INT64` |
| 布尔 / 无返回 / 字符 | `BOOL`、`VOID`、`CHAR8` |
| 长度 / 地址 | `BYTES`、`ADDRESS`、`UINTPTR`（仅指针↔整数转换） |
| 时间 | `NANOS/MICROS/MILLIS` |

例外（如与 kit/IOKit 函数指针签名冲突）必须在该处注释说明；不允许无说明地使用
`int/unsigned/void/bool/char/size_t`。

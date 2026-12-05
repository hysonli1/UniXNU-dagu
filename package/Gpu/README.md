# package/Gpu — GPU 设备集成层（A650）

> 公共规范件在 `package/common/`（DebugUtil、README）与 `package/types.h`，与本目录无关。

状态：**A6 达成**——`fl55` 出全彩 iPadOS 17.7.11 桌面（`backboardd`/`SpringBoard`/`WidgetRenderer_Default` 并发，0 崩溃 0 fault）。
架构与判据见 [`ARCHITECTURE.md`](ARCHITECTURE.md)；计划、验收阶梯、镜像谱系见 [`PLAN.md`](PLAN.md)。

| 目录 | 内容 |
|---|---|
| `include/` `board/a650/` `core/` | 纯接口；`A650Board`/`A650PlatformData`/`A650KernelIo`；`GpuDevice` 组合根（唯一启动序列） |
| `power/ smmu/ vm/ memory/ gmu/ cp/ ring/ submit/ irq/` | 各 layer 实现（中断仍轮询，见 `ARCHITECTURE.md` §11.2） |
| `zap/` `service/` | `A650Zap`（SCM PAS 13 + `CP_SET_SECURE_MODE(0)`）；IOKit 外壳：`A650AcceleratorService`、`AGXDeviceUserClient`、`A650BoArena`、ABI |
| `kernel/` `diag/` `firmware/` `tests/` | 唯一入口（BringUpService + Entry）；`DaguTrace`/取证表；GMU/SQE/ZAP 固件；host 测试 |

## 四条硬规则

1. kit 不在本仓库，只读不复制：A650 是 soc feed 的 `kits/Sm8250Platform`（`out/feeds/*/kits/Sm8250Platform`，回退 `../../refs/dagu/UniXNU-sm8250-common/kits/Sm8250Platform`），`AdrenoFirmware`/`ArmSmmu4K` 在 UniXNU 的 `kits/`；
2. 不引入全局单例，所有 layer 经 `GpuBoard` 注入；**发布给"之后才调用"一方的对象必须堆/静态**（栈对象曾致 `panic: far=0x1`，§7）；
3. `include/` 只放抽象，实现按模块目录；改动先过 `tests/run-host-tests.sh` 再上真机；
4. 诊断只经 `GpuTrace`（`dagu-gpu-diag` / `dagu-gpu-bp` / `dagu-gpu-verbose`），产品路径不 spin、不逐调用打印。

## 类型约定（强制）

所有 `.h/.cpp` 统一用 `package/common/types.h` 别名：定宽整数 `UINT8..UINT64`/`INT8..INT64`、布尔与无返回
`BOOL`/`VOID`、字符 `CHAR8`、长度/地址 `BYTES`/`ADDRESS`/`UINTPTR`（仅指针↔整数）、时间 `NANOS/MICROS/MILLIS`。
例外（如与 kit/IOKit 函数指针签名冲突）必须在该处注释说明；不允许无说明地使用 `int/unsigned/void/bool/char/size_t`。

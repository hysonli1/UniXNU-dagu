# package/drivers/Adreno650 — GPU 设备集成层（A650）

> 公共规范件在 `package/core/Common/`（`types.h`、`debug/` 日志底座、README），与本目录无关。

状态：**A6 达成**——`fl55` 出全彩 iPadOS 17.7.11 桌面（`backboardd`/`SpringBoard`/`WidgetRenderer_Default` 并发，0 崩溃 0 fault）。
架构与判据见 [`ARCHITECTURE.md`](ARCHITECTURE.md)；计划、验收阶梯、镜像谱系见 [`PLAN.md`](PLAN.md)。
`v115`/`v116` 起目录与架构基线是 **5 块**（`include/` `services/` `kernel/` `diag/` `tests/`，另 `docs/` `firmware/`），
GAP-22 Phase 2 每进程 SMMU + `CP_SMMU_TABLE_UPDATE(0x53)` 环内切表 + 方法 19/20/21 + `DebugTrace v2` 已真机验收
（`ARCHITECTURE.md` §0.1）。

| 目录 | 内容 |
|---|---|
| `include/` | 纯接口：`Gpu*.h` 抽象 + `A650Abi.h`/`A650Layout.h`/`A650Regs.h`/`A650SmmuRegs.h` 契约 |
| `services/`（含 `services/bo/`） | IOKit 外壳与用户可见协议：`A650Publish.cpp`、`A650UserClient.cpp`、`AGXDeviceUserClient`、`A650StatusPage.h`、`A650Retire.h`、`A650LogPolicy.h`；`bo/A650BoArena.*` + `bo/A650BoCache.*`（`v111` 拆成两个编译单元） |
| `kernel/` | 组合根 + 唯一入口：`GpuDevice.cpp`/`GpuPlatformData.cpp`/`DaguGpuEntry.cpp`/`DaguGpuBringUpService.cpp`；下分 `board/ smmu/ gmu/ cp/ irq/ zap/ memory/`（无 `bringup/`；`A650Power.*` 在 `board/`，原 `A650Vm` 接缝已并入 `smmu/A650Smmu`） |
| `diag/` `firmware/` `docs/` | `DaguTrace` 真机 trace + `A650Diag` 取证表；GMU/SQE/ZAP 固件；`docs/ioaccelerator-base-abi.json`（官方 ABI 基线快照） |
| `tests/` | host 测试（不需要设备）：`GpuMock.h` + `test_common.h` + 按域拆分的 `test_main/test_smmu/test_cp/test_bo/test_publish.cpp` + `run-host-tests.sh`；70 个用例、`-Wall -Wextra -Werror` 零警告，另有 kit HFI 启动表用例 `gmu_startup_host_test.c` |

## 四条硬规则

1. kit 不在本仓库，只读不复制：A650 是 soc feed 的 `kits/Sm8250Platform`（`out/feeds/*/kits/Sm8250Platform`，回退 `../../refs/dagu/UniXNU-sm8250-common/kits/Sm8250Platform`），`AdrenoFirmware`/`ArmSmmu4K` 在 UniXNU 的 `kits/`；
2. 不引入全局单例，所有 layer 经 `GpuBoard` 注入；**发布给"之后才调用"一方的对象必须堆/静态**（栈对象曾致 `panic: far=0x1`，§7）；
3. `include/` 只放抽象，实现按模块目录；改动先过 `tests/run-host-tests.sh` 再上真机；
4. 诊断只经 `GpuTrace`（`dagu-gpu-diag` / `dagu-gpu-bp` / `dagu-gpu-verbose`），产品路径不 spin、不逐调用打印。

## 类型约定（强制）

所有 `.h/.cpp` 统一用 `package/core/Common/types.h` 别名：定宽整数 `UINT8..UINT64`/`INT8..INT64`、布尔与无返回
`BOOL`/`VOID`、字符 `CHAR8`、长度/地址 `BYTES`/`ADDRESS`/`UINTPTR`（仅指针↔整数）、时间 `NANOS/MICROS/MILLIS`。
例外（如与 kit/IOKit 函数指针签名冲突）必须在该处注释说明；不允许无说明地使用 `int/unsigned/void/bool/char/size_t`。

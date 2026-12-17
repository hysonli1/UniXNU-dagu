# `package/drivers/Sensors/dagu/` —— 板级外挂物理传感器（按器件建子目录）

本目录的约定：**`dagu/` 下每一个外挂芯片一棵子树，目录名 = 器件/总线位置**，即
`package/drivers/Sensors/dagu/<chip>/`（如 `dagu/lsm6dso/`、`dagu/tcs3701/`）。这里放的是
「dagu 这块板子额外焊上去、AP 能直接摸到」的传感器；SoC 片上/PMIC 自带的东西归
`package/drivers/Sensors/qcom/`，合成出来的假传感器归 `package/drivers/Sensors/simulated/`，
统一上报面（回调合并、`sensor.*` 命令、HWMonitor 值槽）归 `package/drivers/Sensors/hub/`。

## 当前内容

暂无子目录。三个历史成员各有归口：

| 历史位置 | 现在在哪 | 原因 |
|---|---|---|
| `Sensors/dagu/DaguHall*` | `package/drivers/Sensors/qcom/hall/` | 霍尔是 SM8250 的 TLMM 裸 pad（GPIO 110/121），不是外挂芯片，归 SoC 侧更准确 |
| `Sensors/hub/DaguLidClamshell*` | `package/drivers/Sensors/qcom/hall/` | 它是霍尔采样的策略消费者，跟采集器放一起 |
| `Sensors/hub/DaguMotionCore.h`、`DaguSensorHid*` | `package/drivers/Sensors/simulated/motion/` | dagu 的 LSM6DSO 在 SLPI 后面，内核侧发布的是**合成**重力/朝向，不是真实器件数据 |
| 电池三件套（电量计采集器 / PMIC 充电镜像 / `IOPMPowerSource` 上报） | `package/drivers/Power/battery/` | 电池栈不属于传感器树，见 `package/drivers/Power/battery/` 与 `package/drivers/Power/charging/` |

## 新增一颗外挂芯片时的规则

1. **一个芯片一个子目录**，采集器（`Dagu<Chip>.cpp/.h`）与纯逻辑核（`Dagu<Chip>Core.h`）
   同目录。纯逻辑核必须 host 可编译：不允许 IOKit、不允许 MMIO 地址、不允许浮点。
2. **不自己建 IOKit 上报面**。样本结构加在 `package/drivers/Sensors/hub/DaguSensorTypes.h`
   （只允许尾部追加），由采集器填 `Dagu<Chip>Sample` 后推给 `DaguSensorHub`；上报
   （`sensor.*` 命令、HWMonitor 值槽 `sensor.hall.lid`/`sensor.hall.tablet`（BASIC）、
   `sensor.motion.orient`/`sensor.motion.reports`（DETAIL））由 hub 统一完成。
3. **共享硬件走 `package/soc/Qcom/` 单一权威实现**：I2C 走 `soc/Qcom/geni`、引脚走
   `soc/Qcom/pinctrl`、SPMI 走 `soc/Qcom/spmi`，本目录只写器件协议与解码，不新开寄存器映射
   （见 `_work/knowledge/soc-architecture-refactor.md`）。
4. **构建登记**：新 `.cpp` 加进 `package/drivers/Sensors/build.mk` 的 `SRCS`
   （相对 Sensors 模块根的路径，如 `dagu/tcs3701/DaguTcs3701.cpp`）。include 规则：
   `scripts/dagu/module.mk` 把**模块根**（`package/drivers/Sensors`）放进搜索路径，所以
   `#include "dagu/tcs3701/DaguTcs3701.h"` 这种带子目录的写法不需要改 `INCS`；但**裸文件名**
   （`#include "DaguTcs3701.h"`）只有把该子目录（这里是 `dagu/tcs3701`）登记进同一文件的
   `INCS` 才找得到 —— 不登记就是编译期 `file not found`。
5. **门禁**：`SRCS` 里的对象由 `scripts/dagu/module.mk` 以 `--allow-slots 0` 编译——任何
   `__mod_init_func` 槽或 `__GLOBAL__sub_I_*` 静态构造器都会在归档前被 `scripts/dagu/macho_gate.py`
   拒收；确实需要晚注册的对象只能放进 `STAGE_SRCS`（objcopy 剥 `__mod_init_func` 并把初始化器
   globalize，`DaguSensorHid.cpp` 就是这么收的），`FORBID_IMPORTS_PLAIN` 另外禁止普通对象
   引用 `OSMetaClass::preModLoad/postModLoad`。host 单测放 `package/drivers/Sensors/tests/`，
   并在 `tests/run-host-tests.sh` 里登记。
6. **日志**：只用 `DebugUtil` v2（`LOG_*(TAG_SENSOR, SENSOR_*, ...)`），禁止裸 `kprintf`；
   新子位先在 `package/core/Common/debug/DebugTags.def` 的 `TAG_SENSOR` 块里注册
   （现有 `SENSOR_HUB`/`SENSOR_HALL`/`SENSOR_FUEL`/`SENSOR_TEMP`/`SENSOR_SLPI`/`SENSOR_PMIC`/
   `SENSOR_MOTION`，位号 0..6，最多 64 个）。Trace 事件号另在
   `package/core/Common/debug/TraceEvents.def` 注册。

# `package/Sensors/dagu/` —— 板级外挂物理传感器（按器件建子目录）

本目录的约定：**`dagu/` 下每一个外挂芯片一棵子树，目录名 = 器件/总线位置**，即
`package/Sensors/dagu/<chip>/`（如 `dagu/lsm6dso/`、`dagu/tcs3701/`）。这里放的是
「dagu 这块板子额外焊上去、AP 能直接摸到」的传感器；SoC 片上/PMIC 自带的东西归
`package/Sensors/qcom/`，合成出来的假传感器归 `package/Sensors/simulated/`。

## 当前内容

暂无子目录。三个历史成员各有归口：

| 历史位置 | 现在在哪 | 原因 |
|---|---|---|
| `Sensors/dagu/DaguHall*` | `Sensors/qcom/hall/` | 霍尔是 SM8250 的 TLMM 裸 pad（GPIO 110/121），不是外挂芯片，归 SoC 侧更准确 |
| `Sensors/hub/DaguLidClamshell*` | `Sensors/qcom/hall/` | 它是霍尔采样的策略消费者，跟采集器放一起 |
| `Sensors/hub/DaguMotionCore.h`、`DaguSensorHid*` | `Sensors/simulated/motion/` | dagu 的 LSM6DSO 在 SLPI 后面，内核侧发布的是**合成**重力/朝向，不是真实器件数据 |
| 电池三件套（电量计采集器 / PMIC 充电镜像 / `IOPMPowerSource` 上报） | `package/Power/battery/` | 电池栈不属于传感器树，见 `package/Power/battery/` 与 `package/Power/charging/` |

## 新增一颗外挂芯片时的规则

1. **一个芯片一个子目录**，采集器（`Dagu<Chip>.cpp/.h`）与纯逻辑核（`Dagu<Chip>Core.h`）
   同目录。纯逻辑核必须 host 可编译：不允许 IOKit、不允许 MMIO 地址、不允许浮点。
2. **不自己建 IOKit 上报面**。样本结构加在 `hub/DaguSensorTypes.h`（只允许尾部追加），
   由采集器填 `Dagu<Chip>Sample` 后推给 `DaguSensorHub`；上报（`sensor.*` 命令、
   HWMonitor 值槽）由 hub 统一完成。
3. **共享硬件走 `package/_Qcom/` 单一权威实现**：I2C 走 `qcom/geni`、引脚走 `qcom/pinctrl`、
   SPMI 走 `qcom/spmi`，本目录只写器件协议与解码，不新开寄存器映射（见
   `_work/knowledge/soc-architecture-refactor.md`）。
4. **构建登记**：新 `.cpp` 加进 `scripts/dagu/dagu-sensors.py` 的 `PLAIN_SOURCES`
   （`("<子目录>", "<文件>.cpp")`），include 路径已覆盖 `package/Sensors/dagu` 的每一层
   —— 若新增更深的子目录，记得同步该脚本的 `includes`。
5. **门禁**：任何新对象都不得产生 `__mod_init_func` 槽或 `__GLOBAL__sub_I_*`；`dagu-sensors.py`
   会对每个 plain object 直接拒收。host 单测放 `package/Sensors/tests/`，并在
   `tests/run-host-tests.sh` 里登记。
6. **日志**：只用 `DebugUtil` v2（`LOG_*(TAG_SENSOR, SENSOR_*, ...)`），禁止裸 `kprintf`；
   新子位先在 `package/Common/DebugUtil/DebugTags.def` 注册。

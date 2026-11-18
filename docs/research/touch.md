# dagu 触控（Himax）接入调研

> 状态：**v1 完成**（2026-11-18）。范围：只做单点触控，不做手势/压力/手套。
> 取证：`UniXNU/components.toml`、`UniXNU/docs/porting/input.md`、`inputs/stock.fdt`。

## 0. 硬件事实（stock FDT，✅）

| 事实 | 值 |
|---|---|
| 驱动节点 | `himax_ts@0`；兼容串 `Phimax,hxcommon` |
| 属性 | `himax,irq-gpio`、`himax,rst-gpio`、`himax,panel-coords`、`himax,display-coords`、`himax,touch-game-param-config{1,2,3}` |
| 电源 | `touch_vddio_vreg`、`xiaomi_touch` / `Pxiaomi-touch` / `xiaomi-touch`（Xiaomi 自己的包装/参数节点） |
| 总线 | FDT 有 `i2c@880000`…`i2c@a80000`（GENI SE 组）与 SPI 控制器；**`himax_ts@0` 的 `@0` 更像 I2C 地址 0x00 形式，但具体挂在哪个 SE 未确认** |

⇒ **dagu 是 Himax over I2C**（Linux `himax_ts` / `himax_mmi` 均为 I2C 驱动），而 UniXNU 现成的 `ShengNovatekTouch` 是 **NT36532 over GENI SPI** —— 两者传输层不同，**这是本线最大的工作量来源**。

## 1. UNiXNU 侧现成资产（`components.toml` 原文）

| 组件 | 事实 |
|---|---|
| `ShengHidInput` | `function = "sheng touch input through IOHIDDevice"`，`scope = "board"`，`os_abi = ["ipados-17.7.11-21H461"]`，`board_dependencies = ["touch coordinates and event globals"]`，`dependencies = ["ShengNovatekTouch"]`，`source_files = ["NativeHidInput.cpp"]`，`runtime_identifiers = ["NativeHidInput"]`，`build = ["build-sheng-hid-input.py"]`，`outputs = ["build/sheng-hid-input/libShengHidInput.a", "build/sheng-hid-input/NativeHidInput.late.o"]` |
| `ShengNovatekTouch` | `function = "NT36532 touch protocol and sheng sensor configuration"`，`hardware = ["Novatek NT36532/NT36532E"]`，`board_dependencies = ["sheng sensor matrix and coordinates"]`，`dependencies = ["QcomGeniSpi"]`，`source_files = ["NvtTouchCore.c"]`，`runtime_identifiers = ["NativeNovatekTouch"]`，**`build = []`** |
| `QcomGeniSpi` | `function = "Qualcomm GENI SPI controller operations"`，`hardware = ["Qualcomm GENI SPI"]`，`board_dependencies = ["MMIO and DMA callbacks", "clocks and pins"]`，`source_files = ["GeniSpi.c"]`，`runtime_identifiers = ["NativeGeniSpi"]`，**`build = []`** |

**架构判读**：
- `ShengHidInput` 是**通用层**：它把"坐标/事件"变成 `IOHIDDevice` 上报，产出 `late.o`（静态初始化器被移出，等 IOHIDFamily 加载后注册）—— 这一层**可以原样复用**，只需要喂给它事件。
- `ShengNovatekTouch` 是**设备层**：NT36532 协议 + GENI SPI 传输 + sheng 的传感器矩阵。**Himax 要替换的正是这一层**。
- `QcomGeniSpi` 提供传输原语（MMIO + DMA 回调 + 时钟/引脚），对 SPI 触摸可用；**Himax 走 I2C 的话它用不上**，需要 GENI I2C 原语。

## 2. 传输层缺口：dagu 没有 GENI I2C 组件

- `components.toml` 只有 `QcomGeniSpi`（SPI），**没有 GENI I2C 组件**。
- 但 sheng 的音频/背光实现里有 `GeniI2c.h`（`docs/porting/display.md:129` 明确用它定位背光代码；`AppleARMBacklight.cpp` 依赖它）—— 那是一份**可移植的 GENI I2C 状态机**（`geni_i2c_prepare/start_write/start_read/event/timeout`）。
- ⇒ dagu 需要 **一份 GENI I2C 原语**（背光和 Himax 触摸都要用）：最省事的做法是把 sheng 的 `GeniI2c.h` 搬到 `UniXNU-dagu/package/`（或新的 `drivers/DaguGeniI2c/`），作为设备层共用件；符合"设备专属放设备仓库"的规则。

## 3. Himax 最小实现范围

先做单点触控，不做手势/压力/手套：

| 步骤 | 内容 | 依赖 |
|---|---|---|
| 3.1 上电与复位 | 使能 `touch_vddio_vreg`；按 `himax,rst-gpio` 做复位序列（拉低→延时→释放，具体时序按 Himax datasheet/Android 驱动） | GPIO 控制器（dagu 未验证） |
| 3.2 I2C 探测 | 在目标 SE 上读 Himax 的 ID 寄存器确认地址与型号 | GENI I2C 原语 |
| 3.3 初始化 | 写 Himax 的初始化表（`himax_ts` 系列驱动的 `hx831xx_init_table`）+ `himax,touch-game-param-config*` 参数 | 固件/寄存器表（**未知**） |
| 3.4 中断 | `himax,irq-gpio` 上升/下降沿触发，读点 | 中断控制器接线 |
| 3.5 读点与坐标 | 从 Himax 报告包解析 (x, y, 状态)；用 `himax,panel-coords` / `himax,display-coords` 做 `panel→display` 映射与旋转 | — |
| 3.6 HID 上报 | 交给 `ShengHidInput` 的入口（把坐标写进它读的事件全局） | `NativeHidInput` |

坐标映射是本线最容易出错的地方：`himax,panel-coords` 与 `himax,display-coords` 两对属性通常形状是 `<x_min x_max y_min y_max>`，dagu 的实际值需要从 FDT 解出来（本次只确认属性存在，**值未解**）。

## 4. 改动清单

| 文件 | 改动 |
|---|---|
| 新增 `UniXNU-dagu/package/DaguHimaxTouch.cpp`（或 `drivers/DaguHimaxTouch/`） | Himax 设备层：复位/初始化/中断/读点/坐标映射，接口对齐 `ShengNovatekTouch` 暴露给 `ShengHidInput` 的那组全局 |
| 新增 `UniXNU-dagu/package/GeniI2c.h`（移植 sheng） | GENI I2C 原语，背光与触摸共用 |
| 新增 `UniXNU-dagu/scripts/build-dagu-touch.py` | 编译上述两件 + `ShengHidInput`，产出 `libDaguTouch.a` / late `.o` |
| `board.toml` `[components] include` | 加 `"ShengHidInput"`（通用层）；不加 `ShengNovatekTouch`（我们用 Himax） |
| `board.toml` `[kernel] archives` | 加 `"build-dagu-touch.py"` |
| `configs/dagu_defconfig` | 触摸的开关名**待定**（`ShengHidInput` 是 `build_stage = "kernel"`，可能需要 `CONFIG_XNU_*` 让 `IOHIDFamily` 的路由生效） |
| `dts/dagu.dts` | **暂不加** I2C/触摸节点（同显示：UFS 加 `interrupts` 会冻死，节点要谨慎；先用驱动内常量，跑通再上节点） |
| `board.toml` `[payload] kernel_args` | 加 `touch=1`（若我们自己的驱动用 boot arg 开关） |

## 5. 三步验证判据

| 步 | 判据 | 失败怎么读 |
|---|---|---|
| ① `IOHIDDevice` 出现 | `ioreg`/日志里能看到 `NativeHidInput` 注册的 HID 设备（`IOHIDDevice` + 我们的 runtime id） | 不出现=late archive 没注册/IOHIDFamily 未加载 |
| ② 事件可读 | 触摸时日志/计数器有坐标输出（我们自己的 `dagu_touch_*` 计数） | 无输出=I2C 读失败或中断没进来 |
| ③ SpringBoard 响应 | 屏幕上点击能触发 UI 动作（依赖显示先起来） | 有事件但无响应=HID 报告格式（report descriptor）不对 |

## 6. 未知项

1. **Himax 具体型号**（`hx83112`? `hx83102`?）—— 决定初始化表；需 Android 侧 `dmesg`/`/proc/bus/input/devices` 或 vendor 驱动名。
2. **I2C 从地址**与所在 GENI SE（FDT 的 `himax_ts@0` 的 `@0` 不等于地址）。
3. **复位/中断 GPIO 编号**（FDT 有属性，值需解析 `himax,rst-gpio`/`himax,irq-gpio` 的 cells）。
4. **是否需要固件下载**（部分 Himax 型号要在初始化时下发固件）。
5. **坐标矩阵/旋转**（`panel-coords` 与 `display-coords` 的实际值、屏幕方向）。

## 7. 建议的取数命令（用户在 Android 侧跑）

```bash
dmesg | grep -i -E "himax|hx83|touch" | head -60
cat /proc/bus/input/devices          # 找 touchscreen 的 name / handlers
ls /sys/bus/i2c/devices/             # 找 himax 的 i2c-N 与 new_device 名
cat /sys/bus/i2c/devices/*/name      # 确认从地址
```

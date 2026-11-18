# dagu 触控（Himax）接入调研

> 状态：v2（2026-11-18）。范围：只做单点触控，不做手势/压力/手套。只读调研，未改 Mac 工作区。
> 取证：`UniXNU/components.toml`、`UniXNU/docs/porting/input.md`、`inputs/stock.fdt`（用 python 解包，非 strings）、`UniXNU/scripts/build-sheng-hid-input.py`、组件仓库 pin 源码。
> 修正：v1 判为「Himax over I2C」有误——FDT 实解为 `/soc/spi@990000/himax_ts@0`，是 QUPv3 **SPI**。

## 0. 硬件事实（stock FDT 实测，node 4558 个）

| 项 | 值 |
|---|---|
| 节点 | `/soc/spi@990000/himax_ts@0`，`compatible="himax,hxcommon"` |
| 总线 | `reg=<0>`（CS0），`spi-max-frequency=0x3d0900`（4 MHz），带 `spi-cpha` |
| 中断 | `himax,irq-gpio=<&tlmm 0x27 0x2008>` → TLMM GPIO **39**，边缘上升 |
| 复位 | `himax,rst-gpio=<&tlmm 0x64 0>` → GPIO **100** |
| 坐标 | `himax,panel-coords`=`display-coords`=`<0 0x640 0 0xa00>` → **1600×2560** |
| 其他 | `report_type=1`；`himax,touch-game-param-config1..3`（游戏模式，忽略）；`/soc/xiaomi_touch`、`/soc/touch_vddio_vreg`（regulator-fixed，enable GPIO 69，stock `status="disabled"`） |

## 1. ShengHidInput 接口面

- 组件：`ShengHidInput`，repo `UniXNU/ShengHidInput`，pin `71a40e76`，path `drivers/ShengHidInput`，源文件只有一个 `NativeHidInput.cpp`（444 行），`runtime_identifiers=["NativeHidInput","NativeHidInput.cpp"]`，`dependencies=["ShengNovatekTouch"]`，build `build-sheng-hid-input.py`，产物 `libShengHidInput.a` + `NativeHidInput.late.o`（`components.toml:L145-164`）。
- 类：`class NativeHidInput : public IOHIDDevice`，`OSDefineMetaClassAndStructors(NativeHidInput,IOHIDDevice)`；对外只有两个 C 入口 `native_hid_input_allocate()`（键盘+数字转换器组合设备）与 `native_hid_touch_allocate()`（先 `setTouchOnly()`，纯数字转换器）（`NativeHidInput.cpp:L242,L442-444`）。**驱动自己不注册、不 probe**：由板级探针在加载 IOHIDFamily/IOHIDEventDriver、注册元类后 allocate→attach→start（参考 `FuxiHidProbe.cpp`，见 `device-records/fuxi-kashewaro.toml`）。dagu 必须自带这段板级 probe。
- 服务属性（backboardd 归类用）：`HIDDefaultBehavior=true`；触摸时另设 `Built-In=true`、`DisplayIntegrated=true`、`DigitizerCollectionDispatch=true`；transport 返回 `"SPI"`（touchOnly）/`"Virtual"`；product `"Offline touch digitizer"`（`L421-435`）。
- 上报结构（report 3，10 指）：每指 6 字节 = tip switch|touch valid（bit0/bit1）+ Contact ID + X(16bit) + Y(16bit)，末字节 Contact Count；生产者归一化到 0..32767，驱动再按 30480×20320 缩放（`touchDescriptor` L55-75、`touchSend` L272-330）。Report 1 = boot keyboard，Report 2 = 4 个 Consumer 位（Home/Power/Vol+/Vol-）。
- 与传感器解耦的契约（接 Himax 的桥）：板级触摸线程发布 seqlock 全局 `native_touch_seq/_count/_xs[12]/_ys[12]/_ids[12]`，再调 `native_touch_set_sink(cb,ctx)` 注册的 sink；驱动在 workloop 检查 seq 偶且未变（`dmb ish`）后整帧发布，绝不逐点拼帧（`L24-31,L296-307`）。抬手按 identifier 匹配补发 tip-up（event=2），不按槽位（`L311-326`）。
- 边缘手势位：`edge::install()` 复制 IOHIDEventDriver vtable，仅对本设备包装 slot 198 `dispatchEvent`，给手指子事件加 `kIOHIDDigitizerEventFromEdgeTip=0x800`；不装则 SpringBoard 所有屏幕边缘识别器全废（`L82-90,L164-198`）。该路径需 arm64 + IOHIDFamily 2031.120.4 固定布局，`NATIVE_HID_SOURCE_API` 构建下退化为不装。
- 为什么是 late archive：`build-sheng-hid-input.py` 不是普通编译——它从 prelink 参考 kernelcache 校验原始 `com.apple.iokit.IOHIDFamily` 的 `__TEXT_EXEC` 哈希、207 槽 vtable、`sizeof(IOHIDDevice)==0xd0` 及构造/handleStart/handleReport 指令字节，再**生成** `OriginalHidDeviceABI.h`（`L2,L19-54,L55-82`）；源码是绑二进制 ABI 的，故只支持 arm64/iOS 17。arm64e 须走 `build-sheng-source-drivers.py` + `NATIVE_HID_SOURCE_API=1`（README 明说仍需 target-family 链接与运行期认证）。
- ABI 绑定方式：**脚本生成 ABI 头 + 写 `build/sheng-hid-input/abi-audit.json`**（reference sha、原始 text sha、owned slots、符号绑定表、`runtime_qualified:false`），不是纯静态 audit（`L100-118`）。late 的由来：`llvm-objcopy --remove-section=__DATA,__mod_init_func --globalize-symbol=__GLOBAL__sub_I_NativeHidInput.cpp` 把 C++ 元类静态注册推迟到板级探针手动 register（`L113-117`）。
- 经验（alioth/fuxi）：`NativeHidInput.cpp` 只有被 archive 且**有入向引用**才进内核，纯 `.a` 会被链接器丢掉；fuxi 因此不选组件，改用本板 script 编未改源码 + 本板 probe（`alioth.toml:L316`、`fuxi-kashewaro.toml:L129`）。

## 2. ShengNovatekTouch 骨架

- **它不是 I2C 驱动，是 SPI 驱动**：依赖 `QcomGeniSpi`，传输抽象是 `struct nvt_bus{ctx, xfer(tx,rx,len), delay_ms}`，注释写明 `// full-duplex SPI mode 0, one transfer, chip select held for the whole transfer`（`NvtProtocol.h:L22-27`）。
- 分层：`NvtProtocol.{c,h}` = NT36532E 主机下载协议 + 寄存器读写 + THP 帧解析（纯 C、无板级地址/时钟）；`NvtTouchCore.{c,h}` = 40×60 矩阵处理（baseline/delta/峰值/质心/跟踪/低通）；板级 `package/TouchProbe.cpp`（UniXNU-sheng）= 供电/复位/GPIO/中断/线程/seqlock 发布。
- 初始化顺序（要照抄）：`nvt_identify`（bootloader 复位、读 trim id、选内存图）→ `nvt_fw_parse` → `nvt_download_firmware`（HW CRC + boot-ready，→ reset state ≥0xa0）→ `nvt_start_scanning`（fw info/idle baseline/doze）→ `nvt_touch_reset`（`TouchProbe.cpp:L589-625`）。
- 读点：32 字节 THP 头 `nvt_peek_frame_header` 廉价探测（CRC/marker/counter/type），仅当 counter 新且 valid 才 `nvt_read_frame`（5160+257 字节），`nvt_frame_header_valid` 挡撕裂帧，`nvt_frame_matrix` 抽 int16 矩阵，`nvt_touch_process` 输出 `nvt_contact{slot,tracking_id,x,y,peak,area,weight}`（`TouchProbe.cpp:L630-690`）。
- 中断：控制器每帧拉一次 IRQ（sheng 为 GPIO 25、上升沿、flags 0x2001），TLMM 汇总 SPI 208 唤醒读点线程；`sheng-touch-poll=1` 是退化轮询，仅诊断（`TouchProbe.cpp:L496-501,L630-638`）。
- 坐标：`NVT_LONG_AXIS_MAX=30480`、`SHORT_AXIS_MAX=20320`（长轴=列、短轴=行），再按屏向翻转；`nvt_touch_map_edge_axis` 做边缘补偿；sheng 实测 Y 镜像，发布用 20319-y（`NvtTouchCore.h:L36-37`、`TouchProbe.cpp:L340-360`）。
- seqlock 契约：`seq++/dmb ish/写 count+xs/ys/ids/dmb ish/seq++`，最后调 sink（`TouchProbe.cpp:L340-360`）——**这个函数原样可复用**，Himax 只需产 `(id,x,y)`。
- 可复用：`NvtTouchCore` 矩阵算法（仅当 Himax 也输出同尺寸差分矩阵）、`publish`/sink 契约、探针线程与 boot args 结构、HID 侧完全不动。必须重写：`nvt_bus.xfer`、`nvt_map` 寄存器/页机制与命令字、固件下载、帧格式（Himax 是定长报告，不是 THP 5KB+40×60 矩阵）、坐标轴常量。§3 会看到总线层反而能复用 `QcomGeniSpi`，不能复用的只是 Novatek 协议。

## 3. Himax 最小实现范围

- 总线是 **QUPv3 SPI**，所以 `QcomGeniSpi` **可复用**：`geni_spi_setup(s,mode,chip_select)`、`geni_spi_set_clock(s,speed,sclk,clk_sel)`、`geni_spi_transfer(s,tx,rx,len,keep_cs)`（`GeniSpi.h:L213-222`），且已实现 `SE_SPI_CPHA`（`GeniSpi.h:L26`），正对上 DT 的 `spi-cpha`。
- 最小单点顺序：① 供电/复位：开 `touch_vddio_vreg`（或确认 ABL 已开），`rst` 按 HX 公开参考 `rst=1→msleep(20)→rst=0→usleep(1000..1100)`（Linux `himax_hx83112b.c`），dagu 极性/延时待厂商源码核对；② 总线：CPHA/CS0 @4 MHz（SE 时钟源、DFS 档位待定，fuxi 经验是"不投票控制器不应答"）；③ 识别：读 product/chip id（HX 0x3F/0xF4 一类命令，命令字待定）；④ 固件：HX 多数需主机下发 `.bin`，`HX_EMBEDDED_FW` 型号不需要——dagu 属哪种未知，最小实现先假设片上已有固件直接 start；⑤ 开报点：写 report enable（`report_type=1`），INT 后读「1 字节 header + 定长 body」；⑥ 优先 GPIO 中断（GPIO 39 上升沿），sheng 实测中断 1 次/事件、轮询 2 ms 空转（`TouchProbe.cpp:L630-638`），中断搭不起来用 `dagu-touch-poll=1` 兜底。
- 裁剪：只发 `(id,x,y)`；压力/面积/手套/palm/游戏参数/手势全不做；多点靠 12 槽打包，后补。

## 4. 具体改动清单

- 组件：**不要**在 `[components]` 选 `ShengHidInput`（会连带拉 `ShengNovatekTouch`，且 `build-sheng-hid-input.py` 依赖 sheng 才能产出的 prelink candidate）。照 fuxi/alioth 先例：未改的 `NativeHidInput.cpp` 拷进设备仓库、本板脚本编译、本板 probe 管生命周期。`QcomGeniSpi` 按需选（自写 SPI 则不用）。
- 新增 `UniXNU-dagu/package/`：`NativeHidInput.cpp`（供体拷贝，不改）、`DaguHidProbe.cpp`（加载 IOHIDFamily/IOHIDEventDriver、注册元类、`native_hid_touch_allocate()`→attach→start）、`DaguTouchProbe.cpp`（供电/复位/spi/中断/读点/`native_touch_set_sink`）、`HimaxProtocol.{c,h}`（或落 `UniXNU-dagu/drivers/ShengHimaxTouch/`）。
- 新增 `UniXNU-dagu/scripts/`：`build-dagu-touch.py`（产 `libDaguTouch.a`）、`build-dagu-hid-input.py`（产 `NativeHidInput.late.o`；ABI 头由本板 prelink candidate 生成，IOHIDFamily 地址**需按 dagu kernelcache 重算**，fuxi 实测与 sheng 相同、dagu 待核）。
- `board.toml` `[kernel]`：`archives` 追加两个脚本（**archives 是整体替换**，须连带原有条目）；`kernel_args` 加 `dagu-touch=<n>`、`sheng-touch-hid=1`（未改的 `NativeHidInput::start` 靠它才装 digitizer）。
- `dagu_defconfig`：把 `libDaguTouch.a` / `NativeHidInput.late.o` 挂进链接（参考 fuxi 用 `CONFIG_XNU_EXTRA_LD_ARCHIVES` 强载；dagu 现有 `CONFIG_XNU_NATIVE_VIRTIO_BLOCK_ARCHIVE` 是同类机制）。是否需要 SPI/GENI 开关**待定**（现有 defconfig 无任何 SPI/TOUCH 项）。
- `dts/dagu.dts`：理论上加 `&spi_0`（label 待确认）`status="okay"` + himax 子节点（compatible/reg/spi-max-frequency/spi-cpha/irq-gpio/rst-gpio/panel-coords/display-coords）+ `touch_vddio_vreg` + pinctrl。**但 UniXNU 现有驱动（ShengUfs、sheng touch）都用编译常量、不读 DT**；若沿用该风格则 DTS 不必改——**待定**。
- XNU 补丁：`UniXNU-dagu/patches/xnu/dagu-touch-probe.patch`（`bsd_init` 后 `IOKitInitializeTime()` 附近调一次 `dagu_touch_start()`），登记进 `patches/xnu/series`（参考 fuxi 的 `fuxi-touch-probe.patch`）。

## 5. 三步验证判据

1. **`IOHIDDevice` 出现**：日志显示 IOHIDFamily/IOHIDEventDriver 已加载、`NativeHidInput` 元类注册成功、`start()` true 且打出 `native_hid_input_observed(2,0)`（`NativeHidInput.cpp:L435`）；`IOHIDResource` 匹配成功。失败先查 late archive 是否被链接进来。
2. **触点事件可读**：一次点击使 `native_touch_hid_reports` 递增、`native_touch_frames`/`native_touch_contacts` 同增，且 seq 恒偶（无撕裂）、每次抬手都有 tip-up；原始 `(id,x,y)` 落在 0..30480/0..20320，四角落点与屏幕四角一致。失败先查 SPI 读/中断是否进来。
3. **SpringBoard 响应点击**：锁屏可点亮/滑动解锁、图标点击可进 app、上滑回主屏可用（后者依赖 `edge::install()` 的 `FromEdgeTip=0x800`）。有事件无响应 → 先怀疑坐标矩阵/方向与 descriptor，而非 HID 通路。

## 6. 未知项（≤5）

1. **Himax 型号**：FDT 只有 `himax,hxcommon` + `himax_ts`，hx83112/83102/83121/852x 等型号串 grep 计数全 0；型号决定初始化表与是否需固件。
2. **传输参数**：4 MHz/CPHA 已得，但 SE 时钟源、DFS 档位、是否需 RPMh/时钟投票未知。
3. **复位/供电时序**：`rst` 极性、上电到释放延时、`touch_vddio_vreg` 在 dagu 由谁打开（stock 为 disabled）未知。
4. **报告格式**：`report_type=1` 已得，但 body 长度、坐标位宽、id/压力字段布局、INT 电平/脉冲未知，需厂商 `himax_common.c` 或实测。
5. **坐标矩阵**：两对 coords 都是 1600×2560，但哪条轴对应屏幕横向、是否镜像/旋转未知（sheng 实测 Y 镜像、X 正向）。
